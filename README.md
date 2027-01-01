# LumaCinema (v0.7.0)

**Linux-First Darkroom HDR Cinema Player & Personal Film Archive**  
C++23 · Qt 6 Quick · `libmpv` (embedded OpenGL / Vulkan interop; external `gpu-next`/`libplacebo`) · PipeWire · VapourSynth · CamillaDSP · Rust Tokio (`luma-hub`)

LumaCinema pairs a matte Bento darkroom and ivory gallery interface (**「光影暗房 · Cinema Atelier」**) with Linux Wayland HDR playback, Oklab perceptual color processing, neural GLSL upscaling, optical-flow interpolation, managed CamillaDSP audio routing, and a hardened local SQLite WAL / MCP media hub.

[![CI Fast](https://github.com/buguj23/LumaCinema/actions/workflows/ci-fast.yml/badge.svg?branch=main)](https://github.com/buguj23/LumaCinema/actions/workflows/ci-fast.yml)
[![CI Cross-Distro](https://github.com/buguj23/LumaCinema/actions/workflows/ci-cross-distro.yml/badge.svg?branch=main)](https://github.com/buguj23/LumaCinema/actions/workflows/ci-cross-distro.yml)
[![CI Headless](https://github.com/buguj23/LumaCinema/actions/workflows/ci-headless.yml/badge.svg?branch=main)](https://github.com/buguj23/LumaCinema/actions/workflows/ci-headless.yml)
[![CI Packaging & Release](https://github.com/buguj23/LumaCinema/actions/workflows/ci-packaging.yml/badge.svg?branch=main)](https://github.com/buguj23/LumaCinema/actions/workflows/ci-packaging.yml)

> **Release downloads**: See [GitHub Releases](https://github.com/buguj23/LumaCinema/releases) for primary native packages (`.deb`, `.rpm`, `.pkg.tar.zst` with `SHA256SUMS` and build provenance attestation) plus secondary Flatpak and Portable AppImage artifacts.

## Architecture Overview (`main` / `v0.7.0`)

The `main` branch uses capability-driven runtime probing, explicit `IVideoEngine` / `IVideoSurfaceHost` seams, bounded memory/VRAM caches, non-blocking GUI-thread I/O, and auditable per-package licensing:

- **Default playback path (`libmpv` + Direct HDR + Rust `luma-hub`)**: `VideoViewportItem` renders through a direct Qt scene-graph node and a three-slot DMA-BUF interop ring (`VulkanRingInterop`, `RGBA16F`, `external_semaphore_fd` when available) with GL/software fallback. Embedded `libmpv` remains an OpenGL renderer, while external `mpv` (`gpu-next` / `libplacebo`) remains the default HDR passthrough path. Shared GPU buffers and zero intermediate UI FBOs do not by themselves prove decoder zero-copy or compositor direct scanout.
- **Experimental native FFmpeg / `libplacebo` engine (HDR-01, default OFF)**: Wired end-to-end behind `IVideoEngine` (`--native-video-engine`, `LUMA_NATIVE_VIDEO_ENGINE=1`, or persisted QML toggle). Includes bounded decoded-frame and PipeWire PCM queues, entry-scoped async `mpv` fallback recovery (preserving audio/subtitle track selection via async `track-list` restoration), live HDR10 (PQ) & HLG tone/gamut mapping pixel regressions, **deband, 8-bit dithering, 3D `.cube` LUTs, and custom SDR `.icc` profiles**, Dolby Vision frame-level metadata fallback, per-frame/decoder diagnostics (`sourceColor`, `videoDecoder`, `sceneGraphFrameColor`, `sceneGraphEngine`), authenticated hub proxy switching, and hardware Vulkan HIL checks (`scripts/luma-hil-check.sh --check-native-hdr`). Current native output is **Rec.709 / BT.1886 / 100 nits SDR via CPU decode** — physical HDR scanout, Dolby Vision P7 FEL/RPU, native hardware zero-copy decode, Luma-owned Wayland subsurface, extended audio deep-dive (Phase 9), and extended network/lyrics ecosystem (Phase 8) remain separate future milestones. See [native engine boundaries](docs/NATIVE_PLACEBO_ENGINE.md).
- **Packaging, CI & Compliance**: Primary native packages (Debian 13 / Ubuntu 24.04 `.deb`, Fedora 42 / openSUSE Tumbleweed `.rpm`, Arch / CachyOS `.pkg.tar.zst` across `x86_64` and `aarch64`) bundle a separately licensed managed `CamillaDSP` companion and automated third-party notices (`LICENSES/THIRD_PARTY/RUST_CRATES.txt`). Flatpak (KDE 6.12) and Portable AppImage (Ubuntu 24.04 glibc 2.39, Debian 13 + Fedora 42 cross-distro smoke tests, full Ubuntu media provenance, Debian `common-licenses` alias resolution, Launchpad HTTPS `size`/`sha256` fallback for superseded `ubuntu/noble` source packages, and private Qt 6.7.3 / ICU 73.2 source & license records) are secondary tracks. Native-OFF CI builds cleanly without native media development packages (`.github/scripts/stage-ubuntu-libmpv.sh`). See [per-package licensing & compliance](docs/LICENSING_AND_COMPLIANCE.md), [ADR-001/002](docs/ARCHITECTURE_BOTTOM_LAYER.md), and [reference matrix](docs/REFERENCES_BOTTOM_LAYER.md).

## What's New & Key Capabilities (v0.7.0)

### 1. Color Pipeline, Shaders & Motion Interpolation
- **Formula-Verified 4-Gamut Oklab & Transfer Math**: D65-normalized Rec.709, Display P3, BT.2020, and Adobe RGB ↔ Oklab forward/inverse matrices verified by `tests/test_color_math.py` (roundtrip error `< 1e-8`), constant-hue 6-step Oklab soft gamut clipping, BT.1886 gamma 2.4 transfer, linear-light CAS (0.65× attenuation with neural upscalers), and 10-bit/8-bit TPDF IGN dithering.
- **Display Color Management & Direct HDR Hook**: Async KWin ICC / `colord` / DRM EDID gamut detection (`DisplayColorProbe`), transfer-aware `luma_direct_pipeline.glsl` (SDR, ST.2084 PQ, ARIB STD-B67 HLG), active video-rect waveform rendering, and reference overlays (false color, luma waveform, highlight zebra).
- **Neural Shader Compatibility**: Fixed `flipY` orientation and OpenGL `float16` compatibility for bundled neural upscalers (`CuNNy`, `ArtCNN`, `FSRCNNX`, `CfL_Prediction`, `SSimDownscaler`), guarded by a 2× upscale pixel-regression test and compile-error CI gate.
- **VapourSynth & Hardware Optical Flow**: `luma_rife_interp.vpy` covers `rife_v4.26` / `v4.25` (vs-mlrt TRT / ORT CUDA) plus NCNN-Vulkan fallback with H.273 metadata propagation (`<= 1080p` SDR), default safe bypass for PQ/HLG HDR (`LUMA_RIFE_ALLOW_HDR=1` opt-in), and mandatory bypass on Dolby Vision IPTPQc2 / HDR10+. `NvOpticalFlow` (`libluma_nvof.so` + `shaders/luma_nvof_interp.vpy`) leverages NVIDIA `VK_NV_optical_flow` hardware at 3–5× lower VRAM than neural RIFE (verified 59.4 fps on a 30 fps source).

### 2. Async Player Core, Memory & Power Efficiency
- **Fully Async `libmpv` Controller**: `MpvPlayerController` uses non-overlapping `MpvReplyRanges` for async property reads/writes (`MpvAsyncHelpers`), coalesced live-stats batches, generation-tagged metadata updates, and `QThreadPool` offloading for lyrics, sidecar artwork, and external subtitle discovery — eliminating GUI-thread stalls during playback, seeks, and slider drags.
- **Non-Blocking Startup & Runtime**: Deferred startup subprocess, Vulkan, PipeWire, and `libmpv` probes past event-loop start; single font scan and lifecycle-safe `std::jthread` hub auto-start; async runtime D-Bus, process, and file probes; and negative `mpv` probe caching with bounded teardown.
- **Bounded Caches & Low-VRAM Degradation**: Startup DPR-scaled `QPixmapCache` limit (`32–64 MiB`, trimmed on route change), discrete DPR-aware `ArtImage` / `RoundedImage` buckets, `RoundedImageProvider` 960px ceiling with `setScaledClipRect` (guarding EXIF orientation), non-blocking async `DesktopBridge::fileRevision`, `VramBudgetPolicy` low-VRAM headroom degradation, and background timer gating based on playback and window visibility.

### 3. Hardened Rust Media Hub (`luma-hub v0.7.0`) & Ecosystem
- **MCP 2025-11-25 & OS Sandboxing**: Defaults to MCP `2025-11-25` (negotiating `2025-06-18` / `2025-03-26`); Landlock LSM enforcement with cached static paths, OS CSPRNG (`getrandom`) Bearer tokens (`0600`), constant-time auth checks, RFC 9112 §6.3 smuggling rejection, strict chunked transfer limits, bounded Unix RPC/stdio framing, and separate query vs. write budgets.
- **Media Providers & Online Subtitles**: Native **Jellyfin, Emby, Plex, and OpenSubsonic** providers with cached user IDs, bounded concurrent pagination, async playback sync, SSRF-safe connect-time DNS/redirect checks, and Hub-managed **online & remote subtitle search/download**.
- **Database, Indexing & Memory Tuning**: Dual `FTS5` (`unicode61` + `trigram`) with 1–2 char CJK recall, composite sort & IPTV indexes, keyset pagination, narrowed top-K Oklab similar-color lookup, targeted row removals & in-place RPC cache patching, fingerprinted batch subtitle indexing, `max_depth(8)` `depthLimited`/`incomplete` scan truncation reporting, async filesystem I/O off the SQLite writer lock, right-sized SQLite pools with idle memory reclamation, Kodi Combination NFO support, and 96-slice Movie Barcode extraction.
- **Data Safety**: Unmounted-drive anti-wipe guard, `(size, mtime)` replacement invalidation, lock-free orphan thumbnail GC (60s grace window), and true shuffle queue traversal policy.

### 4. Matte Bento UI, Motion & Accessibility
- **Matte Bento Grid Aesthetic**: Unified floating capsule chrome, shared `BentoDrawerFrame` / `BentoTile` surfaces, and zero live frosted backdrop blur or liquid glass (`ui_grain.frag` removed).
- **Motion & Performance**: Standardized `BentoMotion` tokens with GPU-transform-only animations, decoupled progress signals, gated hidden-view recomputation, and strict `Theme.reducedMotion` support.
- **Cinema Atelier & Public Site**: Ticket stubs, 3D ticket deck, dialogue jump, frame scrapbook, undoable history removal, background Hi-Res audio mini-bar, precompiled `svgtoqml` `VectorIcon.qml` (68 icons), and `qmllint`-clean Qt 6.12 QML. The companion showcase in [`site/`](site/README.md) uses centralized WCAG 2.2 AA darkroom tokens, 44px copy controls, keyboard-scrollable regions, and 320px reflow.

### 5. Honest Performance & Verification Notes
- Sub-100ms cold start is **not** claimed. As a single representative local measurement (`7e7c8bf`, Arch Linux, NVIDIA RTX 4060 Laptop GPU, real `library.db` with `shaderPreset='cunny'`), live GUI launch measured `startupMs=372`, `firstFrameMs=1559` (10-bit HEVC 1080p MKV), `renderedFrames=408`, `renderFailures=0`, `qmlErrorCount=0`, `activeTier=0`, `hwdecActive="vulkan-copy"`, and `QPixmapCache` bounded to `65536 KiB` at DPR 2.
- Verification spans four CI workflows (`CI Fast`, `CI Cross-Distro`, `CI Headless`, `CI Packaging`), expanded ASan/UBSan + CamillaDSP PR checks, `scripts/luma-hil-check.sh` (explicitly separating software fallback, VA-API DMA-BUF, SDR output, and physical HDR scanout), and stress/soak/RAPL harnesses.
- Known non-blocking test items tracked on `main`: `luma_native_controller_fallback` (`short-eof` phase) showed an intermittent slow-runner timing race on CI before passing on rerun; `unit_tests.cpp` `CamillaDspManager::probeBinary()` mock script counts non-`--help` invocations spawned by the queued `applyAndStart()` call on fast local hosts.

## Repository Layout

| Path | Description |
|---|---|
| `player/` | C++23 / Qt 6 Quick application, `libmpv` & experimental native `FFmpeg`/`libplacebo` engines, `VideoViewportItem`, QML views, and unit/QML/surface tests |
| `hub/` | Rust Tokio `luma-hub` daemon (SQLite WAL, Landlock, MCP, providers, subtitles, IPTV, barcode/accent extraction) |
| `shaders/` | GLSL pipelines, third-party neural presets (`shaders/presets/`), and VapourSynth scripts (`*.vpy`) |
| `packaging/` | Native packaging (Debian/Ubuntu, Fedora/openSUSE, Arch), Flatpak, Portable AppImage, AppStream metainfo, and compliance scripts |
| `site/` | Public showcase site (`site/public/`) with WCAG 2.2 AA & CDN/offline audit policy ([`site/README.md`](site/README.md)) |
| `docs/` | Architecture ADRs, native-engine boundaries, compliance inventory, HIL notes, and handoff logs |
| `tests/` | Python verification suites (`test_color_math.py`, `test_site_docs_parity.py`, `test_appimage_provenance.py`, `verify_e2e.py`, native/CamillaDSP integration drivers) |
| `scripts/` | Local build/run/install helpers and `luma-hil-check.sh` hardware diagnostics |

## Licensing

- LumaCinema's own C++/Rust/QML source code is licensed under the **MIT License** (see [`LICENSE`](LICENSE)); combined binary distributions are **never** MIT-only and inherit the terms of their linked/bundled components.
- Bundled third-party GLSL shader presets under [`shaders/presets/`](shaders/presets/UPSTREAM_LICENSES.md) retain their upstream **MIT** and **LGPL-3.0-or-later** licenses (`LICENSES/LGPL-3.0-or-later.txt`).
- When `ENABLE_NATIVE_PLACEBO_ENGINE=ON`, the isolated libav interop helper (`libluma-placebo-libav.so.1`) and `libplacebo` are **LGPL-2.1-or-later** (`LICENSES/LGPL-2.1-or-later.txt`); bundled `CamillaDSP` is **MPL-2.0 + GPL-3.0-or-later**; Rust dependencies are inventoried in [`LICENSES/THIRD_PARTY/RUST_CRATES.txt`](LICENSES/THIRD_PARTY/RUST_CRATES.txt); private Qt 6.7.3 builds include Qt **LGPL-3.0-or-later** and **ICU 73.2** ([`LICENSES/THIRD_PARTY/ICU-73.2-LICENSE.txt`](LICENSES/THIRD_PARTY/ICU-73.2-LICENSE.txt)). See [`docs/LICENSING_AND_COMPLIANCE.md`](docs/LICENSING_AND_COMPLIANCE.md) for the complete per-package inventory and corresponding-source rules.

## Linux Build & Runtime Dependencies

### Minimum Supported Baseline

| Component | Minimum Version | Notes |
|---|---|---|
| C++ compiler | GCC 13+ / Clang 17+ (C++23) | With CMake >= 3.25 and Ninja |
| Rust toolchain | Rust >= 1.88 (edition 2024) | Builds `luma-hub` daemon (optional `--features bundled-sqlite` for portable builds) |
| Qt 6 | **>= 6.7** (`Base` + private Gui headers, `Quick`, `Multimedia`, `ShaderTools`, `DBus`, `QuickTest`) | Ubuntu 24.04 ships Qt 6.4 (below minimum); use Qt >= 6.7 via `aqtinstall` or Qt Online Installer on 24.04 |
| `libmpv` | `mpv.pc >= 2.0` (`mpv >= 0.35`) | Direct HDR adapts CLI flags automatically across mpv 0.35–0.42+ |
| PipeWire & Vulkan | `libpipewire-0.3`, Vulkan 1.1 headers & ICD | Automatic OpenGL / Mesa llvmpipe fallback when no hardware Vulkan GPU is present |
| Wayland protocols (optional) | `wayland-client`, `wayland-scanner`, `wayland-protocols` | Each protocol (`idle-inhibit`, `content-type`, `ext-background-effect`, `kwin-blur`) is probed independently so Hyprland, Niri, Sway, GNOME, and KDE receive supported native hints |
| VapourSynth / NVOF (optional) | `VapourSynth4.h` (`ENABLE_NVOF_PLUGIN`: `ON` default auto-detects headers, `OFF` disables) | Disabled cleanly on non-NVIDIA hosts or distros without VapourSynth dev headers; pass `-DENABLE_NVOF_PLUGIN=OFF` to force-skip |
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

# 3. Color math, docs/site parity, provenance & shader verification (stdlib Python)
python3 tests/test_color_math.py
python3 tests/test_site_docs_parity.py
python3 -m unittest tests/test_appimage_provenance.py
python3 -m py_compile shaders/*.vpy

# 4. Install (system-wide /usr/local with sudo, or user-local ~/.local without sudo)
./scripts/install-local.sh
# or: sudo ./scripts/install-local.sh

# 5. Launch from source tree
./scripts/run.sh [optional_media_path...]
```
