#!/usr/bin/env python3
"""Unit tests for the 2x upscale shader pixel-regression & compile-error gate (Issue #40)."""

from __future__ import annotations

import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

TESTS_DIR = Path(__file__).resolve().parent
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))

import fixtures as fixtures_mod  # noqa: E402
import headless_matrix as hm_mod  # noqa: E402
import upscale_shader_regression as usr  # noqa: E402


def write_split_png(
    path: Path,
    width: int,
    height: int,
    top_rgb: tuple[int, int, int],
    bot_rgb: tuple[int, int, int],
    *,
    letterbox_y: int = 0,
) -> None:
    """Write an 8-bit RGB PNG with optional black letterbox bars and distinct top/bottom halves."""
    def chunk(kind: bytes, payload: bytes) -> bytes:
        return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", zlib.crc32(kind + payload))

    black_row = bytes((0, 0, 0)) * width
    top_row = bytes(top_rgb) * width
    bot_row = bytes(bot_rgb) * width
    mid = height // 2

    rows = []
    for y in range(height):
        if y < letterbox_y or y >= height - letterbox_y:
            rows.append(b"\x00" + black_row)
        elif y < mid:
            rows.append(b"\x00" + top_row)
        else:
            rows.append(b"\x00" + bot_row)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    path.write_bytes(
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(b"".join(rows)))
        + chunk(b"IEND", b"")
    )


