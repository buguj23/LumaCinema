#!/usr/bin/env python3
"""Create a deterministic corresponding source archive for bundled CamillaDSP."""

from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import sys
import tarfile


EXCLUDED_TOP_LEVEL_DIRS = {".git", "target"}
REQUIRED_SOURCE_FILES = (
    "Cargo.toml",
    "Cargo.lock",
    "LICENSE_MPL2.0.txt",
    "LICENSE_GLPv3.txt",
    ".cargo/config.toml",
)
DEFAULT_UPSTREAM_REPO = "https://github.com/HEnquist/camilladsp"
DEFAULT_BUILD_COMMAND = "cargo build --locked --offline --release --features pipewire-backend"


def render_build_instructions(
    *,
    tag: str,
    commit: str,
    reported_version: str,
    upstream_repo: str = DEFAULT_UPSTREAM_REPO,
    build_command: str = DEFAULT_BUILD_COMMAND,
) -> str:
    """Render deterministic offline rebuild instructions for the archived source tree."""
    return (
        "CamillaDSP Corresponding Source Archive — Offline Build Instructions\n"
        "====================================================================\n"
        "\n"
        f"Upstream repository: {upstream_repo}\n"
        f"Upstream git tag:    {tag}\n"
        f"Pinned commit SHA:   {commit}\n"
        f"Reported --version:  {reported_version}\n"
        "\n"
        "Contents:\n"
        "  - Full pinned upstream CamillaDSP source tree (excluding .git and target/)\n"
        "  - Exact Cargo.lock used to build luma-camilladsp\n"
        "  - Vendored third-party Rust crate sources under vendor/ with .cargo/config.toml\n"
        "  - Upstream license texts: LICENSE_MPL2.0.txt and LICENSE_GLPv3.txt\n"
        "\n"
        "Build Dependencies (Ubuntu/Debian example):\n"
        "  pkg-config libasound2-dev libpipewire-0.3-dev libclang-dev clang rustc cargo\n"
        "\n"
        "Offline Rebuild Command:\n"
        f"  {build_command}\n"
        "\n"
        "Output Binary:\n"
        "  target/release/camilladsp (packaged by LumaCinema as luma-camilladsp)\n"
    )


def default_archive_name(tag: str, commit: str) -> str:
    """Return the canonical corresponding source archive filename."""
    short_sha = commit[:12]
    return f"camilladsp-{tag}-{short_sha}-vendored-src.tar.gz"


def validate_source_tree(src_dir: Path) -> None:
    """Fail closed if required CamillaDSP source, lockfile, license, or vendor files are absent."""
    if not src_dir.is_dir():
        raise ValueError(f"CamillaDSP source directory does not exist: {src_dir}")
    for rel in REQUIRED_SOURCE_FILES:
        candidate = src_dir / rel
        if not candidate.is_file() or candidate.stat().st_size == 0:
            raise ValueError(f"Missing or empty required source file: {candidate}")
    vendor_dir = src_dir / "vendor"
    if not vendor_dir.is_dir() or not any(vendor_dir.iterdir()):
        raise ValueError(f"Missing or empty cargo vendor directory: {vendor_dir}")


def _iter_source_entries(src_dir: Path) -> list[Path]:
    """Collect all files and symlinks in deterministic sorted order, excluding .git/ and target/."""
    entries: list[Path] = []
    for root, dirs, files in os.walk(src_dir, topdown=True, followlinks=False):
        root_path = Path(root)
        rel_root = root_path.relative_to(src_dir)
        if rel_root == Path("."):
            dirs[:] = sorted(d for d in dirs if d not in EXCLUDED_TOP_LEVEL_DIRS)
        else:
            dirs.sort()
        for name in sorted(files):
            entries.append(root_path / name)
        # Include symlinks pointing to directories if any exist
        for name in list(dirs):
            candidate = root_path / name
            if candidate.is_symlink():
                entries.append(candidate)
                dirs.remove(name)
    entries.sort(key=lambda p: p.relative_to(src_dir).as_posix())
    return entries


