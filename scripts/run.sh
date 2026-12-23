#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
HUB_BIN="$ROOT/hub/target/release/luma-hub"
PLAYER_BIN="$ROOT/build/player/luma-cinema"

if [[ ! -x "$HUB_BIN" ]] || [[ ! -x "$PLAYER_BIN" ]]; then
    echo "Binaries not built yet. Run:"
    echo "  cmake -S $ROOT -B $ROOT/build -G Ninja && cmake --build $ROOT/build -j"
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

SOCK_PATH="${XDG_RUNTIME_DIR:-/tmp}/lumacinema-hub.sock"
if ! [[ -S "$SOCK_PATH" ]] || ! pgrep -x luma-hub >/dev/null 2>&1; then
    "$HUB_BIN" >"${XDG_RUNTIME_DIR:-/tmp}/luma-hub.log" 2>&1 &
    HUB_PID=$!
    sleep 0.3
fi

# Do NOT use exec here so trap cleanup runs reliably when luma-cinema exits!
"$PLAYER_BIN" "$@"
