#!/usr/bin/env python3
import importlib.util
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parent.parent
QT_SDK_SCRIPT = REPO_ROOT / "packaging/ci/qt-sdk-source.py"
ICU_LICENSE_SRC = REPO_ROOT / "LICENSES/THIRD_PARTY/ICU-73.2-LICENSE.txt"
CHECK_OVERRIDE_SCRIPT = REPO_ROOT / "packaging/debian/check-qt-override.sh"

_SPEC = importlib.util.spec_from_file_location("qt_sdk_source", QT_SDK_SCRIPT)
qt_sdk_source = importlib.util.module_from_spec(_SPEC)
assert _SPEC.loader is not None
_SPEC.loader.exec_module(qt_sdk_source)


def _create_fake_pkg_root(root: Path, rel_libdir: str) -> Path:
    """Create a minimal staged root with valid Qt 6.7.3 + ICU 73.2 ELF stubs."""
    lgpl = root / "usr/share/licenses/lumacinema/LGPL-3.0-or-later.txt"
    lgpl.parent.mkdir(parents=True, exist_ok=True)
    lgpl.write_text("GNU LESSER GENERAL PUBLIC LICENSE Version 3\n", encoding="utf-8")

    icu_lic = root / qt_sdk_source.ICU_LICENSE
    icu_lic.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(ICU_LICENSE_SRC, icu_lic)

    libdir = root / rel_libdir
    libdir.mkdir(parents=True, exist_ok=True)

    # Minimal ELF header + embedded Qt 6.7.3 version marker expected by source_record().
    qtcore_real = libdir / "libQt6Core.so.6.7.3"
    qtcore_real.write_bytes(b"\x7fELF\x02\x01\x01\x00\x00Qt 6.7.3 (x86_64-little_endian-lp64)\x00")
    (libdir / "libQt6Core.so.6").symlink_to(qtcore_real.name)

    for comp in ("data", "i18n", "uc"):
        real = libdir / f"libicu{comp}.so.73.2"
        real.write_bytes(b"\x7fELF\x02\x01\x01\x00" + comp.encode())
        (libdir / f"libicu{comp}.so.73").symlink_to(real.name)

    return libdir


def _fake_readelf(cmd, text=True, **kwargs):
    target = Path(cmd[-1]).name
    if target.startswith("libQt6Core.so"):
        return (
            " 0x0000000000000001 (NEEDED) Shared library: [libicudata.so.73]\n"
            " 0x0000000000000001 (NEEDED) Shared library: [libicui18n.so.73]\n"
            " 0x0000000000000001 (NEEDED) Shared library: [libicuuc.so.73]\n"
        )
    if target.endswith(".so.73.2"):
        soname = target.removesuffix(".2")
        return f" 0x000000000000000e (SONAME) Library soname: [{soname}]\n"
    raise AssertionError(f"Unexpected readelf target: {target}")


