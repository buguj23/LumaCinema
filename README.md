# LumaCinema (v0.7.0)

**Linux-First Darkroom HDR Cinema Player & Personal Film Archive**  
C++23 · Qt 6 Quick · `libmpv` (embedded OpenGL; external `gpu-next`/`libplacebo`) · Vulkan interop · PipeWire · VapourSynth · Rust Tokio (`luma-hub`)

LumaCinema pairs a darkroom and ivory gallery interface (**「光影暗房 · Cinema Atelier」**) with Linux Wayland HDR playback, Oklab perceptual color processing, neural GLSL upscaling, optical-flow interpolation, and a local SQLite WAL / MCP media hub.

## Bottom-Layer Refactor Branch

The current branch (`refactor/bottom-layer-v2`) prioritizes the capability-driven framework, real `IVideoEngine` / `IVideoSurfaceHost` seams, bounded frame/cache processing, auditable packaging/licensing, and evidence-based diagnostics:

- **Default playback path (`libmpv` + Direct HDR + Rust `luma-hub`)**: Unchanged by default. `VideoViewportItem` renders via a direct Qt scene-graph node and interop ring; embedded `libmpv` remains an OpenGL renderer, while external `mpv` (`gpu-next` / `libplacebo`) remains the default HDR path.
- **Experimental native FFmpeg / `libplacebo` engine (HDR-01, default OFF)**: Implemented and wired end-to-end behind `IVideoEngine` (`--native-video-engine`, `LUMA_NATIVE_VIDEO_ENGINE=1`, or persisted QML settings toggle with reversible UI). Includes bounded decoded-frame and PipeWire PCM queues, entry-scoped mpv fallback recovery, live HDR10 (PQ) & HLG tone/gamut mapping pixel regressions (`luma_native_color_controls`), Dolby Vision frame-level metadata fallback, per-frame/decoder diagnostics (`sourceColor`, `videoDecoder`, `sceneGraphFrameColor`, `sceneGraphEngine`), authenticated hub proxy switching, and hardware Vulkan HIL probes (`scripts/luma-hil-check.sh --check-native-hdr`). Current native output is **Rec.709 / BT.1886 / 100 nits SDR via CPU decode** — physical HDR scanout, Dolby Vision P7 FEL/RPU, native hardware zero-copy decode, Luma-owned Wayland subsurface, extended audio deep-dive (Phase 9), and extended network/lyrics ecosystem (Phase 8) remain separate future milestones. See [native engine boundaries](docs/NATIVE_PLACEBO_ENGINE.md).
- **Packaging, CI & Compliance**: Native distro packages (Debian 13 / Ubuntu 24.04 `.deb`, Fedora 42 / openSUSE `.rpm`, Arch `.pkg.tar.zst`) are the primary distribution track and bundle a separately licensed managed `CamillaDSP` companion; Flatpak and Portable AppImage (with Ubuntu media provenance, verified `LD_LIBRARY_PATH` `libmpv` override, matching Ubuntu media source archives, and private Qt 6.7.3 / ICU 73.2 source & license records) are secondary tracks. Native-OFF CI builds cleanly without native media development packages (`.github/scripts/stage-ubuntu-libmpv.sh`). See [per-package licensing & compliance](docs/LICENSING_AND_COMPLIANCE.md), [ADR-001/002](docs/ARCHITECTURE_BOTTOM_LAYER.md), [reference matrix](docs/REFERENCES_BOTTOM_LAYER.md), [live handoff](docs/HANDOFF_2026-12-30.md), and [roadmap/audit](docs/FINAL_PLAN_2026-12-30.md).

The v0.7.0 highlights below describe baseline application features rather than blanket hardware/HDR certification for the refactor branch.

## Highlights in v0.7.0

