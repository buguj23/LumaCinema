#!/usr/bin/env bash
set -euo pipefail

# LumaCinema Layer-2 Hardware-In-the-Loop (HIL) Verification Script
#
# Runs non-destructively on a real Linux Wayland/X11 + GPU (NVIDIA/Intel/AMD) +
# PipeWire/ALSA workstation or self-hosted GPU runner:
#   1. Captures host GPU, DRM render node, Wayland/X11, and PipeWire inventory.
#   2. Runs the ADR-001 `--self-test --dump-pipeline-json` (schemaVersion: 1)
#      scorecard via `tests/headless_matrix.py --compositor current-session`.
#   3. Measures live idle & playback context switches / wakeups
#      (`/proc/<pid>/status` voluntary_ctxt_switches & nonvoluntary_ctxt_switches),
#      RSS, and FD deltas across repeated cycles in an isolated XDG config/data
#      sandbox (preserving host Wayland/PipeWire sockets without touching user DBs).
#   4. Extracts real hardware VulkanRingInterop & DecodePolicyEngine diagnostics
#      (interopSyncMode, fboCopiesPerFrame, ringSlotCount, busyBackpressureCount,
#      fenceTimeoutCount, zeroCopyScanout, hwdecActive, per-codec caps) into both
#      `hil_hardware_evidence.json` and `hil_scorecard.md`.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PLAYER_BIN="${LUMA_PLAYER_BIN:-${ROOT_DIR}/build/player/luma-cinema}"
FIXTURES_DIR="${XDG_CACHE_HOME:-${HOME}/.cache}/luma-hil-fixtures"
OUT_DIR="${ROOT_DIR}/tests/artifacts/hil-$(date +%Y%m%d-%H%M%S)"
DURATION_MS=1500
IDLE_DURATION_MS=2000
PLAYBACK_DURATION_MS=2000
LEAK_CYCLES=3
IN_PROCESS_SOAK=0
SOAK_CYCLES=60
RENDERERS="native"
SKIP_WAKEUP_PROBE=0
CHECK_HOST_ONLY=0
CHECK_NATIVE_HDR=0
NATIVE_HDR_MEDIA=""
COMPARE_BASELINE=""
WRITE_BASELINE=""
ALLOW_HOST_MISMATCH=0
MAX_LATENCY_REGRESSION_PCT="20.0"
MAX_RSS_REGRESSION_PCT="15.0"
MAX_RSS_REGRESSION_MB="64.0"
MAX_FD_REGRESSION="16"
MAX_POWER_REGRESSION_PCT="15.0"

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Options:
  --player <path>                     Path to luma-cinema binary (default: ${PLAYER_BIN})
  --fixtures-dir <dir>                Cached synthetic media dir (default: ${FIXTURES_DIR})
  --out-dir <dir>                     Scorecard & JSON output dir (default: ${OUT_DIR})
  --duration-ms <ms>                  Playback duration per matrix fixture (default: ${DURATION_MS})
  --idle-duration-ms <ms>             Idle wakeup probe duration (default: ${IDLE_DURATION_MS})
  --playback-duration-ms <ms>         Playback wakeup probe duration (default: ${PLAYBACK_DURATION_MS})
  --leak-cycles <n>                   Repeated short-process load/unload leak-check cycles (default: ${LEAK_CYCLES})
  --in-process-soak                   Run sustained in-process soak keeping one player PID alive across all cycles
  --soak-cycles <n>                   Cycle count for --in-process-soak (default: ${SOAK_CYCLES})
  --renderers <list>                  Comma-separated renderers (default: ${RENDERERS})
  --skip-wakeup-probe                 Skip dedicated idle/playback /proc wakeup sampling
  --check-native-hdr                  Require HDR source playback through the experimental Vulkan engine on a hardware GPU
  --native-hdr-media <file>           Use a readable local HDR10 file for --check-native-hdr (default: synthetic fixture)
  --check-host-only                   Record host GPU/Wayland/PipeWire/RAPL inventory only (no player run)
  --compare <baseline.json>           Compare HIL metrics against a versioned baseline JSON file
  --write-baseline <path>             Write schema-validated HIL baseline JSON to this path
  --allow-host-mismatch               Override strict host-mismatch refusal when comparing across different GPU/renderer/OS
  --force-compare                     Alias for --allow-host-mismatch
  --max-latency-regression-pct <pct>  Max allowed latency increase percentage (default: ${MAX_LATENCY_REGRESSION_PCT})
  --max-rss-regression-pct <pct>      Max allowed RSS/PSS increase percentage (default: ${MAX_RSS_REGRESSION_PCT})
  --max-rss-regression-mb <mb>        Max allowed RSS/PSS increase in MB (default: ${MAX_RSS_REGRESSION_MB})
  --max-fd-regression <n>             Max allowed open FD count increase (default: ${MAX_FD_REGRESSION})
  --max-power-regression-pct <pct>    Max allowed average power increase percentage (default: ${MAX_POWER_REGRESSION_PCT})
  -h, --help                          Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --player)
            PLAYER_BIN="$2"
            shift 2
            ;;
        --fixtures-dir)
            FIXTURES_DIR="$2"
            shift 2
            ;;
        --out-dir)
            OUT_DIR="$2"
            shift 2
            ;;
        --duration-ms)
            DURATION_MS="$2"
            shift 2
            ;;
        --idle-duration-ms)
            IDLE_DURATION_MS="$2"
            shift 2
            ;;
        --playback-duration-ms)
            PLAYBACK_DURATION_MS="$2"
            shift 2
            ;;
        --leak-cycles)
            LEAK_CYCLES="$2"
            shift 2
            ;;
        --in-process-soak)
            IN_PROCESS_SOAK=1
            shift
            ;;
        --soak-cycles)
            SOAK_CYCLES="$2"
            IN_PROCESS_SOAK=1
            shift 2
            ;;
        --compare)
            if [[ $# -lt 2 || -z "$2" ]]; then
                echo "--compare requires a baseline JSON path" >&2
                exit 2
            fi
            COMPARE_BASELINE="$2"
            shift 2
            ;;
        --write-baseline)
            if [[ $# -lt 2 || -z "$2" ]]; then
                echo "--write-baseline requires an output JSON path" >&2
                exit 2
            fi
            WRITE_BASELINE="$2"
            shift 2
            ;;
        --allow-host-mismatch|--force-compare)
            ALLOW_HOST_MISMATCH=1
            shift
            ;;
        --max-latency-regression-pct)
            MAX_LATENCY_REGRESSION_PCT="$2"
            shift 2
            ;;
        --max-rss-regression-pct)
            MAX_RSS_REGRESSION_PCT="$2"
            shift 2
            ;;
        --max-rss-regression-mb)
            MAX_RSS_REGRESSION_MB="$2"
            shift 2
            ;;
        --max-fd-regression)
            MAX_FD_REGRESSION="$2"
            shift 2
            ;;
        --max-power-regression-pct)
            MAX_POWER_REGRESSION_PCT="$2"
            shift 2
            ;;
        --renderers)
            RENDERERS="$2"
            shift 2
            ;;
        --skip-wakeup-probe)
            SKIP_WAKEUP_PROBE=1
            shift
            ;;
        --check-native-hdr)
            CHECK_NATIVE_HDR=1
            shift
            ;;
        --native-hdr-media)
            if [[ $# -lt 2 || -z "$2" ]]; then
                echo "--native-hdr-media requires a local filename" >&2
                exit 2
            fi
            NATIVE_HDR_MEDIA="$2"
            shift 2
            ;;
        --check-host-only)
            CHECK_HOST_ONLY=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage >&2
            exit 1
            ;;
    esac
done

if [[ "${CHECK_HOST_ONLY}" -eq 1 && "${CHECK_NATIVE_HDR}" -eq 1 ]]; then
    echo "--check-host-only and --check-native-hdr are mutually exclusive" >&2
    exit 2
fi

if [[ -n "${NATIVE_HDR_MEDIA}" ]]; then
    if [[ "${CHECK_NATIVE_HDR}" -ne 1 ]]; then
        echo "--native-hdr-media requires --check-native-hdr" >&2
        exit 2
    fi
    if [[ ! -f "${NATIVE_HDR_MEDIA}" || ! -r "${NATIVE_HDR_MEDIA}" ]]; then
        echo "--native-hdr-media requires a readable local regular file" >&2
        exit 2
    fi
    NATIVE_HDR_MEDIA="$(realpath -e -- "${NATIVE_HDR_MEDIA}")"
fi

mkdir -p "${OUT_DIR}"

# Isolate config/data writes so HIL execution NEVER modifies the user's real
# library.db or settings while keeping live host Wayland/X11/PipeWire sockets intact.
HIL_SANDBOX="$(mktemp -d -t luma-hil-xdg.XXXXXX)"
trap 'rm -rf "${HIL_SANDBOX}"' EXIT
mkdir -p "${HIL_SANDBOX}/config" "${HIL_SANDBOX}/data"
chmod 0700 "${HIL_SANDBOX}" "${HIL_SANDBOX}/config" "${HIL_SANDBOX}/data"

export XDG_CONFIG_HOME="${HIL_SANDBOX}/config"
export XDG_DATA_HOME="${HIL_SANDBOX}/data"
export LUMA_NO_AUTOSPAWN_HUB=1

HOST_JSON="${OUT_DIR}/hil_host_inventory.json"
python3 - "${HOST_JSON}" "${ROOT_DIR}" <<'PY'
import glob
import json
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

out_path = Path(sys.argv[1])
root_dir = Path(sys.argv[2])
sys.path.insert(0, str(root_dir / "tests"))

from benchmark_utils import (  # noqa: E402
    collect_host_metadata,
    read_power_supply_snapshot,
    read_rapl_snapshot,
)

def run_cmd(cmd: list[str], timeout: float = 5.0) -> str:
    if not shutil.which(cmd[0]):
        return ""
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return (proc.stdout or proc.stderr or "").strip()
    except Exception:
        return ""

drm_cards = []
for uevent in sorted(glob.glob("/sys/class/drm/card*/device/uevent")):
    card_name = Path(uevent).parent.parent.name
    if "-" in card_name:
        continue
    info = {"card": card_name}
    try:
        for line in Path(uevent).read_text(encoding="utf-8", errors="replace").splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                if k in ("DRIVER", "PCI_ID", "PCI_SLOT_NAME"):
                    info[k.lower()] = v
    except OSError:
        pass
    drm_cards.append(info)

render_nodes = sorted(glob.glob("/dev/dri/renderD*"))
pw_ver = run_cmd(["pipewire", "--version"])
vk_summary = run_cmd(["vulkaninfo", "--summary"])
vk_devices = []
vk_device_name = None
for line in vk_summary.splitlines():
    stripped = line.strip()
    if stripped.startswith(("deviceName", "driverName", "driverInfo", "apiVersion", "deviceType")):
        vk_devices.append(stripped)
        if stripped.startswith("deviceName") and "=" in stripped and not vk_device_name:
            vk_device_name = stripped.split("=", 1)[1].strip()

runtime_dir = os.environ.get("XDG_RUNTIME_DIR", "")
wl_display = os.environ.get("WAYLAND_DISPLAY", "")
pw_socket = str(Path(runtime_dir) / "pipewire-0") if runtime_dir else ""
wl_socket = str(Path(runtime_dir) / wl_display) if (runtime_dir and wl_display) else ""

rapl_snap = read_rapl_snapshot()
psu_snap = read_power_supply_snapshot()
bench_host = collect_host_metadata(gpu_device=vk_device_name)

inventory = {
    "kernel": platform.platform(),
    "uname": " ".join(platform.uname()[:3]),
    "desktop": os.environ.get("XDG_CURRENT_DESKTOP", "unknown"),
    "sessionType": os.environ.get("XDG_SESSION_TYPE", "unknown"),
    "waylandDisplay": wl_display,
    "waylandSocketExists": bool(wl_socket and Path(wl_socket).exists()),
    "x11Display": os.environ.get("DISPLAY", ""),
    "pipewireVersion": pw_ver.splitlines()[-1] if pw_ver else "",
    "pipewireSocketExists": bool(pw_socket and Path(pw_socket).exists()),
    "drmRenderNodes": render_nodes,
    "drmCards": drm_cards,
    "vulkanSummaryLines": vk_devices[:32],
    "raplAvailable": bool(rapl_snap.get("available")),
    "raplReason": rapl_snap.get("reason"),
    "powerSupplyAvailable": bool(psu_snap.get("available")),
    "powerSupplyReason": psu_snap.get("reason"),
    "benchmarkHost": bench_host,
}
out_path.write_text(json.dumps(inventory, indent=2) + "\n", encoding="utf-8")
PY

echo "[INFO] LumaCinema HIL Check (non-destructive isolated XDG config/data)"
echo "       Host:       $(uname -srm)"
echo "       Desktop:    ${XDG_CURRENT_DESKTOP:-unknown} (${XDG_SESSION_TYPE:-unknown})"
echo "       Display:    WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-<unset>} DISPLAY=${DISPLAY:-<unset>}"
echo "       Player:     ${PLAYER_BIN}"
echo "       Output Dir: ${OUT_DIR}"

if [[ "${CHECK_HOST_ONLY}" -eq 1 ]]; then
    cat "${HOST_JSON}"
    echo "[OK] Host inventory recorded cleanly in: ${HOST_JSON}"
    if [[ -n "${WRITE_BASELINE}" || -n "${COMPARE_BASELINE}" ]]; then
        python3 - \
            "${ROOT_DIR}" \
            "${HOST_JSON}" \
            "${WRITE_BASELINE}" \
            "${COMPARE_BASELINE}" \
            "${ALLOW_HOST_MISMATCH}" \
            "${MAX_LATENCY_REGRESSION_PCT}" \
            "${MAX_RSS_REGRESSION_PCT}" \
            "${MAX_RSS_REGRESSION_MB}" \
            "${MAX_FD_REGRESSION}" \
            "${MAX_POWER_REGRESSION_PCT}" <<'PY'
import json
import sys
import time
from pathlib import Path

root_dir = Path(sys.argv[1])
host_json_path = Path(sys.argv[2])
write_baseline = Path(sys.argv[3]) if sys.argv[3] else None
compare_baseline = Path(sys.argv[4]) if sys.argv[4] else None
allow_host_mismatch = int(sys.argv[5]) == 1
thresholds = {
    "max_latency_regression_pct": float(sys.argv[6]),
    "max_rss_regression_pct": float(sys.argv[7]),
    "max_rss_regression_mb": float(sys.argv[8]),
    "max_fd_regression": int(sys.argv[9]),
    "max_power_regression_pct": float(sys.argv[10]),
}
sys.path.insert(0, str(root_dir / "tests"))
from benchmark_utils import (  # noqa: E402
    SCHEMA_VERSION,
    compare_benchmarks,
    detect_git_commit,
    format_comparison_text,
    validate_benchmark_document,
)

inv = json.loads(host_json_path.read_text(encoding="utf-8"))
doc = {
    "schema_version": SCHEMA_VERSION,
    "harness": "luma_hil",
    "template": False,
    "captured_at": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
    "git_commit": detect_git_commit(root_dir),
    "host": inv["benchmarkHost"],
    "metrics": {
        "power": {
            "rapl_available": bool(inv.get("raplAvailable")),
            "rapl_reason": inv.get("raplReason"),
            "power_supply_available": bool(inv.get("powerSupplyAvailable")),
            "power_supply_reason": inv.get("powerSupplyReason"),
            "certification_eligible": False,
            "certification_note": "Host-only inventory run; no playback/idle energy measurement captured.",
            "phases": {},
        }
    },
    "thresholds": thresholds,
    "notes": ["Generated by scripts/luma-hil-check.sh --check-host-only."],
}
if write_baseline is not None:
    errs = validate_benchmark_document(doc)
    if errs:
        print(f"WARNING: schema validation issues: {errs}", file=sys.stderr)
    write_baseline.parent.mkdir(parents=True, exist_ok=True)
    write_baseline.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")
    print(f"[INFO] Wrote HIL baseline to {write_baseline}")
if compare_baseline is not None:
    ref_doc = json.loads(compare_baseline.read_text(encoding="utf-8"))
    comp = compare_benchmarks(doc, ref_doc, thresholds=thresholds, allow_host_mismatch=allow_host_mismatch)
    print(format_comparison_text(comp))
    sys.exit(int(comp["exit_code"]))
PY
    fi
    exit 0
fi

if [[ ! -x "${PLAYER_BIN}" ]]; then
    echo "[ERROR] luma-cinema executable not found at: ${PLAYER_BIN}" >&2
    echo "Build first with: cmake --preset dev && cmake --build --preset dev" >&2
    exit 2
fi

PLAYER_HELP="$("${PLAYER_BIN}" --help 2>&1 || true)"
if [[ "${PLAYER_HELP}" != *"--self-test"* ]]; then
    echo "[ERROR] ${PLAYER_BIN} does not support --self-test (stale build binary)." >&2
    echo "Rebuild with: cmake --preset dev && cmake --build --preset dev --parallel 2" >&2
    exit 2
fi

if ! command -v ffmpeg >/dev/null 2>&1; then
    echo "[ERROR] ffmpeg is required to generate synthetic HIL fixtures" >&2
    exit 2
fi

SUMMARY_MD="${OUT_DIR}/hil_scorecard.md"
MATRIX_JSON="${OUT_DIR}/scorecard_current-session.json"
EVIDENCE_JSON="${OUT_DIR}/hil_hardware_evidence.json"
rm -f -- "${SUMMARY_MD}" "${MATRIX_JSON}" "${EVIDENCE_JSON}"
set +e
python3 "${ROOT_DIR}/tests/headless_matrix.py" \
    --compositor current-session \
    --player "${PLAYER_BIN}" \
    --fixtures-dir "${FIXTURES_DIR}" \
    --out-dir "${OUT_DIR}" \
    --renderers "${RENDERERS}" \
    --duration-ms "${DURATION_MS}" \
    --leak-cycles "${LEAK_CYCLES}" \
    --no-dbus-isolation \
    --summary-md "${SUMMARY_MD}"
MATRIX_RC=$?
set -e

set +e
python3 - \
    "${PLAYER_BIN}" \
    "${FIXTURES_DIR}" \
    "${OUT_DIR}" \
    "${HOST_JSON}" \
    "${SUMMARY_MD}" \
    "${EVIDENCE_JSON}" \
    "${IDLE_DURATION_MS}" \
    "${PLAYBACK_DURATION_MS}" \
    "${LEAK_CYCLES}" \
    "${SKIP_WAKEUP_PROBE}" \
    "${CHECK_NATIVE_HDR}" \
    "${MATRIX_JSON}" \
    "${NATIVE_HDR_MEDIA}" \
    "${ROOT_DIR}" \
    "${IN_PROCESS_SOAK}" \
    "${SOAK_CYCLES}" \
    "${COMPARE_BASELINE}" \
    "${WRITE_BASELINE}" \
    "${ALLOW_HOST_MISMATCH}" \
    "${MAX_LATENCY_REGRESSION_PCT}" \
    "${MAX_RSS_REGRESSION_PCT}" \
    "${MAX_RSS_REGRESSION_MB}" \
    "${MAX_FD_REGRESSION}" \
    "${MAX_POWER_REGRESSION_PCT}" <<'PY'
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

player_bin = Path(sys.argv[1])
fixtures_dir = Path(sys.argv[2])
out_dir = Path(sys.argv[3])
host_json_path = Path(sys.argv[4])
summary_md_path = Path(sys.argv[5])
evidence_json_path = Path(sys.argv[6])
idle_ms = int(sys.argv[7])
playback_ms = int(sys.argv[8])
leak_cycles = int(sys.argv[9])
skip_wakeup_probe = int(sys.argv[10]) == 1
check_native_hdr = int(sys.argv[11]) == 1
matrix_json_path = Path(sys.argv[12])
native_hdr_media = Path(sys.argv[13]) if sys.argv[13] else None
root_dir = Path(sys.argv[14])
in_process_soak_enabled = int(sys.argv[15]) == 1
soak_cycles = int(sys.argv[16])
compare_baseline_path = Path(sys.argv[17]) if sys.argv[17] else None
write_baseline_path = Path(sys.argv[18]) if sys.argv[18] else None
allow_host_mismatch = int(sys.argv[19]) == 1
thresholds = {
    "max_latency_regression_pct": float(sys.argv[20]),
    "max_rss_regression_pct": float(sys.argv[21]),
    "max_rss_regression_mb": float(sys.argv[22]),
    "max_fd_regression": int(sys.argv[23]),
    "max_power_regression_pct": float(sys.argv[24]),
}

sys.path.insert(0, str(root_dir / "tests"))
from benchmark_utils import (  # noqa: E402
    SCHEMA_VERSION,
    collect_host_metadata,
    compare_benchmarks,
    compute_rapl_delta,
    detect_git_commit,
    format_comparison_markdown,
    format_comparison_text,
    read_power_supply_snapshot,
    read_proc_smaps_rollup,
    read_rapl_snapshot,
    summarize_power_supply,
    validate_benchmark_document,
)
from verify_e2e import unix_rpc  # noqa: E402

host_info = json.loads(host_json_path.read_text(encoding="utf-8")) if host_json_path.is_file() else {}


def read_proc_snapshot(pid: int) -> dict[str, Any] | None:
    status_path = Path(f"/proc/{pid}/status")
    fd_dir = Path(f"/proc/{pid}/fd")
    try:
        text = status_path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    snap: dict[str, Any] = {"ts": time.monotonic()}
    for line in text.splitlines():
        if line.startswith("VmRSS:"):
            parts = line.split()
            if len(parts) >= 2 and parts[1].isdigit():
                snap["rssMB"] = round(int(parts[1]) / 1024.0, 2)
        elif line.startswith("Threads:"):
            parts = line.split()
            if len(parts) >= 2 and parts[1].isdigit():
                snap["threads"] = int(parts[1])
        elif line.startswith("voluntary_ctxt_switches:"):
            parts = line.split()
            if len(parts) >= 2 and parts[1].isdigit():
                snap["voluntaryCtxtSwitches"] = int(parts[1])
        elif line.startswith("nonvoluntary_ctxt_switches:"):
            parts = line.split()
            if len(parts) >= 2 and parts[1].isdigit():
                snap["nonvoluntaryCtxtSwitches"] = int(parts[1])
    try:
        snap["fdCount"] = len(os.listdir(fd_dir))
    except OSError:
        snap["fdCount"] = None
    smaps = read_proc_smaps_rollup(pid)
    snap["pssMB"] = smaps.get("pss_mb")
    return snap


def load_pipeline_report(path: Path) -> dict[str, Any]:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    return data if isinstance(data, dict) else {}


def report_section(report: dict[str, Any], key: str) -> dict[str, Any]:
    value = report.get(key)
    return value if isinstance(value, dict) else {}


def run_sampled_probe(
    name: str,
    profile: str,
    media_path: Path | None,
    duration_ms: int,
    timeout_sec: float = 45.0,
    *,
    native_vulkan: bool = False,
) -> dict[str, Any]:
    json_out = out_dir / f"hil_probe_{name}.json"
    log_out = out_dir / f"hil_probe_{name}.log"
    cmd = [
        str(player_bin),
        "--self-test",
        "--dump-pipeline-json",
        str(json_out),
        "--self-test-profile",
        profile,
        "--self-test-duration-ms",
        str(duration_ms),
    ]
    environment = None
    if native_vulkan:
        cmd.append("--native-video-engine")
        environment = dict(os.environ, LUMA_RHI_BACKEND="vulkan", QSG_RHI_BACKEND="vulkan")
        environment.pop("QT_QUICK_BACKEND", None)
    if media_path is not None:
        cmd.extend(["--media", str(media_path)])

    samples: list[dict[str, Any]] = []
    psu_samples: list[dict[str, Any]] = []
    rapl_start = read_rapl_snapshot()
    t0 = time.monotonic()
    timed_out = False
    json_out.unlink(missing_ok=True)
    with log_out.open("w", encoding="utf-8") as log_fh:
        proc = subprocess.Popen(cmd, env=environment, stdout=log_fh, stderr=subprocess.STDOUT)
        deadline = t0 + timeout_sec
        sample_idx = 0
        while proc.poll() is None:
            snap = read_proc_snapshot(proc.pid)
            if snap is not None:
                samples.append(snap)
            if sample_idx % 4 == 0:
                psu_samples.append(read_power_supply_snapshot())
            sample_idx += 1
            if time.monotonic() > deadline:
                timed_out = True
                proc.terminate()
                try:
                    proc.wait(timeout=3.0)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=2.0)
                break
            time.sleep(0.08)
        rc = proc.returncode
    elapsed_sec = max(0.001, time.monotonic() - t0)
    rapl_end = read_rapl_snapshot()
    rapl_delta = compute_rapl_delta(rapl_start, rapl_end, elapsed_sec)
    psu_summary = summarize_power_supply(psu_samples)

    rss_vals = [s["rssMB"] for s in samples if "rssMB" in s]
    pss_vals = [s["pssMB"] for s in samples if s.get("pssMB") is not None]
    fd_vals = [s["fdCount"] for s in samples if s.get("fdCount") is not None]
    vol_vals = [(s["ts"], s["voluntaryCtxtSwitches"]) for s in samples if "voluntaryCtxtSwitches" in s]
    nonvol_vals = [(s["ts"], s["nonvoluntaryCtxtSwitches"]) for s in samples if "nonvoluntaryCtxtSwitches" in s]

    # Measure both total observed switches and steady-state delta (after first 300 ms warmup)
    def calc_switch_stats(pairs: list[tuple[float, int]]) -> dict[str, Any]:
        if not pairs:
            return {"total": None, "delta": None, "perSec": None, "steadyDelta": None, "steadyPerSec": None}
        first_ts, first_v = pairs[0]
        last_ts, last_v = pairs[-1]
        span = max(0.001, last_ts - first_ts)
        delta = max(0, last_v - first_v)
        steady = [p for p in pairs if (p[0] - first_ts) >= 0.3]
        if len(steady) >= 2:
            s_span = max(0.001, steady[-1][0] - steady[0][0])
            s_delta = max(0, steady[-1][1] - steady[0][1])
            s_rate = round(s_delta / s_span, 2)
        else:
            s_delta = delta
            s_rate = round(delta / span, 2)
        return {
            "total": last_v,
            "delta": delta,
            "perSec": round(delta / span, 2),
            "steadyDelta": s_delta,
            "steadyPerSec": s_rate,
        }

    return {
        "name": name,
        "profile": profile,
        "media": str(media_path) if media_path else None,
        "exitCode": rc,
        "timedOut": timed_out,
        "elapsedMs": round(elapsed_sec * 1000.0, 1),
        "sampleCount": len(samples),
        "voluntaryCtxtSwitches": calc_switch_stats(vol_vals),
        "nonvoluntaryCtxtSwitches": calc_switch_stats(nonvol_vals),
        "rssStartMB": rss_vals[0] if rss_vals else None,
        "rssPeakMB": max(rss_vals) if rss_vals else None,
        "rssEndMB": rss_vals[-1] if rss_vals else None,
        "pssStartMB": pss_vals[0] if pss_vals else None,
        "pssPeakMB": max(pss_vals) if pss_vals else None,
        "pssEndMB": pss_vals[-1] if pss_vals else None,
        "fdStart": fd_vals[0] if fd_vals else None,
        "fdPeak": max(fd_vals) if fd_vals else None,
        "fdEnd": fd_vals[-1] if fd_vals else None,
        "energy": {
            "rapl": rapl_delta,
            "powerSupply": psu_summary,
        },
        "pipelineJson": str(json_out) if json_out.is_file() else None,
        "pipelineLoaded": bool(load_pipeline_report(json_out)),
    }


