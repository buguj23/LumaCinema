---
page: architecture
---
A darkroom technical architecture explorer page for **LumaCinema**, visualizing the five-layer Linux capability-probing video/display/audio/hub stack (`IVideoEngine`, `IVideoSurfaceHost`, `VulkanRingInterop`, `PipeWire` + managed `CamillaDSP 4.1`, and Rust `luma-hub`) plus the `schemaVersion: 1` `--self-test --dump-pipeline-json` diagnostic contract.

**DESIGN SYSTEM (REQUIRED):**
- Theme: Darkroom editorial ("Cinema Atelier"), `#090a0c` canvas, `#0c0d10` sunken rails, `#121418` raised cards, `#050608` theater frames, zero purple/neon gradients.
- Accent: Warm Anodized Gold `#c5a16b` (primary CTA fill uses `#15110a` ink; soft tint `rgba(197, 161, 107, 0.17)`). Semantic technical spec dots/pills only: `#3b82f6` (4K), `#d99a26` (HDR), `#10b981` (PipeWire/Audio), `#34d399` (CI Passing).
- Ink Hierarchy: `#f3f2ef` primary, `#bcbec6` secondary, `#9298a6` tertiary, `#606572` muted.
- Surfaces & Borders: Directional top specular rim `1px solid rgba(255,255,255,0.12)` with darkroom contact shadows (`0 12px 32px rgba(0,0,0,0.47)`). Flat hairline dividers `rgba(255,255,255,0.08)`.
- Typography: Editorial serif headings (`Noto Serif CJK SC` / `Playfair Display` / serif fallback), clean sans UI (`Inter` / `Noto Sans CJK SC`), monospace `tabular-nums` (`JetBrains Mono`) for technical specs, SHAs, codecs, and package commands.
- Geometry: `4px` spacing grid, `8px` card/button radius, `999px` pill badges, crisp floating `56px` translucent glass topbar.
- Restraint & Authenticity: Authentic Linux cinema & audiophile engineering tone, high contrast, honest capability labels (default `libmpv` + Direct HDR vs experimental default-off native FFmpeg/`libplacebo` SDR output; MIT source code vs third-party LGPL/GPL binary notices).

**Page Structure:**
1. Floating translucent `56px` top navigation bar matching `index.html` and `downloads.html`: Overview, Downloads, Architecture (active gold), Compliance, status pill (`main · 78cfe8d`), GitHub CTA.
2. Compact editorial page header: serif title "Five-Layer Capability Architecture", concise subtitle explaining capability probing over distro-name branching.
3. Stacked 5-Layer Diagram (`#121418` raised cards with gold connector markers): Layer 1 `CapabilityProbe` (Wayland globals, Vulkan Video per-codec, `dlopen` VA-API, `deviceUUID`, sandbox detection); Layer 2 `IDisplayAdapter` + `IVideoSurfaceHost` (`VulkanRingInterop`, Wayland/X11/Headless isolation, zero WSI double-binding); Layer 3 `IVideoEngine` (`MpvPlayerController` default vs `NativeVideoEngine` experimental default-off with `libluma-placebo-libav.so.1`); Layer 4 `ColorPipelineController` + `FramePacer` + `AvSyncArbiter`; Layer 5 `PipelineDiagnostics` (`schemaVersion: 1`).
4. Two-column Audio & Rust Hub band: `AudioOutputArbiter` + `PipeWire` + managed `CamillaDSP 4.1` (3s `ReserveDevice1` release, 300ms transient relink debounce) vs Rust `luma-hub` (`MediaStreamProxy`, `ConcurrentRangeCache`, Landlock sandbox, native D-Bus/Portal Secret keyring).
5. Code/telemetry viewer showing a concise `schemaVersion: 1` JSON sample from `--self-test --dump-pipeline-json` (distinguishing `available`, `selected`, `active`, `cpuDecode`, `outputColorSpace`).
6. Honest footer matching `index.html` and `downloads.html` (`© 2026 LumaCinema Contributors`, MIT source vs third-party LGPL/GPL/MPL/ISC).
