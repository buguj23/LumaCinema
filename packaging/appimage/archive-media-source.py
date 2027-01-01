#!/usr/bin/env python3
"""Retain the exact Ubuntu source packages listed by a verified AppImage manifest."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import urllib.parse
import urllib.request

from debian.deb822 import Dsc


LAUNCHPAD_API = "https://api.launchpad.net/1.0/ubuntu/+archive/primary"
NOBLE_SERIES_LINK = "https://api.launchpad.net/1.0/ubuntu/noble"
SAFE_FILENAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9.+~_:-]*")
SHA256_HEX = re.compile(r"[0-9a-f]{64}")


def _https_get_json(url):
    parsed = urllib.parse.urlsplit(url)
    if parsed.scheme != "https" or parsed.hostname != "api.launchpad.net":
        raise ValueError(f"Refusing unexpected Launchpad API URL: {url}")
    req = urllib.request.Request(url, headers={"Accept": "application/json"})
    with urllib.request.urlopen(req, timeout=30) as response:
        return json.loads(response.read().decode("utf-8"))


class _TrustedLaunchpadRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        parsed = urllib.parse.urlsplit(newurl)
        host = parsed.hostname or ""
        if parsed.scheme != "https" or not (
            host == "launchpad.net"
            or host == "launchpadlibrarian.net"
            or host.endswith(".launchpadlibrarian.net")
        ):
            raise ValueError(f"Refusing unexpected redirect host for Ubuntu source download: {newurl}")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def _download_verified_file(url, destination, expected_size, expected_sha256):
    parsed = urllib.parse.urlsplit(url)
    if (
        parsed.scheme != "https"
        or parsed.hostname != "launchpad.net"
        or not parsed.path.startswith("/ubuntu/+archive/primary/+sourcefiles/")
    ):
        raise ValueError(f"Refusing unexpected Launchpad source file URL: {url}")
    opener = urllib.request.build_opener(_TrustedLaunchpadRedirect)
    hasher = hashlib.sha256()
    received = 0
    with opener.open(url, timeout=120) as response, destination.open("wb") as stream:
        while True:
            chunk = response.read(1024 * 1024)
            if not chunk:
                break
            received += len(chunk)
            if received > expected_size:
                raise ValueError(f"Downloaded file exceeded expected size ({expected_size}): {destination.name}")
            hasher.update(chunk)
            stream.write(chunk)
    if received != expected_size:
        raise ValueError(f"Downloaded size mismatch for {destination.name}: {received} != {expected_size}")
    actual_sha256 = hasher.hexdigest()
    if actual_sha256 != expected_sha256:
        raise ValueError(f"Downloaded SHA-256 mismatch for {destination.name}: {actual_sha256} != {expected_sha256}")


def fetch_source_from_launchpad(destination, package, version):
    """Fetch an exact superseded Ubuntu noble source package from Launchpad with size + SHA-256 checks."""
    query = urllib.parse.urlencode({
        "ws.op": "getPublishedSources",
        "source_name": package,
        "version": version,
        "exact_match": "true",
        "order_by_date": "true",
    })
    listing = _https_get_json(f"{LAUNCHPAD_API}?{query}")
    matches = [
        entry for entry in listing.get("entries", [])
        if entry.get("source_package_name") == package
        and entry.get("source_package_version") == version
        and entry.get("distro_series_link") == NOBLE_SERIES_LINK
        and entry.get("status") in ("Published", "Superseded")
    ]
    if not matches:
        raise ValueError(f"No Ubuntu noble Launchpad source entry found for {package}={version}")
    self_link = matches[0].get("self_link", "")
    files = _https_get_json(f"{self_link}?ws.op=sourceFileUrls&include_meta=true")
    if not isinstance(files, list) or len(files) < 2:
        raise ValueError(f"Incomplete Launchpad source file metadata for {package}={version}")
    seen = set()
    for item in files:
        file_url = item.get("url", "")
        name = Path(urllib.parse.urlsplit(file_url).path).name
        size = int(item.get("size", 0))
        sha256 = str(item.get("sha256", "")).lower()
        if not SAFE_FILENAME.fullmatch(name) or name in seen or size <= 0 or not SHA256_HEX.fullmatch(sha256):
            raise ValueError(f"Invalid Launchpad source file record for {package}={version}: {item}")
        seen.add(name)
        _download_verified_file(file_url, destination / name, size, sha256)
    print(f"Fetched superseded Ubuntu noble source {package}={version} via Launchpad ({len(seen)} files)")


def fetch_source(apt_options, destination, package, version):
    destination.mkdir()
    result = subprocess.run(
        ["apt-get", *apt_options, "source", "--only-source", "--download-only", f"{package}={version}"],
        cwd=destination, text=True, capture_output=True,
    )
    if result.returncode != 0:
        combined = (result.stdout or "") + "\n" + (result.stderr or "")
        if "Can not find version" in combined or "Unable to find a source package" in combined:
            for leftover in destination.iterdir():
                if leftover.is_dir():
                    shutil.rmtree(leftover)
                else:
                    leftover.unlink()
            fetch_source_from_launchpad(destination, package, version)
        else:
            raise subprocess.CalledProcessError(
                result.returncode, result.args, output=result.stdout, stderr=result.stderr
            )
    verify_source(destination, package, version)


def verify_source(directory, package, version):
    descriptors = list(directory.glob("*.dsc"))
    if len(descriptors) != 1:
        raise ValueError(f"Expected one source descriptor for {package}={version}")
    descriptor = descriptors[0]
    with descriptor.open("rb") as stream:
        metadata = Dsc(stream)
    if metadata["Source"] != package or metadata["Version"] != version:
        raise ValueError(f"Source descriptor does not match {package}={version}: {descriptor}")

    checksums = metadata["Checksums-Sha256"]
    if ({(entry["name"], entry["size"]) for entry in metadata["Files"]}
            != {(entry["name"], entry["size"]) for entry in checksums}):
        raise ValueError(f"Source file list and SHA-256 records differ in {descriptor}")

    files = {descriptor.name}
    for entry in checksums:
        name = entry["name"]
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9.+~_:-]*", name) or name in files:
            raise ValueError(f"Invalid or repeated source filename in {descriptor}: {name}")
        files.add(name)
        path = directory / name
        if path.is_symlink() or not path.is_file() or path.stat().st_size != int(entry["size"]):
            raise ValueError(f"Missing source file or size mismatch: {path}")
        with path.open("rb") as stream:
            if hashlib.file_digest(stream, "sha256").hexdigest() != entry["sha256"]:
                raise ValueError(f"Source checksum mismatch: {path}")
    if len(files) < 2 or files != {path.name for path in directory.iterdir()}:
        raise ValueError(f"Downloaded source inventory differs from {descriptor}")


def archive_sources(manifest, output):
    data = json.loads(manifest.read_text(encoding="utf-8"))
    if data["schema"] != 1 or not data["libraries"]:
        raise ValueError("Unsupported or empty AppImage media manifest")
    packages = sorted({(entry["source_package"], entry["source_version"])
                       for entry in data["libraries"].values()})
    for package, version in packages:
        if not re.fullmatch(r"[a-z0-9][a-z0-9+.-]+", package) or not re.fullmatch(
            r"(?:[0-9]+:)?[0-9][A-Za-z0-9.+~:-]*", version
        ):
            raise ValueError(f"Invalid source package or version: {package}={version}")

    with tempfile.TemporaryDirectory(prefix="luma-media-source-") as temporary:
        work = Path(temporary)
        # Use the noble archive's signed source indexes without altering runner APT state.
        sources = work / "ubuntu.sources"
        sources.write_text(
            "Types: deb-src\n"
            "URIs: https://archive.ubuntu.com/ubuntu/\n"
            "Suites: noble noble-updates noble-backports\n"
            "Components: main restricted universe multiverse\n"
            "Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg\n\n"
            "Types: deb-src\n"
            "URIs: https://security.ubuntu.com/ubuntu/\n"
            "Suites: noble-security\n"
            "Components: main restricted universe multiverse\n"
            "Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg\n",
            encoding="utf-8",
        )
        lists = work / "lists"
        lists.mkdir()
        apt_options = [
            "-o", f"Dir::Etc::sourcelist={sources}", "-o", "Dir::Etc::sourceparts=-",
            "-o", f"Dir::State::lists={lists}",
            "-o", "Dir::Cache::pkgcache=", "-o", "Dir::Cache::srcpkgcache=",
            "-o", "Acquire::Retries=2", "-o", "APT::Update::Error-Mode=any",
        ]
        subprocess.run(["apt-get", *apt_options, "update"], check=True)
        payload = work / "appimage-media-source"
        payload.mkdir()
        shutil.copyfile(manifest, payload / "manifest.json")
        for package, version in packages:
            destination = payload / package / version
            destination.parent.mkdir(exist_ok=True)
            fetch_source(apt_options, destination, package, version)

        # Keep incomplete archives out of the artifact directory on failure.
        with tempfile.TemporaryDirectory(dir=output.parent) as staging:
            archive = Path(staging) / output.name
            subprocess.run(["tar", "-cf", archive, "-C", work, payload.name], check=True)
            os.replace(archive, output)
    print(f"Archived {len(packages)} exact Ubuntu source packages in {output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        archive_sources(args.manifest.resolve(), args.output.resolve())
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"AppImage media source archive: {error}\n")


if __name__ == "__main__":
    main()
