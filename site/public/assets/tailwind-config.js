/* Shared WCAG 2.2 AA Darkroom & Matugen Tonal Tailwind Config for LumaCinema */
tailwind.config = {
  darkMode: "class",
  theme: {
    extend: {
      colors: {
        "theater-backdrop": "#050608",
        "surface-container-lowest": "#040507",
        "canvas-background": "#090a0c",
        "sunken-chrome": "#0c0d10",
        "input-background": "#0d0f12",
        "raised-card": "#121418",
        "surface-container-low": "#0d0e11",
        "surface-container": "#111315",
        "surface-container-high": "#17181b",
        "surface-container-highest": "#1e1f22",
        "surface-bright": "#252729",
        "primary": "#e7c088",
        "primary-container": "#c5a16b",
        "gold-accent": "#c5a16b",
        "on-primary-fixed": "#15110a",
        "outline-variant": "#4e453a",
        "outline-control": "#827868",
        "ink-primary": "#f3f2ef",
        "ink-secondary": "#bcbec6",
        "ink-tertiary": "#9aa0ae",
        "ink-muted": "#8c92a1",
        "status-emerald": "#34d399",
        "audio-emerald": "#10b981",
        "spec-blue": "#60a5fa",
        "hdr-gold": "#e8ad38",
        "dolby-violet": "#c084fc",
        "error-red": "#f87171"
      },
      fontFamily: {
        sans: ["Inter", "Noto Sans CJK SC", "sans-serif"],
        serif: ["Noto Serif", "Noto Serif CJK SC", "Georgia", "serif"],
        mono: ["JetBrains Mono", "DejaVu Sans Mono", "monospace"]
      }
    }
  }
};
