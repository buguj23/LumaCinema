#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
HUB_BIN="$ROOT/hub/target/release/luma-hub"
PLAYER_BIN="$ROOT/build/player/luma-cinema"

if [[ ! -x "$HUB_BIN" ]] || [[ ! -x "$PLAYER_BIN" ]]; then
    echo "Binaries not built yet. Run:"
    echo "  cmake -S $ROOT -B $ROOT/build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build $ROOT/build -j"
    echo "  cargo build --manifest-path $ROOT/hub/Cargo.toml --release"
    exit 1
fi

HUB_PID=""
cleanup() {
    if [[ -n "$HUB_PID" ]] && kill -0 "$HUB_PID" 2>/dev/null; then
        kill "$HUB_PID" 2>/dev/null || true
        wait "$HUB_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT INT TERM

if [[ -n "${XDG_RUNTIME_DIR:-}" && -d "${XDG_RUNTIME_DIR}" ]]; then
    RUN_DIR="${XDG_RUNTIME_DIR}"
else
    RUN_DIR="/tmp/lumacinema-uid-$(id -u)"
    mkdir -p -m 0700 "$RUN_DIR"
    chmod 0700 "$RUN_DIR"
fi

SOCK_PATH="${LUMA_HUB_SOCKET:-${RUN_DIR}/lumacinema-hub.sock}"
if ! [[ -S "$SOCK_PATH" ]] || ! pgrep -u "$(id -u)" -x luma-hub >/dev/null 2>&1; then
    LUMA_HUB_SOCKET="$SOCK_PATH" "$HUB_BIN" >"${RUN_DIR}/luma-hub.log" 2>&1 &
    HUB_PID=$!
    for _ in $(seq 1 60); do
        [[ -S "$SOCK_PATH" ]] && break
        kill -0 "$HUB_PID" 2>/dev/null || break
        sleep 0.05
    done
fi

# Do NOT use exec here so trap cleanup runs reliably when luma-cinema exits!
LUMA_HUB_SOCKET="$SOCK_PATH" "$PLAYER_BIN" "$@"
