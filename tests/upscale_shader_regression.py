#!/usr/bin/env python3
"""2x Upscale Shader Pixel-Regression & Compile-Error Gate for LumaCinema.

Exercises embedded libmpv (MPV_RENDER_API_TYPE_OPENGL) neural shader presets
(`artcnn`, `cunny`, `fsrcnnx`, `chroma`) against a 320x180 YUV420P split-band
orientation clip rendered into a >=640x360 surface (>1.3x WHEN trigger):
  - Triggers `//!WHEN OUTPUT.w LUMA.w / 1.3 > OUTPUT.h LUMA.h / 1.3 > *`
    (ArtCNN, CuNNy, FSRCNNX) and `//!WHEN CHROMA.w LUMA.w <` (CfL_Prediction).
  - Asserts mean luminance (overall, top-half, bottom-half) matches the `none`
    reference frame within tolerance and never collapses to Y=0 or RGB=[0, 13, 127].
  - Asserts top-half vs bottom-half orientation is upright (not vertically flipped).
  - Asserts zero `error C` / `status=0` / `GL_EXT_spirv_intrinsics` shader compile
    errors in mpv/player logs.

Zero external Python dependencies (stdlib only).
"""

from __future__ import annotations

import argparse
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable
from pathlib import Path
from typing import Any

THIS_DIR = Path(__file__).resolve().parent
ROOT_DIR = THIS_DIR.parent
if str(THIS_DIR) not in sys.path:
    sys.path.insert(0, str(THIS_DIR))

from verify_e2e import read_png_pixels, unix_rpc  # noqa: E402

SHADER_PRESETS: tuple[str, ...] = ("none", "artcnn", "cunny", "fsrcnnx", "chroma")
SOURCE_WIDTH = 320
SOURCE_HEIGHT = 180
DEFAULT_WINDOW_WIDTH = 960
DEFAULT_WINDOW_HEIGHT = 600
MIN_VIDEO_WIDTH = 640
MIN_VIDEO_HEIGHT = 360
MIN_UPSCALE_FACTOR = 1.3
DEFAULT_LUMA_TOLERANCE = 0.10
MIN_ORIENTATION_DELTA = 0.20

SHADER_COMPILE_ERROR_PATTERNS: tuple[re.Pattern[str], ...] = (
    re.compile(r"\berror\s+C\d+\b"),
    re.compile(r"\bstatus=0\b"),
    re.compile(r"error\s+compiling\s+shader", re.IGNORECASE),
    re.compile(r"failed\s+compiling\s+shader", re.IGNORECASE),
    re.compile(r"shader\s+compilation\s+failed", re.IGNORECASE),
    re.compile(r"GL_EXT_spirv_intrinsics"),
)


def find_shader_compile_errors(log_text: str, *, max_matches: int = 12) -> list[str]:
    """Return log lines indicating GLSL/OpenGL shader compile or link failures."""
    matches: list[str] = []
    seen: set[str] = set()
    for raw_line in log_text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        if any(pat.search(line) for pat in SHADER_COMPILE_ERROR_PATTERNS):
            if line not in seen:
                seen.add(line)
                matches.append(line)
                if len(matches) >= max_matches:
                    break
    return matches


def _mean_rgb_in_bands(
    pixels: bytearray,
    width: int,
    bpp: int,
    x_ranges: tuple[tuple[int, int], ...],
    y_start: int,
    y_end: int,
    step: int,
) -> tuple[float, float, float, float]:
    r_sum = g_sum = b_sum = 0.0
    count = 0
    stride = width * bpp
    for y in range(y_start, y_end, step):
        row_off = y * stride
        for x0, x1 in x_ranges:
            for x in range(x0, x1, step):
                off = row_off + x * bpp
                r_sum += pixels[off]
                g_sum += pixels[off + 1]
                b_sum += pixels[off + 2]
                count += 1
    if count == 0:
        return 0.0, 0.0, 0.0, 0.0
    mr = r_sum / count
    mg = g_sum / count
    mb = b_sum / count
    luma = (0.2126 * mr + 0.7152 * mg + 0.0722 * mb) / 255.0
    return mr, mg, mb, luma


