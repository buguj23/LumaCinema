# LumaCinema (v0.3.0)

**Linux-First HDR Cinema Player & Poster-Wall Media Library**  
C++23 · Qt 6.8+ Quick (tested on Qt 6.12) · `libmpv 0.42` (`gpu-next` + `libplacebo`) · Vulkan · PipeWire · Rust Tokio (`luma-hub`)

LumaCinema combines the Graphite & Light/Dark poster-wall aesthetic, keyboard-first cinema UX, and HDR Look controls of **MyPlayerGO**, the home-theater A/V tooling of **VisionMPV**, and the uncompromising playback ethos of **jellyhome-player** — built natively for modern Linux Wayland desktops.

## Measured Benchmarks (Arch Linux · Wayland · RTX 4060 Laptop)

| Metric | v0.2.1 | **v0.3.0** |
| :--- | :---: | :---: |
| `luma-hub` idle OS threads | 42 | **3** (`worker_threads = 2`) |
| Empty-library idle RSS (`luma-cinema`) | 500.4 MB | **318.4 MB** (`-182.0 MB`) |
| Poster-wall RSS | 667.5 MB (8 posters) | **376.8 MB (15 posters)** (`-290.7 MB`) |
| Idle CPU (`library`, 2s sample) | 0.00% | **0.00%** |
| 4K60 10-bit HEVC + Bright + CAS + A/B + Waveform + GlassDrawer | 17.17 ms p99 | **17.10 ms p99** (`60.00 fps` locked, 300 frames) |
| 15-file pure-metadata folder scan | ~5 ms | **5.1 ms** (async bounded thumbs, concurrency = 2) |
| Pure Rec.709 SMPTE Mode-3 false crimson alarm | — | **0.00%** (broadcast zebra highlight inspector) |
| QML runtime errors (`stderr`) | 1 (`Theme.formatBytes`) | **0** |

## Architecture & Key Features (v0.3.0)

