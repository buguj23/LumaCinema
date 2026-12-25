# LumaCinema Architecture Specification (v0.7.0)

## Design Principles

1. **Cinema Atelier Visual System, Accessibility & Lean UI Pipeline**:
   - Full-bleed **Cinema Stage** shell (`#090A0C` darkroom charcoal / `#F4F2ED` ivory gallery paper) with a floating 52px adaptive top navigation bar, compact secondary page headers (`AtelierPageHeader`), physical ticket stubs and 3D ticket deck, 2:3 archival poster wall, dialogue search, frame scrapbook, and floating cinema control bar.
   - **Discrete-Bucket `RoundedImage`** (`320×448`, `480×270`/`960×540`, `260×260`): stabilizes `QPixmapCache` reuse during window resizing to avoid unnecessary CPU re-decoding.
   - **Single-Pass `GlassIsland` & `PlayerControlBar`**: avoids multi-pass live GPU offscreen blur (`MultiEffect`/`ShaderEffectSource`), reducing composition overhead during 4K60 HDR playback.
   - Keyboard navigation and Qt `Accessible` metadata across modals, player drawers, and secondary views, plus background Hi-Res audio playback across route switches with a compact floating mini-bar.

2. **Color Management, Shaders & Motion Interpolation Pipeline**:
   - **Formula-Verified 4-Gamut Oklab & Transfer Functions**: Both the embedded RHI post-shader (`luma_post.frag.qsb`) and Direct HDR GLSL hook (`luma_direct_pipeline.glsl`) implement BT.1886 / sRGB, ST.2084 PQ, and ARIB STD-B67 HLG transfer math alongside 4-gamut (Rec.709, Display P3, BT.2020, Adobe RGB) Oklab matrices verified by `tests/test_color_math.py` (`< 1e-8` roundtrip error), linear-light AMD CAS, TPDF dithering, and visual reference overlays (False Color, Luma Waveform, Highlight Zebra).
   - **Display Color Management & `libmpv` + `libplacebo`**: `DisplayColorProbe` detects KWin ICC profiles and DRM EDID primaries automatically; mpv runs with adaptive `spline` tone mapping, `--target-colorspace-hint-mode=source-dynamic`, `--target-contrast=auto`, `--hdr-peak-percentile=99.995`, `--sub-hdr-peak=sdr` / `--image-subs-hdr-peak=sdr`, and Dolby Vision / HDR10+ property queries.
   - **Neural GLSL & Optical Flow**: Bundled `ArtCNN_C4F32`, `CuNNy 4x32 DS` (Vulkan `VkPhysicalDeviceShaderIntegerDotProductFeatures` DP4a probing), `FSRCNNX`, `CfL_Prediction`, `SSimDownscaler`, **16-bit MVTools** (`luma_mvtools_interp.vpy`), and **Practical-RIFE 4.26/4.25** (`luma_rife_interp.vpy`: 3-tier TRT → vs-mlrt ORT CUDA FP16 → librife NCNN-Vulkan with runtime-aligned `probeRifeAvailable()`, stderr selection/bypass diagnostics, scene-cut protection, explicit H.273 metadata propagation for `<= 1080p` SDR, default bypass on PQ/HLG HDR unless `LUMA_RIFE_ALLOW_HDR=1`, and mandatory bypass on Dolby Vision IPTPQc2 / HDR10+ dynamic RPU).

3. **Persistent Multiplexed IPC, PipeWire Hot-Plug & Hardened Rust Hub (`luma-hub v0.7.0`)**:
   - **`HubClient` ↔ `luma-hub`**: Single persistent async multiplexed `QLocalSocket` with per-ID callback routing and concurrent Tokio line dispatch.
   - **`PipeWireController`**: Persistent background `pw_thread_loop` registry listener for live audio sink hot-plug, FFmpeg `dynaudnorm` Night Mode, and Bauer `bs2b=profile=jmeier` headphone crossfeed.
   - **SQLite & Media Intelligence**: Indexed `spec_flags` and `is_uhd_hdr` columns, dual `FTS5` (`unicode61` + `trigram` for CJK substring search), FFmpeg `libplacebo` spline HDR-to-SDR cover/96-slice Movie Barcode pipeline, 24-hue-bucket Oklch perceptual ambient accent extraction, Jellyfin 10.9+/10.10+ API + `MediaBrowser` auth, extended NFO metadata, IPTV `tvg-logo` / `#EXTVLCOPT`, and **MCP 2025-06-18** Streamable HTTP (`POST`/`GET`/`DELETE`).

4. **Security & Automated Verification**:
   - No plaintext credentials in playback URLs, history DB, tickets, MPRIS metadata, or `/proc/<pid>/cmdline`; atomic `0600` `--include` header files, OS CSPRNG (`getrandom`) MCP Bearer tokens, constant-time token comparison, RFC 9112 §6.3 smuggling rejection, SSRF redirect guards, and unmounted-drive anti-wipe protection.
   - Verified with Rust `cargo test` + `cargo clippy -- -D warnings`, C++ `ctest`, Python color math tests (`tests/test_color_math.py`), `py_compile`, AppStream pedantic validation, and isolated sandbox E2E checks.
