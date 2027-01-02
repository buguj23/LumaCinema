#!/usr/bin/env python3
"""Generate and verify deterministic multi-component third-party Rust crate license notices."""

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
DEFAULT_CAMILLADSP_LOCKFILE = REPO_ROOT / "packaging/ci/camilladsp-Cargo.lock"
DEFAULT_OUTPUT = REPO_ROOT / "LICENSES/THIRD_PARTY/RUST_CRATES.txt"

DEFAULT_COMPONENTS: tuple[tuple[str, Path], ...] = (
    ("luma-hub", DEFAULT_MANIFEST),
    ("luma-camilladsp", DEFAULT_CAMILLADSP_LOCKFILE),
)
DEFAULT_LOCKFILE_COMPONENTS: tuple[tuple[str, Path], ...] = (
    ("luma-hub", DEFAULT_LOCKFILE),
    ("luma-camilladsp", DEFAULT_CAMILLADSP_LOCKFILE),
)

NOTICE_HEADER = "LumaCinema Third-Party Rust Crate License Notices"
LICENSE_FILE_PREFIXES = ("LICENSE", "COPYING", "COPYRIGHT", "NOTICE")


def parse_component_spec(spec: str, *, default_name: str | None = None) -> tuple[str, Path]:
    """Parse `<name>:<path>` (or bare `<path>` when default_name is given)."""
    if ":" in spec:
        name, raw_path = spec.split(":", 1)
        name = name.strip()
        raw_path = raw_path.strip()
        if name and raw_path:
            return name, Path(raw_path)
    if default_name is not None and spec.strip():
        return default_name, Path(spec.strip())
    raise ValueError(f"Invalid component specification {spec!r}; expected '<name>:<path>'")


def run_cargo_metadata(manifest_path: Path, *, offline: bool = False) -> dict:
    """Invoke `cargo metadata --locked` and return parsed JSON."""
    cmd = [
        "cargo",
        "metadata",
        "--locked",
        "--all-features",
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


def render_multi_notices(
    components_metadata: list[tuple[str, dict]],
    *,
    header: str = NOTICE_HEADER,
    source_label: str | None = None,
) -> str:
    """Render a deterministic, human-auditable notice bundle from one or more components."""
    if not components_metadata:
        raise ValueError("No components provided to render_multi_notices")

    merged: dict[tuple[str, str], dict] = {}
    component_names: set[str] = set()

    for component_name, metadata in sorted(components_metadata, key=lambda item: item[0]):
        component_names.add(component_name)
        packages = metadata.get("packages", [])
        third_party = sorted(
            (pkg for pkg in packages if pkg.get("source") is not None),
            key=lambda pkg: (pkg["name"], pkg["version"]),
        )
        for pkg in third_party:
            key = (pkg["name"], pkg["version"])
            license_expr = (
                pkg.get("license") or f"License-File: {pkg.get('license_file') or 'UNKNOWN'}"
            ).strip()
            repository = (pkg.get("repository") or pkg.get("homepage") or "N/A").strip()
            authors = [a.strip() for a in (pkg.get("authors") or []) if a and a.strip()]
            manifest_path = Path(pkg["manifest_path"])

            if key not in merged:
                merged[key] = {
                    "name": pkg["name"],
                    "version": pkg["version"],
                    "components": {component_name},
                    "license": license_expr,
                    "repository": repository,
                    "authors": authors,
                    "manifest_paths": [manifest_path],
                }
            else:
                merged[key]["components"].add(component_name)
                if manifest_path not in merged[key]["manifest_paths"]:
                    merged[key]["manifest_paths"].append(manifest_path)
                if merged[key]["repository"] == "N/A" and repository != "N/A":
                    merged[key]["repository"] = repository
                if not merged[key]["authors"] and authors:
                    merged[key]["authors"] = authors

    if not merged:
        raise ValueError("No third-party crates found in cargo metadata")

    sorted_keys = sorted(merged.keys())
    distinct_expressions = sorted({merged[k]["license"] for k in sorted_keys})

    # Map sha256(normalized_text) -> {"id": "TEXT-001", "text": str, "crates": list[str]}
    unique_texts: OrderedDict[str, dict] = OrderedDict()
    crate_entries: list[dict] = []

    for key in sorted_keys:
        record = merged[key]
        name = record["name"]
        version = record["version"]
        text_refs: list[str] = []

        seen_lic_files: set[str] = set()
        for manifest_path in sorted(record["manifest_paths"], key=lambda p: str(p)):
            for lic_file in find_crate_license_files(manifest_path):
                if lic_file.name in seen_lic_files:
                    continue
                seen_lic_files.add(lic_file.name)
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
                "components": sorted(record["components"]),
                "license": record["license"],
                "repository": record["repository"],
                "authors": record["authors"],
                "text_refs": text_refs,
            }
        )

    sorted_components = ", ".join(sorted(component_names))
    resolved_header = header.strip() or NOTICE_HEADER
    out: list[str] = [
        resolved_header,
        "=" * len(resolved_header),
        "",
        "Generated deterministically by packaging/ci/generate-rust-notices.py.",
    ]
    if source_label and source_label.strip():
        out.append(f"Source: {source_label.strip()}")
    out.extend(
        [
            f"Components covered: {sorted_components}",
            f"Resolved third-party crates: {len(crate_entries)}",
            f"Unique license/notice texts: {len(unique_texts)}",
            "",
            "Distinct SPDX license expressions across resolved crates:",
        ]
    )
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
        refs_display = (
            ", ".join(entry["text_refs"])
            if entry["text_refs"]
            else "SPDX-only (no license file in crate archive)"
        )
        authors_display = (
            ", ".join(entry["authors"]) if entry["authors"] else "Not specified in Cargo.toml"
        )
        components_display = ", ".join(entry["components"])
        out.append(f"- {entry['name']} {entry['version']}")
        out.append(f"  Components:   {components_display}")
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


