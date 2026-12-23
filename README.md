# LumaCinema (v0.2.0)

**Linux-First Cinema Player & Poster-Wall Media Library**  
C++23 · Qt 6.8+ Quick (tested on Qt 6.12) · `libmpv 0.42` (`gpu-next` + `libplacebo`) · Vulkan · PipeWire · Rust Tokio (`luma-hub`)

LumaCinema combines the Graphite & Light/Dark poster-wall aesthetic and HDR Look pipeline of **MyPlayerGO**, the home-theater audio/video depth of **VisionMPV**, and the uncompromising playback ethos of **jellyhome-player** — engineered natively for modern Linux Wayland desktops.

## Architecture (v0.2.0)

1. **`luma-cinema` (C++23 + Qt 6 Quick + `libmpv` + Vulkan + PipeWire + D-Bus)**
   - **Dual Video Rendering Pipeline**:
     - *Embedded Unified GPU Mode*: 16-bit floating-point (`GL_RGBA16F`) `libmpv` FBO (`MPV_RENDER_PARAM_ADVANCED_CONTROL`) inside Qt Quick with a **pre-compiled Qt RHI post-processing shader** (`luma_post.frag.qsb`, zero runtime GLSL compilation, zero `/tmp` writes) implementing MyPlayerGO's 4 HDR Looks (`standard` / `detail` / `bright` non-clipping tone lift / `dynamic`), AMD CAS sharpening, SDR→HDR expansion, HDR saturation, **true Before-vs-After A/B split-screen** mapped strictly to active video bounds, 64-scanline bottom-right Luma Waveform Scope, False Color, and linear BT.2020→Rec.709 out-of-gamut inspection.
     - *Cinema Direct HDR Mode*: Native `mpv` `vo=gpu-next` (`waylandvk` / `x11vk` auto-detected) with `wp_color_manager_v1` 10-bit PQ/HLG HDR, Dolby Vision Profile 7 EL, unified `shaders/luma_direct_pipeline.glsl` (`//!PARAM` dynamic uniforms synced live via IPC), full state handoff, and automatic watch-progress sync on return.
   - **Performance & Hardware-Aware Design**:
     - 100% non-blocking asynchronous `QThreadPool` Unix RPC (`HubClient`), GPU-cached SVG `VectorIcon`s, virtualized `GridView` poster walls, on-demand Vulkan `VK_EXT_memory_budget` telemetry (allows laptop dGPUs to enter RTD3 sleep), and codec-aware hardware decode routing (HEVC/AV1/VP9 → Vulkan Video on Direct HDR; H.264 → NVDEC).
   - **PipeWire & Desktop Integration**:
     - Timeout-protected asynchronous PipeWire sink discovery, HDMI bitstream passthrough, Night Mode dynamic compression + 1–4 kHz dialogue clarity boost, safe 5.1/7.1 stereo downmix before `bs2b` headphone crossfeed, complete MPRIS2 controls (`Raise`/`Quit`/`Next`/`Previous`/metadata), and async D-Bus ScreenSaver inhibit.
   - **Opt-In Verification Harness**:
     - Disabled by default in production. Enable explicitly with `--enable-verify` (or `LUMA_ENABLE_VERIFY=1`) to expose local Unix socket instrumentation (`capture_composited_frame` strictly sandboxed to `LUMA_VERIFY_OUT_DIR`, `dump_frame_timings`, `inspect_color_pipeline`, `player_command`).

2. **`luma-hub` (Rust + Tokio + SQLite WAL/FTS5 + Reqwest VFS + Hardened MCP)**
   - Single-transaction batch scanner with token-boundary filename parser, automatic ghost-file pruning, local sidecar artwork detection + `ffmpeg` thumbnail generation, and real 12-frame `ffmpeg` Movie Barcode extraction.
   - SQLite WAL + real `FTS5 MATCH` full-text search, live-stream anti-pollution, real VFS clients (**WebDAV/OpenList PROPFIND**, **Jellyfin/Emby**, **HTTP**), and M3U/M3U8 IPTV HTTP subscription & file importer.
   - **Hardened MCP 2025-03-26 Server** (`--mcp-stdio` and HTTP `127.0.0.1:47800/mcp`) secured by a 256-bit Bearer token (`~/.local/share/lumacinema/mcp.token`, `0600`), strict `Host` validation, and cross-origin `Origin` blocking (anti-CSRF).

## Build & Run

```bash
# 1. Build C++23 Player (compiles Qt RHI shaders & QML AOT cache)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j

# 2. Build Rust Cinema Hub
cargo build --manifest-path hub/Cargo.toml --release

# 3. Launch (automatically manages & cleans up luma-hub lifecycle)
./scripts/run.sh [optional_video_path]

# 4. Run 100% sandboxed E2E, Security, FTS5, VFS & Quantitative A/B Suite
python3 tests/verify_e2e.py
```
