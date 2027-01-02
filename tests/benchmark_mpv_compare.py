#!/usr/bin/env python3
"""Reproducible stdlib-only LumaCinema vs stock mpv comparison benchmark runner.

Generates deterministic synthetic FFmpeg media fixtures (SDR + HDR10 + AV1) by
default via `tests/fixtures.py`, or accepts an optional `--media-dir` for local
hardware benchmarking while stripping raw host paths from all JSON and Markdown
artifacts.

Launches:
  - `LumaCinema` via `--new-instance --enable-verify --verify-sock <sock>`
  - Stock `mpv --no-config --no-audio --input-ipc-server=<sock>`
under matched window dimensions and steady-state durations, collecting:
  - Cold-start IPC latency and first-frame latency
  - Peak RSS and PSS from `/proc/<pid>/smaps_rollup`
  - Process CPU usage from `/proc/<pid>/stat`
  - Optional Linux RAPL CPU package power (`/sys/class/powercap/intel-rapl*`)
  - Optional NVIDIA GPU power & utilization (`nvidia-smi`)
  - Measured FPS, dropped frames, frame p50/p99 (when available), and active decode

Produces a schema-v1 JSON document (`harness: "mpv_comparison"`, `template: false`)
validated by `tests/benchmark_utils.py`, and renders English Markdown tables
matching the JSON baseline.
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from typing import Any


TESTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TESTS_DIR.parent
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

import benchmark_utils as bu  # noqa: E402
import fixtures as luma_fixtures  # noqa: E402

MEDIA_EXTENSIONS = {".mkv", ".mp4", ".mov", ".webm", ".ts", ".m2ts"}
SYNTHETIC_BENCHMARK_CLIPS = (
    "h264_sdr_720p30.mkv",
    "hevc_hdr10_10bit.mkv",
    "av1_10bit_360p.mkv",
)
SOFTWARE_DECODE_MARKERS = ("software", "no", "none", "cpu", "sw")
CLK_TCK = os.sysconf("SC_CLK_TCK") if hasattr(os, "sysconf") else 100


def sanitize_clip_label(path_or_name: Path | str) -> str:
    """Return a sanitized clip filename/label with directory paths and table-breaking chars stripped."""
    raw = str(path_or_name).replace("\\", "/")
    name = Path(raw).name.strip()
    name = re.sub(r"[\r\n\t|]+", "_", name)
    name = bu.redact_home_paths(name)
    return name or "unnamed_clip"


def sanitize_document(obj: Any) -> Any:
    """Recursively redact personal /home/<user>/ paths from any JSON-serializable structure."""
    if isinstance(obj, str):
        return bu.redact_home_paths(obj)
    if isinstance(obj, dict):
        return {k: sanitize_document(v) for k, v in obj.items()}
    if isinstance(obj, list):
        return [sanitize_document(item) for item in obj]
    return obj


def is_software_decode_label(active_decode: str | None) -> bool:
    if not active_decode:
        return True
    norm = active_decode.strip().lower()
    return norm in SOFTWARE_DECODE_MARKERS or "software" in norm


def detect_mpv_version(mpv_bin: str) -> str:
    try:
        out = subprocess.check_output([mpv_bin, "--version"], text=True, timeout=5)
        first = out.splitlines()[0].strip() if out else ""
        return first or "unknown"
    except Exception:
        return "unavailable"


def detect_luma_version(luma_bin: str) -> str:
    try:
        env = {**os.environ, "QT_QPA_PLATFORM": "offscreen"}
        out = subprocess.check_output([luma_bin, "--version"], env=env, text=True, timeout=5)
        first = out.splitlines()[0].strip() if out else ""
        return first or "unknown"
    except Exception:
        return "unknown"


def detect_vapoursynth_status() -> str:
    """Report VapourSynth availability gracefully without failing when absent."""
    if shutil.which("vspipe"):
        return "available"
    try:
        import importlib.util

        if importlib.util.find_spec("vapoursynth") is not None:
            return "available"
    except Exception:
        pass
    return "unavailable"


def read_nvidia_smi_sample() -> dict[str, Any]:
    """Query optional NVIDIA GPU power (W) and utilization (%) via nvidia-smi."""
    smi = shutil.which("nvidia-smi")
    if not smi:
        return {
            "status": "unavailable",
            "power_watts": None,
            "util_percent": None,
            "reason": "nvidia-smi not found",
        }
    try:
        out = subprocess.check_output(
            [
                smi,
                "--query-gpu=power.draw,utilization.gpu",
                "--format=csv,noheader,nounits",
            ],
            text=True,
            timeout=3,
            stderr=subprocess.DEVNULL,
        )
        first_line = next((ln.strip() for ln in out.splitlines() if ln.strip()), "")
        parts = [p.strip() for p in first_line.split(",")]
        if len(parts) < 2:
            raise ValueError(f"unexpected nvidia-smi output: {first_line!r}")
        power_w = float(parts[0])
        util_pct = float(parts[1])
        return {
            "status": "ok",
            "power_watts": round(power_w, 2),
            "util_percent": round(util_pct, 1),
            "reason": None,
        }
    except Exception as exc:
        return {
            "status": "unavailable",
            "power_watts": None,
            "util_percent": None,
            "reason": str(exc),
        }


def read_proc_cpu_seconds(pid: int) -> float | None:
    """Read cumulative user + system CPU seconds for a Linux process from /proc/<pid>/stat."""
    try:
        raw = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8", errors="replace")
        fields = raw.rsplit(")", 1)[1].split()
        utime = int(fields[11])
        stime = int(fields[12])
        return (utime + stime) / float(CLK_TCK)
    except (OSError, IndexError, ValueError):
        return None


def discover_media_files(media_dir: Path | None, fixtures_dir: Path) -> tuple[str, list[Path]]:
    """Return (source_kind, media_paths) from user --media-dir or deterministic synthetic fixtures."""
    if media_dir is not None:
        if not media_dir.is_dir():
            raise FileNotFoundError(f"--media-dir does not exist or is not a directory: {bu.redact_home_paths(str(media_dir))}")
        found = sorted(
            p for p in media_dir.iterdir()
            if p.is_file() and p.suffix.lower() in MEDIA_EXTENSIONS
        )
        if not found:
            raise ValueError(f"No media files ({', '.join(sorted(MEDIA_EXTENSIONS))}) found in --media-dir")
        return "user_media_dir", found

    manifest = luma_fixtures.generate_all(fixtures_dir)
    clips: list[Path] = []
    for name in SYNTHETIC_BENCHMARK_CLIPS:
        candidate = fixtures_dir / name
        if candidate.is_file():
            clips.append(candidate)
    if not clips:
        raise RuntimeError(f"Fixture generation succeeded ({manifest.get('generatorVersion')}) but produced no video clips")
    return "synthetic_fixtures", clips


def wait_for_socket(sock_path: Path, proc: subprocess.Popen[Any], timeout: float = 15.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"process exited early with code {proc.returncode}")
        if sock_path.exists():
            return
        time.sleep(0.02)
    raise TimeoutError(f"timed out waiting for IPC socket {sock_path.name}")


def mpv_ipc_request(sock_path: Path, command: list[Any], *, timeout: float = 3.0) -> Any:
    """Send a single newline-delimited JSON IPC command to stock mpv and return its data."""
    req_id = int(time.monotonic_ns() & 0x7FFFFFFF)
    payload = (json.dumps({"command": command, "request_id": req_id}) + "\n").encode("utf-8")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.settimeout(timeout)
        client.connect(str(sock_path))
        client.sendall(payload)
        buf = b""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            chunk = client.recv(4096)
            if not chunk:
                break
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                if not line.strip():
                    continue
                msg = json.loads(line.decode("utf-8", errors="replace"))
                if msg.get("request_id") == req_id:
                    if msg.get("error") == "success":
                        return msg.get("data")
                    return None
    return None


def luma_verify_rpc(
    sock_path: Path,
    method: str,
    params: dict[str, Any] | None = None,
    *,
    timeout: float = 15.0,
) -> dict[str, Any]:
    """Send a JSON-RPC 2.0 request to LumaCinema's --enable-verify Unix socket."""
    req_id = int(time.monotonic_ns() & 0x7FFFFFFF)
    payload = (
        json.dumps(
            {"jsonrpc": "2.0", "id": req_id, "method": method, "params": params or {}},
            ensure_ascii=False,
        )
        + "\n"
    ).encode("utf-8")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.settimeout(timeout)
        client.connect(str(sock_path))
        client.sendall(payload)
        buf = b""
        while b"\n" not in buf:
            chunk = client.recv(65536)
            if not chunk:
                break
            buf += chunk
        line = buf.split(b"\n", 1)[0]
        if not line:
            return {}
        resp = json.loads(line.decode("utf-8", errors="replace"))
        if resp.get("error"):
            raise RuntimeError(str(resp["error"]))
        result = resp.get("result")
        return result if isinstance(result, dict) else {}


