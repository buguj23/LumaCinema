#!/usr/bin/env python3
"""Record and verify the Ubuntu package provenance of AppImage media libraries."""

import argparse
from collections import defaultdict
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess


SHARED_LIBRARY = re.compile(r".+\.so(?:\..+)?")
FIRST_PARTY_LIBRARY = re.compile(r"libluma[-_].+\.so(?:\..+)?")
QT_SDK_LIBRARY = re.compile(r"libQt6.+\.so(?:\..+)?")
QT_SDK_ICU_LIBRARY = re.compile(r"libicu[a-z0-9]+\.so\.73(?:\.2)?")
EVIDENCE = Path("usr/share/doc/lumacinema/appimage-media")
COMMON_LICENSE = re.compile(rb"/usr/share/common-licenses/([A-Za-z0-9][A-Za-z0-9_.+-]*)")
# Canonical Debian/Ubuntu base-files filenames when a package copyright file cites a ".0" or "+" variant.
COMMON_LICENSE_ALIASES = {
    "GPL-1.0": "GPL-1",
    "GPL-2.0": "GPL-2",
    "GPL-2.0+": "GPL-2",
    "GPL-2+": "GPL-2",
    "GPL-3.0": "GPL-3",
    "GPL-3.0+": "GPL-3",
    "GPL-3+": "GPL-3",
    "LGPL-2.0": "LGPL-2",
    "LGPL-2.0+": "LGPL-2",
    "LGPL-2+": "LGPL-2",
    "LGPL-2.1+": "LGPL-2.1",
    "LGPL-3.0": "LGPL-3",
    "LGPL-3.0+": "LGPL-3",
    "LGPL-3+": "LGPL-3",
    "GFDL-1.2+": "GFDL-1.2",
    "GFDL-1.3+": "GFDL-1.3",
}
PACKAGE_FIELDS = ("binary_package", "binary_version", "source_package", "source_version")


def command(*arguments):
    return subprocess.run(
        arguments, text=True, capture_output=True, check=True,
        env={**os.environ, "LC_ALL": "C"},
    ).stdout


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def is_excluded_library(path, resolved=None):
    """Return True for first-party libs and private Qt 6.7.3 / ICU 73.2 SDK libs."""
    names = {path.name}
    if resolved is not None:
        names.add(resolved.name)
    for name in names:
        if (FIRST_PARTY_LIBRARY.fullmatch(name)
                or QT_SDK_LIBRARY.fullmatch(name)
                or QT_SDK_ICU_LIBRARY.fullmatch(name)):
            return True
    return False


def library_paths(appdir):
    libdir = (appdir / "usr/lib").resolve()
    paths = []
    for path in sorted(libdir.iterdir()):
        if not SHARED_LIBRARY.fullmatch(path.name):
            continue
        if path.is_dir() and not path.is_symlink():
            continue
        resolved = path.resolve()
        if not resolved.is_relative_to(libdir) or not path.is_file():
            raise ValueError(f"Invalid bundled shared library path: {path}")
        if is_excluded_library(path, resolved):
            continue
        paths.append(path)
    if not any(path.name.startswith("libmpv.so.") for path in paths):
        raise ValueError("AppImage is missing bundled libmpv")
    return paths


def elf_field(path, option, pattern, *, required=True):
    match = re.search(pattern, command("readelf", option, str(path)))
    if not match:
        if required:
            raise ValueError(f"Missing ELF metadata in {path}: {pattern}")
        return None
    return match[1]


def build_id(path):
    return elf_field(path, "-n", r"Build ID: ([0-9a-f]+)")


def try_build_id(path):
    if not path.is_file():
        return None
    try:
        return build_id(path)
    except (OSError, ValueError, subprocess.CalledProcessError):
        return None


def dpkg_host_candidates(names):
    """Fallback host ELF lookup via dpkg-query for private-RPATH Ubuntu libraries."""
    origins = set()
    for name in sorted(set(names)):
        try:
            output = command("dpkg-query", "-S", f"*/{name}")
        except subprocess.CalledProcessError:
            continue
        for line in output.splitlines():
            _, separator, host_path = line.partition(": ")
            if not separator:
                continue
            candidate = Path(host_path.strip())
            if candidate.exists():
                origins.add(candidate.resolve())
    return origins


def package_metadata(path):
    # dpkg may still register /lib paths on a merged /usr host.
    candidates = [str(path)]
    if str(path).startswith("/usr/lib/"):
        candidates.append(str(path)[4:])
    for candidate in candidates:
        try:
            result = command("dpkg-query", "-S", candidate).strip()
        except subprocess.CalledProcessError:
            continue
        if "\n" not in result and result.endswith(f": {candidate}"):
            package = result.split(": ", 1)[0]
            format_string = "\t".join("$" + "{" + field + "}" for field in (
                "binary:Package", "Version", "source:Package", "source:Version",
            ))
            values = command("dpkg-query", "-W", f"-f={format_string}", package).split("\t")
            if len(values) == len(PACKAGE_FIELDS) and all(values):
                return dict(zip(PACKAGE_FIELDS, values))
    raise ValueError(f"Cannot resolve complete Ubuntu package metadata for {path}")


