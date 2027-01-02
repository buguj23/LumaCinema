#!/usr/bin/env python3
"""Exercise a real native-to-mpv fallback in the production Qt application."""

from __future__ import annotations

import json
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import tempfile
import time

from fixtures import detect_ffmpeg_encoders


def create_video_fixture(directory: Path, name: str = "fallback", duration: float = 10.0) -> tuple[Path, str, str]:
    encoders = detect_ffmpeg_encoders()
    if "libx264" in encoders:
        codec, encoder, container = "h264", "libx264", "mp4"
        options = ["-preset", "ultrafast"]
    elif "libvpx-vp9" in encoders:
        codec, encoder, container = "vp9", "libvpx-vp9", "webm"
        options = ["-deadline", "realtime", "-cpu-used", "8"]
    else:
        raise RuntimeError("The controller fallback fixture requires libx264 or libvpx-vp9")

    media = directory / f"{name}-{codec}.{container}"
    print(f"Controller fallback fixture ({name}): codec={codec}, encoder={encoder}, container={container}, duration={duration}s", flush=True)
    subprocess.run(
        ["ffmpeg", "-y", "-nostdin", "-v", "error", "-f", "lavfi", "-i",
         f"testsrc2=size=320x180:rate=24:duration={duration}", "-an", "-c:v", encoder,
         *options, "-pix_fmt", "yuv420p", str(media)],
        check=True, timeout=30,
    )
    return media, codec, encoder


