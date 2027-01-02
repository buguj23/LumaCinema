# LumaCinema (v0.7.0)

**Linux-First Darkroom HDR Cinema Player & Personal Film Archive**  
C++23 · Qt 6 Quick (Vulkan-first RHI) · `libmpv` (embedded OpenGL / Vulkan interop; external `gpu-next`/`libplacebo`) · Pure Standard Wayland · PipeWire · VapourSynth · CamillaDSP · Rust Tokio (`luma-hub`)

LumaCinema pairs a matte Bento darkroom and ivory gallery interface (**Cinema Atelier**) with Linux x86_64 Wayland HDR playback, Oklab perceptual color processing, neural GLSL upscaling, optical-flow interpolation, managed CamillaDSP audio routing, and a hardened local SQLite WAL media hub. Canonical application ID: `io.github.buguj23.LumaCinema`.

[![CI Build (x86_64)](https://github.com/buguj23/LumaCinema/actions/workflows/ci-build.yml/badge.svg?branch=main)](https://github.com/buguj23/LumaCinema/actions/workflows/ci-build.yml)
[![CI Wayland Headless (x86_64)](https://github.com/buguj23/LumaCinema/actions/workflows/ci-wayland-headless.yml/badge.svg?branch=main)](https://github.com/buguj23/LumaCinema/actions/workflows/ci-wayland-headless.yml)
[![CI Release (x86_64)](https://github.com/buguj23/LumaCinema/actions/workflows/ci-release.yml/badge.svg?branch=main)](https://github.com/buguj23/LumaCinema/actions/workflows/ci-release.yml)

> **Release downloads (`x86_64` only)**: See [GitHub Releases](https://github.com/buguj23/LumaCinema/releases) for the three supported `x86_64` distribution channels: **Flatpak** (`LumaCinema-x86_64.flatpak`, Flathub primary universal deliverable), **Arch AUR** (`.pkg.tar.zst` with `SHA256SUMS` and build provenance attestation), and **NixOS Flake** (`flake.nix`, `packages.x86_64-linux.default`).

## Architecture Overview (`main` / `v0.7.0` & Route A Direction)

The `main` branch targets `x86_64` Linux with Vulkan-first rendering, pure standard Wayland protocols (zero desktop-environment name branching), explicit `IVideoEngine` / `IVideoSurfaceHost` seams, bounded memory/VRAM caches, non-blocking GUI-thread I/O, and auditable per-package licensing. Under the **2027-01-01 Route A ADR Amendment** ([`docs/ARCHITECTURE_BOTTOM_LAYER.md` Section 11](docs/ARCHITECTURE_BOTTOM_LAYER.md#11-route-a-architecture-amendment--stock-vulkan-mpv-wayland-subsurface--nativevideoengine-removal-2027-01-01)), LumaCinema adopts a three-tier playback matrix and removes the retired `NativeVideoEngine`:

- **Tier 0 — Route A Primary Single-Window Wayland Path**: `WaylandSubsurfaceMpvHost` hosting unmodified stock Vulkan `mpv 0.42+ --vo=gpu-next --gpu-api=vulkan --gpu-context=waylandvk --hwdec=vulkan` inside a `wl_subsurface` beneath the transparent Qt Quick matte Bento UI. No upstream `mpv` fork, zero `XDG_CURRENT_DESKTOP` branching, and zero double-binding of WSI/color objects on Qt's `wl_surface`.
- **Tier 1 — Isolated X11 `--wid` Path**: Embedded `mpv` window host for non-Wayland X11 desktop sessions.
- **Tier 2 — Embedded OpenGL Fallback & External Direct HDR**: `MpvPlayerController` + `VideoViewportItem` (`MpvOpenGlFallbackAdapter` / three-slot `VulkanRingInterop` `RGBA16F` ring with GL/software fallback) plus one-click external `mpv` (`gpu-next` / `libplacebo`) Direct HDR for headless or constrained environments. Shared GPU buffers and zero intermediate UI FBOs do not by themselves prove decoder zero-copy or compositor direct scanout.
- **Packaging, CI & Compliance (`x86_64` 3-Channel / 3-Pipeline)**: Distribution is converged on three `x86_64` channels — **Flatpak** (`io.github.buguj23.LumaCinema`, `org.kde.Platform//6.12`), **Arch AUR** (`packaging/arch/PKGBUILD`, `.pkg.tar.zst` bundling a separately licensed managed `CamillaDSP` companion), and **NixOS Flake** (`flake.nix`, `packages.x86_64-linux.default`). Unified third-party Rust notices (`LICENSES/THIRD_PARTY/RUST_CRATES.txt`) cover both `luma-hub` and pinned `luma-camilladsp` crates deterministically. CI runs across three `x86_64` workflows (`ci-build.yml`, `ci-wayland-headless.yml`, `ci-release.yml`). See [per-package licensing & compliance](docs/LICENSING_AND_COMPLIANCE.md), [ADR-001/002 & Route A](docs/ARCHITECTURE_BOTTOM_LAYER.md), and [reference matrix](docs/REFERENCES_BOTTOM_LAYER.md).

## What's New & Key Capabilities (v0.7.0)

### 1. Color Pipeline, Shaders & Motion Interpolation
- **Formula-Verified 4-Gamut Oklab & Transfer Math**: D65-normalized Rec.709, Display P3, BT.2020, and Adobe RGB ↔ Oklab forward/inverse matrices verified by `tests/test_color_math.py` (roundtrip error `< 1e-8`), constant-hue 6-step Oklab soft gamut clipping, BT.1886 gamma 2.4 transfer, linear-light CAS (0.65× attenuation with neural upscalers), and 10-bit/8-bit TPDF IGN dithering.
- **Standard Wayland Color Management & Direct HDR Hook**: Pure standard Wayland `wl_registry` protocol probing (`wp_color_management_v1`, `wp_color_representation_v1`, `wp_fractional_scale_v1`, `wp_viewporter`, `zwp_idle_inhibit_manager_v1`, `wp_presentation`) plus `colord` / DRM EDID gamut detection (`DisplayColorProbe`), transfer-aware `luma_direct_pipeline.glsl` (SDR, ST.2084 PQ, ARIB STD-B67 HLG), active video-rect waveform rendering, and reference overlays (false color, luma waveform, highlight zebra).
- **Neural Shader Compatibility**: Fixed `flipY` orientation and OpenGL `float16` compatibility for bundled neural upscalers (`CuNNy`, `ArtCNN`, `FSRCNNX`, `CfL_Prediction`, `SSimDownscaler`), guarded by a 2× upscale pixel-regression test and compile-error CI gate.
- **VapourSynth & Hardware Optical Flow**: `luma_rife_interp.vpy` covers `rife_v4.26` / `v4.25` (vs-mlrt TRT / ORT CUDA) plus NCNN-Vulkan fallback with H.273 metadata propagation (`<= 1080p` SDR), default safe bypass for PQ/HLG HDR (`LUMA_RIFE_ALLOW_HDR=1` opt-in), and mandatory bypass on Dolby Vision IPTPQc2 / HDR10+. `NvOpticalFlow` (`libluma_nvof.so` + `shaders/luma_nvof_interp.vpy`) leverages NVIDIA `VK_NV_optical_flow` hardware at 3–5× lower VRAM than neural RIFE.

### 2. Async Player Core, Memory & Power Efficiency
- **Fully Async `libmpv` Controller**: `MpvPlayerController` (decomposed into focused `MpvPlayer{Controller,Playback,Tracks,Shaders,Audio,Events}.cpp` translation units) uses non-overlapping `MpvReplyRanges` for async property reads/writes (`MpvAsyncHelpers`), coalesced live-stats batches, generation-tagged metadata updates, and `QThreadPool` offloading for lyrics, sidecar artwork, and external subtitle discovery — eliminating GUI-thread stalls during playback, seeks, and slider drags.
- **Non-Blocking Startup & Runtime**: Deferred startup subprocess, Vulkan, PipeWire, and `libmpv` probes past event-loop start; single font scan and lifecycle-safe `std::jthread` hub auto-start; async runtime D-Bus, process, and file probes; and negative `mpv` probe caching with bounded teardown.
- **Bounded Caches & Low-VRAM Degradation**: Startup DPR-scaled `QPixmapCache` limit (`32–64 MiB`, trimmed on route change), discrete DPR-aware `ArtImage` / `RoundedImage` buckets, `RoundedImageProvider` 960px ceiling with `setScaledClipRect` (guarding EXIF orientation), non-blocking async `DesktopBridge::fileRevision`, `VramBudgetPolicy` low-VRAM headroom degradation, and background timer gating based on playback and window visibility.

### 3. Hardened Rust Media Hub (`luma-hub v0.7.0`) & Ecosystem
- **Local Hub & OS Sandboxing**: Private `0700` Unix JSON-RPC socket (`luma-hub`), Landlock LSM enforcement with cached static paths for FFmpeg/ffprobe child processes, OS CSPRNG (`getrandom`) stream proxy tokens, constant-time auth checks, bounded Unix RPC framing, SSRF redirect guards, and separate query vs. write budgets.
- **Media Providers & Online Subtitles**: Native **Jellyfin, Emby, Plex, and OpenSubsonic** providers with cached user IDs, bounded concurrent pagination, async playback sync, SSRF-safe connect-time DNS/redirect checks, and Hub-managed **online & remote subtitle search/download**.
- **Database, Indexing & Memory Tuning**: Dual `FTS5` (`unicode61` + `trigram`) with 1–2 char CJK recall, composite sort & IPTV indexes, keyset pagination, narrowed top-K Oklab similar-color lookup, targeted row removals & in-place RPC cache patching, fingerprinted batch subtitle indexing, `max_depth(8)` `depthLimited`/`incomplete` scan truncation reporting, async filesystem I/O off the SQLite writer lock, right-sized SQLite pools with idle memory reclamation, Kodi Combination NFO support, and 96-slice Movie Barcode extraction.
- **Data Safety**: Unmounted-drive anti-wipe guard, `(size, mtime)` replacement invalidation, lock-free orphan thumbnail GC (60s grace window), and true shuffle queue traversal policy.

### 4. Matte Bento UI, Motion & Accessibility
- **Matte Bento Grid Aesthetic**: Unified floating capsule chrome, shared `BentoDrawerFrame` / `BentoTile` surfaces, and zero live frosted backdrop blur or liquid glass (`ui_grain.frag` removed).
- **Motion & Performance**: Standardized `BentoMotion` tokens with GPU-transform-only animations, decoupled progress signals, gated hidden-view recomputation, and strict `Theme.reducedMotion` support.
- **Cinema Atelier & Public Site**: Ticket stubs, 3D ticket deck, dialogue jump, frame scrapbook, undoable history removal, background Hi-Res audio mini-bar, precompiled `svgtoqml` `VectorIcon.qml` (68 icons), and `qmllint`-clean Qt 6.12 QML. The companion showcase in [`site/`](site/README.md) uses centralized WCAG 2.2 AA darkroom tokens, 44px copy controls, keyboard-scrollable regions, and 320px reflow.

### 5. Honest Performance & Verification Notes
- Sub-100ms cold start is **not** claimed. Full reproducible comparisons between `LumaCinema v0.7.0` and stock `/usr/bin/mpv v0.42.0` (`--no-config --no-audio`) can be run on any `x86_64` Linux machine via `tests/benchmark_mpv_compare.py` (or the compatibility wrapper `scripts/benchmark-vs-mpv.py`).
- Verification spans three `x86_64` CI workflows (`CI Build (x86_64)`, `CI Wayland Headless (x86_64)`, `CI Release (x86_64)`), `scripts/luma-hil-check.sh` (explicitly separating software fallback, VA-API DMA-BUF, SDR output, and physical HDR scanout), and stress/soak/RAPL harnesses.

## Reproducible Benchmarks: `LumaCinema 0.7.0` vs Stock `mpv v0.42.0`

Run the stdlib-only comparison runner against deterministic synthetic `ffmpeg` fixtures (`tests/fixtures.py`) or your own local media directory (`--media-dir`; host paths are redacted from JSON and Markdown outputs). Published reference workstation numbers below are backed by the schema-validated baseline JSON at [`tests/baselines/mpv_comparison_rtx4060_wayland.json`](tests/baselines/mpv_comparison_rtx4060_wayland.json):

```bash
# Deterministic synthetic fixtures (H.264 720p SDR, HEVC 10-bit HDR10, AV1 10-bit)
python3 tests/benchmark_mpv_compare.py --luma-bin ./build/player/luma-cinema --markdown

# Custom local media directory + schema-validated baseline JSON export (sanitized clip labels only)
python3 tests/benchmark_mpv_compare.py \
  --luma-bin ./build/player/luma-cinema \
  --mpv-bin /usr/bin/mpv \
  --media-dir /path/to/your/samples \
  --duration-sec 5 \
  --write-baseline /tmp/luma-vs-mpv.json \
  --markdown

# Re-render English Markdown summary tables from the committed baseline JSON
python3 tests/benchmark_mpv_compare.py --render-markdown tests/baselines/mpv_comparison_rtx4060_wayland.json
```

### Reference Workstation Measurements (`x86_64`, RTX 4060 Laptop GPU, KDE Plasma Wayland)

Backed by [`tests/baselines/mpv_comparison_rtx4060_wayland.json`](tests/baselines/mpv_comparison_rtx4060_wayland.json) (`main @ 2418082`). Measured on Intel Core i9-13950HX · NVIDIA GeForce RTX 4060 Laptop GPU (`driver 620.85.02`) · CachyOS Linux (`x86_64`) · KDE Plasma Wayland, comparing **`LumaCinema 0.7.0` (Route A `WaylandSubsurface` default single-window path)** against stock `/usr/bin/mpv v0.42.0 --no-config --no-audio` (`libplacebo v7.387.0`, `FFmpeg n9.1`) over a 5 s steady-state window at `1280x720`.
- **Idle baselines**: Desktop idle via `intel-rapl:0/energy_uj` + `nvidia-smi`: CPU Package `7.98 W`, GPU `7.81 W` (`1779 MiB` VRAM). Empty-shell `LumaCinema 0.7.0` (lazy Tier-2, zero eager `libmpv` / `VulkanRingInterop`): **`483.4 ms`** launch → IPC, **`339.4 MiB` RSS / `202.5 MiB` PSS**. `luma-hub` daemon (post-MCP removal): **`1.7 MiB` RAM** (5 threads, Landlock LSM ABI v12 enforced).

| Workload | Player / Mode | Cold Start → IPC (ms) | First Frame (ms) | Peak RSS / PSS (MiB)¹ | CPU Pkg (W) | GPU (W) / Util | Measured FPS | Dropped | Active Decode |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| 4K HEVC HDR10 100M | `mpv 0.42.0` (`vulkan`) | 60.7 | 877.3 | 471.3 / 396.5 | 9.49 | 22.20 / 13.8% | 60.0 | 0 | `vulkan` |
| 4K HEVC HDR10 100M | `mpv 0.42.0` (`vulkan-copy`) | 101.6 | 989.4 | 662.3 / 587.5 | 15.70 | 25.82 / 21.8% | 60.0 | 0 | `vulkan-copy` |
| 4K HEVC HDR10 100M | `LumaCinema 0.7.0` (`WaylandSubsurface`) | 482.5 | 1164.3 | 929.8 / 656.9 | 9.75 | 35.50 / 33.8% | 60.0 | 0 | `vulkan` |
| 4K AV1 HDR10 100M | `mpv 0.42.0` (`vulkan`) | 81.0 | 709.8 | 360.1 / 285.5 | 9.41 | 21.40 / 15.4% | 60.0 | 0 | `vulkan` |
| 4K AV1 HDR10 100M | `LumaCinema 0.7.0` (`WaylandSubsurface`) | 462.6 | 1206.8 | 818.5 / 545.4 | 9.84 | 34.80 / 35.1% | 60.0 | 0 | `vulkan` |
| 8K HEVC HDR10 150M | `mpv 0.42.0` (`vulkan`) | 121.2 | 722.8 | 817.2 / 742.4 | 10.80 | 33.95 / 29.9% | 60.0 | 0 | `vulkan` |
| 8K HEVC HDR10 150M | `LumaCinema 0.7.0` (`WaylandSubsurface`) | 523.1 | 1196.9 | 1275.7 / 1002.9 | 12.87 | 52.49 / 53.8% | 60.0 | 0 | `vulkan` |
| 8K AV1 HDR10 100M | `mpv 0.42.0` (`vulkan`) | 141.2 | 762.7 | 360.2 / 285.5 | 9.48 | 34.97 / 28.4% | 60.0 | 0 | `vulkan` |
| 8K AV1 HDR10 100M | `LumaCinema 0.7.0` (`WaylandSubsurface`) | 462.8 | 1147.6 | 819.7 / 546.6 | 9.95 | 52.63 / 53.0% | 60.0 | 0 | `vulkan` |
| 1080p + `ArtCNN_C4F32`² | `mpv 0.42.0` (`vulkan+ArtCNN`) | 141.6 | 769.1 | 407.0 / 328.3 | 9.69 | 20.24 / 8.8% | 60.0 | 0 | `vulkan` |
| 1080p + `ArtCNN_C4F32`² | `LumaCinema 0.7.0` (`WaylandSubsurface+ArtCNN`) | 462.4 | 1247.6 | 838.6 / 564.8 | 11.66 | 37.52 / 37.8% | 60.0 | 0 | `vulkan` |
| 1080p + `CuNNy-dp4a`² | `mpv 0.42.0` (`vulkan+CuNNy`) | 81.0 | 680.5 | 377.6 / 301.6 | 9.45 | 21.10 / 8.4% | 60.0 | 0 | `vulkan` |
| 1080p + `CuNNy-dp4a`² | `LumaCinema 0.7.0` (`WaylandSubsurface+CuNNy`) | 523.4 | 1241.4 | 838.9 / 565.5 | 12.10 | 36.89 / 38.4% | 60.0 | 0 | `vulkan` |
| 1080p SDR 24fps + `MVTools` | `mpv 0.42.0` (`vf=vapoursynth`) | 81.0 | 1032.5 | 957.0 / 876.2 | 15.30 | 19.78 / 8.3% | 60.0 | 0 | `vulkan-copy` |

**Honest Boundary Notes**:
- ¹ `LumaCinema 0.7.0` RSS/PSS sums the **entire process tree** (`luma-cinema` Qt 6 Quick GUI shell ~416 MiB RSS + hosted child `mpv` Vulkan subsurface process) for an apples-to-apples comparison against standalone `mpv`. CPU/GPU watts are **total host package / board draw**, not isolated process power.
- ² `LumaCinema` `ArtCNN` and `CuNNy` presets execute the full **4-shader compound Vulkan chain** (`ArtCNN_C4F32` or `CuNNy-dp4a-4x32-DS` + `CfL_Prediction` + `SSimDownscaler` + `luma_direct_pipeline.glsl`) directly on Vulkan `gpu-next` (`60.0 fps / 0 drops`, vs pre-Route-A `10.0–12.9 fps` under OpenGL `glcompat`).
- `mpv` First Frame measures *process launch → first decoded frame*; `LumaCinema` First Frame measures *`load` RPC → child `mpv` `playback-time >= 0`* (after Cold Start → IPC).
- No claims are made for sub-100ms cold start, Dolby Vision P7 FEL/RPU, or non-`x86_64` platforms.

## Feature Comparison: `LumaCinema 0.7.0` vs Stock `mpv v0.42.0`

| Dimension | `LumaCinema 0.7.0` | Stock `mpv v0.42.0` (`--no-config`) |
|---|---|---|
| Video Backend | **Route A Tier 0 (Primary Wayland)**: `WaylandSubsurfaceMpvHost` hosting unmodified stock Vulkan `mpv 0.42+` (`--vo=gpu-next --gpu-api=vulkan --gpu-context=waylandvk --hwdec=vulkan`) in a `wl_subsurface`. **Tier 1 (X11)**: isolated `--wid` host. **Tier 2 (Fallback)**: embedded `libmpv` OpenGL interop (`MpvOpenGlFallbackAdapter` / `VulkanRingInterop`, 3-slot `RGBA16F`) + external `mpv` Vulkan `gpu-next` (Direct HDR) | Single native `gpu-next` Vulkan backend (direct `--hwdec=vulkan` zero-copy and `wp_color_management_v1`) |
| Cold Start & Memory Footprint | Full Qt 6 GUI (~460–523 ms launch → IPC; `202.5 MiB` idle PSS; ~545–657 MiB process-tree PSS on 4K `WaylandSubsurface`; `1.7 MiB` `luma-hub`) | Minimal CLI window (~61–141 ms; ~286–397 MiB PSS on 4K `vulkan` zero-copy) |
| HDR / Color Management | Stock Vulkan `mpv` (`gpu-next` / `libplacebo`) in Wayland subsurface & external Direct HDR; built-in 4-gamut Oklab pipeline, standard Wayland color/representation probing, `luma_direct_pipeline.glsl`, false color / waveform / zebra overlays | Full native HDR10 / HLG / DV P5/P8 / `tone-mapping` / `icc-profile` via CLI/config flags |
| Neural Upscaling & Shaders | Built-in presets & GUI switching (`ArtCNN`, `ArtCNN-Lite`, `CuNNy`, `FSRCNNX`, `CfL`, `SSimDownscaler`), OpenGL `glcompat` translation, A/B split comparison, `VramBudgetPolicy` low-VRAM degradation | Manual `--glsl-shaders=...` CLI/config wiring (no built-in presets or VRAM degradation) |
| Frame Interpolation | Built-in GUI toggles & VapourSynth scripts (`MVTools`, `RIFE`, NVIDIA `VK_NV_optical_flow` `libluma_nvof.so`), H.273 metadata propagation, and **automatic DV/HDR10+ safe bypass** | No built-in interpolation or NVOF plugin (requires manual `.vpy` + `--vf=vapoursynth`) |
| Audio DSP & Routing | PipeWire routing, managed **CamillaDSP** companion (bundled in Arch AUR), ReplayGain / Night Mode / Voice Clarity, gapless queue, background Hi-Res audio mini-bar | Basic PipeWire/ALSA output, `lavfi` filters, ReplayGain, gapless playback |
| Media Library & Ecosystem | Rust `luma-hub` (SQLite WAL + dual FTS5 CJK search + Landlock sandbox), **Jellyfin / Emby / Plex / OpenSubsonic**, online/remote subtitle search & download, Movie Barcodes, NFO scraping, Ticket Wallet / Scrapbook / Dialogue Jump | No media library, poster wall, remote media servers, or online subtitle search |
| GUI, Accessibility & Diagnostics | Matte Bento darkroom/gallery themes (zero live frosted blur), `BentoMotion` + `reducedMotion`, keyboard navigation, structured `--self-test --dump-pipeline-json` (`schemaVersion: 1`) | Minimal OSC overlay; no full media GUI or structured self-test JSON contract |
| Distribution (`x86_64`) | **Flatpak** (`io.github.buguj23.LumaCinema`), **Arch AUR** (`.pkg.tar.zst`), **NixOS Flake** (`flake.nix`) | Official distribution repositories |

## Repository Layout

| Path | Description |
|---|---|
| `player/` | C++23 / Qt 6 Quick application, `libmpv` & Route A `WaylandSubsurfaceMpvHost`, `VideoViewportItem`, pure standard Wayland adapters, QML views, and unit/QML/surface tests |
| `hub/` | Rust Tokio `luma-hub` daemon (SQLite WAL, Landlock, providers, subtitles, IPTV, barcode/accent extraction) |
| `shaders/` | GLSL pipelines, third-party neural presets (`shaders/presets/`), and VapourSynth scripts (`*.vpy`) |
| `packaging/` | `x86_64` packaging (Flatpak `io.github.buguj23.LumaCinema`, Arch AUR `PKGBUILD`, NixOS `flake.nix`), AppStream metainfo, and compliance/notice generators |
| `site/` | Public showcase site (`site/public/`) with WCAG 2.2 AA & CDN/offline audit policy ([`site/README.md`](site/README.md)) |
| `docs/` | Architecture ADRs, compliance inventory, and HIL notes |
| `tests/` | Python verification suites (`test_color_math.py`, `test_site_docs_parity.py`, `test_performance_harness.py`, `benchmark_mpv_compare.py`, `test_rust_notices.py`, `verify_e2e.py`, CamillaDSP & Wayland integration drivers) and schema-validated baselines (`tests/baselines/`) |
| `scripts/` | Local build/run/install helpers, `scripts/benchmark-vs-mpv.py`, and `scripts/luma-hil-check.sh` hardware diagnostics |

## Licensing

- LumaCinema's own C++/Rust/QML source code is licensed under the **MIT License** (see [`LICENSE`](LICENSE)); combined binary distributions are **NOT MIT-only** and inherit the terms of their linked/bundled components.
- Bundled third-party GLSL shader presets under [`shaders/presets/`](shaders/presets/UPSTREAM_LICENSES.md) retain their upstream **MIT** and **LGPL-3.0-or-later** licenses (`LICENSES/LGPL-3.0-or-later.txt`).
- Linked/bundled `libplacebo` (used by `mpv` `gpu-next`) is **LGPL-2.1-or-later** (`LICENSES/LGPL-2.1-or-later.txt`); bundled `CamillaDSP` is **MPL-2.0 + GPL-3.0-or-later**; all third-party Rust crates across both `luma-hub` (`hub/Cargo.lock`) and pinned `luma-camilladsp` (`packaging/ci/camilladsp-Cargo.lock`) are inventoried in [`LICENSES/THIRD_PARTY/RUST_CRATES.txt`](LICENSES/THIRD_PARTY/RUST_CRATES.txt). See [`docs/LICENSING_AND_COMPLIANCE.md`](docs/LICENSING_AND_COMPLIANCE.md) for the complete per-package inventory and corresponding-source rules.

## Linux Build & Runtime Dependencies (`x86_64`)

### Minimum Supported Baseline

| Component | Minimum Version | Notes |
|---|---|---|
| C++ compiler | GCC 13+ / Clang 17+ (C++23) | With CMake >= 3.25 and Ninja |
| Rust toolchain | Rust >= 1.88 (edition 2024) | Builds `luma-hub` daemon (optional `--features bundled-sqlite`) |
| Qt 6 | **>= 6.7** (`Base` + private Gui headers, `Quick`, `Multimedia`, `ShaderTools`, `DBus`, `QuickTest`) | Qt 6.12 recommended (used by Flatpak `org.kde.Platform//6.12` and CI) |
| `libmpv` | `mpv.pc >= 2.0` (`mpv >= 0.35`) | Direct HDR adapts CLI flags automatically across mpv 0.35–0.42+ |
| PipeWire & Vulkan | `libpipewire-0.3`, Vulkan 1.3 headers & ICD | Vulkan-first RHI with automatic OpenGL / Mesa `lavapipe`/`llvmpipe` fallback |
| Wayland protocols (optional) | `wayland-client`, `wayland-scanner`, `wayland-protocols` | Pure standard Wayland protocols (`wp_color_management_v1`, `wp_color_representation_v1`, `wp_fractional_scale_v1`, `wp_viewporter`, `zwp_idle_inhibit_manager_v1`, `wp_presentation`) probed via `wl_registry` with zero desktop-name branching |
| VapourSynth / NVOF (optional) | `VapourSynth4.h` (`ENABLE_NVOF_PLUGIN`: `ON` default auto-detects headers, `OFF` disables) | Disabled cleanly on non-NVIDIA hosts or systems without VapourSynth dev headers; pass `-DENABLE_NVOF_PLUGIN=OFF` to force-skip |
| Python 3 | Python 3.10+ (stdlib only) | Zero external packages (`numpy` is NOT required for `tests/test_color_math.py`) |

### Installation Channels (`x86_64`)

```bash
# 1. Flatpak (Universal x86_64 deliverable — org.kde.Platform//6.12)
flatpak install --user ./LumaCinema-x86_64.flatpak
flatpak run io.github.buguj23.LumaCinema

# 2. Arch Linux / CachyOS (AUR / native .pkg.tar.zst)
sudo pacman -U ./lumacinema-*-x86_64.pkg.tar.zst

# 3. NixOS (Native Flake — x86_64-linux)
nix run github:buguj23/LumaCinema#packages.x86_64-linux.default
```

### Source Build Dependencies (Arch Linux / CachyOS & NixOS DevShell)

```bash
# Arch Linux / CachyOS
sudo pacman -S --needed cmake ninja pkgconf rust \
  qt6-base qt6-declarative qt6-multimedia qt6-shadertools \
  mpv pipewire vulkan-headers vulkan-icd-loader libglvnd \
  wayland wayland-protocols liburing ffmpeg libsecret python

# NixOS / Nix Flakes devShell
nix develop
```

### Runtime Notes (Wayland Compositors & Hardware)

- **Pure Standard Wayland**: Works uniformly across KDE Plasma, GNOME, **Hyprland**, **Niri**, Sway, Weston, and Labwc via `wl_registry` protocol advertisement and XDG Desktop Portals (`org.freedesktop.portal.Inhibit`, `OpenURI`, `Secret`) with zero desktop-name branching.
- **Keyring / Credentials**: Native Rust D-Bus client supports `org.freedesktop.secrets` (`gnome-keyring` / `kwallet` / `keepassxc`) and `org.freedesktop.portal.Secret` (`SCM_RIGHTS` FD-passing + ChaCha20-Poly1305 encrypted local vault). Without either service it degrades to session RAM; credentials are never stored as plaintext in SQLite.
- **Hardware Video Decode (AMD / Intel / NVIDIA `x86_64`)**: Vulkan Video (Tier 0) and VA-API / NVDEC (Tier 1) are probed per-codec at runtime without blocking subprocess forks.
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

# 3. Color math, docs/site parity, multi-component Rust notices & shader verification (stdlib Python)
python3 tests/test_color_math.py
python3 tests/test_site_docs_parity.py
python3 tests/test_rust_notices.py
python3 packaging/ci/generate-rust-notices.py --check-lockfile-only
python3 -m py_compile shaders/*.vpy scripts/benchmark-vs-mpv.py

# 4. Install locally (~/.local without sudo, or /usr/local with sudo)
./scripts/install-local.sh

# 5. Launch from source tree
./scripts/run.sh [optional_media_path...]
```
