#!/usr/bin/env python3
"""Reproducible stdlib-only benchmark comparing LumaCinema against stock mpv.

Reuses `tests/benchmark_utils.py` (host metadata, /proc smaps_rollup RSS/PSS,
optional Linux RAPL CPU package power) and `tests/fixtures.py` (deterministic
synthetic media fixtures when `--media-dir` is not supplied).

Boundary notes:
  - Reports actual measured process launch/self-test timings, RSS/PSS, and
    optional RAPL package watts without fabricating hardware HDR scanout,
    Dolby Vision P7 FEL/RPU, zero-copy decode, or sub-100ms cold-start claims.
  - Compares `luma-cinema --self-test --dump-pipeline-json` against stock
    `/usr/bin/mpv --no-config --no-audio` on identical media inputs.
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Any


REPO_ROOT = Path(__file__).resolve().parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tests import benchmark_utils  # noqa: E402
from tests import fixtures as luma_fixtures  # noqa: E402

MEDIA_EXTENSIONS = {".mkv", ".mp4", ".mov", ".webm", ".ts", ".m2ts", ".flac"}
SYNTHETIC_BENCHMARK_CLIPS = (
    "h264_sdr_720p30.mkv",
    "hevc_hdr10_10bit.mkv",
    "av1_10bit_360p.mkv",
)


def discover_media_files(media_dir: Path | None, fixtures_dir: Path) -> tuple[str, list[Path]]:
    """Return (source_kind, media_paths) from user --media-dir or deterministic fixtures."""
    if media_dir is not None:
        if not media_dir.is_dir():
            raise FileNotFoundError(f"--media-dir does not exist or is not a directory: {media_dir}")
        found = sorted(
            p for p in media_dir.iterdir()
            if p.is_file() and p.suffix.lower() in MEDIA_EXTENSIONS
        )
        if not found:
            raise ValueError(f"No media files ({', '.join(sorted(MEDIA_EXTENSIONS))}) found in {media_dir}")
        return "user_media_dir", found

    manifest = luma_fixtures.generate_all(fixtures_dir)
    clips: list[Path] = []
    for name in SYNTHETIC_BENCHMARK_CLIPS:
        candidate = fixtures_dir / name
        if candidate.is_file():
            clips.append(candidate)
    if not clips:
        raise RuntimeError(f"Fixture generation succeeded ({manifest.get('version')}) but produced no video clips")
    return "synthetic_fixtures", clips


def detect_mpv_version(mpv_bin: str) -> str:
    try:
        out = subprocess.check_output([mpv_bin, "--version"], text=True, timeout=5)
        first = out.splitlines()[0].strip() if out else ""
        return first or "unknown"
    except Exception:
        return "unavailable"


def sample_process_peak_memory(proc: subprocess.Popen[str]) -> tuple[float | None, float | None]:
    """Poll /proc/<pid>/smaps_rollup while proc runs and return peak (rss_mb, pss_mb)."""
    peak_rss: float | None = None
    peak_pss: float | None = None
    while proc.poll() is None:
        mem = benchmark_utils.read_proc_smaps_rollup(proc.pid)
        rss = mem.get("rss_mb")
        pss = mem.get("pss_mb")
        if rss is not None:
            peak_rss = rss if peak_rss is None else max(peak_rss, rss)
        if pss is not None:
            peak_pss = pss if peak_pss is None else max(peak_pss, pss)
        time.sleep(0.1)
    return peak_rss, peak_pss


def run_mpv_case(
    mpv_bin: str,
    media_path: Path,
    *,
    hwdec: str,
    duration_sec: float,
) -> dict[str, Any]:
    """Run stock mpv --no-config against a single clip and collect measured metrics."""
    cmd = [
        mpv_bin,
        "--no-config",
        "--no-audio",
        "--no-terminal",
        f"--hwdec={hwdec}",
        f"--length={duration_sec:.2f}",
        "--loop-file=inf",
        str(media_path),
    ]
    rapl_before = benchmark_utils.read_rapl_snapshot()
    t0 = time.monotonic()
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    peak_rss, peak_pss = sample_process_peak_memory(proc)
    stdout, stderr = proc.communicate(timeout=max(30, int(duration_sec) + 20))
    elapsed_ms = round((time.monotonic() - t0) * 1000.0, 1)
    rapl_after = benchmark_utils.read_rapl_snapshot()
    rapl_delta = benchmark_utils.compute_rapl_delta(rapl_before, rapl_after)

    return {
        "clip": media_path.name,
        "player": f"mpv ({hwdec})",
        "exit_code": proc.returncode,
        "elapsed_ms": elapsed_ms,
        "peak_rss_mb": peak_rss,
        "peak_pss_mb": peak_pss,
        "cpu_pkg_watts": rapl_delta.get("package_watts"),
        "hwdec_requested": hwdec,
        "hwdec_active": hwdec if proc.returncode == 0 else "error",
        "dropped_frames": None,
        "p50_frame_ms": None,
        "p99_frame_ms": None,
        "stderr_tail": (stderr or stdout or "").strip().splitlines()[-1:] if proc.returncode != 0 else [],
    }


def run_luma_case(
    luma_bin: str,
    media_path: Path,
    *,
    duration_sec: float,
    extra_args: list[str],
) -> dict[str, Any]:
    """Run luma-cinema --self-test --dump-pipeline-json and extract telemetry."""
    with tempfile.NamedTemporaryFile(prefix="luma-bench-", suffix=".json", delete=False) as tf:
        json_path = Path(tf.name)
    try:
        cmd = [
            luma_bin,
            "--self-test",
            "--media",
            str(media_path),
            "--self-test-duration-ms",
            str(int(duration_sec * 1000)),
            "--dump-pipeline-json",
            str(json_path),
            *extra_args,
        ]
        rapl_before = benchmark_utils.read_rapl_snapshot()
        t0 = time.monotonic()
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        peak_rss, peak_pss = sample_process_peak_memory(proc)
        stdout, stderr = proc.communicate(timeout=max(45, int(duration_sec) + 30))
        elapsed_ms = round((time.monotonic() - t0) * 1000.0, 1)
        rapl_after = benchmark_utils.read_rapl_snapshot()
        rapl_delta = benchmark_utils.compute_rapl_delta(rapl_before, rapl_after)

        pipeline: dict[str, Any] = {}
        if json_path.is_file() and json_path.stat().st_size > 0:
            try:
                pipeline = json.loads(json_path.read_text(encoding="utf-8"))
            except json.JSONDecodeError:
                pipeline = {}

        video = pipeline.get("video", {}) if isinstance(pipeline, dict) else {}
        process_info = pipeline.get("process", {}) if isinstance(pipeline, dict) else {}
        return {
            "clip": media_path.name,
            "player": "LumaCinema",
            "exit_code": proc.returncode,
            "elapsed_ms": elapsed_ms,
            "startup_ms": process_info.get("startupMs"),
            "first_frame_ms": process_info.get("firstFrameMs"),
            "peak_rss_mb": peak_rss if peak_rss is not None else process_info.get("rssMB"),
            "peak_pss_mb": peak_pss,
            "cpu_pkg_watts": rapl_delta.get("package_watts"),
            "hwdec_requested": video.get("hwdecSelected"),
            "hwdec_active": video.get("hwdecActive"),
            "dropped_frames": video.get("droppedFrames"),
            "p50_frame_ms": video.get("p50FrameMs"),
            "p99_frame_ms": video.get("p99FrameMs"),
            "stderr_tail": (stderr or stdout or "").strip().splitlines()[-1:] if proc.returncode != 0 else [],
        }
    finally:
        json_path.unlink(missing_ok=True)


def format_markdown_table(report: dict[str, Any]) -> str:
    """Format benchmark results into a concise, honest English Markdown table."""
    host = report["host"]
    lines = [
        "### Reproducible Benchmark Summary (`scripts/benchmark-vs-mpv.py`)",
        "",
        f"- **Timestamp (UTC)**: `{report['timestamp_utc']}`",
        f"- **Host**: `{host.get('cpu_model', 'unknown')}` · GPU `{host.get('gpu_name', 'unknown')}` · `{host.get('os_release', 'Linux')}` (`{host.get('kernel', 'unknown')}`)",
        f"- **Stock reference**: `{report['mpv_version']}` (`--no-config --no-audio`)",
        f"- **Input source**: `{report['source_kind']}` (`{len(report['clips'])}` clip(s), `{report['duration_sec']:.1f}s` window)",
        "",
        "| Clip | Player / Mode | Startup (ms) | First Frame (ms) | Peak RSS / PSS (MiB) | CPU Pkg (W) | Dropped | Frame p50 / p99 (ms) | Active Decode |",
        "|---|---|---:|---:|---:|---:|---:|---:|---|",
    ]

    def fmt(val: Any, suffix: str = "") -> str:
        if val is None:
            return "—"
        if isinstance(val, float):
            return f"{val:.2f}{suffix}"
        return f"{val}{suffix}"

    for row in report["results"]:
        rss_pss = f"{fmt(row.get('peak_rss_mb'))} / {fmt(row.get('peak_pss_mb'))}"
        p50_p99 = f"{fmt(row.get('p50_frame_ms'))} / {fmt(row.get('p99_frame_ms'))}"
        lines.append(
            f"| `{row['clip']}` | `{row['player']}` | {fmt(row.get('startup_ms'))} | "
            f"{fmt(row.get('first_frame_ms'))} | {rss_pss} | {fmt(row.get('cpu_pkg_watts'))} | "
            f"{fmt(row.get('dropped_frames'))} | {p50_p99} | `{row.get('hwdec_active') or 'unknown'}` |"
        )

    lines.extend(
        [
            "",
            "> **Boundary note**: CPU package watts are total host RAPL package draw when readable (`/sys/class/powercap/intel-rapl*`), not isolated process power. Synthetic or software-rendered runs do not certify physical HDR scanout, Dolby Vision P7 FEL/RPU, hardware zero-copy decode, or sub-100ms cold start.",
        ]
    )
    return "\n".join(lines)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--media-dir",
        type=Path,
        default=None,
        help="Optional directory of local media files to benchmark instead of synthetic fixtures",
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
        "--duration-sec",
        type=float,
        default=5.0,
        help="Measurement duration per clip in seconds (default: 5.0)",
    )
    parser.add_argument(
        "--output-json",
        type=Path,
        default=None,
        help="Optional path to write structured JSON benchmark results",
    )
    parser.add_argument(
        "--markdown",
        action="store_true",
        help="Print Markdown comparison table to stdout",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Collect host metadata and print planned commands without launching mpv or luma-cinema",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    host = benchmark_utils.collect_host_metadata()
    mpv_bin = shutil.which(args.mpv_bin) or args.mpv_bin
    luma_bin = shutil.which(args.luma_bin) or args.luma_bin
    hwdec_modes = [m.strip() for m in args.mpv_hwdec.split(",") if m.strip()]

    if args.dry_run:
        plan = {
            "dry_run": True,
            "timestamp_utc": datetime.now(timezone.utc).isoformat(),
            "host": host,
            "luma_bin": luma_bin,
            "mpv_bin": mpv_bin,
            "mpv_version": detect_mpv_version(mpv_bin),
            "mpv_hwdec_modes": hwdec_modes,
            "media_dir": str(args.media_dir) if args.media_dir else None,
            "fixtures_dir": str(args.fixtures_dir),
            "duration_sec": args.duration_sec,
        }
        print(json.dumps(plan, indent=2))
        return 0

    if not Path(luma_bin).is_file():
        print(f"[FAIL] luma-cinema executable not found: {luma_bin}", file=sys.stderr)
        return 2
    if not Path(mpv_bin).is_file():
        print(f"[FAIL] stock mpv executable not found: {mpv_bin}", file=sys.stderr)
        return 2

    source_kind, clips = discover_media_files(args.media_dir, args.fixtures_dir)
    results: list[dict[str, Any]] = []

    for clip in clips:
        for hwdec in hwdec_modes:
            results.append(
                run_mpv_case(mpv_bin, clip, hwdec=hwdec, duration_sec=args.duration_sec)
            )
        results.append(
            run_luma_case(luma_bin, clip, duration_sec=args.duration_sec, extra_args=[])
        )

    report = {
        "schema_version": benchmark_utils.SCHEMA_VERSION,
        "timestamp_utc": datetime.now(timezone.utc).isoformat(),
        "host": host,
        "source_kind": source_kind,
        "clips": [c.name for c in clips],
        "duration_sec": args.duration_sec,
        "mpv_version": detect_mpv_version(mpv_bin),
        "results": results,
    }

    if args.output_json is not None:
        args.output_json.parent.mkdir(parents=True, exist_ok=True)
        args.output_json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    if args.markdown:
        print(format_markdown_table(report))
    else:
        print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
