#!/usr/bin/env python3
"""Unit tests for separated native HDR HIL verification modes (Issue #29)."""

from __future__ import annotations

import copy
import subprocess
import sys
import unittest
from pathlib import Path

TESTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TESTS_DIR.parent
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))

import hil_native_hdr_checks as nhc  # noqa: E402

HIL_SCRIPT = REPO_ROOT / "scripts/luma-hil-check.sh"


def _make_probe(*, exit_code: int = 0, timed_out: bool = False) -> dict:
    return {
        "name": "native_hdr",
        "profile": "hdr",
        "media": "/tmp/hevc_hdr10_10bit.mkv",
        "exitCode": exit_code,
        "timedOut": timed_out,
        "elapsedMs": 2050.0,
        "pipelineJson": "/tmp/hil_probe_native_hdr.json",
        "pipelineLoaded": True,
    }


def _make_software_pipeline() -> dict:
    return {
        "schemaVersion": 1,
        "video": {
            "engine": "libplacebo_native",
            "interopSyncMode": "shared_vulkan_queue",
            "hdrFormat": "HDR10",
            "bitDepth": 10,
            "nativeEngine": {
                "active": True,
                "selected": True,
                "fallbackReason": "",
                "details": {
                    "backend": "libplacebo_vulkan",
                    "deviceName": "NVIDIA GeForce RTX 4060 Laptop GPU",
                    "deviceUuid": "ef48281f8574a841ff7733d604211ce5",
                    "hardwareDevice": True,
                    "softwareDevice": False,
                },
                "renderSettings": {
                    "sceneGraphEngine": "libplacebo_native",
                    "sceneGraphFrameColor": {
                        "primaries": "bt2020",
                        "transfer": "smpte2084",
                        "matrix": "bt2020nc",
                        "range": "tv",
                    },
                },
                "playback": {
                    "presentedFrames": 51,
                    "hwdecOption": "no",
                    "cpuDecode": True,
                    "zeroCopy": False,
                    "outputColorSpace": "rec709_bt1886_100nits_sdr",
                    "physicalHdrActive": False,
                    "sourceColor": {
                        "primaries": "bt2020",
                        "transfer": "smpte2084",
                        "matrix": "bt2020nc",
                        "range": "tv",
                    },
                    "videoDecoder": {
                        "name": "hevc",
                        "mode": "software",
                        "zeroCopy": False,
                        "vaapiActive": False,
                        "requestedOption": "no",
                        "fallbackReason": "",
                        "hardwareConfigs": [{"deviceType": "vaapi", "pixelFormat": "vaapi"}],
                    },
                },
            },
        },
    }


def _make_vaapi_pipeline() -> dict:
    pipeline = _make_software_pipeline()
    playback = pipeline["video"]["nativeEngine"]["playback"]
    playback["hwdecOption"] = "vaapi"
    playback["cpuDecode"] = False
    playback["zeroCopy"] = True
    playback["videoDecoder"].update({
        "mode": "vaapi_dmabuf",
        "zeroCopy": True,
        "vaapiActive": True,
        "requestedOption": "vaapi",
        "pixelFormat": "vaapi",
        "swPixelFormat": "p010le",
    })
    return pipeline


class ModeParsingTests(unittest.TestCase):
    def test_default_modes_preserve_software_fallback_and_sdr_output(self) -> None:
        self.assertEqual(
            nhc.parse_native_hdr_modes(None),
            ["software-fallback", "output-color-space"],
        )
        self.assertEqual(
            nhc.parse_native_hdr_modes(""),
            ["software-fallback", "output-color-space"],
        )

    def test_single_and_combined_valid_modes(self) -> None:
        self.assertEqual(nhc.parse_native_hdr_modes("software-fallback"), ["software-fallback"])
        self.assertEqual(nhc.parse_native_hdr_modes("vaapi-dmabuf"), ["vaapi-dmabuf"])
        self.assertEqual(nhc.parse_native_hdr_modes("output-color-space"), ["output-color-space"])
        self.assertEqual(nhc.parse_native_hdr_modes("physical-hdr-scanout"), ["physical-hdr-scanout"])
        self.assertEqual(
            nhc.parse_native_hdr_modes("vaapi-dmabuf, output-color-space, vaapi-dmabuf"),
            ["vaapi-dmabuf", "output-color-space"],
        )
        self.assertEqual(
            nhc.parse_native_hdr_modes("vaapi-dmabuf,physical-hdr-scanout"),
            ["vaapi-dmabuf", "physical-hdr-scanout"],
        )

    def test_invalid_and_conflicting_modes_raise(self) -> None:
        with self.assertRaises(ValueError):
            nhc.parse_native_hdr_modes("unknown-mode")
        with self.assertRaises(ValueError):
            nhc.parse_native_hdr_modes("software-fallback,")
        with self.assertRaises(ValueError):
            nhc.parse_native_hdr_modes("software-fallback,vaapi-dmabuf")
        with self.assertRaises(ValueError):
            nhc.parse_native_hdr_modes("output-color-space,physical-hdr-scanout")