def analyze_upscale_frame(
    png_path: Path,
    *,
    source_width: int = SOURCE_WIDTH,
    source_height: int = SOURCE_HEIGHT,
) -> dict[str, Any]:
    """Sample top-half and bottom-half luminance/RGB inside the aspect-fitted video rect."""
    w, h, bpp, pixels = read_png_pixels(png_path)
    source_aspect = source_width / float(source_height)
    if (w / float(h)) >= source_aspect:
        vid_h = h
        vid_w = int(round(h * source_aspect))
    else:
        vid_w = w
        vid_h = int(round(w / source_aspect))
    vid_x = max(0, (w - vid_w) // 2)
    vid_y = max(0, (h - vid_h) // 2)

    # Sample two symmetric left/right horizontal bands to avoid letterbox edges,
    # top OSD/titlebar, bottom transport bar, and any centered pause indicator.
    x_ranges = (
        (vid_x + int(vid_w * 0.15), vid_x + int(vid_w * 0.35)),
        (vid_x + int(vid_w * 0.65), vid_x + int(vid_w * 0.85)),
    )
    top_y0 = vid_y + int(vid_h * 0.18)
    top_y1 = vid_y + int(vid_h * 0.40)
    bot_y0 = vid_y + int(vid_h * 0.60)
    bot_y1 = vid_y + int(vid_h * 0.78)
    step = max(1, vid_w // 120)

    tr, tg, tb, t_luma = _mean_rgb_in_bands(pixels, w, bpp, x_ranges, top_y0, top_y1, step)
    br, bg, bb, b_luma = _mean_rgb_in_bands(pixels, w, bpp, x_ranges, bot_y0, bot_y1, step)
    mean_rgb = ((tr + br) / 2.0, (tg + bg) / 2.0, (tb + bb) / 2.0)
    mean_luma = (t_luma + b_luma) / 2.0

    return {
        "imageWidth": w,
        "imageHeight": h,
        "videoWidth": vid_w,
        "videoHeight": vid_h,
        "upscaleFactorX": round(vid_w / float(source_width), 3),
        "upscaleFactorY": round(vid_h / float(source_height), 3),
        "topMeanRgb": [round(tr, 1), round(tg, 1), round(tb, 1)],
        "bottomMeanRgb": [round(br, 1), round(bg, 1), round(bb, 1)],
        "meanRgb": [round(c, 1) for c in mean_rgb],
        "topMeanLuminance": round(t_luma, 4),
        "bottomMeanLuminance": round(b_luma, 4),
        "meanLuminance": round(mean_luma, 4),
        "orientationDelta": round(t_luma - b_luma, 4),
    }


def is_luma_collapsed(stats: dict[str, Any]) -> bool:
    """Detect Y=0 black collapse or NVIDIA C7621/DP4a blue-chroma collapse RGB=[0, 13, 127]."""
    if float(stats.get("meanLuminance", 0.0)) < 0.12:
        return True
    if float(stats.get("topMeanLuminance", 0.0)) < 0.25:
        return True
    for key in ("topMeanRgb", "bottomMeanRgb", "meanRgb"):
        rgb = stats.get(key)
        if isinstance(rgb, (list, tuple)) and len(rgb) == 3:
            r, g, b = float(rgb[0]), float(rgb[1]), float(rgb[2])
            if r < 15.0 and g < 30.0 and b > 90.0:
                return True
    return False


def evaluate_preset_frame(
    preset: str,
    stats: dict[str, Any],
    reference_stats: dict[str, Any] | None,
    log_text: str,
    *,
    min_width: int = MIN_VIDEO_WIDTH,
    min_height: int = MIN_VIDEO_HEIGHT,
    luma_tolerance: float = DEFAULT_LUMA_TOLERANCE,
) -> list[str]:
    """Validate upscale scale (>1.3x), luma integrity, upright orientation, and compile logs."""
    errors: list[str] = []

    vid_w = int(stats.get("videoWidth", 0))
    vid_h = int(stats.get("videoHeight", 0))
    scale_x = float(stats.get("upscaleFactorX", 0.0))
    scale_y = float(stats.get("upscaleFactorY", 0.0))
    if vid_w < min_width or vid_h < min_height:
        errors.append(
            f"[{preset}] video surface {vid_w}x{vid_h} smaller than minimum {min_width}x{min_height}"
        )
    if scale_x <= MIN_UPSCALE_FACTOR or scale_y <= MIN_UPSCALE_FACTOR:
        errors.append(
            f"[{preset}] upscale factor {scale_x:.2f}x/{scale_y:.2f}x did not exceed >1.3x WHEN threshold"
        )

    if is_luma_collapsed(stats):
        errors.append(
            f"[{preset}] luma collapsed (meanY={stats.get('meanLuminance')}, "
            f"topRGB={stats.get('topMeanRgb')}, botRGB={stats.get('bottomMeanRgb')})"
        )

    top_y = float(stats.get("topMeanLuminance", 0.0))
    bot_y = float(stats.get("bottomMeanLuminance", 0.0))
    if top_y <= bot_y + MIN_ORIENTATION_DELTA:
        errors.append(
            f"[{preset}] orientation check failed (expected upright bright-top > dark-bottom + "
            f"{MIN_ORIENTATION_DELTA:.2f}, got topY={top_y:.4f}, botY={bot_y:.4f})"
        )

    if reference_stats is not None:
        for field in ("meanLuminance", "topMeanLuminance", "bottomMeanLuminance"):
            cur = float(stats.get(field, 0.0))
            ref = float(reference_stats.get(field, 0.0))
            if abs(cur - ref) > luma_tolerance:
                errors.append(
                    f"[{preset}] {field}={cur:.4f} drifted from reference {ref:.4f} "
                    f"(delta={abs(cur - ref):.4f} > tol={luma_tolerance:.4f})"
                )

    compile_errors = find_shader_compile_errors(log_text)
    if compile_errors:
        errors.append(
            f"[{preset}] shader compile error(s) in log: {'; '.join(compile_errors[:3])}"
        )

    return errors


def _terminate_proc(proc: subprocess.Popen | None) -> None:
    if proc is None or proc.poll() is not None:
        return
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except OSError:
        proc.terminate()
    try:
        proc.wait(timeout=5.0)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            proc.kill()
        proc.wait(timeout=3.0)


def _read_log_since(log_path: Path, offset: int) -> tuple[str, int]:
    try:
        raw = log_path.read_bytes()
    except OSError:
        return "", offset
    return raw[offset:].decode("utf-8", errors="replace"), len(raw)


def _wait_for_rendered_frames(
    rpc: Callable[..., dict[str, Any]],
    *,
    rendered_before: int,
    min_delta: int = 2,
    timeout_sec: float,
    pump_filename: str | None = None,
    poll_interval_sec: float = 0.2,
    pump_interval_sec: float = 2.0,
    clock: Callable[[], float] = time.monotonic,
    sleeper: Callable[[float], None] = time.sleep,
) -> tuple[bool, int]:
    """Wait until `video.renderedFrames` advances by at least `min_delta`.

    On headless Xvfb (`QT_QPA_PLATFORM=xcb`) + `llvmpipe`, Qt's `QQuickWindow`
    can stop scheduling repaints without vsync after a no-op preset switch or
    seek, even while mpv has decoded frames ready.  When progress stalls for
    `pump_interval_sec`, this helper nudges playback (if paused/near-EOF or
    repeatedly stalled) and triggers a `capture_composited_frame` repaint pass
    to flush `updatePaintNode()` -> `renderMpvFrame()`.
    """
    target = rendered_before + max(1, min_delta)
    deadline = clock() + timeout_sec
    last_rendered = rendered_before
    last_progress_at = clock()
    last_pump_at = last_progress_at
    pump_count = 0

    while clock() < deadline:
        cur_st = rpc("player_command", {"action": "status"})
        duration = float(cur_st.get("duration") or 0.0)
        position = float(cur_st.get("position") or 0.0)
        if cur_st.get("eofReached") or (duration > 1.0 and position >= duration - 0.35):
            rpc("player_command", {"action": "seek", "position": 0.5})
            rpc("player_command", {"action": "play"})
        elif cur_st.get("paused"):
            rpc("player_command", {"action": "play"})

        cur_pipe = rpc("pipeline_json")
        cur_rendered = int((cur_pipe.get("video") or {}).get("renderedFrames", 0))
        if cur_rendered > last_rendered:
            last_rendered = cur_rendered
            last_progress_at = clock()
        if cur_rendered >= target:
            return True, cur_rendered

        now = clock()
        if (
            pump_filename
            and (now - last_progress_at) >= pump_interval_sec
            and (now - last_pump_at) >= pump_interval_sec
        ):
            pump_count += 1
            last_pump_at = now
            if pump_count % 2 == 0:
                rpc("player_command", {"action": "seek", "position": 0.5})
                rpc("player_command", {"action": "play"})
            rpc("capture_composited_frame", {"filename": pump_filename})
            cur_pipe = rpc("pipeline_json")
            cur_rendered = int((cur_pipe.get("video") or {}).get("renderedFrames", 0))
            if cur_rendered > last_rendered:
                last_rendered = cur_rendered
                last_progress_at = clock()
            if cur_rendered >= target:
                return True, cur_rendered

        sleeper(poll_interval_sec)

    return False, last_rendered


def _capture_settled_frame(
    rpc: Callable[..., dict[str, Any]],
    png_path: Path,
    *,
    preset: str,
    reference_stats: dict[str, Any] | None = None,
    luma_tolerance: float = DEFAULT_LUMA_TOLERANCE,
    settle_attempts: int | None = None,
    settle_sleep_sec: float = 0.35,
    stability_delta: float = 0.015,
    analyzer: Callable[[Path], dict[str, Any]] = analyze_upscale_frame,
    sleeper: Callable[[float], None] = time.sleep,
) -> dict[str, Any]:
    """Capture a composited frame and wait until transient fade-in overlays settle.

    On `preset == "none"` (initial reference frame), `PlayerView.qml` runs a
    520 ms `cinemaOpeningCurtain` fade-in (`opacity: 0.92 -> 0.0`) when media
    loads.  Under software rendering (`llvmpipe`) or headless compositors
    without vsync, breaking on a single capture with `topMeanLuminance >= 0.40`
    can lock in a curtain-darkened reference frame (e.g. Y=0.60..0.72 instead
    of 0.789), causing subsequent shader presets to fail the luminance-drift
    gate.  Requiring two consecutive captures separated by `settle_sleep_sec`
    to agree within `stability_delta` guarantees the curtain has finished
    fading (and each `capture_composited_frame` advances Qt's animation clock).
    """
    attempts = (12 if preset == "none" else 4) if settle_attempts is None else max(1, settle_attempts)
    stats: dict[str, Any] = {}
    prev_stats: dict[str, Any] | None = None

    for attempt in range(attempts):
        cap = rpc("capture_composited_frame", {"filename": png_path.name})
        actual_png = Path(cap.get("path", str(png_path)))
        stats = analyzer(actual_png)
        if preset == "none":
            valid = (
                not is_luma_collapsed(stats)
                and float(stats.get("topMeanLuminance", 0.0)) >= 0.40
                and float(stats.get("orientationDelta", 0.0)) > MIN_ORIENTATION_DELTA
            )
            stable = (
                prev_stats is not None
                and abs(float(stats.get("topMeanLuminance", 0.0)) - float(prev_stats.get("topMeanLuminance", 0.0)))
                <= stability_delta
                and abs(float(stats.get("meanLuminance", 0.0)) - float(prev_stats.get("meanLuminance", 0.0)))
                <= stability_delta
            )
            if valid and stable:
                break
            prev_stats = stats
        else:
            ready = (
                not is_luma_collapsed(stats)
                and float(stats.get("orientationDelta", 0.0)) > MIN_ORIENTATION_DELTA
            )
            if ready and reference_stats is not None:
                top_ok = (
                    abs(
                        float(stats.get("topMeanLuminance", 0.0))
                        - float(reference_stats.get("topMeanLuminance", 0.0))
                    )
                    <= luma_tolerance
                )
                mean_ok = (
                    abs(
                        float(stats.get("meanLuminance", 0.0))
                        - float(reference_stats.get("meanLuminance", 0.0))
                    )
                    <= luma_tolerance
                )
                ready = top_ok and mean_ok
            if ready:
                break
        if attempt + 1 < attempts:
            sleeper(settle_sleep_sec)

    return stats


def run_upscale_shader_regression(
    player_bin: Path,
    media_path: Path,
    out_dir: Path,
    base_env: dict[str, str],
    *,
    compositor: str = "headless",
    renderer: str = "auto",
    presets: tuple[str, ...] = SHADER_PRESETS,
    window_width: int = DEFAULT_WINDOW_WIDTH,
    window_height: int = DEFAULT_WINDOW_HEIGHT,
    luma_tolerance: float = DEFAULT_LUMA_TOLERANCE,
    preset_timeout_sec: float | None = None,
) -> dict[str, Any]:
    """Run the 2x upscale shader pixel-regression test against a live luma-cinema instance."""
    is_headless = compositor != "current-session"
    if preset_timeout_sec is None:
        preset_timeout_sec = 240.0 if is_headless else 30.0
    rpc_timeout_sec = max(30.0, preset_timeout_sec)

    captures_dir = out_dir / f"upscale_shaders_{compositor}_{renderer}"
    captures_dir.mkdir(parents=True, exist_ok=True)
    log_path = captures_dir / "player_upscale_shaders.log"

    env = dict(base_env)
    if renderer == "auto" and is_headless:
        env["LIBGL_ALWAYS_SOFTWARE"] = "1"
        env["GALLIUM_DRIVER"] = "llvmpipe"
        env.pop("LUMA_RHI_BACKEND", None)
    env["LUMA_NO_AUTOSPAWN_HUB"] = "1"
    env["LUMA_ENABLE_VERIFY"] = "1"
    env["LUMA_VERIFY_OUT_DIR"] = str(captures_dir)
    env["LUMA_MPV_LOG"] = "1"
    # This pixel-regression gate explicitly validates embedded MPV_RENDER_API_TYPE_OPENGL
    # neural shaders via QQuickWindow::grabWindow() (out-of-process Wayland subsurfaces
    # composite below Qt's window and are not captured by grabWindow()).
    env["LUMA_DIRECT_EMBED_MODE"] = "embedded"

    sock_tmp = Path(tempfile.mkdtemp(prefix="luma_upscale_sock_"))
    verify_sock = sock_tmp / "verify.sock"

    preset_results: list[dict[str, Any]] = []
    global_errors: list[str] = []
    reference_stats: dict[str, Any] | None = None
    proc: subprocess.Popen | None = None
    t0 = time.monotonic()

    try:
        if not media_path.is_file():
            raise FileNotFoundError(f"Upscale fixture missing: {media_path}")

        with log_path.open("wb") as log_fh:
            proc = subprocess.Popen(
                [
                    str(player_bin),
                    "--new-instance",
                    "--enable-verify",
                    "--verify-sock",
                    str(verify_sock),
                ],
                env=env,
                stdout=log_fh,
                stderr=subprocess.STDOUT,
                start_new_session=True,
            )

            def _rpc(
                method: str,
                params: dict[str, Any] | None = None,
                timeout: float = rpc_timeout_sec,
            ) -> dict[str, Any]:
                if proc.poll() is not None:
                    raise RuntimeError(f"luma-cinema exited prematurely (rc={proc.returncode})")
                resp = unix_rpc(str(verify_sock), method, params, timeout=timeout)
                if resp.get("error"):
                    raise RuntimeError(f"RPC {method} error: {resp['error']}")
                res = resp.get("result", {})
                if isinstance(res, dict) and res.get("ok") is False:
                    raise RuntimeError(f"RPC {method} returned ok=false: {res}")
                return res if isinstance(res, dict) else {}

            # Wait for VerificationServer socket
            deadline = time.monotonic() + 25.0
            ready = False
            while time.monotonic() < deadline:
                if proc.poll() is not None:
                    raise RuntimeError(f"luma-cinema exited before verify socket ready (rc={proc.returncode})")
                if verify_sock.exists():
                    try:
                        _rpc("dump_process_stats", timeout=3.0)
                        ready = True
                        break
                    except Exception:
                        pass
                time.sleep(0.1)
            if not ready:
                raise TimeoutError("Timed out waiting for VerificationServer socket")

            _rpc("player_command", {"action": "set_volume", "value": 0})
            _rpc("player_command", {"action": "ui_route", "route": "player"})
            _rpc("player_command", {"action": "resize_window", "width": window_width, "height": window_height})
            _rpc("player_command", {"action": "set_shader_preset", "mode": "none"})
            _rpc("player_command", {"action": "load", "path": str(media_path)})

            # Wait until first video frames are decoded & rendered
            load_deadline = time.monotonic() + 25.0
            loaded = False
            last_load_rendered = 0
            last_load_progress_at = time.monotonic()
            last_load_pump_at = last_load_progress_at
            while time.monotonic() < load_deadline:
                st = _rpc("player_command", {"action": "status"})
                pipe = _rpc("pipeline_json")
                rendered = int((pipe.get("video") or {}).get("renderedFrames", 0))
                if rendered > last_load_rendered:
                    last_load_rendered = rendered
                    last_load_progress_at = time.monotonic()
                if st.get("hasMedia") and st.get("hasVideoFrame") and rendered >= 2:
                    loaded = True
                    break
                now = time.monotonic()
                if (
                    st.get("hasMedia")
                    and (now - last_load_progress_at) >= 2.0
                    and (now - last_load_pump_at) >= 2.0
                ):
                    last_load_pump_at = now
                    _rpc("capture_composited_frame", {"filename": "upscale_load_pump.png"})
                time.sleep(0.15)
            if not loaded:
                raise TimeoutError("Timed out waiting for initial 320x180 video frame")

            log_offset = 0
            for preset in presets:
                p_t0 = time.monotonic()
                p_errors: list[str] = []
                stats: dict[str, Any] = {}
                png_path = captures_dir / f"upscale_{preset}.png"

                try:
                    _, log_offset = _read_log_since(log_path, log_offset)
                    pipe_before = _rpc("pipeline_json")
                    rendered_before = int((pipe_before.get("video") or {}).get("renderedFrames", 0))

                    st = _rpc("player_command", {"action": "set_shader_preset", "mode": preset})
                    if st.get("shaderPreset") != preset:
                        p_errors.append(
                            f"[{preset}] shaderPreset mismatch: got {st.get('shaderPreset')!r}"
                        )

                    _rpc("player_command", {"action": "seek", "position": 0.5})
                    _rpc("player_command", {"action": "play"})

                    # Wait for >=2 freshly rendered frames with the active shader preset
                    frames_ready, rendered_after = _wait_for_rendered_frames(
                        _rpc,
                        rendered_before=rendered_before,
                        min_delta=2,
                        timeout_sec=preset_timeout_sec,
                        pump_filename=png_path.name,
                    )
                    if not frames_ready:
                        p_errors.append(
                            f"[{preset}] timed out waiting for renderedFrames to advance "
                            f"(before={rendered_before}, after={rendered_after})"
                        )

                    # Capture frame (wait for opening curtain fade stability on `none` reference frame)
                    stats = _capture_settled_frame(
                        _rpc,
                        png_path,
                        preset=preset,
                        reference_stats=None if preset == "none" else reference_stats,
                        luma_tolerance=luma_tolerance,
                    )

                    log_slice, log_offset = _read_log_since(log_path, log_offset)
                    p_errors.extend(
                        evaluate_preset_frame(
                            preset,
                            stats,
                            None if preset == "none" else reference_stats,
                            log_slice,
                            luma_tolerance=luma_tolerance,
                        )
                    )
                    if preset == "none" and not p_errors:
                        reference_stats = stats
                except Exception as exc:
                    p_errors.append(f"[{preset}] exception: {exc}")

                preset_results.append(
                    {
                        "preset": preset,
                        "passed": not p_errors,
                        "durationMs": round((time.monotonic() - p_t0) * 1000.0, 1),
                        "screenshot": str(png_path) if png_path.is_file() else None,
                        "metrics": stats,
                        "errors": p_errors,
                    }
                )

            try:
                _rpc("player_command", {"action": "stop"}, timeout=5.0)
            except Exception:
                pass
    except Exception as exc:
        global_errors.append(str(exc))
    finally:
        _terminate_proc(proc)
        try:
            verify_sock.unlink(missing_ok=True)
            sock_tmp.rmdir()
        except OSError:
            pass

    full_log = ""
    if log_path.is_file():
        full_log = log_path.read_text(encoding="utf-8", errors="replace")
    compile_errors = find_shader_compile_errors(full_log)
    if compile_errors:
        global_errors.append(
            f"shader compile error(s) in full player log: {'; '.join(compile_errors[:5])}"
        )

    all_passed = (
        not global_errors
        and len(preset_results) == len(presets)
        and all(r["passed"] for r in preset_results)
    )
    return {
        "compositor": compositor,
        "renderer": renderer,
        "media": str(media_path),
        "windowSize": [window_width, window_height],
        "renderApiConstraint": "embedded libmpv always uses MPV_RENDER_API_TYPE_OPENGL",
        "passed": all_passed,
        "durationMs": round((time.monotonic() - t0) * 1000.0, 1),
        "logPath": str(log_path) if log_path.is_file() else None,
        "compileErrors": compile_errors,
        "errors": global_errors,
        "presets": preset_results,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Run 2x upscale shader pixel-regression & compile-error gate."
    )
    parser.add_argument("--player", type=Path, required=True)
    parser.add_argument("--media", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, default=Path("/tmp/luma-upscale-shader-out"))
    parser.add_argument("--compositor", default="current-session")
    parser.add_argument("--renderer", default="native")
    parser.add_argument("--window-width", type=int, default=DEFAULT_WINDOW_WIDTH)
    parser.add_argument("--window-height", type=int, default=DEFAULT_WINDOW_HEIGHT)
    parser.add_argument("--luma-tolerance", type=float, default=DEFAULT_LUMA_TOLERANCE)
    args = parser.parse_args(argv)

    result = run_upscale_shader_regression(
        args.player,
        args.media,
        args.out_dir,
        dict(os.environ),
        compositor=args.compositor,
        renderer=args.renderer,
        window_width=args.window_width,
        window_height=args.window_height,
        luma_tolerance=args.luma_tolerance,
    )
    out_json = args.out_dir / "upscale_shader_regression.json"
    out_json.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(result, indent=2))
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
