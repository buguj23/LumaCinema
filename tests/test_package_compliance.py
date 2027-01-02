#!/usr/bin/env python3
"""Unit tests for packaging/ci/verify-package-compliance.py."""

import importlib.util
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPT_PATH = REPO_ROOT / "packaging/ci/verify-package-compliance.py"

SPEC = importlib.util.spec_from_file_location("verify_package_compliance", SCRIPT_PATH)
assert SPEC is not None and SPEC.loader is not None
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)

TEST_COMMIT = "0f5d56a9d5d393e81ab065292827629dcc500ba9"
TEST_VERSION = "4.1.0-alpha.1"
EXPECTED_LICENSE = (
    "MIT AND LGPL-2.1-or-later AND LGPL-3.0-or-later AND GPL-2.0-or-later "
    "AND GPL-3.0-or-later AND MPL-2.0 AND Apache-2.0 "
    "AND BSD-3-Clause AND CDLA-Permissive-2.0 AND ISC AND LicenseRef-Unicode-3.0"
)
VALID_METAINFO = f"""<?xml version="1.0" encoding="UTF-8"?>
<component type="desktop-application">
  <id>io.github.buguj23.LumaCinema</id>
  <metadata_license>CC0-1.0</metadata_license>
  <project_license>{EXPECTED_LICENSE}</project_license>
</component>
"""
VALID_RUST_NOTICES = (
    "LumaCinema Third-Party Rust Crate License Notices (luma-hub)\n"
    "============================================================\n\n"
    "Resolved third-party crates: 1\n"
)
VALID_CAMILLADSP_RUST_NOTICES = (
    "CamillaDSP Third-Party Rust Crate License Notices\n"
    "=================================================\n\n"
    "Generated deterministically by packaging/ci/generate-rust-notices.py.\n"
    "Source: HEnquist/camilladsp v4.1.0 (0f5d56a9d5d393e81ab065292827629dcc500ba9)\n"
    "Components covered: luma-camilladsp\n"
    "Resolved third-party crates: 1\n\n"
    "================================================================================\n"
    "SECTION 1: RESOLVED THIRD-PARTY CRATE INVENTORY\n"
    "================================================================================\n\n"
    "- camilladsp-dep 1.0.0\n"
    "  Components:   luma-camilladsp\n"
    "  License:      MIT\n"
)
VALID_ARCHIVE_NAME = "camilladsp-v4.1.0-0f5d56a9d5d3-vendored-src.tar.gz"
VALID_ARCHIVE_SHA256 = "a" * 64


