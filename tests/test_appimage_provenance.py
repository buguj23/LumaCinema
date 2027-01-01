#!/usr/bin/env python3
"""Unit tests for packaging/appimage/media-provenance.py and archive-media-source.py."""

import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock


REPO_ROOT = Path(__file__).resolve().parent.parent
PROVENANCE_SCRIPT = REPO_ROOT / "packaging/appimage/media-provenance.py"
ARCHIVE_SCRIPT = REPO_ROOT / "packaging/appimage/archive-media-source.py"


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


PROVENANCE = _load_module("media_provenance", PROVENANCE_SCRIPT)


class AppImageProvenanceTests(unittest.TestCase):
    def _make_appdir(self, base: Path) -> Path:
        appdir = base / "AppDir"
        (appdir / "usr/lib").mkdir(parents=True, exist_ok=True)
        return appdir

    def test_library_paths_tracks_all_ubuntu_libs_and_excludes_first_party_and_qt_sdk(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            appdir = self._make_appdir(Path(tmp))
            libdir = appdir / "usr/lib"

            # Expected tracked Ubuntu libraries (media + transitive non-media + distro ICU 74)
            tracked = (
                "libmpv.so.2",
                "libx264.so.164",
                "libpulsecommon-16.1.so",
                "libharfbuzz.so.0",
                "libicuuc.so.74",
            )
            for name in tracked:
                (libdir / name).write_bytes(b"\x7fELF" + name.encode())

            # Excluded first-party, Qt 6.7.3 SDK, and Qt SDK ICU 73.2 libraries
            (libdir / "libluma-placebo-libav.so.1").write_bytes(b"\x7fELF-luma")
            (libdir / "libQt6Core.so.6.7.3").write_bytes(b"\x7fELF-qtcore")
            (libdir / "libQt6Core.so.6").symlink_to("libQt6Core.so.6.7.3")
            (libdir / "libicuuc.so.73.2").write_bytes(b"\x7fELF-icu73")
            (libdir / "libicuuc.so.73").symlink_to("libicuuc.so.73.2")
            (libdir / "libicuuc.so").symlink_to("libicuuc.so.73.2")
            # Subdirectory (e.g. lumacinema/) must be ignored
            (libdir / "lumacinema").mkdir()
            (libdir / "lumacinema/libluma-placebo-libav.so.1").write_bytes(b"\x7fELF-sub")

            found = [p.name for p in PROVENANCE.library_paths(appdir)]
            self.assertEqual(found, sorted(tracked))

    def test_library_paths_rejects_missing_libmpv(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            appdir = self._make_appdir(Path(tmp))
            (appdir / "usr/lib/libx264.so.164").write_bytes(b"\x7fELF")
            with self.assertRaisesRegex(ValueError, "missing bundled libmpv"):
                PROVENANCE.library_paths(appdir)

    def test_library_paths_rejects_symlink_escapes_even_for_excluded_names(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            outside = base / "outside.so"
            outside.write_bytes(b"\x7fELF-outside")

            appdir = self._make_appdir(base)
            libdir = appdir / "usr/lib"
            (libdir / "libmpv.so.2").write_bytes(b"\x7fELF-mpv")
            (libdir / "libevil.so.1").symlink_to(outside)
            with self.assertRaisesRegex(ValueError, "Invalid bundled shared library path"):
                PROVENANCE.library_paths(appdir)

            (libdir / "libevil.so.1").unlink()
            (libdir / "libQt6Core.so.6").symlink_to(outside)
            with self.assertRaisesRegex(ValueError, "Invalid bundled shared library path"):
                PROVENANCE.library_paths(appdir)

    def test_record_and_verify_with_ldconfig_and_dpkg_fallback(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            appdir = self._make_appdir(base)
            libdir = appdir / "usr/lib"

            host_std = base / "host/usr/lib/x86_64-linux-gnu"
            host_priv = host_std / "pulseaudio"
            host_std.mkdir(parents=True)
            host_priv.mkdir(parents=True)

            mpv_bytes = b"\x7fELF-mpv-payload"
            x264_bytes = b"\x7fELF-x264-payload"
            pulse_bytes = b"\x7fELF-pulsecommon-payload"

            (libdir / "libmpv.so.2").write_bytes(mpv_bytes)
            (libdir / "libx264.so.164").write_bytes(x264_bytes)
            (libdir / "libpulsecommon-16.1.so").write_bytes(pulse_bytes)
            # Excluded Qt6 & ICU 73.2 should not appear in manifest
            (libdir / "libQt6Gui.so.6.7.3").write_bytes(b"\x7fELF-qtgui")
            (libdir / "libicudata.so.73.2").write_bytes(b"\x7fELF-icudata73")

            host_mpv = host_std / "libmpv.so.2"
            host_x264 = host_std / "libx264.so.164"
            host_pulse = host_priv / "libpulsecommon-16.1.so"
            host_mpv.write_bytes(mpv_bytes)
            host_x264.write_bytes(x264_bytes)
            host_pulse.write_bytes(pulse_bytes)

            build_ids = {
                str(libdir / "libmpv.so.2"): "aaaa1111",
                str(host_mpv): "aaaa1111",
                str(libdir / "libx264.so.164"): "bbbb2222",
                str(host_x264): "bbbb2222",
                str(libdir / "libpulsecommon-16.1.so"): "cccc3333",
                str(host_pulse): "cccc3333",
            }
            sonames = {
                str(libdir / "libmpv.so.2"): "libmpv.so.2",
                str(libdir / "libx264.so.164"): "libx264.so.164",
                str(libdir / "libpulsecommon-16.1.so"): "libpulsecommon-16.1.so",
            }
            pkg_map = {
                str(host_mpv): ("libmpv2:amd64", "0.37.0-1ubuntu4", "mpv", "0.37.0-1ubuntu4"),
                str(host_x264): ("libx264-164:amd64", "2:0.164.3108-1", "x264", "2:0.164.3108-1"),
                str(host_pulse): ("libpulse0:amd64", "1:16.1+dfsg1-2ubuntu10", "pulseaudio", "1:16.1+dfsg1-2ubuntu10"),
            }
            pkg_by_name = {v[0]: v for v in pkg_map.values()}

            # Fake /usr/share/doc/<pkg>/copyright files
            doc_root = base / "doc"
            for bin_pkg in ("libmpv2", "libx264-164", "libpulse0"):
                cpath = doc_root / bin_pkg / "copyright"
                cpath.parent.mkdir(parents=True, exist_ok=True)
                cpath.write_text(f"Copyright notice for {bin_pkg}\n", encoding="utf-8")

            def fake_command(*args):
                if args == ("ldconfig", "-p"):
                    # Intentionally omit libpulsecommon-16.1.so to exercise dpkg-query fallback
                    return (
                        "2 libs found in cache\n"
                        f"\tlibmpv.so.2 (libc6,x86-64) => {host_mpv}\n"
                        f"\tlibx264.so.164 (libc6,x86-64) => {host_x264}\n"
                    )
                if args[0] == "readelf" and args[1] == "-d":
                    return f" 0x0000000e (SONAME) Library soname: [{sonames[args[2]]}]\n"
                if args[0] == "readelf" and args[1] == "-n":
                    return f"    Build ID: {build_ids[args[2]]}\n"
                if args[:2] == ("dpkg-query", "-S"):
                    target = args[2]
                    if target == "*/libpulsecommon-16.1.so":
                        return f"libpulse0:amd64: {host_pulse}\n"
                    if target in pkg_map:
                        return f"{pkg_map[target][0]}: {target}\n"
                    raise subprocess.CalledProcessError(1, args)
                if args[:2] == ("dpkg-query", "-W"):
                    pkg = args[3]
                    return "\t".join(pkg_by_name[pkg])
                raise AssertionError(f"Unexpected command: {args}")

            def fake_package_notices(package, evidence):
                source = doc_root / package.split(":", 1)[0] / "copyright"
                return PROVENANCE.store_notice(source, evidence, Path(package) / "copyright")

            with mock.patch.object(PROVENANCE, "command", side_effect=fake_command), \
                 mock.patch.object(PROVENANCE, "package_notices", side_effect=fake_package_notices):
                PROVENANCE.record(appdir)
                PROVENANCE.verify(appdir)

                manifest = json.loads(
                    (appdir / PROVENANCE.EVIDENCE / "manifest.json").read_text(encoding="utf-8")
                )
                self.assertEqual(
                    sorted(manifest["libraries"].keys()),
                    ["libmpv.so.2", "libpulsecommon-16.1.so", "libx264.so.164"],
                )
                self.assertEqual(
                    sorted(manifest["notices"].keys()),
                    ["libmpv2:amd64", "libpulse0:amd64", "libx264-164:amd64"],
                )

                # Adding an untracked Ubuntu .so must fail verify()
                (libdir / "libextra.so.1").write_bytes(b"\x7fELF-extra")
                with self.assertRaisesRegex(ValueError, "inventory differ"):
                    PROVENANCE.verify(appdir)
                (libdir / "libextra.so.1").unlink()

                # Tampering with build ID must fail verify()
                build_ids[str(libdir / "libx264.so.164")] = "deadbeef"
                with self.assertRaisesRegex(ValueError, "identity mismatch"):
                    PROVENANCE.verify(appdir)
                build_ids[str(libdir / "libx264.so.164")] = "bbbb2222"

                # Tampering with copyright file must fail verify()
                (appdir / PROVENANCE.EVIDENCE / "libpulse0:amd64/copyright").write_text(
                    "tampered\n", encoding="utf-8"
                )
                with self.assertRaisesRegex(ValueError, "Missing or changed copyright evidence"):
                    PROVENANCE.verify(appdir)

    def test_archive_media_source_validation(self) -> None:
        import sys
        import types

        patched_modules = {}
        try:
            archive = _load_module("archive_media_source", ARCHIVE_SCRIPT)
        except ModuleNotFoundError:
            # Provide a minimal debian.deb822.Dsc parser when python3-debian is absent.
            class _MiniDsc(dict):
                def __init__(self, stream):
                    super().__init__()
                    text = stream.read().decode("utf-8")
                    key = None
                    for line in text.splitlines():
                        if not line.strip():
                            continue
                        if line.startswith((" ", "\t")) and key in ("Checksums-Sha256", "Files"):
                            parts = line.split()
                            field = "sha256" if key == "Checksums-Sha256" else "md5sum"
                            self[key].append({field: parts[0], "size": parts[1], "name": parts[2]})
                        elif ":" in line:
                            k, v = line.split(":", 1)
                            key = k.strip()
                            if key in ("Checksums-Sha256", "Files"):
                                self[key] = []
                            else:
                                self[key] = v.strip()

            deb_mod = types.ModuleType("debian")
            deb822_mod = types.ModuleType("debian.deb822")
            deb822_mod.Dsc = _MiniDsc
            deb_mod.deb822 = deb822_mod
            patched_modules = {"debian": deb_mod, "debian.deb822": deb822_mod}
            with mock.patch.dict(sys.modules, patched_modules):
                archive = _load_module("archive_media_source", ARCHIVE_SCRIPT)

        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            # Empty libraries manifest must fail closed
            empty_manifest = base / "empty.json"
            empty_manifest.write_text(json.dumps({"schema": 1, "libraries": {}}), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "Unsupported or empty"):
                archive.archive_sources(empty_manifest, base / "out.tar")

            # Invalid package/version names must fail closed
            bad_pkg_manifest = base / "bad.json"
            bad_pkg_manifest.write_text(
                json.dumps({
                    "schema": 1,
                    "libraries": {
                        "libfoo.so.1": {
                            "source_package": "../evil",
                            "source_version": "1.0-1",
                        }
                    },
                }),
                encoding="utf-8",
            )
            with self.assertRaisesRegex(ValueError, "Invalid source package or version"):
                archive.archive_sources(bad_pkg_manifest, base / "out.tar")

            # Valid .dsc + payload passes verify_source, tampered payload fails
            src_dir = base / "src"
            src_dir.mkdir()
            tarball = src_dir / "foo_1.0.orig.tar.xz"
            tarball.write_bytes(b"fake-source-tarball")
            digest = hashlib.sha256(tarball.read_bytes()).hexdigest()
            size = tarball.stat().st_size
            (src_dir / "foo_1.0-1.dsc").write_text(
                "Format: 3.0 (quilt)\n"
                "Source: foo\n"
                "Version: 1.0-1\n"
                f"Checksums-Sha256:\n {digest} {size} foo_1.0.orig.tar.xz\n"
                f"Files:\n {'0'*32} {size} foo_1.0.orig.tar.xz\n",
                encoding="utf-8",
            )
            archive.verify_source(src_dir, "foo", "1.0-1")

            tarball.write_bytes(b"tampered-tarball!!!")
            with self.assertRaisesRegex(ValueError, "checksum mismatch"):
                archive.verify_source(src_dir, "foo", "1.0-1")


    def test_package_notices_strips_trailing_sentence_period(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            doc_dir = base / "doc" / "libsample0"
            common_dir = base / "common-licenses"
            evidence = base / "evidence"
            doc_dir.mkdir(parents=True)
            common_dir.mkdir(parents=True)
            (doc_dir / "copyright").write_text(
                "See /usr/share/common-licenses/Apache-2.0.\n"
                "Also /usr/share/common-licenses/LGPL-2.1.. \n",
                encoding="utf-8",
            )
            (common_dir / "Apache-2.0").write_text("Apache License 2.0\n", encoding="utf-8")
            (common_dir / "LGPL-2.1").write_text("LGPL 2.1\n", encoding="utf-8")

            orig_path = PROVENANCE.Path
            def mapped_path(val):
                s = str(val)
                if s == "/usr/share/doc":
                    return base / "doc"
                if s == "/usr/share":
                    return base
                return orig_path(val)

            with mock.patch.object(PROVENANCE, "Path", side_effect=mapped_path):
                notices = PROVENANCE.package_notices("libsample0:amd64", evidence)
            self.assertIn("common-licenses/Apache-2.0", notices)
            self.assertIn("common-licenses/LGPL-2.1", notices)

    def test_package_notices_resolves_canonical_debian_aliases_and_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            doc_dir = base / "doc" / "libalias0"
            common_dir = base / "common-licenses"
            evidence = base / "evidence"
            doc_dir.mkdir(parents=True)
            common_dir.mkdir(parents=True)
            (doc_dir / "copyright").write_text(
                "See /usr/share/common-licenses/GPL-3.0\n"
                "and /usr/share/common-licenses/GPL-3.0+.\n"
                "and /usr/share/common-licenses/LGPL-2.1+\n",
                encoding="utf-8",
            )
            (common_dir / "GPL-3").write_text("GNU GPL v3\n", encoding="utf-8")
            (common_dir / "LGPL-2.1").write_text("GNU LGPL v2.1\n", encoding="utf-8")

            orig_path = PROVENANCE.Path
            def mapped_path(val):
                s = str(val)
                if s == "/usr/share/doc":
                    return base / "doc"
                if s == "/usr/share":
                    return base
                return orig_path(val)

            with mock.patch.object(PROVENANCE, "Path", side_effect=mapped_path):
                notices = PROVENANCE.package_notices("libalias0:amd64", evidence)
            self.assertIn("common-licenses/GPL-3", notices)
            self.assertIn("common-licenses/LGPL-2.1", notices)
            self.assertNotIn("common-licenses/GPL-3.0", notices)

            # Unknown missing license name must still fail closed with package context.
            (doc_dir / "copyright").write_text(
                "See /usr/share/common-licenses/NonExistent-9.9\n",
                encoding="utf-8",
            )
            with mock.patch.object(PROVENANCE, "Path", side_effect=mapped_path):
                with self.assertRaisesRegex(FileNotFoundError, r"NonExistent-9\.9.*libalias0:amd64"):
                    PROVENANCE.package_notices("libalias0:amd64", evidence)

    def test_archive_media_source_launchpad_fallback_and_integrity(self) -> None:
        import sys
        import types

        class _MiniDsc(dict):
            def __init__(self, stream):
                super().__init__()
                text = stream.read().decode("utf-8")
                key = None
                for line in text.splitlines():
                    if not line.strip():
                        continue
                    if line.startswith((" ", "\t")) and key in ("Checksums-Sha256", "Files"):
                        parts = line.split()
                        field = "sha256" if key == "Checksums-Sha256" else "md5sum"
                        self[key].append({field: parts[0], "size": parts[1], "name": parts[2]})
                    elif ":" in line:
                        k, v = line.split(":", 1)
                        key = k.strip()
                        if key in ("Checksums-Sha256", "Files"):
                            self[key] = []
                        else:
                            self[key] = v.strip()

        try:
            archive = _load_module("archive_media_source_lp", ARCHIVE_SCRIPT)
        except ModuleNotFoundError:
            deb_mod = types.ModuleType("debian")
            deb822_mod = types.ModuleType("debian.deb822")
            deb822_mod.Dsc = _MiniDsc
            deb_mod.deb822 = deb822_mod
            with mock.patch.dict(sys.modules, {"debian": deb_mod, "debian.deb822": deb822_mod}):
                archive = _load_module("archive_media_source_lp", ARCHIVE_SCRIPT)

        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp) / "pkg"
            tar_bytes = b"exact-ubuntu-source-tarball"
            tar_sha = hashlib.sha256(tar_bytes).hexdigest()
            dsc_bytes = (
                "Format: 3.0 (quilt)\n"
                "Source: gcc-14\n"
                "Version: 14.2.0-4ubuntu2~24.04.1\n"
                f"Checksums-Sha256:\n {tar_sha} {len(tar_bytes)} gcc-14_14.2.0.orig.tar.gz\n"
                f"Files:\n {'0'*32} {len(tar_bytes)} gcc-14_14.2.0.orig.tar.gz\n"
            ).encode("utf-8")
            dsc_sha = hashlib.sha256(dsc_bytes).hexdigest()
            base_url = "https://launchpad.net/ubuntu/+archive/primary/+sourcefiles/gcc-14/14.2.0-4ubuntu2~24.04.1"
            payloads = {
                f"{base_url}/gcc-14_14.2.0-4ubuntu2~24.04.1.dsc": dsc_bytes,
                f"{base_url}/gcc-14_14.2.0.orig.tar.gz": tar_bytes,
            }

            def fake_json(url: str):
                if "getPublishedSources" in url:
                    return {
                        "entries": [{
                            "source_package_name": "gcc-14",
                            "source_package_version": "14.2.0-4ubuntu2~24.04.1",
                            "distro_series_link": archive.NOBLE_SERIES_LINK,
                            "status": "Superseded",
                            "self_link": f"{archive.LAUNCHPAD_API}/+sourcepub/12345",
                        }]
                    }
                return [
                    {"url": f"{base_url}/gcc-14_14.2.0-4ubuntu2~24.04.1.dsc", "size": len(dsc_bytes), "sha256": dsc_sha},
                    {"url": f"{base_url}/gcc-14_14.2.0.orig.tar.gz", "size": len(tar_bytes), "sha256": tar_sha},
                ]

            def fake_download(url: str, target: Path, expected_size: int, expected_sha256: str):
                data = payloads[url]
                if len(data) != expected_size or hashlib.sha256(data).hexdigest() != expected_sha256:
                    raise ValueError("integrity mismatch")
                target.write_bytes(data)

            missing_cp = subprocess.CompletedProcess(
                ["apt-get", "source"], 100, stdout="",
                stderr="E: Can not find version '14.2.0-4ubuntu2~24.04.1' of package 'gcc-14'\n",
            )
            with mock.patch.object(archive.subprocess, "run", return_value=missing_cp), \
                 mock.patch.object(archive, "_https_get_json", side_effect=fake_json), \
                 mock.patch.object(archive, "_download_verified_file", side_effect=fake_download):
                archive.fetch_source([], dest, "gcc-14", "14.2.0-4ubuntu2~24.04.1")
            self.assertTrue((dest / "gcc-14_14.2.0.orig.tar.gz").is_file())

            # Refuses untrusted URL host on download helper.
            with self.assertRaisesRegex(ValueError, "Refusing unexpected Launchpad source file URL"):
                archive._download_verified_file(
                    "https://evil.example/ubuntu/+archive/primary/+sourcefiles/a/b",
                    Path(tmp) / "evil", 10, "0" * 64,
                )

            # Real non-superseded apt failure must NOT fall back to Launchpad.
            net_cp = subprocess.CompletedProcess(
                ["apt-get", "source"], 100, stdout="",
                stderr="E: Failed to fetch https://archive.ubuntu.com/...\n",
            )
            with mock.patch.object(archive.subprocess, "run", return_value=net_cp), \
                 mock.patch.object(archive, "fetch_source_from_launchpad") as lp_mock:
                with self.assertRaises(subprocess.CalledProcessError):
                    archive.fetch_source([], Path(tmp) / "pkg2", "gcc-14", "14.2.0-4ubuntu2~24.04.1")
                lp_mock.assert_not_called()


if __name__ == "__main__":
    unittest.main()
