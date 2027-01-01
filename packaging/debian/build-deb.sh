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
RECORD_QT_SDK_SOURCE=0

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Options:
  --build-dir <dir>        CMake build directory (default: ${BUILD_DIR})
  --hub-bin <path>         Path to release luma-hub binary (default: ${HUB_BIN})
  --camilladsp-bin <path>  Optional bundled camilladsp binary to install as luma-camilladsp
  --bundle-qt-dir <dir>    Optional private Qt prefix (e.g. Ubuntu 24.04 Qt 6.7) installed under /usr/lib/lumacinema/qt6
  --record-qt-sdk-source   Deprecated backward-compatible no-op when paired with --bundle-qt-dir (Qt SDK source notices are always recorded)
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
        --record-qt-sdk-source) RECORD_QT_SDK_SOURCE=1; shift ;;
        --version) VERSION="$2"; shift 2 ;;
        --distro-tag) DISTRO_TAG="$2"; shift 2 ;;
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage >&2; exit 1 ;;
    esac
done
if [[ ${RECORD_QT_SDK_SOURCE} -eq 1 && -z "${BUNDLE_QT_DIR}" ]]; then
    echo '[ERROR] --record-qt-sdk-source requires --bundle-qt-dir' >&2
    exit 1
fi

if [[ -z "$VERSION" ]]; then
    VERSION="$(awk '!found && /^project\(LumaCinema VERSION [0-9][0-9.]*/ { sub(/^project\(LumaCinema VERSION /, ""); sub(/[^0-9.].*/, ""); print; found=1 }' "${ROOT_DIR}/CMakeLists.txt")"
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

# 3. Optional bundled CamillaDSP companion binary (mandatory MPL-2.0, GPL-3.0, and SOURCE notices)
if [[ -n "${CAMILLADSP_BIN}" ]]; then
    if [[ ! -x "${CAMILLADSP_BIN}" ]]; then
        echo "[ERROR] Bundled CamillaDSP binary is missing or not executable: ${CAMILLADSP_BIN}" >&2
        exit 1
    fi
    install -Dm0755 "${CAMILLADSP_BIN}" "${PKG_ROOT}/usr/libexec/lumacinema/luma-camilladsp"
    for notice in LICENSE_MPL2.0.txt LICENSE_GLPv3.txt SOURCE.txt; do
        notice_path="$(dirname "${CAMILLADSP_BIN}")/${notice}"
        if [[ ! -s "${notice_path}" ]]; then
            echo "[ERROR] Missing or empty mandatory CamillaDSP notice: ${notice_path}" >&2
            echo "[ERROR] Refusing to package unattributed GPL-3.0/MPL-2.0 binary luma-camilladsp." >&2
            exit 1
        fi
        install -Dm0644 "${notice_path}" "${PKG_ROOT}/usr/share/doc/lumacinema/camilladsp/${notice}"
    done
fi