def store_notice(source, evidence, relative):
    content = source.read_bytes()
    if not content.strip():
        raise ValueError(f"Empty copyright or license file: {source}")
    destination = evidence / relative
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_bytes(content)
    return {str(relative): digest(destination)}


def resolve_common_license(usr_share, name):
    """Resolve a cited /usr/share/common-licenses/<name> file, falling back only to exact Debian aliases."""
    exact = usr_share / "common-licenses" / name
    if exact.is_file():
        return name
    alias = COMMON_LICENSE_ALIASES.get(name)
    if alias and (usr_share / "common-licenses" / alias).is_file():
        return alias
    return name


def package_notices(package, evidence):
    usr_share = Path("/usr/share")
    source = Path("/usr/share/doc") / package.split(":", 1)[0] / "copyright"
    notices = store_notice(source, evidence, Path(package) / "copyright")
    names = {
        raw.decode("ascii").rstrip(".")
        for raw in COMMON_LICENSE.findall(source.read_bytes())
    }
    resolved_names = sorted({
        resolve_common_license(usr_share, n)
        for n in names
        if n
    })
    for name in resolved_names:
        relative = Path("common-licenses") / name
        try:
            notices.update(store_notice(usr_share / relative, evidence, relative))
        except FileNotFoundError as error:
            raise FileNotFoundError(
                f"{error} (referenced by {package} at {source})"
            ) from error
    return notices


def record(appdir):
    candidates = defaultdict(set)
    for line in command("ldconfig", "-p").splitlines():
        info, separator, path = line.partition(" => ")
        if separator:
            soname_entry = info.split()[0]
            if SHARED_LIBRARY.fullmatch(soname_entry):
                resolved = Path(path).resolve()
                candidates[soname_entry].add(resolved)
                candidates[resolved.name].add(resolved)

    libraries = {}
    notices = {}
    evidence = appdir / EVIDENCE
    for path in library_paths(appdir):
        soname = elf_field(path, "-d", r"\(SONAME\).*\[([^]]+)\]", required=False) or path.name
        identity = build_id(path)
        lookup_names = {soname, path.name}
        pool = set()
        for name in lookup_names:
            pool.update(candidates[name])
        matches = [origin for origin in sorted(pool) if try_build_id(origin) == identity]
        if not matches:
            fallback_pool = dpkg_host_candidates(lookup_names)
            matches = [origin for origin in sorted(fallback_pool) if try_build_id(origin) == identity]
        if len(matches) != 1:
            raise ValueError(f"Expected one host ELF for {path.name} build ID {identity}, got {matches}")
        metadata = package_metadata(matches[0])
        package = metadata["binary_package"]
        if package not in notices:
            notices[package] = package_notices(package, evidence)
        libraries[path.name] = {**metadata, "soname": soname, "build_id": identity, "sha256": digest(path)}

    manifest = {"schema": 1, "libraries": libraries, "notices": notices}
    (evidence / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def verify(appdir):
    evidence = appdir / EVIDENCE
    manifest = json.loads((evidence / "manifest.json").read_text(encoding="utf-8"))
    paths = library_paths(appdir)
    if manifest["schema"] != 1 or set(manifest["libraries"]) != {path.name for path in paths}:
        raise ValueError("Media manifest and AppImage library inventory differ")
    packages = set()
    for path in paths:
        entry = manifest["libraries"][path.name]
        if digest(path) != entry["sha256"] or build_id(path) != entry["build_id"]:
            raise ValueError(f"Bundled library identity mismatch for {path.name}")
        if not all(entry[key] for key in PACKAGE_FIELDS):
            raise ValueError(f"Incomplete package provenance for {path.name}")
        packages.add(entry["binary_package"])
    if packages != set(manifest["notices"]):
        raise ValueError("Media library packages and copyright records differ")
    for package, notices in manifest["notices"].items():
        if f"{package}/copyright" not in notices:
            raise ValueError(f"Missing copyright record for {package}")
        for relative, expected in notices.items():
            path = evidence / relative
            if (not path.resolve().is_relative_to(evidence) or not path.is_file()
                    or not path.stat().st_size or digest(path) != expected):
                raise ValueError(f"Missing or changed copyright evidence: {relative}")
    print(f"Verified {len(paths)} media library paths and {len(packages)} Ubuntu package notice sets")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("record", "verify"))
    parser.add_argument("appdir", type=Path)
    args = parser.parse_args()
    operation = record if args.mode == "record" else verify
    try:
        operation(args.appdir.resolve())
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"AppImage media provenance: {error}\n")


if __name__ == "__main__":
    main()
