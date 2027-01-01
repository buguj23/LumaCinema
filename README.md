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
- Sub-100ms cold start is **not** claimed. Full reproducible measurements comparing `LumaCinema v0.7.0` (embedded `libmpv_gl_interop` mode) against unconfigured stock `/usr/bin/mpv v0.42.0` (`--no-config`, both `--hwdec=vulkan` zero-copy and `--hwdec=vulkan-copy`) are reported below.
- Verification spans four CI workflows (`CI Fast`, `CI Cross-Distro`, `CI Headless`, `CI Packaging`), expanded ASan/UBSan + CamillaDSP PR checks, `scripts/luma-hil-check.sh` (explicitly separating software fallback, VA-API DMA-BUF, SDR output, and physical HDR scanout), and stress/soak/RAPL harnesses.

## Benchmark Comparison: `LumaCinema 0.7.0` vs Stock `mpv v0.42.0`

**Test environment** (`2027-01-01`, single-run steady-state measurement, **not** synthetic):
- **Hardware**: Intel Core i9-13950HX · NVIDIA GeForce RTX 4060 Laptop GPU (`driver 620.85.02`) · CachyOS Linux `7.4.0-6-cachyos` · KDE Plasma Wayland (`wayland-1`)
- **Stock reference**: `/usr/bin/mpv v0.42.0 --no-config --no-audio` (`libplacebo v7.387.0`, `FFmpeg n9.1`), window pixel size matched (`1600×1000` for 4K/8K/interpolation; `2560×1600` for 1080p neural upscaling so `1.333× > 1.3×` actively triggers neural shaders)
- **System idle baseline** (measured via `intel-rapl:0/energy_uj` + `nvidia-smi`): CPU Package **`4.14 W`** · GPU **`7.98 W`** (`1.1%` util, **`1275 MiB`** VRAM used by desktop session)
- **Timing column note**: `mpv` `首帧` measures *process launch → first decoded frame*; `LumaCinema` `首帧` measures *`load` RPC → `hasVideoFrame`* (after `冷启动→IPC`). Steady-state window is `5 s` after warmup (`2.0 s` for `mpv`, `3.5–6.0 s` for `LumaCinema`). CPU/GPU watts are **total system package / board draw** (not isolated process power).
- **Samples**: Real files from `/home/buguj/视频/测试样片/` (`4K HEVC HDR10 100M`, `4K AV1 HDR10 100M`, `4K DV P5`, `8K HEVC HDR10 150M`, `1080p DV P8.1`, `Hybrid HDR10Plus DV`), plus a local `1080p 23.976fps SDR` MKV (`HELLO WORLD`) to exercise active non-DV frame interpolation.

### A. Decode, Shaders & Composite Shader Chains

