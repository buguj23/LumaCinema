#!/usr/bin/env python3
"""Unit tests for headless_matrix.py subsurface telemetry validation and Markdown scorecard."""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

TESTS_DIR = Path(__file__).resolve().parent
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))

import headless_matrix as hm  # noqa: E402


def _base_report(*, wayland_connected: bool, globals_map: dict[str, int], subsurface: dict) -> dict:
    return {
        "schemaVersion": 1,
        "env": {"displayServer": "wayland" if wayland_connected else "x11"},
        "wayland": {
            "connected": wayland_connected,
            "globals": globals_map,
            "activeProtocols": list(globals_map.keys()),
        },
        "gpu": {
            "rhiBackend": "vulkan",
            "renderPath": "unified_scenegraph",
            "isSoftwareRasterizer": True,
            "vulkanDeviceType": "cpu",
        },
        "displayColor": {"noDoubleIccInvariant": True},
        "video": {"decodedFrames": 12, "activeTier": 3, "hwdecActive": "software", "hdrFormat": "HDR10"},
        "subsurface": subsurface,
        "audio": {"backend": "pipewire", "sampleRateSrcHz": 48000, "detectedSinks": ["ci-stereo-48k"]},
        "sync": {"clockMaster": "audio"},
        "desktop": {"idleInhibitActive": False},
        "process": {"rssMB": 92.5, "fdCount": 42, "startupMs": 180, "qmlErrorCount": 0},
        "invariants": {
            "noDoubleInhibit": True,
            "noDoubleIcc": True,
            "bitPerfectNoResample": True,
            "passthroughNoDisplayResample": True,
            "zeroGlFinishStall": True,
            "zeroCrash": True,
        },
    }


