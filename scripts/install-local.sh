#!/usr/bin/env bash
set -euo pipefail
umask 022

# LumaCinema Installer (supports both user-local ~/.local and system-wide /usr/local)
# Installs luma-cinema, luma-hub, shaders, licenses, Freedesktop .desktop, SVG icon,
# AppStream metainfo, and (for non-root user installs) systemd user service for luma-hub.

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PREFIX=""
EXPLICIT_PREFIX=0
WITH_SYSTEMD=1
UNINSTALL=0

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Options:
  --prefix <dir>    Install prefix (default: /usr/local when root, \$HOME/.local otherwise)
  --with-systemd    Enable systemd user service luma-hub.service (default for non-root)
  --no-systemd      Skip installing/enabling systemd user service
  --uninstall       Remove installed binaries, shaders, licenses, desktop files, and systemd unit
  -h, --help        Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --prefix)
            if [[ $# -lt 2 || -z "$2" || "$2" == -* ]]; then
                echo "Error: --prefix requires a directory argument" >&2
                usage >&2
                exit 1
            fi
            PREFIX="$2"
            EXPLICIT_PREFIX=1
            shift 2
            ;;
        --with-systemd)
            WITH_SYSTEMD=1
            shift
            ;;
        --no-systemd)
            WITH_SYSTEMD=0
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

if [[ "$EXPLICIT_PREFIX" -eq 0 ]]; then
    if [[ "${EUID:-$(id -u)}" -eq 0 ]]; then
        PREFIX="/usr/local"
    else
        PREFIX="${HOME}/.local"
    fi
fi

SERVICE_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
SERVICE_FILE="${SERVICE_DIR}/luma-hub.service"

if [[ "$UNINSTALL" -eq 1 ]]; then
    if [[ "${EUID:-$(id -u)}" -ne 0 && -f "$SERVICE_FILE" ]] && command -v systemctl >/dev/null 2>&1; then
        systemctl --user disable --now luma-hub.service 2>/dev/null || true
        rm -f "$SERVICE_FILE"
        systemctl --user daemon-reload 2>/dev/null || true
    fi
    rm -rf "${PREFIX}/share/lumacinema" "${PREFIX}/share/licenses/lumacinema"
    rm -f \
        "${PREFIX}/bin/luma-cinema" \
        "${PREFIX}/bin/luma-hub" \
        "${PREFIX}/share/applications/io.github.buguj23.LumaCinema.desktop" \
        "${PREFIX}/share/icons/hicolor/scalable/apps/io.github.buguj23.LumaCinema.svg" \
        "${PREFIX}/share/metainfo/io.github.buguj23.LumaCinema.metainfo.xml"
    command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "${PREFIX}/share/applications" 2>/dev/null || true
    command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "${PREFIX}/share/icons/hicolor" 2>/dev/null || true
    echo "[OK] LumaCinema uninstalled from ${PREFIX}"
    exit 0
fi

BUILD_DIR="${ROOT_DIR}/build"
HUB_BIN="${ROOT_DIR}/hub/target/release/luma-hub"

if [[ ! -x "${BUILD_DIR}/player/luma-cinema" || ! -x "${HUB_BIN}" ]]; then
    if [[ "${EUID:-$(id -u)}" -eq 0 && -n "${SUDO_USER:-}" ]]; then
        echo "Error: Please build as your normal user before running sudo $0:" >&2
        echo "  cmake -S ${ROOT_DIR} -B ${BUILD_DIR} -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build ${BUILD_DIR} -j" >&2
        echo "  cargo build --release --manifest-path ${ROOT_DIR}/hub/Cargo.toml" >&2
        exit 1
    fi
fi

if [[ ! -x "${BUILD_DIR}/player/luma-cinema" ]]; then
    echo "[INFO] Building C++ player (RelWithDebInfo)..."
    if command -v ninja >/dev/null 2>&1; then
        cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
    else
        cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" -DCMAKE_BUILD_TYPE=RelWithDebInfo
    fi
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
    if [[ "${EUID:-$(id -u)}" -eq 0 ]]; then
        echo "[INFO] Installed system-wide to ${PREFIX}. To enable the background hub for your user, run:"
        echo "       systemctl --user enable --now luma-hub.service (or re-run without sudo to write user unit)"
    else
        mkdir -p "${SERVICE_DIR}" "${HOME}/.local/share/lumacinema" "${HOME}/.config/lumacinema" "${HOME}/.cache/lumacinema"
        cat > "${SERVICE_FILE}" <<EOF
[Unit]
Description=LumaCinema Media Hub Daemon
After=graphical-session.target
PartOf=graphical-session.target

[Service]
Type=notify
ExecStart=${PREFIX}/bin/luma-hub
Restart=on-failure
RestartSec=2
MemoryHigh=384M
MemoryMax=768M
ProtectSystem=strict
PrivateTmp=yes
NoNewPrivileges=yes
ReadWritePaths=-%h/.local/share/lumacinema -%h/.config/lumacinema -%h/.cache/lumacinema %t

[Install]
WantedBy=graphical-session.target
EOF
        if command -v systemctl >/dev/null 2>&1; then
            systemctl --user daemon-reload || true
            systemctl --user enable --now luma-hub.service || true
            echo "[OK] Enabled systemd user service: luma-hub.service"
        fi
    fi
fi

echo "[OK] LumaCinema installed cleanly into ${PREFIX}"
echo "     Ensure ${PREFIX}/bin is in your PATH, then launch 'luma-cinema' or find it in your app launcher."
