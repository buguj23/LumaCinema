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
VALID_METAINFO = """<?xml version="1.0" encoding="UTF-8"?>
<component type="desktop-application">
  <id>io.lumacinema.LumaCinema</id>
  <metadata_license>CC0-1.0</metadata_license>
  <project_license>MIT AND LGPL-2.1-or-later AND LGPL-3.0-or-later</project_license>
</component>
"""


def write_executable_script(path: Path, body: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def populate_valid_tree(
    root: Path,
    *,
    helper_rel: str = "usr/lib/lumacinema/libluma-placebo-libav.so.1",
    camilladsp_rel: str = "usr/libexec/lumacinema/luma-camilladsp",
    notice_dir_rel: str = "usr/share/doc/lumacinema/camilladsp",
    metainfo_xml: str = VALID_METAINFO,
    version_output: str = f"CamillaDSP {TEST_VERSION}",
    source_commit: str = TEST_COMMIT,
    source_version: str = TEST_VERSION,
) -> None:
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
    (notice_dir / "SOURCE.txt").write_text(
        f"Pinned commit SHA: {source_commit}\nReported --version: CamillaDSP {source_version}\n",
        encoding="utf-8",
    )

    metainfo_path = root / "usr/share/metainfo/io.lumacinema.LumaCinema.metainfo.xml"
    metainfo_path.parent.mkdir(parents=True, exist_ok=True)
    metainfo_path.write_text(metainfo_xml, encoding="utf-8")


class PackageComplianceTests(unittest.TestCase):
    def test_deb_and_appimage_layout_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root)
            result = MODULE.verify_package_tree(
                root,
                camilladsp_version=TEST_VERSION,
                camilladsp_commit=TEST_COMMIT,
            )
            self.assertIn(TEST_VERSION, result["camilladsp_version"])
            self.assertTrue(result["helper_lib"].endswith("libluma-placebo-libav.so.1"))

    def test_rpm_lib64_layout_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(
                root,
                helper_rel="usr/lib64/lumacinema/libluma-placebo-libav.so.1",
                camilladsp_rel="usr/libexec/lumacinema/luma-camilladsp",
                notice_dir_rel="usr/share/licenses/lumacinema/camilladsp",
            )
            result = MODULE.verify_package_tree(
                root,
                camilladsp_version=TEST_VERSION,
                camilladsp_commit=TEST_COMMIT,
            )
            self.assertIn("usr/lib64/lumacinema", result["helper_lib"])
            self.assertIn("usr/share/licenses/lumacinema/camilladsp", result["camilladsp_notice_dir"])

    def test_arch_layout_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(
                root,
                helper_rel="usr/lib/lumacinema/libluma-placebo-libav.so.1",
                camilladsp_rel="usr/lib/lumacinema/luma-camilladsp",
                notice_dir_rel="usr/share/licenses/lumacinema/camilladsp",
            )
            result = MODULE.verify_package_tree(
                root,
                camilladsp_version=TEST_VERSION,
                camilladsp_commit=TEST_COMMIT,
            )
            self.assertIn("usr/lib/lumacinema/luma-camilladsp", result["camilladsp_bin"])

    def test_multiarch_debian_layout_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(
                root,
                helper_rel="usr/lib/x86_64-linux-gnu/lumacinema/libluma-placebo-libav.so.1",
            )
            result = MODULE.verify_package_tree(
                root,
                camilladsp_version=TEST_VERSION,
                camilladsp_commit=TEST_COMMIT,
            )
            self.assertIn("x86_64-linux-gnu/lumacinema", result["helper_lib"])

    def test_missing_helper_lib_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root)
            (root / "usr/lib/lumacinema/libluma-placebo-libav.so.1").unlink()
            with self.assertRaisesRegex(MODULE.ComplianceError, "Missing native engine helper"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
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
                root / "usr/libexec/lumacinema/luma-camilladsp",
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
            (root / "usr/share/doc/lumacinema/camilladsp/LICENSE_GLPv3.txt").write_text(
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

    def test_metainfo_missing_lgpl21_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bad_metainfo = VALID_METAINFO.replace(
                "MIT AND LGPL-2.1-or-later AND LGPL-3.0-or-later",
                "MIT AND LGPL-3.0-or-later",
            )
            populate_valid_tree(root, metainfo_xml=bad_metainfo)
            with self.assertRaisesRegex(MODULE.ComplianceError, "Unexpected <project_license>"):
                MODULE.verify_package_tree(
                    root,
                    camilladsp_version=TEST_VERSION,
                    camilladsp_commit=TEST_COMMIT,
                )

    def test_cli_uses_env_vars_and_returns_expected_exit_codes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            populate_valid_tree(root)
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

            (root / "usr/share/doc/lumacinema/camilladsp/LICENSE_MPL2.0.txt").unlink()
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
        repo_metainfo = REPO_ROOT / "packaging/io.lumacinema.LumaCinema.metainfo.xml"
        verified = MODULE.verify_metainfo(REPO_ROOT, explicit_metainfo=repo_metainfo)
        self.assertEqual(verified, repo_metainfo)


if __name__ == "__main__":
    unittest.main()