def render_notices(
    metadata: dict,
    *,
    component_name: str = "luma-hub",
    header: str = NOTICE_HEADER,
    source_label: str | None = None,
) -> str:
    """Backward-compatible single-component notice renderer."""
    return render_multi_notices(
        [(component_name, metadata)],
        header=header,
        source_label=source_label,
    )


def parse_lockfile_third_party_crates(lockfile_path: Path) -> list[tuple[str, str]]:
    """Return sorted (name, version) tuples for all third-party crates in Cargo.lock."""
    data = tomllib.loads(lockfile_path.read_text(encoding="utf-8"))
    crates = sorted(
        {
            (pkg["name"], pkg["version"])
            for pkg in data.get("package", [])
            if pkg.get("source") is not None
        }
    )
    return crates


def parse_notice_inventory(notice_text: str) -> dict[tuple[str, str], dict[str, object]]:
    """Extract crate metadata and owning components from SECTION 1 of a notice file."""
    inventory: dict[tuple[str, str], dict[str, object]] = {}
    in_inventory = False
    current_key: tuple[str, str] | None = None

    for line in notice_text.splitlines():
        if line == "SECTION 1: RESOLVED THIRD-PARTY CRATE INVENTORY":
            in_inventory = True
            continue
        if line == "SECTION 2: VERBATIM LICENSE AND NOTICE TEXTS (DEDUPLICATED)":
            break
        if not in_inventory:
            continue
        match = re.fullmatch(r"- ([A-Za-z0-9_.-]+) ([0-9][^\s]*)", line)
        if match:
            current_key = (match.group(1), match.group(2))
            inventory[current_key] = {
                "components": (),
                "license": "",
                "repository": "",
                "authors": "",
                "text_refs": (),
            }
            continue
        if current_key is None:
            continue
        if line.startswith("  Components:"):
            raw = line.split(":", 1)[1].strip()
            inventory[current_key]["components"] = tuple(
                sorted(part.strip() for part in raw.split(",") if part.strip())
            )
        elif line.startswith("  License:"):
            inventory[current_key]["license"] = line.split(":", 1)[1].strip()
        elif line.startswith("  Repository:"):
            inventory[current_key]["repository"] = line.split(":", 1)[1].strip()
        elif line.startswith("  Authors:"):
            inventory[current_key]["authors"] = line.split(":", 1)[1].strip()
        elif line.startswith("  Notice Texts:"):
            raw = line.split(":", 1)[1].strip()
            if raw.startswith("TEXT-"):
                inventory[current_key]["text_refs"] = tuple(
                    part.strip() for part in raw.split(",") if part.strip()
                )
    return inventory


