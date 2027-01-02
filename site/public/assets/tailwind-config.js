/* Shared WCAG 2.2 AA Darkroom & Matugen Tonal Tailwind Config for LumaCinema */
tailwind.config = {
  darkMode: "class",
  theme: {
    extend: {
      colors: {
        "theater-backdrop": "#050608",
        "canvas-background": "#090a0c",
        "sunken-chrome": "#0c0d10",
        "input-background": "#0d0f12",
        "raised-card": "#121418",
        "surface-container-low": "#1b1c1e",
        "surface-container": "#1f2022",
        "surface-container-high": "#292a2c",
        "surface-container-highest": "#343537",
        "surface-bright": "#38393b",
        "primary": "#e7c088",
        "primary-container": "#c5a16b",
        "gold-accent": "#c5a16b",
        "on-primary-fixed": "#15110a",
        "outline-variant": "#4e453a",
        "outline-control": "#827868",
        "ink-primary": "#f3f2ef",
        "ink-secondary": "#bcbec6",
        "ink-tertiary": "#9298a6",
        "ink-muted": "#868c9a",
        "status-emerald": "#34d399",
        "audio-emerald": "#10b981",
        "spec-blue": "#60a5fa",
        "hdr-gold": "#d99a26",
        "dolby-violet": "#c084fc",
        "error-red": "#f28b82"
      },
      fontFamily: {
        sans: ["Inter", "Noto Sans CJK SC", "sans-serif"],
        serif: ["Noto Serif", "Noto Serif CJK SC", "Georgia", "serif"],
        mono: ["JetBrains Mono", "DejaVu Sans Mono", "monospace"]
      }
    }
  }
};