class SoftwareFallbackModeTests(unittest.TestCase):
    def test_software_fallback_passes_and_records_honest_unverified_hw_and_hdr(self) -> None:
        res = nhc.evaluate_native_hdr_probe(
            _make_probe(),
            _make_software_pipeline(),
            input_kind="synthetic_fixture",
            modes="software-fallback",
        )
        self.assertTrue(res["passed"], res["failures"])
        self.assertEqual(res["modes"], ["software-fallback"])
        self.assertEqual(res["checks"]["softwareFallback"]["status"], "passed")
        self.assertTrue(res["checks"]["softwareFallback"]["verified"])
        self.assertTrue(res["checks"]["softwareFallback"]["required"])

        # Observational checks stay honest and non-failing.
        self.assertEqual(res["checks"]["vaapiDmabufHardware"]["status"], "unverified")
        self.assertFalse(res["checks"]["vaapiDmabufHardware"]["verified"])
        self.assertFalse(res["checks"]["vaapiDmabufHardware"]["required"])
        self.assertTrue(res["checks"]["vaapiDmabufHardware"]["passed"])

        self.assertEqual(res["checks"]["outputColorSpace"]["status"], "passed")
        self.assertTrue(res["checks"]["outputColorSpace"]["verified"])
        self.assertFalse(res["checks"]["outputColorSpace"]["required"])

        self.assertEqual(res["checks"]["physicalHdrScanout"]["status"], "unverified")
        self.assertFalse(res["checks"]["physicalHdrScanout"]["verified"])
        self.assertFalse(res["checks"]["physicalHdrScanout"]["required"])
        self.assertTrue(res["checks"]["physicalHdrScanout"]["passed"])

    def test_software_fallback_fails_when_vaapi_hardware_is_active(self) -> None:
        res = nhc.evaluate_native_hdr_probe(
            _make_probe(),
            _make_vaapi_pipeline(),
            input_kind="synthetic_fixture",
            modes="software-fallback",
        )
        self.assertFalse(res["passed"])
        self.assertEqual(res["checks"]["softwareFallback"]["status"], "failed")
        self.assertFalse(res["checks"]["softwareFallback"]["verified"])
        self.assertIn("software fallback decode not confirmed", res["failures"])
        # VA-API check honestly observes that VA-API was active.
        self.assertEqual(res["checks"]["vaapiDmabufHardware"]["status"], "passed")
        self.assertTrue(res["checks"]["vaapiDmabufHardware"]["verified"])

    def test_software_fallback_fails_when_decoder_name_missing(self) -> None:
        pipeline = _make_software_pipeline()
        pipeline["video"]["nativeEngine"]["playback"]["videoDecoder"]["name"] = ""
        res = nhc.evaluate_native_hdr_probe(
            _make_probe(),
            pipeline,
            input_kind="synthetic_fixture",
            modes="software-fallback",
        )
        self.assertFalse(res["passed"])
        self.assertEqual(res["checks"]["softwareFallback"]["status"], "failed")


