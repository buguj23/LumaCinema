# LumaCinema (v0.5.0)

**Linux-First Darkroom HDR Cinema Player & Personal Film Archive**  
C++23 · Qt 6.12 Quick · `libmpv 0.42` (`gpu-next` + `libplacebo v7.387`) · Vulkan 1.4 · PipeWire 1.6 · VapourSynth (16-bit MVTools & Practical-RIFE 4.26/4.25) · Rust Tokio (`luma-hub`)

LumaCinema pairs an editorial full-bleed darkroom & ivory gallery interface (**「光影暗房 · Cinema Atelier」**) with a hardened Linux Wayland HDR, Oklab perceptual color, neural GLSL upscaling, optical-flow interpolation, and local SQLite WAL / MCP media hub engine.

## Highlights in v0.5.0

1. **Precision Color Science, Shaders & Motion Interpolation**
   - **Exact BT.2020 & Rec.709 Oklab Math**: D65-normalized BT.2020 ↔ Oklab forward/inverse matrices (`< 1e-9` roundtrip error), constant-hue 6-step Oklab soft gamut clipping, calibrated BT.1886 EOTF, perceptual linear-light CAS (with automatic 0.65× attenuation when stacked with neural upscalers), and 10-bit/8-bit TPDF IGN dithering.
   - **Transfer-Aware Direct HDR Post-Processing**: `luma_direct_pipeline.glsl` adapts cleanly across SDR, ST.2084 PQ, and ARIB STD-B67 HLG outputs using live `video-out-params` telemetry, active video-rect waveform rendering, and inverse-tone-mapping guardrails.
   - **VapourSynth Optical Flow**: Exact NTSC `60000/1001` cadence, 32px NCNN border padding, explicit color range preservation, `rife-v4.26` preference, and automatic safe bypass on Dolby Vision IPTPQc2 / HDR10+ dynamic metadata.

2. **Hardened Rust Media Hub (`luma-hub v0.5.0`)**
   - **MCP 2025-06-18 Security**: OS CSPRNG (`getrandom`) Bearer tokens (`0600`), constant-time auth checks, RFC 9112 §6.3 duplicate/smuggling header rejection, strict chunked transfer limits, bounded Unix RPC & stdio framing, and semaphore-bounded concurrency.
   - **Data Safety & VFS**: Unmounted-drive empty-mountpoint anti-wipe guard, `(size, mtime)` replacement invalidation, lock-free orphan thumbnail GC with 60s grace window, SSRF-safe redirect blocking across private/loopback/CGNAT/ULA ranges, authenticated Jellyfin `/Users/Me` probing, and Kodi Combination NFO + extended credits support.
   - **Fast Search & Color**: Indexed `is_uhd_hdr` & `spec_flags` queries, dual `FTS5` (`unicode61` + `trigram`) with 1–2 char CJK recall, and Oklch perceptual accent extraction.

3. **C++23 / Qt 6 Player & Full-Bleed Cinema UI**
   - **Full Direct HDR Parity**: Ordered persistent IPC queue (`DirectHdrLauncher`), live telemetry sync, `stretch`/`1:1` aspect parity, and wide subtitle vertical positioning (`10%–100%`).
   - **Zero-Thrash UI & UX Craft**: Fixed-DPR `RoundedImage` caching, hoisted library sort/folder popovers, static zero-churn telemetry rows, undoable history removal, keyboard navigation & accessibility across modals/menus, and uninterrupted background Hi-Res audio with floating mini-bar.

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
