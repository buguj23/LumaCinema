#!/usr/bin/env python3
"""Verify live native tone/gamut controls against composed production pixels."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
from collections.abc import Callable

from native_controller_fallback import rpc, wait_for


Rgb = tuple[int, int, int]
Bars = tuple[Rgb, ...]


def create_hdr_fixture(path: Path, transfer: str = "smpte2084") -> None:
    width = 320
    height = 180
    bars = (
        (344, 512, 512), (454, 512, 512), (560, 512, 512), (676, 512, 512),
        (345, 369, 908), (454, 739, 215), (476, 285, 601), (476, 600, 703),
    )
    frame = b"".join(
        b"".join(value.to_bytes(2, "little") * (width // len(bars)) for value in plane) * height
        for plane in zip(*bars)
    )
    subprocess.run(
        [
            "ffmpeg", "-y", "-nostdin", "-v", "error",
            "-f", "rawvideo", "-pixel_format", "yuv444p10le",
            "-video_size", f"{width}x{height}", "-framerate", "8", "-i", "pipe:",
            # FFmpeg can initialize the encoder's color fields from the first
            # filtered frame. Tag the raw samples before they reach FFV1.
            "-vf", (
                "loop=loop=159:size=1:start=0,"
                "setparams=range=limited:color_primaries=bt2020:"
                f"color_trc={transfer}:colorspace=bt2020nc"
            ), "-threads", "1",
            "-c:v", "ffv1", "-color_primaries", "bt2020",
            "-color_trc", transfer, "-colorspace", "bt2020nc",
            "-color_range", "tv", str(path),
        ],
        input=frame, check=True, timeout=30,
    )


def sample_video_row(image: Path, width: int, height: int) -> bytes:
    result = subprocess.run(
        [
            "ffmpeg", "-v", "error", "-threads", "1", "-filter_threads", "1",
            "-i", str(image), "-vf", f"crop={width}:1:0:{height // 2}",
            "-frames:v", "1", "-threads:v", "1", "-f", "rawvideo", "-pix_fmt", "rgb24", "pipe:1",
        ],
        capture_output=True, timeout=12,
    )
    if result.returncode:
        raise AssertionError(f"FFmpeg could not sample {image}: {result.stderr.decode(errors='replace').strip()}")
    row = result.stdout
    if len(row) != width * 3:
        raise AssertionError(f"Expected one RGB row from {image}, received {len(row)} bytes")
    return row


def sample_video_bars(image: Path, width: int, height: int) -> Bars:
    row = sample_video_row(image, width, height)
    return tuple(
        tuple(row[x * 3:x * 3 + 3])
        for x in ((2 * index + 1) * width // 16 for index in range(8))
    )


def max_row_delta(first: bytes, second: bytes) -> int:
    if len(first) != len(second):
        raise AssertionError(f"Row size mismatch: {len(first)} vs {len(second)}")
    return max(abs(a - b) for a, b in zip(first, second))


def max_pixel_delta(first: Rgb, second: Rgb) -> int:
    return max(abs(a - b) for a, b in zip(first, second))


def max_bar_delta(first: Bars, second: Bars) -> int:
    return max(max_pixel_delta(a, b) for a, b in zip(first, second))


def main() -> int:
    import argparse

    parser = argparse.ArgumentParser()
    parser.add_argument("--player", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    player = args.player.resolve()
    output = args.output.resolve()
    if not player.is_file():
        raise FileNotFoundError(player)
    output.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="luma-native-color-") as temporary:
        directory = Path(temporary)
        media = directory / "pq-color-bars.mkv"
        hlg_media = directory / "hlg-color-bars.mkv"
        verify_socket = directory / "verify.sock"
        create_hdr_fixture(media)
        create_hdr_fixture(hlg_media, "arib-std-b67")
        environment = os.environ.copy()
        environment.update(
            DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={directory / 'no-system-bus'}",
            QSG_RHI_BACKEND="opengl",
            LUMA_VERIFY_OUT_DIR=str(output),
            LUMA_NO_AUTOSPAWN_HUB="1",
        )
        with (output / "player.log").open("wb") as log, (output / "samples.jsonl").open("w", encoding="utf-8", buffering=1) as samples:
            started_at = time.monotonic()
            app = subprocess.Popen(
                [
                    str(player), "--new-instance", "--enable-verify",
                    "--verify-sock", str(verify_socket), "--native-video-engine",
                ],
                env=environment, stdout=log, stderr=subprocess.STDOUT,
            )
            try:
                def call(method: str, params: dict | None = None) -> dict:
                    if app.poll() is not None:
                        raise AssertionError(f"Player exited early with {app.returncode}")
                    return rpc(verify_socket, method, params, timeout=8)

                def command(action: str, **params: object) -> dict:
                    return call("player_command", {"action": action, **params})

                def pipeline() -> dict:
                    return call("pipeline_json")

                def native_state() -> dict:
                    return pipeline().get("video", {}).get("nativeEngine", {})

                wait_for(verify_socket.exists, "verification socket", 20)
                command("ui_route", route="player")
                command("load", path=str(media))
                state = wait_for(
                    lambda: current if (current := native_state()).get("active")
                    or current.get("fallbackReason") else None,
                    "native presentation or a diagnostic failure", 25,
                )
                if not state.get("active"):
                    raise AssertionError(f"Native HDR test fixture did not present: {state}")
                status = wait_for(
                    lambda: current if (current := command("status")).get("hasVideoFrame") else None,
                    "a composed video frame", 8,
                )
                if status.get("paused") is not True:
                    command("pause")
                    wait_for(lambda: command("status").get("paused"), "paused playback", 5)

                def check_source(report: dict, hdr_format: str, color: dict) -> dict:
                    video = report["video"]
                    native = video.get("nativeEngine", {})
                    source = {key: video.get(key) for key in ("codec", "pixFmt", "bitDepth", "hdrFormat", "outputTransfer")}
                    source["sourceColor"] = native.get("playback", {}).get("sourceColor")
                    source["sceneGraphFrameColor"] = native.get("renderSettings", {}).get("sceneGraphFrameColor")
                    print(f"Native color pipeline {json.dumps(source, sort_keys=True)}", flush=True)
                    expected = {"codec": "ffv1", "pixFmt": "yuv444p10le", "bitDepth": 10,
                                "hdrFormat": hdr_format, "outputTransfer": "bt.1886",
                                "sourceColor": color, "sceneGraphFrameColor": color}
                    if source != expected:
                        raise AssertionError(f"Unexpected native color pipeline {source!r}, expected {expected!r}")

                    display = report.get("displayColor", {})
                    if (display.get("effectiveTargetPrimaries") != "bt.709"
                            or display.get("transfer") != "bt.1886"
                            or display.get("hdrPassThroughActive") is not False):
                        raise AssertionError(f"Unexpected native SDR target in display diagnostics: {display!r}")
                    return source

                pq_color = {"primaries": "bt2020", "transfer": "smpte2084", "matrix": "bt2020nc", "range": "tv"}
                source = check_source(pipeline(), "HDR10", pq_color)

                last_render_settings: dict = {}

                def capture(name: str, *, tone: str, gamut: str, color: dict) -> tuple[Bars, bool]:
                    nonlocal last_render_settings
                    before = native_state().get("renderSettings", {})
                    response = call("capture_composited_frame", {"filename": f"{name}.png"})
                    if response.get("ok") is not True:
                        raise AssertionError(f"Frame capture failed for {name}: {response}")
                    current = native_state()
                    if not current.get("active") or current.get("fallbackReason"):
                        raise AssertionError(f"Native playback left active state during {name}: {current}")
                    last_render_settings = current.get("renderSettings", {})
                    revision = last_render_settings.get("requestedRevision")
                    settings_match = (
                        type(revision) is int
                        and before.get("requestedRevision") == revision
                        and before.get("sceneGraphRevision") == revision
                        and last_render_settings.get("sceneGraphRevision") == revision
                        and before.get("sceneGraphFrameColor") == color
                        and last_render_settings.get("sceneGraphFrameColor") == color
                        and last_render_settings.get("requestedToneMapping") == tone
                        and last_render_settings.get("requestedGamutMapping") == gamut
                    )
                    pixels = sample_video_bars(Path(response["path"]), response["width"], response["height"])
                    samples.write(json.dumps({
                        "capture": name,
                        "elapsedSeconds": round(time.monotonic() - started_at, 3),
                        "width": response["width"],
                        "height": response["height"],
                        "rgb": pixels,
                        "renderSettingsBeforeCapture": before,
                        "renderSettings": last_render_settings,
                        "renderSettingsMatch": settings_match,
                    }) + "\n")
                    return pixels, settings_match

                def capture_when(
                    name: str,
                    matches: Callable[[Bars], bool],
                    *,
                    tone: str = "spline",
                    gamut: str = "perceptual",
                    frame_color: dict | None = None,
                    stable_for: float = 0,
                ) -> Bars:
                    last_pixels: Bars = ()
                    stable_pixels: Bars = ()
                    stable_since = 0.0

                    def sample() -> Bars | None:
                        nonlocal last_pixels, stable_pixels, stable_since
                        last_pixels, settings_match = capture(
                            name, tone=tone, gamut=gamut, color=pq_color if frame_color is None else frame_color,
                        )
                        if not settings_match or not matches(last_pixels):
                            stable_pixels = ()
                            return None
                        now = time.monotonic()
                        if not stable_pixels or max_bar_delta(last_pixels, stable_pixels) > 2:
                            stable_pixels = last_pixels
                            stable_since = now
                        return last_pixels if now - stable_since >= stable_for else None

                    try:
                        return wait_for(sample, f"expected composed pixels for {name}", 6, interval=0.15)
                    except AssertionError as error:
                        raise AssertionError(
                            f"{error}; last sampled RGB: {last_pixels}; "
                            f"render settings: {last_render_settings}"
                        ) from error

                # The opening curtain and the pause animation can cover the video
                # after the native engine has acknowledged its first frame.
                baseline = capture_when("spline-perceptual", lambda bars: bars[4][0] >= 180, stable_for=0.6)
                print(f"Spline/perceptual RGB {baseline!r}, render settings {last_render_settings!r}", flush=True)
                if (last_render_settings.get("requestedDitherMethod") != "fruit"
                        or last_render_settings.get("requestedDitherDepth") != 8
                        or last_render_settings.get("requestedDeband") is not False):
                    raise AssertionError(f"Unexpected default native dither/deband settings: {last_render_settings!r}")
                if not all(baseline[index][0] < baseline[index + 1][0] for index in range(3)):
                    raise AssertionError(f"Neutral HDR bars did not map monotonically: {baseline[:4]}")

                # Verify shader preset deband propagation (chroma -> requestedDeband=True, none -> False)
                command("set_shader_preset", mode="chroma")
                wait_for(
                    lambda: (
                        rs if (rs := native_state().get("renderSettings", {})).get("requestedDeband") is True
                        and rs.get("requestedRevision") == rs.get("sceneGraphRevision") else None
                    ),
                    "chroma preset propagating requestedDeband=True to native renderer", 6, interval=0.15,
                )
                command("set_shader_preset", mode="none")
                wait_for(
                    lambda: (
                        rs if (rs := native_state().get("renderSettings", {})).get("requestedDeband") is False
                        and rs.get("requestedRevision") == rs.get("sceneGraphRevision") else None
                    ),
                    "none preset clearing requestedDeband=False on native renderer", 6, interval=0.15,
                )

                results = {"spline/perceptual": baseline}
                previous = baseline
                for curve in ("bt.2390", "bt.2446a", "st2094-40"):
                    command("tone_mapping", curve=curve)
                    observed = call("inspect_color_pipeline")
                    if observed.get("toneMapping") != curve:
                        raise AssertionError(f"Tone mapping state mismatch for {curve}: {observed}")
                    mapped = capture_when(f"tone-{curve}", lambda bars: (
                        max_bar_delta(bars[:4], previous[:4]) >= 4
                        and max_bar_delta(bars[:4], baseline[:4]) >= 4
                    ), tone=curve.replace(".", ""))
                    gray = tuple(pixel[0] for pixel in mapped[:4])
                    if not all(gray[index] < gray[index + 1] for index in range(3)):
                        raise AssertionError(f"Tone mapping {curve} broke gray-bar order: {gray}")
                    results[f"{curve}/perceptual"] = mapped
                    previous = mapped

                command("tone_mapping", curve="spline")
                capture_when("tone-spline-restored", lambda bars: max_bar_delta(bars, baseline) <= 2)

                previous = baseline
                for mode in ("clip", "relative", "saturation"):
                    command("gamut_mapping", mode=mode)
                    mapped = capture_when(f"gamut-{mode}", lambda bars: (
                        max_bar_delta(bars[4:], previous[4:]) >= 8
                        and max_bar_delta(bars[4:], baseline[4:]) >= 8
                    ), gamut=mode)
                    observed = call("inspect_color_pipeline")
                    if observed.get("gamutMode") != mode:
                        raise AssertionError(f"Gamut mapping state mismatch for {mode}: {observed}")
                    for index in range(4):
                        if max_pixel_delta(mapped[index], baseline[index]) > 4:
                            raise AssertionError(f"Gamut mapping {mode} unexpectedly shifted neutral bar {index}")
                    results[f"spline/{mode}"] = mapped
                    previous = mapped

                command("gamut_mapping", mode="perceptual")
                capture_when("spline-perceptual-restored", lambda bars: max_bar_delta(bars, baseline) <= 2)

                # Verify toneMode="detail" stays in the native engine, forwards contrastRecovery=0.3,
                # and produces distinct composed pixels across the HDR bar transitions vs "standard".
                def capture_row(name: str, expected_contrast: float) -> tuple[bytes, dict]:
                    response = call("capture_composited_frame", {"filename": f"{name}.png"})
                    if response.get("ok") is not True:
                        raise AssertionError(f"Frame capture failed for {name}: {response}")
                    current = native_state()
                    if not current.get("active") or current.get("fallbackReason"):
                        raise AssertionError(f"Native playback left active state during {name}: {current}")
                    rs = current.get("renderSettings", {})
                    if (rs.get("requestedRevision") != rs.get("sceneGraphRevision")
                            or abs(float(rs.get("requestedContrastRecovery", -1.0)) - expected_contrast) > 1e-4):
                        return b"", rs
                    return sample_video_row(Path(response["path"]), response["width"], response["height"]), rs

                standard_row = wait_for(
                    lambda: row if (row := capture_row("tone-mode-standard", 0.0)[0]) else None,
                    "standard tone mode composed row", 6, interval=0.15,
                )
                command("tone_mode", mode="detail")
                detail_observed = call("inspect_color_pipeline")
                if detail_observed.get("toneMode") != "detail":
                    raise AssertionError(f"Tone mode state mismatch for detail: {detail_observed}")
                detail_delta = wait_for(
                    lambda: (
                        delta if (row := capture_row("tone-mode-detail", 0.3)[0])
                        and (delta := max_row_delta(row, standard_row)) >= 2 else None
                    ),
                    "distinct composed pixels for toneMode='detail' (contrastRecovery=0.3)", 6, interval=0.15,
                )
                print(f"Native toneMode standard vs detail max row delta: {detail_delta}", flush=True)
                command("tone_mode", mode="standard")
                wait_for(
                    lambda: (
                        True if (row := capture_row("tone-mode-standard-restored", 0.0)[0])
                        and max_row_delta(row, standard_row) <= 2 else None
                    ),
                    "restored standard tone mode composed row", 6, interval=0.15,
                )

                hlg_color = {**pq_color, "transfer": "arib-std-b67"}
                command("load", path=str(hlg_media))

                def hlg_presented() -> dict | None:
                    current = pipeline()
                    native = current.get("video", {}).get("nativeEngine", {})
                    if native.get("fallbackReason"):
                        raise AssertionError(f"HLG playback fell back: {native}")
                    frame_color = native.get("renderSettings", {}).get("sceneGraphFrameColor")
                    return current if native.get("active") and frame_color == hlg_color else None

                hlg_pipeline = check_source(wait_for(hlg_presented, "a composed HLG video frame", 25), "HLG", hlg_color)
                if command("status").get("paused") is not True:
                    command("pause")
                    wait_for(lambda: command("status").get("paused"), "paused HLG playback", 5)
                hlg_pixels = capture_when(
                    "hlg-spline-perceptual", lambda bars: (
                        all(bars[index][0] < bars[index + 1][0] for index in range(3))
                        and max_bar_delta(bars[:4], baseline[:4]) >= 4
                    ), frame_color=hlg_color, stable_for=0.6,
                )

                report = {
                    "fixture": "BT.2020/PQ 10-bit FFV1 eight-bar frame",
                    "pipeline": source,
                    "nativeStayedActive": True,
                    "paused": command("status").get("paused"),
                    "sampledRgb": results,
                    "hlg": {"pipeline": hlg_pipeline, "sampledRgb": hlg_pixels},
                    "toneCurves": ["spline", "bt.2390", "bt.2446a", "st2094-40"],
                    "toneModes": ["standard", "detail"],
                    "toneModeDetailRowDelta": detail_delta,
                    "gamutModes": ["perceptual", "clip", "relative", "saturation"],
                }
                (output / "color-controls.json").write_text(json.dumps(report, indent=2) + "\n")
                print(json.dumps(report, sort_keys=True))
                return 0
            except Exception as error:
                log.flush()
                try:
                    detail = (output / "player.log").read_text(errors="replace")[-12000:]
                except OSError:
                    detail = ""
                print(f"{error}\nPlayer log tail:\n{detail}")
                return 1
            finally:
                if app.poll() is None:
                    app.terminate()
                    try:
                        app.wait(timeout=4)
                    except subprocess.TimeoutExpired:
                        app.kill()
                        app.wait(timeout=4)


if __name__ == "__main__":
    raise SystemExit(main())