class UpscaleShaderRegressionTests(unittest.TestCase):
    def test_upright_960x600_letterboxed_and_640x360_pass(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ref_png = Path(tmp) / "ref.png"
            shader_png = Path(tmp) / "artcnn.png"
            exact2x_png = Path(tmp) / "exact2x.png"

            # 960x600 window with 30px top/bottom letterbox -> 960x540 video rect (3.0x upscale)
            write_split_png(ref_png, 960, 600, (220, 200, 160), (44, 62, 86), letterbox_y=30)
            write_split_png(shader_png, 960, 600, (218, 198, 158), (46, 64, 88), letterbox_y=30)
            write_split_png(exact2x_png, 640, 360, (220, 200, 160), (44, 62, 86), letterbox_y=0)

            ref_stats = usr.analyze_upscale_frame(ref_png)
            self.assertEqual(ref_stats["videoWidth"], 960)
            self.assertEqual(ref_stats["videoHeight"], 540)
            self.assertAlmostEqual(ref_stats["upscaleFactorX"], 3.0, places=2)
            self.assertEqual(usr.evaluate_preset_frame("none", ref_stats, None, ""), [])

            shader_stats = usr.analyze_upscale_frame(shader_png)
            self.assertEqual(usr.evaluate_preset_frame("artcnn", shader_stats, ref_stats, ""), [])

            exact_stats = usr.analyze_upscale_frame(exact2x_png)
            self.assertEqual(exact_stats["videoWidth"], 640)
            self.assertEqual(exact_stats["videoHeight"], 360)
            self.assertAlmostEqual(exact_stats["upscaleFactorX"], 2.0, places=2)
            self.assertEqual(usr.evaluate_preset_frame("cunny", exact_stats, ref_stats, ""), [])

    def test_vertically_flipped_frame_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            flipped_png = Path(tmp) / "flipped.png"
            write_split_png(flipped_png, 960, 600, (44, 62, 86), (220, 200, 160), letterbox_y=30)
            stats = usr.analyze_upscale_frame(flipped_png)
            errs = usr.evaluate_preset_frame("artcnn", stats, None, "")
            self.assertTrue(any("orientation check failed" in e for e in errs), errs)

    def test_luma_collapse_y0_and_rgb_0_13_127_are_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            black_png = Path(tmp) / "black.png"
            blue_collapse_png = Path(tmp) / "blue_collapse.png"
            write_split_png(black_png, 640, 360, (0, 0, 0), (0, 0, 0))
            write_split_png(blue_collapse_png, 640, 360, (0, 13, 127), (0, 13, 127))

            black_stats = usr.analyze_upscale_frame(black_png)
            self.assertTrue(usr.is_luma_collapsed(black_stats))
            black_errs = usr.evaluate_preset_frame("cunny", black_stats, None, "")
            self.assertTrue(any("luma collapsed" in e for e in black_errs), black_errs)

            blue_stats = usr.analyze_upscale_frame(blue_collapse_png)
            self.assertTrue(usr.is_luma_collapsed(blue_stats))
            blue_errs = usr.evaluate_preset_frame("artcnn", blue_stats, None, "")
            self.assertTrue(any("luma collapsed" in e for e in blue_errs), blue_errs)

    def test_luminance_drift_from_reference_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ref_png = Path(tmp) / "ref.png"
            drifted_png = Path(tmp) / "drifted.png"
            write_split_png(ref_png, 640, 360, (220, 200, 160), (44, 62, 86))
            # Still upright and non-collapsed, but top band darkened by ~0.30 luma
            write_split_png(drifted_png, 640, 360, (140, 130, 110), (44, 62, 86))

            ref_stats = usr.analyze_upscale_frame(ref_png)
            drifted_stats = usr.analyze_upscale_frame(drifted_png)
            errs = usr.evaluate_preset_frame("fsrcnnx", drifted_stats, ref_stats, "")
            self.assertTrue(any("drifted from reference" in e for e in errs), errs)

    def test_surface_below_1_3x_or_640x360_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            small_png = Path(tmp) / "small.png"
            write_split_png(small_png, 320, 180, (220, 200, 160), (44, 62, 86))
            stats = usr.analyze_upscale_frame(small_png)
            errs = usr.evaluate_preset_frame("artcnn", stats, None, "")
            self.assertTrue(any("smaller than minimum" in e for e in errs), errs)
            self.assertTrue(any(">1.3x WHEN threshold" in e for e in errs), errs)

    def test_shader_compile_error_gate_catches_nvidia_and_mpv_errors(self) -> None:
        bad_logs = (
            "[mpv/vo/gpu/error] 0(42) : error C7621: #extension directive must occur before any non-preprocessor tokens\n"
            "[mpv/vo/gpu/error] fragment shader compilation failed (status=0)\n"
            "[mpv/vo/gpu/error] GL_EXT_spirv_intrinsics not supported on OpenGL\n"
        )
        found = usr.find_shader_compile_errors(bad_logs)
        self.assertEqual(len(found), 3, found)

        clean_logs = (
            "[mpv/cplayer/v] Loaded shader ArtCNN_C4F32.glcompat.glsl\n"
            "[mpv/vo/gpu/v] Compiling shader pass ArtCNN_C4F32 (status=1)\n"
        )
        self.assertEqual(usr.find_shader_compile_errors(clean_logs), [])

    def test_fixtures_upscale_encoder_patent_free_fallbacks(self) -> None:
        self.assertEqual(fixtures_mod.pick_upscale_encoder({"libx264", "libvpx-vp9"}), "libx264")
        self.assertEqual(fixtures_mod.pick_upscale_encoder({"libopenh264", "libvpx-vp9"}), "libopenh264")
        self.assertEqual(fixtures_mod.pick_upscale_encoder({"libvpx-vp9", "mpeg4"}), "libvpx-vp9")
        self.assertEqual(fixtures_mod.pick_upscale_encoder({"mpeg4", "ffv1"}), "mpeg4")
        self.assertEqual(fixtures_mod.pick_upscale_encoder({"ffv1", "rawvideo"}), "ffv1")
        self.assertEqual(fixtures_mod.pick_upscale_encoder({"rawvideo"}), "rawvideo")
        self.assertIn("upscale_orient_320x180.mkv", fixtures_mod.FIXTURE_SPECS)

    def test_headless_matrix_scorecard_renders_upscale_table(self) -> None:
        sample = {
            "renderer": "auto",
            "passed": True,
            "renderApiConstraint": "embedded libmpv always uses MPV_RENDER_API_TYPE_OPENGL",
            "compileErrors": [],
            "errors": [],
            "presets": [
                {
                    "preset": p,
                    "passed": True,
                    "durationMs": 420.0,
                    "metrics": {
                        "videoWidth": 960,
                        "videoHeight": 540,
                        "upscaleFactorX": 3.0,
                        "meanLuminance": 0.51,
                        "topMeanLuminance": 0.79,
                        "bottomMeanLuminance": 0.24,
                        "topMeanRgb": [220.0, 200.0, 160.0],
                        "bottomMeanRgb": [44.0, 62.0, 86.0],
                    },
                    "errors": [],
                }
                for p in usr.SHADER_PRESETS
            ],
        }
        md = hm_mod.render_markdown_scorecard("labwc", [], None, None, sample)
        self.assertIn("2x Upscale Shader Pixel-Regression", md)
        self.assertIn("MPV_RENDER_API_TYPE_OPENGL", md)
        for preset in ("none", "artcnn", "cunny", "fsrcnnx", "chroma"):
            self.assertIn(f"| `{preset}` | **PASS** |", md)

    def test_wait_for_rendered_frames_pumps_stalled_xvfb_repaint(self) -> None:
        now = [0.0]
        rendered = [2]
        calls: list[tuple[str, dict | None]] = []

        def fake_clock() -> float:
            return now[0]

        def fake_sleep(dt: float) -> None:
            now[0] += dt

        def fake_rpc(method: str, params: dict | None = None) -> dict:
            calls.append((method, params))
            if method == "player_command":
                if (params or {}).get("action") == "status":
                    return {"paused": False, "eofReached": False, "position": 0.5, "duration": 6.0}
                return {"ok": True}
            if method == "capture_composited_frame":
                # Simulates QQuickWindow::grabWindow() forcing updatePaintNode() on Xvfb
                rendered[0] += 1
                return {"path": "/tmp/upscale_none.png"}
            if method == "pipeline_json":
                return {"video": {"renderedFrames": rendered[0]}}
            return {}

        ok, final_rendered = usr._wait_for_rendered_frames(
            fake_rpc,
            rendered_before=2,
            min_delta=2,
            timeout_sec=10.0,
            pump_filename="upscale_none.png",
            poll_interval_sec=0.5,
            pump_interval_sec=2.0,
            clock=fake_clock,
            sleeper=fake_sleep,
        )
        self.assertTrue(ok)
        self.assertEqual(final_rendered, 4)
        pump_calls = [c for c in calls if c[0] == "capture_composited_frame"]
        self.assertEqual(len(pump_calls), 2)

    def test_wait_for_rendered_frames_resumes_paused_and_near_eof(self) -> None:
        now = [0.0]
        rendered = [10]
        actions: list[str] = []
        status_seq = [
            {"paused": True, "eofReached": False, "position": 0.5, "duration": 6.0},
            {"paused": False, "eofReached": False, "position": 5.8, "duration": 6.0},
            {"paused": False, "eofReached": False, "position": 0.6, "duration": 6.0},
        ]

        def fake_rpc(method: str, params: dict | None = None) -> dict:
            if method == "player_command":
                action = str((params or {}).get("action", ""))
                actions.append(action)
                if action == "status":
                    return status_seq.pop(0) if status_seq else {"paused": False, "eofReached": False}
                if action == "play":
                    rendered[0] += 1
                return {"ok": True}
            if method == "pipeline_json":
                return {"video": {"renderedFrames": rendered[0]}}
            return {}

        ok, final_rendered = usr._wait_for_rendered_frames(
            fake_rpc,
            rendered_before=10,
            min_delta=2,
            timeout_sec=10.0,
            pump_filename="upscale_artcnn.png",
            poll_interval_sec=0.2,
            pump_interval_sec=2.0,
            clock=lambda: now[0],
            sleeper=lambda dt: now.__setitem__(0, now[0] + dt),
        )
        self.assertTrue(ok)
        self.assertGreaterEqual(final_rendered, 12)
        self.assertIn("play", actions)
        self.assertIn("seek", actions)

    def test_capture_settled_frame_waits_for_opening_curtain_to_stabilize(self) -> None:
        # Simulate cinemaOpeningCurtain fading: 0.45 -> 0.72 -> 0.788 -> 0.789
        seq = [
            {"topMeanLuminance": 0.450, "bottomMeanLuminance": 0.130, "meanLuminance": 0.290, "orientationDelta": 0.320},
            {"topMeanLuminance": 0.722, "bottomMeanLuminance": 0.213, "meanLuminance": 0.468, "orientationDelta": 0.509},
            {"topMeanLuminance": 0.788, "bottomMeanLuminance": 0.232, "meanLuminance": 0.510, "orientationDelta": 0.556},
            {"topMeanLuminance": 0.789, "bottomMeanLuminance": 0.232, "meanLuminance": 0.511, "orientationDelta": 0.557},
        ]
        captures = [0]
        sleeps: list[float] = []

        def fake_rpc(method: str, params: dict | None = None) -> dict:
            self.assertEqual(method, "capture_composited_frame")
            captures[0] += 1
            return {"path": f"/tmp/frame_{captures[0]}.png"}

        def fake_analyzer(_path: Path) -> dict:
            idx = min(captures[0] - 1, len(seq) - 1)
            return dict(seq[idx])

        stats = usr._capture_settled_frame(
            fake_rpc,
            Path("/tmp/upscale_none.png"),
            preset="none",
            analyzer=fake_analyzer,
            sleeper=sleeps.append,
        )
        self.assertEqual(captures[0], 4)
        self.assertAlmostEqual(stats["topMeanLuminance"], 0.789, places=3)
        self.assertEqual(len(sleeps), 3)

    def test_capture_settled_frame_retries_transient_shader_frame(self) -> None:
        ref_stats = {"topMeanLuminance": 0.789, "bottomMeanLuminance": 0.232, "meanLuminance": 0.511, "orientationDelta": 0.557}
        seq = [
            {"topMeanLuminance": 0.550, "bottomMeanLuminance": 0.160, "meanLuminance": 0.355, "orientationDelta": 0.390},
            {"topMeanLuminance": 0.788, "bottomMeanLuminance": 0.232, "meanLuminance": 0.510, "orientationDelta": 0.556},
        ]
        captures = [0]

        def fake_rpc(method: str, params: dict | None = None) -> dict:
            captures[0] += 1
            return {"path": f"/tmp/shader_{captures[0]}.png"}

        stats = usr._capture_settled_frame(
            fake_rpc,
            Path("/tmp/upscale_artcnn.png"),
            preset="artcnn",
            reference_stats=ref_stats,
            analyzer=lambda _p: dict(seq[min(captures[0] - 1, len(seq) - 1)]),
            sleeper=lambda _dt: None,
        )
        self.assertEqual(captures[0], 2)
        self.assertAlmostEqual(stats["topMeanLuminance"], 0.788, places=3)


if __name__ == "__main__":
    unittest.main()
