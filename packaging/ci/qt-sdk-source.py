#!/usr/bin/env python3
"""Record the upstream source reference for the private Qt 6.7.3 runtime."""

import argparse
import hashlib
from pathlib import Path
import re


VERSION = "6.7.3"
SOURCE_URL = f"https://download.qt.io/archive/qt/6.7/{VERSION}/single/qt-everywhere-src-{VERSION}.tar.xz"
SOURCE_SHA256 = "a3f1d257cbb14c6536585ffccf7c203ce7017418e1a0c2ed7c316c20c729c801"
RECORD = Path("usr/share/doc/lumacinema/qt-sdk/SOURCE.txt")


def source_record(libdir):
    qtcore = (libdir / "libQt6Core.so.6").resolve(strict=True)
    if qtcore.parent != libdir.resolve():
        raise ValueError(f"QtCore resolves outside the private library directory: {qtcore}")
    binary = qtcore.read_bytes()
    # Qt's embedded build description includes the patch version, unlike the ELF ABI tag.
    versions = set(re.findall(rb"\x00Qt ([0-9]+\.[0-9]+\.[0-9]+) \(", binary))
    if not binary.startswith(b"\x7fELF") or versions != {VERSION.encode()}:
        raise ValueError(f"Expected a QtCore {VERSION} SDK ELF, found version markers {sorted(versions)}")
    return (
        f"Qt SDK version: {VERSION}\n"
        f"Packaged QtCore SHA-256: {hashlib.sha256(binary).hexdigest()}\n"
        f"Upstream Qt source: {SOURCE_URL}\n"
        f"Upstream Qt source SHA-256: {SOURCE_SHA256}\n"
        "Qt LGPL terms: /usr/share/licenses/lumacinema/LGPL-3.0-or-later.txt\n"
        "This reference covers Qt source. ICU and other bundled dependencies are outside the scope of this record.\n"
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("record", "verify"))
    parser.add_argument("root", type=Path, help="Package root or extracted AppDir")
    parser.add_argument("libdir", choices=("usr/lib", "usr/lib/lumacinema/qt6/lib"))
    args = parser.parse_args()
    try:
        license_path = args.root / "usr/share/licenses/lumacinema/LGPL-3.0-or-later.txt"
        if not license_path.stat().st_size:
            raise ValueError(f"Empty LGPL license text: {license_path}")
        path = args.root / RECORD
        expected = source_record(args.root / args.libdir)
        if args.mode == "record":
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(expected, encoding="utf-8")
        elif path.read_text(encoding="utf-8") != expected:
            raise ValueError(f"Qt SDK source record does not match the packaged QtCore: {path}")
    except (OSError, ValueError) as error:
        parser.exit(1, f"Qt SDK source record: {error}\n")
    print(f"Qt {VERSION} SDK source record ({args.mode}): {path}")


if __name__ == "__main__":
    main()