def sample_steady_state(
    proc: subprocess.Popen[Any],
    duration_sec: float,
    *,
    sample_gpu: bool,
) -> dict[str, Any]:
    """Sample process RSS/PSS, CPU %, RAPL watts, and optional GPU watts over duration_sec."""
    rapl_start = bu.read_rapl_snapshot()
    cpu_start = read_proc_cpu_seconds(proc.pid)
    t_start = time.monotonic()

    peak_rss: float | None = None
    peak_pss: float | None = None
    gpu_powers: list[float] = []
    gpu_utils: list[float] = []

    deadline = t_start + duration_sec
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            break
        mem = bu.read_proc_smaps_rollup(proc.pid)
        if mem.get("rss_mb") is not None:
            peak_rss = mem["rss_mb"] if peak_rss is None else max(peak_rss, mem["rss_mb"])
        if mem.get("pss_mb") is not None:
            peak_pss = mem["pss_mb"] if peak_pss is None else max(peak_pss, mem["pss_mb"])
        if sample_gpu:
            gpu = read_nvidia_smi_sample()
            if gpu["status"] == "ok":
                if gpu["power_watts"] is not None:
                    gpu_powers.append(gpu["power_watts"])
                if gpu["util_percent"] is not None:
                    gpu_utils.append(gpu["util_percent"])
        time.sleep(0.2)

    elapsed = max(0.001, time.monotonic() - t_start)
    cpu_end = read_proc_cpu_seconds(proc.pid)
    rapl_end = bu.read_rapl_snapshot()
    rapl_delta = bu.compute_rapl_delta(rapl_start, rapl_end, elapsed)

    cpu_pct: float | None = None
    if cpu_start is not None and cpu_end is not None and cpu_end >= cpu_start:
        cpu_pct = round(((cpu_end - cpu_start) / elapsed) * 100.0, 2)

    return {
        "rss_peak_mb": peak_rss,
        "pss_peak_mb": peak_pss,
        "cpu_percent": cpu_pct,
        "rapl_avg_watts": rapl_delta.get("avgWatts"),
        "rapl_status": rapl_delta.get("status", "unavailable"),
        "gpu_power_watts": round(sum(gpu_powers) / len(gpu_powers), 2) if gpu_powers else None,
        "gpu_util_percent": round(sum(gpu_utils) / len(gpu_utils), 1) if gpu_utils else None,
        "gpu_telemetry_status": "ok" if gpu_powers else "unavailable",
    }


