#!/usr/bin/env bash
set -euo pipefail

# Reproducible native Debian / Ubuntu (.deb) package builder for LumaCinema.
# Packages:
#   - /usr/bin/luma-cinema (built via CMake)
#   - /usr/bin/luma-hub (built via Cargo)
#   - /usr/libexec/lumacinema/luma-camilladsp (optional bundled CamillaDSP companion)
#   - /usr/share/lumacinema/shaders/**, .desktop, SVG icon, AppStream metainfo, licenses
#   - /usr/lib/systemd/user/luma-hub.service
#
# Uses dpkg-shlibdeps when available so package dependencies match the exact target distro
# (Debian 13 trixie, Ubuntu 24.04 noble, Ubuntu 26.04 resolute, etc.).

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build"
HUB_BIN="${ROOT_DIR}/hub/target/release/luma-hub"
CAMILLADSP_BIN="${LUMA_CAMILLADSP_BIN:-}"
OUT_DIR="${ROOT_DIR}/dist"
VERSION="${LUMA_VERSION:-}"
DISTRO_TAG="${LUMA_DISTRO_TAG:-}"
ARCH="$(dpkg --print-architecture)"
BUNDLE_QT_DIR=""

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Options:
  --build-dir <dir>        CMake build directory (default: ${BUILD_DIR})
  --hub-bin <path>         Path to release luma-hub binary (default: ${HUB_BIN})
  --camilladsp-bin <path>  Optional bundled camilladsp binary to install as luma-camilladsp
  --bundle-qt-dir <dir>    Optional private Qt prefix (e.g. Ubuntu 24.04 Qt 6.7) installed under /usr/lib/lumacinema/qt6
  --version <ver>          Package version (default: parsed from CMakeLists.txt)
  --distro-tag <tag>       Suffix tag for filename (e.g. debian13, ubuntu2404)
  --out-dir <dir>          Output directory for .deb (default: ${OUT_DIR})
  -h, --help               Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-dir) BUILD_DIR="$2"; shift 2 ;;
        --hub-bin) HUB_BIN="$2"; shift 2 ;;
        --camilladsp-bin) CAMILLADSP_BIN="$2"; shift 2 ;;
        --bundle-qt-dir) BUNDLE_QT_DIR="$2"; shift 2 ;;
        --version) VERSION="$2"; shift 2 ;;
        --distro-tag) DISTRO_TAG="$2"; shift 2 ;;
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage >&2; exit 1 ;;
    esac
done

if [[ -z "$VERSION" ]]; then
    VERSION="$(sed -n 's/^project(LumaCinema VERSION \([0-9][0-9.]*\).*/\1/p' "${ROOT_DIR}/CMakeLists.txt" | head -n 1)"
    VERSION="${VERSION:-0.7.0}"
fi

if [[ ! -x "${BUILD_DIR}/player/luma-cinema" ]]; then
    echo "[ERROR] Missing compiled player binary: ${BUILD_DIR}/player/luma-cinema" >&2
    exit 1
fi
if [[ ! -x "${HUB_BIN}" ]]; then
    echo "[ERROR] Missing compiled luma-hub binary: ${HUB_BIN}" >&2
    exit 1
fi

STAGE_ROOT="$(mktemp -d -t luma-deb-stage.XXXXXX)"
trap 'rm -rf "$STAGE_ROOT"' EXIT

PKG_ROOT="${STAGE_ROOT}/pkg"
mkdir -p "${PKG_ROOT}/DEBIAN" "${PKG_ROOT}/usr/lib/systemd/user"

# 1. Install player, shaders, desktop, icon, metainfo, licenses via CMake
DESTDIR="${PKG_ROOT}" cmake --install "${BUILD_DIR}" --prefix /usr

# 2. Install Rust luma-hub companion daemon & systemd user unit
install -Dm0755 "${HUB_BIN}" "${PKG_ROOT}/usr/bin/luma-hub"
sed 's|@BINDIR@|/usr/bin|g' "${ROOT_DIR}/packaging/luma-hub.service.in" \
    > "${PKG_ROOT}/usr/lib/systemd/user/luma-hub.service"
chmod 0644 "${PKG_ROOT}/usr/lib/systemd/user/luma-hub.service"

# 3. Optional bundled CamillaDSP companion binary
if [[ -n "${CAMILLADSP_BIN}" && -x "${CAMILLADSP_BIN}" ]]; then
    install -Dm0755 "${CAMILLADSP_BIN}" "${PKG_ROOT}/usr/libexec/lumacinema/luma-camilladsp"
    for notice in LICENSE_MPL2.0.txt LICENSE_GLPv3.txt SOURCE.txt; do
        notice_path="$(dirname "${CAMILLADSP_BIN}")/$notice"
        if [[ -f "$notice_path" ]]; then
            install -Dm0644 "$notice_path" "${PKG_ROOT}/usr/share/doc/lumacinema/camilladsp/$notice"
        else
            echo "[WARNING] Missing CamillaDSP notice: $notice" >&2
        fi
    done
fi

