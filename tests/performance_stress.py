#!/usr/bin/env python3
"""Reproducible Linux stress test using disposable data and the real release binaries.

Run: python3 -u tests/performance_stress.py --out tests/artifacts/performance
Latency includes the Python client's JSON decoding. Concurrency is closed loop.
The large catalog is synthetic; the scan and playback fixtures are real media.
"""

import argparse
import asyncio
import collections
import json
import math
import os
import platform
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from pathlib import Path

THIS_DIR = Path(__file__).resolve().parent
if str(THIS_DIR) not in sys.path:
    sys.path.insert(0, str(THIS_DIR))

from benchmark_utils import (  # noqa: E402
    DEFAULT_THRESHOLDS,
    SCHEMA_VERSION,
    collect_host_metadata,
    compare_benchmarks,
    detect_qml_blur_capability,
    detect_qt_version,
    format_comparison_text,
    parse_smaps_rollup,
    read_proc_smaps_rollup,
    validate_benchmark_document,
)
from verify_e2e import unix_rpc  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
HUB = ROOT / "hub/target/release/luma-hub"
PLAYER = ROOT / "build/player/luma-cinema"
TICKS = os.sysconf("SC_CLK_TCK")


def percentile(values, p):
    ordered = sorted(values)
    return round(ordered[max(0, math.ceil(len(ordered) * p) - 1)], 3) if ordered else None


def proc_stats(pid):
    try:
        status = dict(line.split(":", 1) for line in Path(f"/proc/{pid}/status").read_text().splitlines() if ":" in line)
        fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
        return {
            "rss_mb": int(status.get("VmRSS", "0 kB").split()[0]) / 1024,
            "threads": int(status["Threads"]),
            "fds": len(list(Path(f"/proc/{pid}/fd").iterdir())),
            "cpu_seconds": (int(fields[11]) + int(fields[12])) / TICKS,
        }
    except (OSError, KeyError, ValueError):
        return {}


class Monitor:
    def __init__(self, out):
        self.targets = {"driver": os.getpid()}
        self.phase = "initialization"
        self.rows = []
        self.stop = threading.Event()
        self.path = out / "resources.jsonl"
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        previous = {}
        with self.path.open("w") as stream:
            while not self.stop.is_set():
                for name, pid in list(self.targets.items()):
                    now = time.monotonic()
                    metrics = proc_stats(pid)
                    if not metrics:
                        continue
                    prev = previous.get((name, pid))
                    if prev:
                        metrics["cpu_percent_one_core"] = 100 * (metrics["cpu_seconds"] - prev[1]) / (now - prev[0])
                    previous[(name, pid)] = (now, metrics["cpu_seconds"])
                    row = {"monotonic": now, "phase": self.phase, "process": name, "pid": pid, **metrics}
                    self.rows.append(row)
                    stream.write(json.dumps(row) + "\n")
                stream.flush()
                self.stop.wait(0.5)

    def summary(self, name, phase):
        rows = [r for r in self.rows if r["process"] == name and r["phase"] == phase]
        cpus = [r["cpu_percent_one_core"] for r in rows if "cpu_percent_one_core" in r]
        if not rows:
            return {}
        return {
            "samples": len(rows),
            "rss_start_mb": round(rows[0]["rss_mb"], 2),
            "rss_end_mb": round(rows[-1]["rss_mb"], 2),
            "rss_peak_mb": round(max(r["rss_mb"] for r in rows), 2),
            "threads_peak": max(r["threads"] for r in rows),
            "fds_start": rows[0]["fds"],
            "fds_end": rows[-1]["fds"],
            "fds_peak": max(r["fds"] for r in rows),
            "cpu_mean_percent_one_core": round(sum(cpus) / len(cpus), 2) if cpus else None,
        }


def rpc(path, method, params=None):
    response = unix_rpc(str(path), method, params, timeout=20)
    if response.get("error"):
        raise RuntimeError(response["error"])
    result = response.get("result", {})
    if result.get("ok") is False:
        raise RuntimeError(result)
    return result


async def load_rpc(path, operations, concurrency, duration):
    deadline = time.monotonic() + duration
    latencies = []
    by_op = collections.defaultdict(list)
    failures = collections.Counter()
    response_bytes = 0

    async def worker(worker_id):
        nonlocal response_bytes
        reader = writer = None
        sequence = 0
        while time.monotonic() < deadline:
            method, params = operations[(sequence + worker_id) % len(operations)]
            ident = worker_id * 10000000 + sequence
            started = time.monotonic()
            try:
                if writer is None:
                    reader, writer = await asyncio.wait_for(asyncio.open_unix_connection(str(path), limit=32 * 1024 * 1024), 15)
                writer.write((json.dumps({"jsonrpc": "2.0", "id": ident, "method": method, "params": params}, ensure_ascii=False) + "\n").encode())
                await asyncio.wait_for(writer.drain(), 15)
                line = await asyncio.wait_for(reader.readline(), 15)
                response = json.loads(line)
                if response.get("id") != ident:
                    raise RuntimeError("response id mismatch")
                result = response.get("result", {})
                if "error" in response or result.get("ok") is False:
                    raise RuntimeError(str(response.get("error", result))[:160])
                if method == "library.list" and (not isinstance(result.get("items"), list) or result.get("total", -1) < 0):
                    raise RuntimeError("invalid library response")
                latency = (time.monotonic() - started) * 1000
                latencies.append(latency)
                by_op[method + (":" + params["query"] if params.get("query") else "")].append(latency)
                response_bytes += len(line)
            except Exception as error:
                failures[type(error).__name__ + ": " + str(error)[:180]] += 1
                if writer:
                    writer.close()
                    try:
                        await writer.wait_closed()
                    except Exception:
                        pass
                writer = None
            sequence += 1
        if writer:
            writer.close()
            await writer.wait_closed()

    start = time.monotonic()
    await asyncio.gather(*(worker(i) for i in range(concurrency)))
    elapsed = time.monotonic() - start
    return {
        "concurrency": concurrency, "target_duration_s": duration, "elapsed_s": round(elapsed, 3),
        "success": len(latencies), "errors": sum(failures.values()), "error_types": dict(failures),
        "requests_per_second": round(len(latencies) / elapsed, 2),
        "p50_ms": percentile(latencies, 0.5), "p95_ms": percentile(latencies, 0.95),
        "p99_ms": percentile(latencies, 0.99), "max_ms": round(max(latencies), 3) if latencies else None,
        "response_mb": round(response_bytes / 1048576, 3),
        "by_operation": {k: {"count": len(v), "p50_ms": percentile(v, .5), "p95_ms": percentile(v, .95), "p99_ms": percentile(v, .99)} for k, v in by_op.items()},
    }