1. **Color Pipeline, Shaders & Motion Interpolation**
   - **Formula-Verified 4-Gamut Oklab & Transfer Math**: D65-normalized Rec.709, Display P3, BT.2020, and Adobe RGB ↔ Oklab forward/inverse matrices verified by automated math tests (`tests/test_color_math.py`, roundtrip error `< 1e-8`), constant-hue 6-step Oklab soft gamut clipping, BT.1886 gamma 2.4 transfer, linear-light CAS (with 0.65× attenuation when stacked with neural upscalers), and 10-bit/8-bit TPDF IGN dithering.
   - **Display Color Management & Direct HDR Hook**: Automatic KWin ICC / DRM EDID gamut detection (`DisplayColorProbe`), transfer-aware `luma_direct_pipeline.glsl` handling SDR, ST.2084 PQ, and ARIB STD-B67 HLG outputs via live `video-out-params` telemetry, active video-rect waveform rendering, and visual reference overlays (false color, luma waveform, highlight zebra).
   - **VapourSynth Optical Flow**: `luma_rife_interp.vpy` aligns runtime detection (`probeRifeAvailable()`) and execution across `rife_v4.26.onnx`, `rife_v4.26_heavy.onnx`, `rife_v4.25_lite.onnx`, and `rife_v4.25.onnx` (vs-mlrt TRT / ORT CUDA) plus NCNN-Vulkan fallbacks with single-line stderr diagnostics, NTSC `60000/1001` cadence, 32px border padding, explicit H.273 metadata propagation for `<= 1080p` SDR, default safe bypass for PQ/HLG HDR (opt-in via `LUMA_RIFE_ALLOW_HDR=1`), and mandatory bypass on Dolby Vision IPTPQc2 / HDR10+ dynamic metadata.
   - **Hardware Optical Flow (`VK_NV_optical_flow`)**: `NvOpticalFlow` probes NVIDIA RTX OFA hardware and drives the VapourSynth plugin `nvof.Interpolate` (`libluma_nvof.so` + `shaders/luma_nvof_interp.vpy`) for 8/16-bit scene-cut-aware frame interpolation at 3–5× lower VRAM than neural RIFE; output frames carry corrected `_DurationNum`/`_DurationDen` metadata so the player reaches true target cadence (verified 59.4 fps on a 30 fps source). The UI exposes **NVOF** alongside OFF / MVTools / RIFE when hardware support is detected.

2. **Hardened Rust Media Hub (`luma-hub v0.7.0`)**
   - **MCP 2025-11-25 Security**: Defaults to MCP `2025-11-25` while negotiating compatible `2025-06-18` / `2025-03-26` clients; OS CSPRNG (`getrandom`) Bearer tokens (`0600`), constant-time auth checks, RFC 9112 §6.3 duplicate/smuggling header rejection, strict chunked transfer limits, bounded Unix RPC & stdio framing, and separate query-execution vs response-write budgets so slow readers cannot starve health checks.
   - **Data Safety & VFS**: Unmounted-drive empty-mountpoint anti-wipe guard, `(size, mtime)` replacement invalidation, lock-free orphan thumbnail GC with 60s grace window, SSRF-safe redirect blocking across private/loopback/CGNAT/ULA ranges, authenticated Jellyfin `/Users/Me` probing, and Kodi Combination NFO + extended credits support.
   - **Fast Search & Color**: Indexed `is_uhd_hdr` & `spec_flags` queries, dual `FTS5` (`unicode61` + `trigram`) with 1–2 char CJK recall, 96-slice Movie Barcode extraction, and Oklch perceptual accent extraction.

3. **C++23 / Qt 6 Player & Accessible Cinema UI**
   - **Direct HDR Parity**: Ordered persistent IPC queue (`DirectHdrLauncher`), live telemetry sync, `stretch`/`1:1` aspect parity, and subtitle vertical positioning (`10%–100%`).
   - **Embedded Scene-Graph Video Presenter**: `VideoViewportItem` samples a two-slot DMA-BUF interop ring directly, with a GL/software fallback when sharing is unavailable. Shared GPU buffers and zero intermediate UI FBOs do not by themselves prove decoder zero-copy or compositor direct scanout.
   - **svgtoqml Precompiled Vector Icons**: `tools/gen_vector_icons.py` converts the 68 SVGs in `player/icons/` at build time into themeable QtQuick.Shapes curve components (`VectorIcon.qml`), removing runtime SVG rasterization.
   - **UI Craft & Keyboard Accessibility**: Discrete-bucket `RoundedImage` caching, Cinema Atelier ticket stubs / 3D ticket deck / dialogue jump / frame scrapbook, clean compact secondary page headers, undoable history removal, keyboard navigation and accessibility semantics across modals, drawers, and views, and uninterrupted background Hi-Res audio with a floating mini-bar. QML is lint-clean module-wide with Qt 6.12 `qmllint` (zero unqualified accesses, zero block-scope `var` declarations, zero missing properties).

## Licensing