| 场景 / 样片 | 播放器 / 模式 | 窗口像素 | 冷启动→IPC (ms) | 首帧 (ms) | RSS / PSS (MiB) | CPU% | CPU 包功耗 (W) | GPU 功耗 (W) / 占用 | 显存总占用 (MiB) | 实测 FPS | 丢帧 | 帧耗时 p50/p99 (ms) | 实际解码路径 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| 4K HEVC HDR10 100M（基准） | `mpv 0.42.0` (`vulkan` 零拷贝) | 1600×1000 | 840 | 1041 | 601.7 / 437.4 | 15.9% | 4.43 | 19.10 / 20.9% | 2045 | 58.1 | 0 | — | `vulkan` |
| 4K HEVC HDR10 100M（基准） | `mpv 0.42.0` (`vulkan-copy`) | 1600×1000 | 62 | 1150 | 834.8 / 599.6 | 78.6% | 5.36 | 20.77 / 27.1% | 2142 | 59.9 | 0 | — | `vulkan-copy` |
| 4K HEVC HDR10 100M（基准） | `LumaCinema 0.7.0`（内嵌） | 1600×1000 | 360 | 250 | 1149.0 / 825.7 | 163.6% | 29.57 | 43.06 / 55.6% | 1887 | 60.0 | 0 | 16.70 / 33.47 | `software`¹ |
| 4K HEVC HDR10 100M + `SSimDownscaler`（单着色器） | `mpv 0.42.0` (`vulkan-copy`) | 1600×1000 | 61 | 1309 | 860.7 / 625.6 | 75.0% | 5.73 | 23.27 / 29.5% | 2243 | 60.1 | 0 | — | `vulkan-copy` |
| 4K HEVC HDR10 100M + `SSimDownscaler`（单着色器） | `LumaCinema 0.7.0`（内嵌） | 1600×1000 | 391 | 205 | 1207.7 / 884.6 | 166.2% | 29.76 | 47.02 / 59.6% | 2049 | 59.9 | 0 | 16.71 / 33.49 | `software`¹ |
| 4K HEVC HDR10 100M + `CfL + SSim`（复合着色器） | `mpv 0.42.0` (`vulkan-copy`) | 1600×1000 | 65 | 1357 | 862.0 / 626.7 | 79.1% | 5.94 | 43.22 / 39.6% | 2406 | 60.1 | 0 | — | `vulkan-copy` |
| 4K HEVC HDR10 100M + `CfL + SSim`（复合着色器） | `LumaCinema 0.7.0`（内嵌） | 1600×1000 | 402 | 264 | 1211.1 / 884.6 | 164.6% | 29.19 | 53.26 / 67.2% | 2243 | 59.6 | 0 | 16.73 / 34.80 | `software`¹ |
| 4K AV1 HDR10 100M（基准） | `mpv 0.42.0` (`vulkan` 零拷贝) | 1600×1000 | 63 | 962 | 458.5 / 294.2 | 14.1% | 4.21 | 20.77 / 20.1% | 1950 | 59.2 | 0 | — | `vulkan` |
| 4K AV1 HDR10 100M（基准） | `mpv 0.42.0` (`vulkan-copy`) | 1600×1000 | 61 | 1233 | 722.1 / 486.4 | 75.7% | 5.62 | 20.21 / 26.7% | 2051 | 59.9 | 0 | — | `vulkan-copy` |
| 4K AV1 HDR10 100M（基准） | `LumaCinema 0.7.0`（内嵌） | 1600×1000 | 399 | 280 | 1248.9 / 926.1 | 194.4% | 25.95 | 43.01 / 55.3% | 1864 | 59.2 | 0 | 16.92 / 34.00 | `software`¹ |
| 4K DV Profile 5（基准） | `mpv 0.42.0` (`vulkan-copy`) | 1600×1000 | 61 | 1490 | 858.2 / 622.8 | 77.6% | 5.95 | 18.20 / 29.4% | 2215 | 60.4 | 0 | — | `vulkan-copy` |
| 4K DV Profile 5（基准） | `LumaCinema 0.7.0`（内嵌） | 1600×1000 | 419 | 268 | 1201.7 / 874.8 | 181.3% | 30.76 | 42.99 / 54.2% | 1868 | 59.8 | 0 | 16.75 / 33.62 | `software`¹ |
| 8K HEVC HDR10 150M（极端压力） | `mpv 0.42.0` (`vulkan` 零拷贝) | 1600×1000 | 61 | 1011 | 945.6 / 781.4 | 23.8% | 4.67 | 33.34 / 33.3% | 2814 | 59.7 | 0 | — | `vulkan` |
| 8K HEVC HDR10 150M（极端压力） | `mpv 0.42.0` (`vulkan-copy`) | 1600×1000 | 103 | 1642 | 1798.8 / 1486.0 | 110.3% | 37.18 | 32.42 / 41.0% | 3405 | 42.6 | 164 | — | `vulkan-copy` |
| 8K HEVC HDR10 150M（极端压力） | `LumaCinema 0.7.0`（内嵌） | 1600×1000 | 422 | 445 | 2305.0 / 1967.0 | 596.5% | 44.58 | 37.12 / 38.4% | 2615 | 7.5 | 258 | 129.28 / 175.01 | `software`¹ |
| 1080p DV P8.1 放大（基准） | `mpv 0.42.0` (`vulkan-copy`) | 2560×1600 | 1151 | 1457 | 669.0 / 445.2 | 21.2% | 31.15 | 19.78 / 16.8% | 2123 | 59.9 | 13 | — | `vulkan-copy` |
| 1080p DV P8.1 放大（基准） | `LumaCinema 0.7.0`（内嵌） | 2560×1600 | 409 | 247 | 818.5 / 502.0 | 88.9% | 6.17 | 35.10 / 38.1% | 1821 | 59.9 | 0 | 16.70 / 33.41 | `software`¹ |
| 1080p DV P8.1 + `ArtCNN-Lite` (`C4F16+SSim`) | `mpv 0.42.0` (`vulkan-copy`) | 2560×1600 | 65 | 2870 | 672.2 / 448.4 | 26.1% | 31.97 | 64.35 / 54.2% | 3080 | 59.5 | 6 | — | `vulkan-copy` |
| 1080p DV P8.1 + `ArtCNN-Lite` (`C4F16+SSim`²) | `LumaCinema 0.7.0`（内嵌） | 2560×1600 | 444 | 1246 | 901.6 / 578.9 | 96.3% | 8.47 | 82.31 / 100.0% | 2743 | 53.2 | 36 | 20.66 / 21.00 | `software`¹ |
| 1080p DV P8.1 + `ArtCNN` (`C4F32+CfL+SSim`) | `mpv 0.42.0` (`vulkan-copy`) | 2560×1600 | 14320 | 14332 | 698.6 / 480.9 | 25.8% | 4.65 | 51.03 / 81.6% | 3288 | 57.4 | 241³ | — | `vulkan-copy` |
| 1080p DV P8.1 + `ArtCNN` (`C4F32+CfL+SSim`²) | `LumaCinema 0.7.0`（内嵌） | 2560×1600 | 373 | 1329 | 913.3 / 593.9 | 96.5% | 8.54 | 55.38 / 96.7% | 3363 | 10.0 | 269 | 100.31 / 109.39 | `software`¹ |
| 1080p DV P8.1 + `CuNNy` (`4x32+CfL+SSim`) | `mpv 0.42.0` (`vulkan-copy`) | 2560×1600 | 63 | 13329 | 703.9 / 484.4 | 20.9% | 4.53 | 72.78 / 87.3% | 3344 | 54.2 | 223³ | — | `vulkan-copy` |
| 1080p DV P8.1 + `CuNNy` (`4x32+CfL+SSim`²) | `LumaCinema 0.7.0`（内嵌） | 2560×1600 | 391 | 318 | 891.3 / 568.6 | 83.8% | 8.17 | 56.81 / 100.0% | 3281 | 12.9 | 249 | 75.32 / 158.90 | `software`¹ |

