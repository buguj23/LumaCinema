pragma Singleton
pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// LumaCinema Cinema Atelier Design System (v0.7)
// Darkroom anodized glass & warm charcoal (#090A0C) / Curated museum ivory cotton paper (#F4F2ED).
// Directional top specular rims, subtle Oklab ambient poster spill, and WCAG-checked ink/accent roles.
QtObject {
    id: theme

    property string themePreference: "dark" // "light" | "dark" | "system"
    property bool darkMode: true
    property string accentName: "graphite"
    property string customAccentHex: "#c5a16b"
    property bool blurDisabled: false
    property bool reducedMotion: false
    property string homeStyle: "library" // "welcome" | "library" | "hub"
    property string homeShell: "figma" // "figma" (Cinema Atelier 2.0) | "legacy" (经典可回退首页)
    property int hudHideDelayMs: 3000    // 0 = never hide, >0 = ms

    // Dynamic Oklab-inspired ambient poster spill color (5-8% darkroom bounce light)
    property color ambientSpillColor: darkMode ? "#263348" : "#d8cfc0"
    property real ambientSpillStrength: darkMode ? 0.075 : 0.045

    function setAmbientFromHex(hex) {
        if (hex && /^#[0-9a-fA-F]{6}$/.test(String(hex))) {
            ambientSpillColor = String(hex)
        }
    }

    // Perceptual Oklab hue angle (0..360) for Darkroom Light Table rainbow spectrum ordering
    function hexToSpectrumKey(hex) {
        if (!hex || !/^#[0-9a-fA-F]{6}$/.test(String(hex))) return 999.0
        var c = Qt.color(String(hex))
        // Convert sRGB -> linear -> Oklab a,b -> hue
        var lin = function(v) { return v <= 0.04045 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4) }
        var r = lin(c.r), g = lin(c.g), b = lin(c.b)
        var l = Math.cbrt(Math.max(0, 0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b))
        var m = Math.cbrt(Math.max(0, 0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b))
        var s = Math.cbrt(Math.max(0, 0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b))
        var L = 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s
        var a = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s
        var bb = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s
        var chroma = Math.sqrt(a * a + bb * bb)
        // Group low-chroma monochrome films smoothly at the silver-halide end of the light table
        if (chroma < 0.028) return 400.0 + (1.0 - L) * 100.0
        var deg = Math.atan2(bb, a) * 180.0 / Math.PI
        if (deg < 0) deg += 360.0
        // Rotate spectrum start so nocturnal cyan/blue transitions smoothly -> emerald -> amber -> vermilion -> magenta
        return (deg + 140.0) % 360.0
    }

    function applyThemePreference(pref, sysDark) {
        themePreference = pref || "dark"
        if (themePreference === "system") darkMode = !!sysDark
        else darkMode = (themePreference === "dark")
    }

    readonly property var accentSwatches: [
        { id: "graphite", label: "暗房炭", darkLabel: "暗房象牙白", hex: "#18191c", darkHex: "#f0eee9" },
        { id: "slate",    label: "石板灰", hex: "#475569", darkHex: "#94a3b8" },
        { id: "sky",      label: "晴空蓝", hex: "#0369a1", darkHex: "#38bdf8" },
        { id: "blue",     label: "光学蓝", hex: "#1d4ed8", darkHex: "#60a5fa" },
        { id: "indigo",   label: "靛青",   hex: "#4338ca", darkHex: "#818cf8" },
        { id: "violet",   label: "暮紫",   hex: "#6d28d9", darkHex: "#a78bfa" },
        { id: "pink",     label: "绛红",   hex: "#be185d", darkHex: "#f472b6" },
        { id: "red",      label: "暗房红", hex: "#c82822", darkHex: "#ef4444" },
        { id: "orange",   label: "焦糖橙", hex: "#c2410c", darkHex: "#fb923c" },
        { id: "amber",    label: "胶片金", hex: "#b45309", darkHex: "#f5b942" },
        { id: "green",    label: "松柏绿", hex: "#15803d", darkHex: "#4ade80" },
        { id: "teal",     label: "青瓷",   hex: "#0f766e", darkHex: "#2dd4bf" }
    ]

    readonly property color accent: {
        if (accentName === "custom") return customAccentHex
        for (let i = 0; i < accentSwatches.length; ++i) {
            if (accentSwatches[i].id === accentName) {
                return darkMode ? accentSwatches[i].darkHex : accentSwatches[i].hex
            }
        }
        return darkMode ? "#f0eee9" : "#18191c"
    }

    readonly property string activeAccentHex: {
        if (accentName === "custom") return customAccentHex
        for (let i = 0; i < accentSwatches.length; ++i) {
            if (accentSwatches[i].id === accentName) {
                return darkMode ? accentSwatches[i].darkHex : accentSwatches[i].hex
            }
        }
        return darkMode ? "#f0eee9" : "#18191c"
    }

    // WCAG 2.x relative luminance / contrast (sRGB channels linearized before weighting)
    function srgbToLinear(v) {
        var c = Math.max(0, Math.min(1, v))
        return c <= 0.04045 ? (c / 12.92) : Math.pow((c + 0.055) / 1.055, 2.4)
    }

    function relativeLuminance(colorValue) {
        var c = Qt.color(colorValue)
        return 0.2126 * srgbToLinear(c.r)
             + 0.7152 * srgbToLinear(c.g)
             + 0.0722 * srgbToLinear(c.b)
    }

    function contrastRatio(fgColor, bgColor) {
        var l1 = relativeLuminance(fgColor)
        var l2 = relativeLuminance(bgColor)
        var hi = Math.max(l1, l2)
        var lo = Math.min(l1, l2)
        return (hi + 0.05) / (lo + 0.05)
    }

    // Pick whichever of dark/light ink has the higher actual WCAG contrast on the accent.
    readonly property color accentFg: {
        return contrastRatio("#090a0c", activeAccentHex) >= contrastRatio("#ffffff", activeAccentHex)
               ? "#090a0c" : "#ffffff"
    }

    readonly property color accentSoft: Qt.rgba(accent.r, accent.g, accent.b, darkMode ? 0.18 : 0.10)

    // Locked warm-gold + neutral UI chrome accent (unifies active icons, segmented controls, focus rings, primary buttons)
    readonly property color brandGold:      darkMode ? "#c5a16b" : "#9b7247"
    readonly property color uiAccent:       brandGold
    readonly property color uiAccentFg:     darkMode ? "#15110a" : "#ffffff"
    readonly property color uiAccentSoft:   Qt.rgba(brandGold.r, brandGold.g, brandGold.b, darkMode ? 0.17 : 0.12)
    readonly property color dangerSoft:     darkMode ? "#d46a60" : "#b53a32"
    readonly property color emeraldDot:     darkMode ? "#34d399" : "#10b981"

    readonly property string accentLabel: {
        if (accentName === "custom") return "自定义"
        for (let i = 0; i < accentSwatches.length; ++i) {
            if (accentSwatches[i].id === accentName) {
                return (darkMode && accentSwatches[i].darkLabel) ? accentSwatches[i].darkLabel : accentSwatches[i].label
            }
        }
        return darkMode ? "暗房象牙白" : "暗房炭"
    }

    // Shared Tooltip Warm-Group state (first hover waits 360ms, adjacent opens at 0ms)
    property double tooltipWarmUntilMs: 0
    function isTooltipWarm() { return Date.now() < tooltipWarmUntilMs }
    function markTooltipWarm() { tooltipWarmUntilMs = Date.now() + 650 }

    // Shell Surfaces — Warm Darkroom Charcoal (#090A0C) / Curated Ivory Gallery Paper (#F4F2ED)
    readonly property color bgWindow:        darkMode ? "#090a0c" : "#f4f2ed"
    readonly property color bgSidebar:       darkMode ? "#0c0d10" : "#eceae3"
    readonly property color bgCanvas:        darkMode ? "#090a0c" : "#f4f2ed"
    readonly property color bgRaised:        darkMode ? "#121418" : "#ffffff"
    readonly property color bgSunken:        darkMode ? "#0e1013" : "#eae7df"
    readonly property color bgControl:       darkMode ? "#18ffffff" : "#0c141412"
    readonly property color bgControlHover:  darkMode ? "#24ffffff" : "#16141412"
    readonly property color bgControlActive: darkMode ? "#ffffff"   : "#ffffff"
    readonly property color fieldBg:         darkMode ? "#0d0f12" : "#efede7"

    // Quiet hairline borders & directional optical surface rims (breaks flat 4-sided 1px boxes!)
    readonly property color borderSubtle:        darkMode ? "#16ffffff" : "#14181612"
    readonly property color borderStrong:        darkMode ? "#2cffffff" : "#24181612"
    readonly property color borderFocus:         uiAccent
    readonly property color cardRim:             darkMode ? "#14ffffff" : "#18181612"
    readonly property color cardTopHighlight:    darkMode ? "#1affffff" : "#ccffffff"
    readonly property color specularRimTop:      darkMode ? "#30ffffff" : "#ccffffff"
    readonly property color recessedShadowBot:   darkMode ? "#66000000" : "#18141210"
    readonly property color contactShadow:       darkMode ? "#78000000" : "#1a181612"
    readonly property color letterpressDivider:  darkMode ? "#12ffffff" : "#1c181612"
    readonly property color letterpressHighlight:darkMode ? "#08ffffff" : "#bbffffff"

    // Three disciplined ink roles (warm-tinted ramp with WCAG AA contrast on #121418 darkroom cards)
    readonly property color ink1: darkMode ? "#f3f2ef" : "#161513"
    readonly property color ink2: darkMode ? "#bcbec6" : "#4e4b45"
    readonly property color ink3: darkMode ? "#9298a6" : "#706c64"
    readonly property color ink4: darkMode ? "#606572" : "#9c978d"

    // Player Theater Palette (100% Immune to Light Mode)
    readonly property color theaterBg:          "#050608"
    readonly property color theaterPill:        "#e80d0f14"
    readonly property color theaterPillBorder:  "#26ffffff"
    readonly property color theaterInk1:        "#f5f6f8"
    readonly property color theaterInk2:        "#a9afb9"
    readonly property color theaterGlassTint:   "#eb0d0f14"
    readonly property color theaterGlassSolid:  "#ff090a0d"
    readonly property color theaterGlassBorder: "#28ffffff"

    // Semantic / Technical Spec Accents
    readonly property color badge4k:    "#3b82f6"
    readonly property color badgeHdr:   "#d99a26"
    readonly property color badgeDv:    "#9333ea"
    readonly property color badgeAtmos: "#10b981"
    readonly property color badgeOk:    "#22c55e"
    readonly property color badgeWarn:  "#dc2626"

    // Crisp editorial radii (4px spacing grid)
    readonly property int radiusCanvas:  0
    readonly property int radiusCard:    8
    readonly property int radiusNav:     8
    readonly property int radiusControl: 8
    readonly property int radiusPill:    999

    readonly property int durPress:   reducedMotion ? 0 : 115
    readonly property int durRelease: reducedMotion ? 0 : 75
    readonly property int durFast:    reducedMotion ? 0 : 120
    readonly property int durBase:    reducedMotion ? 0 : 190
    readonly property int durSlow:    reducedMotion ? 0 : 280

    // Dynamically resolved sans-serif & monospace fonts
    readonly property string fontSans: (typeof AppFonts !== "undefined" && AppFonts && AppFonts.sans) ? AppFonts.sans : "Noto Sans CJK SC"
    readonly property string fontMono: (typeof AppFonts !== "undefined" && AppFonts && AppFonts.mono) ? AppFonts.mono : "DejaVu Sans Mono"
    readonly property string fontSerif: "Noto Serif CJK SC"

    readonly property int textXs:  11
    readonly property int textSm:  13
    readonly property int textMd:  15
    readonly property int textLg:  18
    readonly property int textXl:  24

    function formatTime(sec) {
        if (!sec || sec < 0 || !isFinite(sec)) return "00:00"
        var total = Math.floor(sec)
        var h = Math.floor(total / 3600)
        var m = Math.floor((total % 3600) / 60)
        var s = total % 60
        var mm = (m < 10 ? "0" : "") + m
        var ss = (s < 10 ? "0" : "") + s
        return h > 0 ? (h + ":" + mm + ":" + ss) : (mm + ":" + ss)
    }

    function formatRemaining(pos, dur) {
        if (!dur || dur <= 0) return "-00:00"
        return "-" + formatTime(Math.max(0, dur - pos))
    }

    function formatRemainingMinutes(pos, dur) {
        var rem = Math.max(0, (dur || 0) - (pos || 0))
        if (rem < 60) return "剩不到 1 分钟"
        var mins = Math.round(rem / 60)
        if (mins < 60) return "剩 " + mins + " 分钟"
        var h = Math.floor(mins / 60)
        var m = mins % 60
        return m > 0 ? ("剩 " + h + " 小时 " + m + " 分") : ("剩 " + h + " 小时")
    }

    function formatSpeed(spd) {
        if (!spd || !isFinite(spd)) return "1.0×"
        var rounded2 = Math.round(spd * 100) / 100
        if (Math.round(rounded2 * 10) === rounded2 * 10) {
            return rounded2.toFixed(1) + "×"
        }
        return rounded2.toFixed(2) + "×"
    }

    function formatSize(bytes) {
        if (!bytes || bytes <= 0) return ""
        if (bytes >= 1073741824) return (bytes / 1073741824.0).toFixed(1) + " GB"
        if (bytes >= 1048576) return (bytes / 1048576.0).toFixed(0) + " MB"
        return Math.max(1, Math.round(bytes / 1024.0)) + " KB"
    }

    function formatEndsAt(durationSec, positionSec) {
        var rem = Math.max(0, (durationSec || 0) - (positionSec || 0))
        if (rem < 60) return ""
        var end = new Date(Date.now() + rem * 1000)
        var hh = (end.getHours() < 10 ? "0" : "") + end.getHours()
        var mm = (end.getMinutes() < 10 ? "0" : "") + end.getMinutes()
        return hh + ":" + mm
    }
}
