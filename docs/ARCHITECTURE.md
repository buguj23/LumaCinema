# LumaCinema Architecture Specification (v0.2.1)

## Design Principles

1. **Lazy Initialization & Low Idle Footprint**:
   - `MpvPlayerController`, `MpvVideoItem`, and `VulkanTelemetry` initialize on demand (first media load or Hardware Settings view) rather than at startup, keeping library-browsing idle CPU at `0.00%` and saving ~200 MB+ RSS before playback begins.
2. **Modular Process & Class Boundaries**:
   - `luma-core` (C++23 static lib shared by app & CTest): `SafeDispatch` (`SafeEmitter<T>`), `UrlSanitizer`, `HwDecRouter`, async `HubClient`.
   - `luma-cinema`: `MpvPlayerController` (libmpv state/controls), `DirectHdrLauncher` (external `mpv --vo=gpu-next` subprocess + `0600` header include + async IPC sync), `MpvVideoItem` (`GL_RGBA16F` FBO + render-thread `FrameTimingBuffer`), `PipeWireController`, `MprisService`, opt-in `VerificationServer`.
   - `luma-hub` (Rust Tokio): SQLite WAL + pure `FTS5` index queries (`db`), instant metadata scanner + bounded async `ffmpeg` thumbnail worker + `ffprobe` full-duration 12-point barcode (`scanner`), `roxmltree` WebDAV + Jellyfin/Emby VFS returning credential-free URLs + in-memory `httpHeaders` (`vfs`), hardened MCP 2025-03-26 server (`mcp`), and `SIGINT`/`SIGTERM` lifecycle cleanup (`main`).
3. **Honest Color Pipeline & Performance Engineering**:
   - Embedded standard playback runs directly through `MpvVideoItem` (`GL_RGBA16F`) with zero extra FBO pass.
   - Embedded post-processing (`luma_post.frag.qsb`) skips black bars and A/B left-half work, samples enhanced tone/color in a bottom-left 24-scanline waveform scope (unobstructed by right-side drawers), uses half-resolution `GlassIsland` blur sampling, and performs display-space peak clipping & chroma monitoring without misapplying a BT.2020 matrix to Rec.709 frames.
   - Cinema Direct HDR (`luma_direct_pipeline.glsl`) switches to exact ITU-R BT.2100 PQ ST.2084 EOTF/inverse-EOTF when `isPq=1` for untouched 10-bit PQ HDR output.
4. **Security & Testability**:
   - Zero plaintext credentials in playback URLs, history DB, tickets, MPRIS D-Bus metadata, error banners, or `/proc/<pid>/cmdline`.
   - Hardened MCP loopback `Host` validation, `Origin` blocking, constant-time Bearer token check, atomic `0600` token creation, `chunked` body decoding, and header/line limits.
   - Automated unit tests in both Rust (`cargo test` + `cargo clippy -- -D warnings`) and C++ (`ctest`), plus fully sandboxed E2E (`tests/verify_e2e.py`).
