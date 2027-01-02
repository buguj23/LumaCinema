#!/usr/bin/env python3
"""Verify installed or extracted LumaCinema package trees for native engine and licensing compliance."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import xml.etree.ElementTree as ET


DEFAULT_EXPECTED_LICENSE = (
    "MIT AND LGPL-2.1-or-later AND LGPL-3.0-or-later AND GPL-2.0-or-later "
    "AND GPL-3.0-or-later AND MPL-2.0 AND Apache-2.0 "
    "AND BSD-3-Clause AND CDLA-Permissive-2.0 AND ISC AND LicenseRef-Unicode-3.0"
)
HELPER_LIB_NAME = "libluma-placebo-libav.so.1"
METAINFO_REL_PATH = Path("usr/share/metainfo/io.github.buguj23.LumaCinema.metainfo.xml")
FLATPAK_METAINFO_REL_PATHS = (
    Path("share/metainfo/io.github.buguj23.LumaCinema.metainfo.xml"),
    Path("app/share/metainfo/io.github.buguj23.LumaCinema.metainfo.xml"),
)
RUST_NOTICES_HEADER = "LumaCinema Third-Party Rust Crate License Notices"
CAMILLADSP_RUST_NOTICES_HEADER = "CamillaDSP Third-Party Rust Crate License Notices"
DEFAULT_RUST_NOTICES_PATHS = (
    Path("usr/share/licenses/lumacinema/third-party/RUST_CRATES.txt"),
    Path("usr/share/licenses/lumacinema/RUST_CRATES.txt"),
)
FLATPAK_RUST_NOTICES_PATHS = (
    Path("share/licenses/lumacinema/third-party/RUST_CRATES.txt"),
    Path("share/licenses/lumacinema/RUST_CRATES.txt"),
    Path("app/share/licenses/lumacinema/third-party/RUST_CRATES.txt"),
    Path("app/share/licenses/lumacinema/RUST_CRATES.txt"),
)
REQUIRED_LICENSE_FILES = (
    "UPSTREAM_LICENSES.md",
    "LGPL-2.1-or-later.txt",
    "LGPL-3.0-or-later.txt",
)
DEFAULT_LICENSE_DIRS = (
    Path("usr/share/licenses/lumacinema"),
)
FLATPAK_LICENSE_DIRS = (
    Path("share/licenses/lumacinema"),
    Path("app/share/licenses/lumacinema"),
)
REQUIRED_CAMILLADSP_NOTICES = (
    "LICENSE_MPL2.0.txt",
    "LICENSE_GLPv3.txt",
    "SOURCE.txt",
    "RUST_CRATES.txt",
)
DEFAULT_CAMILLADSP_BIN_PATHS = (
    Path("usr/libexec/lumacinema/luma-camilladsp"),
    Path("usr/lib/lumacinema/luma-camilladsp"),
    Path("usr/lib64/lumacinema/luma-camilladsp"),
)
DEFAULT_CAMILLADSP_NOTICE_DIRS = (
    Path("usr/share/doc/lumacinema/camilladsp"),
    Path("usr/share/licenses/lumacinema/camilladsp"),
)


class ComplianceError(RuntimeError):
    """Raised when a packaged artifact fails compliance verification."""


def resolve_under_root(root: Path, candidate: str | Path) -> Path:
    """Resolve candidate inside root without accidentally escaping an extracted tree."""
    root_resolved = root.resolve()
    path = Path(candidate)
    if path.is_absolute():
        try:
            path.relative_to(root_resolved)
            return path
        except ValueError:
            return root_resolved / path.relative_to("/")
    return root_resolved / path


def find_helper_lib(
    root: Path,
    explicit: str | Path | None = None,
    *,
    required: bool = True,
    flatpak: bool = False,
) -> Path | None:
    """Locate libluma-placebo-libav.so.1 under root."""
    root_resolved = root.resolve()
    if explicit is not None:
        candidate = resolve_under_root(root_resolved, explicit)
        if not candidate.exists() and not candidate.is_symlink():
            raise ComplianceError(f"Missing native engine helper library: {candidate}")
        return candidate

    lib_prefixes = (Path("lib"), Path("app/lib")) if flatpak else (Path("usr/lib"),)
    lib64_prefixes = (Path("lib64"), Path("app/lib64")) if flatpak else (Path("usr/lib64"),)

    candidates: list[Path] = []
    for prefix in lib_prefixes:
        candidates.append(root_resolved / prefix / "lumacinema" / HELPER_LIB_NAME)
    for prefix in lib64_prefixes:
        candidates.append(root_resolved / prefix / "lumacinema" / HELPER_LIB_NAME)
    for prefix in lib_prefixes:
        lib_dir = root_resolved / prefix
        if lib_dir.is_dir():
            candidates.extend(sorted(lib_dir.glob(f"*/lumacinema/{HELPER_LIB_NAME}")))

    for candidate in candidates:
        if candidate.exists() or candidate.is_symlink():
            return candidate

    if not required:
        return None

    raise ComplianceError(
        f"Missing native engine helper library {HELPER_LIB_NAME} under {root_resolved}"
    )


def verify_helper_lib(
    root: Path,
    explicit: str | Path | None = None,
    *,
    required: bool = True,
    flatpak: bool = False,
) -> Path | None:
    """Verify libluma-placebo-libav.so.1 exists (when required) and resolves to a non-empty ELF file."""
    helper_path = find_helper_lib(root, explicit=explicit, required=required, flatpak=flatpak)
    if helper_path is None:
        return None
    try:
        resolved = helper_path.resolve(strict=True)
    except OSError as exc:
        raise ComplianceError(
            f"Native engine helper library is a broken symlink: {helper_path} ({exc})"
        ) from exc

    if not resolved.is_file():
        raise ComplianceError(
            f"Native engine helper library is not a regular file: {resolved}"
        )

    size = resolved.stat().st_size
    if size <= 0:
        raise ComplianceError(f"Native engine helper library is empty: {resolved}")

    with resolved.open("rb") as fh:
        magic = fh.read(4)
    if magic != b"\x7fELF":
        raise ComplianceError(
            f"Native engine helper library is not a valid ELF binary: {resolved}"
        )

    return helper_path


def find_camilladsp_bin(root: Path, explicit: str | Path | None = None) -> Path:
    """Locate luma-camilladsp binary under root."""
    root_resolved = root.resolve()
    if explicit is not None:
        candidate = resolve_under_root(root_resolved, explicit)
        if not candidate.exists():
            raise ComplianceError(f"Missing CamillaDSP binary: {candidate}")
        return candidate

    for rel in DEFAULT_CAMILLADSP_BIN_PATHS:
        candidate = root_resolved / rel
        if candidate.exists():
            return candidate

    raise ComplianceError(
        f"Missing CamillaDSP binary under {root_resolved} "
        f"(checked {', '.join(str(p) for p in DEFAULT_CAMILLADSP_BIN_PATHS)})"
    )


def verify_camilladsp_binary(
    root: Path,
    expected_version: str,
    explicit_bin: str | Path | None = None,
    ld_library_path: str | None = None,
) -> tuple[Path, str]:
    """Verify luma-camilladsp is executable and its --version matches expected_version."""
    if not expected_version:
        raise ComplianceError(
            "Expected CamillaDSP version must be specified via --camilladsp-version "
            "or CAMILLADSP_REPORTED_VERSION"
        )

    bin_path = find_camilladsp_bin(root, explicit=explicit_bin)
    if not bin_path.is_file():
        raise ComplianceError(f"CamillaDSP binary is not a regular file: {bin_path}")
    if not os.access(bin_path, os.X_OK):
        raise ComplianceError(f"CamillaDSP binary is not executable: {bin_path}")

    env = os.environ.copy()
    if ld_library_path:
        existing = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = (
            f"{ld_library_path}:{existing}" if existing else ld_library_path
        )

    try:
        proc = subprocess.run(
            [str(bin_path), "--version"],
            capture_output=True,
            text=True,
            check=False,
            timeout=15,
            env=env,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        raise ComplianceError(
            f"Failed to execute {bin_path} --version: {exc}"
        ) from exc

    if proc.returncode != 0:
        raise ComplianceError(
            f"{bin_path} --version exited with status {proc.returncode}: "
            f"{proc.stderr.strip() or proc.stdout.strip()}"
        )

    reported = proc.stdout.strip()
    if expected_version not in reported:
        raise ComplianceError(
            f"{bin_path} --version reported {reported!r}, expected substring "
            f"{expected_version!r}"
        )

    return bin_path, reported


def find_camilladsp_notice_dir(root: Path, explicit: str | Path | None = None) -> Path:
    """Locate the CamillaDSP notice directory under root."""
    root_resolved = root.resolve()
    if explicit is not None:
        candidate = resolve_under_root(root_resolved, explicit)
        if not candidate.is_dir():
            raise ComplianceError(f"Missing CamillaDSP notice directory: {candidate}")
        return candidate

    for rel in DEFAULT_CAMILLADSP_NOTICE_DIRS:
        candidate = root_resolved / rel
        if candidate.is_dir():
            return candidate

    raise ComplianceError(
        f"Missing CamillaDSP notice directory under {root_resolved} "
        f"(checked {', '.join(str(p) for p in DEFAULT_CAMILLADSP_NOTICE_DIRS)})"
    )


def verify_camilladsp_notices(
    root: Path,
    expected_commit: str,
    expected_version: str,
    explicit_dir: str | Path | None = None,
) -> Path:
    """Verify mandatory CamillaDSP license and source notice files."""
    if not expected_commit:
        raise ComplianceError(
            "Expected CamillaDSP commit must be specified via --camilladsp-commit "
            "or CAMILLADSP_COMMIT"
        )
    if not expected_version:
        raise ComplianceError(
            "Expected CamillaDSP version must be specified via --camilladsp-version "
            "or CAMILLADSP_REPORTED_VERSION"
        )

    notice_dir = find_camilladsp_notice_dir(root, explicit=explicit_dir)
    for filename in REQUIRED_CAMILLADSP_NOTICES:
        notice_path = notice_dir / filename
        if not notice_path.is_file():
            raise ComplianceError(f"Missing mandatory CamillaDSP notice: {notice_path}")
        content = notice_path.read_text(encoding="utf-8")
        if not content.strip():
            raise ComplianceError(f"Empty mandatory CamillaDSP notice: {notice_path}")

    source_path = notice_dir / "SOURCE.txt"
    source_text = source_path.read_text(encoding="utf-8")
    if expected_commit not in source_text:
        raise ComplianceError(
            f"{source_path} does not contain expected CamillaDSP commit {expected_commit!r}"
        )
    if expected_version not in source_text:
        raise ComplianceError(
            f"{source_path} does not contain expected CamillaDSP version {expected_version!r}"
        )
    archive_match = re.search(
        r"^Corresponding source archive:\s*(\S+\.tar\.(?:gz|xz|zst))\s*$",
        source_text,
        re.MULTILINE,
    )
    if not archive_match:
        raise ComplianceError(
            f"{source_path} is missing 'Corresponding source archive:' metadata"
        )
    sha_match = re.search(
        r"^Corresponding source SHA-256:\s*([0-9a-fA-F]{64})\s*$",
        source_text,
        re.MULTILINE,
    )
    if not sha_match:
        raise ComplianceError(
            f"{source_path} is missing valid 64-hex 'Corresponding source SHA-256:' metadata"
        )

    cdsp_rust_notices_path = notice_dir / "RUST_CRATES.txt"
    cdsp_rust_notices_text = cdsp_rust_notices_path.read_text(encoding="utf-8")
    if not cdsp_rust_notices_text.startswith(CAMILLADSP_RUST_NOTICES_HEADER):
        raise ComplianceError(
            f"{cdsp_rust_notices_path} is missing expected CamillaDSP notice header "
            f"{CAMILLADSP_RUST_NOTICES_HEADER!r}"
        )
    if "SECTION 1: RESOLVED THIRD-PARTY CRATE INVENTORY" not in cdsp_rust_notices_text:
        raise ComplianceError(
            f"{cdsp_rust_notices_path} is missing resolved crate inventory section"
        )
    if not re.search(r"^- [A-Za-z0-9_.-]+ [0-9][^\s]*$", cdsp_rust_notices_text, re.MULTILINE):
        raise ComplianceError(
            f"{cdsp_rust_notices_path} contains no resolved third-party crate entries"
        )

    return notice_dir


def verify_metainfo(
    root: Path,
    expected_license: str = DEFAULT_EXPECTED_LICENSE,
    explicit_metainfo: str | Path | None = None,
    *,
    flatpak: bool = False,
) -> Path:
    """Verify AppStream metainfo.xml declares the expected license fields."""
    root_resolved = root.resolve()
    if explicit_metainfo is not None:
        metainfo_path = resolve_under_root(root_resolved, explicit_metainfo)
    elif flatpak:
        metainfo_path = None
        for rel in FLATPAK_METAINFO_REL_PATHS:
            candidate = root_resolved / rel
            if candidate.is_file():
                metainfo_path = candidate
                break
        if metainfo_path is None:
            raise ComplianceError(
                f"Missing AppStream metainfo file under {root_resolved} "
                f"(checked {', '.join(str(p) for p in FLATPAK_METAINFO_REL_PATHS)})"
            )
    else:
        metainfo_path = root_resolved / METAINFO_REL_PATH
    if not metainfo_path.is_file():
        raise ComplianceError(f"Missing AppStream metainfo file: {metainfo_path}")

    try:
        tree = ET.parse(metainfo_path)
    except ET.ParseError as exc:
        raise ComplianceError(
            f"Malformed AppStream metainfo XML in {metainfo_path}: {exc}"
        ) from exc

    component = tree.getroot()
    metadata_el = component.find("metadata_license")
    if metadata_el is None or not (metadata_el.text or "").strip():
        raise ComplianceError(
            f"Missing or empty <metadata_license> in {metainfo_path}"
        )

    project_el = component.find("project_license")
    if project_el is None or not (project_el.text or "").strip():
        raise ComplianceError(
            f"Missing or empty <project_license> in {metainfo_path}"
        )

    actual_license = project_el.text.strip()
    if actual_license != expected_license:
        raise ComplianceError(
            f"Unexpected <project_license> in {metainfo_path}: "
            f"got {actual_license!r}, expected {expected_license!r}"
        )

    return metainfo_path


def find_rust_notices(
    root: Path,
    explicit: str | Path | None = None,
    *,
    flatpak: bool = False,
) -> Path:
    """Locate the installed Rust third-party crate notices file under root."""
    root_resolved = root.resolve()
    if explicit is not None:
        candidate = resolve_under_root(root_resolved, explicit)
        if not candidate.is_file():
            raise ComplianceError(f"Missing Rust third-party notice file: {candidate}")
        return candidate

    search_paths = FLATPAK_RUST_NOTICES_PATHS if flatpak else DEFAULT_RUST_NOTICES_PATHS
    for rel in search_paths:
        candidate = root_resolved / rel
        if candidate.is_file():
            return candidate

    raise ComplianceError(
        f"Missing Rust third-party notice file under {root_resolved} "
        f"(checked {', '.join(str(p) for p in search_paths)})"
    )


def verify_rust_notices(
    root: Path,
    explicit_notices: str | Path | None = None,
    *,
    flatpak: bool = False,
) -> Path:
    """Verify the installed Rust third-party crate notice bundle exists and is non-empty."""
    notice_path = find_rust_notices(root, explicit=explicit_notices, flatpak=flatpak)
    content = notice_path.read_text(encoding="utf-8")
    if not content.strip():
        raise ComplianceError(f"Empty Rust third-party notice file: {notice_path}")
    if RUST_NOTICES_HEADER not in content:
        raise ComplianceError(
            f"Rust third-party notice file is missing expected header: {notice_path}"
        )
    return notice_path


def find_license_dir(
    root: Path,
    explicit: str | Path | None = None,
    *,
    flatpak: bool = False,
) -> Path:
    """Locate the installed LumaCinema license notice directory under root."""
    root_resolved = root.resolve()
    if explicit is not None:
        candidate = resolve_under_root(root_resolved, explicit)
        if not candidate.is_dir():
            raise ComplianceError(f"Missing LumaCinema license directory: {candidate}")
        return candidate

    search_dirs = FLATPAK_LICENSE_DIRS if flatpak else DEFAULT_LICENSE_DIRS
    for rel in search_dirs:
        candidate = root_resolved / rel
        if candidate.is_dir():
            return candidate

    raise ComplianceError(
        f"Missing LumaCinema license directory under {root_resolved} "
        f"(checked {', '.join(str(p) for p in search_dirs)})"
    )


def verify_license_files(
    root: Path,
    explicit_dir: str | Path | None = None,
    *,
    flatpak: bool = False,
) -> Path:
    """Verify mandatory LumaCinema upstream and LGPL license texts exist and are non-empty."""
    license_dir = find_license_dir(root, explicit=explicit_dir, flatpak=flatpak)
    for filename in REQUIRED_LICENSE_FILES:
        license_path = license_dir / filename
        if not license_path.is_file():
            raise ComplianceError(f"Missing mandatory license file: {license_path}")
        content = license_path.read_text(encoding="utf-8")
        if not content.strip():
            raise ComplianceError(f"Empty mandatory license file: {license_path}")
    return license_dir


def verify_package_tree(
    root: Path,
    *,
    camilladsp_version: str = "",
    camilladsp_commit: str = "",
    expected_license: str = DEFAULT_EXPECTED_LICENSE,
    helper_lib: str | Path | None = None,
    require_native_helper: bool = False,
    camilladsp_bin: str | Path | None = None,
    camilladsp_notice_dir: str | Path | None = None,
    metainfo: str | Path | None = None,
    rust_notices: str | Path | None = None,
    license_dir: str | Path | None = None,
    ld_library_path: str | None = None,
    flatpak: bool = False,
    allow_missing_camilladsp: bool = False,
) -> dict[str, str]:
    """Run all compliance checks against an installed or extracted package tree."""
    if not root.is_dir():
        raise ComplianceError(f"Package root directory does not exist: {root}")

    helper_path = verify_helper_lib(
        root,
        explicit=helper_lib,
        required=require_native_helper or (helper_lib is not None),
        flatpak=flatpak,
    )
    skip_camilladsp = (
        (flatpak or allow_missing_camilladsp)
        and camilladsp_bin is None
        and camilladsp_notice_dir is None
    )
    if skip_camilladsp:
        cdsp_bin_str = "absent"
        reported_version = "absent"
        notice_dir_str = "absent"
    else:
        cdsp_bin, reported_version = verify_camilladsp_binary(
            root,
            expected_version=camilladsp_version,
            explicit_bin=camilladsp_bin,
            ld_library_path=ld_library_path,
        )
        notice_dir = verify_camilladsp_notices(
            root,
            expected_commit=camilladsp_commit,
            expected_version=camilladsp_version,
            explicit_dir=camilladsp_notice_dir,
        )
        cdsp_bin_str = str(cdsp_bin)
        notice_dir_str = str(notice_dir)

    metainfo_path = verify_metainfo(
        root,
        expected_license=expected_license,
        explicit_metainfo=metainfo,
        flatpak=flatpak,
    )
    rust_notices_path = verify_rust_notices(
        root,
        explicit_notices=rust_notices,
        flatpak=flatpak,
    )
    result = {
        "helper_lib": str(helper_path) if helper_path is not None else "absent",
        "camilladsp_bin": cdsp_bin_str,
        "camilladsp_version": reported_version,
        "camilladsp_notice_dir": notice_dir_str,
        "metainfo": str(metainfo_path),
        "rust_notices": str(rust_notices_path),
    }
    if flatpak or license_dir is not None:
        verified_license_dir = verify_license_files(
            root,
            explicit_dir=license_dir,
            flatpak=flatpak,
        )
        result["license_dir"] = str(verified_license_dir)
    return result


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "root",
        type=Path,
        help="Installed package root (e.g. /) or extracted package tree (e.g. squashfs-root)",
    )
    parser.add_argument(
        "--camilladsp-version",
        default=os.environ.get("CAMILLADSP_REPORTED_VERSION", ""),
        help="Expected substring in luma-camilladsp --version and SOURCE.txt (default: $CAMILLADSP_REPORTED_VERSION)",
    )
    parser.add_argument(
        "--camilladsp-commit",
        default=os.environ.get("CAMILLADSP_COMMIT", ""),
        help="Expected pinned commit SHA in SOURCE.txt (default: $CAMILLADSP_COMMIT)",
    )
    parser.add_argument(
        "--expected-license",
        default=DEFAULT_EXPECTED_LICENSE,
        help=f"Expected <project_license> value in metainfo.xml (default: {DEFAULT_EXPECTED_LICENSE!r})",
    )
    parser.add_argument(
        "--helper-lib",
        default=None,
        help="Optional explicit path to libluma-placebo-libav.so.1",
    )
    parser.add_argument(
        "--require-native-helper",
        action="store_true",
        default=False,
        help="Require frozen opt-in libluma-placebo-libav.so.1 helper library to be present and ELF-valid",
    )
    parser.add_argument(
        "--camilladsp-bin",
        default=None,
        help="Optional explicit path to luma-camilladsp",
    )
    parser.add_argument(
        "--camilladsp-notice-dir",
        default=None,
        help="Optional explicit path to CamillaDSP notice directory",
    )
    parser.add_argument(
        "--metainfo",
        default=None,
        help="Optional explicit path to io.github.buguj23.LumaCinema.metainfo.xml",
    )
    parser.add_argument(
        "--rust-notices",
        default=None,
        help="Optional explicit path to RUST_CRATES.txt third-party notice bundle",
    )
    parser.add_argument(
        "--license-dir",
        default=None,
        help="Optional explicit path to LumaCinema license directory containing UPSTREAM_LICENSES.md and LGPL texts",
    )
    parser.add_argument(
        "--flatpak",
        action="store_true",
        default=False,
        help="Verify a Flatpak /app tree (allows omitting CamillaDSP and checks UPSTREAM_LICENSES.md and LGPL texts)",
    )
    parser.add_argument(
        "--allow-missing-camilladsp",
        action="store_true",
        default=False,
        help="Allow omitting bundled luma-camilladsp binary and notices",
    )
    parser.add_argument(
        "--ld-library-path",
        default=None,
        help="Optional extra LD_LIBRARY_PATH entry when executing luma-camilladsp --version",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        result = verify_package_tree(
            args.root,
            camilladsp_version=args.camilladsp_version,
            camilladsp_commit=args.camilladsp_commit,
            expected_license=args.expected_license,
            helper_lib=args.helper_lib,
            require_native_helper=args.require_native_helper,
            camilladsp_bin=args.camilladsp_bin,
            camilladsp_notice_dir=args.camilladsp_notice_dir,
            metainfo=args.metainfo,
            rust_notices=args.rust_notices,
            license_dir=args.license_dir,
            ld_library_path=args.ld_library_path,
            flatpak=args.flatpak,
            allow_missing_camilladsp=args.allow_missing_camilladsp,
        )
    except ComplianceError as exc:
        print(f"[FAIL] Package compliance verification failed: {exc}", file=sys.stderr)
        return 1

    extra = f" license_dir={result['license_dir']}" if "license_dir" in result else ""
    print(
        "[OK] Package compliance verified: "
        f"helper={result['helper_lib']} "
        f"camilladsp={result['camilladsp_bin']} ({result['camilladsp_version']}) "
        f"notices={result['camilladsp_notice_dir']} "
        f"metainfo={result['metainfo']} "
        f"rust_notices={result['rust_notices']}"
        f"{extra}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