def inject_dvcc_into_mp4(src: Path, dst: Path, profile: int = 7, el_present: int = 1) -> None:
    """Attach an ISO BMFF dvcC box to an H.264 MP4 sample entry for Dolby Vision fallback testing."""
    data = src.read_bytes()
    bits = ((profile & 0x7F) << 9) | ((6 & 0x3F) << 3) | (1 << 2) | ((el_present & 1) << 1) | 1
    payload = struct.pack(">BBHB", 1, 0, bits, 0) + b"\x00" * 19
    dvcc = struct.pack(">I4s", 8 + len(payload), b"dvcC") + payload

    def read_box_header(buf: bytes, pos: int, end: int) -> tuple[int, int, bytes] | None:
        if pos + 8 > end:
            return None
        size, box_type = struct.unpack(">I4s", buf[pos:pos + 8])
        header_size = 8
        if size == 1:
            if pos + 16 > end:
                return None
            size = struct.unpack(">Q", buf[pos + 8:pos + 16])[0]
            header_size = 16
        elif size == 0:
            size = end - pos
        if size < header_size or pos + size > end:
            return None
        return size, header_size, box_type

    def patch_container(buf: bytes, start: int, end: int) -> bytes:
        out = bytearray()
        pos = start
        while pos + 8 <= end:
            header = read_box_header(buf, pos, end)
            if header is None:
                out.extend(buf[pos:end])
                break
            size, header_size, box_type = header
            body = buf[pos + header_size:pos + size]
            if box_type in (b"moov", b"trak", b"mdia", b"minf", b"stbl"):
                new_body = patch_container(buf, pos + header_size, pos + size)
                out.extend(struct.pack(">I4s", 8 + len(new_body), box_type) + new_body)
            elif box_type == b"stsd":
                new_entries = patch_container(buf, pos + header_size + 8, pos + size)
                out.extend(
                    struct.pack(">I4s", 16 + len(new_entries), box_type)
                    + buf[pos + header_size:pos + header_size + 8]
                    + new_entries
                )
            elif box_type == b"avc1":
                new_body = body + dvcc
                out.extend(struct.pack(">I4s", 8 + len(new_body), box_type) + new_body)
            else:
                out.extend(buf[pos:pos + size])
            pos += size
        return bytes(out)

    def shift_chunk_offsets(buf: bytes, start: int, end: int, threshold: int, delta: int) -> bytes:
        out = bytearray()
        pos = start
        while pos + 8 <= end:
            header = read_box_header(buf, pos, end)
            if header is None:
                out.extend(buf[pos:end])
                break
            size, header_size, box_type = header
            if box_type in (b"moov", b"trak", b"mdia", b"minf", b"stbl"):
                new_body = shift_chunk_offsets(buf, pos + header_size, pos + size, threshold, delta)
                out.extend(struct.pack(">I4s", 8 + len(new_body), box_type) + new_body)
            elif box_type == b"stco" and size >= header_size + 8:
                version_flags = buf[pos + header_size:pos + header_size + 4]
                entry_count = struct.unpack(">I", buf[pos + header_size + 4:pos + header_size + 8])[0]
                entries_start = pos + header_size + 8
                entries_end = entries_start + entry_count * 4
                if entries_end <= pos + size:
                    shifted = bytearray(version_flags)
                    shifted.extend(struct.pack(">I", entry_count))
                    for idx in range(entry_count):
                        offset = struct.unpack(">I", buf[entries_start + idx * 4:entries_start + (idx + 1) * 4])[0]
                        if offset >= threshold:
                            offset += delta
                        shifted.extend(struct.pack(">I", offset))
                    shifted.extend(buf[entries_end:pos + size])
                    out.extend(struct.pack(">I4s", 8 + len(shifted), box_type) + shifted)
                else:
                    out.extend(buf[pos:pos + size])
            elif box_type == b"co64" and size >= header_size + 8:
                version_flags = buf[pos + header_size:pos + header_size + 4]
                entry_count = struct.unpack(">I", buf[pos + header_size + 4:pos + header_size + 8])[0]
                entries_start = pos + header_size + 8
                entries_end = entries_start + entry_count * 8
                if entries_end <= pos + size:
                    shifted = bytearray(version_flags)
                    shifted.extend(struct.pack(">I", entry_count))
                    for idx in range(entry_count):
                        offset = struct.unpack(">Q", buf[entries_start + idx * 8:entries_start + (idx + 1) * 8])[0]
                        if offset >= threshold:
                            offset += delta
                        shifted.extend(struct.pack(">Q", offset))
                    shifted.extend(buf[entries_end:pos + size])
                    out.extend(struct.pack(">I4s", 8 + len(shifted), box_type) + shifted)
                else:
                    out.extend(buf[pos:pos + size])
            else:
                out.extend(buf[pos:pos + size])
            pos += size
        return bytes(out)

    # Patch top-level boxes, shifting stco/co64 offsets for any chunks located after moov.
    out = bytearray()
    pos = 0
    end = len(data)
    while pos + 8 <= end:
        header = read_box_header(data, pos, end)
        if header is None:
            out.extend(data[pos:end])
            break
        size, header_size, box_type = header
        if box_type == b"moov":
            new_moov_body = patch_container(data, pos + header_size, pos + size)
            new_moov = struct.pack(">I4s", 8 + len(new_moov_body), box_type) + new_moov_body
            delta = len(new_moov) - size
            if delta != 0:
                new_moov = shift_chunk_offsets(new_moov, 0, len(new_moov), pos + size, delta)
            out.extend(new_moov)
        else:
            out.extend(data[pos:pos + size])
        pos += size

    dst.write_bytes(bytes(out))


def rpc(socket_path: Path, method: str, params: dict | None = None, timeout: float = 4.0) -> dict:
    request = json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params or {}})
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as connection:
        connection.settimeout(timeout)
        connection.connect(str(socket_path))
        connection.sendall(request.encode() + b"\n")
        response = bytearray()
        while b"\n" not in response:
            chunk = connection.recv(65536)
            if not chunk:
                raise RuntimeError("verification socket closed before replying")
            response.extend(chunk)
    return json.loads(response.split(b"\n", 1)[0])["result"]


def wait_for(predicate, description: str, timeout: float, interval: float = 0.1):
    deadline = time.monotonic() + timeout
    last_value = None
    while time.monotonic() < deadline:
        last_value = predicate()
        if last_value:
            return last_value
        time.sleep(interval)
    raise AssertionError(f"Timed out waiting for {description}; last value: {last_value}")