def run_in_process_soak(cycles: int, media_paths: list[Path]) -> dict[str, Any]:
    """Run an in-process soak keeping ONE luma-cinema PID alive across all load/seek/pause cycles."""
    if not media_paths:
        return {
            "mode": "unavailable",
            "reason": "no media fixtures available for in-process soak",
            "cycles": 0,
            "pidConstant": False,
            "allCompleted": False,
        }
    soak_sandbox = Path(tempfile.mkdtemp(prefix="luma_hil_soak_"))
    run_dir = soak_sandbox / "run"
    captures_dir = soak_sandbox / "captures"
    run_dir.mkdir(mode=0o700)
    captures_dir.mkdir(mode=0o700)
    real_runtime = Path(os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}"))
    for sock_name in filter(None, (os.environ.get("WAYLAND_DISPLAY"), "pipewire-0", "bus")):
        src = real_runtime / sock_name
        if src.exists():
            try:
                (run_dir / sock_name).symlink_to(src)
            except OSError:
                pass
    env = dict(os.environ)
    env.update({
        "XDG_RUNTIME_DIR": str(run_dir),
        "LUMA_NO_AUTOSPAWN_HUB": "1",
        "LUMA_ENABLE_VERIFY": "1",
        "LUMA_VERIFY_OUT_DIR": str(captures_dir),
    })
    verify_sock = run_dir / "lumacinema-verify.sock"
    log_path = out_dir / "hil_in_process_soak.log"
    rapl_start = read_rapl_snapshot()
    psu_samples: list[dict[str, Any]] = []
    t0 = time.monotonic()
    proc: subprocess.Popen | None = None
    checkpoints: list[dict[str, Any]] = []
    rss_vals: list[float] = []
    pss_vals: list[float] = []
    fd_vals: list[int] = []
    errors: list[str] = []
    start_pid: int | None = None
    pid_constant = True
    completed_cycles = 0

    try:
        with log_path.open("w", encoding="utf-8") as log_fh:
            proc = subprocess.Popen(
                [str(player_bin), "--enable-verify"],
                env=env,
                stdout=log_fh,
                stderr=subprocess.STDOUT,
                start_new_session=True,
            )
            start_pid = proc.pid
            deadline = time.monotonic() + 20.0
            while time.monotonic() < deadline:
                if proc.poll() is not None:
                    raise RuntimeError(f"player exited before verify socket ready (rc={proc.returncode})")
                if verify_sock.exists():
                    break
                time.sleep(0.05)
            if not verify_sock.exists():
                raise TimeoutError("timed out waiting for lumacinema-verify.sock")

            def _rpc(method: str, params: dict[str, Any] | None = None) -> dict[str, Any]:
                resp = unix_rpc(str(verify_sock), method, params, timeout=20)
                if resp.get("error"):
                    raise RuntimeError(str(resp["error"]))
                res = resp.get("result", {})
                if isinstance(res, dict) and res.get("ok") is False:
                    raise RuntimeError(str(res))
                return res if isinstance(res, dict) else {}

            def _record(label_cycle: int) -> None:
                snap = read_proc_snapshot(proc.pid) or {}
                if isinstance(snap.get("rssMB"), (int, float)):
                    rss_vals.append(float(snap["rssMB"]))
                if isinstance(snap.get("pssMB"), (int, float)):
                    pss_vals.append(float(snap["pssMB"]))
                if isinstance(snap.get("fdCount"), int):
                    fd_vals.append(int(snap["fdCount"]))
                psu_samples.append(read_power_supply_snapshot())
                checkpoints.append({
                    "cycle": label_cycle,
                    "pid": proc.pid,
                    "rssMB": snap.get("rssMB"),
                    "pssMB": snap.get("pssMB"),
                    "fdCount": snap.get("fdCount"),
                    "threads": snap.get("threads"),
                })

            _rpc("player_command", {"action": "set_volume", "value": 0})
            _record(0)
            for idx in range(cycles):
                clip = media_paths[idx % len(media_paths)]
                _rpc("player_command", {"action": "load", "path": str(clip)})
                time.sleep(0.15)
                _rpc("player_command", {"action": "seek", "position": 1 + (idx % 5)})
                _rpc("player_command", {"action": "toggle_pause"})
                _rpc("player_command", {"action": "toggle_pause"})
                completed_cycles = idx + 1
                if proc.pid != start_pid or proc.poll() is not None:
                    pid_constant = False
                    break
                if idx == 0 or (idx + 1) % 10 == 0 or (idx + 1) == cycles:
                    _record(idx + 1)
            _rpc("player_command", {"action": "stop"})
            time.sleep(2.0)
            _record(completed_cycles)
    except Exception as exc:
        errors.append(str(exc))
        pid_constant = False
    finally:
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=8.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=4.0)
        shutil.rmtree(soak_sandbox, ignore_errors=True)

    elapsed_sec = max(0.001, time.monotonic() - t0)
    rapl_end = read_rapl_snapshot()
    return {
        "mode": "in_process",
        "cycles": completed_cycles,
        "targetCycles": cycles,
        "pid": start_pid,
        "pidConstant": pid_constant,
        "allCompleted": (completed_cycles == cycles) and pid_constant and not errors,
        "elapsedMs": round(elapsed_sec * 1000.0, 1),
        "rssStartMB": round(rss_vals[0], 2) if rss_vals else None,
        "rssPeakMB": round(max(rss_vals), 2) if rss_vals else None,
        "rssEndMB": round(rss_vals[-1], 2) if rss_vals else None,
        "rssDeltaMB": round(rss_vals[-1] - rss_vals[0], 2) if len(rss_vals) >= 2 else 0.0,
        "pssStartMB": round(pss_vals[0], 2) if pss_vals else None,
        "pssPeakMB": round(max(pss_vals), 2) if pss_vals else None,
        "pssEndMB": round(pss_vals[-1], 2) if pss_vals else None,
        "pssDeltaMB": round(pss_vals[-1] - pss_vals[0], 2) if len(pss_vals) >= 2 else 0.0,
        "fdStart": fd_vals[0] if fd_vals else None,
        "fdPeak": max(fd_vals) if fd_vals else None,
        "fdEnd": fd_vals[-1] if fd_vals else None,
        "fdDelta": (fd_vals[-1] - fd_vals[0]) if len(fd_vals) >= 2 else 0,
        "checkpoints": checkpoints,
        "errors": errors,
        "energy": {
            "rapl": compute_rapl_delta(rapl_start, rapl_end, elapsed_sec),
            "powerSupply": summarize_power_supply(psu_samples),
        },
    }


