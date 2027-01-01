"""Production native PCM playback and mpv fallback over one authenticated Hub lease."""

from __future__ import annotations

from pathlib import Path
import subprocess
import tempfile

from fixtures import detect_ffmpeg_encoders
from native_controller_fallback import wait_for
from stream_transport_checks import authenticated_range_source


def create_audible_dual_track_fixture(directory: Path) -> Path:
    encoders = detect_ffmpeg_encoders()
    if "libx264" in encoders:
        encoder, container, v_opts = "libx264", "mp4", ["-preset", "ultrafast"]
    elif "libvpx-vp9" in encoders:
        encoder, container, v_opts = "libvpx-vp9", "webm", ["-deadline", "realtime", "-cpu-used", "8"]
    else:
        raise RuntimeError("Audible dual-track fixture requires libx264 or libvpx-vp9")
    audio_codec = "aac" if container == "mp4" else "libopus"
    out = directory / f"native-audible-dual.{container}"
    subprocess.run(
        [
            "ffmpeg", "-y", "-nostdin", "-v", "error",
            "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=24:duration=8",
            "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=8",
            "-f", "lavfi", "-i", "sine=frequency=880:sample_rate=48000:duration=8",
            "-map", "0:v:0", "-map", "1:a:0", "-map", "2:a:0",
            "-c:v", encoder, *v_opts, "-pix_fmt", "yuv420p",
            "-c:a", audio_codec, "-b:a", "128k",
            "-metadata:s:a:0", "title=Tone440",
            "-metadata:s:a:1", "title=Tone880",
            str(out),
        ],
        check=True,
        timeout=30,
    )
    return out


def verify_native_proxy_fallback(rpc, hub_socket: Path, player_binary: Path,
                                 environment: dict, media_path: Path) -> dict:
    verify_socket = hub_socket.parent / "native-proxy-verify.sock"
    # Keep the parent E2E's isolated XDG data and PipeWire graph. A verbose mpv
    # log can include the ephemeral loopback URL, so retain numeric evidence only.
    child_env = dict(environment, LUMA_HUB_SOCKET=str(hub_socket), LUMA_NO_AUTOSPAWN_HUB="1",
                     LUMA_MPV_LOG="0", QT_QPA_PLATFORM="xcb", QSG_RHI_BACKEND="opengl",
                     LIBGL_ALWAYS_SOFTWARE="1", LP_NUM_THREADS="2")
    with tempfile.TemporaryDirectory(prefix="luma-native-audible-") as tmp_dir:
        audible_media = create_audible_dual_track_fixture(Path(tmp_dir))
        with authenticated_range_source(rpc, hub_socket, audible_media) as source:
            source.allow_probe.set()
            player = subprocess.Popen(
                [str(player_binary), "--new-instance", "--enable-verify", "--verify-sock",
                 str(verify_socket), "--native-video-engine"],
                env=child_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )
            try:
                return check_proxy_playback(rpc, hub_socket, player, verify_socket, source)
            finally:
                if player.poll() is None:
                    player.terminate()
                    try:
                        player.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        player.kill()
                        player.wait(timeout=5)