class VaapiDmabufModeTests(unittest.TestCase):
    def test_vaapi_dmabuf_hardware_positive_passes(self) -> None:
        res = nhc.evaluate_native_hdr_probe(
            _make_probe(),
            _make_vaapi_pipeline(),
            input_kind="local_file",
            modes="vaapi-dmabuf,output-color-space",
        )
        self.assertTrue(res["passed"], res["failures"])
        self.assertEqual(res["checks"]["vaapiDmabufHardware"]["status"], "passed")
        self.assertTrue(res["checks"]["vaapiDmabufHardware"]["verified"])
        self.assertTrue(res["checks"]["vaapiDmabufHardware"]["required"])
        self.assertEqual(res["checks"]["softwareFallback"]["status"], "not_active")
        self.assertFalse(res["checks"]["softwareFallback"]["verified"])
        self.assertTrue(res["checks"]["softwareFallback"]["passed"])
        self.assertEqual(res["checks"]["outputColorSpace"]["status"], "passed")
        self.assertEqual(res["checks"]["physicalHdrScanout"]["status"], "unverified")
        self.assertFalse(res["checks"]["physicalHdrScanout"]["verified"])
        self.assertTrue(res["checks"]["physicalHdrScanout"]["passed"])

    def test_vaapi_dmabuf_fails_on_software_fallback(self) -> None:
        res = nhc.evaluate_native_hdr_probe(
            _make_probe(),
            _make_software_pipeline(),
            input_kind="synthetic_fixture",
            modes="vaapi-dmabuf",
        )
        self.assertFalse(res["passed"])
        self.assertEqual(res["checks"]["vaapiDmabufHardware"]["status"], "failed")
        self.assertFalse(res["checks"]["vaapiDmabufHardware"]["verified"])
        self.assertIn("VA-API DMA-BUF hardware decode not confirmed", res["failures"])

    def test_vaapi_dmabuf_rejects_partial_or_inconsistent_telemetry(self) -> None:
        for field_mutation in (
            lambda p: p["video"]["nativeEngine"]["playback"].__setitem__("cpuDecode", True),
            lambda p: p["video"]["nativeEngine"]["playback"].__setitem__("zeroCopy", False),
            lambda p: p["video"]["nativeEngine"]["playback"]["videoDecoder"].__setitem__("zeroCopy", False),
            lambda p: p["video"]["nativeEngine"]["playback"]["videoDecoder"].__setitem__("vaapiActive", False),
            lambda p: p["video"]["nativeEngine"]["playback"]["videoDecoder"].__setitem__("mode", "software"),
        ):
            pipeline = _make_vaapi_pipeline()
            field_mutation(pipeline)
            res = nhc.evaluate_native_hdr_probe(
                _make_probe(),
                pipeline,
                input_kind="synthetic_fixture",
                modes="vaapi-dmabuf",
            )
            self.assertFalse(res["passed"], f"Expected failure for mutated VA-API pipeline: {res}")
            self.assertFalse(res["checks"]["vaapiDmabufHardware"]["verified"])


class OutputColorSpaceModeTests(unittest.TestCase):
    def test_output_color_space_passes_for_both_software_and_vaapi_decode(self) -> None:
        for pipeline in (_make_software_pipeline(), _make_vaapi_pipeline()):
            res = nhc.evaluate_native_hdr_probe(
                _make_probe(),
                pipeline,
                input_kind="synthetic_fixture",
                modes="output-color-space",
            )
            self.assertTrue(res["passed"], res["failures"])
            self.assertEqual(res["checks"]["outputColorSpace"]["status"], "passed")
            self.assertTrue(res["checks"]["outputColorSpace"]["verified"])
            self.assertTrue(res["checks"]["outputColorSpace"]["required"])

    def test_output_color_space_fails_when_mismatched_or_missing(self) -> None:
        for bad_value in ("bt2020_pq_hdr10", "", None):
            pipeline = _make_software_pipeline()
            pipeline["video"]["nativeEngine"]["playback"]["outputColorSpace"] = bad_value
            res = nhc.evaluate_native_hdr_probe(
                _make_probe(),
                pipeline,
                input_kind="synthetic_fixture",
                modes="output-color-space",
            )
            self.assertFalse(res["passed"])
            self.assertEqual(res["checks"]["outputColorSpace"]["status"], "failed")
            self.assertFalse(res["checks"]["outputColorSpace"]["verified"])
            self.assertIn(
                f"output color space is not {nhc.EXPECTED_SDR_OUTPUT_COLOR_SPACE}",
                res["failures"],
            )


