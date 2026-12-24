pragma Singleton
import QtQuick

// 1:1 MyPlayerGO Graphite Design System (Dual Light & Dark Theme)
// Uses C++ QFontDatabase-probed font families (appFonts.sans / appFonts.mono)
// so Linux systems NEVER fall back to NSimSun (新宋体)!
QtObject {
    id: theme

    property string themePreference: "light" // "light" | "dark" | "system"
    property bool darkMode: false
    property string accentName: "graphite"
    property string customAccentHex: "#3b82f6"
    property bool blurDisabled: false
    property bool reducedMotion: false
    property string homeStyle: "library" // "welcome" | "library" | "hub"
    property int hudHideDelayMs: 3000    // 0 = never hide, >0 = ms, -1 = edge-only

    function applyThemePreference(pref, sysDark) {
        themePreference = pref || "light"
        if (themePreference === "system") darkMode = !!sysDark
        else darkMode = (themePreference === "dark")
    }

    readonly property var accentSwatches: [
        { id: "graphite", label: "石墨",   hex: "#1d1f24", darkHex: "#e4e6eb" },
        { id: "slate",    label: "灰蓝",   hex: "#64748b", darkHex: "#94a3b8" },
        { id: "sky",      label: "天蓝",   hex: "#0284c7", darkHex: "#38bdf8" },
        { id: "blue",     label: "宝石蓝", hex: "#2563eb", darkHex: "#3b82f6" },
        { id: "indigo",   label: "靛蓝",   hex: "#4f46e5", darkHex: "#6366f1" },
        { id: "violet",   label: "紫罗兰", hex: "#7c3aed", darkHex: "#8b5cf6" },
        { id: "pink",     label: "玫红",   hex: "#db2777", darkHex: "#ec4899" },
        { id: "red",      label: "绯红",   hex: "#dc2626", darkHex: "#ef4444" },
        { id: "orange",   label: "琥珀橙", hex: "#ea580c", darkHex: "#f97316" },
        { id: "amber",    label: "暖金",   hex: "#d97706", darkHex: "#f59e0b" },
        { id: "green",    label: "翡翠绿", hex: "#16a34a", darkHex: "#22c55e" },
        { id: "teal",     label: "青碧",   hex: "#0d9488", darkHex: "#14b8a6" }
    ]

    readonly property color accent: {
        if (accentName === "custom") return customAccentHex
        for (var i = 0; i < accentSwatches.length; ++i) {
            if (accentSwatches[i].id === accentName) {
                return darkMode ? accentSwatches[i].darkHex : accentSwatches[i].hex
            }
        }
        return darkMode ? "#e4e6eb" : "#1d1f24"
    }

    readonly property string activeAccentHex: {
        if (accentName === "custom") return customAccentHex
        for (var i = 0; i < accentSwatches.length; ++i) {
            if (accentSwatches[i].id === accentName) {
                return darkMode ? accentSwatches[i].darkHex : accentSwatches[i].hex
            }
        }
        return darkMode ? "#e4e6eb" : "#1d1f24"
    }

    // Automatic WCAG relative-luminance contrast foreground
    readonly property color accentFg: {
        var c = Qt.color(activeAccentHex)
        var lum = 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b
        return lum > 0.56 ? "#0e1014" : "#ffffff"
    }

    readonly property color accentSoft: Qt.rgba(accent.r, accent.g, accent.b, darkMode ? 0.20 : 0.12)

    readonly property string accentLabel: {
        if (accentName === "custom") return "自定义"
        for (var i = 0; i < accentSwatches.length; ++i) {
            if (accentSwatches[i].id === accentName) return accentSwatches[i].label
        }
        return "石墨"
    }

    // Shared Tooltip Warm-Group state (Emil Kowalski / Apple Toolbar feel:
    // first hover waits 360ms, moving to adjacent button opens tooltip at 0ms!)
    property double tooltipWarmUntilMs: 0
    function isTooltipWarm() { return Date.now() < tooltipWarmUntilMs }
    function markTooltipWarm() { tooltipWarmUntilMs = Date.now() + 650 }

    // Shell Surfaces (Obsidian Cinema Graphite in Dark, Cool Gallery Paper in Light)
    readonly property color bgWindow:        darkMode ? "#0d0e11" : "#ecedf0"
    readonly property color bgSidebar:       darkMode ? "#0d0e11" : "#ecedf0"
    readonly property color bgCanvas:        darkMode ? "#13151a" : "#f7f8fa"
    readonly property color bgRaised:        darkMode ? "#1b1e25" : "#ffffff"
    readonly property color bgSunken:        darkMode ? "#101216" : "#e8eaee"
    readonly property color bgControl:       darkMode ? "#1affffff" : "#0e000000"
    readonly property color bgControlHover:  darkMode ? "#28ffffff" : "#18000000"
    readonly property color bgControlActive: darkMode ? "#ffffff"   : "#ffffff"
    readonly property color fieldBg:         darkMode ? "#101216" : "#f1f3f6"

    // Borders
    readonly property color borderSubtle:    darkMode ? "#1affffff" : "#14000000"
    readonly property color borderStrong:    darkMode ? "#30ffffff" : "#24000000"
    readonly property color borderFocus:     accent

    // Ink / Typography
    readonly property color ink1: darkMode ? "#f3f5f8" : "#14161b"
    readonly property color ink2: darkMode ? "#a4acb9" : "#4e5563"
    readonly property color ink3: darkMode ? "#717988" : "#78808f"
    readonly property color ink4: darkMode ? "#4c5360" : "#9ca3b0"

    // Player Theater Palette (100% Immune to Light Mode)
    readonly property color theaterBg:          "#07080a"
    readonly property color theaterPill:        "#e0181b22"
    readonly property color theaterPillBorder:  "#2effffff"
    readonly property color theaterInk1:        "#f5f7fa"
    readonly property color theaterInk2:        "#b4bac6"
    readonly property color theaterGlassTint:   "#a8101319"
    readonly property color theaterGlassSolid:  "#f413161d"
    readonly property color theaterGlassBorder: "#30ffffff"

    // Spec Badge & Status Colors
    readonly property color badge4k:    "#3b82f6"
    readonly property color badgeHdr:   "#f59e0b"
    readonly property color badgeDv:    "#a855f7"
    readonly property color badgeAtmos: "#10b981"
    readonly property color badgeOk:    "#22c55e"
    readonly property color badgeWarn:  "#ef4444"

    // Radii & Motion
    readonly property int radiusCanvas:  14
    readonly property int radiusCard:    12
    readonly property int radiusNav:     10
    readonly property int radiusControl: 9
    readonly property int radiusPill:    999

    readonly property int durPress:  reducedMotion ? 0 : 95
    readonly property int durFast:   reducedMotion ? 0 : 120
    readonly property int durBase:   reducedMotion ? 0 : 190
    readonly property int durDrawer: reducedMotion ? 0 : 210
    readonly property int durSlow:   reducedMotion ? 0 : 280

    // Dynamically resolved modern sans-serif & monospace fonts (ZERO NSimSun fallback!)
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
