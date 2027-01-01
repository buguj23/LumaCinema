# Portable RPM specification supporting BOTH Fedora 42+ and openSUSE Tumbleweed.
# Optional CamillaDSP companion: pass --with bundled_camilladsp and set LUMA_CAMILLADSP_BIN.
%bcond_with bundled_camilladsp

Name:           lumacinema
Version:        0.7.0
Release:        1%{?dist}
Summary:        Linux-first Wayland/Vulkan HDR cinema player and local media library

%if %{with bundled_camilladsp}
License:        MIT AND LGPL-2.1-or-later AND LGPL-3.0-or-later AND Apache-2.0 AND BSD-3-Clause AND CDLA-Permissive-2.0 AND ISC AND Unicode-3.0 AND MPL-2.0 AND GPL-3.0-or-later
%else
License:        MIT AND LGPL-2.1-or-later AND LGPL-3.0-or-later AND Apache-2.0 AND BSD-3-Clause AND CDLA-Permissive-2.0 AND ISC AND Unicode-3.0
%endif
URL:            https://github.com/buguj23/LumaCinema
Source0:        %{url}/archive/refs/tags/v%{version}/%{name}-%{version}.tar.gz

ExclusiveArch:  x86_64 aarch64

BuildRequires:  cmake >= 3.25
BuildRequires:  gcc-c++ >= 13
BuildRequires:  pkgconfig
BuildRequires:  cargo >= 1.88
BuildRequires:  rust >= 1.88
BuildRequires:  mpv-devel
BuildRequires:  libplacebo-devel
BuildRequires:  libass-devel
BuildRequires:  pkgconfig(libavcodec) >= 60
BuildRequires:  pkgconfig(libavformat) >= 60
BuildRequires:  pkgconfig(libavutil) >= 58
BuildRequires:  pkgconfig(libswresample) >= 4
BuildRequires:  pipewire-devel
BuildRequires:  libdrm-devel
BuildRequires:  wayland-devel
BuildRequires:  wayland-protocols-devel
BuildRequires:  libX11-devel
BuildRequires:  libXrandr-devel
BuildRequires:  liburing-devel
BuildRequires:  desktop-file-utils
BuildRequires:  systemd-rpm-macros

%if 0%{?suse_version}
BuildRequires:  ninja
BuildRequires:  python3-base
BuildRequires:  vulkan-devel
BuildRequires:  qt6-base-devel >= 6.7
BuildRequires:  qt6-base-private-devel >= 6.7
BuildRequires:  qt6-declarative-devel >= 6.7
BuildRequires:  qt6-declarative-tools >= 6.7
BuildRequires:  libQt6Svg6
BuildRequires:  qt6-multimedia-devel >= 6.7
BuildRequires:  qt6-shadertools-devel >= 6.7
BuildRequires:  alsa-devel
BuildRequires:  Mesa-libGL-devel
BuildRequires:  Mesa-libEGL-devel
BuildRequires:  sqlite3-devel
BuildRequires:  dbus-1-devel
BuildRequires:  AppStream
%if %{with bundled_camilladsp}
BuildRequires:  dbus-1
BuildRequires:  pipewire-tools
BuildRequires:  wireplumber
%endif
Requires:       qt6-wayland
Requires:       qt6-declarative-imports
Requires:       hicolor-icon-theme >= 0.17
Recommends:     pipewire
Recommends:     ffmpeg
Recommends:     libsecret-tools
%else
BuildRequires:  ninja-build
BuildRequires:  python3
BuildRequires:  vulkan-headers
BuildRequires:  vulkan-loader-devel
BuildRequires:  qt6-qtbase-devel >= 6.7
BuildRequires:  qt6-qtbase-private-devel >= 6.7
BuildRequires:  qt6-qtdeclarative-devel >= 6.7
BuildRequires:  qt6-qtmultimedia-devel >= 6.7
BuildRequires:  qt6-qtshadertools-devel >= 6.7
BuildRequires:  alsa-lib-devel
BuildRequires:  mesa-libGL-devel
BuildRequires:  mesa-libEGL-devel
BuildRequires:  sqlite-devel
BuildRequires:  dbus-devel
%if %{with bundled_camilladsp}
BuildRequires:  dbus-daemon
BuildRequires:  dbus-tools
BuildRequires:  pipewire-utils
BuildRequires:  wireplumber
%endif
BuildRequires:  appstream
Requires:       qt6-qtwayland
Requires:       hicolor-icon-theme
Recommends:     pipewire
Recommends:     ffmpeg-free
Recommends:     libsecret
%endif

%description
LumaCinema is a Linux-first Wayland/Vulkan HDR cinema player and local media
library combining Qt 6 Quick, a media playback client library, PipeWire and
ALSA Exclusive output with managed CamillaDSP support, formula-verified
4-gamut Oklab color
processing, and a hardened Rust SQLite WAL media hub daemon.

%prep
%autosetup -n LumaCinema-%{version}

%build
cargo build --manifest-path hub/Cargo.toml --release --bin luma-hub

cmake -S . -B build-rpm -G Ninja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_INSTALL_PREFIX=%{_prefix} \
    -DCMAKE_INSTALL_LIBDIR=%{_libdir} \
    -DBUILD_TESTING=OFF \
    -DLUMA_BUILD_AUDIO_PROBE=ON \
    -DLUMA_REQUIRE_NATIVE_PLACEBO_ENGINE=ON \
    -DENABLE_NVOF_PLUGIN=OFF