def parse_notice_inventory_crates(notice_text: str) -> list[tuple[str, str]]:
    """Extract sorted (name, version) tuples from SECTION 1 of a generated notice file."""
    return sorted(parse_notice_inventory(notice_text).keys())


def parse_notice_text_ids(notice_text: str) -> set[str]:
    """Extract defined [TEXT-###] identifiers from SECTION 2 of a generated notice file."""
    ids: set[str] = set()
    in_section_2 = False
    for line in notice_text.splitlines():
        if line == "SECTION 2: VERBATIM LICENSE AND NOTICE TEXTS (DEDUPLICATED)":
            in_section_2 = True
            continue
        if in_section_2:
            match = re.match(r"^\[(TEXT-\d{3,})\] Applies to \(\d+ file\(s\)\):$", line)
            if match:
                ids.add(match.group(1))
    return ids


def check_lockfile_consistency(
    lockfiles: Path | list[tuple[str, Path]],
    notice_path: Path,
    *,
    expected_header: str = NOTICE_HEADER,
) -> list[str]:
    """Compare third-party crate list(s) in Cargo.lock file(s) against the committed notice file."""
    if not notice_path.is_file():
        return [f"Missing Rust third-party notice file: {notice_path}"]
    notice_text = notice_path.read_text(encoding="utf-8")
    if not notice_text.startswith(expected_header):
        return [f"Invalid notice header in {notice_path}"]

    inventory = parse_notice_inventory(notice_text)
    notice_crates = set(inventory.keys())
    errors: list[str] = []

    if isinstance(lockfiles, Path):
        lock_crates = set(parse_lockfile_third_party_crates(lockfiles))
        missing = sorted(lock_crates - notice_crates)
        extra = sorted(notice_crates - lock_crates)
        if missing:
            sample = ", ".join(f"{n} {v}" for n, v in missing[:10])
            errors.append(
                f"{len(missing)} crate(s) in {lockfiles.name} missing from {notice_path.name}: {sample}"
            )
        if extra:
            sample = ", ".join(f"{n} {v}" for n, v in extra[:10])
            errors.append(
                f"{len(extra)} stale crate(s) in {notice_path.name} not in {lockfiles.name}: {sample}"
            )
        return errors

    expected_components: dict[tuple[str, str], set[str]] = {}
    for component_name, lockfile_path in lockfiles:
        if not lockfile_path.is_file():
            errors.append(f"Missing Cargo.lock for component {component_name}: {lockfile_path}")
            continue
        for crate_key in parse_lockfile_third_party_crates(lockfile_path):
            expected_components.setdefault(crate_key, set()).add(component_name)

    if errors:
        return errors

    expected_crates = set(expected_components.keys())
    missing = sorted(expected_crates - notice_crates)
    extra = sorted(notice_crates - expected_crates)
    if missing:
        sample = ", ".join(f"{n} {v}" for n, v in missing[:10])
        errors.append(
            f"{len(missing)} crate(s) across lockfiles missing from {notice_path.name}: {sample}"
        )
    if extra:
        sample = ", ".join(f"{n} {v}" for n, v in extra[:10])
        errors.append(
            f"{len(extra)} stale crate(s) in {notice_path.name} not present in configured lockfiles: {sample}"
        )

    mismatched_owners: list[str] = []
    for crate_key in sorted(expected_crates & notice_crates):
        expected_tuple = tuple(sorted(expected_components[crate_key]))
        actual_tuple = inventory[crate_key]["components"]
        if actual_tuple != expected_tuple:
            mismatched_owners.append(
                f"{crate_key[0]} {crate_key[1]} (expected {expected_tuple}, found {actual_tuple})"
            )
    if mismatched_owners:
        sample = "; ".join(mismatched_owners[:5])
        errors.append(
            f"{len(mismatched_owners)} crate(s) have mismatched component ownership in {notice_path.name}: {sample}"
        )

    defined_text_ids = parse_notice_text_ids(notice_text)
    dangling_refs: list[str] = []
    for crate_key, entry in inventory.items():
        for ref in entry["text_refs"]:  # type: ignore[union-attr]
            if ref not in defined_text_ids:
                dangling_refs.append(f"{crate_key[0]} {crate_key[1]} -> {ref}")
    if dangling_refs:
        errors.append(
            f"{len(dangling_refs)} dangling TEXT references in {notice_path.name}: {', '.join(dangling_refs[:5])}"
        )

    return errors


