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

    // Dynamic Oklab/Oklch tonal palette seed (updated alongside ambientSpillColor)
    property color tonalSeedColor: darkMode ? "#263348" : "#d8cfc0"
    property bool _usingDefaultAmbient: true

    function resetAmbientToDefault() {
        _usingDefaultAmbient = true
        const fallback = darkMode ? "#263348" : "#d8cfc0"
        ambientSpillColor = fallback
        tonalSeedColor = fallback
    }

    function setAmbientFromHex(hex) {
        const normalized = (hex !== undefined && hex !== null) ? String(hex).trim() : ""
        if (/^#[0-9a-fA-F]{6}$/.test(normalized)) {
            _usingDefaultAmbient = false
            ambientSpillColor = normalized
            tonalSeedColor = normalized
        }
    }

    function setAmbientOrDefault(hex) {
        const normalized = (hex !== undefined && hex !== null) ? String(hex).trim() : ""
        if (/^#[0-9a-fA-F]{6}$/.test(normalized)) {
            setAmbientFromHex(normalized)
        } else {
            resetAmbientToDefault()
        }
    }

    onDarkModeChanged: {
        if (_usingDefaultAmbient) {
            const fallback = darkMode ? "#263348" : "#d8cfc0"
            ambientSpillColor = fallback
            tonalSeedColor = fallback
        }
    }

    // Pure-QML sRGB <-> linear sRGB <-> Oklab / Oklch perceptual color helpers
    function linearToSrgb(v) {
        const c = Math.max(0.0, Math.min(1.0, v))
        return c <= 0.0031308 ? (12.92 * c) : (1.055 * Math.pow(c, 1.0 / 2.4) - 0.055)
    }

    function colorToOklch(colorValue) {
        const c = Qt.color(colorValue)
        const r = srgbToLinear(c.r)
        const g = srgbToLinear(c.g)
        const b = srgbToLinear(c.b)
        const l = Math.cbrt(Math.max(0.0, 0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b))
        const m = Math.cbrt(Math.max(0.0, 0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b))
        const s = Math.cbrt(Math.max(0.0, 0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b))
        const L = 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s
        const a = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s
        const bb = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s
        const C = Math.sqrt(a * a + bb * bb)
        let h = 0.0
        if (C >= 1e-6) {
            h = Math.atan2(bb, a) * 180.0 / Math.PI
            if (h < 0.0) h += 360.0
        }
        return { L: L, C: C, h: h }
    }

    function oklabToLinearSrgb(L, a, b) {
        const l_ = L + 0.3963377774 * a + 0.2158037573 * b
        const m_ = L - 0.1055613458 * a - 0.0638541728 * b
        const s_ = L - 0.0894841775 * a - 1.2914855480 * b
        const l = l_ * l_ * l_
        const m = m_ * m_ * m_
        const s = s_ * s_ * s_
        return {
            r:  4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
            g: -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
            b: -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s
        }
    }

    // Constant-hue Oklch -> sRGB gamut mapping (preserves perceptual lightness & hue)
    function oklchToColor(L, C, hDeg) {
        const clampedL = Math.max(0.0, Math.min(1.0, L))
        const targetC = Math.max(0.0, C)
        const rad = hDeg * Math.PI / 180.0
        const ca = Math.cos(rad)
        const sa = Math.sin(rad)
        let lin = oklabToLinearSrgb(clampedL, targetC * ca, targetC * sa)
        const inGamut = function(rgb) {
            return rgb.r >= -1e-6 && rgb.r <= 1.000001
                && rgb.g >= -1e-6 && rgb.g <= 1.000001
                && rgb.b >= -1e-6 && rgb.b <= 1.000001
        }
        if (!inGamut(lin)) {
            let lo = 0.0
            let hi = targetC
            for (let i = 0; i < 12; ++i) {
                const mid = 0.5 * (lo + hi)
                const probe = oklabToLinearSrgb(clampedL, mid * ca, mid * sa)
                if (inGamut(probe)) lo = mid
                else hi = mid
            }
            lin = oklabToLinearSrgb(clampedL, lo * ca, lo * sa)
        }
        return Qt.rgba(linearToSrgb(lin.r), linearToSrgb(lin.g), linearToSrgb(lin.b), 1.0)
    }

    // Neutral tonal ramp helper: strictly clamps Oklab chroma <= 0.025 so vibrant posters tint subtly
    function deriveNeutralTone(L, targetC, seedObj) {
        const c = Math.min(0.025, Math.min(targetC, seedObj.C * 0.14))
        return oklchToColor(L, c, seedObj.h)
    }

    // Chromatic accent tonal ramp helper (primary / secondary / tertiary)
    function deriveAccentTone(L, targetC, seedObj, hueOffsetDeg) {
        const c = seedObj.C >= 0.015 ? Math.min(targetC, seedObj.C * 0.85) : 0.0
        const h = (seedObj.h + (hueOffsetDeg || 0.0) + 360.0) % 360.0
        return oklchToColor(L, c, h)
    }

    readonly property var seedOklch: colorToOklch(tonalSeedColor)

    // Perceptual Oklab hue angle (0..360) for Darkroom Light Table rainbow spectrum ordering
    function hexToSpectrumKey(hex) {
        if (!hex || !/^#[0-9a-fA-F]{6}$/.test(String(hex))) return 999.0
        const lab = colorToOklch(String(hex))
        // Group low-chroma monochrome films smoothly at the silver-halide end of the light table
        if (lab.C < 0.028) return 400.0 + (1.0 - lab.L) * 100.0
        // Rotate spectrum start so nocturnal cyan/blue transitions smoothly -> emerald -> amber -> vermilion -> magenta
        return (lab.h + 140.0) % 360.0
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
    // Light mode brandGold darkened to #785326 so both brandGold-on-surface and white uiAccentFg-on-brandGold >= 4.5:1
    readonly property color brandGold:      darkMode ? "#c5a16b" : "#785326"
    readonly property color uiAccent:       brandGold
    readonly property color uiAccentFg:     darkMode ? "#15110a" : "#ffffff"
    readonly property color uiAccentSoft:   Qt.rgba(brandGold.r, brandGold.g, brandGold.b, darkMode ? 0.17 : 0.12)
    readonly property color dangerSoft:     darkMode ? "#d46a60" : "#b53a32"
    readonly property color emeraldDot:     darkMode ? "#34d399" : "#047857"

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

    // Material 3 Expressive Dynamic Tonal Palette (25 roles, pure-QML Oklab/Oklch)
    // Neutral container chroma is strictly clamped to C <= 0.025 in deriveNeutralTone().
    // Note: In Qt 6 QML, declaring both `<prop>` and `on<Prop>: <expr>` on the same object causes
    // the compiler to misinterpret `on<Prop>:` as a signal/interceptor binding (leaving the color
    // #000000 or crashing QQmlData::deferData with Behavior). Exposing the `on*` roles as
    // `readonly property alias` to animated properties on `tonalOn` avoids the collision cleanly
    // while animating all 25 roles with identical `ColorAnimation` + `reducedMotion` behavior.
    readonly property QtObject _tonalOn: QtObject {
        id: tonalOn
        property color fgSurface:            theme.darkMode ? theme.deriveNeutralTone(0.950, 0.006, theme.seedOklch) : theme.deriveNeutralTone(0.180, 0.008, theme.seedOklch)
        property color fgSurfaceVariant:     theme.darkMode ? theme.deriveNeutralTone(0.780, 0.014, theme.seedOklch) : theme.deriveNeutralTone(0.380, 0.016, theme.seedOklch)
        property color fgPrimary:            theme.darkMode ? theme.deriveAccentTone(0.200, 0.045, theme.seedOklch, 0.0)  : theme.deriveAccentTone(0.985, 0.010, theme.seedOklch, 0.0)
        property color fgPrimaryContainer:   theme.darkMode ? theme.deriveAccentTone(0.920, 0.030, theme.seedOklch, 0.0)  : theme.deriveAccentTone(0.220, 0.055, theme.seedOklch, 0.0)
        property color fgSecondary:          theme.darkMode ? theme.deriveAccentTone(0.210, 0.025, theme.seedOklch, 0.0)  : theme.deriveAccentTone(0.985, 0.008, theme.seedOklch, 0.0)
        property color fgSecondaryContainer: theme.darkMode ? theme.deriveAccentTone(0.900, 0.020, theme.seedOklch, 0.0)  : theme.deriveAccentTone(0.230, 0.030, theme.seedOklch, 0.0)
        property color fgTertiary:           theme.darkMode ? theme.deriveAccentTone(0.200, 0.035, theme.seedOklch, 60.0) : theme.deriveAccentTone(0.985, 0.010, theme.seedOklch, 60.0)
        property color fgTertiaryContainer:  theme.darkMode ? theme.deriveAccentTone(0.920, 0.025, theme.seedOklch, 60.0) : theme.deriveAccentTone(0.220, 0.045, theme.seedOklch, 60.0)

        Behavior on fgSurface            { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
        Behavior on fgSurfaceVariant     { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
        Behavior on fgPrimary            { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
        Behavior on fgPrimaryContainer   { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
        Behavior on fgSecondary          { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
        Behavior on fgSecondaryContainer { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
        Behavior on fgTertiary           { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
        Behavior on fgTertiaryContainer  { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    }

    property color surface:                 darkMode ? deriveNeutralTone(0.145, 0.010, seedOklch) : deriveNeutralTone(0.962, 0.010, seedOklch)
    property color surfaceDim:              darkMode ? deriveNeutralTone(0.130, 0.010, seedOklch) : deriveNeutralTone(0.915, 0.014, seedOklch)
    property color surfaceBright:           darkMode ? deriveNeutralTone(0.270, 0.014, seedOklch) : deriveNeutralTone(0.992, 0.006, seedOklch)
    property color surfaceContainerLowest:  darkMode ? deriveNeutralTone(0.115, 0.008, seedOklch) : deriveNeutralTone(0.996, 0.004, seedOklch)
    property color surfaceContainerLow:     darkMode ? deriveNeutralTone(0.165, 0.012, seedOklch) : deriveNeutralTone(0.950, 0.012, seedOklch)
    property color surfaceContainer:        darkMode ? deriveNeutralTone(0.185, 0.014, seedOklch) : deriveNeutralTone(0.938, 0.014, seedOklch)
    property color surfaceContainerHigh:    darkMode ? deriveNeutralTone(0.210, 0.016, seedOklch) : deriveNeutralTone(0.926, 0.016, seedOklch)
    property color surfaceContainerHighest: darkMode ? deriveNeutralTone(0.240, 0.018, seedOklch) : deriveNeutralTone(0.912, 0.018, seedOklch)
    readonly property alias onSurface:               tonalOn.fgSurface
    readonly property alias onSurfaceVariant:        tonalOn.fgSurfaceVariant

    property color primary:                 darkMode ? deriveAccentTone(0.780, 0.120, seedOklch, 0.0)  : deriveAccentTone(0.450, 0.130, seedOklch, 0.0)
    property color primaryContainer:        darkMode ? deriveAccentTone(0.320, 0.095, seedOklch, 0.0)  : deriveAccentTone(0.890, 0.055, seedOklch, 0.0)
    readonly property alias onPrimary:               tonalOn.fgPrimary
    readonly property alias onPrimaryContainer:      tonalOn.fgPrimaryContainer

    property color secondary:               darkMode ? deriveAccentTone(0.760, 0.055, seedOklch, 0.0)  : deriveAccentTone(0.460, 0.055, seedOklch, 0.0)
    property color secondaryContainer:      darkMode ? deriveAccentTone(0.310, 0.045, seedOklch, 0.0)  : deriveAccentTone(0.895, 0.032, seedOklch, 0.0)
    readonly property alias onSecondary:             tonalOn.fgSecondary
    readonly property alias onSecondaryContainer:    tonalOn.fgSecondaryContainer

    property color tertiary:                darkMode ? deriveAccentTone(0.780, 0.095, seedOklch, 60.0) : deriveAccentTone(0.450, 0.105, seedOklch, 60.0)
    property color tertiaryContainer:       darkMode ? deriveAccentTone(0.320, 0.075, seedOklch, 60.0) : deriveAccentTone(0.895, 0.048, seedOklch, 60.0)
    readonly property alias onTertiary:              tonalOn.fgTertiary
    readonly property alias onTertiaryContainer:     tonalOn.fgTertiaryContainer

    property color outline:                 darkMode ? deriveNeutralTone(0.580, 0.016, seedOklch) : deriveNeutralTone(0.500, 0.016, seedOklch)
    property color outlineVariant:          darkMode ? deriveNeutralTone(0.320, 0.014, seedOklch) : deriveNeutralTone(0.800, 0.014, seedOklch)
    property color inverseSurface:          darkMode ? deriveNeutralTone(0.930, 0.008, seedOklch) : deriveNeutralTone(0.220, 0.010, seedOklch)

    Behavior on surface                 { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on surfaceDim              { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on surfaceBright           { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on surfaceContainerLowest  { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on surfaceContainerLow     { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on surfaceContainer        { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on surfaceContainerHigh    { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on surfaceContainerHighest { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on primary                 { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on primaryContainer        { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on secondary               { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on secondaryContainer      { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on tertiary                { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on tertiaryContainer       { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on outline                 { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on outlineVariant          { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on inverseSurface          { enabled: !theme.reducedMotion; ColorAnimation { duration: theme.durSlow; easing.type: Easing.OutCubic } }

    // Legacy Shell Surfaces mapped onto dynamic M3 tonal roles (100% backward compatible)
    readonly property color bgWindow:        surface
    readonly property color bgSidebar:       surfaceContainerLow
    readonly property color bgCanvas:        surface
    readonly property color bgRaised:        darkMode ? surfaceContainerHigh : surfaceContainerLowest
    readonly property color bgSunken:        darkMode ? surfaceContainerLowest : surfaceContainerHigh
    readonly property color bgControl:       darkMode ? "#18ffffff" : "#0c141412"
    readonly property color bgControlHover:  darkMode ? "#24ffffff" : "#16141412"
    readonly property color bgControlActive: darkMode ? "#ffffff"   : "#ffffff"
    readonly property color fieldBg:         surfaceContainer

    // Quiet hairline borders & directional optical surface rims mapped onto tonal outline roles
    readonly property color borderSubtle:        Qt.rgba(outlineVariant.r, outlineVariant.g, outlineVariant.b, darkMode ? 0.42 : 0.48)
    readonly property color borderStrong:        Qt.rgba(outline.r, outline.g, outline.b, darkMode ? 0.46 : 0.42)
    readonly property color borderFocus:         uiAccent
    readonly property color cardRim:             Qt.rgba(outlineVariant.r, outlineVariant.g, outlineVariant.b, darkMode ? 0.36 : 0.52)
    readonly property color cardTopHighlight:    darkMode ? "#1affffff" : "#ccffffff"
    readonly property color specularRimTop:      darkMode ? "#30ffffff" : "#ccffffff"
    readonly property color recessedShadowBot:   darkMode ? "#66000000" : "#18141210"
    readonly property color contactShadow:       darkMode ? "#78000000" : "#1a181612"
    readonly property color letterpressDivider:  darkMode ? "#12ffffff" : "#1c181612"
    readonly property color letterpressHighlight:darkMode ? "#08ffffff" : "#bbffffff"

    // Disciplined ink ramp — WCAG 2.2 AA (>= 4.5:1) across all dark & light tonal surfaces
    readonly property color ink1: darkMode ? "#f3f2ef" : "#161513"
    readonly property color ink2: darkMode ? "#bcbec6" : "#45423d"
    readonly property color ink3: darkMode ? "#9aa0ae" : "#56534c"
    readonly property color ink4: darkMode ? "#8c92a1" : "#605c55"

    // Player Theater Palette (100% Immune to Light Mode)
    readonly property color theaterBg:          "#050608"
    readonly property color theaterPill:        "#e80d0f14"
    readonly property color theaterPillBorder:  "#26ffffff"
    readonly property color theaterInk1:        "#f5f6f8"
    readonly property color theaterInk2:        "#a9afb9"
    readonly property color theaterGlassTint:   "#eb0d0f14"
    readonly property color theaterGlassSolid:  "#ff090a0d"
    readonly property color theaterGlassBorder: "#28ffffff"

    // Semantic / Technical Spec Accents — WCAG 2.2 AA (>= 4.5:1 on surfaces and with paired onBadge* foregrounds)
    readonly property color badge4k:      darkMode ? "#60a5fa" : "#1d4ed8"
    readonly property color badgeHdr:     darkMode ? "#e8ad38" : "#8a5800"
    readonly property color badgeDv:      darkMode ? "#c084fc" : "#6d28d9"
    readonly property color badgeAtmos:   darkMode ? "#34d399" : "#046c4e"
    readonly property color badgeOk:      darkMode ? "#4ade80" : "#156b34"
    readonly property color badgeWarn:    darkMode ? "#f87171" : "#b91c1c"
    readonly property QtObject _badgeOn: QtObject {
        id: badgeOn
        readonly property color fg4k:    theme.darkMode ? "#090a0c" : "#ffffff"
        readonly property color fgHdr:   theme.darkMode ? "#090a0c" : "#ffffff"
        readonly property color fgDv:    theme.darkMode ? "#090a0c" : "#ffffff"
        readonly property color fgAtmos: theme.darkMode ? "#090a0c" : "#ffffff"
        readonly property color fgOk:    theme.darkMode ? "#090a0c" : "#ffffff"
        readonly property color fgWarn:  theme.darkMode ? "#090a0c" : "#ffffff"
    }
    readonly property alias onBadge4k:    badgeOn.fg4k
    readonly property alias onBadgeHdr:   badgeOn.fgHdr
    readonly property alias onBadgeDv:    badgeOn.fgDv
    readonly property alias onBadgeAtmos: badgeOn.fgAtmos
    readonly property alias onBadgeOk:    badgeOn.fgOk
    readonly property alias onBadgeWarn:  badgeOn.fgWarn

    // Crisp editorial & expressive Bento corner geometry tokens
    readonly property int radiusCanvas:     0
    readonly property int radiusCard:       8
    readonly property int radiusNav:        8
    readonly property int radiusControl:    8
    readonly property int radiusControlLg:  14
    readonly property int radiusTile:       22
    readonly property int radiusBentoTile:  22
    readonly property int radiusBentoSheet: 22
    readonly property int radiusSheet:      24
    readonly property int radiusPill:       999
    readonly property int radiusCapsule:    999

    // Legacy motion duration tokens (100% backward compatible, resolve to 0 under reducedMotion)
    readonly property int durPress:   reducedMotion ? 0 : 115
    readonly property int durRelease: reducedMotion ? 0 : 75
    readonly property int durFast:    reducedMotion ? 0 : 120
    readonly property int durBase:    reducedMotion ? 0 : 190
    readonly property int durSlow:    reducedMotion ? 0 : 280

    // Standardized motion tokens: UI feedback (120-240ms), drawers/routes (240-380ms), Bento stagger (30-60ms)
    readonly property int durFeedbackFast: reducedMotion ? 0 : 140
    readonly property int durFeedback:     reducedMotion ? 0 : 180
    readonly property int durFeedbackSlow: reducedMotion ? 0 : 220
    readonly property int durDrawerExit:   reducedMotion ? 0 : 240
    readonly property int durDrawerEnter:  reducedMotion ? 0 : 280
    readonly property int durRoute:        reducedMotion ? 0 : 320
    readonly property int durSheet:        reducedMotion ? 0 : 360
    readonly property int durStaggerStep:  reducedMotion ? 0 : 40
    readonly property int durStaggerCap:   reducedMotion ? 0 : 240

    // Standardized easing curves
    readonly property int easeOut:           Easing.OutCubic
    readonly property int easeOutEmphasized: Easing.OutQuint
    readonly property int easeInOut:         Easing.InOutCubic

    // Restrained spring parameters (<= 1.08 bounce) reserved for expressive pills & toggles
    readonly property real springStiffness: 4.8
    readonly property real springDamping:   0.52
    readonly property real springEpsilon:   0.25
    readonly property real springBounceMax: 1.06

    // Standardized GPU-composited Bento scale tokens (never animate scale(0))
    readonly property real bentoEnterScale: 0.96
    readonly property real bentoHoverScale: 1.02
    readonly property real bentoPressScale: 0.97

    function staggerDelay(index) {
        if (reducedMotion || index <= 0) return 0
        return Math.min(durStaggerCap, index * durStaggerStep)
    }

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