def extract_hw_diagnostics(case_id: str, data: dict[str, Any]) -> dict[str, Any]:
    gpu = data.get("gpu") or {}
    video = data.get("video") or {}
    proc = data.get("process") or {}
    invariants = data.get("invariants") or {}
    caps = data.get("capabilities") or {}
    # Collect Wave 3A VulkanRingInterop & DecodePolicyEngine fields gracefully
    # whether emitted directly on `video`/`gpu` or nested under `ringInterop`/`decodeCaps`.
    ring = video.get("ringInterop") if isinstance(video.get("ringInterop"), dict) else {}

    def vget(key: str, default: Any = None) -> Any:
        if key in video:
            return video[key]
        if key in ring:
            return ring[key]
        return default

    codec_caps: dict[str, Any] = {
        "vulkanVideoCodecs": gpu.get("vulkanVideoCodecs", []),
        "vaapiProfiles": gpu.get("vaapiProfiles", []),
    }
    for extra_key in (
        "vulkanVideoDetails",
        "vulkanVideoCaps",
        "vaapiAvailable",
        "vaapiDriver",
        "vaapiProfileDetails",
        "vaapiCaps",
        "nvdecAvailable",
        "nvdecProfiles",
        "nvdecCaps",
        "v4l2DecodeAvailable",
        "v4l2Profiles",
        "v4l2Caps",
        "decodeCaps",
    ):
        if extra_key in gpu:
            codec_caps[extra_key] = gpu[extra_key]

    return {
        "case": case_id,
        "gpu": {
            "rhiBackend": gpu.get("rhiBackend"),
            "renderPath": gpu.get("renderPath"),
            "vulkanDevice": gpu.get("vulkanDevice"),
            "vulkanDeviceType": gpu.get("vulkanDeviceType"),
            "driverId": gpu.get("driverId"),
            "driverVersion": gpu.get("driverVersion"),
            "deviceUuid": gpu.get("deviceUuid"),
            "renderNode": gpu.get("renderNode"),
            "dmabufZeroCopy": gpu.get("dmabufZeroCopy"),
            "dp4aSupported": gpu.get("dp4aSupported"),
            "isSoftwareRasterizer": gpu.get("isSoftwareRasterizer"),
        },
        "vulkanRingInterop": {
            "interopSyncMode": vget("interopSyncMode"),
            "fboCopiesPerFrame": vget("fboCopiesPerFrame"),
            "ringSlotCount": vget("ringSlotCount"),
            "busyBackpressureCount": vget("busyBackpressureCount"),
            "fenceTimeoutCount": vget("fenceTimeoutCount"),
            "deviceLostCount": vget("deviceLostCount"),
            "retiredFrameSeq": vget("retiredFrameSeq"),
            "zeroCopyScanout": vget("zeroCopyScanout"),
            "sharedGpuFrames": vget("sharedGpuFrames"),
            "surfaceReady": vget("surfaceReady"),
            "surfacePixelFormat": vget("surfacePixelFormat"),
            "interopFallbackReason": vget("interopFallbackReason"),
            "zeroGlFinishStall": invariants.get("zeroGlFinishStall"),
            "renderedFrames": vget("renderedFrames"),
            "reusedRenderFrames": vget("reusedRenderFrames"),
            "renderFailures": vget("renderFailures"),
            "p50FrameMs": vget("p50FrameMs"),
            "p99FrameMs": vget("p99FrameMs"),
            "maxFrameMs": vget("maxFrameMs"),
        },
        "decodePolicy": {
            "requestedTier": vget("requestedTier"),
            "activeTier": vget("activeTier"),
            "hwdecSelected": vget("hwdecSelected"),
            "hwdecActive": vget("hwdecActive"),
            "codec": vget("codec"),
            "pixFmt": vget("pixFmt"),
            "bitDepth": vget("bitDepth"),
            "hdrFormat": vget("hdrFormat"),
            "fallbackReason": vget("fallbackReason"),
            "fallbackEvents": vget("fallbackEvents", []),
            "perCodecCaps": codec_caps,
        },
        "process": {
            "rssMB": proc.get("rssMB"),
            "threads": proc.get("threads"),
            "fdCount": proc.get("fdCount"),
            "startupMs": proc.get("startupMs"),
            "firstFrameMs": proc.get("firstFrameMs"),
            "qmlErrorCount": proc.get("qmlErrorCount"),
        },
        "capabilityStates": {
            k: (v.get("state") if isinstance(v, dict) else v)
            for k, v in caps.items()
        },
    }


