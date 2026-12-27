# LumaCinema (v0.7.0)

**Linux-First Darkroom HDR Cinema Player & Personal Film Archive**  
C++23 · Qt 6 Quick · `libmpv` (`gpu-next` + `libplacebo`) · Vulkan · PipeWire · VapourSynth (16-bit MVTools & Practical-RIFE 4.26/4.25) · Rust Tokio (`luma-hub`)

LumaCinema pairs a darkroom and ivory gallery interface (**「光影暗房 · Cinema Atelier」**) with Linux Wayland HDR playback, Oklab perceptual color processing, neural GLSL upscaling, optical-flow interpolation, and a local SQLite WAL / MCP media hub.

## Highlights in v0.7.0

1. **Color Pipeline, Shaders & Motion Interpolation**
   - **Formula-Verified 4-Gamut Oklab & Transfer Math**: D65-normalized Rec.709, Display P3, BT.2020, and Adobe RGB ↔ Oklab forward/inverse matrices verified by automated math tests (`tests/test_color_math.py`, roundtrip error `< 1e-8`), constant-hue 6-step Oklab soft gamut clipping, BT.1886 gamma 2.4 transfer, linear-light CAS (with 0.65× attenuation when stacked with neural upscalers), and 10-bit/8-bit TPDF IGN dithering.
   - **Display Color Management & Direct HDR Hook**: Automatic KWin ICC / DRM EDID gamut detection (`DisplayColorProbe`), transfer-aware `luma_direct_pipeline.glsl` handling SDR, ST.2084 PQ, and ARIB STD-B67 HLG outputs via live `video-out-params` telemetry, active video-rect waveform rendering, and visual reference overlays (false color, luma waveform, highlight zebra).
   - **VapourSynth Optical Flow**: `luma_rife_interp.vpy` aligns runtime detection (`probeRifeAvailable()`) and execution across `rife_v4.26.onnx`, `rife_v4.26_heavy.onnx`, `rife_v4.25_lite.onnx`, and `rife_v4.25.onnx` (vs-mlrt TRT / ORT CUDA) plus NCNN-Vulkan fallbacks with single-line stderr diagnostics, NTSC `60000/1001` cadence, 32px border padding, explicit H.273 metadata propagation for `<= 1080p` SDR, default safe bypass for PQ/HLG HDR (opt-in via `LUMA_RIFE_ALLOW_HDR=1`), and mandatory bypass on Dolby Vision IPTPQc2 / HDR10+ dynamic metadata.
   - **Hardware Optical Flow (`VK_NV_optical_flow`)**: `NvOpticalFlow` probes NVIDIA RTX OFA hardware and drives the VapourSynth plugin `nvof.Interpolate` (`libluma_nvof.so` + `shaders/luma_nvof_interp.vpy`) for 8/16-bit scene-cut-aware frame interpolation at 3–5× lower VRAM than neural RIFE; output frames carry corrected `_DurationNum`/`_DurationDen` metadata so the player reaches true target cadence (verified 59.4 fps on a 30 fps source). The UI exposes **NVOF** alongside OFF / MVTools / RIFE when hardware support is detected.

2. **Hardened Rust Media Hub (`luma-hub v0.7.0`)**
   - **MCP 2025-11-25 Security**: Defaults to MCP `2025-11-25` while negotiating compatible `2025-06-18` / `2025-03-26` clients; OS CSPRNG (`getrandom`) Bearer tokens (`0600`), constant-time auth checks, RFC 9112 §6.3 duplicate/smuggling header rejection, strict chunked transfer limits, bounded Unix RPC & stdio framing, and separate query-execution vs response-write budgets so slow readers cannot starve health checks.
   - **Data Safety & VFS**: Unmounted-drive empty-mountpoint anti-wipe guard, `(size, mtime)` replacement invalidation, lock-free orphan thumbnail GC with 60s grace window, SSRF-safe redirect blocking across private/loopback/CGNAT/ULA ranges, authenticated Jellyfin `/Users/Me` probing, and Kodi Combination NFO + extended credits support.
   - **Fast Search & Color**: Indexed `is_uhd_hdr` & `spec_flags` queries, dual `FTS5` (`unicode61` + `trigram`) with 1–2 char CJK recall, 96-slice Movie Barcode extraction, and Oklch perceptual accent extraction.

3. **C++23 / Qt 6 Player & Accessible Cinema UI**
   - **Direct HDR Parity**: Ordered persistent IPC queue (`DirectHdrLauncher`), live telemetry sync, `stretch`/`1:1` aspect parity, and subtitle vertical positioning (`10%–100%`).
   - **Embedded `QQuickRhiItem` Video Presenter**: Default Vulkan backend renders mpv into an `RGBA16F` dma-buf/DRM-modifier `VkImage`, imports it as an `EGLImage` for zero-copy GPU sampling inside Qt Quick, and falls back to a `QOpenGLFramebufferObject` GL path (`QSG_RHI_BACKEND=opengl`) with software decode to preserve pixel-correct output.
   - **svgtoqml Precompiled Vector Icons**: `tools/gen_vector_icons.py` converts the 68 SVGs in `player/icons/` at build time into themeable QtQuick.Shapes curve components (`VectorIcon.qml`), removing runtime SVG rasterization.
   - **UI Craft & Keyboard Accessibility**: Discrete-bucket `RoundedImage` caching, Cinema Atelier ticket stubs / 3D ticket deck / dialogue jump / frame scrapbook, clean compact secondary page headers, undoable history removal, keyboard navigation and accessibility semantics across modals, drawers, and views, and uninterrupted background Hi-Res audio with a floating mini-bar. QML is lint-clean module-wide with Qt 6.12 `qmllint` (zero unqualified accesses, zero block-scope `var` declarations, zero missing properties).

## Licensing

- LumaCinema's own source code is licensed under the **MIT License** (see [`LICENSE`](LICENSE)).
- Bundled third-party GLSL shader presets under [`shaders/presets/`](shaders/presets/UPSTREAM_LICENSES.md) retain their upstream **MIT** and **LGPL-3.0-or-later** licenses; the full LGPLv3 text is included in [`LICENSES/LGPL-3.0-or-later.txt`](LICENSES/LGPL-3.0-or-later.txt).

## Build, Test & Install

```bash
# 1. Rust Hub: fmt, clippy (-D warnings), unit tests & release build
cargo clippy --manifest-path hub/Cargo.toml --all-targets -- -D warnings
cargo test --manifest-path hub/Cargo.toml
cargo build --manifest-path hub/Cargo.toml --release

# 2. C++23 Player & CTest unit tests
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=ON
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure

# 3. Color math & shader verification
python3 tests/test_color_math.py
python3 -m py_compile shaders/*.vpy

# 4. Install (system-wide /usr/local with sudo, or user-local ~/.local without sudo)
./scripts/install-local.sh
# or: sudo ./scripts/install-local.sh

# 5. Launch from source tree
./scripts/run.sh [optional_media_path...]
```
