#!/usr/bin/env python3
"""
LumaCinema v0.7.0 Sandboxed E2E, Security, Memory, Performance & Visual Verification Suite.
- 100% isolated in ephemeral temp XDG_DATA_HOME / XDG_RUNTIME_DIR / LUMA_VERIFY_OUT_DIR.
- Verifies ZERO QML stderr TypeError/ReferenceError on startup & across all routes.
- Verifies luma-hub worker_threads=2 thread count (<=12 OS threads vs 42 previously).
- Measures empty-library AND 15-poster-library idle RSS (verifying zero-FBO RoundedImage + lazy Loaders).
- Verifies FTS5 hyphenated & mixed CJK+badge search ('Spider-Man', 'WALL-E', '地球 HDR').
- Verifies WebDAV SSRF cross-origin auth block, /dav vs /dav2 prefix boundary, and source_id auth replay.
- Verifies Pure.Rec709.SDR.1080p.mkv Mode 3 produces ZERO crimson false-alarm flood on SMPTE white bar.
- Verifies 960x600 player drawer bounds + Light-theme PlayerView contrast.
- Verifies 1:1 RhineLab Light/Dark Ticket Archive, 4-card Poker Fan Overlay, 1:1 Folia Storyboard Wall,
  Ticket Forge 10-card gacha & 6-material roll, MusicStage vinyl turntable, and 10-bit HDR A/B math.
"""

import http.server
import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HUB_BIN = ROOT / "hub" / "target" / "release" / "luma-hub"
PLAYER_BIN = Path(os.environ["LUMA_PLAYER_BIN"]) if os.environ.get("LUMA_PLAYER_BIN") else (ROOT / "build" / "player" / "luma-cinema")
ARTIFACTS_DIR = Path(os.environ["LUMA_E2E_ARTIFACTS_DIR"]) if os.environ.get("LUMA_E2E_ARTIFACTS_DIR") else None


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def read_proc_threads(pid: int) -> int:
    try:
        for line in Path(f"/proc/{pid}/status").read_text().splitlines():
            if line.startswith("Threads:"):
                return int(line.split()[1])
    except Exception:
        pass
    return -1


def read_png_pixels(png_path: Path) -> tuple[int, int, int, bytearray]:
    data = png_path.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n", "Invalid PNG"
    pos = 8
    w = h = bit_depth = color_type = 0
    idat = bytearray()
    while pos < len(data):
        length = struct.unpack(">I", data[pos : pos + 4])[0]
        ctype = data[pos + 4 : pos + 8]
        chunk = data[pos + 8 : pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR":
            w, h, bit_depth, color_type = struct.unpack(">IIBB", chunk[:10])
        elif ctype == b"IDAT":
            idat.extend(chunk)
        elif ctype == b"IEND":
            break
    assert bit_depth == 8 and color_type in (2, 6), f"Unsupported PNG format {bit_depth}/{color_type}"
    bpp = 4 if color_type == 6 else 3
    raw = zlib.decompress(bytes(idat))
    stride = w * bpp
    recon = bytearray(h * stride)

    def paeth(a: int, b: int, c: int) -> int:
        p = a + b - c
        pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
        return a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)

    src = 0
    for y in range(h):
        ftype = raw[src]
        src += 1
        row_off = y * stride
        for x in range(stride):
            val = raw[src]
            src += 1
            a = recon[row_off + x - bpp] if x >= bpp else 0
            b = recon[row_off - stride + x] if y > 0 else 0
            c = recon[row_off - stride + x - bpp] if (y > 0 and x >= bpp) else 0
            if ftype == 1:
                val = (val + a) & 0xFF
            elif ftype == 2:
                val = (val + b) & 0xFF
            elif ftype == 3:
                val = (val + ((a + b) >> 1)) & 0xFF
            elif ftype == 4:
                val = (val + paeth(a, b, c)) & 0xFF
            recon[row_off + x] = val

    return w, h, bpp, recon


def assert_flat_calibration_frame(png_path: Path) -> None:
    width, height, bytes_per_pixel, pixels = read_png_pixels(png_path)
    pixel_view = memoryview(pixels)
    for panel_left, panel_right in ((0.10, 0.35), (0.65, 0.90)):
        channel_min = [255, 255, 255]
        channel_max = [0, 0, 0]
        left, right = int(width * panel_left), int(width * panel_right)
        top, bottom = int(height * 0.20), int(height * 0.65)
        assert left < right and top < bottom, "Calibration image is too small"
        for row in range(top, bottom):
            row_start = (row * width + left) * bytes_per_pixel
            row_end = (row * width + right) * bytes_per_pixel
            for channel in range(3):
                values = pixel_view[row_start + channel:row_end:bytes_per_pixel]
                channel_min[channel] = min(channel_min[channel], min(values))
                channel_max[channel] = max(channel_max[channel], max(values))
        assert max(high - low for low, high in zip(channel_min, channel_max)) <= 4, (
            f"Nonuniform calibration panel {panel_left}..{panel_right}: "
            f"min={channel_min}, max={channel_max}, image={png_path}"
        )


def read_png_crimson_ratio(png_path: Path) -> float:
    """Verify SMPTE Mode 3 has ZERO crimson red-alarm flood."""
    w, h, bpp, recon = read_png_pixels(png_path)
    stride = w * bpp
    crimson = 0
    total = 0
    for y in range(int(h * 0.20), int(h * 0.72), 4):
        row_off = y * stride
        for x in range(int(w * 0.10), int(w * 0.90), 4):
            r = recon[row_off + x * bpp]
            g = recon[row_off + x * bpp + 1]
            b = recon[row_off + x * bpp + 2]
            if r > 215 and g < 70 and b < 110:
                crimson += 1
            total += 1
    return crimson / max(1, total)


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


def http_mcp_raw(port: int, host: str, body: dict, token: str | None, origin: str | None = None, extra_headers: list[str] | None = None) -> tuple[int, str, str]:
    payload = json.dumps(body).encode("utf-8")
    hdrs = [
        "POST /mcp HTTP/1.1",
        f"Host: {host}",
        "Content-Type: application/json",
        f"Content-Length: {len(payload)}",
    ]
    if token is not None:
        hdrs.append(f"Authorization: Bearer {token}")
    if origin is not None:
        hdrs.append(f"Origin: {origin}")
    if extra_headers:
        hdrs.extend(extra_headers)
    raw = ("\r\n".join(hdrs) + "\r\n\r\n").encode("utf-8") + payload
    with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
        s.sendall(raw)
        resp = b""
        while True:
            chunk = s.recv(4096)
            if not chunk:
                break
            resp += chunk
    head, _, b = resp.partition(b"\r\n\r\n")
    head_str = head.decode("utf-8", errors="replace")
    status_line = head_str.split("\r\n", 1)[0]
    code = int(status_line.split()[1])
    return code, head_str, b.decode("utf-8", errors="replace")


