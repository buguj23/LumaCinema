# LumaCinema — Cinema Atelier Design System

> Source of truth: matte Quickshell + Material 3 Expressive Bento darkroom architecture (`LumaCinema v0.7.0`, solid Matugen-aligned charcoal tonal surfaces & ivory gallery paper, shared across `site/public/assets/tailwind-config.js`, `site/public/assets/bento-theme.css`, and `site/public/assets/site-shell.js`).

## 1. Visual Theme & Atmosphere

LumaCinema ("光影暗房 · Cinema Atelier") feels like a precision optical darkroom meets an archival cinema gallery: quiet, disciplined, tactile, and calibrated for long dark-room viewing sessions. Surfaces avoid frosted `backdrop-blur` glassmorphism, harsh neon glows, purple gradients, or specular glass rims; depth comes from solid matte charcoal Matugen tonal elevation steps, crisp 1px `outline-variant` structural borders, restrained darkroom contact shadows, and expressive 22px Bento tile geometry.

## 2. Color Palette & Roles

### Core Matte Tonal Surfaces (Darkroom Default)
- **Theater Backdrop (Light-mode immune)**: `#050608` (`--theater-backdrop`)
- **Window / Canvas Background (`surface-container-lowest`)**: `#090a0c` (`--canvas-background`)
- **Sidebar / Sunken Chrome**: `#0c0d10` (`--sunken-chrome`)
- **Input / Field Background**: `#0d0f12` (`--input-background`)
- **Raised Card / Bento Tile**: `#121418` (`--raised-card`)
- **Surface Container Low (Sticky Quickshell Capsule Fill)**: `#1b1c1e` (`--surface-container-low`)
- **Surface Container**: `#1f2022` (`--surface-container`)
- **Surface Container High (Active Nav / Control Fill)**: `#292a2c` (`--surface-container-high`)
- **Surface Container Highest**: `#343537` (`--surface-container-highest`)
- **Surface Bright (Hover Control Fill)**: `#38393b` (`--surface-bright`)

### Brand & Semantic Accents (WCAG 2.2 AA Verified >= 4.5:1)
- **Primary Warm Gold Ink / Focus Ring (`primary`)**: `#e7c088`
- **Primary Container Warm Gold (`primary-container` / `gold-accent`)**: `#c5a16b` (dark text `#15110a` `--on-primary-fixed` on gold fills; soft tint `rgba(197, 161, 107, 0.15)`)
- **Light Mode Warm Gold**: `#9b7247` (white `#ffffff` text)
- **Emerald Status Dot / Healthy (`status-emerald`)**: `#34d399`
- **Atmos / PipeWire Audio Emerald (`audio-emerald`)**: `#10b981`
- **4K / Technical Spec Blue (`spec-blue`)**: `#60a5fa` (6.29:1+ on `bg-spec-blue/10` over `#121418`, 7.25:1 on `#121418`)
- **HDR Gold (`hdr-gold`)**: `#d99a26`
- **Dolby Vision / Sandbox Violet (`dolby-violet`)**: `#c084fc` (6.07:1+ on `bg-dolby-violet/10` over `#121418`, 6.98:1 on `#121418`)
- **Warning / Error (`error-red`)**: `#f28b82`

### Typography Ink Ramp (WCAG 2.2 AA Verified)
- **Primary Ink (`ink-primary`)**: `#f3f2ef` (warm ivory-white)
- **Secondary Ink (`ink-secondary`)**: `#bcbec6`
- **Tertiary Ink (`ink-tertiary`)**: `#9298a6` (6.38:1 on `#121418`)
- **Muted Ink (`ink-muted`)**: `#868c9a` (5.47:1 on `#121418`, 4.84:1 on `#1f2022`, subtly darker than `ink-tertiary`)

### Light Mode Counterpart (Curated Ivory Gallery)
- **Canvas**: `#f4f2ed` | **Raised Card**: `#ffffff` | **Sunken**: `#eae7df`
- **Ink1**: `#161513` | **Ink2**: `#4e4b45` | **Ink3**: `#706c64`

### Matte Structural Borders & Elevation
- **Outline Variant (`--outline-variant`)**: `#4e453a` (crisp `1px solid var(--outline-variant)` structural tile & capsule borders, zero glass rims)
- **Hairline Divider (`.hairline-divider`)**: `var(--outline-variant)`
- **Contact Shadow (`.darkroom-shadow`)**: `0 12px 32px rgba(0, 0, 0, 0.47)`
- **Strict Zero-Blur Rule**: Never use `backdrop-filter`, `backdrop-blur-*`, or translucent glass fills anywhere in `site/public/` or `.stitch/`.

## 3. Typography Rules

- **Display / Editorial Serif**: `Noto Serif` / `Noto Serif CJK SC` / Georgia-class editorial serif for cinema titles and archive headings.
- **UI Sans**: `Inter` / `Noto Sans CJK SC` for clean navigation, body copy, and controls.
- **Technical Monospace**: `JetBrains Mono` / `DejaVu Sans Mono` (`tabular-nums`) for codecs, commit SHAs, CI metrics, frame rates, sample rates, and diagnostic JSON.
- **Type Scale**: `11px` (xs spec pills), `13px` (sm UI/meta), `14px–16px` (md body), `20px` (lg card title), `28px–48px` (xl display / hero).

