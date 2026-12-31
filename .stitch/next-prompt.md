---
page: roadmap
---
A darkroom release-readiness and milestone roadmap page for **LumaCinema**, honestly separating completed Phase A bottom-layer refactoring (`95–97%`, `main @ 78cfe8d` verified across 6 compositors, 4 distros, and 7 package formats) from open Phase B full-vision tracks (`73–77%`: physical HDR scanout + native zero-copy decode, Phase 9 audiophile DAC/DSD/HBR deep dive, Phase 8 network/casting/lyrics ecosystem, and ARM64/multi-GPU HIL), plus an interactive Darkroom Charcoal (`#090a0c`) vs Ivory Gallery (`#f4f2ed`) theme swatch preview.

**DESIGN SYSTEM (REQUIRED):**
- Theme: Darkroom editorial ("Cinema Atelier"), `#090a0c` canvas, `#0c0d10` sunken rails, `#121418` raised cards, `#050608` theater frames, zero purple/neon gradients.
- Accent: Warm Anodized Gold `#c5a16b` (primary CTA fill uses `#15110a` ink; soft tint `rgba(197, 161, 107, 0.17)`). Semantic technical spec dots/pills only: `#3b82f6` (4K), `#d99a26` (HDR), `#10b981` (PipeWire/Audio), `#34d399` (CI Passing).
- Ink Hierarchy: `#f3f2ef` primary, `#bcbec6` secondary, `#9298a6` tertiary, `#606572` muted.
- Surfaces & Borders: Directional top specular rim `1px solid rgba(255,255,255,0.12)` with darkroom contact shadows (`0 12px 32px rgba(0,0,0,0.47)`). Flat hairline dividers `rgba(255,255,255,0.08)`.
- Typography: Editorial serif headings (`Noto Serif CJK SC` / `Playfair Display` / serif fallback), clean sans UI (`Inter` / `Noto Sans CJK SC`), monospace `tabular-nums` (`JetBrains Mono`) for technical specs, SHAs, codecs, and package commands.
- Geometry: `4px` spacing grid, `8px` card/button radius, `999px` pill badges, crisp floating `56px` translucent glass topbar.
- Restraint & Authenticity: Authentic Linux cinema & audiophile engineering tone, high contrast, honest capability labels (default `libmpv` + Direct HDR vs experimental default-off native FFmpeg/`libplacebo` SDR output; MIT source code vs third-party LGPL/GPL binary notices).

**Page Structure:**
1. Floating translucent `56px` top navigation bar matching `index.html`, `downloads.html`, `architecture.html`, and `compliance.html`: Overview, Downloads, Architecture, Compliance, Roadmap (active gold), status pill (`main · 78cfe8d`), GitHub CTA.
2. Dual-Gauge Progress Hero: Track A (Bottom-Layer Refactor & Ship-Ready Beta: `95–97%`) vs Track B (Full 2026 Audiophile/Ecosystem Vision: `73–77%`), with clear status disclaimers.
3. Four Future Milestone Cards (`#121418`): Native Hardware Zero-Copy & Physical HDR/DV P7; Phase 9 Audiophile DAC/DSD/HDMI HBR Deep Dive; Phase 8 Network/Casting/Lyrics & Confined Extensions; Multi-GPU & ARM64 HIL Expansion.
4. Interactive Darkroom Charcoal (`#090a0c`) vs Curated Ivory Gallery (`#f4f2ed`) theme swatch card.
5. Honest footer matching the other 4 pages.