class PhysicalHdrScanoutModeTests(unittest.TestCase):
    def test_physical_hdr_scanout_required_fails_honestly_when_unverified(self) -> None:
        for phys_value in (False, None):
            pipeline = _make_software_pipeline()
            pipeline["video"]["nativeEngine"]["playback"]["physicalHdrActive"] = phys_value
            res = nhc.evaluate_native_hdr_probe(
                _make_probe(),
                pipeline,
                input_kind="local_file",
                modes="physical-hdr-scanout",
            )
            self.assertFalse(res["passed"])
            self.assertEqual(res["checks"]["physicalHdrScanout"]["status"], "unverified")
            self.assertFalse(res["checks"]["physicalHdrScanout"]["verified"])
            self.assertTrue(res["checks"]["physicalHdrScanout"]["required"])
            self.assertFalse(res["checks"]["physicalHdrScanout"]["passed"])
            self.assertIn("physical HDR scanout not verified", res["failures"])

    def test_physical_hdr_scanout_verified_passes_when_active_with_hdr_output(self) -> None:
        pipeline = _make_vaapi_pipeline()
        playback = pipeline["video"]["nativeEngine"]["playback"]
        playback["physicalHdrActive"] = True
        playback["outputColorSpace"] = "bt2020_smpte2084_hdr10"
        res = nhc.evaluate_native_hdr_probe(
            _make_probe(),
            pipeline,
            input_kind="local_file",
            modes="physical-hdr-scanout",
        )
        self.assertTrue(res["passed"], res["failures"])
        self.assertEqual(res["checks"]["physicalHdrScanout"]["status"], "verified")
        self.assertTrue(res["checks"]["physicalHdrScanout"]["verified"])
        self.assertTrue(res["checks"]["physicalHdrScanout"]["passed"])
        # Observational outputColorSpace honestly records non-SDR value without failing.
        self.assertEqual(res["checks"]["outputColorSpace"]["status"], "observed")
        self.assertFalse(res["checks"]["outputColorSpace"]["verified"])
        self.assertTrue(res["checks"]["outputColorSpace"]["passed"])

    def test_physical_hdr_scanout_fails_on_contradictory_sdr_output(self) -> None:
        pipeline = _make_software_pipeline()
        pipeline["video"]["nativeEngine"]["playback"]["physicalHdrActive"] = True
        # outputColorSpace is still rec709_bt1886_100nits_sdr -> contradictory!
        for modes in ("software-fallback,output-color-space", "physical-hdr-scanout"):
            res = nhc.evaluate_native_hdr_probe(
                _make_probe(),
                copy.deepcopy(pipeline),
                input_kind="synthetic_fixture",
                modes=modes,
            )
            self.assertFalse(res["passed"])
            self.assertEqual(res["checks"]["physicalHdrScanout"]["status"], "failed")
            self.assertFalse(res["checks"]["physicalHdrScanout"]["verified"])
            self.assertFalse(res["checks"]["physicalHdrScanout"]["passed"])
            self.assertIn("physical HDR scanout telemetry contradicts SDR output", res["failures"])


class BaseChecksAndFormattingTests(unittest.TestCase):
    def test_software_gpu_fails_base_hardware_gpu_check(self) -> None:
        pipeline = _make_software_pipeline()
        details = pipeline["video"]["nativeEngine"]["details"]
        details["hardwareDevice"] = False
        details["softwareDevice"] = True
        res = nhc.evaluate_native_hdr_probe(
            _make_probe(),
            pipeline,
            input_kind="synthetic_fixture",
        )
        self.assertFalse(res["passed"])
        self.assertIn("hardware GPU confirmed", res["failures"])

    def test_markdown_rendering_contains_all_four_checks(self) -> None:
        res = nhc.evaluate_native_hdr_probe(
            _make_probe(),
            _make_software_pipeline(),
            input_kind="synthetic_fixture",
        )
        md = "\n".join(nhc.format_native_hdr_markdown(res))
        for token in (
            "softwareFallback",
            "vaapiDmabufHardware",
            "outputColorSpace",
            "physicalHdrScanout",
            "software-fallback, output-color-space",
            "unverified",
        ):
            self.assertIn(token, md)

    def test_missing_media_result_shape(self) -> None:
        res = nhc.build_missing_media_result("local_file", "vaapi-dmabuf")
        self.assertFalse(res["passed"])
        self.assertEqual(res["modes"], ["vaapi-dmabuf"])
        self.assertEqual(res["failures"], ["HDR media unavailable"])


class HilScriptCliModeTests(unittest.TestCase):
    def test_help_documents_native_hdr_mode_and_all_four_modes(self) -> None:
        proc = subprocess.run(
            ["bash", str(HIL_SCRIPT), "--help"],
            capture_output=True,
            text=True,
            check=True,
        )
        for token in (
            "--check-native-hdr",
            "--native-hdr-mode",
            "software-fallback",
            "vaapi-dmabuf",
            "output-color-space",
            "physical-hdr-scanout",
        ):
            self.assertIn(token, proc.stdout)

    def test_invalid_and_conflicting_cli_modes_exit_2(self) -> None:
        for args in (
            ["--native-hdr-mode", "bogus-mode"],
            ["--native-hdr-mode", "software-fallback,vaapi-dmabuf"],
            ["--native-hdr-mode", "output-color-space,physical-hdr-scanout"],
            ["--check-host-only", "--native-hdr-mode", "vaapi-dmabuf"],
        ):
            proc = subprocess.run(
                ["bash", str(HIL_SCRIPT), *args],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.returncode, 2, f"args={args} stdout={proc.stdout} stderr={proc.stderr}")


if __name__ == "__main__":
    unittest.main()