wakeup_probes: list[dict[str, Any]] = []
cycle_probes: list[dict[str, Any]] = []

h264_fixture = fixtures_dir / "h264_sdr_720p30.mkv"
hdr_fixture = fixtures_dir / "hevc_hdr10_10bit.mkv"

native_hdr = None
if check_native_hdr:
    media_path = native_hdr_media if native_hdr_media is not None else hdr_fixture
    input_kind = "local_file" if native_hdr_media is not None else "synthetic_fixture"
    if not media_path.is_file():
        native_hdr = {"passed": False, "inputKind": input_kind, "failures": ["HDR media unavailable"]}
    else:
        probe = run_sampled_probe("native_hdr", "hdr", media_path, playback_ms, native_vulkan=True)
        pipeline = load_pipeline_report(Path(probe["pipelineJson"])) if probe["pipelineJson"] else {}
        video = report_section(pipeline, "video")
        engine = report_section(video, "nativeEngine")
        details = report_section(engine, "details")
        render_settings = report_section(engine, "renderSettings")
        playback = report_section(engine, "playback")
        decoder = report_section(playback, "videoDecoder")
        source_color = report_section(playback, "sourceColor")
        frame_color = report_section(render_settings, "sceneGraphFrameColor")
        bit_depth = video.get("bitDepth")
        frames = playback.get("presentedFrames")
        checks = {
            "player completed with valid diagnostics": probe["exitCode"] == 0
                and not probe["timedOut"] and pipeline.get("schemaVersion") == 1,
            "HDR source detected": video.get("hdrFormat") == "HDR10"
                and type(bit_depth) is int and bit_depth >= 10
                and source_color.get("primaries") == "bt2020"
                and source_color.get("transfer") == "smpte2084",
            "presented frame has BT.2020 PQ labels": frame_color.get("primaries") == "bt2020"
                and frame_color.get("transfer") == "smpte2084"
                and frame_color.get("matrix") == "bt2020nc",
            "native Vulkan engine presented without fallback": video.get("engine") == "libplacebo_native"
                and engine.get("active") is True and engine.get("selected") is True
                and details.get("backend") == "libplacebo_vulkan" and engine.get("fallbackReason") == ""
                and render_settings.get("sceneGraphEngine") == "libplacebo_native"
                and video.get("interopSyncMode") == "shared_vulkan_queue"
                and type(frames) is int and frames > 0,
            "hardware GPU confirmed": details.get("hardwareDevice") is True
                and details.get("softwareDevice") is False,
            "current decode path documented": playback.get("cpuDecode") is True
                and decoder.get("mode") == "software"
                and isinstance(decoder.get("name"), str) and bool(decoder["name"])
                and isinstance(decoder.get("hardwareConfigs"), list),
            "native SDR output confirmed": playback.get("outputColorSpace") == "rec709_bt1886_100nits_sdr"
                and playback.get("physicalHdrActive") is False,
        }
        native_hdr = {
            "passed": all(checks.values()),
            "inputKind": input_kind,
            "failures": [check for check, passed in checks.items() if not passed],
            "probe": probe,
            "sourceHdrFormat": video.get("hdrFormat"),
            "sourceBitDepth": bit_depth,
            "sourceColor": source_color,
            "sceneGraphFrameColor": frame_color,
            "engine": video.get("engine"),
            "sceneGraphEngine": render_settings.get("sceneGraphEngine"),
            "interopSyncMode": video.get("interopSyncMode"),
            "deviceName": details.get("deviceName"),
            "deviceUuid": details.get("deviceUuid"),
            "hardwareDevice": details.get("hardwareDevice"),
            "softwareDevice": details.get("softwareDevice"),
            "presentedFrames": frames,
            "fallbackReason": engine.get("fallbackReason"),
            "cpuDecode": playback.get("cpuDecode"),
            "videoDecoder": decoder,
            "outputColorSpace": playback.get("outputColorSpace"),
            "physicalHdrActive": playback.get("physicalHdrActive"),
        }

