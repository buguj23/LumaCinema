#!/usr/bin/env bash
set -euo pipefail

# LumaCinema Layer-2 Hardware-In-the-Loop (HIL) Verification Script
# Runs the exact same `--self-test --dump-pipeline-json` (schemaVersion: 1) scorecard
# on any real Linux GPU/Wayland/X11/PipeWire/ALSA workstation or self-hosted GPU runner.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PLAYER_BIN="${LUMA_PLAYER_BIN:-${ROOT_DIR}/build/player/luma-cinema}"
FIXTURES_DIR="${XDG_CACHE_HOME:-${HOME}/.cache}/luma-hil-fixtures"
OUT_DIR="${ROOT_DIR}/tests/artifacts/hil-$(date +%Y%m%d-%H%M%S)"
DURATION_MS=1500
LEAK_CYCLES=3
RENDERERS="native"

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Options:
  --player <path>        Path to luma-cinema binary (default: ${PLAYER_BIN})
  --fixtures-dir <dir>   Cached synthetic media dir (default: ${FIXTURES_DIR})
  --out-dir <dir>        Scorecard & JSON output dir (default: ${OUT_DIR})
  --duration-ms <ms>     Playback duration per fixture (default: ${DURATION_MS})
  --leak-cycles <n>      Repeated load/unload leak-check cycles (default: ${LEAK_CYCLES})
  --renderers <list>     Comma-separated renderers (default: ${RENDERERS})
  -h, --help             Show this help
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
        --leak-cycles)
            LEAK_CYCLES="$2"
            shift 2
            ;;
        --renderers)
            RENDERERS="$2"
            shift 2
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

if [[ ! -x "$PLAYER_BIN" ]]; then
    echo "[ERROR] luma-cinema executable not found at: ${PLAYER_BIN}" >&2
    echo "Build first with: cmake --preset dev && cmake --build --preset dev" >&2
    exit 2
fi

if ! command -v ffmpeg >/dev/null 2>&1; then
    echo "[ERROR] ffmpeg is required to generate synthetic HIL fixtures" >&2
    exit 2
fi

mkdir -p "$OUT_DIR"

echo "[INFO] LumaCinema HIL Check"
echo "       Host:       $(uname -srm)"
echo "       Desktop:    ${XDG_CURRENT_DESKTOP:-unknown} (${XDG_SESSION_TYPE:-unknown})"
echo "       Display:    WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-<unset>} DISPLAY=${DISPLAY:-<unset>}"
echo "       Player:     ${PLAYER_BIN}"
echo "       Output Dir: ${OUT_DIR}"

SUMMARY_MD="${OUT_DIR}/hil_scorecard.md"
set +e
python3 "${ROOT_DIR}/tests/headless_matrix.py" \
    --compositor current-session \
    --player "$PLAYER_BIN" \
    --fixtures-dir "$FIXTURES_DIR" \
    --out-dir "$OUT_DIR" \
    --renderers "$RENDERERS" \
    --duration-ms "$DURATION_MS" \
    --leak-cycles "$LEAK_CYCLES" \
    --no-dbus-isolation \
    --summary-md "$SUMMARY_MD"
RC=$?
set -e

if [[ -f "$SUMMARY_MD" ]]; then
    echo ""
    cat "$SUMMARY_MD"
fi

if [[ -n "${GITHUB_STEP_SUMMARY:-}" && -f "$SUMMARY_MD" ]]; then
    cat "$SUMMARY_MD" >> "$GITHUB_STEP_SUMMARY"
fi

echo "[INFO] Full HIL telemetry saved in: ${OUT_DIR}"
exit "$RC"
