pragma Singleton
import QtQuick

// LumaCinema v0.4 — Cinema Atelier Design System
// Warm darkroom charcoal (#090A0C) & curated museum ivory paper (#F4F2ED).
// Uses C++ QFontDatabase-probed font families (appFonts.sans / appFonts.mono)
// so Linux systems NEVER fall back to NSimSun.
QtObject {
    id: theme

    property string themePreference: "dark" // "light" | "dark" | "system"
    property bool darkMode: true
    property string accentName: "graphite"
    property string customAccentHex: "#3b82f6"
    property bool blurDisabled: false
    property bool reducedMotion: false
    property string homeStyle: "library" // "welcome" | "library" | "hub"
    property int hudHideDelayMs: 3000    // 0 = never hide, >0 = ms

    function applyThemePreference(pref, sysDark) {
        themePreference = pref || "dark"
        if (themePreference === "system") darkMode = !!sysDark
        else darkMode = (themePreference === "dark")
    }

    readonly property var accentSwatches: [
        { id: "graphite", label: "暗房炭", hex: "#18191c", darkHex: "#f0eee9" },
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
        for (var i = 0; i < accentSwatches.length; ++i) {
            if (accentSwatches[i].id === accentName) {
                return darkMode ? accentSwatches[i].darkHex : accentSwatches[i].hex
            }
        }
        return darkMode ? "#f0eee9" : "#18191c"
    }

    readonly property string activeAccentHex: {
        if (accentName === "custom") return customAccentHex
        for (var i = 0; i < accentSwatches.length; ++i) {
            if (accentSwatches[i].id === accentName) {
                return darkMode ? accentSwatches[i].darkHex : accentSwatches[i].hex
            }
        }
        return darkMode ? "#f0eee9" : "#18191c"
    }

    // Automatic WCAG relative-luminance contrast foreground
    readonly property color accentFg: {
        var c = Qt.color(activeAccentHex)
        var lum = 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b
        return lum > 0.54 ? "#090a0c" : "#ffffff"
    }

    readonly property color accentSoft: Qt.rgba(accent.r, accent.g, accent.b, darkMode ? 0.18 : 0.10)

    readonly property string accentLabel: {
        if (accentName === "custom") return "自定义"
        for (var i = 0; i < accentSwatches.length; ++i) {
            if (accentSwatches[i].id === accentName) return accentSwatches[i].label
        }
        return "暗房炭"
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

    // Quiet hairline borders (6–10% ramp opacity)
    readonly property color borderSubtle:    darkMode ? "#16ffffff" : "#14181612"
    readonly property color borderStrong:    darkMode ? "#2cffffff" : "#24181612"
    readonly property color borderFocus:     accent

    // Three disciplined ink roles (warm-tinted ramp)
    readonly property color ink1: darkMode ? "#f3f2ef" : "#161513"
    readonly property color ink2: darkMode ? "#a8a9ad" : "#524f49"
    readonly property color ink3: darkMode ? "#75777d" : "#7c786f"
    readonly property color ink4: darkMode ? "#4e5057" : "#a39f95"

    // Player Theater Palette (100% Immune to Light Mode)
    readonly property color theaterBg:          "#050608"
    readonly property color theaterPill:        "#e80d0f14"
    readonly property color theaterPillBorder:  "#26ffffff"
    readonly property color theaterInk1:        "#f5f6f8"
    readonly property color theaterInk2:        "#a9afb9"
    readonly property color theaterGlassTint:   "#eb0d0f14"
    readonly property color theaterGlassSolid:  "#f20d0f14"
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

    readonly property int durPress:  reducedMotion ? 0 : 95
    readonly property int durFast:   reducedMotion ? 0 : 120
    readonly property int durBase:   reducedMotion ? 0 : 190
    readonly property int durSlow:   reducedMotion ? 0 : 280

    // Dynamically resolved sans-serif & monospace fonts
    readonly property string fontSans: (typeof appFonts !== "undefined" && appFonts && appFonts.sans) ? appFonts.sans : "Noto Sans CJK SC"
    readonly property string fontMono: (typeof appFonts !== "undefined" && appFonts && appFonts.mono) ? appFonts.mono : "DejaVu Sans Mono"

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