# 4. Optional private Qt runtime bundle (e.g. Ubuntu 24.04 where apt only ships Qt 6.4)
EXTRA_SHLIB_DIRS=()
if [[ -n "${BUNDLE_QT_DIR}" && -d "${BUNDLE_QT_DIR}" ]]; then
    QT_DST="${PKG_ROOT}/usr/lib/lumacinema/qt6"
    mkdir -p "${QT_DST}/lib" "${QT_DST}/plugins" "${QT_DST}/qml"
    cp -a "${BUNDLE_QT_DIR}/lib"/libQt6*.so* "${QT_DST}/lib/" 2>/dev/null || true
    cp -a "${BUNDLE_QT_DIR}/lib"/libicu*.so* "${QT_DST}/lib/" 2>/dev/null || true
    for plug in platforms platforminputcontexts platformthemes wayland-decoration-client \
                wayland-graphics-integration-client wayland-shell-integration xcbglintegrations \
                imageformats multimedia tls networkinformation; do
        if [[ -d "${BUNDLE_QT_DIR}/plugins/${plug}" ]]; then
            cp -a "${BUNDLE_QT_DIR}/plugins/${plug}" "${QT_DST}/plugins/"
        fi
    done
    for qmlmod in QtQuick QtQml QtCore QtMultimedia Qt5Compat; do
        if [[ -d "${BUNDLE_QT_DIR}/qml/${qmlmod}" ]]; then
            cp -a "${BUNDLE_QT_DIR}/qml/${qmlmod}" "${QT_DST}/qml/"
        fi
    done
    # Wrap luma-cinema so private Qt6 is resolved cleanly without polluting system ldconfig
    mkdir -p "${PKG_ROOT}/usr/libexec/lumacinema"
    mv "${PKG_ROOT}/usr/bin/luma-cinema" "${PKG_ROOT}/usr/libexec/lumacinema/luma-cinema.bin"
    cat > "${PKG_ROOT}/usr/bin/luma-cinema" <<'WRAPPER'
#!/usr/bin/env bash
set -euo pipefail
export LD_LIBRARY_PATH="/usr/lib/lumacinema/qt6/lib${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
export QT_PLUGIN_PATH="/usr/lib/lumacinema/qt6/plugins${QT_PLUGIN_PATH:+:${QT_PLUGIN_PATH}}"
export QML2_IMPORT_PATH="/usr/lib/lumacinema/qt6/qml${QML2_IMPORT_PATH:+:${QML2_IMPORT_PATH}}"
export QML_IMPORT_PATH="${QML2_IMPORT_PATH}"
exec /usr/libexec/lumacinema/luma-cinema.bin "$@"
WRAPPER
    chmod 0755 "${PKG_ROOT}/usr/bin/luma-cinema"
    EXTRA_SHLIB_DIRS+=("-l${QT_DST}/lib")
fi

# 5. Compute shared-library dependencies via dpkg-shlibdeps (in isolated temp debian/ dir)
SHLIB_DEPS=""
if command -v dpkg-shlibdeps >/dev/null 2>&1; then
    SHLIB_WORK="${STAGE_ROOT}/shlibwork"
    mkdir -p "${SHLIB_WORK}/debian"
    cp "${ROOT_DIR}/packaging/debian/control" "${SHLIB_WORK}/debian/control"
    ELFS=()
    while IFS= read -r -d '' f; do
        if file -b "$f" | grep -q "ELF "; then
            ELFS+=("$f")
        fi
    done < <(find "${PKG_ROOT}/usr/bin" "${PKG_ROOT}/usr/libexec" "${PKG_ROOT}/usr/lib/lumacinema" -maxdepth 2 -type f -print0 2>/dev/null || true)
    if [[ ${#ELFS[@]} -gt 0 ]]; then
        (
            cd "${SHLIB_WORK}"
            dpkg-shlibdeps --ignore-missing-info "${EXTRA_SHLIB_DIRS[@]}" -Odebian/substvars "${ELFS[@]}" || true
        )
        if [[ -f "${SHLIB_WORK}/debian/substvars" ]]; then
            SHLIB_DEPS="$(sed -n 's/^shlibs:Depends=//p' "${SHLIB_WORK}/debian/substvars" | head -n 1)"
        fi
    fi
fi

INSTALLED_KB="$(du -sk "${PKG_ROOT}/usr" | awk '{print $1}')"
DEPENDS_LINE="${SHLIB_DEPS:-libc6, libstdc++6, libmpv2, libpipewire-0.3-0, libvulkan1}"

cat > "${PKG_ROOT}/DEBIAN/control" <<EOF
Package: lumacinema
Version: ${VERSION}-1
Section: video
Priority: optional
Architecture: ${ARCH}
Installed-Size: ${INSTALLED_KB}
Maintainer: LumaCinema Contributors <maintainers@lumacinema.io>
Homepage: https://github.com/buguj23/LumaCinema
Depends: ${DEPENDS_LINE}
Recommends: pipewire, libasound2t64 | libasound2, ffmpeg, libsecret-tools, camilladsp, mesa-vulkan-drivers
Suggests: vapoursynth, intel-media-va-driver-non-free | mesa-va-drivers
Description: Linux-first Wayland/Vulkan HDR cinema player and local media library
 LumaCinema combines a Qt 6 Quick Cinema Atelier shell, libmpv/Vulkan HDR
 playback, PipeWire + ALSA Exclusive audiophile output with managed CamillaDSP
 support, formula-verified 4-gamut Oklab color processing, and a hardened Rust
 SQLite WAL media hub daemon (luma-hub).
EOF

# Standard Debian copyright file (keeps lintian happy)
install -Dm0644 "${ROOT_DIR}/LICENSE" "${PKG_ROOT}/usr/share/doc/lumacinema/copyright"

mkdir -p "${OUT_DIR}"
TAG_SUFFIX=""
if [[ -n "${DISTRO_TAG}" ]]; then
    TAG_SUFFIX="-${DISTRO_TAG}"
fi
DEB_PATH="${OUT_DIR}/lumacinema_${VERSION}-1${TAG_SUFFIX}_${ARCH}.deb"

dpkg-deb --root-owner-group --build "${PKG_ROOT}" "${DEB_PATH}"
echo "[OK] Built Debian package: ${DEB_PATH}"

if command -v lintian >/dev/null 2>&1; then
    echo "[INFO] Running lintian check on ${DEB_PATH}..."
    lintian --no-tag-display-limit "${DEB_PATH}" || true
fi