if not skip_wakeup_probe:
    wakeup_probes.append(run_sampled_probe("idle", "probe-only", None, idle_ms))
    if h264_fixture.is_file():
        wakeup_probes.append(run_sampled_probe("playback_h264", "video", h264_fixture, playback_ms))
    if hdr_fixture.is_file():
        wakeup_probes.append(run_sampled_probe("playback_hevc_hdr10", "hdr", hdr_fixture, playback_ms))
    if leak_cycles > 0 and h264_fixture.is_file():
        for idx in range(leak_cycles):
            cycle_probes.append(
                run_sampled_probe(f"cycle_{idx:02d}", "video", h264_fixture, min(800, playback_ms))
            )

in_process_soak: dict[str, Any] | None = None
if in_process_soak_enabled:
    soak_media = [p for p in (h264_fixture, hdr_fixture) if p.is_file()]
    in_process_soak = run_in_process_soak(soak_cycles, soak_media)

# Compute repeated-cycle RSS, FD, and context-switch deltas
cycle_deltas: dict[str, Any] | None = None
if cycle_probes:
    end_rss = [c["rssEndMB"] for c in cycle_probes if c.get("rssEndMB") is not None]
    end_fds = [c["fdEnd"] for c in cycle_probes if c.get("fdEnd") is not None]
    vol_totals = [
        c["voluntaryCtxtSwitches"]["total"]
        for c in cycle_probes
        if c.get("voluntaryCtxtSwitches", {}).get("total") is not None
    ]
    nonvol_totals = [
        c["nonvoluntaryCtxtSwitches"]["total"]
        for c in cycle_probes
        if c.get("nonvoluntaryCtxtSwitches", {}).get("total") is not None
    ]
    cycle_deltas = {
        "cycles": len(cycle_probes),
        "allExitedZero": all(c["exitCode"] == 0 and not c["timedOut"] for c in cycle_probes),
        "rssStartMB": end_rss[0] if end_rss else None,
        "rssEndMB": end_rss[-1] if end_rss else None,
        "rssDeltaMB": round(end_rss[-1] - end_rss[0], 2) if len(end_rss) >= 2 else 0.0,
        "rssMinMB": min(end_rss) if end_rss else None,
        "rssMaxMB": max(end_rss) if end_rss else None,
        "fdStart": end_fds[0] if end_fds else None,
        "fdEnd": end_fds[-1] if end_fds else None,
        "fdDelta": (end_fds[-1] - end_fds[0]) if len(end_fds) >= 2 else 0,
        "fdMin": min(end_fds) if end_fds else None,
        "fdMax": max(end_fds) if end_fds else None,
        "voluntaryCtxtSwitchesMinMax": [min(vol_totals), max(vol_totals)] if vol_totals else None,
        "nonvoluntaryCtxtSwitchesMinMax": [min(nonvol_totals), max(nonvol_totals)] if nonvol_totals else None,
    }

