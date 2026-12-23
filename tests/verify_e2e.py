#!/usr/bin/env python3
"""
LumaCinema v0.2.0 Sandboxed End-to-End, Security, Performance & Visual Verification Suite.
- 100% isolated in a temporary XDG_DATA_HOME / XDG_RUNTIME_DIR / LUMA_VERIFY_OUT_DIR
  (NEVER touches the user's real ~/.local/share/lumacinema/library.db!).
- Tests real 10-bit HEVC PQ HDR + embedded subtitle + 2-chapter MKV fixture.
- Quantitatively proves TRUE Before-vs-After A/B split-screen math (zero fake cheat).
- Verifies MCP Bearer-token auth, CSRF Origin blocking, and screenshot path sandboxing.
- Verifies FTS5 SQLite schema, filename parser edge cases, real ffmpeg thumbnails/barcodes,
  WebDAV PROPFIND VFS browsing, HTTP M3U IPTV import, and sid=0 subtitle track reset.
"""

import http.server
import json
import os
import shutil
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HUB_BIN = ROOT / "hub" / "target" / "release" / "luma-hub"
PLAYER_BIN = ROOT / "build" / "player" / "luma-cinema"
ARTIFACTS_DIR = ROOT / "tests" / "artifacts"


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def unix_rpc(sock_path: str, method: str, params: dict | None = None, timeout: float = 15.0) -> dict:
    payload = json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params or {}}) + "\n"
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(timeout)
        s.connect(sock_path)
        s.sendall(payload.encode("utf-8"))
        buf = b""
        while b"\n" not in buf:
            chunk = s.recv(65536)
            if not chunk:
                break
            buf += chunk
    line = buf.split(b"\n", 1)[0].decode("utf-8")
    return json.loads(line)


def http_mcp(port: int, body: dict, token: str | None, origin: str | None = None) -> tuple[int, str]:
    data = json.dumps(body).encode("utf-8")
    headers = {"Content-Type": "application/json"}
    if token is not None:
        headers["Authorization"] = f"Bearer {token}"
    if origin is not None:
        headers["Origin"] = origin
    req = urllib.request.Request(f"http://127.0.0.1:{port}/mcp", data=data, headers=headers, method="POST")
    try:
        with urllib.request.urlopen(req, timeout=8) as resp:
            return resp.status, resp.read().decode("utf-8")
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode("utf-8", errors="replace")


def start_mock_remote_server() -> tuple[http.server.ThreadingHTTPServer, int]:
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            if self.path == "/playlist.m3u":
                body = (
                    "#EXTM3U\n"
                    '#EXTINF:-1 group-title="News",Global News, Live HD\n'
                    "http://127.0.0.1:9/news.m3u8\n"
                    '#EXTINF:-1 group-title="Cinema",4K HDR Showcase\n'
                    "http://127.0.0.1:9/cinema.m3u8\n"
                ).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/x-mpegURL")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            self.send_response(404)
            self.end_headers()

        def do_PROPFIND(self):
            xml = (
                '<?xml version="1.0" encoding="utf-8"?>'
                '<D:multistatus xmlns:D="DAV:">'
                '<D:response><D:href>/dav/</D:href><D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype></D:prop></D:propstat></D:response>'
                '<D:response><D:href>/dav/Dune.Part.Two.2024.2160p.mkv</D:href><D:propstat><D:prop><D:displayname>Dune.Part.Two.2024.2160p.mkv</D:displayname><D:getcontentlength>4200000000</D:getcontentlength><D:resourcetype/></D:prop></D:propstat></D:response>'
                '<D:response><D:href>/dav/Anime/</D:href><D:propstat><D:prop><D:displayname>Anime</D:displayname><D:resourcetype><D:collection/></D:resourcetype></D:prop></D:propstat></D:response>'
                "</D:multistatus>"
            ).encode("utf-8")
            self.send_response(207)
            self.send_header("Content-Type", "application/xml; charset=utf-8")
            self.send_header("Content-Length", str(len(xml)))
            self.end_headers()
            self.wfile.write(xml)

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    return srv, port


