#!/usr/bin/env python3
"""Generate and verify deterministic third-party Rust crate license notices from hub/Cargo.lock."""

from __future__ import annotations

import argparse
from collections import OrderedDict
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import tomllib


REPO_ROOT = Path(__file__).resolve().parent.parent.parent
DEFAULT_MANIFEST = REPO_ROOT / "hub/Cargo.toml"
DEFAULT_LOCKFILE = REPO_ROOT / "hub/Cargo.lock"
DEFAULT_OUTPUT = REPO_ROOT / "LICENSES/THIRD_PARTY/RUST_CRATES.txt"

NOTICE_HEADER = "LumaCinema Third-Party Rust Crate License Notices (luma-hub)"
LICENSE_FILE_PREFIXES = ("LICENSE", "COPYING", "COPYRIGHT", "NOTICE")


def run_cargo_metadata(manifest_path: Path, *, offline: bool = False) -> dict:
    """Invoke `cargo metadata --locked` and return parsed JSON."""
    cmd = [
        "cargo",
        "metadata",
        "--locked",
        "--format-version",
        "1",
        "--manifest-path",
        str(manifest_path),
    ]
    if offline:
        cmd.append("--offline")
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        raise RuntimeError(
            f"cargo metadata failed (exit {proc.returncode}): {proc.stderr.strip()}"
        )
    return json.loads(proc.stdout)


def normalize_text(raw: str) -> str:
    """Normalize line endings and trailing line whitespace deterministically."""
    lines = [line.rstrip() for line in raw.replace("\r\n", "\n").replace("\r", "\n").split("\n")]
    while lines and not lines[0]:
        lines.pop(0)
    while lines and not lines[-1]:
        lines.pop()
    return "\n".join(lines)


def find_crate_license_files(manifest_path: Path) -> list[Path]:
    """Return sorted license/copyright/notice files from a crate's manifest directory."""
    crate_dir = manifest_path.parent
    if not crate_dir.is_dir():
        return []
    found: list[Path] = []
    for entry in sorted(crate_dir.iterdir(), key=lambda p: p.name):
        if not entry.is_file():
            continue
        upper = entry.name.upper()
        if upper.startswith(LICENSE_FILE_PREFIXES):
            found.append(entry)
    return found


