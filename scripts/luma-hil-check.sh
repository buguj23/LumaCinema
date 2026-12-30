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
RENDERERS="native"
SKIP_WAKEUP_PROBE=0
CHECK_HOST_ONLY=0
CHECK_NATIVE_HDR=0
NATIVE_HDR_MEDIA=""

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Options:
  --player <path>               Path to luma-cinema binary (default: ${PLAYER_BIN})
  --fixtures-dir <dir>          Cached synthetic media dir (default: ${FIXTURES_DIR})
  --out-dir <dir>               Scorecard & JSON output dir (default: ${OUT_DIR})
  --duration-ms <ms>            Playback duration per matrix fixture (default: ${DURATION_MS})
  --idle-duration-ms <ms>       Idle wakeup probe duration (default: ${IDLE_DURATION_MS})
  --playback-duration-ms <ms>   Playback wakeup probe duration (default: ${PLAYBACK_DURATION_MS})
  --leak-cycles <n>             Repeated load/unload leak-check cycles (default: ${LEAK_CYCLES})
  --renderers <list>            Comma-separated renderers (default: ${RENDERERS})
  --skip-wakeup-probe           Skip dedicated idle/playback /proc wakeup sampling
  --check-native-hdr            Require HDR source playback through the experimental Vulkan engine on a hardware GPU
  --native-hdr-media <file>      Use a readable local HDR10 file for --check-native-hdr (default: synthetic fixture)
  --check-host-only             Record host GPU/Wayland/PipeWire inventory only (no player run)
  -h, --help                    Show this help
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
python3 - "${HOST_JSON}" <<'PY'
import glob
import json
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

out_path = Path(sys.argv[1])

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
for line in vk_summary.splitlines():
    stripped = line.strip()
    if stripped.startswith(("deviceName", "driverName", "driverInfo", "apiVersion", "deviceType")):
        vk_devices.append(stripped)

runtime_dir = os.environ.get("XDG_RUNTIME_DIR", "")
wl_display = os.environ.get("WAYLAND_DISPLAY", "")
pw_socket = str(Path(runtime_dir) / "pipewire-0") if runtime_dir else ""
wl_socket = str(Path(runtime_dir) / wl_display) if (runtime_dir and wl_display) else ""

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
    exit 0
fi

if [[ ! -x "${PLAYER_BIN}" ]]; then
    echo "[ERROR] luma-cinema executable not found at: ${PLAYER_BIN}" >&2
    echo "Build first with: cmake --preset dev && cmake --build --preset dev" >&2
    exit 2
fi

if ! "${PLAYER_BIN}" --help 2>&1 | grep -q -- '--self-test'; then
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
    "${NATIVE_HDR_MEDIA}" <<'PY'
import json
import os
import subprocess
import sys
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
    t0 = time.monotonic()
    timed_out = False
    json_out.unlink(missing_ok=True)
    with log_out.open("w", encoding="utf-8") as log_fh:
        proc = subprocess.Popen(cmd, env=environment, stdout=log_fh, stderr=subprocess.STDOUT)
        deadline = t0 + timeout_sec
        while proc.poll() is None:
            snap = read_proc_snapshot(proc.pid)
            if snap is not None:
                samples.append(snap)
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

    rss_vals = [s["rssMB"] for s in samples if "rssMB" in s]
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
        "fdStart": fd_vals[0] if fd_vals else None,
        "fdPeak": max(fd_vals) if fd_vals else None,
        "fdEnd": fd_vals[-1] if fd_vals else None,
        "pipelineJson": str(json_out) if json_out.is_file() else None,
        "pipelineLoaded": bool(load_pipeline_report(json_out)),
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
evidence = {
    "schemaVersion": 1,
    "host": host_info,
    "softwareRasterizerObserved": any_sw,
    "wakeupProbes": wakeup_probes,
    "repeatedCycleDelta": cycle_deltas,
    "hardwareDiagnostics": hw_cases,
}
if native_hdr is not None:
    evidence["nativeHdrPlayback"] = native_hdr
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
        "#### Idle & Playback Context Switches, RSS & FD Telemetry (`/proc/<pid>/status`)",
        "",
        "| Phase | Exit | Elapsed (ms) | Vol Ctxt Sw (total / steady/s) | Nonvol Ctxt Sw (total / steady/s) | RSS Peak/End (MB) | FDs Peak/End |",
        "|---|---:|---:|---|---|---|---|",
    ])
    for w in wakeup_probes:
        vol = w.get("voluntaryCtxtSwitches") or {}
        nvol = w.get("nonvoluntaryCtxtSwitches") or {}
        md_lines.append(
            f"| `{w['name']}` | {w['exitCode']} | {w['elapsedMs']} | "
            f"{fmt(vol.get('total'))} ({fmt(vol.get('steadyPerSec'))}/s) | "
            f"{fmt(nvol.get('total'))} ({fmt(nvol.get('steadyPerSec'))}/s) | "
            f"{fmt(w.get('rssPeakMB'))} / {fmt(w.get('rssEndMB'))} | "
            f"{fmt(w.get('fdPeak'))} / {fmt(w.get('fdEnd'))} |"
        )
    md_lines.append("")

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

existing = summary_md_path.read_text(encoding="utf-8") if summary_md_path.is_file() else ""
summary_md_path.write_text(existing + "\n".join(md_lines) + "\n", encoding="utf-8")

# Fail if any dedicated wakeup probe crashed or timed out
probe_failed = any(
    (p["exitCode"] != 0 or p["timedOut"]) for p in (wakeup_probes + cycle_probes)
)
native_hdr_failed = native_hdr is not None and not native_hdr["passed"]
sys.exit(1 if probe_failed or native_hdr_failed else 0)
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
