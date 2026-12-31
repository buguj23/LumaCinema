---
page: compliance
---
A darkroom auditable licensing and LGPL compliance matrix page for **LumaCinema**, reflecting `docs/LICENSING_AND_COMPLIANCE.md`: first-party MIT source code vs combined binary obligations across all 7 distribution artifacts, `libluma-placebo-libav.so.1` 2-symbol ABI isolation, CamillaDSP MPL-2.0 + GPL-3.0-or-later notices, AppImage Ubuntu media source archiving, and private Qt 6.7.3 + ICU 73.2 records.

**DESIGN SYSTEM (REQUIRED):**
- Theme: Darkroom editorial ("Cinema Atelier"), `#090a0c` canvas, `#0c0d10` sunken rails, `#121418` raised cards, `#050608` theater frames, zero purple/neon gradients.
- Accent: Warm Anodized Gold `#c5a16b` (primary CTA fill uses `#15110a` ink; soft tint `rgba(197, 161, 107, 0.17)`). Semantic technical spec dots/pills only: `#3b82f6` (4K), `#d99a26` (HDR), `#10b981` (PipeWire/Audio), `#34d399` (CI Passing).
- Ink Hierarchy: `#f3f2ef` primary, `#bcbec6` secondary, `#9298a6` tertiary, `#606572` muted.
- Surfaces & Borders: Directional top specular rim `1px solid rgba(255,255,255,0.12)` with darkroom contact shadows (`0 12px 32px rgba(0,0,0,0.47)`). Flat hairline dividers `rgba(255,255,255,0.08)`.
- Typography: Editorial serif headings (`Noto Serif CJK SC` / `Playfair Display` / serif fallback), clean sans UI (`Inter` / `Noto Sans CJK SC`), monospace `tabular-nums` (`JetBrains Mono`) for technical specs, SHAs, codecs, and package commands.
- Geometry: `4px` spacing grid, `8px` card/button radius, `999px` pill badges, crisp floating `56px` translucent glass topbar.
- Restraint & Authenticity: Authentic Linux cinema & audiophile engineering tone, high contrast, honest capability labels (default `libmpv` + Direct HDR vs experimental default-off native FFmpeg/`libplacebo` SDR output; MIT source code vs third-party LGPL/GPL binary notices).

**Page Structure:**
1. Floating translucent `56px` top navigation bar matching `index.html`, `downloads.html`, and `architecture.html`: Overview, Downloads, Architecture, Compliance (active gold), status pill (`main · 78cfe8d`), GitHub CTA.
2. Compact editorial page header: serif title "Licensing & LGPL Compliance Matrix", explicit amber notice banner: "Combined binary packages are NEVER MIT-only."
3. Component License Inventory table (LumaCinema MIT, `libluma-placebo-libav.so.1` LGPL-2.1, `libplacebo` LGPL-2.1, FFmpeg, `libass` ISC, `libmpv`, Qt 6 LGPL-3.0, ICU 73.2, GLSL Shaders MIT/LGPL-3.0, CamillaDSP 4.1 MPL-2.0 + GPL-3.0-or-later).
4. Per-Package Distribution Matrix covering all 7 artifacts (Debian 13 `.deb`, Ubuntu 24.04 `.deb`, Fedora 42 `.rpm`, openSUSE `.rpm`, Arch `.pkg.tar.zst`, Flatpak KDE 6.12, Portable AppImage `x86_64`), highlighting relink/replacement mechanisms and corresponding source status.
5. ABI Isolation & Pre-Tag Governance Checklist (`readelf -d` zero native `DT_NEEDED` in Native-OFF, 2-symbol export check in Native-ON, Arch `PKGBUILD` SHA-256 pinning, and remaining Qt/ICU/CamillaDSP pre-tag review items).
6. Honest footer matching the rest of the site (`© 2026 LumaCinema Contributors`, MIT first-party source vs third-party obligations).
