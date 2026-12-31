# LumaCinema — Cinema Atelier Design System

> Source of truth: extracted from `player/qml/theme/Theme.qml` (`LumaCinema v0.7.0`, darkroom anodized glass & warm charcoal / ivory gallery paper).

## 1. Visual Theme & Atmosphere

LumaCinema ("光影暗房 · Cinema Atelier") feels like a precision optical darkroom meets an archival cinema gallery: quiet, disciplined, tactile, and calibrated for long dark-room viewing sessions. Surfaces avoid harsh neon glows, purple gradients, or flat 1px boxes; depth comes from warm charcoal tonal steps, delicate directional top specular rims, recessed bottom shadows, and restrained Oklab ambient poster spill.

## 2. Color Palette & Roles

### Core Surfaces (Darkroom Default)
- **Window / Canvas Background**: `#090a0c` (Warm Darkroom Charcoal)
- **Sidebar / Sunken Chrome**: `#0c0d10` / `#0e1013`
- **Raised Card / Panel**: `#121418`
- **Input / Field Background**: `#0d0f12`
- **Control Glass Fill**: `rgba(255, 255, 255, 0.094)` (`#18ffffff`), hover `rgba(255, 255, 255, 0.14)` (`#24ffffff`)
- **Theater Backdrop (Light-mode immune)**: `#050608`

### Brand & Semantic Accents
- **Brand Warm Gold (Primary UI Accent)**: `#c5a16b` (dark text `#15110a` on gold fills; soft tint `rgba(197, 161, 107, 0.17)`)
- **Light Mode Warm Gold**: `#9b7247` (white `#ffffff` text)
- **Emerald Status Dot / Healthy**: `#34d399` / `#22c55e`
- **4K Spec Blue**: `#3b82f6`
- **HDR Gold**: `#d99a26`
- **Dolby Vision Violet**: `#9333ea`
- **Atmos / Audio Emerald**: `#10b981`
- **Warning / Error**: `#d46a60` / `#dc2626`

### Typography Ink Ramp
- **Primary Ink (`ink1`)**: `#f3f2ef` (warm ivory-white)
- **Secondary Ink (`ink2`)**: `#bcbec6`
- **Tertiary Ink (`ink3`)**: `#9298a6`
- **Muted / Disabled Ink (`ink4`)**: `#606572`

### Light Mode Counterpart (Curated Ivory Gallery)
- **Canvas**: `#f4f2ed` | **Raised Card**: `#ffffff` | **Sunken**: `#eae7df`
- **Ink1**: `#161513` | **Ink2**: `#4e4b45` | **Ink3**: `#706c64`

### Directional Optical Rims & Borders
- **Subtle Rim**: `rgba(255, 255, 255, 0.086)` (`#16ffffff`)
- **Strong Rim**: `rgba(255, 255, 255, 0.173)` (`#2cffffff`)
- **Top Specular Rim**: `rgba(255, 255, 255, 0.188)` (`#30ffffff`)
- **Contact Shadow**: `rgba(0, 0, 0, 0.47)` (`#78000000`)

## 3. Typography Rules

- **Display / Editorial Serif**: `Noto Serif CJK SC` / Georgia-class editorial serif for cinema titles and archive headings.
- **UI Sans**: `Inter` / `Noto Sans CJK SC` for clean navigation, body copy, and controls.
- **Technical Monospace**: `JetBrains Mono` / `DejaVu Sans Mono` (`tabular-nums`) for codecs, commit SHAs, CI metrics, frame rates, sample rates, and diagnostic JSON.
- **Type Scale**: `11px` (xs spec pills), `13px` (sm UI/meta), `15px` (md body), `18px` (lg card title), `24px–56px` (xl display / hero).

## 4. Layout & Geometry

- **Spacing Grid**: strict `4px` base unit.
- **Corner Radii**: `8px` for cards, nav items, and controls; `999px` for status pills and segmented buttons; `0px` for full-bleed canvas edges.
- **Header**: Floating `52px–56px` translucent glass top navigation bar with subtle bottom hairline and crisp active indicator.
- **No Clutter**: Generous negative space, left-aligned scannable grids, single-row feature comparisons, zero floating neon blobs.

## 5. Honesty & Content Guardrails

- Never advertise combined LumaCinema binaries as "MIT-only" (first-party source is MIT; linked/bundled dependencies include LGPL-2.1, LGPL-3.0, MPL-2.0 + GPL-3.0-or-later CamillaDSP, ISC libass, FFmpeg/libmpv per-distro).
- Never claim unverified certifications (physical HDR scanout, Dolby Vision P7 FEL/RPU, native hardware zero-copy decode, `aarch64` packages, or DAC bit-perfect certification). Clearly distinguish default `libmpv` + Direct HDR `gpu-next` from the experimental default-off native FFmpeg/`libplacebo` engine (currently Rec.709/BT.1886/100 nits SDR via CPU decode).

## 6. Design System Notes for Stitch Generation

**DESIGN SYSTEM (REQUIRED):**
- Theme: Darkroom editorial ("Cinema Atelier"), `#090a0c` canvas, `#0c0d10` sunken rails, `#121418` raised cards, `#050608` theater frames, zero purple/neon gradients.
- Accent: Warm Anodized Gold `#c5a16b` (primary CTA fill uses `#15110a` ink; soft tint `rgba(197, 161, 107, 0.17)`). Semantic technical spec dots/pills only: `#3b82f6` (4K), `#d99a26` (HDR), `#10b981` (PipeWire/Audio), `#34d399` (CI Passing).
- Ink Hierarchy: `#f3f2ef` primary, `#bcbec6` secondary, `#9298a6` tertiary, `#606572` muted.
- Surfaces & Borders: Directional top specular rim `1px solid rgba(255,255,255,0.12)` with darkroom contact shadows (`0 12px 32px rgba(0,0,0,0.47)`). Flat hairline dividers `rgba(255,255,255,0.08)`.
- Typography: Editorial serif headings (`Noto Serif CJK SC` / `Playfair Display` / serif fallback), clean sans UI (`Inter` / `Noto Sans CJK SC`), monospace `tabular-nums` (`JetBrains Mono`) for technical specs, SHAs, codecs, and package commands.
- Geometry: `4px` spacing grid, `8px` card/button radius, `999px` pill badges, crisp floating `56px` translucent glass topbar.
- Restraint & Authenticity: Authentic Linux cinema & audiophile engineering tone, high contrast, honest capability labels (default `libmpv` + Direct HDR vs experimental default-off native FFmpeg/`libplacebo` SDR output; MIT source code vs third-party LGPL/GPL binary notices).
