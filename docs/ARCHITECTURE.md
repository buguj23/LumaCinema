# LumaCinema Architecture Specification (v0.4.0)

## Design Principles

1. **Cinema Atelier Visual System & Zero-Jank UI Pipeline**:
   - Full-bleed edge-to-edge **Cinema Stage** shell (`#090A0C` darkroom charcoal / `#F4F2ED` curated ivory gallery paper) with a floating 52px adaptive top navigation bar, 35mm Contact Sheet frame switcher, home-canvas physical boarding-pass ticket strip, frameless 2:3 archival poster wall, and IINA-grade centered floating cinema control pill.
   - **Discrete-Bucket `RoundedImage`** (`320×448`, `480×270`/`960×540`, `260×260`): guarantees 100% `QPixmapCache` hit rate during window resizing with zero CPU re-decoding.
   - **Zero-Pass `GlassIsland` & `PlayerControlBar`**: eliminates 4-pass live GPU offscreen blur (`MultiEffect`/`ShaderEffectSource`), delivering rock-solid frame pacing on 4K60 HDR playback.
   - Background lossless Hi-Res audio playback persists smoothly across route switches with a compact floating mini-bar.

2. **2026 Modern Color, Neural Upscaling & Interpolation Pipeline**:
   - **Oklab Perceptual Chroma & Exact EOTF**: Both embedded RHI post-shader (`luma_post.frag.qsb`) and Direct HDR GLSL hook (`luma_direct_pipeline.glsl`) use exact piecewise sRGB / ST.2084 PQ transfer functions and Rec.709 / BT.2020 Oklab chroma enhancement with highlight rolloff, linear-light AMD CAS, and calibrated False Color / Waveform / Zebra scopes.
   - **mpv v0.42 + libplacebo v7.387**: Defaults to adaptive `spline` tone mapping, `--target-colorspace-hint-mode=source-dynamic`, `--target-contrast=auto`, `--hdr-peak-percentile=99.995`, native `--sub-hdr-peak=sdr` / `--image-subs-hdr-peak=sdr`, and true mpv v0.42 Dolby Vision / HDR10+ property queries.
   - **Neural GLSL & Optical Flow**: Bundled `ArtCNN_C4F32`, `CuNNy 4x32 DS` (real Vulkan `VkPhysicalDeviceShaderIntegerDotProductFeatures` DP4a probing), `FSRCNNX`, `CfL_Prediction`, `SSimDownscaler`, **16-bit end-to-end MVTools** (`luma_mvtools_interp.vpy`), and **Practical-RIFE 4.25** (`luma_rife_interp.vpy`, 3-tier TRT → vs-mlrt ORT CUDA FP16 → librife NCNN-Vulkan with scene-cut protection and H.273 color preservation).

3. **Persistent Multiplexed IPC, PipeWire Hot-Plug & Modern Rust Hub (`luma-hub v0.4.0`)**:
   - **`HubClient` ↔ `luma-hub`**: Single persistent async multiplexed `QLocalSocket` with per-ID callback routing and concurrent Tokio line dispatch (zero short-connection storms).
   - **`PipeWireController`**: Persistent background `pw_thread_loop` registry listener for instant live audio sink hot-plug, FFmpeg `dynaudnorm` Night Mode, and Bauer `bs2b=profile=jmeier` headphone crossfeed.
   - **SQLite & Media Intelligence**: Indexed `spec_flags` bitmask replacing `LIKE` scans, dual `FTS5` (`unicode61` + `trigram` for O(log N) CJK substring search), FFmpeg `libplacebo` spline HDR-to-SDR cover/barcode pipeline, 24-hue-bucket Oklch perceptual ambient accent extraction, Jellyfin 10.9+/10.10+ modern API + `MediaBrowser` auth, extended NFO metadata, IPTV `tvg-logo` / `#EXTVLCOPT`, and **MCP 2025-06-18** Streamable HTTP (`POST`/`GET`/`DELETE`).

4. **Security & Automated Verification**:
   - Zero plaintext credentials in playback URLs, history DB, tickets, MPRIS metadata, or `/proc/<pid>/cmdline`; atomic `0600` `--include` header files and MCP Bearer tokens.
   - Verified with Rust `cargo test` + `cargo clippy -- -D warnings`, C++ `ctest`, and isolated sandbox E2E + live visual captures.