def render_notices(metadata: dict) -> str:
    """Render a deterministic, human-auditable notice bundle from cargo metadata."""
    packages = metadata.get("packages", [])
    third_party = sorted(
        (pkg for pkg in packages if pkg.get("source") is not None),
        key=lambda pkg: (pkg["name"], pkg["version"]),
    )
    if not third_party:
        raise ValueError("No third-party crates found in cargo metadata")

    distinct_expressions = sorted(
        {
            (pkg.get("license") or f"License-File: {pkg.get('license_file') or 'UNKNOWN'}").strip()
            for pkg in third_party
        }
    )

    # Map sha256(normalized_text) -> {"id": "TEXT-001", "text": str, "crates": list[tuple[str, str, str]]}
    unique_texts: OrderedDict[str, dict] = OrderedDict()
    crate_entries: list[dict] = []

    for pkg in third_party:
        name = pkg["name"]
        version = pkg["version"]
        license_expr = (
            pkg.get("license") or f"License-File: {pkg.get('license_file') or 'UNKNOWN'}"
        ).strip()
        repository = (pkg.get("repository") or pkg.get("homepage") or "N/A").strip()
        authors = [a.strip() for a in (pkg.get("authors") or []) if a and a.strip()]
        manifest_path = Path(pkg["manifest_path"])

        text_refs: list[str] = []
        for lic_file in find_crate_license_files(manifest_path):
            raw_text = lic_file.read_text(encoding="utf-8", errors="replace")
            normalized = normalize_text(raw_text)
            if not normalized:
                continue
            digest = hashlib.sha256(normalized.encode("utf-8")).hexdigest()
            if digest not in unique_texts:
                text_id = f"TEXT-{len(unique_texts) + 1:03d}"
                unique_texts[digest] = {
                    "id": text_id,
                    "text": normalized,
                    "crates": [],
                }
            ref = unique_texts[digest]["id"]
            if ref not in text_refs:
                text_refs.append(ref)
            crate_label = f"{name} {version} ({lic_file.name})"
            if crate_label not in unique_texts[digest]["crates"]:
                unique_texts[digest]["crates"].append(crate_label)

        crate_entries.append(
            {
                "name": name,
                "version": version,
                "license": license_expr,
                "repository": repository,
                "authors": authors,
                "text_refs": text_refs,
            }
        )

    out: list[str] = [
        NOTICE_HEADER,
        "=" * len(NOTICE_HEADER),
        "",
        "Generated deterministically by packaging/ci/generate-rust-notices.py from hub/Cargo.lock.",
        f"Resolved third-party crates: {len(crate_entries)}",
        f"Unique license/notice texts: {len(unique_texts)}",
        "",
        "Distinct SPDX license expressions across resolved crates:",
    ]
    for expr in distinct_expressions:
        out.append(f"  - {expr}")

    out.extend(
        [
            "",
            "================================================================================",
            "SECTION 1: RESOLVED THIRD-PARTY CRATE INVENTORY",
            "================================================================================",
            "",
        ]
    )

    for entry in crate_entries:
        refs_display = ", ".join(entry["text_refs"]) if entry["text_refs"] else "SPDX-only (no license file in crate archive)"
        authors_display = ", ".join(entry["authors"]) if entry["authors"] else "Not specified in Cargo.toml"
        out.append(f"- {entry['name']} {entry['version']}")
        out.append(f"  License:      {entry['license']}")
        out.append(f"  Repository:   {entry['repository']}")
        out.append(f"  Authors:      {authors_display}")
        out.append(f"  Notice Texts: {refs_display}")

    out.extend(
        [
            "",
            "================================================================================",
            "SECTION 2: VERBATIM LICENSE AND NOTICE TEXTS (DEDUPLICATED)",
            "================================================================================",
        ]
    )

    for record in unique_texts.values():
        out.extend(
            [
                "",
                "--------------------------------------------------------------------------------",
                f"[{record['id']}] Applies to ({len(record['crates'])} file(s)):",
            ]
        )
        for crate_label in record["crates"]:
            out.append(f"  * {crate_label}")
        out.extend(
            [
                "--------------------------------------------------------------------------------",
                record["text"],
            ]
        )

    out.append("")
    return "\n".join(out)


def parse_lockfile_third_party_crates(lockfile_path: Path) -> list[tuple[str, str]]:
    """Return sorted (name, version) tuples for all third-party crates in Cargo.lock."""
    data = tomllib.loads(lockfile_path.read_text(encoding="utf-8"))
    crates = sorted(
        (pkg["name"], pkg["version"])
        for pkg in data.get("package", [])
        if pkg.get("source") is not None
    )
    return crates


def parse_notice_inventory_crates(notice_text: str) -> list[tuple[str, str]]:
    """Extract sorted (name, version) tuples from SECTION 1 of a generated notice file."""
    crates: list[tuple[str, str]] = []
    in_inventory = False
    for line in notice_text.splitlines():
        if line == "SECTION 1: RESOLVED THIRD-PARTY CRATE INVENTORY":
            in_inventory = True
            continue
        if line == "SECTION 2: VERBATIM LICENSE AND NOTICE TEXTS (DEDUPLICATED)":
            break
        if in_inventory:
            match = re.fullmatch(r"- ([A-Za-z0-9_.-]+) ([0-9][^\s]*)", line)
            if match:
                crates.append((match.group(1), match.group(2)))
    return sorted(crates)