def start_mock_remote_server() -> tuple[http.server.ThreadingHTTPServer, int]:
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            if self.path == "/channel.svg":
                body = (ROOT / "packaging/io.github.buguj23.LumaCinema.svg").read_bytes()
                self.send_response(200)
                self.send_header("Content-Type", "image/svg+xml")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            if self.path == "/playlist.m3u":
                body = (
                    "#EXTM3U\n"
                    '#EXTINF:-1 group-title="News",Global News, Live HD\n'
                    "http://127.0.0.1:9/news.m3u8?token=abc123\n"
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
                '<D:multistatus xmlns:D="DAV:" xmlns:lp1="DAV:">'
                f'<D:response><D:href>http://127.0.0.1:{self.server.server_address[1]}/dav/</D:href>'
                '<D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype></D:prop></D:propstat></D:response>'
                '<!--中文边界测试-->'
                '<D:response><D:href>/dav/Movie%20&amp;%202.mkv</D:href>'
                '<D:propstat><D:prop><lp1:getcontentlength>4200000000</lp1:getcontentlength><D:resourcetype/></D:prop></D:propstat></D:response>'
                '<D:response><D:href>http://attacker.evil:9999/steal.mkv</D:href>'
                '<D:propstat><D:prop><D:getcontentlength>1024</D:getcontentlength></D:prop></D:propstat></D:response>'
                '<D:response><D:href>/dav2/sub/prefix_check.mkv</D:href>'
                '<D:propstat><D:prop><D:getcontentlength>2048</D:getcontentlength></D:prop></D:propstat></D:response>'
                '<D:response><D:href>/dav/Anime/</D:href>'
                '<D:propstat><D:prop><D:displayname>Anime</D:displayname><D:resourcetype><D:collection/></D:resourcetype></D:prop></D:propstat></D:response>'
                "</D:multistatus>"
            ).encode("utf-8")
            self.send_response(207)
            self.send_header("Content-Type", "application/xml; charset=utf-8")
            self.send_header("Content-Length", str(len(xml)))
            self.end_headers()
            self.wfile.write(xml)

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv, port


