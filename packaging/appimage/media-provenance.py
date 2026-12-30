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


MEDIA_LIBRARY = re.compile(
    r"lib(?:mpv|placebo|ass|avcodec|avformat|avutil|avfilter|avdevice|"
    r"swscale|swresample|postproc)\.so(?:\..+)?"
)
EVIDENCE = Path("usr/share/doc/lumacinema/appimage-media")
COMMON_LICENSE = re.compile(rb"/usr/share/common-licenses/([A-Za-z0-9][A-Za-z0-9_.+-]*)")
PACKAGE_FIELDS = ("binary_package", "binary_version", "source_package", "source_version")


def command(*arguments):
    return subprocess.run(
        arguments, text=True, capture_output=True, check=True,
        env={**os.environ, "LC_ALL": "C"},
    ).stdout


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def library_paths(appdir):
    libdir = appdir / "usr/lib"
    paths = sorted(path for path in libdir.iterdir() if MEDIA_LIBRARY.fullmatch(path.name))
    if not any(path.name.startswith("libmpv.so.") for path in paths):
        raise ValueError("AppImage is missing bundled libmpv")
    for path in paths:
        if not path.resolve().is_relative_to(libdir) or not path.is_file():
            raise ValueError(f"Invalid bundled media library path: {path}")
    return paths


def elf_field(path, option, pattern):
    match = re.search(pattern, command("readelf", option, str(path)))
    if not match:
        raise ValueError(f"Missing ELF metadata in {path}: {pattern}")
    return match[1]


def build_id(path):
    return elf_field(path, "-n", r"Build ID: ([0-9a-f]+)")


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


def package_notices(package, evidence):
    source = Path("/usr/share/doc") / package.split(":", 1)[0] / "copyright"
    notices = store_notice(source, evidence, Path(package) / "copyright")
    for name in sorted(set(COMMON_LICENSE.findall(source.read_bytes()))):
        relative = Path("common-licenses") / name.decode("ascii")
        notices.update(store_notice(Path("/usr/share") / relative, evidence, relative))
    return notices


def record(appdir):
    candidates = defaultdict(set)
    for line in command("ldconfig", "-p").splitlines():
        info, separator, path = line.partition(" => ")
        if separator and MEDIA_LIBRARY.fullmatch(info.split()[0]):
            candidates[info.split()[0]].add(Path(path).resolve())

    libraries = {}
    notices = {}
    evidence = appdir / EVIDENCE
    for path in library_paths(appdir):
        soname = elf_field(path, "-d", r"\(SONAME\).*\[([^]]+)\]")
        identity = build_id(path)
        matches = [origin for origin in sorted(candidates[soname]) if build_id(origin) == identity]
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