class QtSdkSourceTests(unittest.TestCase):
    def _run_main(self, argv):
        with mock.patch.object(sys, "argv", ["qt-sdk-source.py", *argv]), \
             mock.patch.object(qt_sdk_source.subprocess, "check_output", side_effect=_fake_readelf):
            qt_sdk_source.main()

    def test_record_and_verify_clean_layout(self):
        for rel_libdir in ("usr/lib/lumacinema/qt6/lib", "usr/lib"):
            with self.subTest(rel_libdir=rel_libdir), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                _create_fake_pkg_root(root, rel_libdir)
                self._run_main(["record", str(root), rel_libdir])
                self._run_main(["verify", str(root), rel_libdir])
                self.assertTrue((root / qt_sdk_source.RECORD).is_file())
                self.assertTrue((root / qt_sdk_source.ICU_RECORD).is_file())

    def test_forbidden_libraries_rejected_in_record_and_verify(self):
        forbidden_names = (
            "libQt6ShaderTools.so.6",
            "libQt6ShaderTools.so.6.7.3",
            "libQt6Quick3D.so.6",
            "libQt6Quick3DRuntimeRender.so.6.7.3",
            "libQt6SpatialAudio.so.6",
        )
        for rel_libdir in ("usr/lib/lumacinema/qt6/lib", "usr/lib"):
            for filename in forbidden_names:
                with self.subTest(rel_libdir=rel_libdir, filename=filename), tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    libdir = _create_fake_pkg_root(root, rel_libdir)

                    # First record a clean layout so we can also test verify mode.
                    self._run_main(["record", str(root), rel_libdir])

                    # Drop a forbidden library and confirm BOTH record and verify fail non-zero.
                    (libdir / filename).write_bytes(b"\x7fELF")
                    with self.assertRaises(SystemExit) as verify_exc:
                        self._run_main(["verify", str(root), rel_libdir])
                    self.assertNotEqual(verify_exc.exception.code, 0)

                    with self.assertRaises(SystemExit) as record_exc:
                        self._run_main(["record", str(root), rel_libdir])
                    self.assertNotEqual(record_exc.exception.code, 0)

    def test_check_qt_override_script_with_real_elf(self):
        gcc = shutil.which("gcc")
        if not gcc:
            self.skipTest("gcc not available for ELF loader test")

        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            bundled_dir = base / "usr/lib/lumacinema/qt6/lib"
            libexec_dir = base / "usr/libexec/lumacinema"
            bin_dir = base / "usr/bin"
            bundled_dir.mkdir(parents=True)
            libexec_dir.mkdir(parents=True)
            bin_dir.mkdir(parents=True)

            # Build a real dummy libQt6Core.so.6.7.3 + SONAME symlink libQt6Core.so.6
            lib_c = base / "qtcore.c"
            lib_c.write_text("int luma_qtcore_stub(void) { return 42; }\n", encoding="utf-8")
            subprocess.run(
                [
                    gcc, "-shared", "-fPIC",
                    "-Wl,-soname,libQt6Core.so.6",
                    str(lib_c),
                    "-o", str(bundled_dir / "libQt6Core.so.6.7.3"),
                ],
                check=True,
            )
            (bundled_dir / "libQt6Core.so.6").symlink_to("libQt6Core.so.6.7.3")

            # Build a real executable linked against libQt6Core.so.6 with DT_RUNPATH
            bin_c = base / "main.c"
            bin_c.write_text(
                "extern int luma_qtcore_stub(void);\n"
                "int main(void) { return luma_qtcore_stub() == 42 ? 0 : 1; }\n",
                encoding="utf-8",
            )
            real_bin = libexec_dir / "luma-cinema.bin"
            subprocess.run(
                [
                    gcc, str(bin_c),
                    f"-L{bundled_dir}", "-l:libQt6Core.so.6",
                    "-Wl,--enable-new-dtags",
                    "-Wl,-rpath,$ORIGIN/../../lib/lumacinema/qt6/lib",
                    "-o", str(real_bin),
                ],
                check=True,
            )

            # Wrapper matching packaging/debian/build-deb.sh (appending bundled_dir after user LD_LIBRARY_PATH)
            append_wrapper = bin_dir / "luma-cinema"
            append_wrapper.write_text(
                "#!/bin/bash\n"
                "set -euo pipefail\n"
                "if [[ -n \"${LD_LIBRARY_PATH:-}\" ]]; then\n"
                f"    export LD_LIBRARY_PATH=\"${{LD_LIBRARY_PATH}}:{bundled_dir}\"\n"
                "else\n"
                f"    export LD_LIBRARY_PATH=\"{bundled_dir}\"\n"
                "fi\n"
                f"exec \"{real_bin}\" \"$@\"\n",
                encoding="utf-8",
            )
            append_wrapper.chmod(0o755)

            result = subprocess.run(
                ["bash", str(CHECK_OVERRIDE_SCRIPT), str(append_wrapper), str(bundled_dir)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(result.returncode, 0, msg=result.stdout + result.stderr)

            # Confirm a broken prepending wrapper fails the same check
            prepend_wrapper = bin_dir / "luma-cinema-prepend"
            prepend_wrapper.write_text(
                "#!/bin/bash\n"
                "set -euo pipefail\n"
                f"export LD_LIBRARY_PATH=\"{bundled_dir}${{LD_LIBRARY_PATH:+:${{LD_LIBRARY_PATH}}}}\"\n"
                f"exec \"{real_bin}\" \"$@\"\n",
                encoding="utf-8",
            )
            prepend_wrapper.chmod(0o755)

            bad = subprocess.run(
                ["bash", str(CHECK_OVERRIDE_SCRIPT), str(prepend_wrapper), str(bundled_dir)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(bad.returncode, 0)


if __name__ == "__main__":
    unittest.main()
