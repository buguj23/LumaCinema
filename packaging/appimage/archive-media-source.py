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

from debian.deb822 import Dsc


def fetch_source(apt_options, destination, package, version):
    destination.mkdir()
    subprocess.run(
        ["apt-get", *apt_options, "source", "--only-source", "--download-only", f"{package}={version}"],
        cwd=destination, check=True,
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