### B. Frame Interpolation (`MVTools` / `NVOF` / `RIFE` & DV/HDR10+ Safe Bypass)

| 场景 / 样片 | 播放器 / 模式 | 冷启动→IPC (ms) | 首帧 (ms) | RSS / PSS (MiB) | CPU% | CPU 包功耗 (W) | GPU 功耗 (W) / 占用 | 显存总占用 (MiB) | 实测输出 FPS | 丢帧 | 说明 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| Hybrid HDR10+ / DV P7 (`24fps`) + `MVTools` | `mpv 0.42.0`（无补帧对照） | 62 | 1238 | 1222.3 / 925.2 | 59.9% | 4.73 | 17.15 / 18.6% | 2639 | 24.0 | 0 | 24fps 基准 |
| Hybrid HDR10+ / DV P7 (`24fps`) + `MVTools` | `LumaCinema 0.7.0`（内嵌） | 403 | 241 | 2185.9 / 1800.3 | 180.0% | 20.05 | 30.26 / 39.1% | 1878 | 24.0 | 0 | `user-data=14/9/16/1` 自动旁路保动态元数据 |
| 1080p SDR `24fps`（基准） | `mpv 0.42.0` (`vulkan-copy`) | 81 | 1130 | 698.2 / 470.6 | 16.0% | 19.01 | 17.11 / 5.8% | 2013 | 24.0 | 4 | — |
| 1080p SDR `24fps`（基准） | `LumaCinema 0.7.0`（内嵌） | 380 | 235 | 872.8 / 548.7 | 45.8% | 5.35 | 23.55 / 34.9% | 1696 | 24.3 | 0 | `p50=41.40 / p99=86.27 ms` |
| 1080p SDR `24fps` + `MVTools` | `mpv 0.42.0` (`vf=vapoursynth`) | 61 | 1176 | 1549.4 / 1328.4 | 121.9% | 11.24 | 17.95 / 13.2% | 1929 | `vfFps=59.9` | 0 | `estimated-frame-number` 记源帧 `24.0` |
| 1080p SDR `24fps` + `MVTools` | `LumaCinema 0.7.0`（内嵌） | 437 | 339 | 1478.1 / 1153.7 | 143.6% | 17.33 | 26.61 / 37.5% | 1700 | 60.1 | 0 | 真实插帧至 60fps，`p50=16.65 / p99=33.36 ms` |
| 1080p SDR `24fps` + `NVOF` | `mpv 0.42.0` (`luma_nvof_interp.vpy`) | 63 | 1474 | 1279.2 / 998.1 | 236.4% | 11.87 | 20.36 / 4.9% | 2036 | —⁴ | — | 图初始化中（短预热窗口未出稳态帧） |
| 1080p SDR `24fps` + `NVOF` | `LumaCinema 0.7.0`（内嵌） | 370 | 512 | 1463.4 / 1106.1 | 217.8% | 13.49 | 20.88 / 35.3% | 1826 | —⁴ | — | 图初始化中（短预热窗口未出稳态帧） |
| 1080p SDR `24fps` + `RIFE` (`librife`) | `mpv 0.42.0` (`luma_rife_interp.vpy`) | 63 | 1870 | 2170.6 / 1764.0 | 152.9% | 23.22 | 59.26 / 69.8% | 3884 | —⁴ | — | Vulkan NCNN 编译/预热中 |
| 1080p SDR `24fps` + `RIFE` (`librife`⁵) | `LumaCinema 0.7.0`（内嵌） | 418 | 3573 | 1921.8 / 1547.4 | 66.3% | 10.58 | 51.62 / 61.3% | 2628 | —⁴ | — | 需 `LUMA_ALLOW_EMBEDDED_RIFE=1`（默认仅建议 Direct HDR） |

