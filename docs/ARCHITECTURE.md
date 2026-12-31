# LumaCinema Architecture Specification (v0.7.0)

This historical overview is superseded for the refactor branch by
[ADR-001/002 and Sections 9–10](ARCHITECTURE_BOTTOM_LAYER.md),
[experimental native engine boundaries](NATIVE_PLACEBO_ENGINE.md),
[per-package licensing & compliance](LICENSING_AND_COMPLIANCE.md),
and the [live handoff record](HANDOFF_2026-12-30.md).

## Design Principles

1. **Cinema Atelier Visual System, Accessibility & Lean UI Pipeline**:
   - Full-bleed **Cinema Stage** shell (`#090A0C` darkroom charcoal / `#F4F2ED` ivory gallery paper) with a floating 52px adaptive top navigation bar, compact secondary page headers (`AtelierPageHeader`), physical ticket stubs and 3D ticket deck, 2:3 archival poster wall, dialogue search, frame scrapbook, and floating cinema control bar.
   - **Discrete-Bucket `RoundedImage`** (`320×448`, `480×270`/`960×540`, `260×260`): stabilizes `QPixmapCache` reuse during window resizing to avoid unnecessary CPU re-decoding.
   - **Bounded Glass Blur & `PlayerControlBar`**: `GlassIsland` captures its supplied backdrop via `ShaderEffectSource` into an offscreen texture and blurs it with `MultiEffect` only while `hasLiveBackdrop` is true (visible, opacity > 0.01, backdrop attached, blur enabled); the source goes non-live and the effect is hidden otherwise. `PlayerControlBar` itself uses a single translucent surface without live backdrop blur. Live-blur cost still scales with panel size/DPR and is not a blanket zero-cost guarantee.
   - Keyboard navigation and Qt `Accessible` metadata across modals, player drawers, and secondary views, plus background Hi-Res audio playback across route switches with a compact floating mini-bar.

2. **Color Management, Shaders & Motion Interpolation Pipeline**:
   - **Formula-Verified 4-Gamut Oklab & Transfer Functions**: Both the embedded RHI post-shader (`luma_post.frag.qsb`) and Direct HDR GLSL hook (`luma_direct_pipeline.glsl`) implement BT.1886 / sRGB, ST.2084 PQ, and ARIB STD-B67 HLG transfer math alongside 4-gamut (Rec.709, Display P3, BT.2020, Adobe RGB) Oklab matrices verified by `tests/test_color_math.py` (`< 1e-8` roundtrip error), linear-light AMD CAS, TPDF dithering, and visual reference overlays (False Color, Luma Waveform, Highlight Zebra).
   - **Display Color Management & `libmpv` + `libplacebo`**: `DisplayColorProbe` detects KWin ICC profiles and DRM EDID primaries automatically; mpv runs with adaptive `spline` tone mapping, `--target-colorspace-hint-mode=source-dynamic`, `--target-contrast=auto`, `--hdr-peak-percentile=99.995`, `--sub-hdr-peak=sdr` / `--image-subs-hdr-peak=sdr`, and Dolby Vision / HDR10+ property queries.
   - **Neural GLSL & Optical Flow**: Bundled `ArtCNN_C4F32`, `CuNNy 4x32 DS` (Vulkan `VkPhysicalDeviceShaderIntegerDotProductFeatures` DP4a probing), `FSRCNNX`, `CfL_Prediction`, `SSimDownscaler`, **16-bit MVTools** (`luma_mvtools_interp.vpy`), **Practical-RIFE 4.26/4.25** (`luma_rife_interp.vpy`: 3-tier TRT → vs-mlrt ORT CUDA FP16 → librife NCNN-Vulkan with runtime-aligned `probeRifeAvailable()`, stderr selection/bypass diagnostics, scene-cut protection, explicit H.273 metadata propagation for `<= 1080p` SDR, default bypass on PQ/HLG HDR unless `LUMA_RIFE_ALLOW_HDR=1`, and mandatory bypass on Dolby Vision IPTPQc2 / HDR10+ dynamic RPU), and **`VK_NV_optical_flow` hardware OFA** (`src/nvof/NvOpticalFlow.*` + VapourSynth plugin `nvof.Interpolate` in `libluma_nvof.so` + `shaders/luma_nvof_interp.vpy`), with corrected output frame duration metadata for true 60 fps timing and UI selection alongside OFF / MVTools / RIFE.
   - **Embedded Scene-Graph Presenter & Experimental Native Engine**: `VideoViewportItem` implements `IVideoSurfaceHost`, using direct scene-graph nodes and `VulkanRingInterop` with GL/software fallback. Both `MpvPlayerController` (default) and `NativeVideoEngine` (opt-in experimental FFmpeg/`libplacebo`/PipeWire engine, Rec.709 SDR output, CPU decode) implement `IVideoEngine`. GPU buffer sharing is not proof of decoder zero-copy or physical scanout; Luma-owned Wayland subsurface and physical HDR scanout remain future milestones (see [`NATIVE_PLACEBO_ENGINE.md`](NATIVE_PLACEBO_ENGINE.md)).
   - **Build-Time svgtoqml Icons**: `player/tools/gen_vector_icons.py` precompiles 68 SVGs from `player/icons/` into themeable `QtQuick.Shapes` curve components (`VectorIcon.qml`) during the build; no SVG rasterizer runs in-process.

