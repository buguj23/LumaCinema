#!/usr/bin/env python3
"""Record upstream source and license references for the private Qt SDK runtime."""

import argparse
import hashlib
from pathlib import Path
import re
import subprocess


VERSION = "6.7.3"
SOURCE_URL = f"https://download.qt.io/archive/qt/6.7/{VERSION}/single/qt-everywhere-src-{VERSION}.tar.xz"
SOURCE_SHA256 = "a3f1d257cbb14c6536585ffccf7c203ce7017418e1a0c2ed7c316c20c729c801"
RECORD = Path("usr/share/doc/lumacinema/qt-sdk/SOURCE.txt")
ICU_VERSION = "73.2"
ICU_SOURCE_URL = "https://github.com/unicode-org/icu/releases/download/release-73-2/icu4c-73_2-src.tgz"
ICU_SOURCE_SHA512 = ("76dd782db6205833f289d7eb68b60860dddfa3f614f0ba03fe7ec13117077f8210"
                     "9f0dc1becabcdf4c8a9c628b94478ab0a46134bdb06f4302be55f74027ce62")
ICU_LICENSE = Path("usr/share/licenses/lumacinema/third-party/ICU-73.2-LICENSE.txt")
ICU_LICENSE_SHA256 = "f3005e195ff74d8812cc1f182a1c446fab678d70a10e3dada497585befee5416"
ICU_RECORD = RECORD.with_name("ICU-SOURCE.txt")
FORBIDDEN_QT_LIB_PATTERNS = (
    "libQt6ShaderTools*.so*",
    "libQt6Quick3D*.so*",
    "libQt6SpatialAudio*.so*",
)


def check_forbidden_libraries(libdir):
    found = sorted({
        path.name
        for pattern in FORBIDDEN_QT_LIB_PATTERNS
        for path in libdir.glob(pattern)
    })
    if found:
        raise ValueError(
            f"Forbidden Qt libraries found in {libdir}: {', '.join(found)}"
        )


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
        "See ICU-SOURCE.txt for the ICU libraries shipped with this package.\n"
    )


def sha256_file(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def qtcore_needed_icu(libdir):
    qtcore = (libdir / "libQt6Core.so.6").resolve(strict=True)
    elf = subprocess.check_output(["readelf", "-d", qtcore], text=True)
    return {
        soname for soname in re.findall(r"\(NEEDED\)[^\n]*\[([^]]+)\]", elf)
        if soname.startswith("libicu")
    }


def icu_record(libdir, shared_appdir=False):
    libdir = libdir.resolve()
    libraries = {}
    distro_icu = {}
    qtcore_icu = qtcore_needed_icu(libdir)
    required = {f"libicu{component}.so.73" for component in ("data", "i18n", "uc")}
    if any(not re.fullmatch(r"libicu[a-z0-9]+\.so\.73", name) for name in qtcore_icu):
        raise ValueError(f"QtCore links unexpected ICU SONAMEs: {sorted(qtcore_icu)}")
    for path in sorted(libdir.glob("libicu*.so*")):
        binary = path.resolve(strict=True)
        if binary.parent != libdir:
            raise ValueError(f"ICU library resolves outside target directory: {path} -> {binary}")
        if re.fullmatch(r"libicu[a-z0-9]+\.so\.73\.2", binary.name):
            if binary not in libraries:
                soname = binary.name.removesuffix(".2")
                elf = subprocess.check_output(["readelf", "-d", binary], text=True)
                if re.findall(r"\(SONAME\)[^\n]*\[([^]]+)\]", elf) != [soname]:
                    raise ValueError(f"ICU SONAME mismatch: {binary}")
                if (libdir / soname).resolve(strict=True) != binary:
                    raise ValueError(f"ICU SONAME path does not select {binary}")
                libraries[binary] = sha256_file(binary)
                required.discard(soname)
            continue
        if not shared_appdir:
            raise ValueError(f"Unexpected ICU library in the private Qt SDK: {path} -> {binary}")
        elf = subprocess.check_output(["readelf", "-d", binary], text=True)
        sonames = re.findall(r"\(SONAME\)[^\n]*\[([^]]+)\]", elf)
        if len(sonames) != 1 or not re.fullmatch(r"libicu[a-z0-9]+\.so\.[0-9]+", sonames[0]):
            raise ValueError(f"Unexpected non-Qt ICU library in AppDir: {path} -> {binary} ({sonames})")
        soname = sonames[0]
        if soname in qtcore_icu or soname.endswith(".so.73"):
            raise ValueError(f"Non-73.2 ICU library conflicts with Qt SDK ICU 73: {path} -> {binary}")
        if (libdir / soname).resolve(strict=True) != binary:
            raise ValueError(f"Co-located ICU SONAME path does not select {binary}")
        distro_icu[binary] = (soname, sha256_file(binary))
    if required:
        raise ValueError(f"Missing ICU libraries required by QtCore: {', '.join(sorted(required))}")
    body = (
        f"ICU version in Qt SDK: {ICU_VERSION}\n"
        f"ICU upstream source: {ICU_SOURCE_URL}\n"
        f"ICU upstream source SHA-512: {ICU_SOURCE_SHA512}\n"
        f"ICU license: /{ICU_LICENSE}\n"
        "This is the upstream release reference. Qt SDK build inputs may differ.\n"
        "SHA-256 of packaged ICU libraries follows.\n"
        + "".join(f"{digest}  {path.name}\n" for path, digest in sorted(libraries.items()))
    )
    if distro_icu:
        body += (
            "Co-located non-Qt-SDK distro ICU libraries in shared usr/lib (not linked by QtCore):\n"
            + "".join(f"{digest}  {path.name} ({soname})\n" for path, (soname, digest) in sorted(distro_icu.items()))
        )
    return body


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
        if sha256_file(args.root / ICU_LICENSE) != ICU_LICENSE_SHA256:
            raise ValueError(f"ICU license does not match the upstream text: {ICU_LICENSE}")
        libdir = args.root / args.libdir
        check_forbidden_libraries(libdir)
        shared_appdir = args.libdir == "usr/lib"
        for relative, expected in ((RECORD, source_record(libdir)), (ICU_RECORD, icu_record(libdir, shared_appdir=shared_appdir))):
            path = args.root / relative
            if args.mode == "record":
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(expected, encoding="utf-8")
            elif path.read_text(encoding="utf-8") != expected:
                raise ValueError(f"SDK source record does not match packaged libraries: {path}")
            print(f"Qt SDK source record ({args.mode}): {path}")
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Qt SDK source record: {error}\n")


if __name__ == "__main__":
    main()