**诚实结论与说明**：
- ¹ 在本次自动化基准（`set_shader_preset` / `set_interpolation_mode` 与 `load` 紧接执行）下，`LumaCinema 0.7.0` 内嵌模式落入 `software`（CPU 解码，如 4K CPU 包功耗 `25.95–30.76 W`，8K 仅 `7.5 fps`），而单独调试启动 `4K_HEVC_HDR10` 且未并发切换策略时可命中 `vulkan-copy`。相比之下，原版 `mpv 0.42.0 --hwdec=vulkan` 零拷贝在 `4K/8K HDR10` 仅 **`4.21–4.67 W` CPU** 且 `8K 150M` 稳跑 **`59.7 fps / 0 丢帧`**——这说明 **高码率 4K/8K 与重型着色器场景目前应优先点击「影院直出（Direct HDR）」调用外部 Vulkan `gpu-next` 后端**。
- ² 内嵌 `libmpv` 使用 OpenGL 互操作，`ShaderChainManager` 会自动将 `ArtCNN` / `CuNNy` 转译为 `glcompat`（无 Vulkan `dp4a`）。因此 `2560×1600` 下 `ArtCNN_C4F32 + CfL + SSim` 与 `CuNNy + CfL + SSim` 在内嵌模式仅 `10.0–12.9 fps`（GPU 100% 满载），而同着色器链在 `mpv 0.42.0` Vulkan (`gpu-next`) 下可达 **`54.2–57.4 fps`**（`Direct HDR` 使用的正是 Vulkan `gpu-next`）。
- ³ `mpv` 在 `ArtCNN_C4F32` / `CuNNy` 首次加载 Vulkan 着色器编译耗时约 `13–14 s`，期间计入较多的启动/编译期丢帧；编译缓存建立后稳态运行明显更流畅。
- ⁴ `NVOF` 与 `RIFE` 在本次 `5 s` 稳态短窗口内尚处于 VapourSynth/Vulkan 算子预热阶段（`0` 稳态计数帧），未编造 FPS；`NVOF` 此前已在独立插件验证中测得 30 fps 源 `59.4 fps`。
- ⁵ 内嵌模式下 `RIFE` 默认受保护拦截（提示改用 Direct HDR 隔离进程），本次通过 `LUMA_ALLOW_EMBEDDED_RIFE=1` 强制放行测量。

## Feature Comparison: `LumaCinema 0.7.0` vs Stock `mpv v0.42.0`