def ffmpeg(args):
    subprocess.run(["ffmpeg", "-y", "-hide_banner", "-loglevel", "error", *args], check=True, timeout=120, stdin=subprocess.DEVNULL)


def probe_cold_start_first_frame(verify_sock, start_monotonic, timeout=10.0):
    """Record cold-start first composited paint latency and optional pipeline_json timing."""
    verify_ready_ms = round((time.monotonic() - start_monotonic) * 1000.0, 3)
    first_composited_frame_ms = None
    first_frame_status = "unavailable"
    first_frame_reason = None
    probe_method = None
    capture_meta = None

    deadline = time.monotonic() + timeout
    last_error = None
    while time.monotonic() < deadline:
        try:
            capture = rpc(verify_sock, "capture_composited_frame", {"filename": "cold_start_first_frame.png"})
            if capture.get("ok") and (capture.get("width", 0) > 0 and capture.get("height", 0) > 0):
                non_black = capture.get("nonBlackRatio")
                if non_black is None or non_black > 0.001:
                    first_composited_frame_ms = round((time.monotonic() - start_monotonic) * 1000.0, 3)
                    first_frame_status = "ok"
                    probe_method = "capture_composited_frame"
                    capture_meta = {k: v for k, v in capture.items() if k != "path"}
                    break
                last_error = "composited frame still black (nonBlackRatio <= 0.001)"
            else:
                last_error = "capture_composited_frame returned empty frame"
        except Exception as exc:
            last_error = str(exc)
            if "unknown" in last_error.lower() or "not found" in last_error.lower():
                break
        time.sleep(0.05)

    engine_startup_ms = None
    engine_first_frame_ms = None
    pipeline_gpu = {}
    try:
        pipe = rpc(verify_sock, "pipeline_json")
        if isinstance(pipe, dict):
            proc_sec = pipe.get("process") or {}
            if isinstance(proc_sec.get("startupMs"), (int, float)) and proc_sec["startupMs"] >= 0:
                engine_startup_ms = round(float(proc_sec["startupMs"]), 3)
            if isinstance(proc_sec.get("firstFrameMs"), (int, float)) and proc_sec["firstFrameMs"] >= 0:
                engine_first_frame_ms = round(float(proc_sec["firstFrameMs"]), 3)
                if first_composited_frame_ms is None:
                    first_composited_frame_ms = engine_first_frame_ms
                    first_frame_status = "ok"
                    probe_method = "pipeline_json.process.firstFrameMs"
            gpu_sec = pipe.get("gpu") or {}
            if isinstance(gpu_sec, dict):
                pipeline_gpu = gpu_sec
    except Exception as exc:
        if first_frame_status != "ok" and not last_error:
            last_error = str(exc)

    if first_frame_status != "ok":
        first_frame_reason = last_error or "first composited frame probe unavailable"

    return {
        "verify_ready_ms": verify_ready_ms,
        "first_composited_frame_ms": first_composited_frame_ms,
        "engine_startup_ms": engine_startup_ms,
        "engine_first_frame_ms": engine_first_frame_ms,
        "first_frame_status": first_frame_status,
        "first_frame_reason": first_frame_reason,
        "probe_method": probe_method,
        "first_frame_capture": capture_meta,
        "pipeline_gpu": pipeline_gpu,
    }


def run_blur_ab_scenario(verify_sock, hub_sock, clip_path, out_dir, playback_s, player_proc, monitor):
    """Measure blur ON (blurDisabled=0) vs OFF (blurDisabled=1) frame timing on the same fixture."""
    cap = detect_qml_blur_capability(ROOT)
    window_w, window_h = 1280, 780
    sample_duration = min(10.0, max(3.0, playback_s / 2.0))

    def _measure_phase(label, blur_disabled_value):
        monitor.phase = "blur_ab_" + label
        rpc(hub_sock, "settings.set", {"key": "blurDisabled", "value": blur_disabled_value})
        rpc(verify_sock, "player_command", {"action": "resize_window", "width": window_w, "height": window_h})
        rpc(verify_sock, "player_command", {"action": "tone_mode", "mode": "standard"})
        rpc(verify_sock, "player_command", {"action": "enhance", "enabled": False})
        rpc(verify_sock, "player_command", {"action": "ab_split", "enabled": False})
        rpc(verify_sock, "player_command", {"action": "load", "path": str(clip_path)})
        time.sleep(1.5)
        rpc(verify_sock, "player_command", {"action": "play"})
        try:
            rpc(verify_sock, "player_command", {"action": "ui_overlay", "overlay": "hdr_enhance", "visible": True})
        except Exception:
            pass
        initial_timings = rpc(verify_sock, "dump_frame_timings")
        steps = max(1, int(sample_duration * 2))
        for _ in range(steps):
            time.sleep(0.5)
            if player_proc.poll() is not None:
                raise RuntimeError("player exited during blur A/B measurement")
        end_timings = rpc(verify_sock, "dump_frame_timings")
        try:
            capture = rpc(verify_sock, "capture_composited_frame", {"filename": f"blur_ab_{label}.png"})
            if capture.get("path") and Path(capture["path"]).is_file():
                shutil.copy2(capture["path"], out_dir / f"blur_ab_{label}.png")
        except Exception:
            pass
        try:
            rpc(verify_sock, "player_command", {"action": "ui_overlay", "overlay": "hdr_enhance", "visible": False})
        except Exception:
            pass
        dropped = (end_timings.get("droppedFrames", 0) or 0) - (initial_timings.get("droppedFrames", 0) or 0)
        return {
            "blur_disabled": blur_disabled_value == "1",
            "p50_frame_ms": end_timings.get("p50FrameMs"),
            "p95_frame_ms": end_timings.get("p95FrameMs"),
            "p99_frame_ms": end_timings.get("p99FrameMs"),
            "dropped_frames": max(0, dropped),
            "sample_count": end_timings.get("sampleCount", 0),
            "resources": monitor.summary("player", "blur_ab_" + label),
        }

    try:
        blur_on = _measure_phase("on", "0")
        blur_off = _measure_phase("off", "1")
    finally:
        try:
            rpc(hub_sock, "settings.set", {"key": "blurDisabled", "value": "0"})
        except Exception:
            pass

    def _delta(key):
        a = blur_on.get(key)
        b = blur_off.get(key)
        if isinstance(a, (int, float)) and isinstance(b, (int, float)):
            return round(float(a) - float(b), 3)
        return None

    return {
        "status": "ok" if cap["live_backdrop_blur_supported"] else "matte_only",
        "live_backdrop_blur_supported": bool(cap["live_backdrop_blur_supported"]),
        "surface_mode": cap["surface_mode"],
        "reason": cap["reason"],
        "fixture": clip_path.stem,
        "window_size": f"{window_w}x{window_h}",
        "blur_on": blur_on,
        "blur_off": blur_off,
        "delta_p50_ms": _delta("p50_frame_ms"),
        "delta_p95_ms": _delta("p95_frame_ms"),
        "delta_p99_ms": _delta("p99_frame_ms"),
    }