- LumaCinema's own C++/Rust/QML source code is licensed under the **MIT License** (see [`LICENSE`](LICENSE)); combined binary distributions are **never** MIT-only and inherit the terms of their linked/bundled components.
- Bundled third-party GLSL shader presets under [`shaders/presets/`](shaders/presets/UPSTREAM_LICENSES.md) retain their upstream **MIT** and **LGPL-3.0-or-later** licenses (`LICENSES/LGPL-3.0-or-later.txt`).
- When `ENABLE_NATIVE_PLACEBO_ENGINE=ON`, the isolated libav interop helper (`libluma-placebo-libav.so.1`) and `libplacebo` are **LGPL-2.1-or-later** (`LICENSES/LGPL-2.1-or-later.txt`); bundled `CamillaDSP` is **MPL-2.0 + GPL-3.0-or-later**; private Qt 6.7.3 builds include Qt **LGPL-3.0-or-later** and **ICU 73.2** (`LICENSES/THIRD_PARTY/ICU-73.2-LICENSE.txt`). See [`docs/LICENSING_AND_COMPLIANCE.md`](docs/LICENSING_AND_COMPLIANCE.md) for the complete per-package inventory and corresponding-source rules.

## Linux Build & Runtime Dependencies

### Minimum Supported Baseline

| Component | Minimum Version | Notes |
|---|---|---|
| C++ compiler | GCC 13+ / Clang 17+ (C++23) | With CMake >= 3.24 and Ninja |
| Rust toolchain | Rust >= 1.85 (edition 2024) | Builds `luma-hub` daemon (optional `--features bundled-sqlite` for portable builds) |
| Qt 6 | **>= 6.7** (`Base` + private Gui headers, `Quick`, `Multimedia`, `ShaderTools`, `DBus`, `QuickTest`) | Ubuntu 24.04 ships Qt 6.4 (below minimum); use Qt >= 6.7 via `aqtinstall` or Qt Online Installer on 24.04 |
| `libmpv` | `mpv.pc >= 2.0` (`mpv >= 0.35`) | Direct HDR adapts CLI flags automatically across mpv 0.35–0.42+ |
| PipeWire & Vulkan | `libpipewire-0.3`, Vulkan 1.1 headers & ICD | Automatic OpenGL / Mesa llvmpipe fallback when no hardware Vulkan GPU is present |
| Wayland protocols (optional) | `wayland-client`, `wayland-scanner`, `wayland-protocols` | Each protocol (`idle-inhibit`, `content-type`, `ext-background-effect`, `kwin-blur`) is probed independently so Hyprland, Niri, Sway, GNOME, and KDE all get supported native hints |
| VapourSynth / NVOF (optional) | `VapourSynth4.h` (`ENABLE_NVOF_PLUGIN` boolean: `ON` default auto-detects headers, `OFF` disables) | Disabled cleanly on non-NVIDIA hosts or distros without VapourSynth dev headers; pass `-DENABLE_NVOF_PLUGIN=OFF` to force-skip |
| Python 3 | Python 3.10+ (stdlib only) | Zero external packages (`numpy` is NOT required for `tests/test_color_math.py`) |

### Distro Install Commands

```bash
# Arch Linux / CachyOS
sudo pacman -S --needed cmake ninja pkgconf rust \
  qt6-base qt6-declarative qt6-multimedia qt6-shadertools \
  mpv pipewire vulkan-headers vulkan-icd-loader libglvnd \
  wayland wayland-protocols liburing ffmpeg libsecret python

# Debian 13 (trixie) / Ubuntu 26.04+ (resolute)
# (On Ubuntu 24.04, apt ships Qt 6.4 — follow the Ubuntu 24.04 Qt 6.7 note right below instead.)
sudo apt-get update && sudo apt-get install -y \
  cmake ninja-build pkg-config g++ cargo \
  qt6-base-dev qt6-base-private-dev qt6-declarative-dev qt6-multimedia-dev qt6-shadertools-dev \
  libmpv-dev libpipewire-0.3-dev libvulkan-dev libgl-dev libegl-dev \
  libwayland-dev wayland-protocols liburing-dev ffmpeg libsecret-tools python3

# Fedora 42+
sudo dnf install -y \
  cmake ninja-build pkgconf-pkg-config gcc-c++ cargo \
  qt6-qtbase-devel qt6-qtbase-private-devel qt6-qtdeclarative-devel \
  qt6-qtmultimedia-devel qt6-qtshadertools-devel \
  mpv-devel pipewire-devel vulkan-headers vulkan-loader-devel mesa-libGL-devel mesa-libEGL-devel \
  wayland-devel wayland-protocols-devel liburing-devel ffmpeg-free libsecret python3
```