def write_executable_script(path: Path, body: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def populate_valid_tree(
    root: Path,
    *,
    include_helper: bool = True,
    helper_rel: str = "usr/lib/lumacinema/libluma-placebo-libav.so.1",
    camilladsp_rel: str = "usr/lib/lumacinema/luma-camilladsp",
    notice_dir_rel: str = "usr/share/licenses/lumacinema/camilladsp",
    rust_notices_rel: str = "usr/share/licenses/lumacinema/third-party/RUST_CRATES.txt",
    rust_notices_body: str = VALID_RUST_NOTICES,
    camilladsp_rust_notices_body: str = VALID_CAMILLADSP_RUST_NOTICES,
    metainfo_xml: str = VALID_METAINFO,
    version_output: str = f"CamillaDSP {TEST_VERSION}",
    source_commit: str = TEST_COMMIT,
    source_version: str = TEST_VERSION,
    source_archive_name: str | None = VALID_ARCHIVE_NAME,
    source_archive_sha256: str | None = VALID_ARCHIVE_SHA256,
) -> None:
    if include_helper:
        helper_target = root / f"{helper_rel}.0.0"
        helper_target.parent.mkdir(parents=True, exist_ok=True)
        helper_target.write_bytes(b"\x7fELF\x02\x01\x01\x00" + b"\x00" * 32)
        helper_link = root / helper_rel
        helper_link.symlink_to(helper_target.name)

    write_executable_script(
        root / camilladsp_rel,
        f"#!/bin/sh\necho '{version_output}'\n",
    )

    notice_dir = root / notice_dir_rel
    notice_dir.mkdir(parents=True, exist_ok=True)
    (notice_dir / "LICENSE_MPL2.0.txt").write_text("MPL-2.0 text\n", encoding="utf-8")
    (notice_dir / "LICENSE_GLPv3.txt").write_text("GPL-3.0 text\n", encoding="utf-8")
    source_lines = [
        f"Pinned commit SHA: {source_commit}",
        f"Reported --version: CamillaDSP {source_version}",
    ]
    if source_archive_name is not None:
        source_lines.append(f"Corresponding source archive: {source_archive_name}")
    if source_archive_sha256 is not None:
        source_lines.append(f"Corresponding source SHA-256: {source_archive_sha256}")
    (notice_dir / "SOURCE.txt").write_text("\n".join(source_lines) + "\n", encoding="utf-8")
    (notice_dir / "RUST_CRATES.txt").write_text(camilladsp_rust_notices_body, encoding="utf-8")

    rust_notices_path = root / rust_notices_rel
    rust_notices_path.parent.mkdir(parents=True, exist_ok=True)
    rust_notices_path.write_text(rust_notices_body, encoding="utf-8")

    metainfo_path = root / "usr/share/metainfo/io.github.buguj23.LumaCinema.metainfo.xml"
    metainfo_path.parent.mkdir(parents=True, exist_ok=True)
    metainfo_path.write_text(metainfo_xml, encoding="utf-8")


class PackageComplianceTests(unittest.TestCase):
    def test_default_frozen_layout_without_helper_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root, include_helper=False)
            result = MODULE.verify_package_tree(
                root,
                camilladsp_version=TEST_VERSION,
                camilladsp_commit=TEST_COMMIT,
            )
            self.assertEqual(result["helper_lib"], "absent")
            self.assertIn(TEST_VERSION, result["camilladsp_version"])
            self.assertIn("usr/lib/lumacinema/luma-camilladsp", result["camilladsp_bin"])
            self.assertIn("usr/share/licenses/lumacinema/camilladsp", result["camilladsp_notice_dir"])
            self.assertTrue(result["rust_notices"].endswith("usr/share/licenses/lumacinema/third-party/RUST_CRATES.txt"))

    def test_arch_layout_with_opt_in_helper_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root, include_helper=True)
            result = MODULE.verify_package_tree(
                root,
                camilladsp_version=TEST_VERSION,
                camilladsp_commit=TEST_COMMIT,
                require_native_helper=True,
            )
            self.assertIn(TEST_VERSION, result["camilladsp_version"])
            self.assertTrue(result["helper_lib"].endswith("libluma-placebo-libav.so.1"))
            self.assertIn("usr/lib/lumacinema/luma-camilladsp", result["camilladsp_bin"])
            self.assertIn("usr/share/licenses/lumacinema/camilladsp", result["camilladsp_notice_dir"])
            self.assertTrue(result["rust_notices"].endswith("usr/share/licenses/lumacinema/third-party/RUST_CRATES.txt"))

    def test_missing_helper_lib_fails_when_required(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root, include_helper=False)
            with self.assertRaisesRegex(MODULE.ComplianceError, "Missing native engine helper"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                    require_native_helper=True,
                )

    def test_non_elf_helper_lib_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root)
            (root / "usr/lib/lumacinema/libluma-placebo-libav.so.1.0.0").write_text(
                "not an elf", encoding="utf-8"
            )
            with self.assertRaisesRegex(MODULE.ComplianceError, "not a valid ELF binary"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )

    def test_broken_helper_symlink_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root)
            (root / "usr/lib/lumacinema/libluma-placebo-libav.so.1.0.0").unlink()
            with self.assertRaisesRegex(MODULE.ComplianceError, "broken symlink"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )

    def test_camilladsp_version_mismatch_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root, version_output="CamillaDSP 3.0.0")
            with self.assertRaisesRegex(MODULE.ComplianceError, "expected substring"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )

    def test_camilladsp_nonzero_exit_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root)
            write_executable_script(
                root / "usr/lib/lumacinema/luma-camilladsp",
                "#!/bin/sh\necho 'boom' >&2\nexit 2\n",
            )
            with self.assertRaisesRegex(MODULE.ComplianceError, "exited with status 2"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )

    def test_empty_notice_file_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root)
            (root / "usr/share/licenses/lumacinema/camilladsp/LICENSE_GLPv3.txt").write_text(
                "   \n", encoding="utf-8"
            )
            with self.assertRaisesRegex(MODULE.ComplianceError, "Empty mandatory CamillaDSP notice"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )

    def test_source_txt_missing_commit_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root, source_commit="deadbeef")
            with self.assertRaisesRegex(MODULE.ComplianceError, "does not contain expected CamillaDSP commit"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )

    def test_source_txt_missing_version_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root, source_version="0.0.0")
            with self.assertRaisesRegex(MODULE.ComplianceError, "does not contain expected CamillaDSP version"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )

    def test_source_txt_missing_archive_metadata_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root, source_archive_name=None)
            with self.assertRaisesRegex(MODULE.ComplianceError, "Corresponding source archive"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root, source_archive_sha256="not-a-sha256")
            with self.assertRaisesRegex(MODULE.ComplianceError, "Corresponding source SHA-256"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )

    def test_camilladsp_rust_notices_missing_empty_or_invalid_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root)
            (root / "usr/share/licenses/lumacinema/camilladsp/RUST_CRATES.txt").unlink()
            with self.assertRaisesRegex(MODULE.ComplianceError, "Missing mandatory CamillaDSP notice"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root, camilladsp_rust_notices_body="  \n")
            with self.assertRaisesRegex(MODULE.ComplianceError, "Empty mandatory CamillaDSP notice"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root, camilladsp_rust_notices_body="Wrong Header\n")
            with self.assertRaisesRegex(MODULE.ComplianceError, "missing expected CamillaDSP notice header"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(
                root,
                camilladsp_rust_notices_body=(
                    "CamillaDSP Third-Party Rust Crate License Notices\n"
                    "SECTION 1: RESOLVED THIRD-PARTY CRATE INVENTORY\n"
                ),
            )
            with self.assertRaisesRegex(MODULE.ComplianceError, "contains no resolved third-party crate entries"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )

    def test_metainfo_missing_lgpl21_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bad_metainfo = VALID_METAINFO.replace(
                EXPECTED_LICENSE,
                "MIT AND LGPL-3.0-or-later",
            )
            populate_valid_tree(root, metainfo_xml=bad_metainfo)
            with self.assertRaisesRegex(MODULE.ComplianceError, "Unexpected <project_license>"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )

    def test_missing_rust_notices_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root)
            (root / "usr/share/licenses/lumacinema/third-party/RUST_CRATES.txt").unlink()
            with self.assertRaisesRegex(MODULE.ComplianceError, "Missing Rust third-party notice file"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )

    def test_empty_or_invalid_rust_notices_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root, rust_notices_body="   \n")
            with self.assertRaisesRegex(MODULE.ComplianceError, "Empty Rust third-party notice file"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root, rust_notices_body="not a valid notice bundle\n")
            with self.assertRaisesRegex(MODULE.ComplianceError, "missing expected header"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )

    def test_cli_uses_env_vars_and_returns_expected_exit_codes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root, include_helper=False)
            env = os.environ.copy()
            env["CAMILLADSP_COMMIT"] = TEST_COMMIT
            env["CAMILLADSP_REPORTED_VERSION"] = TEST_VERSION

            ok = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), str(root)],
                capture_output=True,
                text=True,
                check=False,
                env=env,
            )
            self.assertEqual(ok.returncode, 0, ok.stderr)
            self.assertIn("[OK] Package compliance verified", ok.stdout)
            self.assertIn("helper=absent", ok.stdout)

            strict_missing = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), str(root), "--require-native-helper"],
                capture_output=True,
                text=True,
                check=False,
                env=env,
            )
            self.assertNotEqual(strict_missing.returncode, 0)
            self.assertIn("Missing native engine helper", strict_missing.stderr)

            populate_valid_tree(root, include_helper=True)
            strict_ok = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), str(root), "--require-native-helper"],
                capture_output=True,
                text=True,
                check=False,
                env=env,
            )
            self.assertEqual(strict_ok.returncode, 0, strict_ok.stderr)
            self.assertIn("libluma-placebo-libav.so.1", strict_ok.stdout)

            (root / "usr/share/licenses/lumacinema/camilladsp/LICENSE_MPL2.0.txt").unlink()
            bad = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), str(root)],
                capture_output=True,
                text=True,
                check=False,
                env=env,
            )
            self.assertNotEqual(bad.returncode, 0)
            self.assertIn("LICENSE_MPL2.0.txt", bad.stderr)

    def test_repo_metainfo_has_expected_license(self) -> None:
        repo_metainfo = REPO_ROOT / "packaging/io.github.buguj23.LumaCinema.metainfo.xml"
        verified = MODULE.verify_metainfo(REPO_ROOT, explicit_metainfo=repo_metainfo)
        self.assertEqual(verified, repo_metainfo)

    def test_repo_packaging_license_metadata_consistency(self) -> None:
        required_spdx = (
            "MIT",
            "LGPL-2.1-or-later",
            "LGPL-3.0-or-later",
            "Apache-2.0",
            "BSD-3-Clause",
            "CDLA-Permissive-2.0",
            "ISC",
            "Unicode-3.0",
        )
        pkgbuild_text = (REPO_ROOT / "packaging/arch/PKGBUILD").read_text(encoding="utf-8")
        for token in required_spdx:
            self.assertIn(token, MODULE.DEFAULT_EXPECTED_LICENSE)
            self.assertIn(f"'{token}'", pkgbuild_text, f"PKGBUILD license() missing SPDX token {token}")
        for extra_token in ("GPL-2.0-or-later", "GPL-3.0-or-later", "MPL-2.0"):
            self.assertIn(extra_token, MODULE.DEFAULT_EXPECTED_LICENSE)
        for conditional_pkgbuild_token in ("MPL-2.0", "GPL-3.0-or-later"):
            self.assertIn(
                f"'{conditional_pkgbuild_token}'",
                pkgbuild_text,
                f"PKGBUILD license() missing conditional SPDX token {conditional_pkgbuild_token}",
            )
        rust_notices = REPO_ROOT / "LICENSES/THIRD_PARTY/RUST_CRATES.txt"
        self.assertEqual(
            MODULE.verify_rust_notices(REPO_ROOT, explicit_notices=rust_notices),
            rust_notices,
        )

    def test_flatpak_app_prefix_verification_passes_and_catches_missing_files(self) -> None:
        def populate_flatpak_tree(base: Path, *, include_helper: bool = False) -> None:
            if include_helper:
                helper_target = base / "lib/lumacinema/libluma-placebo-libav.so.1.0.0"
                helper_target.parent.mkdir(parents=True, exist_ok=True)
                helper_target.write_bytes(b"\x7fELF\x02\x01\x01\x00" + b"\x00" * 32)
                (base / "lib/lumacinema/libluma-placebo-libav.so.1").symlink_to(helper_target.name)

            lic_dir = base / "share/licenses/lumacinema"
            (lic_dir / "third-party").mkdir(parents=True, exist_ok=True)
            (lic_dir / "third-party/RUST_CRATES.txt").write_text(VALID_RUST_NOTICES, encoding="utf-8")
            (lic_dir / "UPSTREAM_LICENSES.md").write_text("# Upstream Shader Licenses\n", encoding="utf-8")
            (lic_dir / "LGPL-2.1-or-later.txt").write_text("LGPL-2.1 text\n", encoding="utf-8")
            (lic_dir / "LGPL-3.0-or-later.txt").write_text("LGPL-3.0 text\n", encoding="utf-8")

            metainfo_path = base / "share/metainfo/io.github.buguj23.LumaCinema.metainfo.xml"
            metainfo_path.parent.mkdir(parents=True, exist_ok=True)
            metainfo_path.write_text(VALID_METAINFO, encoding="utf-8")

        # 1. Direct /app root (as invoked inside `flatpak run` with root=/app).
        with tempfile.TemporaryDirectory() as tmp:
            app_root = Path(tmp)
            populate_flatpak_tree(app_root, include_helper=False)
            result = MODULE.verify_package_tree(app_root, flatpak=True)
            self.assertEqual(result["camilladsp_bin"], "absent")
            self.assertEqual(result["helper_lib"], "absent")
            self.assertTrue(result["rust_notices"].endswith("share/licenses/lumacinema/third-party/RUST_CRATES.txt"))
            self.assertTrue(result["license_dir"].endswith("share/licenses/lumacinema"))
            self.assertTrue(result["metainfo"].endswith("share/metainfo/io.github.buguj23.LumaCinema.metainfo.xml"))

            # Requiring helper fails when absent, passes when present and ELF-valid.
            with self.assertRaisesRegex(MODULE.ComplianceError, "Missing native engine helper"):
                MODULE.verify_package_tree(app_root, flatpak=True, require_native_helper=True)

            populate_flatpak_tree(app_root, include_helper=True)
            result_with_helper = MODULE.verify_package_tree(
                app_root, flatpak=True, require_native_helper=True
            )
            self.assertTrue(result_with_helper["helper_lib"].endswith("lib/lumacinema/libluma-placebo-libav.so.1"))

            # CLI invocation via stdin matches ci-release.yml Flatpak smoke-test step.
            script_source = SCRIPT_PATH.read_text(encoding="utf-8")
            proc = subprocess.run(
                [sys.executable, "-", str(app_root), "--flatpak", "--require-native-helper"],
                input=script_source,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("[OK] Package compliance verified", proc.stdout)
            self.assertIn("camilladsp=absent", proc.stdout)
            self.assertIn("license_dir=", proc.stdout)

        # 2. Root filesystem layout containing app/ subdirectory (e.g. root=/ with /app).
        with tempfile.TemporaryDirectory() as tmp:
            fs_root = Path(tmp)
            populate_flatpak_tree(fs_root / "app", include_helper=True)
            result = MODULE.verify_package_tree(fs_root, flatpak=True, require_native_helper=True)
            self.assertTrue(result["helper_lib"].endswith("app/lib/lumacinema/libluma-placebo-libav.so.1"))
            self.assertTrue(result["metainfo"].endswith("app/share/metainfo/io.github.buguj23.LumaCinema.metainfo.xml"))

        # 3. Missing each mandatory Flatpak notice file fails with an exact error.
        for missing_rel, expected_err in (
            ("share/licenses/lumacinema/third-party/RUST_CRATES.txt", "Missing Rust third-party notice file"),
            ("share/licenses/lumacinema/UPSTREAM_LICENSES.md", "UPSTREAM_LICENSES.md"),
            ("share/licenses/lumacinema/LGPL-2.1-or-later.txt", "LGPL-2.1-or-later.txt"),
            ("share/licenses/lumacinema/LGPL-3.0-or-later.txt", "LGPL-3.0-or-later.txt"),
            ("share/metainfo/io.github.buguj23.LumaCinema.metainfo.xml", "Missing AppStream metainfo file"),
        ):
            with tempfile.TemporaryDirectory() as tmp:
                app_root = Path(tmp)
                populate_flatpak_tree(app_root, include_helper=False)
                (app_root / missing_rel).unlink()
                with self.assertRaisesRegex(MODULE.ComplianceError, expected_err):
                    MODULE.verify_package_tree(app_root, flatpak=True)

    def test_flatpak_manifest_x86_64_lgpl_and_portal_posture(self) -> None:
        manifest_path = REPO_ROOT / "packaging/flatpak/io.github.buguj23.LumaCinema.yml"
        text = manifest_path.read_text(encoding="utf-8")
        self.assertIn("runtime: org.kde.Platform", text)
        self.assertIn('runtime-version: "6.12"', text)
        for forbidden_key in ("rename-desktop-file", "rename-appdata-file", "rename-icon"):
            self.assertNotIn(forbidden_key, text)
        for forbidden_grant in ("--filesystem=xdg-videos", "--filesystem=xdg-music"):
            self.assertNotIn(forbidden_grant, text)
        for required_arg in (
            "--socket=wayland",
            "--device=dri",
            "--filesystem=xdg-run/pipewire-0:ro",
            "--share=ipc",
            "--share=network",
            "--own-name=org.mpris.MediaPlayer2.lumacinema",
        ):
            self.assertIn(required_arg, text)
        self.assertIn("-Dgpl=false", text)
        self.assertIn("LICENSE.LGPL", text)
        self.assertNotIn("LICENSE.GPL", text)

    def test_arch_pkgbuild_srcinfo_and_namcap_parity(self) -> None:
        pkgbuild_text = (REPO_ROOT / "packaging/arch/PKGBUILD").read_text(encoding="utf-8")
        srcinfo_text = (REPO_ROOT / "packaging/arch/.SRCINFO").read_text(encoding="utf-8")
        namcap_text = (REPO_ROOT / "packaging/arch/check-namcap.sh").read_text(encoding="utf-8")

        self.assertIn("arch=('x86_64')", pkgbuild_text)
        self.assertIn("LICENSE_MPL2.0.txt LICENSE_GLPv3.txt SOURCE.txt RUST_CRATES.txt", pkgbuild_text)
        self.assertNotIn("aarch64", pkgbuild_text)
        self.assertNotIn("plasma-wayland-protocols", pkgbuild_text)
        self.assertIn("-DENABLE_NVOF_PLUGIN=ON", pkgbuild_text)
        self.assertIn("ALLOWLIST_REGEXES=()", namcap_text)

        # Verify qt6-shadertools is in makedepends only (not runtime depends).
        self.assertIn("\tmakedepends = qt6-shadertools\n", srcinfo_text)
        self.assertNotIn("\tdepends = qt6-shadertools\n", srcinfo_text)
        self.assertIn("\tarch = x86_64\n", srcinfo_text)
        self.assertNotIn("aarch64", srcinfo_text)
        self.assertNotIn("plasma-wayland-protocols", srcinfo_text)
        self.assertIn("pkgbase = lumacinema\n", srcinfo_text)
        self.assertIn("\npkgname = lumacinema\n", srcinfo_text)

        # Verify every base license token in PKGBUILD is present in .SRCINFO.
        for token in (
            "MIT",
            "LGPL-2.1-or-later",
            "LGPL-3.0-or-later",
            "Apache-2.0",
            "BSD-3-Clause",
            "CDLA-Permissive-2.0",
            "ISC",
            "Unicode-3.0",
        ):
            self.assertIn(f"\tlicense = {token}\n", srcinfo_text)

    def test_nixos_flake_and_package_derivation_structure(self) -> None:
        flake_text = (REPO_ROOT / "flake.nix").read_text(encoding="utf-8")
        pkg_text = (REPO_ROOT / "packaging/nix/package.nix").read_text(encoding="utf-8")

        self.assertIn('"x86_64-linux"', flake_text)
        self.assertNotIn("aarch64", flake_text)
        self.assertIn("packages.${system}", flake_text)
        self.assertIn("default = lumacinema;", flake_text)
        self.assertIn("inherit lumacinema;", flake_text)
        self.assertIn("devShells.${system}.default", flake_text)
        self.assertIn("./packaging/nix/package.nix", flake_text)

        self.assertIn("rustPlatform.buildRustPackage", pkg_text)
        self.assertIn("../../hub/Cargo.lock", pkg_text)
        self.assertIn("qt6.wrapQtAppsHook", pkg_text)
        self.assertIn("qt6.qtshadertools", pkg_text)
        self.assertIn("qt6.qtsvg", pkg_text)
        self.assertIn("mpv-unwrapped", pkg_text)
        self.assertIn("wayland-protocols", pkg_text)
        self.assertIn("libplacebo", pkg_text)
        self.assertIn("libsecret", pkg_text)
        self.assertIn("luma-hub.service.in", pkg_text)
        self.assertIn("@BINDIR@", pkg_text)
        self.assertIn("lib/systemd/user/luma-hub.service", pkg_text)
        self.assertIn('platforms = [ "x86_64-linux" ];', pkg_text)
        self.assertNotIn("aarch64", pkg_text)
        # Ensure multi-license declaration (never MIT-only).
        for lic_token in ("mit", "lgpl21Plus", "lgpl3Plus", "asl20", "bsd3", "isc"):
            self.assertIn(lic_token, pkg_text)


if __name__ == "__main__":
    unittest.main()