def build_baseline_document(report, thresholds=None):
    """Build a schema-v1 benchmark document from a performance_stress report."""
    env = report.get("environment") or {}
    host = {
        "os": env.get("os") or platform.system() or "unknown",
        "kernel": env.get("kernel") or platform.release() or "unknown",
        "platform": env.get("platform") or platform.platform(),
        "arch": env.get("arch") or platform.machine() or "unknown",
        "cpu_model": env.get("cpu_model") or "unknown",
        "logical_cpus": env.get("logical_cpus"),
        "ram_total_mb": env.get("ram_total_mb"),
        "gpu_device": env.get("gpu_device") or "unknown",
        "gpu_driver": env.get("gpu_driver"),
        "renderer": env.get("renderer") or "unknown",
        "is_software_rasterizer": bool(env.get("is_software_rasterizer", False)),
        "software_decode": env.get("software_decode"),
        "qt_version": env.get("qt") or env.get("qt_version") or "unknown",
        "display_session": env.get("display_session") or "unknown",
    }

    scenarios_map = {}
    for row in report.get("scenarios") or []:
        if isinstance(row, dict) and row.get("name"):
            scenarios_map[row["name"]] = {
                "p50_ms": row.get("p50_ms"),
                "p95_ms": row.get("p95_ms"),
                "p99_ms": row.get("p99_ms"),
                "requests_per_second": row.get("requests_per_second"),
                "errors": row.get("errors"),
            }

    gui_startup = report.get("gui_startup") or {}
    cold_start = None
    if gui_startup:
        cold_start = {
            "verify_ready_ms": gui_startup.get("verify_ready_ms"),
            "first_composited_frame_ms": gui_startup.get("first_composited_frame_ms"),
            "engine_startup_ms": gui_startup.get("engine_startup_ms"),
            "engine_first_frame_ms": gui_startup.get("engine_first_frame_ms"),
            "first_frame_status": gui_startup.get("first_frame_status") or ("ok" if gui_startup.get("first_composited_frame_ms") is not None else "unavailable"),
            "first_frame_reason": gui_startup.get("first_frame_reason"),
            "probe_method": gui_startup.get("probe_method"),
        }

    gui_routes_src = report.get("gui_routes") or {}
    gui_routes = None
    if gui_routes_src:
        gui_routes = {
            "route_count": gui_routes_src.get("route_count"),
            "command_group_p50_ms": gui_routes_src.get("command_group_p50_ms"),
            "command_group_p95_ms": gui_routes_src.get("command_group_p95_ms"),
            "command_group_p99_ms": gui_routes_src.get("command_group_p99_ms"),
            "rss_delta_mb": gui_routes_src.get("rss_delta_mb"),
        }

    playback_map = {}
    for row in report.get("playback") or []:
        if isinstance(row, dict) and row.get("fixture"):
            timings = row.get("timings") or {}
            res = row.get("resources") or {}
            playback_map[row["fixture"]] = {
                "p50_frame_ms": timings.get("p50FrameMs"),
                "p95_frame_ms": timings.get("p95FrameMs"),
                "p99_frame_ms": timings.get("p99FrameMs"),
                "steady_dropped_frames": row.get("steady_dropped_frames"),
                "rss_peak_mb": res.get("rss_peak_mb"),
            }

    soak_src = report.get("seek_load_cycles") or {}
    soak = None
    if soak_src:
        soak = {
            "mode": "in_process",
            "cycles": soak_src.get("cycles"),
            "pid_constant": soak_src.get("pid_constant", True),
            "rss_start_mb": soak_src.get("rss_start_mb"),
            "rss_peak_mb": soak_src.get("rss_peak_mb"),
            "rss_end_mb": soak_src.get("rss_end_mb"),
            "rss_delta_mb": soak_src.get("rss_delta_mb"),
            "pss_start_mb": soak_src.get("pss_start_mb"),
            "pss_peak_mb": soak_src.get("pss_peak_mb"),
            "pss_end_mb": soak_src.get("pss_end_mb"),
            "pss_delta_mb": soak_src.get("pss_delta_mb"),
            "fd_start": soak_src.get("fd_start"),
            "fd_peak": soak_src.get("fd_peak"),
            "fd_end": soak_src.get("fd_end"),
            "fd_delta": soak_src.get("fd_delta"),
            "checkpoints": soak_src.get("checkpoints") or [],
        }

    metrics = {
        "scenarios": scenarios_map,
        "cold_start": cold_start,
        "gui_routes": gui_routes,
        "playback": playback_map,
        "blur_ab": report.get("blur_ab"),
        "soak": soak,
    }
    return {
        "schema_version": SCHEMA_VERSION,
        "harness": "performance_stress",
        "template": False,
        "captured_at": report.get("started") or time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "git_commit": report.get("revision") or "unknown",
        "host": host,
        "metrics": metrics,
        "thresholds": dict(thresholds or DEFAULT_THRESHOLDS),
        "notes": [
            "Generated by tests/performance_stress.py.",
            "Cross-machine RSS and timing comparisons require matching host OS/GPU/renderer metadata unless --allow-host-mismatch is explicitly supplied.",
        ],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=ROOT / "tests/artifacts/performance")
    parser.add_argument("--duration", type=float, default=3, help="Seconds per short load scenario")
    parser.add_argument("--soak", type=float, default=30, help="Seconds of mixed read/write load")
    parser.add_argument("--playback", type=float, default=20, help="Seconds per playback fixture")
    parser.add_argument("--routes", type=int, default=240)
    parser.add_argument("--cycles", type=int, default=30, help="Repeated media load and seek cycles")
    parser.add_argument("--soak-60", action="store_true", help="Run 60 in-process load/seek/pause soak cycles with RSS/PSS/FD checkpoints")
    parser.add_argument("--blur-ab", action="store_true", help="Run opt-in blur ON vs OFF A/B frame-timing comparison on the same fixture and window size")
    parser.add_argument("--skip-player", action="store_true")
    parser.add_argument("--skip-load", action="store_true", help="Skip RPC load measurements when repeating player checks")
    parser.add_argument("--compare", type=Path, default=None, help="Compare run metrics against a versioned baseline JSON file")
    parser.add_argument("--compare-results", type=Path, default=None, help="Offline mode: compare an existing results.json or baseline JSON against --compare without running binaries")
    parser.add_argument("--write-baseline", type=Path, default=None, help="Write schema-validated baseline JSON to this path")
    parser.add_argument("--allow-host-mismatch", "--force-compare", dest="allow_host_mismatch", action="store_true", help="Override strict host-mismatch refusal when comparing against a baseline from a different GPU/renderer/OS")
    parser.add_argument("--max-latency-regression-pct", type=float, default=DEFAULT_THRESHOLDS["max_latency_regression_pct"], help="Max allowed latency increase percentage")
    parser.add_argument("--max-rss-regression-pct", type=float, default=DEFAULT_THRESHOLDS["max_rss_regression_pct"], help="Max allowed RSS/PSS increase percentage")
    parser.add_argument("--max-rss-regression-mb", type=float, default=DEFAULT_THRESHOLDS["max_rss_regression_mb"], help="Max allowed RSS/PSS increase in MB")
    parser.add_argument("--max-fd-regression", type=int, default=DEFAULT_THRESHOLDS["max_fd_regression"], help="Max allowed open FD count increase")
    parser.add_argument("--max-blur-delta-ms", type=float, default=DEFAULT_THRESHOLDS["max_blur_delta_ms"], help="Max allowed blur ON vs OFF frame-time delta in ms")
    args = parser.parse_args()
    if args.soak_60 and args.cycles < 60:
        args.cycles = 60
    thresholds = {
        "max_latency_regression_pct": args.max_latency_regression_pct,
        "max_rss_regression_pct": args.max_rss_regression_pct,
        "max_rss_regression_mb": args.max_rss_regression_mb,
        "max_fd_regression": args.max_fd_regression,
        "max_blur_delta_ms": args.max_blur_delta_ms,
        "max_power_regression_pct": DEFAULT_THRESHOLDS["max_power_regression_pct"],
    }

    if args.compare_results is not None:
        if args.compare is None:
            print("ERROR: --compare-results requires --compare <baseline.json>", file=sys.stderr)
            return 2
        raw_cur = json.loads(args.compare_results.read_text(encoding="utf-8"))
        cur_doc = raw_cur if (isinstance(raw_cur, dict) and "metrics" in raw_cur and "host" in raw_cur) else build_baseline_document(raw_cur, thresholds=thresholds)
        base_doc = json.loads(args.compare.read_text(encoding="utf-8"))
        comparison = compare_benchmarks(cur_doc, base_doc, thresholds=thresholds, allow_host_mismatch=args.allow_host_mismatch)
        print(format_comparison_text(comparison), flush=True)
        return int(comparison["exit_code"])

    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    host_meta = collect_host_metadata(qt_version=detect_qt_version())
    environment_info = {
        "platform": host_meta["platform"],
        "logical_cpus": host_meta["logical_cpus"],
        "qt": host_meta["qt_version"],
        **host_meta,
    }
    report = {
        "schema_version": SCHEMA_VERSION,
        "started": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "revision": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip(),
        "environment": environment_info,
        "method": "closed-loop persistent Unix RPC; client JSON decode included; synthetic catalog; shared poster; real ffmpeg scan/playback",
        "scenarios": [],
        "checks": [],
    }
    sandbox = Path(tempfile.mkdtemp(prefix="luma_perf_"))
    processes = []
    logs = []
    monitor = Monitor(out)

    def save():
        (out / "results.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n")

    def check(name, passed, details):
        row = {"name": name, "passed": bool(passed), "details": details}
        report["checks"].append(row)
        print(json.dumps(row, ensure_ascii=False), flush=True)
        save()

    def launch(binary, env, name, extra=()):
        log = (out / (name + ".log")).open("w")
        logs.append(log)
        proc = subprocess.Popen([str(binary), *extra], env=env, stdout=log, stderr=log, start_new_session=True)
        processes.append(proc)
        monitor.targets[name] = proc.pid
        return proc

    def wait_socket(path, proc):
        end = time.monotonic() + 20
        while time.monotonic() < end:
            if proc.poll() is not None:
                raise RuntimeError(f"process exited with {proc.returncode}; see logs")
            if path.exists():
                return
            time.sleep(.05)
        raise TimeoutError(str(path))

    def scenario(name, path, operations, concurrency, duration=None):
        if args.skip_load:
            return None
        monitor.phase = name
        row = {"name": name, **asyncio.run(load_rpc(path, operations, concurrency, duration or args.duration))}
        row["hub_resources"] = monitor.summary("hub", name)
        row["driver_resources"] = monitor.summary("driver", name)
        report["scenarios"].append(row)
        print(json.dumps(row, ensure_ascii=False), flush=True)
        save()
        return row

    try:
        data = sandbox / "data"
        run = sandbox / "run"
        config = sandbox / "config"
        for directory in (data, run, config, sandbox / "captures"):
            directory.mkdir(mode=0o700)
        real_runtime = Path(os.environ.get("XDG_RUNTIME_DIR", "/run/user/" + str(os.getuid())))
        for name in filter(None, (os.environ.get("WAYLAND_DISPLAY"), "pipewire-0", "bus")):
            original = real_runtime / name
            if original.exists():
                (run / name).symlink_to(original)
        env = {**os.environ, "XDG_DATA_HOME": str(data), "XDG_RUNTIME_DIR": str(run), "XDG_CONFIG_HOME": str(config), "XDG_CACHE_HOME": str(sandbox / "cache"), "LUMA_MCP_PORT": "0", "LUMA_HUB_SOCKET": str(run / "hub.sock"), "LUMA_NO_AUTOSPAWN_HUB": "1", "LUMA_ENABLE_VERIFY": "1", "LUMA_VERIFY_OUT_DIR": str(sandbox / "captures")}
        if (real_runtime / "pulse/native").exists():
            env["PULSE_SERVER"] = "unix:" + str(real_runtime / "pulse/native")
            env["PULSE_RUNTIME_PATH"] = str(real_runtime / "pulse")
        if env.get("WAYLAND_DISPLAY"):
            env["QT_QPA_PLATFORM"] = "wayland"
        sock = run / "hub.sock"
        hub = launch(HUB, env, "hub")
        wait_socket(sock, hub)
        rpc(sock, "hub.ping")
        db_path = data / "lumacinema/library.db"
        connection = sqlite3.connect(db_path, timeout=20)
        poster = sandbox / "poster.png"
        ffmpeg(["-f", "lavfi", "-i", "testsrc2=size=320x480", "-frames:v", "1", str(poster)])
        existing = 0
        words = ("Interstellar", "Spider-Man", "流浪地球", "银河漫游", "Cinema")
        for size in (1000, 10000, 50000):
            monitor.phase = "seed_" + str(size)
            start = time.monotonic()
            rows = []
            for i in range(existing, size):
                title = f"{words[i % len(words)]} Film {i:06d}"
                rows.append((str(sandbox / "catalog" / f"{i:06d}.mkv"), title, 1980 + i % 47, "mkv", '["4K","HDR","HEVC"]' if i % 4 == 0 else '["1080P","AVC"]', 1_000_000_000 + i, str(poster), title + ".mkv", str(sandbox / "catalog"), i % 4 == 0, "#d4a853", "2026-12-27T00:00:00Z", i % 4 == 0, "S01E01" if i % 7 == 0 else ""))
            with connection:
                connection.executemany("INSERT INTO media_items(path,title,year,container,badges_json,size_bytes,poster_path,file_name,folder_root,is_favorite,accent_color,updated_at,is_uhd_hdr,season_episode,duration_sec,enrichment_done,overview) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,7200,1,'Synthetic performance fixture')", rows)
            existing = size
            check("catalog_" + str(size), rpc(sock, "hub.ping")["itemCount"] == size, {"rows": size, "seed_seconds": round(time.monotonic() - start, 3)})
            for label, params in (("page", {"limit": 100}), ("english", {"query": "Interstellar", "limit": 100}), ("cjk2", {"query": "地球", "limit": 100}), ("cjk3", {"query": "流浪地", "limit": 100})):
                response = rpc(sock, "library.list", params)
                expected = size if label == "page" else size // 5
                check(f"recall_{size}_{label}", response.get("total") == expected, {"expected": expected, "actual": response.get("total")})
                scenario(f"catalog_{size}_{label}", sock, [("library.list", params)], 1, 1.5)
        connection.close()

        for concurrency in (1, 8, 32, 64, 128):
            scenario("page100_c" + str(concurrency), sock, [("library.list", {"limit": 100})], concurrency)
        for label, params in (("english", {"query": "Interstellar", "limit": 100}), ("cjk2", {"query": "地球", "limit": 100}), ("cjk3", {"query": "流浪地", "limit": 100}), ("deep_offset", {"limit": 100, "offset": 40000}), ("ui_page2000", {"limit": 2000})):
            scenario(label + "_c32", sock, [("library.list", params)], 32)
        paths = [str(sandbox / "catalog" / f"{i:06d}.mkv") for i in range(8)]
        mixed = [("library.list", {"limit": 100}), ("library.list", {"query": "Interstellar", "limit": 100}), ("library.list", {"query": "地球", "limit": 100}), ("favorites.list", {"limit": 100}), ("history.list", {"limit": 100}), ("hub.ping", {}), ("library.list", {"limit": 100, "offset": 25000}), ("history.save", {"path": paths[0], "position": 123.0, "duration": 7200.0}), ("favorites.toggle", {"path": paths[1]}), ("settings.set", {"key": "perf_fixture", "value": "true"})]
        scenario("mixed_read_write_c32", sock, mixed, 32, args.soak)

        info = rpc(sock, "hub.mcp_info")
        from urllib.parse import urlparse
        port = urlparse(info["endpoint"]).port
        token = info["token"]
        async def http_request(body):
            reader, writer = await asyncio.open_connection("127.0.0.1", port)
            payload = json.dumps(body).encode()
            headers = f"POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nAuthorization: Bearer {token}\r\nContent-Type: application/json\r\nContent-Length: {len(payload)}\r\n\r\n".encode()
            try:
                writer.write(headers + payload)
                await writer.drain()
                data = await asyncio.wait_for(reader.read(), 10)
                head, _, content = data.partition(b"\r\n\r\n")
                return int(head.split()[1]), json.loads(content)
            finally:
                writer.close()
                await writer.wait_closed()

        async def mcp_load(concurrency):
            stop_at = time.monotonic() + args.duration
            statuses = collections.Counter()
            errors = collections.Counter()
            durations = []
            async def worker():
                while time.monotonic() < stop_at:
                    start = time.monotonic()
                    try:
                        status, content = await http_request({"jsonrpc": "2.0", "id": 1, "method": "ping"})
                        statuses[status] += 1
                        if status == 200 and "error" in content:
                            errors["rpc_error"] += 1
                        durations.append((time.monotonic() - start) * 1000)
                    except Exception as error:
                        errors[type(error).__name__] += 1
            start = time.monotonic()
            await asyncio.gather(*(worker() for _ in range(concurrency)))
            return {"concurrency": concurrency, "elapsed_s": round(time.monotonic() - start, 3), "statuses": dict(statuses), "errors": dict(errors), "p50_ms": percentile(durations, .5), "p95_ms": percentile(durations, .95), "p99_ms": percentile(durations, .99)}
        report["mcp_load"] = []
        for concurrency in (() if args.skip_load else (1, 32, 96)):
            monitor.phase = "mcp_c" + str(concurrency)
            result = asyncio.run(mcp_load(concurrency))
            report["mcp_load"].append(result)
            print(json.dumps({"mcp": result}), flush=True)
            accepted = {"200", "503"} if concurrency > 64 else {"200"}
            check("mcp_load_c" + str(concurrency), not result["errors"] and bool(result["statuses"].get(200)) and set(map(str, result["statuses"])) <= accepted, result)
            save()

        async def overload():
            held = []
            try:
                for _ in range(64):
                    reader, writer = await asyncio.open_connection("127.0.0.1", port)
                    writer.write(b"POST /mcp HTTP/1.1\r\n")
                    await writer.drain()
                    held.append((reader, writer))
                await asyncio.sleep(.2)
                status, _ = await http_request({"jsonrpc": "2.0", "id": 1, "method": "ping"})
                unix_health = await asyncio.to_thread(rpc, sock, "hub.ping")
                return {"held_connections": len(held), "excess_status": status, "unix_status": unix_health.get("status")}
            finally:
                for _, writer in held:
                    writer.close()
                await asyncio.gather(*(writer.wait_closed() for _, writer in held), return_exceptions=True)
        overload_result = asyncio.run(overload())
        check("mcp_overload", overload_result["excess_status"] == 503 and overload_result["unix_status"] == "ok", overload_result)
        time.sleep(.3)
        check("mcp_recovery", asyncio.run(http_request({"jsonrpc": "2.0", "id": 1, "method": "ping"}))[0] == 200, "healthy request after held connections close")

        scan_dir = sandbox / "scan"
        scan_dir.mkdir()
        seed = sandbox / "scan_seed.mkv"
        ffmpeg(["-f", "lavfi", "-i", "testsrc2=size=320x180:rate=24:duration=2", "-c:v", "libx264", "-preset", "ultrafast", "-threads", "2", str(seed)])
        for i in range(64):
            os.link(seed, scan_dir / f"Scan.Film.{i:04d}.2026.1080p.mkv")
        monitor.phase = "scan64_enrichment"
        start = time.monotonic()
        first = rpc(sock, "library.scan", {"path": str(scan_dir)})
        metadata_ms = (time.monotonic() - start) * 1000
        max_pending = first.get("pendingThumbs", 0)
        deadline = time.monotonic() + 90
        pending = max_pending
        while pending and time.monotonic() < deadline:
            time.sleep(.3)
            pending = rpc(sock, "library.thumb_status")["pending"]
            max_pending = max(max_pending, pending)
        elapsed = time.monotonic() - start
        second_start = time.monotonic()
        second = rpc(sock, "library.scan", {"path": str(scan_dir)})
        scan_report = {"first": first, "metadata_ms": round(metadata_ms, 3), "enrichment_s": round(elapsed, 3), "pending_end": pending, "pending_peak": max_pending, "second": second, "second_scan_ms": round((time.monotonic() - second_start) * 1000, 3), "resources": monitor.summary("hub", "scan64_enrichment")}
        report["scan"] = scan_report
        check("real_scan_and_rescan", first.get("indexed") == 64 and pending == 0 and second.get("pendingThumbs") == 0, scan_report)

        if not args.skip_player:
            verify = run / "lumacinema-verify.sock"
            monitor.phase = "gui_startup_50k"
            start = time.monotonic()
            player = launch(PLAYER, env, "player", ("--enable-verify",))
            wait_socket(verify, player)
            cold_probe = probe_cold_start_first_frame(verify, start)
            verify_ready_ms = cold_probe["verify_ready_ms"]
            pipe_gpu = cold_probe.pop("pipeline_gpu", {}) or {}
            if pipe_gpu:
                if pipe_gpu.get("vulkanDevice"):
                    report["environment"]["gpu_device"] = str(pipe_gpu["vulkanDevice"])
                if pipe_gpu.get("rhiBackend"):
                    report["environment"]["renderer"] = str(pipe_gpu["rhiBackend"])
                if "isSoftwareRasterizer" in pipe_gpu:
                    report["environment"]["is_software_rasterizer"] = bool(pipe_gpu["isSoftwareRasterizer"])
            time.sleep(8)
            report["gui_startup"] = {
                "verify_ready_ms": verify_ready_ms,
                "first_composited_frame_ms": cold_probe["first_composited_frame_ms"],
                "engine_startup_ms": cold_probe["engine_startup_ms"],
                "engine_first_frame_ms": cold_probe["engine_first_frame_ms"],
                "first_frame_status": cold_probe["first_frame_status"],
                "first_frame_reason": cold_probe["first_frame_reason"],
                "probe_method": cold_probe["probe_method"],
                "first_frame_capture": cold_probe["first_frame_capture"],
                "after_8s": rpc(verify, "dump_process_stats"),
                "resources": monitor.summary("player", "gui_startup_50k"),
            }
            def command(action, **params):
                return rpc(verify, "player_command", {"action": action, **params})
            command("set_volume", value=0)
            monitor.phase = "gui_idle_50k"
            time.sleep(10)
            report["gui_idle"] = {"stats": rpc(verify, "dump_process_stats"), "resources": monitor.summary("player", "gui_idle_50k")}
            command("ui_route", route="library")
            capture = rpc(verify, "capture_composited_frame", {"filename": "catalog50k.png"})
            shutil.copy2(capture["path"], out / "catalog50k.png")
            monitor.phase = "gui_routes"
            before = rpc(verify, "dump_process_stats")
            routes = ("library", "favorites", "history", "iptv", "servers", "settings", "tickets:archive", "tickets:folia")
            latencies = []
            route_latencies = collections.defaultdict(list)
            route_checkpoints = []
            errors = []
            for i in range(args.routes):
                start = time.monotonic()
                try:
                    command("ui_route", route=routes[i % len(routes)])
                    if i % 8 == 0:
                        command("set_theme", mode="light" if (i // 8) % 2 else "dark")
                        command("resize_window", width=960 if (i // 8) % 2 else 1280, height=600 if (i // 8) % 2 else 780)
                    if i % 2 == 0:
                        command("inject_wheel", x=650, y=430, angleY=-120 if i % 4 else 120)
                    elapsed_ms = (time.monotonic() - start) * 1000
                    latencies.append(elapsed_ms)
                    route_latencies[routes[i % len(routes)]].append(elapsed_ms)
                    time.sleep(.08)
                    if (i + 1) % 40 == 0:
                        route_checkpoints.append({"completed_routes": i + 1, "stats": rpc(verify, "dump_process_stats")})
                except Exception as error:
                    errors.append(str(error))
            time.sleep(3)
            command("ui_route", route="library")
            time.sleep(2)
            after = rpc(verify, "dump_process_stats")
            report["gui_routes"] = {"route_count": args.routes, "errors": errors, "command_group_p50_ms": percentile(latencies, .5), "command_group_p95_ms": percentile(latencies, .95), "command_group_p99_ms": percentile(latencies, .99), "by_route": {k: {"count": len(v), "p50_ms": percentile(v, .5), "p95_ms": percentile(v, .95), "max_ms": max(v)} for k, v in route_latencies.items()}, "checkpoints": route_checkpoints, "before": before, "after": after, "rss_delta_mb": round(after["rssMB"] - before["rssMB"], 3), "resources": monitor.summary("player", "gui_routes")}
            check("route_stability", not errors and player.poll() is None, report["gui_routes"])

            media = sandbox / "playback"
            media.mkdir()
            fixtures = [("1080p60_avc", "1920x1080", 60, "libx264", "yuv420p"), ("4k30_hevc10", "3840x2160", 30, "libx265", "yuv420p10le")]
            report["playback"] = []
            for name, dimensions, fps, codec, pixel_format in fixtures:
                monitor.phase = "encode_" + name
                clip = media / (name + ".mkv")
                encoder_options = ["-x265-params", "pools=4:frame-threads=2:log-level=error:colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc"] if codec == "libx265" else []
                ffmpeg(["-f", "lavfi", "-i", f"testsrc2=size={dimensions}:rate={fps}:duration={args.playback + 8}", "-c:v", codec, "-preset", "ultrafast", "-threads", "4", "-pix_fmt", pixel_format, *encoder_options, str(clip)])
                monitor.phase = "play_" + name
                command("tone_mode", mode="standard")
                command("enhance", enabled=False)
                command("ab_split", enabled=False)
                command("hdr_analysis", mode=0)
                started = time.monotonic()
                command("load", path=str(clip))
                time.sleep(2)
                first = command("play")
                initial_timings = rpc(verify, "dump_frame_timings")
                for _ in range(int(args.playback * 2)):
                    time.sleep(.5)
                    if player.poll() is not None:
                        raise RuntimeError("player exited during playback")
                end_state = command("play")
                timings = rpc(verify, "dump_frame_timings")
                capture = rpc(verify, "capture_composited_frame", {"filename": name + ".png"})
                shutil.copy2(capture["path"], out / (name + ".png"))
                row = {"fixture": name, "source_dimensions": dimensions, "source_fps": fps, "pixel_format": pixel_format, "observed_s": round(time.monotonic() - started, 3), "initial_state": first, "initial_timings": initial_timings, "steady_dropped_frames": timings.get("droppedFrames", 0) - initial_timings.get("droppedFrames", 0), "end_state": end_state, "timings": timings, "stats": rpc(verify, "dump_process_stats"), "pipeline": rpc(verify, "inspect_color_pipeline"), "capture": {k: v for k, v in capture.items() if k != "path"}, "resources": monitor.summary("player", "play_" + name)}
                report["playback"].append(row)
                check("playback_" + name, end_state.get("hasMedia") and end_state.get("position", 0) > first.get("position", 0) + 5 and timings.get("sampleCount", 0) >= 100, row)
            if args.blur_ab:
                blur_clip = media / (fixtures[0][0] + ".mkv")
                report["blur_ab"] = run_blur_ab_scenario(verify, sock, blur_clip, out, args.playback, player, monitor)
                check(
                    "blur_ab",
                    report["blur_ab"]["status"] in ("ok", "matte_only") and player.poll() is None,
                    report["blur_ab"],
                )
            monitor.phase = "seek_load_cycles"
            start_pid = player.pid
            initial = rpc(verify, "dump_process_stats")
            before_maps = Path(f"/proc/{player.pid}/smaps_rollup").read_text(errors="replace")
            before_smaps_parsed = parse_smaps_rollup(before_maps)
            cycle_checkpoints = []
            rss_samples = [initial.get("rssMB")] if isinstance(initial.get("rssMB"), (int, float)) else []
            pss_samples = [before_smaps_parsed["pss_mb"]] if before_smaps_parsed.get("pss_mb") is not None else (
                [initial.get("pssMB")] if isinstance(initial.get("pssMB"), (int, float)) else []
            )
            fd_samples = [initial.get("fdCount")] if isinstance(initial.get("fdCount"), int) else []
            pid_constant = True
            for i in range(args.cycles):
                command("load", path=str(media / (fixtures[i % 2][0] + ".mkv")))
                time.sleep(.15)
                command("seek", position=3 + i % 8)
                command("toggle_pause")
                command("toggle_pause")
                if player.pid != start_pid or player.poll() is not None:
                    pid_constant = False
                if i == 0 or (i + 1) % 10 == 0 or (i + 1) == args.cycles:
                    st = rpc(verify, "dump_process_stats")
                    sm = read_proc_smaps_rollup(player.pid)
                    rss_val = st.get("rssMB") if isinstance(st.get("rssMB"), (int, float)) else sm.get("rss_mb")
                    pss_val = sm.get("pss_mb") if sm.get("pss_mb") is not None else st.get("pssMB")
                    fd_val = st.get("fdCount")
                    if isinstance(rss_val, (int, float)):
                        rss_samples.append(round(float(rss_val), 2))
                    if isinstance(pss_val, (int, float)):
                        pss_samples.append(round(float(pss_val), 2))
                    if isinstance(fd_val, int):
                        fd_samples.append(fd_val)
                    cycle_checkpoints.append({
                        "cycles": i + 1,
                        "pid": player.pid,
                        "rss_mb": round(float(rss_val), 2) if isinstance(rss_val, (int, float)) else None,
                        "pss_mb": round(float(pss_val), 2) if isinstance(pss_val, (int, float)) else None,
                        "fds": fd_val,
                        "stats": st,
                    })
            stopped = command("stop")
            time.sleep(5)
            final = rpc(verify, "dump_process_stats")
            after_maps = Path(f"/proc/{player.pid}/smaps_rollup").read_text(errors="replace")
            after_smaps_parsed = parse_smaps_rollup(after_maps)
            final_rss = final.get("rssMB") if isinstance(final.get("rssMB"), (int, float)) else after_smaps_parsed.get("rss_mb")
            final_pss = after_smaps_parsed.get("pss_mb") if after_smaps_parsed.get("pss_mb") is not None else final.get("pssMB")
            final_fd = final.get("fdCount")
            if isinstance(final_rss, (int, float)):
                rss_samples.append(round(float(final_rss), 2))
            if isinstance(final_pss, (int, float)):
                pss_samples.append(round(float(final_pss), 2))
            if isinstance(final_fd, int):
                fd_samples.append(final_fd)
            report["seek_load_cycles"] = {
                "cycles": args.cycles,
                "pid": start_pid,
                "pid_constant": pid_constant and player.poll() is None,
                "rss_start_mb": round(float(rss_samples[0]), 2) if rss_samples else None,
                "rss_peak_mb": round(float(max(rss_samples)), 2) if rss_samples else None,
                "rss_end_mb": round(float(rss_samples[-1]), 2) if rss_samples else None,
                "rss_delta_mb": round(float(rss_samples[-1] - rss_samples[0]), 2) if len(rss_samples) >= 2 else 0.0,
                "pss_start_mb": round(float(pss_samples[0]), 2) if pss_samples else None,
                "pss_peak_mb": round(float(max(pss_samples)), 2) if pss_samples else None,
                "pss_end_mb": round(float(pss_samples[-1]), 2) if pss_samples else None,
                "pss_delta_mb": round(float(pss_samples[-1] - pss_samples[0]), 2) if len(pss_samples) >= 2 else 0.0,
                "fd_start": fd_samples[0] if fd_samples else None,
                "fd_peak": max(fd_samples) if fd_samples else None,
                "fd_end": fd_samples[-1] if fd_samples else None,
                "fd_delta": (fd_samples[-1] - fd_samples[0]) if len(fd_samples) >= 2 else 0,
                "before": initial,
                "after": final,
                "stopped_state": stopped,
                "checkpoints": cycle_checkpoints,
                "smaps_before": before_maps,
                "smaps_after": after_maps,
                "resources": monitor.summary("player", "seek_load_cycles"),
            }
            # The mpv engine stays initialized after stop; media state is the contract.
            check("seek_load_cycles", player.poll() is None and stopped.get("hasMedia") is False and pid_constant, report["seek_load_cycles"])
            player.terminate()
            player.wait(timeout=10)
            log_text = (out / "player.log").read_text(errors="replace")
            markers = ("TypeError", "ReferenceError", "Unable to assign", "does not have a matching property", "Cannot specify", "only supports types derived from Item")
            qml_errors = [line for line in log_text.splitlines() if any(marker in line for marker in markers)]
            report["qml_errors"] = qml_errors
            check("qml_runtime", not qml_errors, qml_errors)
        hub.terminate()
        hub.wait(timeout=10)
        check("shutdown_socket_cleanup", not sock.exists(), {"exit_code": hub.returncode, "socket_exists": sock.exists()})
        with sqlite3.connect(db_path) as connection:
            integrity = connection.execute("PRAGMA integrity_check").fetchone()[0]
        check("db_integrity", integrity == "ok", integrity)
    except Exception:
        report["fatal_error"] = traceback.format_exc()
        print(report["fatal_error"], flush=True)
    finally:
        for proc in reversed(processes):
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
        monitor.stop.set()
        monitor.thread.join(timeout=3)
        for log in logs:
            log.close()
        report["finished"] = time.strftime("%Y-%m-%dT%H:%M:%S%z")
        report["passed"] = not report.get("fatal_error") and all(c["passed"] for c in report["checks"]) and all(s["errors"] == 0 for s in report["scenarios"]) and all(not s["errors"] for s in report.get("mcp_load", []))

        baseline_doc = build_baseline_document(report, thresholds=thresholds)
        if args.write_baseline is not None:
            schema_errs = validate_benchmark_document(baseline_doc)
            if schema_errs:
                print(f"WARNING: generated baseline had schema validation issues: {schema_errs}", file=sys.stderr)
            args.write_baseline.parent.mkdir(parents=True, exist_ok=True)
            args.write_baseline.write_text(json.dumps(baseline_doc, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
            print(f"[INFO] Wrote benchmark baseline to {args.write_baseline}", flush=True)

        compare_exit_code = 0
        if args.compare is not None:
            try:
                ref_doc = json.loads(args.compare.read_text(encoding="utf-8"))
                comparison = compare_benchmarks(
                    baseline_doc,
                    ref_doc,
                    thresholds=thresholds,
                    allow_host_mismatch=args.allow_host_mismatch,
                )
                report["baseline_comparison"] = comparison
                print(format_comparison_text(comparison), flush=True)
                compare_exit_code = int(comparison["exit_code"])
                if not comparison["passed"]:
                    report["passed"] = False
            except Exception as exc:
                report["baseline_comparison"] = {"passed": False, "error": str(exc), "exit_code": 2}
                print(f"ERROR: baseline comparison failed: {exc}", file=sys.stderr)
                compare_exit_code = 2
                report["passed"] = False

        save()
        shutil.rmtree(sandbox, ignore_errors=True)
    if compare_exit_code != 0:
        return compare_exit_code
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