# 4. Optional private Qt runtime bundle (e.g. Ubuntu 24.04 where apt only ships Qt 6.4)
EXTRA_SHLIB_DIRS=()
QT_DST=""
if [[ -n "${BUNDLE_QT_DIR}" ]]; then
    if [[ ! -d "${BUNDLE_QT_DIR}" ]]; then
        echo "[ERROR] --bundle-qt-dir does not exist: ${BUNDLE_QT_DIR}" >&2
        exit 1
    fi
    QT_DST="${PKG_ROOT}/usr/lib/lumacinema/qt6"
    mkdir -p "${QT_DST}/lib" "${QT_DST}/plugins" "${QT_DST}/qml"
    shopt -s nullglob
    qt_libs=("${BUNDLE_QT_DIR}/lib"/libQt6*.so*)
    icu_libs=("${BUNDLE_QT_DIR}/lib"/libicu*.so*)
    shopt -u nullglob
    if [[ ${#qt_libs[@]} -eq 0 ]]; then
        echo "[ERROR] No libQt6*.so* libraries found under ${BUNDLE_QT_DIR}/lib" >&2
        exit 1
    fi
    cp -a "${qt_libs[@]}" "${QT_DST}/lib/"
    # Exclude GPL-3.0-only QtShaderTools and unused optional QtQuick3D / SpatialAudio libraries
    rm -f "${QT_DST}/lib"/libQt6ShaderTools*.so* \
          "${QT_DST}/lib"/libQt6Quick3D*.so* \
          "${QT_DST}/lib"/libQt6SpatialAudio*.so*
    if [[ ${#icu_libs[@]} -gt 0 ]]; then
        cp -a "${icu_libs[@]}" "${QT_DST}/lib/"
    fi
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
#!/bin/bash
set -euo pipefail
# Append private Qt libraries AFTER any explicit user LD_LIBRARY_PATH for LGPL-3.0 relinking
if [[ -n "${LD_LIBRARY_PATH:-}" ]]; then
    export LD_LIBRARY_PATH="${LD_LIBRARY_PATH}:/usr/lib/lumacinema/qt6/lib"
else
    export LD_LIBRARY_PATH="/usr/lib/lumacinema/qt6/lib"
fi
export QT_PLUGIN_PATH="/usr/lib/lumacinema/qt6/plugins${QT_PLUGIN_PATH:+:${QT_PLUGIN_PATH}}"
export QML2_IMPORT_PATH="/usr/lib/lumacinema/qt6/qml${QML2_IMPORT_PATH:+:${QML2_IMPORT_PATH}}"
export QML_IMPORT_PATH="${QML2_IMPORT_PATH}"
exec /usr/libexec/lumacinema/luma-cinema.bin "$@"
WRAPPER
    chmod 0755 "${PKG_ROOT}/usr/bin/luma-cinema"
    # The helper lives one directory below the wrapped executable. Its own
    # RUNPATH resolves its dependencies, while this search path resolves its SONAME.
    wrapper_runpath="\$ORIGIN/../../lib/lumacinema:\$ORIGIN/../../lib/lumacinema/qt6/lib"
    if command -v patchelf >/dev/null 2>&1; then
        patchelf --set-rpath "${wrapper_runpath}" "${PKG_ROOT}/usr/libexec/lumacinema/luma-cinema.bin"
    elif command -v chrpath >/dev/null 2>&1; then
        chrpath -r "${wrapper_runpath}" "${PKG_ROOT}/usr/libexec/lumacinema/luma-cinema.bin"
    else
        echo "[ERROR] Bundled Qt packaging requires patchelf or chrpath to set the private helper RUNPATH" >&2
        exit 1
    fi
    EXTRA_SHLIB_DIRS+=("-l${QT_DST}/lib")
fi

# 5. Compute shared-library dependencies strictly via dpkg-shlibdeps & verify ELF resolution
ELFS=()
SEARCH_DIRS=()
for d in "${PKG_ROOT}/usr/bin" "${PKG_ROOT}/usr/libexec"; do
    if [[ -d "$d" ]]; then
        SEARCH_DIRS+=("$d")
    fi
done
if [[ ${#SEARCH_DIRS[@]} -gt 0 ]]; then
    while IFS= read -r -d '' f; do
        if file -b "$f" | grep -q "ELF "; then
            ELFS+=("$f")
        fi
    done < <(find "${SEARCH_DIRS[@]}" -maxdepth 2 -type f -print0)
fi
if [[ -d "${PKG_ROOT}/usr/lib/lumacinema" ]]; then
    while IFS= read -r -d '' f; do
        if file -b "$f" | grep -q "ELF "; then
            ELFS+=("$f")
        fi
    done < <(find "${PKG_ROOT}/usr/lib/lumacinema" -maxdepth 1 -type f -print0)
fi
if [[ ${#ELFS[@]} -eq 0 ]]; then
    echo "[ERROR] No ELF executables discovered in staged package tree" >&2
    exit 1
fi

for elf in "${ELFS[@]}"; do
    strip --strip-unneeded "$elf"
done
if [[ -n "${QT_DST}" ]]; then
    while IFS= read -r -d '' qt_file; do
        if file -b "$qt_file" | grep -q "ELF "; then
            strip --strip-unneeded "$qt_file"
            chmod 0644 "$qt_file"
        fi
    done < <(find "${QT_DST}" -type f -print0)
    install -Dm0644 "${ROOT_DIR}/LICENSES/THIRD_PARTY/ICU-73.2-LICENSE.txt" \
        "${PKG_ROOT}/usr/share/licenses/lumacinema/third-party/ICU-73.2-LICENSE.txt"
    python3 "${ROOT_DIR}/packaging/ci/qt-sdk-source.py" record "${PKG_ROOT}" usr/lib/lumacinema/qt6/lib
fi

for elf in "${ELFS[@]}"; do
    ldd_env_path="${QT_DST:+${QT_DST}/lib}"
    if [[ -n "${ldd_env_path}" ]]; then
        ldd_out="$(LD_LIBRARY_PATH="${ldd_env_path}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}" ldd "$elf")"
    else
        ldd_out="$(ldd "$elf")"
    fi
    if grep -q "not found" <<< "$ldd_out"; then
        echo "[ERROR] Unresolved shared library dependency in ${elf}:" >&2
        printf '%s\n' "$ldd_out" >&2
        exit 1
    fi
done

SHLIB_DEPS=""
if command -v dpkg-shlibdeps >/dev/null 2>&1; then
    SHLIB_WORK="${STAGE_ROOT}/shlibwork"
    mkdir -p "${SHLIB_WORK}/debian"
    cp "${ROOT_DIR}/packaging/debian/control" "${SHLIB_WORK}/debian/control"
    (
        cd "${SHLIB_WORK}"
        if [[ -n "${BUNDLE_QT_DIR}" ]]; then
            # Private Qt 6.7.3 binaries under /usr/lib/lumacinema/qt6 are not owned by apt packages.
            dpkg-shlibdeps --ignore-missing-info "${EXTRA_SHLIB_DIRS[@]}" -Odebian/substvars "${ELFS[@]}"
        else
            # Native Debian builds must resolve every DT_NEEDED library to a real Debian package.
            dpkg-shlibdeps -Odebian/substvars "${ELFS[@]}"
        fi
    )
    if [[ ! -f "${SHLIB_WORK}/debian/substvars" ]]; then
        echo "[ERROR] dpkg-shlibdeps did not produce debian/substvars" >&2
        exit 1
    fi
    SHLIB_DEPS="$(sed -n 's/^shlibs:Depends=//p' "${SHLIB_WORK}/debian/substvars" | head -n 1)"
    if [[ -z "${SHLIB_DEPS}" ]]; then
        echo "[ERROR] dpkg-shlibdeps produced empty shlibs:Depends" >&2
        exit 1
    fi
fi

if [[ -n "${CAMILLADSP_BIN}" ]]; then
    mkdir -p "${PKG_ROOT}/usr/share/lintian/overrides"
    printf '%s\n' \
        'lumacinema: embedded-library libyaml [usr/libexec/lumacinema/luma-camilladsp]' \
        > "${PKG_ROOT}/usr/share/lintian/overrides/lumacinema"
    chmod 0644 "${PKG_ROOT}/usr/share/lintian/overrides/lumacinema"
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
chmod 0755 "${PKG_ROOT}/DEBIAN"
chmod 0644 "${PKG_ROOT}/DEBIAN/control"

# Standard Debian copyright & compressed changelog files
mkdir -p "${PKG_ROOT}/usr/share/doc/lumacinema"
{
    cat <<'EOF'
Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/
Upstream-Name: LumaCinema
Source: https://github.com/buguj23/LumaCinema

Files: *
Copyright: LumaCinema Contributors
License: MIT
EOF
    sed 's/^$/./; s/^/ /' "${ROOT_DIR}/LICENSE"
    cat <<'EOF'

Files: player/src/video/native/NativeLibav.c
Copyright: LumaCinema Contributors and libplacebo contributors
License: LGPL-2.1-or-later
 This source translation unit includes the public libplacebo libav helper
 implementation. The complete license text is installed at
 /usr/share/licenses/lumacinema/third-party/libplacebo-LGPL-2.1-or-later.txt.

Files: LICENSES/THIRD_PARTY/libass-ISC.txt
Copyright: libass contributors
License: ISC

Files: LICENSES/THIRD_PARTY/FFmpeg-LGPL-2.1-n6.1.1.txt
Copyright: FFmpeg contributors
License: LGPL-2.1-or-later
 This notice applies to the identified upstream release. Effective licenses
 for distribution FFmpeg binaries must be checked against their build options.

Files: LICENSES/THIRD_PARTY/mpv-Copyright-0.42.0.txt
Copyright: mpv contributors
License: GPL-2+ or LGPL-2.1+ depending on the build
 This is the upstream notice for mpv 0.42.0. The effective system libmpv
 license depends on its build configuration and linked libraries.
EOF
    cat <<'EOF'

Files: usr/bin/luma-hub
Copyright: LumaCinema Contributors and statically linked Rust crate authors
License: MIT and Apache-2.0 and BSD-3-Clause and CDLA-Permissive-2.0 and ISC and Unicode-3.0
 Complete per-crate attribution, SPDX license expressions, and verbatim
 third-party license texts for all statically linked Rust crates in luma-hub
 are installed at:
  /usr/share/licenses/lumacinema/third-party/RUST_CRATES.txt

Files: shaders/presets/*
Copyright: Upstream GLSL shader authors (see /usr/share/licenses/lumacinema/UPSTREAM_LICENSES.md)
License: MIT and LGPL-3.0-or-later
 On Debian systems, the LGPL version 3 is installed at
 /usr/share/common-licenses/LGPL-3 and the incorporated GPL version 3 at
 /usr/share/common-licenses/GPL-3. The complete bundled license text and
 per-preset authors are also in /usr/share/licenses/lumacinema/.
EOF
    if [[ -n "${CAMILLADSP_BIN}" ]]; then
        cat <<'EOF'

Files: usr/libexec/lumacinema/luma-camilladsp
Copyright: Henrik Enquist and CamillaDSP contributors
License: MPL-2.0 and GPL-3.0-or-later
 Bundled CamillaDSP companion notices and pinned upstream source metadata are
 installed at:
  /usr/share/doc/lumacinema/camilladsp/LICENSE_MPL2.0.txt
  /usr/share/doc/lumacinema/camilladsp/LICENSE_GLPv3.txt
  /usr/share/doc/lumacinema/camilladsp/SOURCE.txt
EOF
    fi
    if [[ -n "${BUNDLE_QT_DIR}" ]]; then
        cat <<'EOF'

Files: usr/lib/lumacinema/qt6/*
Copyright: The Qt Company Ltd. and Qt contributors
License: LGPL-3.0-or-later
 Bundled private Qt 6.7.3 runtime libraries, plugins, and QML modules are
 distributed under the GNU Lesser General Public License version 3 or later.
 On Debian/Ubuntu systems, the LGPL version 3 is installed at
 /usr/share/common-licenses/LGPL-3 and the incorporated GPL version 3 at
 /usr/share/common-licenses/GPL-3. The complete bundled license text and
 upstream source record are installed at:
  /usr/share/licenses/lumacinema/LGPL-3.0-or-later.txt
  /usr/share/doc/lumacinema/qt-sdk/SOURCE.txt

Files: usr/lib/lumacinema/qt6/lib/libicu*.so*
Copyright: 1991-2023 Unicode, Inc. and ICU contributors
License: Unicode-3.0 and ICU
 Bundled ICU 73.2 runtime libraries shipped with the private Qt 6.7.3 SDK are
 distributed under the Unicode-3.0 / ICU License and accompanying third-party
 notices. The complete license text and upstream source record are installed at:
  /usr/share/licenses/lumacinema/third-party/ICU-73.2-LICENSE.txt
  /usr/share/doc/lumacinema/qt-sdk/ICU-SOURCE.txt
EOF
    fi
} > "${PKG_ROOT}/usr/share/doc/lumacinema/copyright"
chmod 0644 "${PKG_ROOT}/usr/share/doc/lumacinema/copyright"

if [[ -n "${SOURCE_DATE_EPOCH:-}" ]]; then
    CHANGELOG_DATE="$(date -u -d "@${SOURCE_DATE_EPOCH}" -R)"
else
    CHANGELOG_DATE="$(date -uR)"
fi
cat <<EOF | gzip -9n > "${PKG_ROOT}/usr/share/doc/lumacinema/changelog.Debian.gz"
lumacinema (${VERSION}-1) unstable; urgency=medium

  * Native Debian/Ubuntu package build for LumaCinema ${VERSION}.

 -- LumaCinema Contributors <maintainers@lumacinema.io>  ${CHANGELOG_DATE}
EOF
chmod 0644 "${PKG_ROOT}/usr/share/doc/lumacinema/changelog.Debian.gz"

# 6. Pre-pack security, metadata, and license compliance gate
world_writable="$(find "${PKG_ROOT}" ! -type l -perm -0002 -print)"
if [[ -n "${world_writable}" ]]; then
    echo "[ERROR] Refusing to package world-writable paths:" >&2
    printf '%s\n' "${world_writable}" >&2
    exit 1
fi
broken_links="$(find -L "${PKG_ROOT}" -type l -print)"
if [[ -n "${broken_links}" ]]; then
    echo "[ERROR] Refusing to package broken symlinks:" >&2
    printf '%s\n' "${broken_links}" >&2
    exit 1
fi
for required_license in \
    "${PKG_ROOT}/usr/share/doc/lumacinema/copyright" \
    "${PKG_ROOT}/usr/share/doc/lumacinema/changelog.Debian.gz" \
    "${PKG_ROOT}/usr/share/licenses/lumacinema/LICENSE" \
    "${PKG_ROOT}/usr/share/licenses/lumacinema/LGPL-2.1-or-later.txt" \
    "${PKG_ROOT}/usr/share/licenses/lumacinema/LGPL-3.0-or-later.txt" \
    "${PKG_ROOT}/usr/share/licenses/lumacinema/UPSTREAM_LICENSES.md" \
    "${PKG_ROOT}/usr/share/licenses/lumacinema/third-party/libplacebo-LGPL-2.1-or-later.txt" \
    "${PKG_ROOT}/usr/share/licenses/lumacinema/third-party/libass-ISC.txt" \
    "${PKG_ROOT}/usr/share/licenses/lumacinema/third-party/FFmpeg-LGPL-2.1-n6.1.1.txt" \
    "${PKG_ROOT}/usr/share/licenses/lumacinema/third-party/mpv-Copyright-0.42.0.txt" \
    "${PKG_ROOT}/usr/share/licenses/lumacinema/third-party/RUST_CRATES.txt"; do
    if [[ ! -s "${required_license}" ]]; then
        echo "[ERROR] Missing or empty mandatory license/doc file: ${required_license}" >&2
        exit 1
    fi
done
if [[ -n "${CAMILLADSP_BIN}" ]]; then
    for notice in LICENSE_MPL2.0.txt LICENSE_GLPv3.txt SOURCE.txt; do
        if [[ ! -s "${PKG_ROOT}/usr/share/doc/lumacinema/camilladsp/${notice}" ]]; then
            echo "[ERROR] Missing staged CamillaDSP notice: ${notice}" >&2
            exit 1
        fi
    done
fi
if [[ -n "${BUNDLE_QT_DIR}" ]]; then
    for qt_notice in \
        "${PKG_ROOT}/usr/share/licenses/lumacinema/third-party/ICU-73.2-LICENSE.txt" \
        "${PKG_ROOT}/usr/share/doc/lumacinema/qt-sdk/SOURCE.txt" \
        "${PKG_ROOT}/usr/share/doc/lumacinema/qt-sdk/ICU-SOURCE.txt"; do
        if [[ ! -s "${qt_notice}" ]]; then
            echo "[ERROR] Missing or empty mandatory bundled Qt/ICU notice: ${qt_notice}" >&2
            exit 1
        fi
    done
    python3 "${ROOT_DIR}/packaging/ci/qt-sdk-source.py" verify "${PKG_ROOT}" usr/lib/lumacinema/qt6/lib
fi
if command -v desktop-file-validate >/dev/null 2>&1; then
    desktop-file-validate "${PKG_ROOT}/usr/share/applications/io.github.buguj23.LumaCinema.desktop"
fi
if command -v appstreamcli >/dev/null 2>&1; then
    appstreamcli validate --pedantic --no-net "${PKG_ROOT}/usr/share/metainfo/io.github.buguj23.LumaCinema.metainfo.xml"
fi

mkdir -p "${OUT_DIR}"
TAG_SUFFIX=""
if [[ -n "${DISTRO_TAG}" ]]; then
    TAG_SUFFIX="-${DISTRO_TAG}"
fi
DEB_PATH="${OUT_DIR}/lumacinema_${VERSION}-1${TAG_SUFFIX}_${ARCH}.deb"

dpkg-deb --root-owner-group --build "${PKG_ROOT}" "${DEB_PATH}"
echo "[OK] Built Debian package: ${DEB_PATH}"

if command -v lintian >/dev/null 2>&1; then
    echo "[INFO] Running strict lintian check (--fail-on error) on ${DEB_PATH}..."
    LINTIAN_ARGS=(--no-tag-display-limit --fail-on error)
    if [[ "$(id -u)" -eq 0 ]]; then
        # CI builds inside debian:trixie container as root; lintian refuses root without this flag.
        LINTIAN_ARGS=(--allow-root "${LINTIAN_ARGS[@]}")
    fi
    if [[ -n "${BUNDLE_QT_DIR}" ]]; then
        # Narrow allowlist ONLY for genuine false positives from upstream prebuilt
        # private Qt 6.7.3 libraries bundled under /usr/lib/lumacinema/qt6 on Ubuntu 24.04.
        # Real errors (broken ELF deps, missing licenses/copyright, invalid desktop/metainfo,
        # world-writable files, bad permissions) are NEVER suppressed.
        CANDIDATE_SUPPRESS=(
            custom-library-search-path
            binary-or-shlib-defines-rpath
            embedded-library
            library-not-linked-against-libc
            shared-library-lacks-prerequisites
            lacks-ldconfig-trigger
            exit-in-shared-library
            shlib-without-versioned-soname
        )
        ACTIVE_SUPPRESS=()
        for tag in "${CANDIDATE_SUPPRESS[@]}"; do
            if command -v lintian-explain-tags >/dev/null 2>&1; then
                if lintian-explain-tags "${tag}" >/dev/null 2>&1; then
                    ACTIVE_SUPPRESS+=("${tag}")
                fi
            elif [[ "${tag}" != "binary-or-shlib-defines-rpath" ]]; then
                ACTIVE_SUPPRESS+=("${tag}")
            fi
        done
        if [[ ${#ACTIVE_SUPPRESS[@]} -gt 0 ]]; then
            SUPPRESS_CSV="$(IFS=,; printf '%s' "${ACTIVE_SUPPRESS[*]}")"
            LINTIAN_ARGS+=(--suppress-tags "${SUPPRESS_CSV}")
        fi
    fi
    lintian "${LINTIAN_ARGS[@]}" "${DEB_PATH}"
fi