class HeadlessMatrixSubsurfaceTests(unittest.TestCase):
    def test_weston_subsurface_without_color_management_passes(self) -> None:
        rep = _base_report(
            wayland_connected=True,
            globals_map={"wl_compositor": 4, "wl_subcompositor": 1, "wp_viewporter": 1},
            subsurface={
                "available": True,
                "attached": True,
                "placedBelowParent": True,
                "emptyInputRegion": True,
                "colorManagementAdvertised": False,
                "colorManagementForwarded": False,
                "rapidPausedResizeTested": True,
                "rapidPausedResizeCompleted": True,
                "rapidPausedResizeSteps": 12,
                "fallbackMode": "wayland_subsurface",
                "fallbackReason": "",
            },
        )
        errs = hm.validate_pipeline_json(
            rep,
            compositor="weston",
            renderer="lavapipe",
            profile="subsurface",
            expect_pipewire=True,
            is_headless=True,
        )
        self.assertEqual(errs, [])

    def test_kwin6_subsurface_with_color_management_forwarding_passes(self) -> None:
        rep = _base_report(
            wayland_connected=True,
            globals_map={"wl_compositor": 4, "wl_subcompositor": 1, "wp_color_manager_v1": 1},
            subsurface={
                "available": True,
                "attached": True,
                "placedBelowParent": True,
                "emptyInputRegion": True,
                "colorManagementAdvertised": True,
                "colorManagementForwarded": True,
                "rapidPausedResizeTested": True,
                "rapidPausedResizeCompleted": True,
                "rapidPausedResizeSteps": 12,
                "fallbackMode": "wayland_subsurface",
                "fallbackReason": "",
            },
        )
        errs = hm.validate_pipeline_json(
            rep,
            compositor="kwin6",
            renderer="lavapipe",
            profile="subsurface",
            expect_pipewire=True,
            is_headless=True,
        )
        self.assertEqual(errs, [])

    def test_missing_place_below_or_non_empty_input_region_fails(self) -> None:
        rep = _base_report(
            wayland_connected=True,
            globals_map={"wl_compositor": 4, "wl_subcompositor": 1, "wp_color_manager_v1": 1},
            subsurface={
                "available": True,
                "attached": True,
                "placedBelowParent": False,
                "emptyInputRegion": False,
                "colorManagementAdvertised": True,
                "colorManagementForwarded": False,
                "rapidPausedResizeTested": True,
                "rapidPausedResizeCompleted": False,
                "rapidPausedResizeSteps": 12,
                "fallbackMode": "wayland_subsurface",
                "fallbackReason": "",
            },
        )
        errs = hm.validate_pipeline_json(
            rep,
            compositor="kwin6",
            renderer="lavapipe",
            profile="subsurface",
            expect_pipewire=True,
            is_headless=True,
        )
        joined = "\n".join(errs)
        self.assertIn("placedBelowParent=true", joined)
        self.assertIn("emptyInputRegion=true", joined)
        self.assertIn("rapidPausedResizeCompleted=true", joined)
        self.assertIn("colorManagementForwarded", joined)

    def test_xvfb_x11_explicit_fallback_passes(self) -> None:
        rep = _base_report(
            wayland_connected=False,
            globals_map={},
            subsurface={
                "available": False,
                "attached": False,
                "placedBelowParent": False,
                "emptyInputRegion": False,
                "colorManagementAdvertised": False,
                "colorManagementForwarded": False,
                "rapidPausedResizeTested": True,
                "rapidPausedResizeCompleted": True,
                "rapidPausedResizeSteps": 12,
                "fallbackMode": "x11_embedded_opengl",
                "fallbackReason": "X11 session; Wayland subsurface unavailable",
            },
        )
        errs = hm.validate_pipeline_json(
            rep,
            compositor="xvfb-x11",
            renderer="auto",
            profile="subsurface",
            expect_pipewire=True,
            is_headless=True,
        )
        self.assertEqual(errs, [])

    def test_scorecard_renders_subsurface_section(self) -> None:
        rep = _base_report(
            wayland_connected=True,
            globals_map={"wl_compositor": 4, "wl_subcompositor": 1, "wp_color_manager_v1": 1},
            subsurface={
                "available": True,
                "attached": True,
                "placedBelowParent": True,
                "emptyInputRegion": True,
                "colorManagementAdvertised": True,
                "colorManagementForwarded": True,
                "rapidPausedResizeTested": True,
                "rapidPausedResizeCompleted": True,
                "rapidPausedResizeSteps": 12,
                "fallbackMode": "wayland_subsurface",
                "fallbackReason": "",
            },
        )
        case = hm.CaseResult(
            compositor="kwin6",
            renderer="lavapipe",
            case_name="subsurface_resize",
            profile="subsurface",
            passed=True,
            summary=hm._extract_summary(rep),
        )
        md = hm.render_markdown_scorecard("kwin6", [case], None, None, None)
        self.assertIn("Wayland Subsurface, Rapid Paused Resize & Protocol Forwarding", md)
        self.assertIn("`subsurface_resize`", md)
        self.assertIn("`forwarded`", md)
        self.assertIn("`wayland_subsurface`", md)

    def test_upscale_shader_regression_pins_embedded_mode(self) -> None:
        import tempfile
        from unittest import mock
        import upscale_shader_regression as usr

        captured_env: dict[str, str] = {}

        class _BoomPopen:
            def __init__(self, _cmd, env=None, **_kwargs):
                if isinstance(env, dict):
                    captured_env.update(env)
                raise RuntimeError("sentinel-stop-after-env-capture")

        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            media = tmp / "fixture.mkv"
            media.write_bytes(b"stub")
            with mock.patch.object(usr.subprocess, "Popen", side_effect=_BoomPopen):
                res = usr.run_upscale_shader_regression(
                    player_bin=tmp / "luma-cinema",
                    base_env={"XDG_SESSION_TYPE": "wayland"},
                    out_dir=tmp / "out",
                    media_path=media,
                    compositor="labwc",
                    renderer="auto",
                )
        self.assertEqual(captured_env.get("LUMA_DIRECT_EMBED_MODE"), "embedded")
        self.assertFalse(res.get("passed"))


if __name__ == "__main__":
    unittest.main()