## 4. Layout, Geometry & Accessibility

- **Spacing Grid**: strict `4px` base unit.
- **Expressive Bento Corner Radii**: `22px` for matte Bento tiles and topbar capsule (`.bento-tile`, `.bento-topbar`); `14px` for controls, buttons, and code wells (`.bento-control`); `999px` for status pills, filter chips, and badges (`.bento-pill`); `0px` for full-bleed canvas edges.
- **Header**: Sticky matte Quickshell floating capsule (`56px` bar height inside `.bento-topbar`, solid `#1b1c1e` `surface-container-low` fill, `1px solid #4e453a` `outline-variant` border, unified `camera` brand mark, active `aria-current="page"` indicator, `main · v0.7.0` status pill, warm gold `#c5a16b` GitHub CTA, and accessible `>= 44x44px` mobile disclosure nav).
- **Motion & Reduced Motion**: GPU-composite-only (`transform`, `opacity`) transitions with global `@media (prefers-reduced-motion: reduce)` disabling smooth scroll and collapsing transforms to gentle opacity fades.
- **Shared Static Architecture**: Zero-build static HTML under `site/public/` importing `assets/tailwind-config.js` (synchronously after Tailwind Play CDN), `assets/bento-theme.css`, and `assets/site-shell.js`.
- **No Clutter**: Generous negative space, left-aligned scannable Bento grids, zero horizontal overflow down to `320px`, zero floating neon blobs.

## 5. Honesty & Content Guardrails

- Never advertise combined LumaCinema binaries as "MIT-only" (first-party source is MIT; linked/bundled dependencies include LGPL-2.1, LGPL-3.0, MPL-2.0 + GPL-3.0-or-later CamillaDSP, ISC libass, FFmpeg/libmpv per-distro).
- Never claim unverified certifications (physical HDR scanout, Dolby Vision P7 FEL/RPU, native hardware zero-copy decode, `aarch64` packages, or DAC bit-perfect certification). Clearly distinguish default `libmpv` + Direct HDR `gpu-next` from the experimental default-off native FFmpeg/`libplacebo` engine (currently Rec.709/BT.1886/100 nits SDR via CPU decode).

## 6. Design System Notes for Stitch Generation

**DESIGN SYSTEM (REQUIRED):**
- Theme: Matte Quickshell + Material 3 Expressive Bento darkroom editorial ("Cinema Atelier"), `#090a0c` canvas (`surface-container-lowest`), `#0c0d10` sunken rails, `#121418` raised Bento tiles, `#1b1c1e` `surface-container-low` capsule header, `#1f2022` `surface-container`, `#292a2c` `surface-container-high`, `#050608` theater frames, zero purple/neon gradients, zero `backdrop-blur` glassmorphism.
- Accent: Warm Gold `#e7c088` (`primary`) and `#c5a16b` (`primary-container` CTA fill with `#15110a` `on-primary-fixed` ink). WCAG 2.2 AA semantic technical spec dots/pills only: `#60a5fa` (4K / LGPL), `#d99a26` (HDR), `#c084fc` (Dolby Vision / Sandbox), `#10b981` (PipeWire/Audio), `#34d399` (CI Passing), `#f28b82` (Error).
- Ink Hierarchy (WCAG 2.2 AA >= 4.5:1): `#f3f2ef` primary, `#bcbec6` secondary, `#9298a6` tertiary, `#868c9a` muted.
- Surfaces & Borders: Solid matte Bento tiles (`.bento-tile`) with crisp `1px solid #4e453a` (`outline-variant`) borders and darkroom contact shadows (`0 12px 32px rgba(0,0,0,0.47)`). Hairline dividers use `var(--outline-variant)`. Zero specular rims or translucent blur.
- Typography: Editorial serif headings (`Noto Serif` / `Noto Serif CJK SC` / Georgia fallback), clean sans UI (`Inter` / `Noto Sans CJK SC`), monospace `tabular-nums` (`JetBrains Mono`) for technical specs, SHAs, codecs, and package commands.
- Geometry: `4px` spacing grid, `22px` Bento tile & topbar radius, `14px` control/button radius, `999px` pill badges, sticky matte Quickshell floating capsule topbar (`56px` bar height), `@media (prefers-reduced-motion: reduce)` compliant, importing shared `assets/tailwind-config.js`, `assets/bento-theme.css`, and `assets/site-shell.js`.
- Restraint & Authenticity: Authentic Linux cinema & audiophile engineering tone, high contrast, honest capability labels (default `libmpv` + Direct HDR `gpu-next` vs experimental default-off native FFmpeg/`libplacebo` Rec.709/BT.1886/100 nits SDR via CPU decode; first-party MIT source code vs combined binaries that are NOT MIT-only and inherit LGPL-2.1, LGPL-3.0, MPL-2.0, ISC, Unicode/ICU, and GPL-2.0+/GPL-3.0+ obligations including CamillaDSP 4.1; `aarch64` unbuilt/uncertified).