cmake --build build-rpm %{?_smp_mflags}

%install
DESTDIR=%{buildroot} cmake --install build-rpm
# Owned via %license below so license texts are never listed twice in the RPM manifest
rm -f %{buildroot}%{_datadir}/licenses/lumacinema/LICENSE \
      %{buildroot}%{_datadir}/licenses/lumacinema/LGPL-2.1-or-later.txt \
      %{buildroot}%{_datadir}/licenses/lumacinema/LGPL-3.0-or-later.txt \
      %{buildroot}%{_datadir}/licenses/lumacinema/UPSTREAM_LICENSES.md
rm -f %{buildroot}%{_datadir}/licenses/lumacinema/third-party/*.txt
if [ -d %{buildroot}%{_datadir}/licenses/lumacinema/third-party ]; then
    rmdir --ignore-fail-on-non-empty %{buildroot}%{_datadir}/licenses/lumacinema/third-party
fi
if [ -d %{buildroot}%{_datadir}/licenses/lumacinema ]; then
    rmdir --ignore-fail-on-non-empty %{buildroot}%{_datadir}/licenses/lumacinema
fi
install -Dm0755 hub/target/release/luma-hub %{buildroot}%{_bindir}/luma-hub
sed 's|@BINDIR@|%{_bindir}|g' packaging/luma-hub.service.in > luma-hub.service
install -Dm0644 luma-hub.service %{buildroot}%{_userunitdir}/luma-hub.service
%if %{with bundled_camilladsp}
test -x "${LUMA_CAMILLADSP_BIN:?Set LUMA_CAMILLADSP_BIN to the built companion}"
install -Dm0755 "${LUMA_CAMILLADSP_BIN}" %{buildroot}%{_libexecdir}/lumacinema/luma-camilladsp
strip --strip-unneeded %{buildroot}%{_libexecdir}/lumacinema/luma-camilladsp
for notice in LICENSE_MPL2.0.txt LICENSE_GLPv3.txt SOURCE.txt; do
    notice_path="$(dirname "${LUMA_CAMILLADSP_BIN}")/${notice}"
    if [ ! -s "${notice_path}" ]; then
        echo "ERROR: Missing or empty mandatory CamillaDSP notice: ${notice_path}" >&2
        exit 1
    fi
    install -Dm0644 "${notice_path}" \
        "%{buildroot}%{_datadir}/licenses/lumacinema/camilladsp/${notice}"
done
%endif

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/io.github.buguj23.LumaCinema.desktop
appstreamcli validate --pedantic --no-net %{buildroot}%{_datadir}/metainfo/io.github.buguj23.LumaCinema.metainfo.xml
if [ -n "$(find %{buildroot} ! -type l -perm -0002 -print)" ]; then
    echo "ERROR: World-writable paths found in buildroot" >&2
    find %{buildroot} ! -type l -perm -0002 -ls >&2
    exit 1
fi
%if %{with bundled_camilladsp}
for notice in LICENSE_MPL2.0.txt LICENSE_GLPv3.txt SOURCE.txt; do
    test -s "%{buildroot}%{_datadir}/licenses/lumacinema/camilladsp/${notice}"
done
dbus-run-session -- python3 tests/test_camilladsp_route.py \
    --driver build-rpm/player/luma_camilladsp_integration \
    --camilladsp "${LUMA_CAMILLADSP_BIN}" \
    --output "${LUMA_CAMILLADSP_TEST_OUT:-tests/artifacts/camilladsp-route}"
%endif

%files
%license LICENSE LICENSES/LGPL-2.1-or-later.txt LICENSES/LGPL-3.0-or-later.txt shaders/presets/UPSTREAM_LICENSES.md LICENSES/THIRD_PARTY/libplacebo-LGPL-2.1-or-later.txt LICENSES/THIRD_PARTY/libass-ISC.txt LICENSES/THIRD_PARTY/FFmpeg-LGPL-2.1-n6.1.1.txt LICENSES/THIRD_PARTY/mpv-Copyright-0.42.0.txt LICENSES/THIRD_PARTY/RUST_CRATES.txt
%doc README.md
%{_bindir}/luma-cinema
%{_bindir}/luma-hub
%{_libdir}/lumacinema/libluma-placebo-libav.so*
%dir %{_datadir}/lumacinema
%{_datadir}/lumacinema/*
%{_datadir}/applications/io.github.buguj23.LumaCinema.desktop
%{_datadir}/icons/hicolor/scalable/apps/io.github.buguj23.LumaCinema.svg
%{_datadir}/metainfo/io.github.buguj23.LumaCinema.metainfo.xml
%{_userunitdir}/luma-hub.service
%if %{with bundled_camilladsp}
%dir %{_libexecdir}/lumacinema
%{_libexecdir}/lumacinema/luma-camilladsp
%dir %{_datadir}/licenses/lumacinema/camilladsp
%{_datadir}/licenses/lumacinema/camilladsp/LICENSE_MPL2.0.txt
%{_datadir}/licenses/lumacinema/camilladsp/LICENSE_GLPv3.txt
%{_datadir}/licenses/lumacinema/camilladsp/SOURCE.txt
%endif

%changelog
* Wed Dec 30 2026 LumaCinema Contributors - 0.7.0-1
- Native Fedora 42+ & openSUSE Tumbleweed RPM spec with systemd user service, mandatory CamillaDSP MPL-2.0/GPL-3.0/SOURCE notices, AppStream validation, and strict rpmlint governance
