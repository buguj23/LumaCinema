"""Exercise native playback and mpv fallback on one authenticated Hub proxy lease."""

from __future__ import annotations

import base64
import http.server
import json
import os
from pathlib import Path
import secrets
import socket
import subprocess
import threading
import time


def ensure_player_ready(player, verify_socket: Path):
    if player.poll() is not None:
        raise AssertionError(f"Native proxy player exited with {player.returncode}")
    return verify_socket.exists()


def verify_native_proxy_fallback(rpc, hub_socket: Path, player_binary: Path,
                                 runtime_dir: Path, evidence_dir: Path,
                                 media_path: Path) -> dict:
    payload = media_path.read_bytes()
    password = secrets.token_urlsafe(24)
    expected_auth = "Basic " + base64.b64encode(f"native:{password}".encode()).decode()
    counts = {"metadataProbes": 0, "authenticatedRanges": 0, "unauthenticatedRequests": 0}
    authorization_lock = threading.Lock()

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass

        def authorized(self):
            if self.headers.get("Authorization") == expected_auth:
                return True
            with authorization_lock:
                counts["unauthenticatedRequests"] += 1
            self.send_response(401)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return False

        def do_HEAD(self):
            if self.authorized():
                with authorization_lock:
                    counts["metadataProbes"] += 1
                self.respond(False)

        def do_PROPFIND(self):
            if not self.authorized():
                return
            body = (
                '<?xml version="1.0" encoding="utf-8"?>'
                '<D:multistatus xmlns:D="DAV:"><D:response><D:href>/</D:href>'
                '<D:propstat><D:prop><D:resourcetype><D:collection/>'
                '</D:resourcetype></D:prop><D:status>HTTP/1.1 200 OK</D:status>'
                '</D:propstat></D:response></D:multistatus>'
            ).encode()
            self.send_response(207)
            self.send_header("Content-Type", "application/xml")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.authorized():
                self.respond(True)

        def respond(self, body):
            start, end = 0, len(payload) - 1
            requested = self.headers.get("Range")
            if requested:
                prefix, interval = requested.split("=", 1)
                first, last = interval.split("-", 1)
                start = int(first)
                end = min(end, int(last)) if last else end
                if prefix != "bytes" or start >= len(payload):
                    self.send_response(416)
                    self.send_header("Content-Range", f"bytes */{len(payload)}")
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                with authorization_lock:
                    counts["authenticatedRanges"] += int(body)
            self.send_response(206 if requested else 200)
            self.send_header("Content-Type", "video/x-matroska")
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Length", str(end - start + 1))
            if requested:
                self.send_header("Content-Range", f"bytes {start}-{end}/{len(payload)}")
            self.end_headers()
            if body:
                try:
                    self.wfile.write(payload[start:end + 1])
                except (BrokenPipeError, ConnectionResetError):
                    pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    server_thread = threading.Thread(target=server.serve_forever, daemon=True)
    server_thread.start()
    base_url = f"http://127.0.0.1:{server.server_port}"
    media_url = f"{base_url}/dav/native-fallback.mkv"

    verify_socket = runtime_dir / "native-proxy-verify.sock"
    player_log_path = evidence_dir / "native-proxy-fallback.log"
    player_log = player_log_path.open("w", encoding="utf-8")
    environment = os.environ.copy()
    environment.update(
        XDG_RUNTIME_DIR=str(runtime_dir),
        LUMA_NO_AUTOSPAWN_HUB="1",
        LUMA_VERIFY_OUT_DIR=str(evidence_dir),
        QT_QPA_PLATFORM="xcb",
        QSG_RHI_BACKEND="opengl",
        LIBGL_ALWAYS_SOFTWARE="1",
        LP_NUM_THREADS="2",
    )
    player = None

    def call(method, params=None):
        if player is not None and player.poll() is not None:
            raise AssertionError(f"Native proxy player exited with {player.returncode}")
        return rpc(str(verify_socket), method, params or {})["result"]

    def wait_for(predicate, description, timeout=25):
        deadline = time.monotonic() + timeout
        last = None
        while time.monotonic() < deadline:
            last = predicate()
            if last:
                return last
            time.sleep(0.1)
        raise AssertionError(f"Timed out waiting for {description}, last value={last}")

    def proxy_stats():
        return rpc(str(hub_socket), "sources.proxy_stats")["result"]

    try:
        player = subprocess.Popen(
            [str(player_binary), "--new-instance", "--enable-verify", "--verify-sock",
             str(verify_socket), "--native-video-engine"],
            env=environment, stdout=player_log, stderr=subprocess.STDOUT,
        )
        wait_for(lambda: ensure_player_ready(player, verify_socket), "native player's verification socket")
        call("player_command", {"action": "ui_route", "route": "player"})
        source_url = base_url + "/dav"
        source = rpc(str(hub_socket), "sources.add", {
            "name": "Native fallback lease", "protocol": "webdav", "url": source_url,
            "username": "native", "secret": password,
        })["result"]
        if not source.get("ok"):
            raise AssertionError(f"Could not register native fallback source: {source}")
        if source.get("online") is not True:
            raise AssertionError(f"Authenticated WebDAV source probe failed: {source}")
        call("player_command", {"action": "load", "path": media_url, "sourceId": source["id"]})

        def native_active():
            video = call("pipeline_json")["video"]
            native = video.get("nativeEngine", {})
            if native.get("selected") and native.get("active"):
                return video
            if native.get("fallbackReason") or video.get("lastRenderError"):
                raise AssertionError(f"Native proxy playback failed: {json.dumps(video, sort_keys=True)}")
            return None

        initial_video = wait_for(native_active, "native presentation on authenticated proxy")
        before = proxy_stats()
        if not initial_video.get("streamProxyActive") or before.get("activeStreams") != 1:
            raise AssertionError(f"Native playback did not retain one proxy lease: {initial_video}, {before}")
        call("player_command", {"action": "set_speed", "value": 1.25})

        def mpv_fallback():
            video = call("pipeline_json")["video"]
            state = call("player_command", {"action": "status"})
            if (not video.get("nativeEngine", {}).get("selected")
                    and video.get("engine") == "libmpv_gl_interop"
                    and video.get("sessionPhase") in ("playing", "paused")
                    and state.get("hasVideoFrame")):
                return video
            return None

        fallback_video = wait_for(mpv_fallback, "mpv presentation through original proxy", timeout=30)
        after = proxy_stats()
        if not fallback_video.get("streamProxyActive") or after.get("activeStreams") != 1:
            raise AssertionError(f"Native fallback lost or duplicated its proxy lease: {fallback_video}, {after}")
        if (counts["metadataProbes"] != 1 or counts["authenticatedRanges"] == 0
                or counts["unauthenticatedRequests"] != 0):
            raise AssertionError(f"Proxy did not confine upstream credentials: {counts}")

        call("player_command", {"action": "stop"})
        wait_for(lambda: proxy_stats().get("activeStreams") == 0, "proxy lease release after stop")
        return {
            "nativePresentation": True,
            "mpvFallbackPresentation": True,
            "activeLeasesBeforeFallback": before["activeStreams"],
            "activeLeasesAfterFallback": after["activeStreams"],
            "activeLeasesAfterStop": 0,
            **counts,
        }
    except Exception as error:
        player_log.flush()
        tail = player_log_path.read_text(encoding="utf-8", errors="replace")[-12000:]
        raise AssertionError(f"{error}\nNative proxy player log tail:\n{tail}") from error
    finally:
        if player is not None and player.poll() is None:
            player.terminate()
            try:
                player.wait(timeout=5)
            except subprocess.TimeoutExpired:
                player.kill()
                player.wait(timeout=5)
        player_log.close()
        server.shutdown()
        server.server_close()
        server_thread.join(timeout=2)