def generate_fixtures(media_dir: Path) -> dict[str, Path]:
    media_dir.mkdir(parents=True, exist_ok=True)

    # 1. Real 10-bit HEVC PQ HDR + embedded SRT subtitle + 2 real MKV chapters
    srt_path = media_dir / "_sub.srt"
    srt_path.write_text(
        "1\n00:00:00,200 --> 00:00:11,500\nLumaCinema 10-bit HDR Embedded Subtitle Check\n",
        encoding="utf-8",
    )
    meta_path = media_dir / "_chapters.txt"
    meta_path.write_text(
        ";FFMETADATA1\n"
        "[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=5000\ntitle=Dawn of Man\n"
        "[CHAPTER]\nTIMEBASE=1/1000\nSTART=5000\nEND=12000\ntitle=Jupiter Mission\n",
        encoding="utf-8",
    )

    hdr_mkv = media_dir / "2001.A.Space.Odyssey.1968.2160p.DV.HDR10.Atmos.mkv"
    subprocess.run(
        [
            "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
            "-f", "lavfi", "-i", "testsrc2=size=1280x720:rate=30:duration=12",
            "-f", "lavfi", "-i", "sine=frequency=440:duration=12",
            "-i", str(srt_path),
            "-i", str(meta_path),
            "-map", "0:v", "-map", "1:a", "-map", "2:s", "-map_metadata", "3",
            "-c:v", "libx265", "-preset", "ultrafast", "-pix_fmt", "yuv420p10le",
            "-x265-params", "log-level=error:hdr-opt=1:colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc",
            "-c:a", "aac", "-ac", "2", "-c:s", "srt",
            str(hdr_mkv),
        ],
        check=True,
    )
    srt_path.unlink()
    meta_path.unlink()

    # 2. Uniform mid-gray 10-bit calibration clip for EXACT quantitative A/B luminance verification
    ab_clip = media_dir / "AB.Calibration.1080p.mkv"
    subprocess.run(
        [
            "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
            "-f", "lavfi", "-i", "color=c=#4a5568:size=1280x720:rate=30:duration=12",
            "-f", "lavfi", "-i", "anullsrc=r=48000:cl=stereo", "-t", "12",
            "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
            "-c:a", "aac",
            str(ab_clip),
        ],
        check=True,
    )

    # 3. Parser edge-case fixtures (DVDRip must NOT be DV; TrueHD alone must NOT be Atmos; Show.2020.S01E01!)
    dvdrip = media_dir / "Adventure.Time.DVDRip.mkv"
    series = media_dir / "Show.2020.S01E01.1080p.TrueHD.mkv"
    for p in (dvdrip, series):
        subprocess.run(
            [
                "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
                "-f", "lavfi", "-i", "smptebars=size=640x360:rate=24:duration=2",
                "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
                str(p),
            ],
            check=True,
        )

    return {"hdr": hdr_mkv, "ab": ab_clip, "dvdrip": dvdrip, "series": series}


def wait_for_file(path: Path, timeout: float = 10.0) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if path.exists():
            return True
        time.sleep(0.08)
    return False