# Only read reports referenced by cases and probes from this invocation.
matrix_report = load_pipeline_report(matrix_json_path)
upscale_shader_regression = matrix_report.get("upscaleShaderRegression")
json_files = {case["json_path"] for case in matrix_report.get("results", []) if case.get("json_path")}
sampled_probes = wakeup_probes + cycle_probes
if native_hdr and "probe" in native_hdr:
    sampled_probes.append(native_hdr["probe"])
json_files.update(probe["pipelineJson"] for probe in sampled_probes if probe["pipelineJson"])
hw_cases: list[dict[str, Any]] = []
for jf in sorted(json_files):
    p = Path(jf)
    try:
        data = load_pipeline_report(p)
        if data.get("schemaVersion") == 1:
            hw_cases.append(extract_hw_diagnostics(p.stem, data))
    except (AttributeError, TypeError) as error:
        print(f"Invalid pipeline diagnostics in {p}: {error}", file=sys.stderr)

any_sw = any(bool((c.get("gpu") or {}).get("isSoftwareRasterizer")) for c in hw_cases)
any_sw_decode = any(
    (c.get("decodePolicy") or {}).get("hwdecActive") is False
    for c in hw_cases
    if (c.get("decodePolicy") or {}).get("hwdecActive") is not None
)

power_phases: dict[str, Any] = {}
for w in wakeup_probes:
    energy = w.get("energy") or {}
    rapl = energy.get("rapl") or {}
    psu = energy.get("powerSupply") or {}
    phase_status = "ok" if (rapl.get("status") == "ok" or psu.get("status") == "ok") else "unavailable"
    power_phases[w["name"]] = {
        "status": phase_status,
        "duration_s": round(float(w["elapsedMs"]) / 1000.0, 3) if w.get("elapsedMs") is not None else None,
        "rapl_joules": rapl.get("joules"),
        "rapl_avg_watts": rapl.get("avgWatts"),
        "power_supply_avg_watts": psu.get("avgWatts"),
        "voluntary_ctxt_per_sec": (w.get("voluntaryCtxtSwitches") or {}).get("steadyPerSec"),
        "rss_peak_mb": w.get("rssPeakMB"),
        "pss_peak_mb": w.get("pssPeakMB"),
        "fd_peak": w.get("fdPeak"),
    }