def run_mpv_case(
    mpv_bin: str,
    media_path: Path,
    *,
    hwdec: str,
    width: int,
    height: int,
    duration_sec: float,
    sample_gpu: bool,
) -> dict[str, Any]:
    """Launch stock mpv --no-config with JSON IPC under matched window dimensions."""
    clip_label = sanitize_clip_label(media_path)
    with tempfile.TemporaryDirectory(prefix="luma_mpv_cmp_") as tmp_s:
        mpv_sock = Path(tmp_s) / "mpv.sock"
        cmd = [
            mpv_bin,
            "--no-config",
            "--no-audio",
            "--no-terminal",
            f"--input-ipc-server={mpv_sock}",
            f"--geometry={width}x{height}",
            f"--autofit={width}x{height}",
            f"--hwdec={hwdec}",
            "--loop-file=inf",
            str(media_path),
        ]
        t0 = time.monotonic()
        proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        cold_start_ms: float | None = None
        first_frame_ms: float | None = None
        measured_fps: float | None = None
        dropped_frames: int | None = None
        active_decode = hwdec
        try:
            wait_for_socket(mpv_sock, proc, timeout=15.0)
            cold_start_ms = round((time.monotonic() - t0) * 1000.0, 2)

            # Wait for first decoded/presented video frame
            ff_deadline = time.monotonic() + 15.0
            while time.monotonic() < ff_deadline:
                if proc.poll() is not None:
                    break
                pt = mpv_ipc_request(mpv_sock, ["get_property", "playback-time"], timeout=1.0)
                if isinstance(pt, (int, float)) and pt >= 0:
                    first_frame_ms = round((time.monotonic() - t0) * 1000.0, 2)
                    break
                time.sleep(0.03)

            drop_before = mpv_ipc_request(mpv_sock, ["get_property", "frame-drop-count"], timeout=1.0) or 0
            dec_drop_before = mpv_ipc_request(mpv_sock, ["get_property", "decoder-frame-drop-count"], timeout=1.0) or 0

            steady = sample_steady_state(proc, duration_sec, sample_gpu=sample_gpu)

            fps_val = mpv_ipc_request(mpv_sock, ["get_property", "estimated-vf-fps"], timeout=1.0)
            if isinstance(fps_val, (int, float)) and fps_val > 0:
                measured_fps = round(float(fps_val), 2)
            drop_after = mpv_ipc_request(mpv_sock, ["get_property", "frame-drop-count"], timeout=1.0)
            dec_drop_after = mpv_ipc_request(mpv_sock, ["get_property", "decoder-frame-drop-count"], timeout=1.0)
            if isinstance(drop_after, int) or isinstance(dec_drop_after, int):
                total_before = int(drop_before or 0) + int(dec_drop_before or 0)
                total_after = int(drop_after or 0) + int(dec_drop_after or 0)
                dropped_frames = max(0, total_after - total_before)
            hwdec_cur = mpv_ipc_request(mpv_sock, ["get_property", "hwdec-current"], timeout=1.0)
            if isinstance(hwdec_cur, str) and hwdec_cur.strip():
                active_decode = "software" if hwdec_cur.strip().lower() in ("no", "none") else hwdec_cur.strip()
            else:
                active_decode = "software"

            try:
                mpv_ipc_request(mpv_sock, ["quit"], timeout=1.0)
            except Exception:
                pass
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.terminate()
                proc.wait(timeout=5)
        except Exception:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
            steady = {
                "rss_peak_mb": None,
                "pss_peak_mb": None,
                "cpu_percent": None,
                "rapl_avg_watts": None,
                "rapl_status": "unavailable",
                "gpu_power_watts": None,
                "gpu_util_percent": None,
                "gpu_telemetry_status": "unavailable",
            }
            active_decode = "software"

        return {
            "clip": clip_label,
            "player": "mpv",
            "mode": hwdec,
            "cold_start_ms": cold_start_ms,
            "first_frame_ms": first_frame_ms,
            "rss_peak_mb": steady["rss_peak_mb"],
            "pss_peak_mb": steady["pss_peak_mb"],
            "cpu_percent": steady["cpu_percent"],
            "rapl_avg_watts": steady["rapl_avg_watts"],
            "rapl_status": steady["rapl_status"],
            "gpu_power_watts": steady["gpu_power_watts"],
            "gpu_util_percent": steady["gpu_util_percent"],
            "gpu_telemetry_status": steady["gpu_telemetry_status"],
            "measured_fps": measured_fps,
            "dropped_frames": dropped_frames,
            "p50_frame_ms": None,
            "p99_frame_ms": None,
            "active_decode": active_decode,
            "is_software_decode": is_software_decode_label(active_decode),
            "exit_code": proc.returncode,
        }