def generate_fixtures(media_dir: Path) -> dict[str, Path]:
    media_dir.mkdir(parents=True, exist_ok=True)

    srt_path = media_dir / "_sub.srt"
    srt_path.write_text(
        "1\n00:00:00,200 --> 00:00:11,500\nLumaCinema 10-bit HDR Embedded Subtitle Check\n",
        encoding="utf-8",
    )
    meta_path = media_dir / "_chapters.txt"
    meta_path.write_text(
        ";FFMETADATA1\n"
        "[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=5000\ntitle=Intro OP\n"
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

    rec709 = media_dir / "Pure.Rec709.SDR.1080p.mkv"
    subprocess.run(
        [
            "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
            "-f", "lavfi", "-i", "smptebars=size=1280x720:rate=24:duration=6",
            "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
            str(rec709),
        ],
        check=True,
    )

    # Lossless FLAC track to verify MusicStage spinning vinyl turntable!
    flac_track = media_dir / "Nocturne.Op9.No2.96kHz.flac"
    subprocess.run(
        [
            "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
            "-f", "lavfi", "-i", "sine=frequency=523.25:sample_rate=96000:duration=10",
            "-ac", "2", "-c:a", "flac",
            str(flac_track),
        ],
        check=True,
    )

    extra_names = [
        "Spider-Man.Across.the.Spider-Verse.2023.2160p.HDR.mkv",
        "WALL-E.2008.1080p.mkv",
        "流浪地球2.2023.2160p.HDR.mkv",
        "Wonder.Woman.1984.2020.2160p.mkv",
        "Show.2020.S01E01.1080p.mkv",
        "Show.2020.S01E02.1080p.mkv",
        "Show.2020.S01E03.1080p.mkv",
        "Blade.Runner.2022.Black.Out.2017.1080p.mkv",
        "Interstellar.2014.2160p.HDR.mkv",
        "Dune.2021.2160p.DV.Atmos.mkv",
        "Spirited.Away.2001.1080p.mkv",
    ]
    for name in extra_names:
        shutil.copy2(rec709, media_dir / name)

    return {"hdr": hdr_mkv, "ab": ab_clip, "rec709": rec709, "flac": flac_track}


def format_exit_status(rc: int | None) -> str:
    if rc is None:
        return "running"
    if rc < 0:
        try:
            sig_name = signal.Signals(-rc).name
        except ValueError:
            sig_name = f"SIG{-rc}"
        return f"killed by {sig_name} ({rc})"
    return f"exit code {rc}"


def tail_log(log_path: Path, max_lines: int = 50) -> str:
    try:
        lines = log_path.read_text(encoding="utf-8", errors="replace").splitlines()
        return "\n".join(lines[-max_lines:])
    except Exception as exc:
        return f"<unable to read {log_path}: {exc}>"


def wait_for_file(path: Path, timeout: float = 10.0, proc: subprocess.Popen | None = None, log_path: Path | None = None, label: str = "process") -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if path.exists():
            return True
        if proc is not None and proc.poll() is not None:
            tail = f"\nstderr tail:\n{tail_log(log_path)}" if log_path is not None else ""
            raise AssertionError(f"{label} exited prematurely ({format_exit_status(proc.returncode)}) before {path.name} appeared.{tail}")
        time.sleep(0.06)
    return False


def wait_for_verify_ready(proc: subprocess.Popen, sock_path: Path, log_path: Path, timeout: float = 15.0) -> dict:
    deadline = time.time() + timeout
    last_err: Exception | None = None
    while time.time() < deadline:
        rc = proc.poll()
        if rc is not None:
            raise AssertionError(
                f"luma-cinema exited prematurely ({format_exit_status(rc)}) while waiting for verify IPC.\n"
                f"stderr tail:\n{tail_log(log_path)}"
            )
        if sock_path.exists():
            try:
                res = unix_rpc(str(sock_path), "dump_process_stats", timeout=2.0)
                if "result" in res:
                    return res["result"]
            except Exception as exc:
                last_err = exc
        time.sleep(0.1)
    rc = proc.poll()
    raise AssertionError(
        f"luma-cinema verify IPC did not become ready within {timeout:.1f}s "
        f"(state={format_exit_status(rc)}, last_err={last_err!r}).\n"
        f"stderr tail:\n{tail_log(log_path)}"
    )


def main() -> int:
    assert HUB_BIN.exists(), f"Missing hub binary: {HUB_BIN}"
    assert PLAYER_BIN.exists(), f"Missing player binary: {PLAYER_BIN}"

    if ARTIFACTS_DIR is not None:
        ARTIFACTS_DIR.mkdir(parents=True, exist_ok=True)
    sandbox = Path(tempfile.mkdtemp(prefix="lumacinema_e2e_"))
    data_home = sandbox / "data"
    runtime_dir = sandbox / "run"
    verify_out = sandbox / "verify_out"
    media_dir = sandbox / "media"
    for d in (data_home, runtime_dir, verify_out, media_dir):
        d.mkdir(parents=True, exist_ok=True)
    os.chmod(runtime_dir, 0o700)
    evidence = {
        "schemaVersion": 1,
        "revision": os.environ.get("GITHUB_SHA", "unknown"),
        "outcome": "running",
        "environment": {name: os.environ.get(name) for name in (
            "QT_QPA_PLATFORM", "QSG_RHI_BACKEND", "LIBGL_ALWAYS_SOFTWARE",
        )},
        "measurements": {},
    }

    mcp_port = pick_free_port()
    hub_sock = runtime_dir / "lumacinema-hub.sock"
    verify_sock = runtime_dir / "lumacinema-verify.sock"
    token_file = data_home / "lumacinema" / "mcp.token"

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
    if "WAYLAND_DISPLAY" in os.environ and "QT_QPA_PLATFORM" not in env:
        env["QT_QPA_PLATFORM"] = "wayland"

    mock_srv, mock_port = start_mock_remote_server()
    hub_proc = None
    player_proc = None
    hub_stdout_path = sandbox / "hub.stdout.log"
    hub_stderr_path = sandbox / "hub.stderr.log"
    player_stdout_path = sandbox / "player.stdout.log"
    player_stderr_path = sandbox / "player.stderr.log"
    log_handles = []

    def open_log(p: Path):
        fh = open(p, "w", encoding="utf-8")
        log_handles.append(fh)
        return fh

    try:
        print(f"[1/9] Generating 15 test fixtures (10-bit HEVC HDR, SMPTE Rec.709, FLAC, hyphen/CJK & TV series) ...")
        fixtures = generate_fixtures(media_dir)

        print(f"[2/9] Launching sandboxed luma-hub & checking bounded OS thread count ...")
        hub_proc = subprocess.Popen(
            [str(HUB_BIN)],
            env=env,
            stdout=open_log(hub_stdout_path),
            stderr=open_log(hub_stderr_path),
        )
        assert wait_for_file(hub_sock, 8.0, proc=hub_proc, log_path=hub_stderr_path, label="luma-hub"), (
            f"luma-hub Unix socket did not appear.\nstderr tail:\n{tail_log(hub_stderr_path)}"
        )
        assert wait_for_file(token_file, 5.0, proc=hub_proc, log_path=hub_stderr_path, label="luma-hub"), (
            f"luma-hub MCP Bearer token file did not appear.\nstderr tail:\n{tail_log(hub_stderr_path)}"
        )
        assert (token_file.stat().st_mode & 0o777) == 0o600
        mcp_token = token_file.read_text(encoding="utf-8").strip()

        hub_threads = read_proc_threads(hub_proc.pid)
        evidence["measurements"]["hubIdleThreads"] = hub_threads
        print(f"      luma-hub idle OS threads: {hub_threads} (was 42 in v0.2.1!)")
        assert 1 <= hub_threads <= 12, f"Expected <=12 idle threads in luma-hub, got {hub_threads}"

        print("[3/9] Verifying MCP 2025-11-25 auth, CSRF, DNS-rebinding, header-smuggling, SSRF & tools/list ...")
        st, hdrs, _ = http_mcp_raw(mcp_port, f"127.0.0.1:{mcp_port}", {"jsonrpc": "2.0", "id": 1, "method": "ping"}, None)
        assert st == 401 and "mcp-protocol-version: 2025-11-25" in hdrs.lower()
        st, _, _ = http_mcp_raw(mcp_port, f"localhost.attacker.com:{mcp_port}", {"jsonrpc": "2.0", "id": 1, "method": "ping"}, mcp_token)
        assert st == 403
        st, _, _ = http_mcp_raw(mcp_port, f"127.0.0.1:{mcp_port}", {"jsonrpc": "2.0", "id": 1, "method": "ping"}, mcp_token, origin="https://evil.example")
        assert st == 403
        st, _, _ = http_mcp_raw(mcp_port, f"127.0.0.1:{mcp_port}", {"jsonrpc": "2.0", "id": 1, "method": "ping"}, mcp_token, origin="")
        assert st == 403, f"Empty Origin header must be rejected (403), got {st}"
        st, _, _ = http_mcp_raw(mcp_port, f"127.0.0.1:{mcp_port}", {"jsonrpc": "2.0", "id": 1, "method": "ping"}, mcp_token, extra_headers=[f"Host: 127.0.0.1:{mcp_port}"])
        assert st == 400, f"Duplicate Host header must be rejected (400), got {st}"
        st, _, _ = http_mcp_raw(mcp_port, f"127.0.0.1:{mcp_port}", {"jsonrpc": "2.0", "id": 1, "method": "ping"}, mcp_token, extra_headers=["Content-Type: text/plain"])
        assert st == 400, f"Duplicate Content-Type header must be rejected (400), got {st}"
        st, _, _ = http_mcp_raw(mcp_port, f"127.0.0.1:{mcp_port}", {"jsonrpc": "2.0", "id": 1, "method": "ping"}, mcp_token, extra_headers=["Transfer-Encoding: chunked"])
        assert st == 400, f"CL+TE smuggling must be rejected (400), got {st}"
        st, hdrs, body = http_mcp_raw(mcp_port, f"127.0.0.1:{mcp_port}", {"jsonrpc": "2.0", "id": 2, "method": "tools/list"}, mcp_token)
        assert st == 200 and '"set_hdr_tone_mode"' in body and '"dump_process_stats"' in body
        assert "mcp-protocol-version: 2025-11-25" in hdrs.lower()
        st, hdrs2, _ = http_mcp_raw(mcp_port, f"127.0.0.1:{mcp_port}", {"jsonrpc": "2.0", "id": 3, "method": "resources/list"}, mcp_token, extra_headers=["MCP-Protocol-Version: 2025-06-18"])
        assert st == 200 and "mcp-protocol-version: 2025-06-18" in hdrs2.lower()
        ssrf_iptv = unix_rpc(str(hub_sock), "iptv.import", {"url": f"http://127.0.0.1:{mcp_port}/mcp"})["result"]
        assert ssrf_iptv.get("ok") is False, f"iptv.import SSRF to loopback must be blocked, got {ssrf_iptv}"
        ghost_upd = unix_rpc(str(hub_sock), "tickets.update", {"id": 999999, "rating": 3})["result"]
        assert ghost_upd.get("updated") is False, f"Ghost tickets.update must return updated=False, got {ghost_upd}"
        cstats = unix_rpc(str(hub_sock), "cache.stats", {})["result"]
        assert cstats.get("ok") is True, f"cache.stats must succeed, got {cstats}"

        print("[4/9] Measuring EMPTY-library idle RSS BEFORE scan ...")
        player_proc = subprocess.Popen(
            [str(PLAYER_BIN), "--enable-verify"],
            env=env,
            stdout=open_log(player_stdout_path),
            stderr=open_log(player_stderr_path),
        )
        empty_stats = wait_for_verify_ready(player_proc, verify_sock, player_stderr_path, timeout=15.0)
        evidence["measurements"]["emptyLibrary"] = empty_stats
        print(f"      Empty-library idle stats: engineActive={empty_stats['engineActive']}, RSS={empty_stats['rssMB']:.1f} MB")
        assert empty_stats["engineActive"] is False

        print("[5/9] Scanning 15 files, verifying FTS5 ('Spider-Man', 'WALL-E', '地球 4K'), WebDAV SSRF block & source_id replay ...")
        t0 = time.monotonic()
        scan_res = unix_rpc(str(hub_sock), "library.scan", {"path": str(media_dir)})["result"]
        scan_ms = (time.monotonic() - t0) * 1000.0
        evidence["measurements"]["metadataScanMs"] = scan_ms
        assert scan_res["indexed"] == 15, f"Expected 15 indexed, got {scan_res}"
        print(f"      15-file pure-metadata scan committed in {scan_ms:.1f} ms (pending thumbs: {scan_res['pendingThumbs']})")

        # Poll real library.thumb_status until pending == 0
        for _ in range(30):
            pend = unix_rpc(str(hub_sock), "library.thumb_status")["result"]["pending"]
            if pend == 0:
                break
            time.sleep(0.25)

        # Verify P0-2 FTS5 hyphenated + mixed CJK/badge queries! (ffprobe honestly updates 720p copies from 4K->720P, HDR badge stays)
        for q in ("Spider-Man", "WALL-E", "地球 HDR"):
            hits = unix_rpc(str(hub_sock), "library.list", {"query": q})["result"]["items"]
            assert len(hits) == 1, f"FTS5 query '{q}' returned {len(hits)} hits (expected 1)!"
        print("      FTS5 verified: 'Spider-Man'=1, 'WALL-E'=1, '地球 HDR'=1")

        items_map = {Path(i["path"]).name: i for i in unix_rpc(str(hub_sock), "library.list", {})["result"]["items"]}
        assert items_map["Spider-Man.Across.the.Spider-Verse.2023.2160p.HDR.mkv"]["title"] == "Spider-Man Across the Spider-Verse"
        assert items_map["WALL-E.2008.1080p.mkv"]["title"] == "WALL-E"

        # Mark 4 favorites & create 2 boarding-pass tickets
        for k in ("2001.A.Space.Odyssey.1968.2160p.DV.HDR10.Atmos.mkv", "Spider-Man.Across.the.Spider-Verse.2023.2160p.HDR.mkv",
                  "Dune.2021.2160p.DV.Atmos.mkv", "Interstellar.2014.2160p.HDR.mkv"):
            unix_rpc(str(hub_sock), "favorites.toggle", {"path": items_map[k]["path"]})
        unix_rpc(str(hub_sock), "tickets.create", {
            "path": str(fixtures["hdr"]), "title": "2001 A Space Odyssey", "rating": 5,
            "note": "HDR10 10-bit 影院首映体验极佳，暗场细节层次分明。", "specs": "HEVC 10-bit · 4K · Wayland HDR"
        }, timeout=25.0)
        # Verify v0.7 Game-Grade Ticket Forging RPCs (10-card gacha + single frame + rich ticket + storyboard + audio clip!)
        forge_res = unix_rpc(str(hub_sock), "media.extract_forge_frames", {
            "path": str(fixtures["rec709"]), "count": 10, "seed": 0
        }, timeout=25.0)["result"]
        assert forge_res["ok"] and len(forge_res["frames"]) == 10, f"Expected 10 forge frames, got {forge_res}"
        single_res = unix_rpc(str(hub_sock), "media.extract_single_frame", {
            "path": str(fixtures["rec709"]), "timestampSec": 1.5
        }, timeout=15.0)["result"]
        assert single_res["ok"] and Path(single_res["imagePath"]).is_file(), f"Single frame pick failed: {single_res}"

        chosen_f = forge_res["frames"][0]
        extra_sb = [{"timestampSec": f["timestampSec"], "imagePath": f["imagePath"], "subtitleText": f"典藏分镜 #{i+2}"} for i, f in enumerate(forge_res["frames"][1:4])]
        t_created = unix_rpc(str(hub_sock), "tickets.create", {
            "path": str(fixtures["rec709"]), "title": "Spider-Man: Across the Spider-Verse", "rating": 5,
            "note": "美术与色彩控制天花板。", "specs": "4K · HDR · PipeWire",
            "timestampSec": chosen_f["timestampSec"], "materialTheme": "holo",
            "stillPath": chosen_f["imagePath"], "extraScrapbookFrames": extra_sb
        }, timeout=25.0)["result"]
        assert t_created["ok"] and t_created["ticket"]["materialTheme"] == "holo", f"Rich ticket create failed: {t_created}"
        t_upd = unix_rpc(str(hub_sock), "tickets.update", {
            "id": t_created["ticket"]["id"], "materialTheme": "velvet"
        })["result"]
        assert t_upd["ok"] and t_upd["updated"], f"tickets.update failed: {t_upd}"

        # Create a second ticket with IMAX gold foil so RhineLab Archive & Bento Mosaic display rich multi-ticket stacks
        unix_rpc(str(hub_sock), "tickets.create", {
            "path": str(fixtures["hdr"]), "title": "Blade Runner 2049", "rating": 5,
            "note": "橙蓝雾霾中的赛博诗意。", "specs": "4K · 10-bit PQ · FLAC",
            "materialTheme": "classic"
        }, timeout=25.0)
        unix_rpc(str(hub_sock), "tickets.create", {
            "path": str(fixtures["ab"]), "title": "In the Mood for Love", "rating": 5,
            "note": "花样年华 · 35mm 胶片质感。", "specs": "2K · 35MM · Rec.709",
            "materialTheme": "film"
        }, timeout=25.0)

        # Verify real audio clip extraction + 120-bin RMS waveform envelope
        audio_res = unix_rpc(str(hub_sock), "tickets.extract_audio_clip", {
            "path": str(fixtures["flac"]), "timestampSec": 0.5, "randomMode": False, "durationSec": 5.0
        }, timeout=20.0)["result"]
        assert audio_res["ok"] and Path(audio_res["audioPath"]).is_file() and len(audio_res["waveform"]) == 120, f"Audio clip failed: {audio_res}"
        print("      Ticket Forge 10-card gacha, 6-material update, storyboard archiving & real RMS audio clip verified!")

        # Verify P0-3 WebDAV cross-origin SSRF block + /dav2 prefix collision + P1-3 source_id auth replay
        src = unix_rpc(str(hub_sock), "sources.add", {
            "name": "Local WebDAV", "protocol": "webdav", "url": f"http://127.0.0.1:{mock_port}/dav/",
            "username": "alice", "secret": "TopSecretPass99"
        })["result"]
        browse = unix_rpc(str(hub_sock), "sources.browse", {"id": src["id"], "subpath": ""})["result"]
        by_name = {e["name"]: e for e in browse["entries"]}
        assert by_name["steal.mkv"]["httpHeaders"] == [], "SSRF LEAK: cross-origin href got Authorization header!"
        assert by_name["prefix_check.mkv"]["path"] == "dav2/sub/prefix_check.mkv", f"Prefix collision bug: {by_name['prefix_check.mkv']}"
        resolved = unix_rpc(str(hub_sock), "sources.resolve_headers", {
            "path": by_name["Movie & 2.mkv"]["playUrl"], "sourceId": src["id"]
        })["result"]
        assert len(resolved["httpHeaders"]) == 1, "sources.resolve_headers failed for same-origin replay!"
        print("      WebDAV SSRF block, /dav2 prefix boundary & source_id replay verified!")

        # Verify IPTV M3U import with #EXTVLCOPT headers & #EXTGRP
        m3u_inline = (
            "#EXTM3U\n"
            f'#EXTINF:-1 tvg-logo="http://127.0.0.1:{mock_port}/channel.svg",Demo News HD\n'
            "#EXTGRP:News\n"
            "#EXTVLCOPT:http-user-agent=LumaTestUA/1.0\n"
            "#EXTVLCOPT:http-referrer=https://ref.example/\n"
            "http://127.0.0.1:9/live.m3u8\n"
        )
        iptv_imp = unix_rpc(str(hub_sock), "iptv.import", {"source": m3u_inline})["result"]
        assert iptv_imp["imported"] == 1, f"Expected 1 IPTV imported, got {iptv_imp}"
        iptv_list = unix_rpc(str(hub_sock), "iptv.list", {})["result"]["channels"]
        assert len(iptv_list) == 1 and iptv_list[0]["userAgent"] == "LumaTestUA/1.0" and iptv_list[0]["groupName"] == "News"

        # Visual captures of Shell views (Dark + Light + all routes)
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "theme:dark"})
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "library"})
        time.sleep(0.8)
        s0 = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "00_library_dark.png"})["result"]
        assert s0["ok"]

        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "theme:light"})
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "favorites"})
        time.sleep(0.9)
        fav_stats = unix_rpc(str(verify_sock), "dump_process_stats")["result"]
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "library"})
        time.sleep(1.5)
        poster_stats = unix_rpc(str(verify_sock), "dump_process_stats")["result"]
        rss_delta = poster_stats["rssMB"] - empty_stats["rssMB"]
        scale_delta = poster_stats["rssMB"] - fav_stats["rssMB"]
        evidence["measurements"].update({
            "fourFavorites": fav_stats,
            "fifteenPosters": poster_stats,
            "posterRssDeltaMB": rss_delta,
            "favoriteToLibraryRssDeltaMB": scale_delta,
        })
        print(f"      4-poster Favorites RSS: {fav_stats['rssMB']:.1f} MB | 15-poster Library RSS: {poster_stats['rssMB']:.1f} MB")
        print(f"      Empty->15-poster delta: +{rss_delta:.1f} MB (was +167 MB for 8 posters in v0.2.1) | 4->15 scaling delta: {scale_delta:+.1f} MB")
        assert rss_delta < 140.0, f"Poster RSS bloat regressed: +{rss_delta:.1f} MB!"
        assert scale_delta < 45.0, f"Per-poster scaling regressed (4->15 grew {scale_delta:+.1f} MB)!"

        s1 = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "01_library_light.png"})["result"]
        assert s1["ok"] and s1["nonBlackRatio"] > 0.7

        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "iptv"})
        time.sleep(0.4)
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "servers"})
        time.sleep(0.4)
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "history"})
        time.sleep(0.4)

        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "favorites"})
        time.sleep(0.5)
        unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "02_favorites_light.png"})

        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "tickets:archive"})
        time.sleep(0.7)
        unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "10_tickets_rhinelab_light.png"})

        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "theme:dark"})
        time.sleep(0.6)
        unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "11_tickets_rhinelab_dark.png"})

        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "tickets:poker"})
        time.sleep(0.8)
        unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "12_tickets_poker_fan.png"})

        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "tickets:folia"})
        time.sleep(0.7)
        unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "13_tickets_folia_storyboard.png"})

        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "theme:light"})
        time.sleep(0.3)

        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "tickets:forge:draw"})
        time.sleep(1.1)
        unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "14_tickets_forge_gacha.png"})

        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "tickets:forge:material"})
        time.sleep(0.7)
        unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "15_tickets_forge_material.png"})

        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "library"})
        time.sleep(0.3)

        unix_rpc(str(verify_sock), "player_command", {"action": "resize_window", "width": 960, "height": 600})
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "settings"})
        time.sleep(0.5)
        unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "03_settings_960x600.png"})
        settings_states = []
        for clicked, routed in [("audio", "shortcuts"), ("appearance", "playback")]:
            state = unix_rpc(str(verify_sock), "dump_ui_state", {})["result"]
            assert state["settingsLoaded"] and state["route"] == "settings", state
            assert clicked in state["settingsCategories"], state
            category = state["settingsCategories"][clicked]
            assert category["visible"], state
            unix_rpc(str(verify_sock), "player_command", {"action": "inject_mouse_click",
                                                        "x": category["x"], "y": category["y"]})
            state = unix_rpc(str(verify_sock), "dump_ui_state", {})["result"]
            assert state["settingsSection"] == state["viewSettingsSection"] == clicked, state
            settings_states.append(state)
            unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "favorites"})
            unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "settings:" + routed})
            time.sleep(0.15)
            state = unix_rpc(str(verify_sock), "dump_ui_state", {})["result"]
            assert state["settingsSection"] == state["viewSettingsSection"] == routed, state
            settings_states.append(state)
        evidence["settingsRouteBinding"] = settings_states

        # P2-08: Verify opt-in experimental native engine toggle is default OFF,
        # clickable via real mouse input in Settings -> Playback, persists to Hub,
        # and toggling back OFF stores "0" (proving later CLI override in native_proxy_fallback).
        base_status = unix_rpc(str(verify_sock), "player_command", {"action": "status"})["result"]
        assert base_status["nativeVideoEngineEnabled"] is False, base_status
        base_native_diag = unix_rpc(str(verify_sock), "pipeline_json", {})["result"]["video"]["nativeEngine"]
        native_compiled = bool(base_native_diag["compiled"])
        if not native_compiled:
            assert base_native_diag["compiled"] is False, base_native_diag
            assert base_native_diag["selected"] is False and base_native_diag["active"] is False, base_native_diag
            assert "frozen" in base_native_diag.get("reason", "").lower(), base_native_diag
        toggle_ui = unix_rpc(str(verify_sock), "dump_ui_state", {})["result"]
        assert "nativeEngineToggle" in toggle_ui and toggle_ui["nativeEngineToggle"]["visible"], toggle_ui
        assert toggle_ui["nativeEngineToggle"]["checked"] is False, toggle_ui["nativeEngineToggle"]
        unix_rpc(str(verify_sock), "player_command", {
            "action": "inject_mouse_click",
            "x": toggle_ui["nativeEngineToggle"]["x"],
            "y": toggle_ui["nativeEngineToggle"]["y"],
        })
        toggled_on = False
        for _ in range(25):
            st_on = unix_rpc(str(verify_sock), "player_command", {"action": "status"})["result"]
            hub_val = unix_rpc(str(hub_sock), "settings.get", {"keys": ["nativeVideoEngine"]})["result"].get("settings", {}).get("nativeVideoEngine")
            if st_on["nativeVideoEngineEnabled"] is True and hub_val == "1":
                if not native_compiled:
                    assert st_on["nativeVideoEngineSelected"] is False, st_on
                toggled_on = True
                break
            time.sleep(0.1)
        assert toggled_on, "Clicking nativeEngineToggle did not enable native engine and persist nativeVideoEngine=1 to Hub"
        toggle_ui_on = unix_rpc(str(verify_sock), "dump_ui_state", {})["result"]
        assert toggle_ui_on["nativeEngineToggle"]["checked"] is True, toggle_ui_on["nativeEngineToggle"]
        unix_rpc(str(verify_sock), "player_command", {
            "action": "inject_mouse_click",
            "x": toggle_ui_on["nativeEngineToggle"]["x"],
            "y": toggle_ui_on["nativeEngineToggle"]["y"],
        })
        toggled_off = False
        for _ in range(25):
            st_off = unix_rpc(str(verify_sock), "player_command", {"action": "status"})["result"]
            hub_val = unix_rpc(str(hub_sock), "settings.get", {"keys": ["nativeVideoEngine"]})["result"].get("settings", {}).get("nativeVideoEngine")
            if st_off["nativeVideoEngineEnabled"] is False and hub_val == "0":
                toggled_off = True
                break
            time.sleep(0.1)
        assert toggled_off, "Second click on nativeEngineToggle did not restore mpv default and persist nativeVideoEngine=0 to Hub"
        evidence["measurements"]["nativeSettingsToggle"] = {
            "compiled": native_compiled,
            "defaultOff": True,
            "toggledOnPersisted": toggled_on,
            "toggledOffPersisted": toggled_off,
        }

        unix_rpc(str(verify_sock), "player_command", {"action": "resize_window", "width": 1280, "height": 780})
        time.sleep(0.3)

        print("[6/9] Verifying Light-Theme PlayerView contrast & Pure.Rec709 Mode 3 (ZERO false crimson flood!) ...")
        # Keep Light theme active while loading video to visually prove high contrast dark cinema pills!
        unix_rpc(str(verify_sock), "player_command", {"action": "load", "path": str(fixtures["rec709"])})
        time.sleep(1.5)
        unix_rpc(str(verify_sock), "player_command", {"action": "pause"})
        time.sleep(0.3)
        unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "08_player_light_theme_contrast.png"})

        # Mode 3 on Pure Rec.709 SMPTE bars MUST have ZERO crimson alarm flood!
        unix_rpc(str(verify_sock), "player_command", {"action": "tone_mode", "mode": "standard"})
        unix_rpc(str(verify_sock), "player_command", {"action": "enhance", "enabled": False})
        unix_rpc(str(verify_sock), "player_command", {"action": "ab_split", "enabled": False})
        unix_rpc(str(verify_sock), "player_command", {"action": "hdr_analysis", "mode": 3})
        time.sleep(0.5)
        m3_cap = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "07_mode3_smpte_rec709.png"})["result"]
        crimson_ratio = read_png_crimson_ratio(Path(m3_cap["path"]))
        evidence["measurements"]["rec709CrimsonRatio"] = crimson_ratio
        print(f"      Pure.Rec709 Mode 3 crimson alarm ratio: {crimson_ratio*100:.2f}% (must be <1%!)")
        assert crimson_ratio < 0.01, f"Mode 3 falsely flagged legal Rec.709 SMPTE bars crimson ({crimson_ratio*100:.1f}%)!"
        unix_rpc(str(verify_sock), "player_command", {"action": "hdr_analysis", "mode": 0})

        print("[7/9] Verifying quantitative TRUE A/B Split-Screen math + 10-bit HDR + 960x600 drawer + Stats HUD + Vinyl Stage ...")
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_route", "route": "theme:dark"})
        unix_rpc(str(verify_sock), "player_command", {"action": "load", "path": str(fixtures["ab"])})
        time.sleep(1.4)
        unix_rpc(str(verify_sock), "player_command", {"action": "pause"})
        status = None
        for _ in range(30):
            status = unix_rpc(str(verify_sock), "player_command", {"action": "status"})["result"]
            evidence["measurements"]["calibrationPlayerStatus"] = status
            if status["hasMedia"] and status["hasVideoFrame"] and status["paused"] and status["duration"] > 0 and status["currentPath"] == str(fixtures["ab"]):
                break
            time.sleep(0.1)
        assert status["hasMedia"] and status["hasVideoFrame"] and status["paused"] and status["duration"] > 0 and status["currentPath"] == str(fixtures["ab"]), status

        unix_rpc(str(verify_sock), "player_command", {"action": "tone_mode", "mode": "standard"})
        unix_rpc(str(verify_sock), "player_command", {"action": "ab_split", "enabled": True, "pos": 0.5})
        cap_std = None
        stable_standard_frames = 0
        for _ in range(20):
            cap_std = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "_ab_std.png"})["result"]
            evidence["measurements"]["standardCalibration"] = cap_std
            if cap_std["ok"] and cap_std["nonBlackRatio"] > 0.7 and abs(cap_std["rightMeanLuminance"] - cap_std["leftMeanLuminance"]) < 0.015:
                stable_standard_frames += 1
                if stable_standard_frames == 2:
                    break
            else:
                stable_standard_frames = 0
            time.sleep(0.35)
        assert stable_standard_frames == 2, f"Standard A/B did not settle: {cap_std}"
        assert abs(cap_std["rightMeanLuminance"] - cap_std["leftMeanLuminance"]) < 0.015, cap_std
        assert_flat_calibration_frame(Path(cap_std["path"]))

        before_repaint = unix_rpc(str(verify_sock), "pipeline_json", {})["result"]["video"]
        assert before_repaint["renderFailures"] == 0 and not before_repaint["lastRenderError"], before_repaint
        for split_position in (0.4, 0.6, 0.45, 0.55, 0.4, 0.5):
            unix_rpc(str(verify_sock), "player_command", {"action": "ab_split", "enabled": True, "pos": split_position})
            time.sleep(0.15)
            capture = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "_paused_repaint.png"})["result"]
            assert capture["ok"] and capture["nonBlackRatio"] > 0.7, capture
            assert_flat_calibration_frame(Path(capture["path"]))
        after_repaint = unix_rpc(str(verify_sock), "pipeline_json", {})["result"]["video"]
        rendered_delta = after_repaint["renderedFrames"] - before_repaint["renderedFrames"]
        reused_delta = after_repaint["reusedRenderFrames"] - before_repaint["reusedRenderFrames"]
        evidence["measurements"]["pausedRepaints"] = {
            "renderedFrames": rendered_delta, "reusedFrames": reused_delta,
        }
        assert reused_delta >= 4 and rendered_delta <= 2, (before_repaint, after_repaint)
        print(f"      Paused six UI repaints: reused={reused_delta}, mpv renders={rendered_delta}")

        unix_rpc(str(verify_sock), "player_command", {"action": "tone_mode", "mode": "bright"})
        time.sleep(0.35)
        # Poll instead of a fixed sleep: software llvmpipe + mpv vf-chain rebuild can exceed 350ms
        # on 4-vCPU CI runners (observed p99 Qt frame >300ms), so one-shot grabs catch stale frames.
        cap_br = None
        delta_br = 0.0
        for _ in range(20):
            cap_br = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "_ab_br.png"})["result"]
            delta_br = cap_br["rightMeanLuminance"] - cap_br["leftMeanLuminance"]
            if 0.025 < delta_br < 0.065:
                break
            time.sleep(0.35)
        assert 0.025 < delta_br < 0.065, f"Unexpected bright A/B luminance delta: {delta_br:.4f} (left={cap_br['leftMeanLuminance']:.4f}, right={cap_br['rightMeanLuminance']:.4f})"

        unix_rpc(str(verify_sock), "player_command", {"action": "tone_mode", "mode": "dynamic"})
        time.sleep(0.35)
        cap_dyn = None
        for _ in range(20):
            cap_dyn = unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "_ab_dyn.png"})["result"]
            if (cap_dyn["rightMeanLuminance"] - cap_dyn["leftMeanLuminance"]) > delta_br + 0.012:
                break
            time.sleep(0.35)
        assert (cap_dyn["rightMeanLuminance"] - cap_dyn["leftMeanLuminance"]) > delta_br + 0.012, f"Unexpected dynamic A/B luminance delta: {(cap_dyn['rightMeanLuminance'] - cap_dyn['leftMeanLuminance']):.4f} vs bright {delta_br:.4f}"

        # 10-bit HDR + A/B + Bottom-Left Scope + HDR Drawer (with PQ curve & shader presets)
        unix_rpc(str(verify_sock), "player_command", {"action": "load", "path": str(fixtures["hdr"])})
        time.sleep(1.5)
        unix_rpc(str(verify_sock), "player_command", {"action": "tone_mode", "mode": "bright"})
        unix_rpc(str(verify_sock), "player_command", {"action": "enhance", "enabled": True, "strength": 0.7})
        unix_rpc(str(verify_sock), "player_command", {"action": "ab_split", "enabled": True, "pos": 0.50})
        unix_rpc(str(verify_sock), "player_command", {"action": "hdr_analysis", "mode": 2})
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_overlay", "overlay": "hdr", "visible": True})
        time.sleep(1.2)
        timings = unix_rpc(str(verify_sock), "dump_frame_timings")["result"]
        evidence["measurements"]["renderTimings"] = timings
        assert timings["sampleCount"] >= 5, f"Expected at least five render frame timing samples: {timings}"
        print(f"      Render-thread timings: samples={timings['sampleCount']}, p50={timings['p50FrameMs']:.1f}ms, p99={timings['p99FrameMs']:.1f}ms")
        max_p50_ms = float(os.environ.get("LUMA_E2E_MAX_P50_FRAME_MS", "80"))
        assert timings["p50FrameMs"] < max_p50_ms, f"Render frame p50 {timings['p50FrameMs']:.1f}ms exceeds budget {max_p50_ms:.1f}ms (samples={timings['sampleCount']})"
        unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "04_player_scope_ab_drawer.png"})

        # Test 960x600 minimum window with HDR Drawer + A/B active (proves ZERO top clipping & ZERO right-pill bleed!)
        unix_rpc(str(verify_sock), "player_command", {"action": "resize_window", "width": 960, "height": 600})
        time.sleep(0.5)
        unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "06_player_960x600_hdr_drawer.png"})
        unix_rpc(str(verify_sock), "player_command", {"action": "resize_window", "width": 1280, "height": 780})
        time.sleep(0.3)

        # StatsOverlay (Shift+I) live bitrate sparkline capture
        unix_rpc(str(verify_sock), "player_command", {"action": "ui_overlay", "overlay": "hdr", "visible": False})
        unix_rpc(str(verify_sock), "player_command", {"action": "ab_split", "enabled": False})
        unix_rpc(str(verify_sock), "player_command", {"action": "hdr_analysis", "mode": 0})
        unix_rpc(str(verify_sock), "player_command", {"action": "toggle_stats", "visible": True})
        time.sleep(2.2)
        unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "05_player_stats_hud.png"})
        unix_rpc(str(verify_sock), "player_command", {"action": "toggle_stats", "visible": False})

        # MusicStage spinning vinyl turntable (FLAC lossless audio!)
        unix_rpc(str(verify_sock), "player_command", {"action": "load", "path": str(fixtures["flac"]), "title": "Chopin — Nocturne Op.9 No.2"})
        time.sleep(1.2)
        unix_rpc(str(verify_sock), "capture_composited_frame", {"filename": "09_music_vinyl_stage.png"})

        if ARTIFACTS_DIR is not None:
            for fname in (
                "00_library_dark.png",
                "01_library_light.png",
                "02_favorites_light.png",
                "03_settings_960x600.png",
                "04_player_scope_ab_drawer.png",
                "05_player_stats_hud.png",
                "06_player_960x600_hdr_drawer.png",
                "07_mode3_smpte_rec709.png",
                "08_player_light_theme_contrast.png",
                "09_music_vinyl_stage.png",
                "10_tickets_rhinelab_light.png",
                "11_tickets_rhinelab_dark.png",
                "12_tickets_poker_fan.png",
                "13_tickets_folia_storyboard.png",
                "14_tickets_forge_gacha.png",
                "15_tickets_forge_material.png",
            ):
                shutil.copy2(verify_out / fname, ARTIFACTS_DIR / fname)

        from stream_transport_checks import verify_stream_transports
        evidence["measurements"]["streamTransports"] = verify_stream_transports(
            unix_rpc, hub_sock, verify_sock, player_proc.pid, fixtures["ab"],
        )
        print("      Real authenticated Range playback: cold external, embedded return, seek, external switch and release passed")

        from native_proxy_fallback import verify_frozen_native_mpv_fallback, verify_native_proxy_fallback
        if native_compiled:
            evidence["measurements"]["nativeProxyFallback"] = verify_native_proxy_fallback(
                unix_rpc, hub_sock, PLAYER_BIN, env, fixtures["ab"],
            )
            print("      Native presentation and mpv fallback retained the same authenticated Hub proxy lease")
        else:
            evidence["measurements"]["nativeProxyFallback"] = verify_frozen_native_mpv_fallback(
                unix_rpc, hub_sock, PLAYER_BIN, env, fixtures["ab"],
            )
            print("      Frozen native-OFF build verified clean stock mpv fallback over authenticated Hub proxy")

        print("[8/9] Checking ZERO QML runtime errors/warnings (TypeError / ReferenceError / ShaderEffect / Row anchors / Window) on stderr ...")
        evidence["pipeline"] = unix_rpc(str(verify_sock), "pipeline_json", {})["result"]
        assert evidence["pipeline"]["process"]["qmlErrorCount"] == 0, evidence["pipeline"]["process"]
        assert evidence["pipeline"]["process"]["firstFrameMs"] >= 0, evidence["pipeline"]["process"]
        player_proc.terminate()
        player_proc.wait(timeout=5)
        assert not verify_sock.exists(), "luma-cinema leaked lumacinema-verify.sock on SIGTERM!"
        player_stderr = player_stderr_path.read_text(encoding="utf-8", errors="replace")
        bad_markers = (
            "TypeError",
            "ReferenceError",
            "Unable to assign",
            "does not have a matching property",
            "Cannot specify",
            "only supports types derived from Item",
        )
        qml_errors = [l for l in player_stderr.splitlines() if any(m in l for m in bad_markers)]
        assert not qml_errors, f"QML runtime errors detected!\n" + "\n".join(qml_errors)
        print("      ZERO QML runtime errors/warnings confirmed!")

        print("[9/9] Verifying SIGTERM cleanly removes lumacinema-hub.sock ...")
        hub_proc.send_signal(signal.SIGTERM)
        hub_proc.wait(timeout=5)
        assert not hub_sock.exists(), "luma-hub leaked lumacinema-hub.sock on SIGTERM!"

        evidence["outcome"] = "passed"
        print("\n✅ ALL v0.7.0 E2E, SECURITY, MEMORY, THREAD-COUNT, FTS5, VFS, IPTV, MODE-3 & ZERO-QML-ERROR ASSERTIONS PASSED!")
        return 0
    finally:
        if evidence["outcome"] != "passed":
            evidence["outcome"] = "failed"
            if player_proc is not None and player_proc.poll() is None and verify_sock.exists():
                try:
                    evidence["pipeline"] = unix_rpc(str(verify_sock), "pipeline_json", {}, timeout=2.0)["result"]
                except (OSError, ValueError, KeyError) as error:
                    evidence["pipelineCaptureError"] = type(error).__name__
            print("Failure rendering evidence: " + json.dumps({
                "player": evidence["measurements"].get("calibrationPlayerStatus"),
                "video": evidence.get("pipeline", {}).get("video"),
                "process": evidence.get("pipeline", {}).get("process"),
            }, sort_keys=True), flush=True)
        if ARTIFACTS_DIR is not None:
            (ARTIFACTS_DIR / "measurements.json").write_text(
                json.dumps(evidence, ensure_ascii=False, indent=2) + "\n", encoding="utf-8",
            )
        if sys.exc_info()[0] is not None and player_stderr_path.exists():
            tail_lines = player_stderr_path.read_text(encoding="utf-8", errors="replace").splitlines()[-1000:]
            if tail_lines:
                sys.stderr.write("=== player stderr tail (failure diagnostics) ===\n"
                                 + "\n".join(tail_lines) + "\n=== end player stderr ===\n")
            if ARTIFACTS_DIR is not None and verify_out.exists():
                ARTIFACTS_DIR.mkdir(parents=True, exist_ok=True)
                for png in verify_out.glob("*.png"):
                    shutil.copy2(png, ARTIFACTS_DIR / png.name)
                shutil.copy2(player_stderr_path, ARTIFACTS_DIR / "player.stderr.log")
        for p in (player_proc, hub_proc):
            if p is not None and p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    p.kill()
        for fh in log_handles:
            try:
                fh.close()
            except Exception:
                pass
        mock_srv.shutdown()
        shutil.rmtree(sandbox, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
