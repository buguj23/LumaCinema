# LumaCinema Architecture Specification (`main` / `v0.7.0`)

This specification aligns `main` (`v0.7.0`) with
[ADR-001/002 and Sections 9–11 (including the 2027-01-01 Route A Amendment)](ARCHITECTURE_BOTTOM_LAYER.md),
[per-package licensing & compliance](LICENSING_AND_COMPLIANCE.md),
and the [archived handoff record](archive/HANDOFF_2026-12-30.md).

## Route A Playback Architecture Matrix

Under the **2027-01-01 Route A ADR Amendment** ([`ARCHITECTURE_BOTTOM_LAYER.md` Section 11](ARCHITECTURE_BOTTOM_LAYER.md#11-route-a-architecture-amendment--stock-vulkan-mpv-wayland-subsurface--nativevideoengine-removal-2027-01-01)), LumaCinema standardizes on a three-tier playback matrix and removes the retired `NativeVideoEngine`:

- **Tier 0 — Primary Single-Window Wayland Path**:
  `WaylandSubsurfaceMpvHost` hosting unmodified stock Vulkan `mpv 0.42+ --vo=gpu-next --gpu-api=vulkan --gpu-context=waylandvk --hwdec=vulkan` inside a `wl_subsurface` beneath the transparent Qt Quick matte Bento UI. No upstream `mpv` fork, zero `XDG_CURRENT_DESKTOP` branching, and zero double-binding of WSI/color objects on Qt's `wl_surface`.
- **Tier 1 — Isolated X11 `--wid` Path**:
  Embedded `mpv` window host (`--wid`) for non-Wayland X11 desktop sessions.
- **Tier 2 — Embedded OpenGL Fallback & External Direct HDR**:
  `MpvPlayerController` + `VideoViewportItem` (`MpvOpenGlFallbackAdapter` + `VulkanRingInterop` / OpenGL interop, plus external `DirectHdrLauncher` `gpu-next` pop-out) for headless or constrained environments.

## Design Principles

1. **Cinema Atelier Visual System, Accessibility & Lean UI Pipeline**:
   - Full-bleed **Cinema Stage** shell (`#090A0C` darkroom charcoal / `#F4F2ED` ivory gallery paper) with a floating 52px adaptive top navigation bar, compact secondary page headers (`AtelierPageHeader`), physical ticket stubs and 3D ticket deck, 2:3 archival poster wall, dialogue search, frame scrapbook, and floating cinema control bar.
   - **Discrete-Bucket `RoundedImage`** (`320×448`, `480×270`/`960×540`, `260×260`): stabilizes `QPixmapCache` reuse during window resizing to avoid unnecessary CPU re-decoding.
   - **Blur-Free Solid Matte Bento Shell (`BentoTile`, `BentoDrawerFrame`, `ProgressiveTopBar` & `PlayerControlBar`)**: Surfaces render solid matte Oklch darkroom tonal containers from `player/qml/theme/Theme.qml` (`surfaceContainerLowest` `#040507` through `surfaceBright` `#252729`, 1px `outlineVariant` hairline border, 22px tile / 14px control radii, subtle outer contact shadow halo) with zero offscreen `ShaderEffectSource` or `MultiEffect` live backdrop blur passes. `ProgressiveTopBar` transitions between its hero top-down dark gradient scrim (`overDarkHero`) and a solid matte floating tonal header with a 1px bottom hairline border without capturing or blurring `routeStage`, and `PlayerControlBar` renders as a solid matte darkroom capsule. When the desktop matte Bento UI changes, refresh showcase captures from the matte Bento desktop build into `docs/screenshots/library.png` and `docs/screenshots/player_hdr.png`, then copy both assets to `site/public/assets/library.png` and `site/public/assets/player_hdr.png`.
   - Keyboard navigation and Qt `Accessible` metadata across modals, player drawers, and secondary views, plus background Hi-Res audio playback across route switches with a compact floating mini-bar.

2. **Color Management, Shaders & Motion Interpolation Pipeline**:
   - **Formula-Verified 4-Gamut Oklab & Transfer Functions**: Both the embedded RHI post-shader (`luma_post.frag.qsb`) and Direct HDR GLSL hook (`luma_direct_pipeline.glsl`) implement BT.1886 / sRGB, ST.2084 PQ, and ARIB STD-B67 HLG transfer math alongside 4-gamut (Rec.709, Display P3, BT.2020, Adobe RGB) Oklab matrices verified by `tests/test_color_math.py` (`< 1e-8` roundtrip error), linear-light AMD CAS, TPDF dithering, and visual reference overlays (False Color, Luma Waveform, Highlight Zebra).
   - **Display Color Management & `libmpv` + `libplacebo`**: `DisplayColorProbe` detects KWin ICC profiles and DRM EDID primaries automatically; mpv runs with adaptive `spline` tone mapping, `--target-colorspace-hint-mode=source-dynamic`, `--target-contrast=auto`, `--hdr-peak-percentile=99.995`, `--sub-hdr-peak=sdr` / `--image-subs-hdr-peak=sdr`, and Dolby Vision / HDR10+ property queries.
   - **Neural GLSL & Optical Flow**: Bundled `ArtCNN_C4F32`, `CuNNy 4x32 DS` (Vulkan `VkPhysicalDeviceShaderIntegerDotProductFeatures` DP4a probing), `FSRCNNX`, `CfL_Prediction`, `SSimDownscaler`, **16-bit MVTools** (`luma_mvtools_interp.vpy`), **Practical-RIFE 4.26/4.25** (`luma_rife_interp.vpy`: 3-tier TRT → vs-mlrt ORT CUDA FP16 → librife NCNN-Vulkan with runtime-aligned `probeRifeAvailable()`, stderr selection/bypass diagnostics, scene-cut protection, explicit H.273 metadata propagation for `<= 1080p` SDR, default bypass on PQ/HLG HDR unless `LUMA_RIFE_ALLOW_HDR=1`, and mandatory bypass on Dolby Vision IPTPQc2 / HDR10+ dynamic RPU), and **`VK_NV_optical_flow` hardware OFA** (`src/nvof/NvOpticalFlow.*` + VapourSynth plugin `nvof.Interpolate` in `libluma_nvof.so` + `shaders/luma_nvof_interp.vpy`), with corrected output frame duration metadata for true 60 fps timing and UI selection alongside OFF / MVTools / RIFE.
   - **Wayland Subsurface & Scene-Graph Fallback Presenter**: Under Route A, the Tier 0 primary single-window Wayland path is `WaylandSubsurfaceMpvHost` hosting unmodified stock Vulkan `mpv 0.42+ --vo=gpu-next --gpu-api=vulkan --gpu-context=waylandvk --hwdec=vulkan` inside a `wl_subsurface` beneath the transparent matte Bento UI. Tier 1 provides X11 `--wid` embedding, and Tier 2 presents embedded `libmpv` through `VideoViewportItem` (`IVideoSurfaceHost`) using direct scene-graph nodes and `VulkanRingInterop` with GL/software fallback (`MpvOpenGlFallbackAdapter`), alongside one-click external `DirectHdrLauncher` (`gpu-next`). GPU buffer sharing is not proof of decoder zero-copy or physical HDR scanout.
   - **Build-Time svgtoqml Icons**: `player/tools/gen_vector_icons.py` precompiles 68 SVGs from `player/icons/` into themeable `QtQuick.Shapes` curve components (`VectorIcon.qml`) during the build; no SVG rasterizer runs in-process.

3. **Persistent Multiplexed IPC, PipeWire Hot-Plug & Hardened Rust Hub (`luma-hub v0.7.0`)**:
   - **`HubClient` ↔ `luma-hub`**: Single persistent async multiplexed `QLocalSocket` with per-ID callback routing and concurrent Tokio line dispatch.
   - **`PipeWireController`**: Persistent background `pw_thread_loop` registry listener for live audio sink hot-plug, FFmpeg `dynaudnorm` Night Mode, and Bauer `bs2b=profile=jmeier` headphone crossfeed.
   - **SQLite & Media Intelligence**: Indexed `spec_flags` and `is_uhd_hdr` columns, dual `FTS5` (`unicode61` + `trigram` for CJK substring search), FFmpeg `libplacebo` spline HDR-to-SDR cover/96-slice Movie Barcode pipeline, 24-hue-bucket Oklch perceptual ambient accent extraction, Jellyfin 10.9+/10.10+ API + `MediaBrowser` auth, extended NFO metadata, IPTV `tvg-logo` / `#EXTVLCOPT`, and **MCP 2025-11-25** Streamable HTTP (`POST`/`GET`/`DELETE`), negotiating compatible `2025-06-18` and `2025-03-26` clients.

4. **Security & Automated Verification**:
   - No plaintext credentials in playback URLs, history DB, tickets, MPRIS metadata, or `/proc/<pid>/cmdline`; atomic `0600` `--include` header files, OS CSPRNG (`getrandom`) MCP Bearer tokens, constant-time token comparison, RFC 9112 §6.3 smuggling rejection, SSRF redirect guards, and unmounted-drive anti-wipe protection.
   - Verified with Rust `cargo test` + `cargo clippy -- -D warnings`, C++ `ctest` (unit + QtQuickTest), Python color math tests (`tests/test_color_math.py`), `py_compile`, AppStream pedantic validation, and isolated sandbox E2E checks.
   - **QML Lint Baseline**: Qt 6.12 `/usr/lib/qt6/bin/qmllint -I build/player -I player/qml` over `player/qml/**/*.qml` reports zero unqualified-access, block-scope `var`, missing-property, or id-shadowing warnings. Linting `theme/Theme.qml` directly emits a single file-level `[import]` warning because the singleton declaration lives in CMake-generated `qmldir`; module-wide lint (`qmllint -M -I build/player LumaCinema`) is clean.

## Modularity & Line-Count Guardrails (Current Status)

- **Sprint 2 & PR #89 Decompositions Completed**: The former monolithic God-files have been decomposed into focused domain modules and translation units:
  - **C++ Player Backend**: `player/src/backend/MpvPlayerController.cpp` delegates playback, tracks, shaders, audio, and events to `MpvPlayerPlayback.cpp`, `MpvPlayerTracks.cpp`, `MpvPlayerShaders.cpp`, `MpvPlayerAudio.cpp`, and `MpvPlayerEvents.cpp`; display presentation is split across `WaylandSubsurfaceMpvHost`, `VideoViewportItem`, `VideoPostMaterial`, and `VideoStageNode`; startup is isolated in `player/src/app/StartupBootstrap.*`.
  - **Rust `luma-hub` Daemon**: `hub/src/db/mod.rs` (815 lines) is split into `schema.rs`, `media.rs`, `collections.rs`, `cursor.rs`, `fts.rs`, `iptv.rs`, and `settings.rs`; `hub/src/api/mod.rs` (651 lines) is split into `library.rs`, `providers.rs`, `subtitles.rs`, `iptv.rs`, `tickets.rs`, and `system.rs`; `hub/src/scanner/mod.rs` (160 lines) is split into `walk.rs`, `metadata.rs`, `enrichment.rs`, `artwork.rs`, `imgdecode.rs`, `subtitles.rs`, `nfo.rs`, `cue.rs`, and `uring.rs`.
- **Ongoing Line-Count Guardrails**: New production translation units and Rust modules are kept scoped by single responsibility (targeting `<= 1,500` lines per production file, separating test suites into dedicated `tests.rs` / `player/tests/` files). Larger QML views (`LibraryView.qml`, `PlayerView.qml`, `TicketForgeOverlay.qml`, `TicketPokerFanOverlay.qml`) remain candidates for incremental sub-component extraction as UI features evolve.