def main() -> int:
    assert HUB_BIN.exists(), f"Missing hub binary: {HUB_BIN}"
    assert PLAYER_BIN.exists(), f"Missing player binary: {PLAYER_BIN}"

    ARTIFACTS_DIR.mkdir(parents=True, exist_ok=True)
    sandbox = Path(tempfile.mkdtemp(prefix="lumacinema_e2e_"))
    data_home = sandbox / "data"
    runtime_dir = sandbox / "run"
    verify_out = sandbox / "verify_out"
    media_dir = sandbox / "media"
    for d in (data_home, runtime_dir, verify_out, media_dir):
        d.mkdir(parents=True, exist_ok=True)
    os.chmod(runtime_dir, 0o700)

    mcp_port = pick_free_port()
    hub_sock = runtime_dir / "lumacinema-hub.sock"
    verify_sock = runtime_dir / "lumacinema-verify.sock"
    token_file = data_home / "lumacinema" / "mcp.token"
    db_file = data_home / "lumacinema" / "library.db"

    env = os.environ.copy()
    orig_runtime = os.environ.get("XDG_RUNTIME_DIR", "")
    if orig_runtime:
        for sock_name in filter(None, [os.environ.get("WAYLAND_DISPLAY"), "pipewire-0", "pulse", "bus"]):
            src = Path(orig_runtime) / sock_name
            dst = runtime_dir / sock_name
            if src.exists() and not dst.exists():
                dst.symlink_to(src)

    env["XDG_DATA_HOME"] = str(data_home)
    env["XDG_RUNTIME_DIR"] = str(runtime_dir)
    env["LUMA_VERIFY_OUT_DIR"] = str(verify_out)
    env["LUMA_MCP_PORT"] = str(mcp_port)
    env["LUMA_ENABLE_VERIFY"] = "1"
    # Ensure Qt uses the live desktop Wayland/X11 display if present; fallback cleanly
    if "WAYLAND_DISPLAY" in os.environ and "QT_QPA_PLATFORM" not in env:
        env["QT_QPA_PLATFORM"] = "wayland"

    mock_srv, mock_port = start_mock_remote_server()
    hub_proc = None
    player_proc = None

    try:
        print(f"[1/7] Generating real 10-bit HEVC HDR + subtitle + chapter fixtures in {media_dir} ...")
        fixtures = generate_fixtures(media_dir)

        print(f"[2/7] Launching sandboxed luma-hub on MCP port {mcp_port} ...")
        hub_proc = subprocess.Popen(
            [str(HUB_BIN)],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        assert wait_for_file(hub_sock, 8.0), "luma-hub Unix socket did not appear"
        assert wait_for_file(token_file, 5.0), "luma-hub MCP Bearer token file did not appear"
        mcp_token = token_file.read_text(encoding="utf-8").strip()
        assert len(mcp_token) >= 32, f"MCP token too short: {len(mcp_token)}"

        # --- Security & Protocol Compliance Assertions ---
        print("[3/7] Verifying MCP Bearer auth, anti-CSRF Origin block, & JSON-RPC compliance ...")
        st, _ = http_mcp(mcp_port, {"jsonrpc": "2.0", "id": 1, "method": "tools/list"}, token=None)
        assert st == 401, f"Expected 401 without Bearer token, got {st}"

        st, _ = http_mcp(mcp_port, {"jsonrpc": "2.0", "id": 1, "method": "tools/list"}, token="wrong-token")
        assert st == 401, f"Expected 401 with bad Bearer token, got {st}"

        st, _ = http_mcp(mcp_port, {"jsonrpc": "2.0", "id": 1, "method": "tools/list"}, token=mcp_token, origin="https://evil.example")
        assert st == 403, f"Expected 403 on cross-origin CSRF attempt, got {st}"

        st, body = http_mcp(mcp_port, {"jsonrpc": "2.0", "method": "notifications/initialized"}, token=mcp_token)
        assert st == 202 and body == "", f"Expected 202 empty body for notification, got {st} {body!r}"

        st, body = http_mcp(mcp_port, {"jsonrpc": "2.0", "id": 2, "method": "nonexistent/method"}, token=mcp_token)
        parsed = json.loads(body)
        assert st == 200 and parsed.get("error", {}).get("code") == -32601, f"Expected -32601, got {parsed}"

        # --- Scanner, Filename Parser, FTS5, Thumbnails, Real Barcode, VFS & IPTV ---
        print("[4/7] Verifying batch scanner, filename parser, real FTS5, thumbnails, WebDAV VFS & IPTV ...")
        t0 = time.monotonic()
        scan_res = unix_rpc(str(hub_sock), "library.scan", {"path": str(media_dir)}, timeout=60.0)["result"]
        scan_ms = (time.monotonic() - t0) * 1000.0
        assert scan_res["indexed"] == 4, f"Expected 4 scanned items, got {scan_res}"
        print(f"      Scanned 4 media files + generated ffmpeg thumbnails in {scan_ms:.0f} ms")

        # Direct SQLite FTS5 schema integrity check (Audit #11!)
        con = sqlite3.connect(str(db_file))
        fts_rows = con.execute("SELECT title, badges_json FROM media_fts").fetchall()
        con.close()
        assert len(fts_rows) == 4, f"Expected 4 FTS5 rows, got {len(fts_rows)}"

        # FTS5 query search
        search_items = unix_rpc(str(hub_sock), "library.list", {"query": "Odyssey"})["result"]["items"]
        assert len(search_items) == 1 and search_items[0]["year"] == 1968, f"Bad Odyssey parse: {search_items}"
        assert search_items[0]["title"] == "2001 A Space Odyssey", f"Bad 2001 title: {search_items[0]['title']}"
        assert Path(search_items[0]["posterPath"]).exists(), f"Missing generated thumbnail: {search_items[0]}"

        all_items = {Path(i["path"]).name: i for i in unix_rpc(str(hub_sock), "library.list", {})["result"]["items"]}
        assert "DV" not in all_items["Adventure.Time.DVDRip.mkv"]["badges"], (
            f"DVDRip wrongly tagged as DV: {all_items['Adventure.Time.DVDRip.mkv']['badges']}"
        )
        assert all_items["Show.2020.S01E01.1080p.TrueHD.mkv"]["seasonEpisode"] == "S01E01", (
            f"Failed S01E01 parse: {all_items['Show.2020.S01E01.1080p.TrueHD.mkv']}"
        )
        assert "Atmos" not in all_items["Show.2020.S01E01.1080p.TrueHD.mkv"]["badges"], (
            f"Bare TrueHD wrongly tagged as Atmos: {all_items['Show.2020.S01E01.1080p.TrueHD.mkv']['badges']}"
        )

        # IPTV HTTP subscription import + comma title preservation + live stream anti-pollution
        imp = unix_rpc(str(hub_sock), "iptv.import", {"source": f"http://127.0.0.1:{mock_port}/playlist.m3u"})["result"]
        assert imp["imported"] == 2, f"Expected 2 IPTV channels, got {imp}"
        iptv_list = unix_rpc(str(hub_sock), "iptv.list", {})["result"]
        names = [c["name"] for c in iptv_list["channels"]]
        assert "Global News, Live HD" in names, f"Comma in IPTV title truncated: {names}"
        assert set(iptv_list["groups"]) >= {"全部", "News", "Cinema"}, f"Missing IPTV groups: {iptv_list['groups']}"

        # Live HLS stream progress MUST NOT pollute media_items
        unix_rpc(str(hub_sock), "history.save", {
            "path": "http://127.0.0.1:9/news.m3u8", "title": "Global News", "position": 30.0, "duration": 0.0
        })
        after_live = unix_rpc(str(hub_sock), "library.list", {})["result"]["items"]
        assert len(after_live) == 4, f"Live IPTV stream polluted media_items! count={len(after_live)}"

        # Real WebDAV PROPFIND VFS test + browse
        src = unix_rpc(str(hub_sock), "sources.add", {
            "name": "Local Mock WebDAV",
            "protocol": "webdav",
            "url": f"http://127.0.0.1:{mock_port}/dav/",
            "username": "admin",
            "secret": "pass123",
        })["result"]
        test_r = unix_rpc(str(hub_sock), "sources.test", {"id": src["id"]})["result"]
        assert test_r["online"] is True, f"WebDAV test failed: {test_r}"
        browse_r = unix_rpc(str(hub_sock), "sources.browse", {"id": src["id"], "subpath": ""})["result"]
        entry_names = [e["name"] for e in browse_r["entries"]]
        assert "Dune.Part.Two.2024.2160p.mkv" in entry_names and "Anime" in entry_names, f"Bad WebDAV browse: {browse_r}"

        # Real ffmpeg 12-frame Movie Barcode extraction
        tk = unix_rpc(str(hub_sock), "tickets.create", {
            "path": str(fixtures["hdr"]),
            "title": "2001 A Space Odyssey",
            "rating": 5,
            "note": "Real 12-frame Movie Barcode verification",
            "specs": "HEVC 10-bit HDR",
        })["result"]["ticket"]
        assert len(tk["barcode"]) == 12 and all(c.startswith("#") and len(c) == 7 for c in tk["barcode"]), f"Bad barcode: {tk}"

        # --- Launch Player with --enable-verify ---
        print("[5/7] Launching sandboxed luma-cinema (--enable-verify) ...")
        player_proc = subprocess.Popen(
            [str(PLAYER_BIN), "--enable-verify"],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if not wait_for_file(verify_sock, 10.0):
            err_out = ""
            if player_proc.poll() is not None:
                err_out = player_proc.stderr.read() if player_proc.stderr else ""
            else:
                player_proc.terminate()
                _, err_out = player_proc.communicate(timeout=3)
            raise AssertionError(f"luma-cinema verification socket did not appear. stderr:\n{err_out}")
        time.sleep(1.5)

        # Verify path traversal protection in capture_composited_frame!
        trav = unix_rpc(str(verify_sock), "capture_composited_frame", {"path": "../../.bashrc"})["result"]
        assert trav["ok"] is True
        saved_trav = Path(trav["path"]).resolve()
        assert saved_trav.parent == verify_out.resolve(), f"PATH TRAVERSAL ESCAPE: {saved_trav}"
        assert not (sandbox / ".bashrc").exists()

        # Screenshot 1: Light Mode Library with real thumbnails
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "theme:light"})
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "library"})
        time.sleep(0.8)
        s1 = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "01_library_light.png"})["result"]
        assert s1["ok"] and s1["nonBlackRatio"] > 0.7, f"Library light capture failed: {s1}"

        # Screenshot 2: Light Mode Settings
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "settings"})
        time.sleep(0.5)
        s2 = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "02_settings_light.png"})["result"]
        assert s2["ok"] and s2["nonBlackRatio"] > 0.7, f"Settings light capture failed: {s2}"

        # --- Quantitative TRUE A/B Split-Screen Verification (Audit #10.1!) ---
        print("[6/7] Running quantitative TRUE Before-vs-After A/B Split-Screen GPU math verification ...")
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "theme:dark"})
        unix_rpc(str(verify_sock), "player_command", {"action": "load", "path": str(fixtures["ab"])})
        time.sleep(1.6)
        unix_rpc(str(verify_sock), "player_command", {"action": "pause"})
        time.sleep(0.3)

        # Case A: Standard mode (NO enhancement) + A/B Split ON -> Left and Right MUST be virtually identical!
        unix_rpc(str(verify_sock), "player_command", {"action": "tone_mode", "mode": "standard"})
        unix_rpc(str(verify_sock), "player_command", {"action": "enhance", "enabled": False})
        unix_rpc(str(verify_sock), "player_command", {"action": "ab_split", "enabled": True, "pos": 0.5})
        time.sleep(0.5)
        cap_none = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "_ab_standard.png"})["result"]
        diff_none = abs(cap_none["rightMeanLuminance"] - cap_none["leftMeanLuminance"])
        print(f"      A/B Standard (no enh): left={cap_none['leftMeanLuminance']:.4f}, right={cap_none['rightMeanLuminance']:.4f}, |diff|={diff_none:.4f}")
        assert diff_none < 0.015, f"FAKE A/B DETECTED! Standard mode right differed from left by {diff_none:.4f}"

        # Case B: MyPlayerGO Bright mode (1.35x non-clipping lift) + A/B Split ON -> Right MUST be measurably brighter!
        unix_rpc(str(verify_sock), "player_command", {"action": "tone_mode", "mode": "bright"})
        time.sleep(0.5)
        cap_bright = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "_ab_bright.png"})["result"]
        delta_bright = cap_bright["rightMeanLuminance"] - cap_bright["leftMeanLuminance"]
        print(f"      A/B Bright (1.35x):    left={cap_bright['leftMeanLuminance']:.4f}, right={cap_bright['rightMeanLuminance']:.4f}, delta=+{delta_bright:.4f}")
        assert 0.030 < delta_bright < 0.050, f"Bright A/B lift out of analytical range (~0.037): delta={delta_bright:.4f}"

        # Case C: MyPlayerGO Dynamic mode (1.55x lift) -> Right MUST lift even higher than Bright!
        unix_rpc(str(verify_sock), "player_command", {"action": "tone_mode", "mode": "dynamic"})
        time.sleep(0.5)
        cap_dyn = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "_ab_dynamic.png"})["result"]
        delta_dyn = cap_dyn["rightMeanLuminance"] - cap_dyn["leftMeanLuminance"]
        print(f"      A/B Dynamic (1.55x):   left={cap_dyn['leftMeanLuminance']:.4f}, right={cap_dyn['rightMeanLuminance']:.4f}, delta=+{delta_dyn:.4f}")
        assert delta_dyn > delta_bright + 0.012, f"Dynamic A/B lift did not exceed Bright: dyn={delta_dyn:.4f} vs bright={delta_bright:.4f}"

        # --- Real 10-bit HEVC PQ HDR + Subtitle sid=0 + Frame Timings + Visual Captures ---
        print("[7/7] Testing 10-bit HEVC PQ HDR playback, sid=0 track reset, frame timings & final captures ...")
        unix_rpc(str(verify_sock), "player_command", {"action": "load", "path": str(fixtures["hdr"])})
        time.sleep(1.8)

        # Verify Audit #7: select_sub(1) then select_sub(0) MUST reset activeSubtitleTrack to 0!
        r_sub1 = unix_rpc(str(verify_sock), "player_command", {"action": "select_sub", "id": 1})["result"]
        time.sleep(0.3)
        r_sub0 = unix_rpc(str(verify_sock), "player_command", {"action": "select_sub", "id": 0})["result"]
        time.sleep(0.3)
        r_check = unix_rpc(str(verify_sock), "player_command", {"action": "play"})["result"]
        assert r_check["activeSubtitleTrack"] == 0, f"sid=no highlight bug STILL PRESENT! activeSubtitleTrack={r_check['activeSubtitleTrack']}"

        # Verify real frame timings (ADVANCED_CONTROL, no pause inflation!)
        time.sleep(1.2)
        timings = unix_rpc(str(verify_sock), "dump_frame_timings")["result"]
        print(f"      Frame timings: samples={timings['sampleCount']}, p50={timings['p50FrameMs']:.1f}ms, p99={timings['p99FrameMs']:.1f}ms")
        assert timings["sampleCount"] >= 5 and timings["p50FrameMs"] < 100.0, f"Bad frame timings: {timings}"

        # Capture 03: Real A/B Split + Bright + CAS + HDR Drawer on 10-bit HEVC HDR clip
        unix_rpc(str(verify_sock), "player_command", {"action": "tone_mode", "mode": "bright"})
        unix_rpc(str(verify_sock), "player_command", {"action": "enhance", "enabled": True, "strength": 0.7})
        unix_rpc(str(verify_sock), "player_command", {"action": "ab_split", "enabled": True, "pos": 0.48})
        unix_rpc(str(verify_sock), "player_command", {"action": "hdr_analysis", "mode": 0})
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_overlay", "overlay": "hdr", "visible": True})
        time.sleep(0.6)
        s3 = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "03_player_ab_real.png"})["result"]
        assert s3["ok"] and s3["nonBlackRatio"] > 0.35, f"A/B visual capture failed: {s3}"

        # Capture 04: 64-scanline Bottom-Right Luma Waveform Scope + TrackDrawer
        unix_rpc(str(verify_sock), "player_command", {"action": "ab_split", "enabled": False})
        unix_rpc(str(verify_sock), "player_command", {"action": "hdr_analysis", "mode": 2})
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_overlay", "overlay": "tracks", "visible": True})
        time.sleep(0.6)
        s4 = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "04_player_hdr_scope_dark.png"})["result"]
        assert s4["ok"] and s4["nonBlackRatio"] > 0.35, f"HDR scope capture failed: {s4}"

        # Capture 05: Dark Mode Library
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_overlay", "overlay": "tracks", "visible": False})
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "library"})
        time.sleep(0.6)
        s5 = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "05_library_dark.png"})["result"]
        assert s5["ok"] and s5["nonBlackRatio"] > 0.5, f"Library dark capture failed: {s5}"

        # Copy final screenshots out of sandbox into tests/artifacts/ for visual inspection
        for fname in (
            "01_library_light.png",
            "02_settings_light.png",
            "03_player_ab_real.png",
            "04_player_hdr_scope_dark.png",
            "05_library_dark.png",
        ):
            shutil.copy2(verify_out / fname, ARTIFACTS_DIR / fname)

        print("\n✅ ALL SANDBOXED E2E, SECURITY, FTS5, VFS, IPTV & REAL A/B MATH ASSERTIONS PASSED!")
        return 0
    finally:
        for p in (player_proc, hub_proc):
            if p is not None and p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    p.kill()
        mock_srv.shutdown()
        shutil.rmtree(sandbox, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