1. **`luma-cinema` (C++23 + Qt 6 Quick + `libmpv` + Vulkan + PipeWire + D-Bus)**
   - **Ultra-Low-Memory Native UI Pipeline**:
     - `QQuickWindow::NativeTextRendering` (crisp KDE Plasma-grade CJK FreeType glyphs; eliminates Qt Quick's 40–120 MB CJK SDF distance-field atlas bloat).
     - Async C++ `RoundedImageProvider` (`image://rounded/...`, `ForceAsynchronousImageLoading`) with libjpeg DCT pre-scaling and antialiased `QPainterPath` corner masking — zero `MultiEffect`, zero custom `ShaderEffect`, zero offscreen FBOs on the poster wall.
     - On-demand `Loader` instantiation for all 7 shell views, visibility-gated `GlassIsland` blur layers, and lazy `libmpv`/`VulkanTelemetry` initialization.
   - **Dual Video Rendering & Cinema UX**:
     - *Embedded Unified GPU Mode*: Mutex-guarded `FrameTimingBuffer` inside `MpvVideoItem` (zero C++ data race UB), `MPV_RENDER_PARAM_ADVANCED_CONTROL`, and pre-compiled Qt RHI post-shader (`luma_post.frag.qsb`, zero runtime GLSL compilation). Supports MyPlayerGO's 4 HDR Looks (`standard` / `detail` / `bright 1.35×` / `dynamic 1.58×`), interactive PQ/tone-mapping curve preview, AMD CAS sharpening, Anime4K / FSRCNNX / Deband presets, **true Before-vs-After A/B split-screen**, bottom-left 24-scanline Luma Waveform Scope, False Color, and broadcast Zebra Highlight inspection. Note: when the embedded Qt Quick `ShaderEffectSource` post-pass is engaged, Qt Quick samples into its default 8-bit `ShaderEffectSource` texture; untouched 10-bit PQ HDR output is provided by Cinema Direct HDR mode.
     - *Cinema Direct HDR Mode* (`DirectHdrLauncher`): Launches native `vo=gpu-next` (`waylandvk` / `x11vk`) with PQ ST.2084-aware `shaders/luma_direct_pipeline.glsl`, atomic `0600` `--include` header files (zero TOCTOU, zero secrets in `/proc/<pid>/cmdline`), live async IPC forwarding (`pause`/`seek`/`volume`/`mute`/`speed`) + MPRIS2 status sync, and exit-time resume sync.
     - *MyPlayerGO Cinema & Desktop UX*: `HdrSplash` opening badge (Dolby Vision / HDR10+ / HDR10 / HLG), `MusicStage` spinning vinyl turntable + animated tonearm for lossless audio (`FLAC`/`WAV`/`DSF`), `StatsOverlay` (`Shift+I`) with 60s bitrate sparkline, chapter-aware `SkipButton` with 5s Undo, live IPTV `ChannelsCard` + Live playback bar, `TicketCue` & boarding-pass `TicketCard` with 2× HD PNG export/clipboard copy, `OpenUrlModal` (`Ctrl+U`), `DropGuide`, `ContextMenu`, `SearchDropdown`, full Subtitle Style panel (HDR-only dim + `ASS 原样保留` default ON), 3 Home Styles (`片库墙`/`欢迎页`/`媒体中心`), automatic TV Series `SxxExx` grouping, time-grouped History, 3-way Light/Dark/System theme (with permanently dark high-contrast cinema player controls), Shortcuts cheatsheet, and AI MCP visual console with live Read-Only toggle.
   - **Concurrency, Auth Replay & Desktop Integration**:
     - Non-blocking `HubClient` with `QElapsedTimer` wall-clock timeouts, per-domain monotonic sequence numbers, real `library.thumb_status` polling, and `source_id` same-origin auth replay for History/Favorites/Tickets/Queue.
     - Dedicated-pool `PipeWireController` drained safely before `pw_deinit()`, HDMI bitstream passthrough, Night Mode compressor + dialogue clarity EQ, and stereo downmix before `bs2b`.
     - Full MPRIS2 service with async `ScreenSaver` in-flight inhibit state machine and credential-redacted `xesam:url`.

2. **`luma-hub` (Rust + Tokio `worker_threads = 2` + SQLite WAL/FTS5 + `roxmltree` VFS + Hardened MCP)**
   - Pure-metadata batch folder scanner with nested subdirectory ghost pruning, intra-word hyphen preservation (`Spider-Man`, `WALL-E`), escaped `LIKE` wildcard bookmark queries, and globally bounded async `ffmpeg` thumbnail workers (`format=yuvj420p`, atomic `.tmp` rename, concurrency = 2, 5s timeout).
   - Full-duration `ffprobe` + 12-point HDR-tone-mapped Movie Barcode extraction (`zscale`/`tonemap=hable` with SDR fallback) and on-demand scrubber frame preview.
   - SQLite `FTS5` virtual-table index routing with punctuation-safe tokenization + multi-token AND fallback (`"Spider-Man"`, `"WALL-E"`, `"地球 4K"` all hit accurately).
   - Namespace-agnostic `roxmltree` WebDAV/OpenList PROPFIND parser with strict same-origin SSRF auth blocking, reverse-proxy origin rewrite, `/` boundary prefix stripping, 8 MiB response cap, and Jellyfin/Emby `/Users/{id}/Items` pagination.
   - **Hardened MCP 2025-03-26 Server** (`--mcp-stdio` and HTTP `127.0.0.1:47800/mcp`): atomic `0600` 256-bit Bearer token (`subtle` constant-time compare), strict loopback `Host` & `Origin` checks, bounded headers (`431`), `Transfer-Encoding: chunked`, full `tools/list` `inputSchema`, and live `mcp_read_only` lock.

## Build, Test & Run

```bash
# 1. Rust Hub: clippy (-D warnings) + 13 unit tests + release build
cargo clippy --manifest-path hub/Cargo.toml --all-targets -- -D warnings
cargo test --manifest-path hub/Cargo.toml
cargo build --manifest-path hub/Cargo.toml --release

# 2. C++23 Player & CTest unit tests
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
ctest --test-dir build --output-on-failure

# 3. Sandboxed E2E, Security, Memory, Mode-3 & Zero-QML-Error Suite (never touches ~/.local/share/lumacinema)
python3 tests/verify_e2e.py

# 4. Launch
./scripts/run.sh [optional_video_path]
```