3. **Persistent Multiplexed IPC, PipeWire Hot-Plug & Hardened Rust Hub (`luma-hub v0.7.0`)**:
   - **`HubClient` ↔ `luma-hub`**: Single persistent async multiplexed `QLocalSocket` with per-ID callback routing and concurrent Tokio line dispatch.
   - **`PipeWireController`**: Persistent background `pw_thread_loop` registry listener for live audio sink hot-plug, FFmpeg `dynaudnorm` Night Mode, and Bauer `bs2b=profile=jmeier` headphone crossfeed.
   - **SQLite & Media Intelligence**: Indexed `spec_flags` and `is_uhd_hdr` columns, dual `FTS5` (`unicode61` + `trigram` for CJK substring search), FFmpeg `libplacebo` spline HDR-to-SDR cover/96-slice Movie Barcode pipeline, 24-hue-bucket Oklch perceptual ambient accent extraction, Jellyfin 10.9+/10.10+ API + `MediaBrowser` auth, extended NFO metadata, IPTV `tvg-logo` / `#EXTVLCOPT`, and **MCP 2025-11-25** Streamable HTTP (`POST`/`GET`/`DELETE`), negotiating compatible `2025-06-18` and `2025-03-26` clients.

4. **Security & Automated Verification**:
   - No plaintext credentials in playback URLs, history DB, tickets, MPRIS metadata, or `/proc/<pid>/cmdline`; atomic `0600` `--include` header files, OS CSPRNG (`getrandom`) MCP Bearer tokens, constant-time token comparison, RFC 9112 §6.3 smuggling rejection, SSRF redirect guards, and unmounted-drive anti-wipe protection.
   - Verified with Rust `cargo test` + `cargo clippy -- -D warnings`, C++ `ctest` (unit + QtQuickTest), Python color math tests (`tests/test_color_math.py`), `py_compile`, AppStream pedantic validation, and isolated sandbox E2E checks.
   - **QML Lint Baseline**: Qt 6.12 `/usr/lib/qt6/bin/qmllint -I build/player -I player/qml` over `player/qml/**/*.qml` reports zero unqualified-access, block-scope `var`, missing-property, or id-shadowing warnings. Linting `theme/Theme.qml` directly emits a single file-level `[import]` warning because the singleton declaration lives in CMake-generated `qmldir`; module-wide lint (`qmllint -M -I build/player LumaCinema`) is clean.

## Remaining Architectural Debt (honest status)

- **God-File splitting remains future work.** The largest files are still monolithic: `hub/src/db/mod.rs` (~4.2k lines), `player/src/backend/MpvPlayerController.cpp` (~3.7k lines), `hub/src/scanner/mod.rs`, `player/qml/components/TicketForgeOverlay.qml`, `player/qml/views/LibraryView.qml`, `player/src/ui/RhineArchiveItem.cpp`, `hub/src/api/mod.rs`, `player/src/ipc/HubClient.cpp`, `player/qml/player/PlayerView.qml`, and `player/qml/components/TicketPokerFanOverlay.qml`. They are covered by tests but not yet decomposed into focused modules.
