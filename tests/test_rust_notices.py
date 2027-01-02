#!/usr/bin/env python3
"""Unit tests for packaging/ci/generate-rust-notices.py and committed RUST_CRATES.txt."""

import importlib.util
import json
from pathlib import Path
import tarfile
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPT_PATH = REPO_ROOT / "packaging/ci/generate-rust-notices.py"
ARCHIVE_SCRIPT_PATH = REPO_ROOT / "packaging/ci/archive-camilladsp-source.py"

SPEC = importlib.util.spec_from_file_location("generate_rust_notices", SCRIPT_PATH)
assert SPEC is not None and SPEC.loader is not None
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)

ARCHIVE_SPEC = importlib.util.spec_from_file_location("archive_camilladsp_source", ARCHIVE_SCRIPT_PATH)
assert ARCHIVE_SPEC is not None and ARCHIVE_SPEC.loader is not None
ARCHIVE_MODULE = importlib.util.module_from_spec(ARCHIVE_SPEC)
ARCHIVE_SPEC.loader.exec_module(ARCHIVE_MODULE)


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


def build_synthetic_camilladsp_metadata(base: Path) -> dict:
    """Create a second component sharing crate-a and adding crate-d."""
    crate_a = base / "crate-a-1.0.0"
    crate_d = base / "crate-d-0.4.2"
    crate_a.mkdir(parents=True, exist_ok=True)
    crate_d.mkdir(parents=True, exist_ok=True)
    (crate_d / "LICENSE-MPL").write_text("Mozilla Public License 2.0\n", encoding="utf-8")

    return {
        "packages": [
            {
                "name": "camilladsp",
                "version": "4.1.0-alpha.1",
                "source": None,
                "license": "GPL-3.0-or-later",
                "repository": "https://github.com/HEnquist/camilladsp",
                "authors": ["Henrik Enquist"],
                "manifest_path": str(base / "camilladsp/Cargo.toml"),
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
                "name": "crate-d",
                "version": "0.4.2",
                "source": "registry+https://github.com/rust-lang/crates.io-index",
                "license": "MPL-2.0",
                "repository": "https://example.invalid/crate-d",
                "authors": ["Dana"],
                "manifest_path": str(crate_d / "Cargo.toml"),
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

    def test_multi_component_render_labels_shared_and_unique_crates(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            hub_meta = build_synthetic_metadata(base)
            cdsp_meta = build_synthetic_camilladsp_metadata(base)

            rendered_a = MODULE.render_multi_notices(
                [("luma-hub", hub_meta), ("luma-camilladsp", cdsp_meta)]
            )
            rendered_b = MODULE.render_multi_notices(
                [
                    ("luma-camilladsp", {"packages": list(reversed(cdsp_meta["packages"]))}),
                    ("luma-hub", {"packages": list(reversed(hub_meta["packages"]))}),
                ]
            )
            self.assertEqual(rendered_a, rendered_b)
            self.assertIn("Components covered: luma-camilladsp, luma-hub", rendered_a)
            self.assertIn("Resolved third-party crates: 4", rendered_a)
            self.assertIn("Unique license/notice texts: 3", rendered_a)
            self.assertNotIn("- camilladsp 4.1.0-alpha.1", rendered_a)

            inventory = MODULE.parse_notice_inventory(rendered_a)
            self.assertEqual(inventory[("crate-a", "1.0.0")]["components"], ("luma-camilladsp", "luma-hub"))
            self.assertEqual(inventory[("crate-b", "2.3.4")]["components"], ("luma-hub",))
            self.assertEqual(inventory[("crate-d", "0.4.2")]["components"], ("luma-camilladsp",))

    def test_cli_generate_and_check_detects_drift(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            hub_meta = build_synthetic_metadata(base)
            cdsp_meta = build_synthetic_camilladsp_metadata(base)
            hub_json = base / "hub-metadata.json"
            cdsp_json = base / "cdsp-metadata.json"
            hub_json.write_text(json.dumps(hub_meta), encoding="utf-8")
            cdsp_json.write_text(json.dumps(cdsp_meta), encoding="utf-8")
            out_file = base / "RUST_CRATES.txt"

            rc = MODULE.main(
                [
                    "--metadata-json",
                    f"luma-hub:{hub_json}",
                    "--metadata-json",
                    f"luma-camilladsp:{cdsp_json}",
                    "--output",
                    str(out_file),
                ]
            )
            self.assertEqual(rc, 0)
            self.assertTrue(out_file.is_file())

            rc_check = MODULE.main(
                [
                    "--metadata-json",
                    f"luma-hub:{hub_json}",
                    "--metadata-json",
                    f"luma-camilladsp:{cdsp_json}",
                    "--output",
                    str(out_file),
                    "--check",
                ]
            )
            self.assertEqual(rc_check, 0)

            # Mutate metadata to simulate Cargo.lock bump without regenerating notice file
            cdsp_meta["packages"][2]["version"] = "0.4.3"
            cdsp_json.write_text(json.dumps(cdsp_meta), encoding="utf-8")
            rc_drift = MODULE.main(
                [
                    "--metadata-json",
                    f"luma-hub:{hub_json}",
                    "--metadata-json",
                    f"luma-camilladsp:{cdsp_json}",
                    "--output",
                    str(out_file),
                    "--check",
                ]
            )
            self.assertEqual(rc_drift, 1)

    def test_lockfile_consistency_against_committed_repo_bundle(self) -> None:
        hub_lock = REPO_ROOT / "hub/Cargo.lock"
        cdsp_lock = REPO_ROOT / "packaging/ci/camilladsp-Cargo.lock"
        notice_file = REPO_ROOT / "LICENSES/THIRD_PARTY/RUST_CRATES.txt"

        self.assertTrue(cdsp_lock.is_file(), "Missing committed packaging/ci/camilladsp-Cargo.lock")

        lock_components = [("luma-hub", hub_lock), ("luma-camilladsp", cdsp_lock)]
        errors = MODULE.check_lockfile_consistency(lock_components, notice_file)
        self.assertEqual(errors, [], f"Committed RUST_CRATES.txt out of sync: {errors}")

        # Verify default CLI --check-lockfile-only covers both lockfiles
        self.assertEqual(MODULE.main(["--check-lockfile-only"]), 0)

        hub_crates = MODULE.parse_lockfile_third_party_crates(hub_lock)
        cdsp_crates = MODULE.parse_lockfile_third_party_crates(cdsp_lock)
        self.assertGreater(len(hub_crates), 100)
        self.assertGreater(len(cdsp_crates), 100)

        inventory = MODULE.parse_notice_inventory(notice_file.read_text(encoding="utf-8"))
        self.assertTrue(
            any("luma-camilladsp" in entry["components"] for entry in inventory.values()),
            "RUST_CRATES.txt must label luma-camilladsp crates",
        )
        self.assertTrue(
            any("luma-hub" in entry["components"] for entry in inventory.values()),
            "RUST_CRATES.txt must label luma-hub crates",
        )

        # Simulate stale committed notice missing one crate
        with tempfile.TemporaryDirectory() as tmp:
            stale = Path(tmp) / "RUST_CRATES.txt"
            original = notice_file.read_text(encoding="utf-8")
            first_crate = f"- {hub_crates[0][0]} {hub_crates[0][1]}"
            stale.write_text(original.replace(first_crate, "- removed-crate 0.0.0", 1), encoding="utf-8")
            drift_errors = MODULE.check_lockfile_consistency(lock_components, stale)
            self.assertTrue(drift_errors)

    def test_custom_header_and_source_label_generation_and_check(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            cdsp_meta = build_synthetic_camilladsp_metadata(base)
            cdsp_json = base / "cdsp-metadata.json"
            cdsp_json.write_text(json.dumps(cdsp_meta), encoding="utf-8")
            out_file = base / "camilladsp-RUST_CRATES.txt"

            custom_header = "CamillaDSP Third-Party Rust Crate License Notices"
            source_label = "HEnquist/camilladsp v4.1.0 (0f5d56a9d5d393e81ab065292827629dcc500ba9)"

            rc = MODULE.main(
                [
                    "--metadata-json",
                    f"luma-camilladsp:{cdsp_json}",
                    "--header",
                    custom_header,
                    "--source-label",
                    source_label,
                    "--output",
                    str(out_file),
                ]
            )
            self.assertEqual(rc, 0)
            content = out_file.read_text(encoding="utf-8")
            self.assertTrue(content.startswith(f"{custom_header}\n{'=' * len(custom_header)}\n"))
            self.assertIn(f"Source: {source_label}\n", content)
            self.assertIn("Components covered: luma-camilladsp\n", content)
            self.assertIn("- crate-d 0.4.2\n", content)

            rc_check_ok = MODULE.main(
                [
                    "--metadata-json",
                    f"luma-camilladsp:{cdsp_json}",
                    "--header",
                    custom_header,
                    "--source-label",
                    source_label,
                    "--output",
                    str(out_file),
                    "--check",
                ]
            )
            self.assertEqual(rc_check_ok, 0)

            # Default header must reject a custom-header notice file on --check
            rc_check_wrong_header = MODULE.main(
                [
                    "--metadata-json",
                    f"luma-camilladsp:{cdsp_json}",
                    "--output",
                    str(out_file),
                    "--check",
                ]
            )
            self.assertEqual(rc_check_wrong_header, 1)

    def test_deterministic_camilladsp_source_archive(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            src_dir = base / "camilladsp-src"
            (src_dir / "src").mkdir(parents=True)
            (src_dir / ".git").mkdir()
            (src_dir / "target/release").mkdir(parents=True)
            (src_dir / "vendor/crate-a").mkdir(parents=True)
            (src_dir / ".cargo").mkdir()

            (src_dir / "Cargo.toml").write_text('[package]\nname = "camilladsp"\n', encoding="utf-8")
            (src_dir / "Cargo.lock").write_text("# lockfile\n", encoding="utf-8")
            (src_dir / "LICENSE_MPL2.0.txt").write_text("MPL-2.0\n", encoding="utf-8")
            (src_dir / "LICENSE_GLPv3.txt").write_text("GPL-3.0\n", encoding="utf-8")
            (src_dir / "src/main.rs").write_text("fn main() {}\n", encoding="utf-8")
            (src_dir / ".git/HEAD").write_text("ref: refs/heads/main\n", encoding="utf-8")
            (src_dir / "target/release/camilladsp").write_bytes(b"binary")
            (src_dir / "vendor/crate-a/lib.rs").write_text("// vendored\n", encoding="utf-8")
            (src_dir / ".cargo/config.toml").write_text('[source.vendored-sources]\ndirectory = "vendor"\n', encoding="utf-8")

            out_dir_1 = base / "out1"
            out_dir_2 = base / "out2"
            commit = "0f5d56a9d5d393e81ab065292827629dcc500ba9"

            meta1 = ARCHIVE_MODULE.create_deterministic_archive(
                src_dir,
                out_dir_1 / ARCHIVE_MODULE.default_archive_name("v4.1.0", commit),
                tag="v4.1.0",
                commit=commit,
                reported_version="4.1.0-alpha.1",
            )
            meta2 = ARCHIVE_MODULE.create_deterministic_archive(
                src_dir,
                out_dir_2 / ARCHIVE_MODULE.default_archive_name("v4.1.0", commit),
                tag="v4.1.0",
                commit=commit,
                reported_version="4.1.0-alpha.1",
            )
            self.assertEqual(meta1["sha256"], meta2["sha256"])
            self.assertEqual(meta1["archive_name"], "camilladsp-v4.1.0-0f5d56a9d5d3-vendored-src.tar.gz")

            with tarfile.open(meta1["archive_path"], "r:gz") as tar:
                names = set(tar.getnames())
                prefix = "camilladsp-v4.1.0-0f5d56a9d5d3"
                self.assertIn(f"{prefix}/BUILD_INSTRUCTIONS.txt", names)
                self.assertIn(f"{prefix}/Cargo.lock", names)
                self.assertIn(f"{prefix}/vendor/crate-a/lib.rs", names)
                self.assertIn(f"{prefix}/.cargo/config.toml", names)
                self.assertNotIn(f"{prefix}/.git/HEAD", names)
                self.assertNotIn(f"{prefix}/target/release/camilladsp", names)

            # Fail closed when vendor directory is missing
            (src_dir / "vendor/crate-a/lib.rs").unlink()
            (src_dir / "vendor/crate-a").rmdir()
            with self.assertRaises(ValueError):
                ARCHIVE_MODULE.validate_source_tree(src_dir)


if __name__ == "__main__":
    unittest.main()
