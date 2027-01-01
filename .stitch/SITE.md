# LumaCinema Public Showcase & Documentation Site

## 1. Vision
Provide a public, Cinema Atelier-themed web portal for **LumaCinema** (`https://github.com/buguj23/LumaCinema`) — an open-source, Linux-first darkroom HDR cinema player and personal film archive built with C++23, Qt 6 Quick, `libmpv` (plus an opt-in experimental native FFmpeg/`libplacebo` engine), PipeWire, CamillaDSP, and Rust (`luma-hub`).

## 2. Stitch Project Reference
- **Project ID**: `2479353728526915907`
- **Resource Name**: `projects/2479353728526915907`
- **Title**: `LumaCinema — Darkroom HDR Cinema Player`
- **Device Target**: `DESKTOP`

## 3. Target Audience
- Linux cinephiles and audiophiles evaluating native `.deb` / `.rpm` / `.pkg.tar.zst` (plus Flatpak & AppImage) installs
- Contributors reviewing the five-layer capability-probing architecture, CI verification matrix, and LGPL/GPL/MPL licensing matrix

## 4. Sitemap & Shared Static Architecture
All pages under `site/public/` are zero-build static HTML sharing `assets/tailwind-config.js` (WCAG 2.2 AA darkroom & Matugen tonal tokens), `assets/bento-theme.css` (matte Quickshell + Material 3 Expressive Bento 22px tiles, 14px controls, 999px pills, crisp 1px `outline-variant` borders, zero `backdrop-blur`, and `prefers-reduced-motion` guards), and `assets/site-shell.js` (accessible mobile disclosure nav, clipboard announcements, and compliance filtering).

- [x] `index` — Landing page (`site/public/index.html`, Stitch screen `d619c399675b4e7da777b41f01492f05`): Cinema Atelier hero with real `player_hdr.png` / `library.png` screenshots, dual-engine overview (default `libmpv` + Direct HDR `gpu-next` vs experimental default-off native FFmpeg/`libplacebo` SDR CPU decode), verified Linux matrix (`v0.7.0`, 29/29 CI green), native-first packaging preview (`aarch64` unbuilt/uncertified), and honest MIT vs third-party LGPL-2.1/LGPL-3.0/MPL-2.0/ISC/Unicode-ICU/GPL-2.0+/GPL-3.0+ (including CamillaDSP 4.1) compliance footer
- [x] `downloads` — Distribution packages & build matrix (`site/public/downloads.html`, Stitch screen `bb74dac8d6ce47efb1aa03968f8c70ab`): Track 1 native packages, Track 2 Flatpak/AppImage, real build-from-source commands, and `aarch64` unbuilt/uncertified disclosure
- [x] `architecture` — Five-layer capability architecture explorer (`site/public/architecture.html`, Stitch screen `c40cf26d19e2473d8861b5f6bed88f75`): `CapabilityProbe`, `VulkanRingInterop`, dual `IVideoEngine`, `AudioOutputArbiter` + `CamillaDSP 4.1`, Rust `luma-hub`, and real RTX 4060 `--check-native-hdr` JSON sample
- [x] `compliance` — Per-package licensing & LGPL compliance matrix (`site/public/compliance.html`, Stitch screen `37d0e4c2f8184e98af628018c27c98fd`): filterable 10-component license table (first-party MIT source vs combined binaries that are NOT MIT-only), 7-artifact matrix, ABI isolation gates, and honest pre-tag checklist

## 5. Roadmap (Ordered Backlog)
1. ~~Generate and integrate `index.html` into `site/public/index.html`~~ (Completed via Stitch screen `d619c399675b4e7da777b41f01492f05`, audited for factual/license accuracy and self-contained real screenshots).
2. ~~Generate `downloads.html` with distro-specific install commands~~ (Completed via Stitch screen `bb74dac8d6ce47efb1aa03968f8c70ab`, wired into `index.html`).
3. ~~Generate `architecture.html` mapping the five-layer stack~~ (Completed via Stitch screen `c40cf26d19e2473d8861b5f6bed88f75`, wired across `index.html` and `downloads.html`).
4. ~~Generate `compliance.html` turning `docs/LICENSING_AND_COMPLIANCE.md` into an interactive auditable matrix~~ (Completed via Stitch screen `37d0e4c2f8184e98af628018c27c98fd`, wired across all 4 pages).
5. **All 4 core sitemap pages complete.** Next creative iteration baton: `roadmap.html` (Phase A 95–97% vs Phase B 73–77% visual progress tracker + Ivory Gallery theme preview toggle).

## 6. Creative Freedom (Ideas Backlog)
- Interactive Cinema Atelier dark/ivory theme preview toggle showcasing `#090a0c` Darkroom Charcoal vs `#f4f2ed` Ivory Gallery paper.
- Live JSON sample viewer for `luma-cinema --self-test --dump-pipeline-json`.
- Archival ticket stub gallery celebrating the in-app Cinema Atelier ticket wallet and 96-slice Movie Barcode pipeline.
- Release readiness checklist showing Phase A (95–97% core refactor) vs Phase B (73–77% full audiophile/ecosystem vision).