def verify_frozen_native_mpv_fallback(rpc, hub_socket: Path, player_binary: Path,
                                      environment: dict, media_path: Path) -> dict:
    """Verify --native-video-engine falls back cleanly to stock mpv when native support is compiled out."""
    verify_socket = hub_socket.parent / "frozen-native-proxy-verify.sock"
    child_env = dict(environment, LUMA_HUB_SOCKET=str(hub_socket), LUMA_NO_AUTOSPAWN_HUB="1",
                     LUMA_MPV_LOG="0", QT_QPA_PLATFORM="xcb", QSG_RHI_BACKEND="opengl",
                     LIBGL_ALWAYS_SOFTWARE="1", LP_NUM_THREADS="2")
    with authenticated_range_source(rpc, hub_socket, media_path) as source:
        source.allow_probe.set()
        player = subprocess.Popen(
            [str(player_binary), "--new-instance", "--enable-verify", "--verify-sock",
             str(verify_socket), "--native-video-engine"],
            env=child_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        try:
            def call(method, params=None):
                if player.poll() is not None:
                    raise AssertionError(f"Frozen native fallback player exited with {player.returncode}")
                return rpc(str(verify_socket), method, params or {})["result"]

            def command(action, **params):
                result = call("player_command", {"action": action, **params})
                if not result.get("ok"):
                    raise AssertionError(f"Player rejected {action}")
                return result

            def active_streams():
                return rpc(str(hub_socket), "sources.proxy_stats")["result"]["activeStreams"]

            def ready():
                if player.poll() is not None:
                    raise AssertionError(f"Frozen native fallback player exited with {player.returncode}")
                return verify_socket.is_socket() and command("status")["settingsRestored"]

            wait_for(ready, "player connected to Hub and restored preferences", 20)
            pre_load_native = call("pipeline_json")["video"]["nativeEngine"]
            assert pre_load_native["compiled"] is False, pre_load_native
            assert pre_load_native["requested"] is True and pre_load_native.get("cliOverride") is True, pre_load_native
            assert "frozen" in pre_load_native.get("reason", "").lower(), pre_load_native
            assert active_streams() == 0, "Previous transport retained a lease"

            command("ui_route", route="player")
            command("load", path=source.url, sourceId=source.source_id)

            def mpv_playing():
                video = call("pipeline_json")["video"]
                native = video["nativeEngine"]
                current = command("status")
                if video.get("lastRenderError") or video["sessionPhase"] == "error":
                    raise AssertionError(f"Stock mpv fallback failed in phase {video['sessionPhase']}: {video}")
                if (native["compiled"] is False and not native["selected"] and not native["active"]
                        and not native["transitionPending"]
                        and video["engine"] == "libmpv_gl_interop"
                        and video["sessionPhase"] == "playing"
                        and video["streamProxyActive"]
                        and current["hasVideoFrame"] and not current["lastError"]
                        and current["currentPath"] == source.url):
                    return current, native
                return None

            playing_state, native_diag = wait_for(mpv_playing, "stock mpv playback fallback on authenticated proxy", 30)
            assert active_streams() == 1, "Expected exactly one active proxy lease during stock mpv fallback"
            assert "frozen" in native_diag.get("fallbackReason", "").lower(), native_diag
            command("stop")
            wait_for(lambda: active_streams() == 0, "proxy lease release after stop", 20)
            counts = source.counts
            assert counts["metadataProbes"] == 1 and counts["rangeReads"] > 0 and counts["unauthenticated"] == 0, counts
            return {
                "compiled": False,
                "nativePresentation": False,
                "mpvFallbackPresentation": True,
                "cliOverridePreservedOverHubZero": pre_load_native.get("cliOverride") is True,
                "activeLeasesDuringPlayback": 1,
                "activeLeasesAfterStop": 0,
                "proxyRevision": playing_state["activeProxyRevision"],
                "metadataProbes": counts["metadataProbes"],
                "authenticatedRanges": counts["rangeReads"],
                "unauthenticatedRequests": counts["unauthenticated"],
            }
        finally:
            if player.poll() is None:
                player.terminate()
                try:
                    player.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    player.kill()
                    player.wait(timeout=5)


def check_proxy_playback(rpc, hub_socket, player, verify_socket, source):
    def call(method, params=None):
        if player.poll() is not None:
            raise AssertionError(f"Native proxy player exited with {player.returncode}")
        return rpc(str(verify_socket), method, params or {})["result"]

    def command(action, **params):
        result = call("player_command", {"action": action, **params})
        if not result.get("ok"):
            raise AssertionError(f"Player rejected {action}")
        return result

    def active_streams():
        return rpc(str(hub_socket), "sources.proxy_stats")["result"]["activeStreams"]

    def ready():
        if player.poll() is not None:
            raise AssertionError(f"Native proxy player exited with {player.returncode}")
        return verify_socket.is_socket() and command("status")["settingsRestored"]

    wait_for(ready, "player connected to Hub and restored preferences", 20)
    pre_load_native = call("pipeline_json")["video"]["nativeEngine"]
    assert pre_load_native["requested"] is True and pre_load_native.get("cliOverride") is True, pre_load_native
    assert active_streams() == 0, "Previous transport retained a lease"
    command("ui_route", route="player")
    command("load", path=source.url, sourceId=source.source_id)

    def native_playing():
        report = call("pipeline_json")
        video = report["video"]
        native = video["nativeEngine"]
        if native.get("fallbackReason") or video.get("lastRenderError") or video["sessionPhase"] == "error":
            raise AssertionError(f"Native proxy playback failed in phase {video['sessionPhase']}, "
                                 f"selected={native['selected']}, available={native['available']}")
        pcm = report["audio"].get("nativePcm", {})
        if (native["selected"] and native["active"] and video["renderedFrames"] > 0
                and pcm.get("ready") and pcm.get("clockValid") and pcm["consumedFrames"] > 0
                and pcm["clockPosition"] > 0.05):
            return report
        return None

    initial = wait_for(native_playing, "native video and PipeWire PCM on authenticated proxy", 25)
    state = command("status")
    revision = state["activeProxyRevision"]
    assert revision > 0 and state["currentPath"] == source.url and state["hasVideoFrame"]
    assert initial["video"]["streamProxyActive"] and active_streams() == 1
    assert initial["sync"]["clockSource"] == "estimated_pipewire_audible"
    pcm = initial["audio"]["nativePcm"]
    assert (pcm["sampleRate"], pcm["channels"], pcm["sampleFormat"]) == (48000, 2, "s16")
    assert not pcm["failed"] and pcm["writtenFrames"] >= pcm["consumedFrames"]
    assert state["activeAudioTrack"] == 1, state
    # Live native audio track switch (440 Hz track 1 -> 880 Hz track 2) must stay
    # native and then preserve track 2 across the mpv speed fallback.
    command("select_audio", id=2)
    wait_for(
        lambda: (
            cur if (cur["activeAudioTrack"] == 2 and cur["nativeVideoEngineSelected"]) else None
        )
        if (cur := command("status")) else None,
        "native audio track switch to track 2 (880 Hz)", 10)
    switched_pcm = wait_for(
        lambda: (
            p if (p.get("ready") and p.get("clockValid") and p.get("consumedFrames", 0) > 0) else None
        )
        if (p := call("pipeline_json")["audio"].get("nativePcm", {})) else None,
        "native PCM active on track 2", 10)
    state = command("status")
    command("set_speed", value=1.25)

    def mpv_playing():
        video = call("pipeline_json")["video"]
        native = video["nativeEngine"]
        current = command("status")
        if (current["activeProxyRevision"] != revision or not video["streamProxyActive"]
                or current["currentPath"] != source.url):
            raise AssertionError("Fallback replaced the admitted stream or changed the source")
        if (not native["selected"] and not native["active"] and not native["transitionPending"]
                and video["engine"] == "libmpv_gl_interop" and video["sessionPhase"] == "playing"
                and current["hasVideoFrame"] and not current["paused"] and not current["lastError"]
                and current["position"] > state["position"] and current["speed"] == 1.25):
            assert "playback speed" in native["fallbackReason"] and native["deferredActionCount"] == 0
            assert current["activeAudioTrack"] == state["activeAudioTrack"]
            return current
        return None

    recovered = wait_for(mpv_playing, "mpv presentation through original proxy", 30)
    assert active_streams() == 1, "Fallback duplicated the proxy lease"
    command("stop")
    wait_for(lambda: active_streams() == 0, "proxy lease release after stop", 20)
    assert command("status")["activeProxyRevision"] == 0
    counts = source.counts
    assert counts["metadataProbes"] == 1 and counts["rangeReads"] > 0 and counts["unauthenticated"] == 0, counts
    return {
        "nativePresentation": True, "mpvFallbackPresentation": True,
        "activeLeasesBeforeFallback": 1, "activeLeasesAfterFallback": 1, "activeLeasesAfterStop": 0,
        "sameProxyRevision": revision == recovered["activeProxyRevision"],
        "metadataProbes": counts["metadataProbes"], "authenticatedRanges": counts["rangeReads"],
        "unauthenticatedRequests": counts["unauthenticated"],
        "nativePcmConsumedFrames": pcm["consumedFrames"], "nativeClockSeconds": pcm["clockPosition"],
        "switchedAudioTrack": state["activeAudioTrack"],
        "switchedTrackPcmConsumedFrames": switched_pcm["consumedFrames"],
        "cliOverridePreservedOverHubZero": pre_load_native.get("cliOverride") is True,
        "fallbackSpeed": recovered["speed"],
    }