def check_hybrid_components(
    manifest_metadata: list[tuple[str, dict]],
    lockfile_components: list[tuple[str, Path]],
    notice_path: Path,
    *,
    expected_header: str = NOTICE_HEADER,
) -> list[str]:
    """Verify full metadata fidelity for manifest components and lockfile parity for lock-only components."""
    if not notice_path.is_file():
        return [f"Missing Rust third-party notice file: {notice_path}"]
    notice_text = notice_path.read_text(encoding="utf-8")
    if not notice_text.startswith(expected_header):
        return [f"Invalid notice header in {notice_path}"]

    inventory = parse_notice_inventory(notice_text)
    errors: list[str] = []

    expected_components: dict[tuple[str, str], set[str]] = {}
    for component_name, metadata in manifest_metadata:
        for pkg in metadata.get("packages", []):
            if pkg.get("source") is None:
                continue
            key = (pkg["name"], pkg["version"])
            expected_components.setdefault(key, set()).add(component_name)
            if key not in inventory:
                continue
            entry = inventory[key]
            license_expr = (
                pkg.get("license") or f"License-File: {pkg.get('license_file') or 'UNKNOWN'}"
            ).strip()
            repository = (pkg.get("repository") or pkg.get("homepage") or "N/A").strip()
            authors_list = [a.strip() for a in (pkg.get("authors") or []) if a and a.strip()]
            authors_display = (
                ", ".join(authors_list) if authors_list else "Not specified in Cargo.toml"
            )
            if entry["license"] != license_expr:
                errors.append(
                    f"License drift for {key[0]} {key[1]}: expected {license_expr!r}, found {entry['license']!r}"
                )
            if entry["repository"] != repository:
                errors.append(
                    f"Repository drift for {key[0]} {key[1]}: expected {repository!r}, found {entry['repository']!r}"
                )
            if entry["authors"] != authors_display:
                errors.append(
                    f"Authors drift for {key[0]} {key[1]}: expected {authors_display!r}, found {entry['authors']!r}"
                )

    for component_name, lockfile_path in lockfile_components:
        if not lockfile_path.is_file():
            errors.append(f"Missing Cargo.lock for component {component_name}: {lockfile_path}")
            continue
        for key in parse_lockfile_third_party_crates(lockfile_path):
            expected_components.setdefault(key, set()).add(component_name)

    notice_crates = set(inventory.keys())
    expected_crates = set(expected_components.keys())
    missing = sorted(expected_crates - notice_crates)
    extra = sorted(notice_crates - expected_crates)
    if missing:
        sample = ", ".join(f"{n} {v}" for n, v in missing[:10])
        errors.append(
            f"{len(missing)} crate(s) missing from {notice_path.name}: {sample}"
        )
    if extra:
        sample = ", ".join(f"{n} {v}" for n, v in extra[:10])
        errors.append(
            f"{len(extra)} stale crate(s) in {notice_path.name}: {sample}"
        )

    for key in sorted(expected_crates & notice_crates):
        expected_tuple = tuple(sorted(expected_components[key]))
        if inventory[key]["components"] != expected_tuple:
            errors.append(
                f"Component label drift for {key[0]} {key[1]}: "
                f"expected {expected_tuple}, found {inventory[key]['components']}"
            )

    defined_text_ids = parse_notice_text_ids(notice_text)
    for key, entry in inventory.items():
        for ref in entry["text_refs"]:  # type: ignore[union-attr]
            if ref not in defined_text_ids:
                errors.append(f"Dangling notice text reference {ref} for {key[0]} {key[1]}")

    return errors


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--component",
        action="append",
        default=None,
        metavar="NAME:PATH",
        help=(
            "Repeatable component specification '<name>:<Cargo.toml or Cargo.lock>'. "
            "Defaults to luma-hub (hub/Cargo.toml) + luma-camilladsp (packaging/ci/camilladsp-Cargo.lock)."
        ),
    )
    parser.add_argument(
        "--manifest-path",
        type=Path,
        default=None,
        help=f"Single-component Cargo.toml override for luma-hub (default: {DEFAULT_MANIFEST})",
    )
    parser.add_argument(
        "--lockfile",
        type=Path,
        default=None,
        help=f"Single-component Cargo.lock override for --check-lockfile-only (default: {DEFAULT_LOCKFILE})",
    )
    parser.add_argument(
        "--output",
        type=Path,
        default=DEFAULT_OUTPUT,
        help=f"Output notice file path (default: {DEFAULT_OUTPUT})",
    )
    parser.add_argument(
        "--header",
        type=str,
        default=None,
        help=f"Optional custom notice header line (default: {NOTICE_HEADER!r})",
    )
    parser.add_argument(
        "--source-label",
        type=str,
        default=None,
        help="Optional source provenance label line inserted under the notice header",
    )
    parser.add_argument(
        "--metadata-json",
        action="append",
        default=None,
        metavar="[NAME:]PATH",
        help=(
            "Repeatable pre-generated `cargo metadata --format-version 1` JSON file "
            "(accepts '<name>:<path>' or bare '<path>' for luma-hub)."
        ),
    )
    parser.add_argument(
        "--offline",
        action="store_true",
        help="Pass --offline to `cargo metadata --locked`",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Fail non-zero if --output is missing or differs from freshly generated/verified notices",
    )
    parser.add_argument(
        "--check-lockfile-only",
        action="store_true",
        help="Verify --output covers every third-party crate in configured Cargo.lock files without invoking cargo",
    )
    return parser


