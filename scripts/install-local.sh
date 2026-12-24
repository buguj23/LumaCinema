#!/usr/bin/env bash
set -euo pipefail

# LumaCinema User-Local Installer (no root required)
# Installs luma-cinema, luma-hub, shaders, Freedesktop .desktop, SVG icon, AppStream metainfo,
# and optionally registers a systemd user service for luma-hub.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PREFIX="${HOME}/.local"
WITH_SYSTEMD=0
UNINSTALL=0

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Options:
  --prefix <dir>    Install prefix (default: \$HOME/.local)
  --with-systemd    Install and enable ~/.config/systemd/user/luma-hub.service
  --uninstall       Remove installed binaries, desktop files, and systemd unit
  -h, --help        Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --prefix)
            PREFIX="$2"
            shift 2
            ;;
        --with-systemd)
            WITH_SYSTEMD=1
            shift
            ;;
        --uninstall)
            UNINSTALL=1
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

SERVICE_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
SERVICE_FILE="${SERVICE_DIR}/luma-hub.service"

if [[ "$UNINSTALL" -eq 1 ]]; then
    if [[ -f "$SERVICE_FILE" ]] && command -v systemctl >/dev/null 2>&1; then
        systemctl --user disable --now luma-hub.service 2>/dev/null || true
        rm -f "$SERVICE_FILE"
        systemctl --user daemon-reload 2>/dev/null || true
    fi
    rm -f \
        "${PREFIX}/bin/luma-cinema" \
        "${PREFIX}/bin/luma-hub" \
        "${PREFIX}/share/lumacinema/shaders/luma_direct_pipeline.glsl" \
        "${PREFIX}/share/applications/io.lumacinema.LumaCinema.desktop" \
        "${PREFIX}/share/icons/hicolor/scalable/apps/io.lumacinema.LumaCinema.svg" \
        "${PREFIX}/share/metainfo/io.lumacinema.LumaCinema.metainfo.xml"
    command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "${PREFIX}/share/applications" 2>/dev/null || true
    command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${PREFIX}/share/icons/hicolor" 2>/dev/null || true
    echo "[OK] LumaCinema uninstalled from ${PREFIX}"
    exit 0
fi

BUILD_DIR="${ROOT_DIR}/build"
HUB_BIN="${ROOT_DIR}/hub/target/release/luma-hub"

if [[ ! -x "${BUILD_DIR}/player/luma-cinema" ]]; then
    echo "[INFO] Building C++ player..."
    cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" -DCMAKE_BUILD_TYPE=Release
    cmake --build "${BUILD_DIR}" -j"$(nproc)"
fi

if [[ ! -x "${HUB_BIN}" ]]; then
    echo "[INFO] Building Rust luma-hub (release)..."
    cargo build --release --manifest-path "${ROOT_DIR}/hub/Cargo.toml"
fi

echo "[INFO] Installing LumaCinema to ${PREFIX}..."
cmake --install "${BUILD_DIR}" --prefix "${PREFIX}"
install -Dm755 "${HUB_BIN}" "${PREFIX}/bin/luma-hub"

if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "${PREFIX}/share/applications" 2>/dev/null || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -f -t "${PREFIX}/share/icons/hicolor" 2>/dev/null || true
fi

if [[ "$WITH_SYSTEMD" -eq 1 ]]; then
    mkdir -p "${SERVICE_DIR}"
    cat > "${SERVICE_FILE}" <<EOF
[Unit]
Description=LumaCinema Media Hub Daemon
After=graphical-session.target

[Service]
Type=simple
ExecStart=${PREFIX}/bin/luma-hub
Restart=on-failure
RestartSec=2

[Install]
WantedBy=default.target
EOF
    if command -v systemctl >/dev/null 2>&1; then
        systemctl --user daemon-reload
        systemctl --user enable --now luma-hub.service
        echo "[OK] Enabled systemd user service: luma-hub.service"
    fi
fi

echo "[OK] LumaCinema installed cleanly into ${PREFIX}"
echo "     Ensure ${PREFIX}/bin is in your PATH, then launch 'luma-cinema' or find it in your app launcher."