| 维度 | `LumaCinema 0.7.0` | 原版 `mpv v0.42.0` (`--no-config`) |
|---|---|---|
| 核心视频后端 | 默认内嵌 `libmpv` OpenGL 互操作（`VulkanRingInterop` 三槽 `RGBA16F`）+ 一键外部 `mpv` Vulkan `gpu-next`（Direct HDR）+ 默认关闭的实验性原生 `FFmpeg`/`libplacebo` 引擎（当前为 Rec.709 SDR CPU 解码） | 单一原生 `gpu-next` Vulkan 后端（支持直接 `--hwdec=vulkan` 零拷贝与 `color-management-v1`） |
| 冷启动速度与极简内存 | 完整 Qt 6 GUI 约 `360–444 ms`（`RSS ~818–1249 MiB`） | 无 GUI 约 `61–103 ms`（`vulkan` 零拷贝 `RSS ~459–946 MiB`） |
| HDR / DV / 色彩管理 | Direct HDR 直通外部 `mpv gpu-next`；内建 4 色域 Oklab 数学管线、`DisplayColorProbe`（KWin ICC/`colord`/DRM EDID）、`luma_direct_pipeline.glsl`、伪色/波形/斑马纹；原生引擎支持 deband / 8-bit 抖动 / 3D `.cube` LUT / 自定义 SDR `.icc` | 原生完整 HDR10 / HLG / DV P5/P8 / `tone-mapping` / `icc-profile` 支持（需手动配置参数） |
| 神经超分与着色器链 | 内置预设与 GUI 一键切换（`ArtCNN` / `ArtCNN-Lite` / `CuNNy` / `FSRCNNX` / `CfL` / `SSimDownscaler`）、OpenGL `glcompat` 自动转译、A/B 分屏对比、低显存自适应降级（`VramBudgetPolicy`） | 仅原生命令行/配置文件挂载 `--glsl-shaders=...`（无内置预设/GUI/自动降级） |
| 补帧（MVTools / NVOF / RIFE） | 内置 GUI 开关与 VapourSynth 脚本，自带 `VK_NV_optical_flow` 硬件插件 `libluma_nvof.so`、H.273 传递与 **DV/HDR10+ 自动旁路保护** | 无内置补帧或 NVOF 插件（需用户自行编写 `.vpy` 与配置 `--vf=vapoursynth`） |
| 音频 DSP 与发烧控制 | 集成 PipeWire 路由、受管 **CamillaDSP** 伴随进程（原生包随附）、ReplayGain / 深夜压限 / 人声增强、无缝队列、独立后台 Hi-Res 音频迷你栏 | 基础 PipeWire/ALSA 输出、内置 `lavfi`/ReplayGain/无缝播放（无内建 CamillaDSP 管理或 Hi-Res 音频 UI） |
| 媒体库 / 私有服 / 字幕生态 | 独立 Rust `luma-hub`（SQLite WAL + 双 FTS5 1–2 字中文召回 + Landlock 沙箱 + MCP `2025-11-25`）、**Jellyfin / Emby / Plex / OpenSubsonic** 原生对接、**在线/远端字幕搜索下载**、Movie Barcode、NFO 刮削、影票/帧剪贴簿/台词跳转 | 无媒体库、无海报墙、无 Jellyfin/Plex/Subsonic 对接、无在线字幕搜索 |
| GUI / 无障碍 / 诊断 | Matte Bento 暗房/画廊双主题（无实时毛玻璃模糊）、`BentoMotion` 与 `reducedMotion`、全键盘导航、实时管线透视 JSON 与 `--self-test` | 极简 OSC 控制条，无完整媒体管理 GUI 或结构化管线体检 JSON |
| 脚本与极客扩展性 | 本地 Unix Socket 验证/控制 IPC + MCP 接口 + 自定义 GLSL 着色器目录（**暂不支持 mpv Lua/JS 插件生态**） | 极其成熟的 Lua / JavaScript / JSON IPC 脚本生态 |
| 分发与合规 | 原生 `.deb`/`.rpm`/`.pkg.tar.zst`（`x86_64`/`aarch64`）+ Flatpak + Portable AppImage（含完整 Ubuntu 媒体源码归档与 `RUST_CRATES.txt`） | 各发行版官方仓库原生包 |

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