def check_lockfile_consistency(lockfile_path: Path, notice_path: Path) -> list[str]:
    """Compare third-party crate list in Cargo.lock against the committed notice file."""
    if not notice_path.is_file():
        return [f"Missing Rust third-party notice file: {notice_path}"]
    notice_text = notice_path.read_text(encoding="utf-8")
    if not notice_text.startswith(NOTICE_HEADER):
        return [f"Invalid notice header in {notice_path}"]

    lock_crates = set(parse_lockfile_third_party_crates(lockfile_path))
    notice_crates = set(parse_notice_inventory_crates(notice_text))
    errors: list[str] = []
    missing = sorted(lock_crates - notice_crates)
    extra = sorted(notice_crates - lock_crates)
    if missing:
        sample = ", ".join(f"{n} {v}" for n, v in missing[:10])
        errors.append(
            f"{len(missing)} crate(s) in {lockfile_path.name} missing from {notice_path.name}: {sample}"
        )
    if extra:
        sample = ", ".join(f"{n} {v}" for n, v in extra[:10])
        errors.append(
            f"{len(extra)} stale crate(s) in {notice_path.name} not in {lockfile_path.name}: {sample}"
        )
    return errors


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--manifest-path",
        type=Path,
        default=DEFAULT_MANIFEST,
        help=f"Path to hub Cargo.toml (default: {DEFAULT_MANIFEST})",
    )
    parser.add_argument(
        "--lockfile",
        type=Path,
        default=DEFAULT_LOCKFILE,
        help=f"Path to hub Cargo.lock for --check-lockfile-only (default: {DEFAULT_LOCKFILE})",
    )
    parser.add_argument(
        "--output",
        type=Path,
        default=DEFAULT_OUTPUT,
        help=f"Output notice file path (default: {DEFAULT_OUTPUT})",
    )
    parser.add_argument(
        "--metadata-json",
        type=Path,
        default=None,
        help="Optional pre-generated `cargo metadata --format-version 1` JSON file",
    )
    parser.add_argument(
        "--offline",
        action="store_true",
        help="Pass --offline to `cargo metadata --locked`",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Fail non-zero if --output is missing or differs from freshly generated notices",
    )
    parser.add_argument(
        "--check-lockfile-only",
        action="store_true",
        help="Verify --output covers every third-party crate in Cargo.lock without invoking cargo",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    if args.check_lockfile_only:
        errors = check_lockfile_consistency(args.lockfile, args.output)
        if errors:
            for err in errors:
                print(f"[FAIL] {err}", file=sys.stderr)
            print(
                "Regenerate with: python3 packaging/ci/generate-rust-notices.py",
                file=sys.stderr,
            )
            return 1
        lock_crates = parse_lockfile_third_party_crates(args.lockfile)
        print(
            f"[OK] {args.output} matches all {len(lock_crates)} third-party crates in {args.lockfile}"
        )
        return 0

    try:
        if args.metadata_json is not None:
            metadata = json.loads(args.metadata_json.read_text(encoding="utf-8"))
        else:
            metadata = run_cargo_metadata(args.manifest_path, offline=args.offline)
        rendered = render_notices(metadata)
    except (OSError, ValueError, RuntimeError, json.JSONDecodeError) as exc:
        print(f"[FAIL] Rust notice generation failed: {exc}", file=sys.stderr)
        return 1

    if args.check:
        if not args.output.is_file():
            print(
                f"[FAIL] Missing Rust third-party notice file: {args.output}\n"
                "Regenerate with: python3 packaging/ci/generate-rust-notices.py",
                file=sys.stderr,
            )
            return 1
        existing = args.output.read_text(encoding="utf-8")
        if existing != rendered:
            print(
                f"[FAIL] {args.output} is out of date with {args.manifest_path.parent / 'Cargo.lock'}.\n"
                "Regenerate with: python3 packaging/ci/generate-rust-notices.py",
                file=sys.stderr,
            )
            return 1
        print(f"[OK] {args.output} is up to date and byte-for-byte deterministic")
        return 0

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(rendered, encoding="utf-8")
    crate_count = len(parse_notice_inventory_crates(rendered))
    print(f"[OK] Generated {args.output} covering {crate_count} third-party Rust crates")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
