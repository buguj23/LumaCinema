# Portable RPM specification supporting BOTH Fedora 42+ and openSUSE Tumbleweed.
# Optional CamillaDSP companion: pass --with bundled_camilladsp and set LUMA_CAMILLADSP_BIN.
%bcond_with bundled_camilladsp

Name:           lumacinema
Version:        0.7.0
Release:        1%{?dist}
Summary:        Linux-first Wayland/Vulkan HDR cinema player and local media library

License:        MIT AND LGPL-3.0-or-later
URL:            https://github.com/buguj23/LumaCinema
Source0:        %{url}/archive/refs/tags/v%{version}/%{name}-%{version}.tar.gz

ExclusiveArch:  x86_64 aarch64

BuildRequires:  cmake >= 3.24
BuildRequires:  gcc-c++ >= 13
BuildRequires:  pkgconfig
BuildRequires:  cargo >= 1.85
BuildRequires:  rust >= 1.85
BuildRequires:  mpv-devel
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
%if %{with bundled_camilladsp}
BuildRequires:  dbus-1
BuildRequires:  pipewire-tools
BuildRequires:  wireplumber
%endif
Requires:       qt6-wayland
Requires:       qt6-declarative-imports
Requires:       hicolor-icon-theme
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
BuildRequires:  libappstream-glib
Requires:       qt6-qtwayland
Requires:       hicolor-icon-theme
Recommends:     pipewire
Recommends:     ffmpeg-free
Recommends:     libsecret
%endif

%description
LumaCinema is a Linux-first Wayland/Vulkan HDR cinema player and local media
library combining Qt 6 Quick, libmpv, PipeWire + ALSA Exclusive audiophile
output with managed CamillaDSP support, formula-verified 4-gamut Oklab color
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
    -DENABLE_NVOF_PLUGIN=OFF
cmake --build build-rpm %{?_smp_mflags}

%install
DESTDIR=%{buildroot} cmake --install build-rpm
install -Dm0755 hub/target/release/luma-hub %{buildroot}%{_bindir}/luma-hub
sed 's|@BINDIR@|%{_bindir}|g' packaging/luma-hub.service.in > luma-hub.service
install -Dm0644 luma-hub.service %{buildroot}%{_userunitdir}/luma-hub.service
%if %{with bundled_camilladsp}
test -x "${LUMA_CAMILLADSP_BIN:?Set LUMA_CAMILLADSP_BIN to the built companion}"
install -Dm0755 "${LUMA_CAMILLADSP_BIN}" %{buildroot}%{_libexecdir}/lumacinema/luma-camilladsp
for notice in LICENSE_MPL2.0.txt LICENSE_GLPv3.txt SOURCE.txt; do
    install -Dm0644 "$(dirname "${LUMA_CAMILLADSP_BIN}")/$notice" \
        "%{buildroot}%{_datadir}/licenses/lumacinema/camilladsp/$notice"
done
%endif

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/io.lumacinema.LumaCinema.desktop
%if %{with bundled_camilladsp}
dbus-run-session -- python3 tests/test_camilladsp_route.py \
    --driver build-rpm/player/luma_camilladsp_integration \
    --camilladsp "${LUMA_CAMILLADSP_BIN}" \
    --output "${LUMA_CAMILLADSP_TEST_OUT:-tests/artifacts/camilladsp-route}"
%endif

%files
%license LICENSE LICENSES/LGPL-3.0-or-later.txt shaders/presets/UPSTREAM_LICENSES.md
%doc README.md
%{_bindir}/luma-cinema
%{_bindir}/luma-hub
%dir %{_datadir}/lumacinema
%{_datadir}/lumacinema/*
%{_datadir}/licenses/lumacinema/
%{_datadir}/applications/io.lumacinema.LumaCinema.desktop
%{_datadir}/icons/hicolor/scalable/apps/io.lumacinema.LumaCinema.svg
%{_datadir}/metainfo/io.lumacinema.LumaCinema.metainfo.xml
%{_userunitdir}/luma-hub.service
%if %{with bundled_camilladsp}
%dir %{_libexecdir}/lumacinema
%{_libexecdir}/lumacinema/luma-camilladsp
%endif

%changelog
* Tue Dec 29 2026 LumaCinema Contributors - 0.7.0-1
- Native Fedora 42+ & openSUSE Tumbleweed RPM spec with systemd user service and optional bundled CamillaDSP