rapl_any_ok = any((w.get("energy") or {}).get("rapl", {}).get("status") == "ok" for w in wakeup_probes)
psu_any_ok = any((w.get("energy") or {}).get("powerSupply", {}).get("status") == "ok" for w in wakeup_probes)
rapl_reason = None if rapl_any_ok else (
    next(((w.get("energy") or {}).get("rapl", {}).get("reason") for w in wakeup_probes if (w.get("energy") or {}).get("rapl", {}).get("reason")), None)
    or host_info.get("raplReason")
    or "RAPL unavailable"
)
psu_reason = None if psu_any_ok else (
    next(((w.get("energy") or {}).get("powerSupply", {}).get("reason") for w in wakeup_probes if (w.get("energy") or {}).get("powerSupply", {}).get("reason")), None)
    or host_info.get("powerSupplyReason")
    or "power_supply unavailable"
)
cert_eligible = (not any_sw) and (not any_sw_decode) and (rapl_any_ok or psu_any_ok)
cert_note = (
    "Hardware GPU + readable power telemetry observed."
    if cert_eligible
    else "Not eligible for physical wattage certification (software rasterizer, software decode, or unreadable power sensors)."
)
power_telemetry = {
    "raplAvailable": rapl_any_ok,
    "raplReason": rapl_reason,
    "powerSupplyAvailable": psu_any_ok,
    "powerSupplyReason": psu_reason,
    "certificationEligible": cert_eligible,
    "certificationNote": cert_note,
    "phases": power_phases,
}

bench_host = dict(host_info.get("benchmarkHost") or collect_host_metadata())
if hw_cases:
    g0 = hw_cases[0].get("gpu") or {}
    if g0.get("vulkanDevice"):
        bench_host["gpu_device"] = str(g0["vulkanDevice"])
    if g0.get("rhiBackend"):
        bench_host["renderer"] = str(g0["rhiBackend"])
    if "isSoftwareRasterizer" in g0 and g0["isSoftwareRasterizer"] is not None:
        bench_host["is_software_rasterizer"] = bool(g0["isSoftwareRasterizer"])
if any_sw:
    bench_host["is_software_rasterizer"] = True
bench_host["software_decode"] = any_sw_decode if hw_cases else None

soak_metric = None
if in_process_soak is not None:
    soak_metric = {
        "mode": in_process_soak.get("mode", "in_process"),
        "cycles": in_process_soak.get("cycles"),
        "pid_constant": in_process_soak.get("pidConstant"),
        "rss_start_mb": in_process_soak.get("rssStartMB"),
        "rss_peak_mb": in_process_soak.get("rssPeakMB"),
        "rss_end_mb": in_process_soak.get("rssEndMB"),
        "rss_delta_mb": in_process_soak.get("rssDeltaMB"),
        "pss_start_mb": in_process_soak.get("pssStartMB"),
        "pss_peak_mb": in_process_soak.get("pssPeakMB"),
        "pss_end_mb": in_process_soak.get("pssEndMB"),
        "pss_delta_mb": in_process_soak.get("pssDeltaMB"),
        "fd_start": in_process_soak.get("fdStart"),
        "fd_peak": in_process_soak.get("fdPeak"),
        "fd_end": in_process_soak.get("fdEnd"),
        "fd_delta": in_process_soak.get("fdDelta"),
        "checkpoints": in_process_soak.get("checkpoints") or [],
    }
elif cycle_deltas is not None:
    soak_metric = {
        "mode": "multi_process",
        "cycles": cycle_deltas.get("cycles"),
        "pid_constant": False,
        "rss_start_mb": cycle_deltas.get("rssStartMB"),
        "rss_peak_mb": cycle_deltas.get("rssMaxMB"),
        "rss_end_mb": cycle_deltas.get("rssEndMB"),
        "rss_delta_mb": cycle_deltas.get("rssDeltaMB"),
        "fd_start": cycle_deltas.get("fdStart"),
        "fd_peak": cycle_deltas.get("fdMax"),
        "fd_end": cycle_deltas.get("fdEnd"),
        "fd_delta": cycle_deltas.get("fdDelta"),
        "checkpoints": [],
    }

hil_baseline_doc = {
    "schema_version": SCHEMA_VERSION,
    "harness": "luma_hil",
    "template": False,
    "captured_at": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
    "git_commit": detect_git_commit(root_dir),
    "host": bench_host,
    "metrics": {
        "soak": soak_metric,
        "power": {
            "rapl_available": rapl_any_ok,
            "rapl_reason": rapl_reason,
            "power_supply_available": psu_any_ok,
            "power_supply_reason": psu_reason,
            "certification_eligible": cert_eligible,
            "certification_note": cert_note,
            "phases": power_phases,
        },
    },
    "thresholds": thresholds,
    "notes": [
        "Generated by scripts/luma-hil-check.sh.",
        "RAPL and power_supply metrics degrade to unavailable without failing when kernel permissions are absent.",
    ],
}

if write_baseline_path is not None:
    b_errs = validate_benchmark_document(hil_baseline_doc)
    if b_errs:
        print(f"WARNING: generated HIL baseline had schema validation issues: {b_errs}", file=sys.stderr)
    write_baseline_path.parent.mkdir(parents=True, exist_ok=True)
    write_baseline_path.write_text(json.dumps(hil_baseline_doc, indent=2) + "\n", encoding="utf-8")
    print(f"[INFO] Wrote HIL benchmark baseline to {write_baseline_path}")

baseline_comparison: dict[str, Any] | None = None
compare_rc = 0
if compare_baseline_path is not None:
    try:
        ref_doc = json.loads(compare_baseline_path.read_text(encoding="utf-8"))
        baseline_comparison = compare_benchmarks(
            hil_baseline_doc,
            ref_doc,
            thresholds=thresholds,
            allow_host_mismatch=allow_host_mismatch,
        )
        print(format_comparison_text(baseline_comparison))
        compare_rc = int(baseline_comparison["exit_code"])
    except Exception as exc:
        baseline_comparison = {"passed": False, "error": str(exc), "exit_code": 2}
        print(f"ERROR: HIL baseline comparison failed: {exc}", file=sys.stderr)
        compare_rc = 2

evidence = {
    "schemaVersion": 1,
    "host": host_info,
    "softwareRasterizerObserved": any_sw,
    "upscaleShaderRegression": upscale_shader_regression,
    "wakeupProbes": wakeup_probes,
    "repeatedCycleDelta": cycle_deltas,
    "inProcessSoak": in_process_soak,
    "powerTelemetry": power_telemetry,
    "hardwareDiagnostics": hw_cases,
}
if native_hdr is not None:
    evidence["nativeHdrPlayback"] = native_hdr
if baseline_comparison is not None:
    evidence["baselineComparison"] = baseline_comparison
evidence_json_path.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")


def fmt(val: Any) -> str:
    if val is None or val == "":
        return "n/a"
    if isinstance(val, bool):
        return "true" if val else "false"
    return str(val)


md_lines = [
    "",
    "### Hardware-In-the-Loop (HIL) Extended Evidence",
    "",
    f"- **Host**: `{host_info.get('uname', 'unknown')}` | **Desktop**: `{host_info.get('desktop', 'unknown')}` (`{host_info.get('sessionType', 'unknown')}`)",
    f"- **PipeWire**: `{host_info.get('pipewireVersion') or 'unavailable'}` (socket={fmt(host_info.get('pipewireSocketExists'))})",
    f"- **DRM Render Nodes**: `{', '.join(host_info.get('drmRenderNodes') or []) or 'none'}`",
    f"- **Software Rasterizer Observed**: `{fmt(any_sw)}`",
    "",
]

if native_hdr is not None:
    md_lines.extend([
        "#### Experimental Vulkan Engine and HDR Source Playback",
        "",
        f"- **Passed**: {fmt(native_hdr['passed'])}",
        f"- **Input**: {fmt(native_hdr['inputKind'])}",
        f"- **Device**: {fmt(native_hdr.get('deviceName'))}",
        f"- **Hardware GPU**: {fmt(native_hdr.get('hardwareDevice'))}",
        f"- **Interop synchronization**: {fmt(native_hdr.get('interopSyncMode'))}",
        f"- **Presented frames**: {fmt(native_hdr.get('presentedFrames'))}",
        f"- **Output color space**: {fmt(native_hdr.get('outputColorSpace'))}",
    ])
    md_lines.extend(f"- Failed check: {check}" for check in native_hdr["failures"])
    md_lines.append("")

