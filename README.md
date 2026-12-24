# LumaCinema (v0.4.0)

**Linux-First Darkroom HDR Cinema Player & Personal Film Archive**  
C++23 · Qt 6.12 Quick · `libmpv 0.42` (`gpu-next` + `libplacebo v7.387`) · Vulkan 1.4 · PipeWire 1.6 · VapourSynth (16-bit MVTools & Practical-RIFE 4.25) · Rust Tokio (`luma-hub`)

LumaCinema v0.4 (**「光影暗房 · Cinema Atelier」**) pairs an editorial full-bleed darkroom & ivory gallery interface with a modern Linux Wayland HDR, Oklab perceptual color, neural GLSL upscaling, and optical-flow playback engine.

## Highlights in v0.4.0

1. **「光影暗房 · Cinema Atelier」Full-Bleed UI & Performance Overhaul**
   - **Edge-to-Edge Cinema Stage**: Replaces the SaaS sidebar with a floating 52px adaptive top navigation bar, full-bleed hero stage with Oklch ambient tone veil, optical monospace technical spec ruler, and bottom-right **35mm Contact Sheet** frame switcher.
   - **Curated Magazine Rhythm**: 16:9 widescreen *Continue Watching* cards with real-time `Ends At HH:MM`, home-canvas physical **Cinema Boarding-Pass Ticket Strip** with 12-point Movie Barcodes, and a frameless 2:3 archival poster wall.
   - **IINA-Grade Floating Cinema Pill**: Single-layer darkroom control island (zero 4-pass live GPU blur overhead), chapter-notched Frame Ruler scrubber with real thumbnail preview, disciplined 5-button layout + origin-anchored *More* popover, and whisper-quiet top telemetry.
   - **Cache & Persistence Polish**: Discrete aspect-bucketed `RoundedImage` (100% cache hit on window resize), persistent scroll/hero state across route switches, and uninterrupted background Hi-Res audio playback with a compact floating mini-bar.

2. **2026 Modern Color, Upscaling & Frame Interpolation (`luma-cinema`)**
   - **Exact EOTF & Oklab Chroma**: Both `luma_post.frag.qsb` (embedded Qt RHI) and `luma_direct_pipeline.glsl` (Direct HDR) run exact piecewise sRGB / ST.2084 PQ curves, Rec.709 & BT.2020 Oklab perceptual chroma enhancement, linear-light AMD CAS, and calibrated False Color / Waveform / Zebra scopes.
   - **mpv v0.42 + libplacebo v7.387**: Adaptive `spline` tone mapping default, `--target-colorspace-hint-mode=source-dynamic`, `--target-contrast=auto`, `--hdr-peak-percentile=99.995`, native `--sub-hdr-peak=sdr` / `--image-subs-hdr-peak=sdr`, real Dolby Vision / HDR10+ track probing, and full live IPC parity for Direct HDR.
   - **Neural GLSL & Optical Flow**: `ArtCNN_C4F32`, `CuNNy 4x32 DS` (backed by real Vulkan `VkPhysicalDeviceShaderIntegerDotProductFeatures` DP4a probing), `FSRCNNX`, `CfL_Prediction`, `SSimDownscaler`, **16-bit end-to-end MVTools** (`60.0 fps` locked, 0 drops), and **Practical-RIFE 4.25** (3-tier TRT → `vs-mlrt` CUDA FP16 → `librife` NCNN-Vulkan with scene-cut protection and H.273 color preservation).
   - **Persistent Multiplexed IPC & PipeWire 1.6 Hot-Plug**: Single persistent async `QLocalSocket` RPC channel, background `pw_thread_loop` sink hot-plug listener, `dynaudnorm` Night Mode, Bauer `bs2b=profile=jmeier` headphone crossfeed, D-Bus `FileManager1.ShowItems`, and rich MPRIS2 art/metadata.

3. **Modernized Rust Media Hub (`luma-hub v0.4.0`)**
   - Concurrent multiplexed Unix JSON-RPC handler (`tokio::spawn` per request over persistent socket).
   - Indexed `spec_flags` bitmask for instant 4K/HDR/DV/Hi-Res filtering + dual `FTS5` (`unicode61` + `trigram` for O(log N) CJK substring search).
   - FFmpeg `libplacebo` (`spline` + `perceptual`) cover & 12-point Movie Barcode pipeline with size+mtime cache invalidation and 24-hue-bucket **Oklch perceptual accent color** extraction.
   - Modern Jellyfin 10.9+/10.10+ API & `MediaBrowser` auth, extended NFO metadata (`genre`/`director`/`studio`/`actor`/`uniqueid`), IPTV `tvg-logo` & `#EXTVLCOPT` header parsing, and **MCP 2025-06-18** Streamable HTTP (`POST`/`GET`/`DELETE`).

## Build, Test & Run

```bash
# 1. Rust Hub: clippy (-D warnings) + 19 unit tests + release build
cargo clippy --manifest-path hub/Cargo.toml --all-targets -- -D warnings
cargo test --manifest-path hub/Cargo.toml
cargo build --manifest-path hub/Cargo.toml --release

# 2. C++23 Player & CTest unit tests
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
ctest --test-dir build --output-on-failure

# 3. Install locally to /usr/local
sudo ./scripts/install-local.sh

# 4. Launch
./scripts/run.sh [optional_video_path]
```
