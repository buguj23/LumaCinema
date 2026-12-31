#!/usr/bin/env python3
"""Unit tests for packaging/ci/generate-rust-notices.py and committed RUST_CRATES.txt."""

import importlib.util
import json
from pathlib import Path
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPT_PATH = REPO_ROOT / "packaging/ci/generate-rust-notices.py"

SPEC = importlib.util.spec_from_file_location("generate_rust_notices", SCRIPT_PATH)
assert SPEC is not None and SPEC.loader is not None
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)


def build_synthetic_metadata(base: Path) -> dict:
    """Create synthetic crate directories and return a cargo metadata-shaped dict."""
    crate_a = base / "crate-a-1.0.0"
    crate_b = base / "crate-b-2.3.4"
    crate_c = base / "crate-c-0.1.0"
    for d in (crate_a, crate_b, crate_c):
        d.mkdir(parents=True, exist_ok=True)

    shared_mit = "MIT License\r\n\r\nPermission is hereby granted...   \r\n"
    (crate_a / "LICENSE-MIT").write_text(shared_mit, encoding="utf-8")
    (crate_b / "LICENSE").write_text(shared_mit.replace("\r\n", "\n"), encoding="utf-8")
    (crate_b / "NOTICE").write_text("Custom NOTICE for crate-b\n", encoding="utf-8")
    # crate_c intentionally has no license file in its directory

    return {
        "packages": [
            {
                "name": "luma-hub",
                "version": "0.7.0",
                "source": None,
                "license": "MIT",
                "repository": "https://github.com/buguj23/LumaCinema",
                "authors": ["LumaCinema Contributors"],
                "manifest_path": str(base / "Cargo.toml"),
            },
            {
                "name": "crate-b",
                "version": "2.3.4",
                "source": "registry+https://github.com/rust-lang/crates.io-index",
                "license": "MIT AND ISC",
                "repository": "https://example.invalid/crate-b",
                "authors": ["Bob <bob@example.invalid>"],
                "manifest_path": str(crate_b / "Cargo.toml"),
            },
            {
                "name": "crate-a",
                "version": "1.0.0",
                "source": "registry+https://github.com/rust-lang/crates.io-index",
                "license": "MIT",
                "homepage": "https://example.invalid/crate-a",
                "authors": [],
                "manifest_path": str(crate_a / "Cargo.toml"),
            },
            {
                "name": "crate-c",
                "version": "0.1.0",
                "source": "registry+https://github.com/rust-lang/crates.io-index",
                "license": "BSD-3-Clause",
                "repository": "https://example.invalid/crate-c",
                "authors": ["Carol"],
                "manifest_path": str(crate_c / "Cargo.toml"),
            },
        ]
    }


class RustNoticesTests(unittest.TestCase):
    def test_deterministic_render_deduplicates_and_sorts(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            meta = build_synthetic_metadata(Path(tmp))
            first = MODULE.render_notices(meta)
            # Reversing input package order must produce byte-for-byte identical output.
            meta_reversed = {"packages": list(reversed(meta["packages"]))}
            second = MODULE.render_notices(meta_reversed)
            self.assertEqual(first, second)

            self.assertIn("Resolved third-party crates: 3", first)
            # Shared MIT text (CRLF vs LF normalized) deduplicated + crate-b NOTICE = 2 unique texts
            self.assertIn("Unique license/notice texts: 2", first)
            self.assertNotIn("- luma-hub 0.7.0", first)
            self.assertIn("SPDX-only (no license file in crate archive)", first)
            self.assertEqual(
                MODULE.parse_notice_inventory_crates(first),
                [("crate-a", "1.0.0"), ("crate-b", "2.3.4"), ("crate-c", "0.1.0")],
            )

    def test_cli_generate_and_check_detects_drift(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            meta = build_synthetic_metadata(base)
            meta_json = base / "metadata.json"
            meta_json.write_text(json.dumps(meta), encoding="utf-8")
            out_file = base / "RUST_CRATES.txt"

            rc = MODULE.main(["--metadata-json", str(meta_json), "--output", str(out_file)])
            self.assertEqual(rc, 0)
            self.assertTrue(out_file.is_file())

            rc_check = MODULE.main(
                ["--metadata-json", str(meta_json), "--output", str(out_file), "--check"]
            )
            self.assertEqual(rc_check, 0)

            # Mutate metadata to simulate Cargo.lock bump without regenerating notice file
            meta["packages"][1]["version"] = "2.3.5"
            meta_json.write_text(json.dumps(meta), encoding="utf-8")
            rc_drift = MODULE.main(
                ["--metadata-json", str(meta_json), "--output", str(out_file), "--check"]
            )
            self.assertEqual(rc_drift, 1)

    def test_lockfile_consistency_against_committed_repo_bundle(self) -> None:
        lockfile = REPO_ROOT / "hub/Cargo.lock"
        notice_file = REPO_ROOT / "LICENSES/THIRD_PARTY/RUST_CRATES.txt"
        errors = MODULE.check_lockfile_consistency(lockfile, notice_file)
        self.assertEqual(errors, [], f"Committed RUST_CRATES.txt out of sync: {errors}")

        lock_crates = MODULE.parse_lockfile_third_party_crates(lockfile)
        self.assertGreater(len(lock_crates), 100)

        # Simulate stale committed notice missing one crate
        with tempfile.TemporaryDirectory() as tmp:
            stale = Path(tmp) / "RUST_CRATES.txt"
            original = notice_file.read_text(encoding="utf-8")
            first_crate = f"- {lock_crates[0][0]} {lock_crates[0][1]}"
            stale.write_text(original.replace(first_crate, "- removed-crate 0.0.0", 1), encoding="utf-8")
            drift_errors = MODULE.check_lockfile_consistency(lockfile, stale)
            self.assertTrue(drift_errors)


if __name__ == "__main__":
    unittest.main()
