---
page: downloads
---
A darkroom desktop downloads and distribution matrix page for **LumaCinema**, presenting Track 1 native Linux packages (Debian 13, Ubuntu 24.04, Fedora 42, openSUSE Tumbleweed, Arch/CachyOS) alongside Track 2 portable packages (Flatpak KDE 6.12 and AppImage), with clear CamillaDSP, SHA-256 verification, and `aarch64` status disclosures.

**DESIGN SYSTEM (REQUIRED):**
- Theme: Darkroom editorial ("Cinema Atelier"), `#090a0c` canvas, `#0c0d10` sunken rails, `#121418` raised cards, `#050608` theater frames, zero purple/neon gradients.
- Accent: Warm Anodized Gold `#c5a16b` (primary CTA fill uses `#15110a` ink; soft tint `rgba(197, 161, 107, 0.17)`). Semantic technical spec dots/pills only: `#3b82f6` (4K), `#d99a26` (HDR), `#10b981` (PipeWire/Audio), `#34d399` (CI Passing).
- Ink Hierarchy: `#f3f2ef` primary, `#bcbec6` secondary, `#9298a6` tertiary, `#606572` muted.
- Surfaces & Borders: Directional top specular rim `1px solid rgba(255,255,255,0.12)` with darkroom contact shadows (`0 12px 32px rgba(0,0,0,0.47)`). Flat hairline dividers `rgba(255,255,255,0.08)`.
- Typography: Editorial serif headings (`Noto Serif CJK SC` / `Playfair Display` / serif fallback), clean sans UI (`Inter` / `Noto Sans CJK SC`), monospace `tabular-nums` (`JetBrains Mono`) for technical specs, SHAs, codecs, and package commands.
- Geometry: `4px` spacing grid, `8px` card/button radius, `999px` pill badges, crisp floating `56px` translucent glass topbar.
- Restraint & Authenticity: Authentic Linux cinema & audiophile engineering tone, high contrast, honest capability labels (default `libmpv` + Direct HDR vs experimental default-off native FFmpeg/`libplacebo` SDR output; MIT source code vs third-party LGPL/GPL binary notices).

**Page Structure:**
1. Floating translucent `56px` top navigation bar matching `index.html`: LumaCinema brand left; links Overview (`index.html`), Downloads (active), Architecture (`architecture.html`), Compliance (`compliance.html`); right status pill (`main · 78cfe8d`) and GitHub button.
2. Compact editorial page header: serif title "Linux Distribution Packages", concise subtitle distinguishing Track 1 native packages (unrestricted ALSA Exclusive, `ReserveDevice1`, bundled `CamillaDSP 4.1`) from Track 2 sandbox/portable builds, plus an amber pill disclosing `aarch64: unbuilt / uncertified`.
3. Track 1 — Native Distro Packages table/grid (`#121418` raised cards): Debian 13 (`trixie`) `.deb`, Ubuntu 24.04 (`noble`) `.deb` (private Qt 6.7.3 + ICU 73.2), Fedora 42 `.rpm`, openSUSE Tumbleweed `.rpm`, Arch/CachyOS `.pkg.tar.zst` (including real distro dependency install commands from `README.md`, never inventing fake curl URLs).
4. Track 2 — Portable / Sandboxed Packages: Flatpak (`org.kde.Platform//6.12` + `codecs-extra`, Landlock + Secret Portal) and Portable AppImage (`x86_64`, Ubuntu media provenance + SHA-256 source archive pairing + `LD_LIBRARY_PATH` `libmpv` override verification).
5. Build From Source panel with tabbed/stacked commands for Rust `luma-hub`, C++23 CMake (`ENABLE_NATIVE_PLACEBO_ENGINE=ON|OFF`), and `./scripts/install-local.sh`, plus Ubuntu 24.04 Qt 6.7.3 `aqtinstall` note.
6. Pre-release governance & honest licensing footer matching `index.html` (MIT first-party source; combined binaries are not MIT-only; link to `LICENSING_AND_COMPLIANCE.md`).
