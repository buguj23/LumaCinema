# LumaCinema Static Site & WCAG 2.2 Audit Policy

`site/public/` contains the four static pages (`index.html`, `downloads.html`,
`architecture.html`, `compliance.html`) plus local assets in `site/public/assets/`.

## External CDN Dependencies vs. Offline / Enterprise Audits

Currently, `site/public/*.html` references two external HTTPS origins:

1. **Tailwind Play CDN** (`https://cdn.tailwindcss.com?plugins=forms,container-queries`)
   for utility CSS classes.
2. **Google Fonts** (`https://fonts.googleapis.com`, `https://fonts.gstatic.com`)
   for `Inter`, `JetBrains Mono`, `Noto Serif`, and `Material Symbols Outlined`.

### Deterministic Audit Expectations

- **Network-permitted CI / workstation audits (supported today)**:
  ```bash
  cd site
  npm ci
  npm run verify:wcag22
  ```
  `verify-wcag22.mjs` serves `site/public/` locally over loopback HTTP and runs
  Playwright + `axe-core` across `320x568`, `390x844`, and `1280x800` viewports.
  Outbound HTTPS access to `cdn.tailwindcss.com` is required so Tailwind utility
  classes are generated before layout and contrast checks execute.
- **Graceful fallbacks when Google Fonts is blocked**:
  - Typography falls back to the local system font stacks configured in each
    page (`Noto Sans CJK SC` / `sans-serif`, `Georgia` / `serif`,
    `DejaVu Sans Mono` / `monospace`).
  - All `.material-symbols-outlined` spans carry `aria-hidden="true"`, so
    screen-reader semantics remain intact even if the icon font is unavailable.
- **Strict air-gapped / offline enterprise audits**:
  Because `site/public/*.html` currently uses Tailwind Play CDN rather than a
  precompiled local stylesheet, running `verify-wcag22.mjs` with zero outbound
  network access will not load Tailwind utility styles. For fully air-gapped
  deployments or offline enterprise WCAG audits, self-host the assets first:
  1. Precompile Tailwind CSS into `site/public/assets/tailwind.css` using
     `@tailwindcss/cli` against `site/public/*.html` and replace the
     `cdn.tailwindcss.com` `<script>` tag with `<link rel="stylesheet" href="assets/tailwind.css" />`.
  2. Vendor WOFF2 subsets for `Inter`, `JetBrains Mono`, `Noto Serif`, and
     `Material Symbols Outlined` under `site/public/assets/fonts/` (or replace
     icon ligatures with inline SVGs) and add their upstream OFL-1.1 /
     Apache-2.0 license notices under `LICENSES/THIRD_PARTY/`.
