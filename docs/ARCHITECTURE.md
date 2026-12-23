# LumaCinema Architecture Specification (v0.2.0)

## Design Principles

1. **Native GPU UI & High-Bit-Depth Playback**: No WebView/Electron/WebKitGTK over video surfaces. Qt 6 Quick renders the desktop shell with GPU-cached SVG vector icons and virtualized `GridView`s; embedded `MpvVideoItem` uses a thread-safe `GL_RGBA16F` FBO with `MPV_RENDER_PARAM_ADVANCED_CONTROL`.
2. **Dual-Path Video Pipeline & True A/B Post-Processing**:
   - *Embedded Mode*: Standard playback runs straight through `MpvVideoItem` with zero extra FBO passes. When HDR Look Tone Lift, CAS sharpening, SDR→HDR expansion, HDR saturation, A/B split-screen, or HDR optical scopes are enabled, a pre-compiled Qt RHI shader (`qrc:/luma/luma_post.frag.qsb`) processes frames in real time with zero runtime GLSL compilation and zero temporary disk writes.
   - *Cinema Direct HDR Mode*: Launches native `mpv` (`vo=gpu-next`, `waylandvk`/`x11vk`) with unified `shaders/luma_direct_pipeline.glsl` driven via dynamic `//!PARAM` uniforms (`--glsl-shader-opts` + live IPC updates), inheriting playback state and syncing watch position back on exit.
3. **Clean Process Boundary & Zero Main-Thread Blocking**:
   - `luma-cinema` (C++23): UI, `libmpv`, pre-compiled RHI post-shader, on-demand Vulkan telemetry, async PipeWire discovery, MPRIS2, opt-in Verification Server.
   - `luma-hub` (Rust): Async Tokio server offloading all SQLite WAL/FTS5 operations via `spawn_blocking`, batch folder scanner + `ffmpeg` thumbnail/barcode extraction, async `reqwest` WebDAV/Jellyfin/Emby/IPTV VFS clients, and hardened MCP 2025-03-26 server.
   - All client-to-hub Unix Domain Socket IPC executes asynchronously on `QThreadPool` workers (`0ms` GUI blocking).
4. **Hardware-Aware Power & Driver Safety**:
   - Vulkan `VK_EXT_memory_budget` telemetry refreshes on startup and on-demand only (no periodic polling timer that blocks laptop dGPU RTD3 sleep).
   - Hardware decode router matches normalized codecs (`h264`/`avc` → NVDEC; `hevc`/`av1`/`vp9` → Vulkan Video under Direct HDR).
5. **Security & Sandboxed Verification**:
   - Local MCP HTTP (`127.0.0.1:47800/mcp`) enforces `Authorization: Bearer <token>` (0600 file), strict loopback `Host`, and rejects cross-origin `Origin` headers.
   - `VerificationServer` is disabled by default and requires `--enable-verify` or `LUMA_ENABLE_VERIFY=1`; `capture_composited_frame` enforces basename-only PNG output inside `LUMA_VERIFY_OUT_DIR`.
   - `tests/verify_e2e.py` runs inside an ephemeral temp sandbox (`XDG_DATA_HOME`, `XDG_RUNTIME_DIR`, `LUMA_VERIFY_OUT_DIR`, ephemeral MCP port) and never touches the user's real library database.