def create_deterministic_archive(
    src_dir: Path,
    output_path: Path,
    *,
    tag: str,
    commit: str,
    reported_version: str,
    upstream_repo: str = DEFAULT_UPSTREAM_REPO,
    build_command: str = DEFAULT_BUILD_COMMAND,
    mtime: int = 0,
) -> dict[str, str]:
    """Build a reproducible .tar.gz corresponding source archive and return its metadata."""
    validate_source_tree(src_dir)
    root_prefix = f"camilladsp-{tag}-{commit[:12]}"
    instructions_bytes = render_build_instructions(
        tag=tag,
        commit=commit,
        reported_version=reported_version,
        upstream_repo=upstream_repo,
        build_command=build_command,
    ).encode("utf-8")

    output_path.parent.mkdir(parents=True, exist_ok=True)
    entries = _iter_source_entries(src_dir)

    with output_path.open("wb") as raw_fh:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw_fh, mtime=mtime) as gz_fh:
            with tarfile.open(fileobj=gz_fh, mode="w", format=tarfile.PAX_FORMAT) as tar:
                # Add BUILD_INSTRUCTIONS.txt deterministically at the archive root.
                instr_info = tarfile.TarInfo(name=f"{root_prefix}/BUILD_INSTRUCTIONS.txt")
                instr_info.size = len(instructions_bytes)
                instr_info.mode = 0o644
                instr_info.mtime = mtime
                instr_info.uid = 0
                instr_info.gid = 0
                instr_info.uname = ""
                instr_info.gname = ""
                tar.addfile(instr_info, io.BytesIO(instructions_bytes))

                for entry in entries:
                    rel_posix = entry.relative_to(src_dir).as_posix()
                    arcname = f"{root_prefix}/{rel_posix}"
                    info = tar.gettarinfo(str(entry), arcname=arcname)
                    info.mtime = mtime
                    info.uid = 0
                    info.gid = 0
                    info.uname = ""
                    info.gname = ""
                    if info.isfile():
                        info.mode = 0o755 if (info.mode & 0o111) else 0o644
                        with entry.open("rb") as entry_fh:
                            tar.addfile(info, entry_fh)
                    elif info.issym():
                        tar.addfile(info)

    sha256 = hashlib.sha256(output_path.read_bytes()).hexdigest()
    return {
        "archive_name": output_path.name,
        "archive_path": str(output_path),
        "sha256": sha256,
        "tag": tag,
        "commit": commit,
        "reported_version": reported_version,
    }


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--src-dir",
        type=Path,
        required=True,
        help="Path to pinned CamillaDSP source checkout containing vendor/ and .cargo/config.toml",
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        required=True,
        help="Directory where the deterministic .tar.gz archive will be written",
    )
    parser.add_argument("--tag", required=True, help="Upstream CamillaDSP git tag (e.g. v4.1.0)")
    parser.add_argument("--commit", required=True, help="Pinned CamillaDSP git commit SHA")
    parser.add_argument(
        "--reported-version",
        required=True,
        help="Version reported by luma-camilladsp --version (e.g. 4.1.0-alpha.1)",
    )
    parser.add_argument(
        "--json-output",
        type=Path,
        default=None,
        help="Optional path to write archive metadata JSON (archive_name, sha256, etc.)",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    archive_path = args.output_dir / default_archive_name(args.tag, args.commit)
    try:
        meta = create_deterministic_archive(
            args.src_dir,
            archive_path,
            tag=args.tag,
            commit=args.commit,
            reported_version=args.reported_version,
        )
    except (OSError, ValueError) as exc:
        print(f"[FAIL] CamillaDSP source archive creation failed: {exc}", file=sys.stderr)
        return 1

    if args.json_output is not None:
        args.json_output.parent.mkdir(parents=True, exist_ok=True)
        args.json_output.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")

    print(f"[OK] Created {meta['archive_path']} (sha256={meta['sha256']})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
