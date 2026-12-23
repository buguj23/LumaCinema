# LumaCinema (v0.2.1)

**Linux-First Cinema Player & Poster-Wall Media Library**  
C++23 · Qt 6.8+ Quick (tested on Qt 6.12) · `libmpv 0.42` (`gpu-next` + `libplacebo`) · Vulkan · PipeWire · Rust Tokio (`luma-hub`)

LumaCinema combines the Graphite & Light/Dark poster-wall aesthetic and HDR Look controls of **MyPlayerGO**, the home-theater audio/video tooling of **VisionMPV**, and the uncompromising playback ethos of **jellyhome-player** — built natively for modern Linux Wayland desktops.

## Architecture (v0.2.1)

1. **`luma-cinema` (C++23 + Qt 6 Quick + `libmpv` + Vulkan + PipeWire + D-Bus)**
   - **Lazy Startup & Dual Video Rendering**:
     - *Lazy Initialization*: `libmpv`, `MpvVideoItem` (`GL_RGBA16F` FBO), and Vulkan ICD probing stay unloaded while browsing the library (`0.00%` idle CPU, ~`500 MB` RSS baseline vs ~`765 MB` eager), initializing on first playback or Hardware Settings inspection.
     - *Embedded Unified GPU Mode*: Thread-safe `MpvVideoItem` (`SafeEmitter`, zero cross-thread `QPointer`, render-thread `FrameTimingBuffer`, `MPV_RENDER_PARAM_ADVANCED_CONTROL`) paired with a **pre-compiled Qt RHI post-processing shader** (`luma_post.frag.qsb`, zero runtime GLSL compilation, zero `/tmp` writes). Implements MyPlayerGO's 4 HDR Looks (`standard` / `detail` / `bright 1.35×` / `dynamic 1.58×`), AMD CAS sharpening, SDR→HDR highlight expansion, HDR saturation, **true Before-vs-After A/B split-screen** (skips black bars and A-side enhancement), bottom-left 24-scanline Luma Waveform Scope (reflects active tone/color enhancements and never overlaps right-side drawers), False Color, and display-space Peak Clipping & High-Chroma inspection. Note: when the embedded Qt Quick `ShaderEffectSource` post-pass is engaged, Qt Quick samples into its default 8-bit `ShaderEffectSource` texture; untouched 10-bit PQ HDR output is provided by Cinema Direct HDR mode.
     - *Cinema Direct HDR Mode* (`DirectHdrLauncher`): Probes a working system `mpv` binary, launches native `vo=gpu-next` (`waylandvk` / `x11vk`), attaches PQ ST.2084-aware `shaders/luma_direct_pipeline.glsl` (`//!PARAM` dynamic uniforms synced asynchronously over IPC), passes HTTP auth headers strictly via a private `0600` `--include` file (zero secrets in `/proc/<pid>/cmdline`), captures non-zero exit diagnostics, and syncs playback progress back on exit.
   - **Async Concurrency & Desktop Integration**:
     - Wall-clock `QElapsedTimer`-driven non-blocking `HubClient` with per-domain monotonic sequence numbers (prevents stale out-of-order overwrites).
     - Dedicated-pool `PipeWireController` drained before `pw_deinit()`, HDMI bitstream passthrough, Night Mode compressor + dialogue clarity EQ, and stereo downmix before `bs2b`.
     - Full MPRIS2 service with async `ScreenSaver` in-flight inhibit state machine and credential-redacted `xesam:url`.
     - Dynamic `QFontDatabase` sans-serif & monospace font selection, `RoundedImage` GPU corner masking, half-resolution `GlassIsland` blur, and virtualized `GridView`/`ListView` pages.

2. **`luma-hub` (Rust + Tokio + SQLite WAL/FTS5 + `roxmltree` VFS + Hardened MCP)**
   - Instant pure-metadata batch folder scanner (`<5 ms` for 12 files) paired with a bounded async background `ffmpeg` thumbnail queue (concurrency = 2, 5s timeout per file) and orphan thumbnail pruning.
   - Full-duration `ffprobe` + 12-point evenly-spaced Movie Barcode extraction (`extract_real_movie_barcode_async`).
   - Pure SQLite `FTS5` virtual-table index routing (`EXPLAIN QUERY PLAN` verified on 10,000 rows), query-param-aware live-stream anti-pollution, and EOF `resume_sec = 0.0` clamping.
   - Namespace-agnostic, UTF-8-safe WebDAV/OpenList PROPFIND parser built on `roxmltree` + Jellyfin/Emby `/Users/{id}/Items` browsing; credentials are NEVER embedded in `playUrl` (passed in-memory via `httpHeaders`).
   - **Hardened MCP 2025-03-26 Server** (`--mcp-stdio` and HTTP `127.0.0.1:47800/mcp`): atomically created `0600` 256-bit Bearer token (`subtle` constant-time compare), strict loopback `Host` validation (blocks DNS rebinding), cross-origin `Origin` blocking, bounded headers (`431` on >64 headers), `Transfer-Encoding: chunked` support, and clean `SIGINT`/`SIGTERM` socket removal.

## Build, Test & Run

```bash
# 1. Rust Hub: clippy + unit tests (9 tests incl. 10k FTS5 EXPLAIN, WebDAV roxmltree, MCP security, 60s barcode) + release build
cargo clippy --manifest-path hub/Cargo.toml --all-targets -- -D warnings
cargo test --manifest-path hub/Cargo.toml
cargo build --manifest-path hub/Cargo.toml --release

# 2. C++23 Player & CTest unit tests (HubClient 1.4s delayed RPC + stale order, HwDecRouter, UrlSanitizer)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
ctest --test-dir build --output-on-failure

# 3. Sandboxed E2E, Security & Quantitative A/B Suite (never touches user ~/.local/share/lumacinema)
python3 tests/verify_e2e.py

# 4. Launch
./scripts/run.sh [optional_video_path]
```