def resolve_lockfile_components(args: argparse.Namespace) -> list[tuple[str, Path]]:
    if args.component:
        resolved: list[tuple[str, Path]] = []
        for spec in args.component:
            name, path = parse_component_spec(spec)
            if path.name == "Cargo.toml":
                path = path.parent / "Cargo.lock"
            resolved.append((name, path))
        return resolved
    if args.lockfile is not None:
        return [("luma-hub", args.lockfile)]
    return list(DEFAULT_LOCKFILE_COMPONENTS)


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    resolved_header = (args.header or NOTICE_HEADER).strip() or NOTICE_HEADER

    if args.check_lockfile_only:
        try:
            lock_components = resolve_lockfile_components(args)
        except ValueError as exc:
            print(f"[FAIL] {exc}", file=sys.stderr)
            return 1
        errors = check_lockfile_consistency(
            lock_components,
            args.output,
            expected_header=resolved_header,
        )
        if errors:
            for err in errors:
                print(f"[FAIL] {err}", file=sys.stderr)
            print(
                "Regenerate with: python3 packaging/ci/generate-rust-notices.py "
                "--component luma-hub:hub/Cargo.toml "
                "--component luma-camilladsp:/path/to/camilladsp/Cargo.toml",
                file=sys.stderr,
            )
            return 1
        total_crates = len(
            {
                crate
                for _, lf in lock_components
                for crate in parse_lockfile_third_party_crates(lf)
            }
        )
        comp_desc = ", ".join(f"{name}={lf.name}" for name, lf in lock_components)
        print(
            f"[OK] {args.output} matches all {total_crates} unique third-party crates across {comp_desc}"
        )
        return 0

    try:
        metadata_components: list[tuple[str, dict]] = []
        lockfile_only_components: list[tuple[str, Path]] = []

        if args.metadata_json:
            for spec in args.metadata_json:
                name, path = parse_component_spec(spec, default_name="luma-hub")
                metadata_components.append((name, json.loads(path.read_text(encoding="utf-8"))))

        if args.component:
            for spec in args.component:
                name, path = parse_component_spec(spec)
                if path.name.endswith(".lock") or path.name == "Cargo.lock":
                    lockfile_only_components.append((name, path))
                else:
                    metadata_components.append((name, run_cargo_metadata(path, offline=args.offline)))
        elif not args.metadata_json:
            if args.manifest_path is not None:
                metadata_components.append(
                    ("luma-hub", run_cargo_metadata(args.manifest_path, offline=args.offline))
                )
            else:
                for name, path in DEFAULT_COMPONENTS:
                    if path.name.endswith(".lock") or path.name == "Cargo.lock":
                        lockfile_only_components.append((name, path))
                    else:
                        metadata_components.append(
                            (name, run_cargo_metadata(path, offline=args.offline))
                        )
    except (OSError, ValueError, RuntimeError, json.JSONDecodeError) as exc:
        print(f"[FAIL] Rust notice generation failed: {exc}", file=sys.stderr)
        return 1

    if lockfile_only_components:
        if args.check:
            errors = check_hybrid_components(
                metadata_components,
                lockfile_only_components,
                args.output,
                expected_header=resolved_header,
            )
            if errors:
                for err in errors:
                    print(f"[FAIL] {err}", file=sys.stderr)
                return 1
            print(
                f"[OK] {args.output} verified against fresh cargo metadata + "
                f"{len(lockfile_only_components)} lockfile-only component(s)"
            )
            return 0
        lock_names = ", ".join(f"{n}:{p}" for n, p in lockfile_only_components)
        print(
            f"[FAIL] Cannot regenerate verbatim license texts from lockfile-only component(s): {lock_names}.\n"
            "Pass --component <name>:/path/to/Cargo.toml or --metadata-json <name>:/path/to/metadata.json.",
            file=sys.stderr,
        )
        return 1

    try:
        rendered = render_multi_notices(
            metadata_components,
            header=resolved_header,
            source_label=args.source_label,
        )
    except (OSError, ValueError, RuntimeError) as exc:
        print(f"[FAIL] Rust notice rendering failed: {exc}", file=sys.stderr)
        return 1

    if args.check:
        if not args.output.is_file():
            print(
                f"[FAIL] Missing Rust third-party notice file: {args.output}",
                file=sys.stderr,
            )
            return 1
        existing = args.output.read_text(encoding="utf-8")
        if existing != rendered:
            print(
                f"[FAIL] {args.output} is out of date with component Cargo metadata.",
                file=sys.stderr,
            )
            return 1
        print(f"[OK] {args.output} is up to date and byte-for-byte deterministic")
        return 0

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(rendered, encoding="utf-8")
    crate_count = len(parse_notice_inventory_crates(rendered))
    comp_list = ", ".join(sorted(name for name, _ in metadata_components))
    print(
        f"[OK] Generated {args.output} covering {crate_count} third-party Rust crates ({comp_list})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
