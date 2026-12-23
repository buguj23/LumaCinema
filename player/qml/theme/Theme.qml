pragma Singleton
import QtQuick

QtObject {
    id: theme

    property bool darkMode: true
    property string accentName: "graphite"
    property string customAccentHex: "#3b82f6"
    property bool blurDisabled: false
    property bool reducedMotion: false

    readonly property var accentSwatches: [
        { id: "graphite", label: "石墨",   hex: "#1d1f24", darkHex: "#eeeff2" },
        { id: "slate",    label: "岩灰",   hex: "#526071", darkHex: "#7e8ea3" },
        { id: "sky",      label: "晴空",   hex: "#0284c7", darkHex: "#38bdf8" },
        { id: "cobalt",   label: "钴蓝",   hex: "#2563eb", darkHex: "#3b82f6" },
        { id: "indigo",   label: "靛蓝",   hex: "#4f46e5", darkHex: "#6366f1" },
        { id: "violet",   label: "紫罗兰", hex: "#7c3aed", darkHex: "#8b5cf6" },
        { id: "rose",     label: "玫红",   hex: "#db2777", darkHex: "#ec4899" },
        { id: "crimson",  label: "绯红",   hex: "#dc2626", darkHex: "#ef4444" },
        { id: "ember",    label: "炽橙",   hex: "#ea580c", darkHex: "#f97316" },
        { id: "amber",    label: "琥珀",   hex: "#ca8a04", darkHex: "#eab308" },
        { id: "jade",     label: "翡翠",   hex: "#16a34a", darkHex: "#22c55e" },
        { id: "teal",     label: "松绿",   hex: "#0d9488", darkHex: "#14b8a6" }
    ]

    function currentSwatch() {
        for (var i = 0; i < accentSwatches.length; ++i) {
            if (accentSwatches[i].id === accentName) return accentSwatches[i]
        }
        return accentSwatches[0]
    }

    readonly property string activeAccentHex: {
        if (accentName === "custom") return customAccentHex
        var s = currentSwatch()
        return darkMode ? s.darkHex : s.hex
    }

    readonly property color accent: activeAccentHex

    // WCAG relative luminance check: automatically selects dark ink on light accents (e.g. #facc15, #ffffff)!
    readonly property color accentFg: {
        var c = accent
        var luma = 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b
        return luma > 0.58 ? "#111214" : "#ffffff"
    }

    readonly property color accentSoft: Qt.rgba(accent.r, accent.g, accent.b, darkMode ? 0.18 : 0.11)
    readonly property string accentLabel: accentName === "custom" ? "自定义" : currentSwatch().label

    // Exact MyPlayerGO tokens.css surface hierarchy
    readonly property color bgWindow: darkMode ? "#111214" : "#ececee"
    readonly property color bgCanvas: darkMode ? "#18191c" : "#f8f8f9"
    readonly property color bgRaised: darkMode ? "#202226" : "#ffffff"
    readonly property color bgSunken: darkMode ? "#141517" : "#f0f0f2"
    readonly property color bgCard: bgRaised

    readonly property color bgControl: darkMode ? "#14ffffff" : "#0e17191f"
    readonly property color bgControlHover: darkMode ? "#1fffffff" : "#1717191f"
    readonly property color fieldBg: darkMode ? "#10ffffff" : "#f3f3f5"

    // Dedicated ALWAYS-DARK theater surfaces (100% immune to Light Mode)
    readonly property color theaterBg: "#0a0b0d"
    readonly property color theaterPill: "#1c1e24"
    readonly property color theaterPillHover: "#2a2d36"
    readonly property color theaterPillBorder: "#24ffffff"
    readonly property color theaterInk1: "#f3f5f8"
    readonly property color theaterInk2: "#c2c8d4"
    readonly property color theaterInk3: "#8991a0"
    readonly property color theaterGlassTint: "#9c12141a"
    readonly property color theaterGlassSolid: "#f014161c"
    readonly property color theaterGlassBorder: "#34ffffff"

    // Shell ink
    readonly property color ink1: darkMode ? "#eeeff2" : "#16181d"
    readonly property color ink2: darkMode ? "#a3a8b3" : "#555b67"
    readonly property color ink3: darkMode ? "#6f7581" : "#8a909b"
    readonly property color ink4: darkMode ? "#4b505a" : "#b4b8c0"

    readonly property color borderSubtle: darkMode ? "#15ffffff" : "#1717191f"
    readonly property color borderStrong: darkMode ? "#26ffffff" : "#2617191f"

    // Semantic status
    readonly property color badgeHdr: "#f59e0b"
    readonly property color badgeDv: "#9333ea"
    readonly property color badgeOk: darkMode ? "#4ade80" : "#16a34a"
    readonly property color badgeWarn: darkMode ? "#f87171" : "#dc2626"

    // Geometry
    readonly property int radiusWindow: 14
    readonly property int radiusCanvas: 14
    readonly property int radiusCard: 12
    readonly property int radiusField: 10
    readonly property int radiusNav: 10
    readonly property int radiusControl: 8
    readonly property int radiusPill: 999

    // Type scale
    readonly property int textXs: 12
    readonly property int textSm: 13
    readonly property int textBase: 14
    readonly property int textLg: 20
    readonly property int textXl: 28

    // Motion
    readonly property int durFast: reducedMotion ? 1 : 120
    readonly property int durBase: reducedMotion ? 1 : 200
    readonly property int durSlow: reducedMotion ? 1 : 300

    // Portable Linux-native font stacks (inherits QGuiApplication portable CJK sans chain)
    readonly property string fontSans: ""
    readonly property string fontMono: "monospace"

    function formatTime(sec) {
        if (!sec || sec < 0 || isNaN(sec)) return "00:00"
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
        return "-" + formatTime(Math.max(0, dur - (pos || 0)))
    }

    function formatSpeed(s) {
        var r = Math.round(s * 100) / 100
        return (Math.floor(r) === r ? r.toFixed(1) : String(r)) + "×"
    }

    function formatBytes(bytes) {
        if (!bytes || bytes <= 0) return ""
        if (bytes >= 1073741824) return (bytes / 1073741824.0).toFixed(2) + " GB"
        if (bytes >= 1048576) return (bytes / 1048576.0).toFixed(0) + " MB"
        return Math.round(bytes / 1024.0) + " KB"
    }
}