if wakeup_probes:
    md_lines.extend([
        "#### Idle & Playback Context Switches, RSS/PSS, FD & Power Telemetry",
        "",
        "| Phase | Exit | Elapsed (ms) | Vol Ctxt Sw (total / steady/s) | Nonvol Ctxt Sw (total / steady/s) | RSS Peak/End (MB) | PSS Peak/End (MB) | FDs Peak/End | RAPL (J / avg W) | Power Supply (avg W) |",
        "|---|---:|---:|---|---|---|---|---|---|---|",
    ])
    for w in wakeup_probes:
        vol = w.get("voluntaryCtxtSwitches") or {}
        nvol = w.get("nonvoluntaryCtxtSwitches") or {}
        energy = w.get("energy") or {}
        rapl = energy.get("rapl") or {}
        psu = energy.get("powerSupply") or {}
        rapl_cell = (
            f"{fmt(rapl.get('joules'))} J / {fmt(rapl.get('avgWatts'))} W"
            if rapl.get("status") == "ok"
            else "unavailable"
        )
        psu_cell = f"{fmt(psu.get('avgWatts'))} W" if psu.get("status") == "ok" else "unavailable"
        md_lines.append(
            f"| `{w['name']}` | {w['exitCode']} | {w['elapsedMs']} | "
            f"{fmt(vol.get('total'))} ({fmt(vol.get('steadyPerSec'))}/s) | "
            f"{fmt(nvol.get('total'))} ({fmt(nvol.get('steadyPerSec'))}/s) | "
            f"{fmt(w.get('rssPeakMB'))} / {fmt(w.get('rssEndMB'))} | "
            f"{fmt(w.get('pssPeakMB'))} / {fmt(w.get('pssEndMB'))} | "
            f"{fmt(w.get('fdPeak'))} / {fmt(w.get('fdEnd'))} | "
            f"{rapl_cell} | {psu_cell} |"
        )
    md_lines.extend([
        "",
        f"- **Power Telemetry**: RAPL=`{fmt(rapl_any_ok)}` ({fmt(rapl_reason)}), "
        f"power_supply=`{fmt(psu_any_ok)}` ({fmt(psu_reason)}), "
        f"certificationEligible=`{fmt(cert_eligible)}`",
        "",
    ])

if in_process_soak:
    md_lines.extend([
        f"**In-Process Soak ({in_process_soak.get('cycles')}/{in_process_soak.get('targetCycles')} cycles, pid={fmt(in_process_soak.get('pid'))})**: "
        f"pidConstant=`{fmt(in_process_soak.get('pidConstant'))}`, "
        f"allCompleted=`{fmt(in_process_soak.get('allCompleted'))}`, "
        f"RSS start→peak→end=`{fmt(in_process_soak.get('rssStartMB'))}→{fmt(in_process_soak.get('rssPeakMB'))}→{fmt(in_process_soak.get('rssEndMB'))} MB` "
        f"(Δ `{fmt(in_process_soak.get('rssDeltaMB'))} MB`), "
        f"PSS start→peak→end=`{fmt(in_process_soak.get('pssStartMB'))}→{fmt(in_process_soak.get('pssPeakMB'))}→{fmt(in_process_soak.get('pssEndMB'))} MB` "
        f"(Δ `{fmt(in_process_soak.get('pssDeltaMB'))} MB`), "
        f"FDs start→peak→end=`{fmt(in_process_soak.get('fdStart'))}→{fmt(in_process_soak.get('fdPeak'))}→{fmt(in_process_soak.get('fdEnd'))}` "
        f"(Δ `{fmt(in_process_soak.get('fdDelta'))}`)",
        "",
    ])

if cycle_deltas:
    md_lines.extend([
        f"**Repeated-Cycle Delta ({cycle_deltas['cycles']} cycles)**: "
        f"allExitedZero=`{fmt(cycle_deltas['allExitedZero'])}`, "
        f"RSS start→end=`{fmt(cycle_deltas['rssStartMB'])}→{fmt(cycle_deltas['rssEndMB'])} MB` "
        f"(Δ `{fmt(cycle_deltas['rssDeltaMB'])} MB`, min/max `{fmt(cycle_deltas['rssMinMB'])}/{fmt(cycle_deltas['rssMaxMB'])}`), "
        f"FDs start→end=`{fmt(cycle_deltas['fdStart'])}→{fmt(cycle_deltas['fdEnd'])}` "
        f"(Δ `{fmt(cycle_deltas['fdDelta'])}`, min/max `{fmt(cycle_deltas['fdMin'])}/{fmt(cycle_deltas['fdMax'])}`)",
        "",
    ])

if hw_cases:
    md_lines.extend([
        "#### VulkanRingInterop & DecodePolicyEngine Hardware Diagnostics",
        "",
        "| Case | GPU / Render Path | interopSyncMode | FBO Copies | Ring Slots | Backpressure / Timeouts | ZeroCopy | HwDec (Tier) | Per-Codec Caps |",
        "|---|---|---|---:|---:|---|---|---|---|",
    ])
    for c in hw_cases:
        g = c["gpu"]
        r = c["vulkanRingInterop"]
        d = c["decodePolicy"]
        caps_obj = d.get("perCodecCaps") or {}
        vk_codecs = caps_obj.get("vulkanVideoCodecs") or []
        va_profiles = caps_obj.get("vaapiProfileDetails") or caps_obj.get("vaapiProfiles") or []
        cap_summary = f"vk:{len(vk_codecs)} va:{len(va_profiles)}"
        if "nvdecProfiles" in caps_obj:
            cap_summary += f" nvdec:{len(caps_obj['nvdecProfiles'] or [])}"
        elif "nvdecAvailable" in caps_obj:
            cap_summary += f" nvdec:{fmt(caps_obj['nvdecAvailable'])}"
        if "v4l2Profiles" in caps_obj:
            cap_summary += f" v4l2:{len(caps_obj['v4l2Profiles'] or [])}"
        elif "v4l2DecodeAvailable" in caps_obj:
            cap_summary += f" v4l2:{fmt(caps_obj['v4l2DecodeAvailable'])}"
        md_lines.append(
            f"| `{c['case']}` | `{fmt(g.get('vulkanDevice'))}` / `{fmt(g.get('renderPath'))}` | "
            f"`{fmt(r.get('interopSyncMode'))}` | {fmt(r.get('fboCopiesPerFrame'))} | "
            f"{fmt(r.get('ringSlotCount'))} | {fmt(r.get('busyBackpressureCount'))} / {fmt(r.get('fenceTimeoutCount'))} | "
            f"`{fmt(r.get('zeroCopyScanout'))}` | `{fmt(d.get('hwdecActive'))}` (T{fmt(d.get('activeTier'))}) | `{cap_summary}` |"
        )
    md_lines.append("")

if baseline_comparison is not None:
    md_lines.append(format_comparison_markdown(baseline_comparison))

existing = summary_md_path.read_text(encoding="utf-8") if summary_md_path.is_file() else ""
summary_md_path.write_text(existing + "\n".join(md_lines) + "\n", encoding="utf-8")

# Fail if any dedicated wakeup probe crashed or timed out
probe_failed = any(
    (p["exitCode"] != 0 or p["timedOut"]) for p in (wakeup_probes + cycle_probes)
)
soak_failed = in_process_soak is not None and not in_process_soak.get("allCompleted", False)
native_hdr_failed = native_hdr is not None and not native_hdr["passed"]
upscale_failed = isinstance(upscale_shader_regression, dict) and not bool(upscale_shader_regression.get("passed"))
if compare_rc != 0:
    sys.exit(compare_rc)
sys.exit(1 if probe_failed or soak_failed or native_hdr_failed or upscale_failed else 0)
PY
PROBE_RC=$?
set -e

if [[ -f "${SUMMARY_MD}" ]]; then
    echo ""
    cat "${SUMMARY_MD}"
fi

if [[ -n "${GITHUB_STEP_SUMMARY:-}" && -f "${SUMMARY_MD}" ]]; then
    cat "${SUMMARY_MD}" >> "${GITHUB_STEP_SUMMARY}"
fi

echo "[INFO] Full HIL scorecard saved in:       ${SUMMARY_MD}"
echo "[INFO] Extended hardware evidence JSON:   ${EVIDENCE_JSON}"

if [[ "${MATRIX_RC}" -ne 0 ]]; then
    exit "${MATRIX_RC}"
fi
exit "${PROBE_RC}"