def run_luma_case(
    luma_bin: str,
    media_path: Path,
    *,
    width: int,
    height: int,
    duration_sec: float,
    sample_gpu: bool,
    extra_args: list[str] | None = None,
) -> tuple[dict[str, Any], dict[str, Any]]:
    """Launch LumaCinema via --enable-verify under matched window dimensions and collect telemetry."""
    clip_label = sanitize_clip_label(media_path)
    pipeline_gpu: dict[str, Any] = {}
    with tempfile.TemporaryDirectory(prefix="luma_cmp_sandbox_") as tmp_s:
        sandbox = Path(tmp_s)
        data_dir = sandbox / "data"
        run_dir = sandbox / "run"
        cfg_dir = sandbox / "config"
        cap_dir = sandbox / "captures"
        for d in (data_dir, run_dir, cfg_dir, cap_dir):
            d.mkdir(mode=0o700)

        real_runtime = Path(os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}"))
        for name in filter(None, (os.environ.get("WAYLAND_DISPLAY"), "pipewire-0", "bus")):
            orig = real_runtime / name
            if orig.exists():
                (run_dir / name).symlink_to(orig)

        verify_sock = run_dir / "lumacinema-verify.sock"
        env = {
            **os.environ,
            "XDG_DATA_HOME": str(data_dir),
            "XDG_RUNTIME_DIR": str(run_dir),
            "XDG_CONFIG_HOME": str(cfg_dir),
            "XDG_CACHE_HOME": str(sandbox / "cache"),
            "LUMA_NO_AUTOSPAWN_HUB": "1",
            "LUMA_ENABLE_VERIFY": "1",
            "LUMA_VERIFY_OUT_DIR": str(cap_dir),
        }
        cmd = [
            luma_bin,
            "--new-instance",
            "--enable-verify",
            "--verify-sock",
            str(verify_sock),
            *(extra_args or []),
        ]
        t0 = time.monotonic()
        proc = subprocess.Popen(cmd, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        cold_start_ms: float | None = None
        first_frame_ms: float | None = None
        measured_fps: float | None = None
        dropped_frames: int | None = None
        p50_ms: float | None = None
        p99_ms: float | None = None
        active_decode = "software"

        try:
            wait_for_socket(verify_sock, proc, timeout=20.0)
            cold_start_ms = round((time.monotonic() - t0) * 1000.0, 2)

            luma_verify_rpc(verify_sock, "player_command", {"action": "resize_window", "width": width, "height": height})
            luma_verify_rpc(verify_sock, "player_command", {"action": "set_volume", "value": 0})
            load_t0 = time.monotonic()
            luma_verify_rpc(verify_sock, "player_command", {"action": "load", "path": str(media_path)})
            luma_verify_rpc(verify_sock, "player_command", {"action": "play"})

            ff_deadline = time.monotonic() + 15.0
            while time.monotonic() < ff_deadline:
                if proc.poll() is not None:
                    break
                timings = luma_verify_rpc(verify_sock, "dump_frame_timings")
                if (timings.get("sampleCount") or 0) > 0:
                    first_frame_ms = round((time.monotonic() - load_t0) * 1000.0, 2)
                    break
                time.sleep(0.05)

            initial_timings = luma_verify_rpc(verify_sock, "dump_frame_timings")
            steady = sample_steady_state(proc, duration_sec, sample_gpu=sample_gpu)
            end_timings = luma_verify_rpc(verify_sock, "dump_frame_timings")

            p50_raw = end_timings.get("p50FrameMs")
            p99_raw = end_timings.get("p99FrameMs")
            if isinstance(p50_raw, (int, float)) and p50_raw > 0:
                p50_ms = round(float(p50_raw), 2)
                measured_fps = round(1000.0 / float(p50_raw), 2)
            if isinstance(p99_raw, (int, float)) and p99_raw > 0:
                p99_ms = round(float(p99_raw), 2)

            d_start = initial_timings.get("droppedFrames")
            d_end = end_timings.get("droppedFrames")
            if isinstance(d_end, int):
                dropped_frames = max(0, d_end - int(d_start or 0))

            pipe = luma_verify_rpc(verify_sock, "pipeline_json")
            if isinstance(pipe, dict):
                video = pipe.get("video") or {}
                hw = video.get("hwdecActive") or video.get("hwdecSelected")
                if isinstance(hw, str) and hw.strip():
                    active_decode = "software" if hw.strip().lower() in ("no", "none") else hw.strip()
                gpu_sec = pipe.get("gpu") or {}
                if isinstance(gpu_sec, dict):
                    pipeline_gpu = gpu_sec
        except Exception:
            steady = {
                "rss_peak_mb": None,
                "pss_peak_mb": None,
                "cpu_percent": None,
                "rapl_avg_watts": None,
                "rapl_status": "unavailable",
                "gpu_power_watts": None,
                "gpu_util_percent": None,
                "gpu_telemetry_status": "unavailable",
            }
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()

        entry = {
            "clip": clip_label,
            "player": "LumaCinema",
            "mode": "embedded",
            "cold_start_ms": cold_start_ms,
            "first_frame_ms": first_frame_ms,
            "rss_peak_mb": steady["rss_peak_mb"],
            "pss_peak_mb": steady["pss_peak_mb"],
            "cpu_percent": steady["cpu_percent"],
            "rapl_avg_watts": steady["rapl_avg_watts"],
            "rapl_status": steady["rapl_status"],
            "gpu_power_watts": steady["gpu_power_watts"],
            "gpu_util_percent": steady["gpu_util_percent"],
            "gpu_telemetry_status": steady["gpu_telemetry_status"],
            "measured_fps": measured_fps,
            "dropped_frames": dropped_frames,
            "p50_frame_ms": p50_ms,
            "p99_frame_ms": p99_ms,
            "active_decode": active_decode,
            "is_software_decode": is_software_decode_label(active_decode),
            "exit_code": proc.returncode,
        }
        return entry, pipeline_gpu


def build_comparison_document(
    *,
    host: dict[str, Any],
    source_kind: str,
    window_size: str,
    duration_sec: float,
    luma_version: str,
    mpv_version: str,
    entries: list[dict[str, Any]],
    telemetry_availability: dict[str, str],
    git_commit: str | None = None,
    idle_baseline: dict[str, Any] | None = None,
    notes: list[str] | None = None,
) -> dict[str, Any]:
    """Assemble and sanitize a schema-v1 mpv_comparison benchmark document."""
    sanitized_entries = [sanitize_document(e) for e in entries]
    any_sw_decode = any(bool(e.get("is_software_decode", True)) for e in sanitized_entries)
    host_copy = dict(host)
    if host_copy.get("software_decode") is None:
        host_copy["software_decode"] = any_sw_decode
    software_labeled = bool(host_copy.get("is_software_rasterizer")) or bool(host_copy.get("software_decode")) or any_sw_decode

    default_notes = [
        "Generated by tests/benchmark_mpv_compare.py (stdlib-only).",
        "CPU package watts are total host RAPL package draw when readable (/sys/class/powercap/intel-rapl*), not isolated process power.",
        "No claims are made for physical HDR scanout, Dolby Vision P7 FEL/RPU, native hardware zero-copy decode, aarch64, or 0.1s cold start.",
    ]
    if software_labeled:
        default_notes.append(
            "Software rasterizer (llvmpipe/lavapipe) or software decode was active in one or more runs; "
            "results are labeled accordingly and cannot certify hardware GPU decode or physical wattage."
        )

    doc: dict[str, Any] = {
        "schema_version": bu.SCHEMA_VERSION,
        "harness": "mpv_comparison",
        "template": False,
        "captured_at": datetime.now(timezone.utc).isoformat(),
        "git_commit": git_commit or bu.detect_git_commit(REPO_ROOT),
        "host": host_copy,
        "metrics": {
            "mpv_comparison": {
                "source_kind": source_kind,
                "window_size": window_size,
                "duration_sec": round(float(duration_sec), 2),
                "luma_version": luma_version,
                "mpv_version": mpv_version,
                "software_labeled": software_labeled,
                "idle_baseline": idle_baseline,
                "telemetry_availability": telemetry_availability,
                "entries": sanitized_entries,
            }
        },
        "thresholds": dict(bu.DEFAULT_THRESHOLDS),
        "notes": notes if notes is not None else default_notes,
    }
    return sanitize_document(doc)


def _fmt_num(val: Any, decimals: int = 2) -> str:
    if val is None:
        return "—"
    if isinstance(val, int) and not isinstance(val, bool):
        return str(val)
    if isinstance(val, float):
        return f"{val:.{decimals}f}"
    return str(val)


def render_markdown_report(doc: dict[str, Any]) -> str:
    """Render an English Markdown summary table and honest boundary notes from a schema-v1 document."""
    safe_doc = sanitize_document(doc)
    host = safe_doc.get("host") or {}
    cmp_data = (safe_doc.get("metrics") or {}).get("mpv_comparison") or {}
    entries = cmp_data.get("entries") or []
    tel = cmp_data.get("telemetry_availability") or {}

    is_sw_rast = bool(host.get("is_software_rasterizer"))
    is_sw_dec = bool(host.get("software_decode")) or any(bool(e.get("is_software_decode")) for e in entries)
    env_labels: list[str] = []
    if is_sw_rast:
        env_labels.append("software rasterizer (`llvmpipe`/CPU)")
    if is_sw_dec:
        env_labels.append("software decode active")
    env_badge = ", ".join(env_labels) if env_labels else "hardware GPU/decode"

    lines = [
        "### Reproducible Benchmark Summary (`tests/benchmark_mpv_compare.py`)",
        "",
        f"- **Captured (UTC)**: `{safe_doc.get('captured_at', 'unknown')}` · **Commit**: `{safe_doc.get('git_commit', 'unknown')}`",
        f"- **Host**: `{host.get('cpu_model', 'unknown')}` · GPU `{host.get('gpu_device', 'unknown')}` · Renderer `{host.get('renderer', 'unknown')}` · `{host.get('os', 'Linux')}` `{host.get('kernel', '')}` (`{host.get('arch', 'x86_64')}` / `{host.get('display_session', 'unknown')}`)",
        f"- **Execution Profile**: `{cmp_data.get('source_kind', 'synthetic_fixtures')}` · Window `{cmp_data.get('window_size', '1280x720')}` · Steady-state `{cmp_data.get('duration_sec', 5.0)}s` · Classification: **{env_badge}**",
        f"- **Players**: `{cmp_data.get('luma_version', 'LumaCinema')}` (`--enable-verify`) vs `{cmp_data.get('mpv_version', 'mpv')}` (`--no-config --no-audio`)",
        f"- **Optional Telemetry**: RAPL `{tel.get('rapl', 'unavailable')}` · GPU Power (`nvidia-smi`) `{tel.get('gpu_power', 'unavailable')}` · VapourSynth `{tel.get('vapoursynth', 'unavailable')}`",
        "",
        "| Workload | Player / Mode | Cold Start → IPC (ms) | First Frame (ms) | Peak RSS / PSS (MiB) | CPU (%) | CPU Pkg (W) | GPU (W) / Util | Measured FPS | Dropped | Frame p50 / p99 (ms) | Active Decode |",
        "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|",
    ]

    for entry in entries:
        player_mode = f"`{entry.get('player', 'unknown')}` (`{entry.get('mode', 'default')}`)"
        rss_pss = f"{_fmt_num(entry.get('rss_peak_mb'), 1)} / {_fmt_num(entry.get('pss_peak_mb'), 1)}"
        gpu_w = entry.get("gpu_power_watts")
        gpu_u = entry.get("gpu_util_percent")
        if gpu_w is not None and gpu_u is not None:
            gpu_col = f"{gpu_w:.2f} / {gpu_u:.1f}%"
        elif gpu_w is not None:
            gpu_col = f"{gpu_w:.2f} / —"
        else:
            gpu_col = "unavailable"
        rapl_col = _fmt_num(entry.get("rapl_avg_watts"), 2) if entry.get("rapl_avg_watts") is not None else "unavailable"
        p50_p99 = (
            f"{_fmt_num(entry.get('p50_frame_ms'), 2)} / {_fmt_num(entry.get('p99_frame_ms'), 2)}"
            if (entry.get("p50_frame_ms") is not None or entry.get("p99_frame_ms") is not None)
            else "—"
        )
        decode_label = str(entry.get("active_decode") or "software")
        if entry.get("is_software_decode") and "software" not in decode_label.lower():
            decode_label = f"{decode_label} (software)"
        lines.append(
            f"| {sanitize_clip_label(entry.get('clip', 'unknown'))} | {player_mode} | "
            f"{_fmt_num(entry.get('cold_start_ms'), 1)} | {_fmt_num(entry.get('first_frame_ms'), 1)} | "
            f"{rss_pss} | {_fmt_num(entry.get('cpu_percent'), 1)} | {rapl_col} | {gpu_col} | "
            f"{_fmt_num(entry.get('measured_fps'), 1)} | {_fmt_num(entry.get('dropped_frames'), 0)} | "
            f"{p50_p99} | `{decode_label}` |"
        )

    lines.extend(["", "**Honest Boundary Notes**:"])
    for note in safe_doc.get("notes") or []:
        lines.append(f"- {note}")
    return "\n".join(lines)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--media-dir",
        type=Path,
        default=None,
        help="Optional directory of local media files to benchmark instead of synthetic fixtures (paths are redacted in output)",
    )
    parser.add_argument(
        "--fixtures-dir",
        type=Path,
        default=Path(tempfile.gettempdir()) / "luma-benchmark-fixtures",
        help="Cache directory for deterministic synthetic fixtures (used when --media-dir is omitted)",
    )
    parser.add_argument(
        "--luma-bin",
        default=str(REPO_ROOT / "build/player/luma-cinema"),
        help="Path to luma-cinema executable (default: build/player/luma-cinema)",
    )
    parser.add_argument(
        "--mpv-bin",
        default="/usr/bin/mpv",
        help="Path to stock mpv executable (default: /usr/bin/mpv)",
    )
    parser.add_argument(
        "--mpv-hwdec",
        default="vulkan,vulkan-copy",
        help="Comma-separated mpv --hwdec modes to benchmark (default: vulkan,vulkan-copy)",
    )
    parser.add_argument(
        "--width",
        type=int,
        default=1280,
        help="Matched window width in pixels for both players (default: 1280)",
    )
    parser.add_argument(
        "--height",
        type=int,
        default=720,
        help="Matched window height in pixels for both players (default: 720)",
    )
    parser.add_argument(
        "--duration-sec",
        type=float,
        default=5.0,
        help="Steady-state measurement duration per clip in seconds (default: 5.0)",
    )
    parser.add_argument(
        "--output-json",
        "--write-baseline",
        dest="output_json",
        type=Path,
        default=None,
        help="Write schema-validated mpv_comparison JSON baseline to this path",
    )
    parser.add_argument(
        "--markdown",
        action="store_true",
        help="Print English Markdown summary table and boundary notes to stdout",
    )
    parser.add_argument(
        "--render-markdown",
        type=Path,
        default=None,
        help="Offline mode: validate an existing mpv_comparison JSON baseline and print its English Markdown table",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Collect host metadata and print sanitized execution plan without launching mpv or luma-cinema",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)

    if args.render_markdown is not None:
        doc = json.loads(args.render_markdown.read_text(encoding="utf-8"))
        errors = bu.validate_benchmark_document(doc)
        if errors:
            print(f"[FAIL] Schema validation failed for {args.render_markdown}:", file=sys.stderr)
            for err in errors:
                print(f"  - {err}", file=sys.stderr)
            return 2
        print(render_markdown_report(doc))
        return 0

    host = bu.collect_host_metadata()
    mpv_bin = shutil.which(args.mpv_bin) or args.mpv_bin
    luma_bin = shutil.which(args.luma_bin) or args.luma_bin
    hwdec_modes = [m.strip() for m in args.mpv_hwdec.split(",") if m.strip()]
    window_size = f"{args.width}x{args.height}"

    rapl_probe = bu.read_rapl_snapshot()
    gpu_probe = read_nvidia_smi_sample()
    vs_status = detect_vapoursynth_status()
    telemetry_availability = {
        "rapl": "available" if rapl_probe.get("available") else "unavailable",
        "gpu_power": "available" if gpu_probe.get("status") == "ok" else "unavailable",
        "vapoursynth": vs_status,
    }

    if args.dry_run:
        plan = sanitize_document(
            {
                "dry_run": True,
                "harness": "mpv_comparison",
                "timestamp_utc": datetime.now(timezone.utc).isoformat(),
                "host": host,
                "luma_bin": Path(luma_bin).name,
                "mpv_bin": Path(mpv_bin).name,
                "mpv_version": detect_mpv_version(mpv_bin),
                "mpv_hwdec_modes": hwdec_modes,
                "window_size": window_size,
                "duration_sec": args.duration_sec,
                "source_kind": "user_media_dir" if args.media_dir else "synthetic_fixtures",
                "media_dir_supplied": args.media_dir is not None,
                "telemetry_availability": telemetry_availability,
            }
        )
        print(json.dumps(plan, indent=2))
        return 0

    if not Path(luma_bin).is_file():
        print(f"[FAIL] luma-cinema executable not found: {bu.redact_home_paths(str(luma_bin))}", file=sys.stderr)
        return 2
    if not Path(mpv_bin).is_file():
        print(f"[FAIL] stock mpv executable not found: {bu.redact_home_paths(str(mpv_bin))}", file=sys.stderr)
        return 2

    source_kind, clips = discover_media_files(args.media_dir, args.fixtures_dir)
    sample_gpu = telemetry_availability["gpu_power"] == "available"
    entries: list[dict[str, Any]] = []

    for clip in clips:
        for hwdec in hwdec_modes:
            entries.append(
                run_mpv_case(
                    mpv_bin,
                    clip,
                    hwdec=hwdec,
                    width=args.width,
                    height=args.height,
                    duration_sec=args.duration_sec,
                    sample_gpu=sample_gpu,
                )
            )
        luma_entry, pipe_gpu = run_luma_case(
            luma_bin,
            clip,
            width=args.width,
            height=args.height,
            duration_sec=args.duration_sec,
            sample_gpu=sample_gpu,
        )
        if pipe_gpu:
            if pipe_gpu.get("vulkanDevice"):
                host["gpu_device"] = str(pipe_gpu["vulkanDevice"])
            if pipe_gpu.get("rhiBackend"):
                host["renderer"] = str(pipe_gpu["rhiBackend"])
            if "isSoftwareRasterizer" in pipe_gpu:
                host["is_software_rasterizer"] = bool(pipe_gpu["isSoftwareRasterizer"])
        entries.append(luma_entry)

    doc = build_comparison_document(
        host=host,
        source_kind=source_kind,
        window_size=window_size,
        duration_sec=args.duration_sec,
        luma_version=detect_luma_version(luma_bin),
        mpv_version=detect_mpv_version(mpv_bin),
        entries=entries,
        telemetry_availability=telemetry_availability,
    )

    errors = bu.validate_benchmark_document(doc)
    if errors:
        print("[FAIL] Generated benchmark document failed schema validation:", file=sys.stderr)
        for err in errors:
            print(f"  - {err}", file=sys.stderr)
        return 2

    if args.output_json is not None:
        args.output_json.parent.mkdir(parents=True, exist_ok=True)
        args.output_json.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")

    if args.markdown:
        print(render_markdown_report(doc))
    else:
        print(json.dumps(doc, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