def main() -> int:
    import argparse

    parser = argparse.ArgumentParser()
    parser.add_argument("--player", type=Path, required=True)
    parser.add_argument("--xvfb", default="Xvfb")
    arguments = parser.parse_args()
    player = arguments.player.resolve()
    if not player.is_file():
        raise FileNotFoundError(player)

    with tempfile.TemporaryDirectory(prefix="luma-native-fallback-") as temporary:
        directory = Path(temporary)
        display_reader, display_writer = os.pipe()
        xvfb_log = (directory / "xvfb.log").open("wb")
        xvfb = subprocess.Popen(
            [arguments.xvfb, "-displayfd", str(display_writer), "-screen", "0",
             "1280x800x24", "-nolisten", "tcp", "-ac"],
            pass_fds=(display_writer,), stdout=xvfb_log, stderr=subprocess.STDOUT,
        )
        os.close(display_writer)
        app = None
        log = (directory / "player.log").open("wb")
        try:
            ready, _, _ = select.select([display_reader], [], [], 10)
            if not ready:
                raise RuntimeError("Xvfb did not publish a display")
            display_number = os.read(display_reader, 32).strip().decode("ascii")
            if not display_number.isdigit():
                raise RuntimeError(f"Xvfb returned invalid display {display_number!r}")

            media, codec, encoder = create_video_fixture(directory, "fallback", 10.0)
            short_media, _, _ = create_video_fixture(directory, "short-eof", 1.5)
            verify_socket = directory / "verify.sock"
            (directory / "xdg-config").mkdir(exist_ok=True)
            (directory / "xdg-data").mkdir(exist_ok=True)
            (directory / "xdg-cache").mkdir(exist_ok=True)
            environment = os.environ.copy()
            environment.update(
                DISPLAY=f":{display_number}",
                QT_QPA_PLATFORM="xcb",
                QSG_RHI_BACKEND="opengl",
                LIBGL_ALWAYS_SOFTWARE="1",
                LP_NUM_THREADS="2",
                XDG_CONFIG_HOME=str(directory / "xdg-config"),
                XDG_DATA_HOME=str(directory / "xdg-data"),
                XDG_CACHE_HOME=str(directory / "xdg-cache"),
                LUMA_NO_AUTOSPAWN_HUB="1",
                LUMA_VERIFY_OUT_DIR=str(directory / "captures"),
            )
            app = subprocess.Popen(
                [str(player), "--new-instance", "--enable-verify", "--verify-sock", str(verify_socket),
                 "--native-video-engine"],
                env=environment, stdout=log, stderr=subprocess.STDOUT,
            )

            def call(method: str, params: dict | None = None) -> dict:
                if app is not None and app.poll() is not None:
                    raise AssertionError(f"Player exited early with {app.returncode}")
                return rpc(verify_socket, method, params)

            wait_for(lambda: verify_socket.exists(), "verification socket", 20)
            rpc(verify_socket, "player_command", {"action": "ui_route", "route": "player"})
            call("player_command", {"action": "load", "path": str(media)})

            def pipeline() -> dict:
                return call("pipeline_json")

            def native_presenting() -> dict | None:
                report = pipeline()
                video = report.get("video", {})
                native = video.get("nativeEngine", {})
                status = call("player_command", {"action": "status"})
                if native.get("selected") and native.get("active"):
                    return {"pipeline": report, "status": status}
                if report.get("video", {}).get("lastRenderError") or native.get("fallbackReason"):
                    return {"pipeline": report, "status": status}
                return None

            initial = wait_for(native_presenting, "native presentation", 25)
            if not initial["pipeline"].get("video", {}).get("nativeEngine", {}).get("selected"):
                raise AssertionError(f"Native playback did not reach presentation: {json.dumps(initial, sort_keys=True)}")
            call("player_command", {"action": "tone_mapping", "curve": "bt.2446a"})
            call("player_command", {"action": "gamut_mapping", "mode": "relative"})
            tone_gamut_state = wait_for(
                lambda: (snapshot if snapshot.get("video", {}).get("nativeEngine", {}).get("selected")
                         else {"unexpectedFallback": snapshot}) if (snapshot := pipeline()) else None,
                "native render settings remain selected after supported tone/gamut changes", 4)
            if "unexpectedFallback" in tone_gamut_state:
                raise AssertionError(f"Supported tone/gamut change left native playback: {json.dumps(tone_gamut_state, sort_keys=True)}")
            current_status = call("player_command", {"action": "status"})
            current_aspect = current_status.get("aspectMode")
            call("player_command", {"action": "set_aspect_mode", "mode": current_aspect})
            same_aspect_state = pipeline()
            if not same_aspect_state.get("video", {}).get("nativeEngine", {}).get("selected"):
                raise AssertionError(f"Unchanged aspect setting triggered fallback: {json.dumps(same_aspect_state, sort_keys=True)}")
            if call("player_command", {"action": "pause"}).get("ok") is not True:
                raise AssertionError("Could not pause native playback")
            wait_for(lambda: pipeline().get("video", {}).get("nativeEngine", {}).get("playback", {}).get("paused"),
                     "native pause", 5)
            call("player_command", {"action": "seek", "position": 3.0})

            def paused_seek_complete() -> dict | None:
                report = pipeline()
                video = report.get("video", {})
                native = video.get("nativeEngine", {})
                playback = native.get("playback", {})
                if native.get("selected") and playback.get("paused") and abs(playback.get("position", -1) - 3.0) < 0.12:
                    return report
                return None

            native_seek = wait_for(paused_seek_complete, "paused native seek to 3 seconds", 8)
            native_position = native_seek["video"]["nativeEngine"]["playback"]["position"]
            call("player_command", {"action": "set_aspect_mode", "mode": "fill"})
            call("player_command", {"action": "set_sub_font", "value": "DejaVu Sans"})
            call("player_command", {"action": "set_speed", "value": 1.25})

            last_fallback_observation: dict = {}

            def mpv_recovered(expected_phase: str | None = None) -> dict | None:
                report = pipeline()
                status = call("player_command", {"action": "status"})
                video = report.get("video", {})
                native = video.get("nativeEngine", {})
                last_fallback_observation.clear()
                last_fallback_observation.update({"video": video, "status": status})
                allowed_phases = (expected_phase,) if expected_phase else ("paused", "playing")
                if (not native.get("selected") and not native.get("transitionPending")
                        and video.get("engine") == "libmpv_gl_interop"
                        and video.get("sessionPhase") in allowed_phases):
                    return {"pipeline": report, "status": status}
                return None

            try:
                recovered = wait_for(lambda: mpv_recovered("paused"), "mpv fallback session", 18)
            except AssertionError as error:
                raise AssertionError(f"{error}; last diagnostics: {json.dumps(last_fallback_observation, sort_keys=True)}")
            status = recovered["status"]
            status = wait_for(lambda: (current if current.get("hasVideoFrame") else None)
                              if (current := call("player_command", {"action": "status"})) else None,
                              "mpv rendered frame after fallback", 10)
            video = recovered["pipeline"]["video"]
            if not status.get("paused") or abs(status.get("position", -1) - native_position) > 0.8:
                raise AssertionError(f"Fallback did not preserve paused seek position: native={native_position}, mpv={status}")
            if "aspect mode" not in video["nativeEngine"].get("fallbackReason", ""):
                raise AssertionError(f"Fallback reason was not retained: {video['nativeEngine']}")
            if (status.get("aspectMode") != "fill" or status.get("subFont") != "DejaVu Sans"):
                raise AssertionError(f"Queued mpv-only settings were not applied after fallback: {status}")

            # Phase 2: Runtime PipeWire DSP change (Night Mode) during active native playback
            # must trigger clean ordered fallback to mpv (never silently ignored).
            call("player_command", {"action": "stop"})
            stopped_after_phase1 = pipeline()["video"]["nativeEngine"]
            if stopped_after_phase1.get("fallbackReason", "") != "":
                raise AssertionError(
                    f"Expected fallbackReason to clear on stop() after Phase 1, got: {stopped_after_phase1}"
                )
            call("player_command", {"action": "set_speed", "value": 1.0})
            call("player_command", {"action": "set_aspect_mode", "mode": "auto"})
            call("player_command", {"action": "set_sub_font", "value": "Noto Sans CJK SC"})
            call("player_command", {"action": "set_native_video_engine", "enabled": True})
            call("player_command", {"action": "load", "path": str(media)})
            wait_for(native_presenting, "native presentation for Phase 2 DSP check", 20)
            call("player_command", {"action": "set_night_mode", "enabled": True})
            last_fallback_observation.clear()
            try:
                dsp_recovered = wait_for(lambda: mpv_recovered("playing"), "mpv fallback after PipeWire Night Mode DSP", 18)
            except AssertionError as error:
                raise AssertionError(f"{error}; last diagnostics: {json.dumps(last_fallback_observation, sort_keys=True)}")
            dsp_status = wait_for(
                lambda: (cur if cur.get("hasVideoFrame") and cur.get("nightModeEnabled") else None)
                if (cur := call("player_command", {"action": "status"})) else None,
                "mpv frame and Night Mode active after DSP fallback", 10)
            dsp_reason = dsp_recovered["pipeline"]["video"]["nativeEngine"].get("fallbackReason", "")
            if "audio DSP" not in dsp_reason:
                raise AssertionError(f"Expected audio DSP fallback reason, got: {dsp_recovered['pipeline']['video']['nativeEngine']}")
            call("player_command", {"action": "set_night_mode", "enabled": False})

            # Phase 3: Fast EOF after fallback on a 1.5s clip proves activeFallbackEntry
            # event filtering NEVER swallows real MPV_EVENT_END_FILE.
            call("player_command", {"action": "stop"})
            call("player_command", {"action": "load", "path": str(short_media)})
            wait_for(native_presenting, "native presentation on short 1.5s clip", 20)
            call("player_command", {"action": "set_speed", "value": 2.0})
            last_fallback_observation.clear()
            try:
                wait_for(lambda: mpv_recovered("playing"), "mpv fallback on short 1.5s clip", 15)
            except AssertionError as error:
                raise AssertionError(f"{error}; last diagnostics: {json.dumps(last_fallback_observation, sort_keys=True)}")
            last_eof_status: dict = {}

            def short_clip_eof() -> dict | None:
                cur = call("player_command", {"action": "status"})
                last_eof_status.clear()
                last_eof_status.update(cur)
                return cur if cur.get("eofReached") else None

            try:
                eof_state = wait_for(
                    short_clip_eof,
                    "real EOF delivery after fallback on short clip", 10)
            except AssertionError as error:
                diag = {
                    "paused": last_eof_status.get("paused"),
                    "position": last_eof_status.get("position"),
                    "eofReached": last_eof_status.get("eofReached"),
                    "status": last_eof_status,
                }
                raise AssertionError(f"{error}; last status: {json.dumps(diag, sort_keys=True)}")

            # Phase 4: Rapid media reload mid-fallback transition proves generation isolation
            # and clean settlement with zero error and zero hung transitionPending.
            call("player_command", {"action": "stop"})
            call("player_command", {"action": "set_speed", "value": 1.0})
            call("player_command", {"action": "load", "path": str(media)})
            wait_for(native_presenting, "native presentation for Phase 4 reload race", 20)
            call("player_command", {"action": "set_aspect_mode", "mode": "stretch"})
            call("player_command", {"action": "load", "path": str(short_media)})
            settled = wait_for(
                lambda: (
                    {"pipeline": rep, "status": cur}
                    if (
                        not rep["video"]["nativeEngine"].get("transitionPending")
                        and cur.get("currentPath") == str(short_media)
                        and cur.get("hasVideoFrame")
                        and not cur.get("lastError")
                    )
                    else None
                )
                if (rep := pipeline()) and (cur := call("player_command", {"action": "status"}))
                else None,
                "clean settlement after rapid reload mid-fallback", 20)

            # Phase 5: Dolby Vision Profile 7 FEL stream must be rejected by NativeMediaDecoder
            # and fall back cleanly to mpv with an explicit Profile 7 diagnostic reason.
            dovi_p7_fallback_reason = ""
            if codec == "h264":
                dovi_p7_media = directory / "dovi-p7-fel.mp4"
                inject_dvcc_into_mp4(media, dovi_p7_media, profile=7, el_present=1)
                call("player_command", {"action": "stop"})
                call("player_command", {"action": "set_aspect_mode", "mode": "auto"})
                call("player_command", {"action": "set_speed", "value": 1.0})
                call("player_command", {"action": "set_native_video_engine", "enabled": True})
                last_fallback_observation.clear()
                call("player_command", {"action": "load", "path": str(dovi_p7_media)})
                try:
                    p7_recovered = wait_for(lambda: mpv_recovered("playing"), "mpv fallback for Dolby Vision Profile 7 FEL", 18)
                except AssertionError as error:
                    raise AssertionError(
                        f"{error}; last diagnostics: {json.dumps(last_fallback_observation, sort_keys=True)}"
                    )
                last_p7_frame_observation: dict = {}

                def p7_frame_rendered() -> dict | None:
                    cur = call("player_command", {"action": "status"})
                    last_p7_frame_observation.clear()
                    last_p7_frame_observation.update({"pipeline": pipeline(), "status": cur})
                    return cur if cur.get("hasVideoFrame") else None

                try:
                    wait_for(
                        p7_frame_rendered,
                        "mpv rendered frame after Dolby Vision Profile 7 FEL fallback", 10,
                    )
                except AssertionError as error:
                    raise AssertionError(
                        f"{error}; last diagnostics: {json.dumps(last_p7_frame_observation, sort_keys=True)}"
                    )
                dovi_p7_fallback_reason = p7_recovered["pipeline"]["video"]["nativeEngine"].get("fallbackReason", "")
                if "Profile 7" not in dovi_p7_fallback_reason:
                    raise AssertionError(
                        f"Expected Profile 7 fallback reason, got: {p7_recovered['pipeline']['video']['nativeEngine']}"
                    )
                call("player_command", {"action": "stop"})
                stopped_after_p7 = pipeline()["video"]["nativeEngine"]
                if stopped_after_p7.get("fallbackReason", "") != "":
                    raise AssertionError(
                        f"Expected Profile 7 fallbackReason to clear on stop(), got: {stopped_after_p7}"
                    )

            print(json.dumps({
                "fixtureCodec": codec,
                "fixtureEncoder": encoder,
                "nativeInitiallyPresented": initial["pipeline"]["video"]["nativeEngine"]["playback"]["presentedFrames"],
                "fallbackEngine": video["engine"],
                "fallbackSessionPhase": video["sessionPhase"],
                "hasVideoFrameAfterFallback": status["hasVideoFrame"],
                "pausedAfterFallback": status["paused"],
                "nativePositionBeforeFallback": native_position,
                "positionAfterFallback": status["position"],
                "fallbackReason": video["nativeEngine"]["fallbackReason"],
                "dspFallbackReason": dsp_reason,
                "dspNightModeActive": dsp_status["nightModeEnabled"],
                "doviP7FallbackReason": dovi_p7_fallback_reason,
                "shortClipEofReached": eof_state["eofReached"],
                "rapidReloadSettledPath": settled["status"]["currentPath"],
                "rapidReloadTransitionPending": settled["pipeline"]["video"]["nativeEngine"]["transitionPending"],
            }, sort_keys=True))
            return 0
        except Exception as error:
            log.flush()
            log_path = directory / "player.log"
            try:
                detail = log_path.read_text(errors="replace")[-12000:]
            except OSError:
                detail = ""
            print(f"{error}\nPlayer log tail:\n{detail}")
            return 1
        finally:
            if app is not None and app.poll() is None:
                app.terminate()
                try:
                    app.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    app.kill()
                    app.wait(timeout=4)
            if xvfb.poll() is None:
                xvfb.terminate()
                try:
                    xvfb.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    xvfb.kill()
                    xvfb.wait(timeout=3)
            log.close()
            xvfb_log.close()
            os.close(display_reader)


if __name__ == "__main__":
    raise SystemExit(main())
