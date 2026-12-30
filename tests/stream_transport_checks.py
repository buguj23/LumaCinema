"""Real hub/player/mpv transport checks, using authenticated HTTP Range media."""
import base64
from contextlib import contextmanager
from dataclasses import dataclass, field
import http.server
import re
import secrets
import threading
import time
from pathlib import Path


@dataclass
class RangeSource:
    url: str
    source_id: int
    counts: dict
    probe_seen: threading.Event
    allow_probe: threading.Event
    password: str = field(repr=False)
    expected_auth: str = field(repr=False)


@contextmanager
def authenticated_range_source(rpc, hub_socket, media_path):
    payload = Path(media_path).read_bytes()
    password = secrets.token_urlsafe(24)
    expected_auth = "Basic " + base64.b64encode(f"transport:{password}".encode()).decode()
    counts = {"rangeReads": 0, "unauthenticated": 0, "metadataProbes": 0}
    counts_lock = threading.Lock()
    probe_seen = threading.Event()
    allow_probe = threading.Event()

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass

        def authorized(self):
            if self.headers.get("Authorization") == expected_auth:
                return True
            with counts_lock:
                counts["unauthenticated"] += 1
            self.send_response(401)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return False

        def do_PROPFIND(self):
            if self.authorized():
                self.send_response(207)
                self.send_header("Content-Length", "0")
                self.end_headers()

        def do_HEAD(self):
            probe_seen.set()
            allow_probe.wait(timeout=10)
            self.send_media(False)

        def do_GET(self):
            self.send_media(True)

        def send_media(self, body):
            if not self.authorized():
                return
            start, end = 0, len(payload) - 1
            range_header = self.headers.get("Range")
            if range_header:
                match = re.fullmatch(r"bytes=(\d+)-(\d*)", range_header)
                if not match or int(match[1]) >= len(payload):
                    self.send_response(416)
                    self.send_header("Content-Range", f"bytes */{len(payload)}")
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                start = int(match[1])
                end = min(end, int(match[2])) if match[2] else end
                with counts_lock:
                    counts["rangeReads"] += int(body)
            if not body:
                with counts_lock:
                    counts["metadataProbes"] += 1
            self.send_response(206 if range_header else 200)
            self.send_header("Content-Type", "video/x-matroska")
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Length", str(end - start + 1))
            if range_header:
                self.send_header("Content-Range", f"bytes {start}-{end}/{len(payload)}")
            self.end_headers()
            if body:
                try:
                    self.wfile.write(payload[start:end + 1])
                except (BrokenPipeError, ConnectionResetError):
                    pass  # mpv is allowed to cancel an outstanding range on seek.

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base_url = f"http://127.0.0.1:{server.server_port}/media"
    url = base_url + "/calibration.mkv"
    try:
        source = rpc(str(hub_socket), "sources.add", {
            "name": "Transport regression", "protocol": "webdav",
            "url": base_url, "username": "transport", "secret": password,
        })["result"]
        assert source["ok"], "Cannot register authenticated transport fixture"
        assert source["online"], "Authenticated WebDAV source probe failed"
        yield RangeSource(url, source["id"], counts, probe_seen, allow_probe, password, expected_auth)
    finally:
        allow_probe.set()
        server.shutdown()
        server.server_close()
        thread.join(timeout=2)


def verify_stream_transports(rpc, hub_socket, player_socket, player_pid, media_path):
    with authenticated_range_source(rpc, hub_socket, media_path) as source:
        return check_transport_switches(rpc, hub_socket, player_socket, player_pid, source)


def check_transport_switches(rpc, hub_socket, player_socket, player_pid, source):
    url, counts = source.url, source.counts
    password, expected_auth = source.password, source.expected_auth

    def call(socket, method, params=None):
        return rpc(str(socket), method, params or {})["result"]

    def command(action, **params):
        return call(player_socket, "player_command", {"action": action, **params})

    def wait_for(predicate, message):
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            if predicate():
                return
            time.sleep(0.05)
        raise AssertionError(message)

    def is_playing(external):
        state = command("status")
        video = call(player_socket, "pipeline_json")["video"]
        return (state["duration"] > 1 and state["position"] > 0.05
                and not state["lastError"] and state["currentPath"] == url
                and video["streamProxyActive"]
                and (video["surfaceHost"] == "external_window") == external
                and (external or state["hasVideoFrame"]))

    def active_count():
        return call(hub_socket, "sources.proxy_stats")["activeStreams"]

    try:
        command("stop")
        wait_for(lambda: active_count() == 0, "Previous proxy lease was not released")
        command("ui_route", route="player")
        command("load", path=url, sourceId=source.source_id, directHdr=True)
        wait_for(source.probe_seen.is_set, "Hub did not probe the upstream media")
        command("direct_hdr", enabled=True)
        video = call(player_socket, "pipeline_json")["video"]
        assert video["sessionPhase"] == "resolving", "External launch bypassed pending admission"
        source.allow_probe.set()
        wait_for(lambda: is_playing(True), "Cold external playback did not use the hub proxy")
        assert active_count() == 1, "Cold external playback leaked a proxy lease"

        children = set()
        for child_file in Path(f"/proc/{player_pid}/task").glob("*/children"):
            children.update(child_file.read_text().split())
        mpv_commands = []
        for pid in children:
            try:
                args = Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0")
            except FileNotFoundError:
                continue
            if args and Path(args[0].decode()).name == "mpv":
                assert all(password.encode() not in arg and expected_auth.encode() not in arg for arg in args)
                assert url.encode() not in args, "External mpv bypassed the proxy URL"
                assert any(b"http://127.0.0.1:" in arg and b"/s/" in arg for arg in args)
                mpv_commands.append(pid)
        assert len(mpv_commands) == 1, "Expected one real external mpv process"

        command("direct_hdr", enabled=False)
        wait_for(lambda: is_playing(False), "Returning to embedded reused a released proxy URL")
        wait_for(lambda: active_count() == 1, "Returning to embedded leaked a proxy lease")
        command("seek", position=4.0)
        wait_for(lambda: command("status")["position"] >= 4.0, "Proxy seek did not reach its target")
        command("direct_hdr", enabled=True)
        wait_for(lambda: is_playing(True), "Embedded-to-external proxy transfer failed")
        assert active_count() == 1, "Transport switch duplicated the proxy lease"
        video = call(player_socket, "pipeline_json")["video"]
        assert video["frameTimingSource"] == "none" and video["frameTimingSampleCount"] == 0
        assert video["renderedFrames"] == 0 and video["reusedRenderFrames"] == 0
        assert video["interopSyncMode"] == "none" and not video["zeroCopyScanout"]
        assert video["presentationRefreshNs"] == 0 and not video["presentationFeedbackActive"]
        command("stop")
        wait_for(lambda: active_count() == 0, "Stop leaked a proxy lease")
        assert counts["rangeReads"] > 0 and counts["unauthenticated"] == 0, counts
        return {**counts, "coldExternal": True, "returnEmbedded": True,
                "switchExternal": True, "leasesAfterStop": 0}
    finally:
        source.allow_probe.set()
        command("stop")