### Ubuntu 24.04 LTS: Qt 6.7.3 Toolchain Setup

Ubuntu 24.04's official `apt` repositories only ship Qt **6.4.2** (below the Qt >= 6.7 floor). CI verifies the Qt **6.7.3** build floor on `ubuntu-24.04` via `install-qt-action` (alongside Qt 6.12). To build natively on Ubuntu 24.04 using the exact same Qt 6.7.3 packages, install Qt via `aqtinstall` into a local venv:

```bash
# 1. System build & runtime dependencies (omit apt's Qt6 dev packages)
sudo apt-get update && sudo apt-get install -y \
  cmake ninja-build pkg-config g++ python3 python3-venv \
  libmpv-dev libpipewire-0.3-dev libvulkan-dev libgl-dev libegl-dev \
  libwayland-dev wayland-protocols libxkbcommon-dev libxcb-cursor0 libxcb-xinerama0 \
  libfontconfig1 libfreetype6 liburing-dev ffmpeg libsecret-tools

# 2. Install Qt 6.7.3 + private headers + modules via aqtinstall (isolated venv, no PEP 668 conflict)
python3 -m venv /tmp/luma-aqt-venv
/tmp/luma-aqt-venv/bin/pip install -U pip aqtinstall
# Use a writable prefix; /opt/Qt works with sudo mkdir -p /opt/Qt && sudo chown "$USER" /opt/Qt,
# or simply install into "$HOME/Qt" as shown here.
/tmp/luma-aqt-venv/bin/aqt install-qt linux desktop 6.7.3 linux_gcc_64 -O "$HOME/Qt" --modules qtmultimedia qtshadertools

# 3. Configure & build pointing CMake at Qt 6.7.3
export CMAKE_PREFIX_PATH="$HOME/Qt/6.7.3/gcc_64:${CMAKE_PREFIX_PATH:-}"
export PATH="$HOME/Qt/6.7.3/gcc_64/bin:${PATH}"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=ON
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

### Runtime Notes (All Hardware & Desktops)

- **Desktops & Compositors**: First-class support for KDE Plasma, GNOME, **Hyprland**, **Niri**, Sway, and X11/XFCE (idle inhibition chains Wayland `zwp_idle_inhibit_manager_v1`, freedesktop/GNOME/XFCE D-Bus ScreenSaver, and X11 `xdg-screensaver`).
- **Keyring / Credentials**: A Secret Service daemon (`gnome-keyring` / `kwallet` / `keepassxc`) or supported Secret Portal provides persistent encrypted remote-server credentials. The Rust hub uses native D-Bus/FD transfer, not a required `secret-tool` subprocess. Without either service it degrades to session RAM; credentials are never stored as plaintext in SQLite.
- **Hardware Video Decode (Intel / AMD / NVIDIA)**: Install `mesa-va-drivers` / `libva-mesa-driver` (AMD) or `intel-media-va-driver-non-free` (Debian/Ubuntu Intel AV1 VA-API decode; the free driver omits AV1 on Intel Gen12+/Arc).
- **Optional Motion Interpolation**: Install `vapoursynth` plus `mvtools` (`mvtools.so` / `libmvtools.so`), `vs-mlrt` / RIFE, or NVIDIA `VK_NV_optical_flow` (`libluma_nvof.so`).

## Build, Test & Install

```bash
# 1. Rust Hub: fmt, clippy (-D warnings), unit tests & release build
cargo clippy --manifest-path hub/Cargo.toml --all-targets -- -D warnings
cargo test --manifest-path hub/Cargo.toml
cargo build --manifest-path hub/Cargo.toml --release

# 2. C++23 Player & CTest unit tests
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=ON
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure

# 3. Color math & shader verification (zero external Python dependencies)
python3 tests/test_color_math.py
python3 -m py_compile shaders/*.vpy

# 4. Install (system-wide /usr/local with sudo, or user-local ~/.local without sudo)
./scripts/install-local.sh
# or: sudo ./scripts/install-local.sh

# 5. Launch from source tree
./scripts/run.sh [optional_media_path...]
```
