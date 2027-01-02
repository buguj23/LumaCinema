import QtQuick
import QtTest
import LumaCinema

Item {
    id: testRoot
    width: 420
    height: 320

    Item { id: host; anchors.fill: parent; visible: true }

    TestCase {
        id: tc
        name: "LumaComponents"
        when: windowShown

        Component {
            id: glassComp
            GlassIsland {
                width: 180
                height: 110
            }
        }
        Component {
            id: iconComp
            VectorIcon {
                name: "home"
                size: 18
            }
        }
        Component {
            id: backdropComp
            Rectangle {
                width: 200
                height: 200
                color: "#ff336699"
            }
        }

        function test_theme_defaults() {
            compare(Theme.blurDisabled, false)
            compare(Theme.theaterGlassTint, "#eb0d0f14")
            compare(Theme.theaterGlassSolid, "#090a0d")
            compare(Theme.fontSans, "Noto Sans CJK SC")
            compare(Theme.fontMono, "DejaVu Sans Mono")
            compare(Theme.hexToSpectrumKey("#808080") >= 400.0, true)
        }

        function test_theme_accent_contrast_uses_linearized_wcag() {
            const oldName = Theme.accentName
            const oldCustom = Theme.customAccentHex
            Theme.accentName = "custom"
            Theme.customAccentHex = "#3b82f6"
            compare(Theme.contrastRatio("#ffffff", "#3b82f6") < 4.5, true)
            compare(Theme.contrastRatio("#090a0c", "#3b82f6") > 4.5, true)
            compare(Theme.accentFg, "#090a0c")
            Theme.customAccentHex = "#888888"
            compare(Theme.contrastRatio("#ffffff", "#888888") < 4.5, true)
            compare(Theme.accentFg, "#090a0c")
            Theme.customAccentHex = "#18191c"
            compare(Theme.accentFg, "#ffffff")
            Theme.customAccentHex = "#f0eee9"
            compare(Theme.accentFg, "#090a0c")
            Theme.accentName = oldName
            Theme.customAccentHex = oldCustom
        }


        function test_bento_geometry_tokens_and_legacy_compatibility() {
            compare(Theme.radiusCanvas, 0)
            compare(Theme.radiusCard, 8)
            compare(Theme.radiusNav, 8)
            compare(Theme.radiusControl, 8)
            compare(Theme.radiusControlLg, 14)
            compare(Theme.radiusTile, 22)
            compare(Theme.radiusSheet, 24)
            compare(Theme.radiusPill, 999)

            // Theater palette tokens remain 100% immune to light mode
            const oldDark = Theme.darkMode
            Theme.darkMode = false
            compare(Theme.theaterBg, "#050608")
            compare(Theme.theaterGlassTint, "#eb0d0f14")
            compare(Theme.theaterGlassSolid, "#090a0d")
            Theme.darkMode = oldDark
        }

        function test_oklab_tonal_palette_derivation_and_reduced_motion() {
            const oldDark = Theme.darkMode
            const oldReduced = Theme.reducedMotion
            const oldAmbient = String(Theme.ambientSpillColor)
            const oldSeed = String(Theme.tonalSeedColor)

            // Snap immediately when reducedMotion is true
            Theme.reducedMotion = true
            const seeds = ["#ffffff", "#000000", "#ff0000", "#00ff88", "#3b82f6"]
            const modes = [true, false]

            for (let m = 0; m < modes.length; ++m) {
                Theme.darkMode = modes[m]
                for (let s = 0; s < seeds.length; ++s) {
                    const hex = seeds[s]
                    Theme.setAmbientFromHex(hex)
                    compare(Theme.ambientSpillColor, Qt.color(hex))
                    compare(Theme.tonalSeedColor, Qt.color(hex))

                    // Verify all 25 M3 Expressive tonal roles are valid opaque colors
                    const roles = [
                        Theme.surface, Theme.surfaceDim, Theme.surfaceBright,
                        Theme.surfaceContainerLowest, Theme.surfaceContainerLow,
                        Theme.surfaceContainer, Theme.surfaceContainerHigh,
                        Theme.surfaceContainerHighest, Theme.onSurface, Theme.onSurfaceVariant,
                        Theme.primary, Theme.onPrimary, Theme.primaryContainer, Theme.onPrimaryContainer,
                        Theme.secondary, Theme.onSecondary, Theme.secondaryContainer, Theme.onSecondaryContainer,
                        Theme.tertiary, Theme.onTertiary, Theme.tertiaryContainer, Theme.onTertiaryContainer,
                        Theme.outline, Theme.outlineVariant, Theme.inverseSurface
                    ]
                    compare(roles.length, 25)
                    for (let r = 0; r < roles.length; ++r) {
                        verify(roles[r].a >= 0.99, "Role " + r + " should be opaque for seed " + hex)
                    }

                    // Neutral container chroma must be strictly clamped <= 0.025 in Oklab
                    const neutralSurfaces = [
                        Theme.surface, Theme.surfaceDim, Theme.surfaceBright,
                        Theme.surfaceContainerLowest, Theme.surfaceContainerLow,
                        Theme.surfaceContainer, Theme.surfaceContainerHigh,
                        Theme.surfaceContainerHighest
                    ]
                    for (let n = 0; n < neutralSurfaces.length; ++n) {
                        const oklch = Theme.colorToOklch(neutralSurfaces[n])
                        verify(oklch.C <= 0.0255, "Neutral surface chroma exceeded 0.025: " + oklch.C + " for seed " + hex)
                    }

                    // Legacy surface aliases stay synchronized with tonal roles
                    compare(Theme.bgWindow, Theme.surface)
                    compare(Theme.bgCanvas, Theme.surface)
                    compare(Theme.bgSidebar, Theme.surfaceContainerLow)
                    compare(Theme.fieldBg, Theme.surfaceContainer)
                }

                // Distinct vibrant seeds must produce distinct derived primary tones
                Theme.setAmbientFromHex("#ff0000")
                const redPrimary = String(Theme.primary)
                Theme.setAmbientFromHex("#3b82f6")
                const bluePrimary = String(Theme.primary)
                verify(redPrimary !== bluePrimary, "Primary role should adapt to poster seed")
            }

            // Verify smooth ColorAnimation triggers when reducedMotion is false
            Theme.darkMode = true
            Theme.reducedMotion = true
            Theme.setAmbientFromHex("#ff0000")
            const startPrimary = String(Theme.primary)
            Theme.reducedMotion = false
            Theme.setAmbientFromHex("#3b82f6")
            // Immediately after seed change with animation enabled, primary has not snapped yet
            compare(String(Theme.primary), startPrimary, "Animated tonal role should not snap immediately when reducedMotion is false")
            tryVerify(function() { return String(Theme.primary) !== startPrimary }, Theme.durSlow + 400)

            // Restore state cleanly
            Theme.reducedMotion = true
            Theme.darkMode = oldDark
            Theme.ambientSpillColor = Qt.color(oldAmbient)
            Theme.tonalSeedColor = Qt.color(oldSeed)
            Theme.reducedMotion = oldReduced
        }

        function test_ambient_default_reset_and_fallback() {
            const oldDark = Theme.darkMode
            const oldReduced = Theme.reducedMotion
            const oldAmbient = String(Theme.ambientSpillColor)
            const oldSeed = String(Theme.tonalSeedColor)

            Theme.reducedMotion = true
            Theme.darkMode = true
            Theme.setAmbientOrDefault("#3b82f6")
            compare(Theme.tonalSeedColor, Qt.color("#3b82f6"))
            compare(Theme.ambientSpillColor, Qt.color("#3b82f6"))

            // Invalid / missing hex resets safely to dark default (#263348)
            Theme.setAmbientOrDefault("")
            compare(Theme.tonalSeedColor, Qt.color("#263348"))
            compare(Theme.ambientSpillColor, Qt.color("#263348"))

            Theme.setAmbientOrDefault("#fff")
            compare(Theme.tonalSeedColor, Qt.color("#263348"))

            // Switching to light mode while on default updates default seed to #d8cfc0
            Theme.darkMode = false
            compare(Theme.tonalSeedColor, Qt.color("#d8cfc0"))
            compare(Theme.ambientSpillColor, Qt.color("#d8cfc0"))

            Theme.setAmbientOrDefault("#c2410c")
            compare(Theme.tonalSeedColor, Qt.color("#c2410c"))

            Theme.setAmbientOrDefault(null)
            compare(Theme.tonalSeedColor, Qt.color("#d8cfc0"))
            compare(Theme.ambientSpillColor, Qt.color("#d8cfc0"))

            Theme.darkMode = oldDark
            Theme.ambientSpillColor = Qt.color(oldAmbient)
            Theme.tonalSeedColor = Qt.color(oldSeed)
            Theme.reducedMotion = oldReduced
        }

        function test_wcag_aa_contrast_across_modes_and_seeds() {
            const oldDark = Theme.darkMode
            const oldReduced = Theme.reducedMotion
            const oldAmbient = String(Theme.ambientSpillColor)
            const oldSeed = String(Theme.tonalSeedColor)

            Theme.reducedMotion = true
            const seeds = ["#ffffff", "#000000", "#ff0000", "#00ff88", "#3b82f6"]
            const modes = [true, false]

            for (let m = 0; m < modes.length; ++m) {
                Theme.darkMode = modes[m]
                const modeLabel = Theme.darkMode ? "dark" : "light"
                for (let s = 0; s < seeds.length; ++s) {
                    const hex = seeds[s]
                    Theme.setAmbientFromHex(hex)

                    const surfaces = [
                        Theme.surface, Theme.surfaceDim, Theme.surfaceBright,
                        Theme.surfaceContainerLowest, Theme.surfaceContainerLow,
                        Theme.surfaceContainer, Theme.surfaceContainerHigh,
                        Theme.surfaceContainerHighest,
                        Theme.bgWindow, Theme.bgCanvas, Theme.bgSidebar,
                        Theme.bgRaised, Theme.bgSunken, Theme.fieldBg
                    ]

                    // Ink1..Ink4 >= 4.5:1 on all surfaces
                    const inks = [Theme.ink1, Theme.ink2, Theme.ink3, Theme.ink4]
                    for (let i = 0; i < inks.length; ++i) {
                        for (let j = 0; j < surfaces.length; ++j) {
                            const cr = Theme.contrastRatio(inks[i], surfaces[j])
                            verify(cr >= 4.5, modeLabel + " ink" + (i + 1) + " contrast " + cr + " < 4.5 for seed " + hex)
                        }
                    }

                    // brandGold on surfaces >= 4.5:1 and uiAccentFg on brandGold >= 4.5:1
                    for (let j = 0; j < surfaces.length; ++j) {
                        const crGold = Theme.contrastRatio(Theme.brandGold, surfaces[j])
                        verify(crGold >= 4.5, modeLabel + " brandGold contrast " + crGold + " < 4.5 for seed " + hex)
                    }
                    const crGoldFg = Theme.contrastRatio(Theme.uiAccentFg, Theme.brandGold)
                    verify(crGoldFg >= 4.5, modeLabel + " uiAccentFg/brandGold contrast " + crGoldFg + " < 4.5")

                    // emeraldDot on surfaces >= 3.0:1
                    for (let j = 0; j < surfaces.length; ++j) {
                        const crDot = Theme.contrastRatio(Theme.emeraldDot, surfaces[j])
                        verify(crDot >= 3.0, modeLabel + " emeraldDot contrast " + crDot + " < 3.0 for seed " + hex)
                    }

                    // Semantic badges >= 4.5:1 on all surfaces AND paired onBadge* >= 4.5:1
                    const badgePairs = [
                        { name: "4k",    bg: Theme.badge4k,    fg: Theme.onBadge4k },
                        { name: "Hdr",   bg: Theme.badgeHdr,   fg: Theme.onBadgeHdr },
                        { name: "Dv",    bg: Theme.badgeDv,    fg: Theme.onBadgeDv },
                        { name: "Atmos", bg: Theme.badgeAtmos, fg: Theme.onBadgeAtmos },
                        { name: "Ok",    bg: Theme.badgeOk,    fg: Theme.onBadgeOk },
                        { name: "Warn",  bg: Theme.badgeWarn,  fg: Theme.onBadgeWarn }
                    ]
                    for (let b = 0; b < badgePairs.length; ++b) {
                        const pairCr = Theme.contrastRatio(badgePairs[b].fg, badgePairs[b].bg)
                        verify(pairCr >= 4.5, modeLabel + " onBadge" + badgePairs[b].name + " contrast " + pairCr + " < 4.5")
                        for (let j = 0; j < surfaces.length; ++j) {
                            const surfCr = Theme.contrastRatio(badgePairs[b].bg, surfaces[j])
                            verify(surfCr >= 4.5, modeLabel + " badge" + badgePairs[b].name + " surface contrast " + surfCr + " < 4.5 for seed " + hex)
                        }
                    }

                    // M3 tonal pairs >= 4.5:1
                    verify(Theme.contrastRatio(Theme.onSurface, Theme.surface) >= 4.5)
                    verify(Theme.contrastRatio(Theme.onSurfaceVariant, Theme.surface) >= 4.5)
                    verify(Theme.contrastRatio(Theme.onPrimary, Theme.primary) >= 4.5)
                    verify(Theme.contrastRatio(Theme.onPrimaryContainer, Theme.primaryContainer) >= 4.5)
                    verify(Theme.contrastRatio(Theme.onSecondary, Theme.secondary) >= 4.5)
                    verify(Theme.contrastRatio(Theme.onSecondaryContainer, Theme.secondaryContainer) >= 4.5)
                    verify(Theme.contrastRatio(Theme.onTertiary, Theme.tertiary) >= 4.5)
                    verify(Theme.contrastRatio(Theme.onTertiaryContainer, Theme.tertiaryContainer) >= 4.5)
                }
            }

            Theme.darkMode = oldDark
            Theme.ambientSpillColor = Qt.color(oldAmbient)
            Theme.tonalSeedColor = Qt.color(oldSeed)
            Theme.reducedMotion = oldReduced
        }

        function test_glass_island_matte_defaults_and_no_live_backdrop() {
            const backdrop = createTemporaryObject(backdropComp, host)
            verify(backdrop !== null)
            const glass = createTemporaryObject(glassComp, host)
            verify(glass !== null)
            compare(glass.radius, 22)
            compare(glass.hasLiveBackdrop, false)
            compare(glass.borderColor, Theme.theaterGlassBorder)
            compare(glass.surfaceColor, Theme.theaterGlassTint)
            compare(glass.effectiveBorderColor, Theme.theaterGlassBorder)

            const surface = findChild(glass, "glassIslandSurface")
            verify(surface !== null)
            compare(surface.radius, 22)
            compare(surface.border.width, 1)
            compare(surface.color, Theme.theaterGlassTint)
            compare(surface.border.color, Theme.theaterGlassBorder)

            // Attaching a backdropItem or toggling visibility must never enable live blur
            glass.backdropItem = backdrop
            wait(20)
            compare(glass.hasLiveBackdrop, false)

            glass.visible = false
            compare(glass.hasLiveBackdrop, false)
            glass.visible = true
            compare(glass.hasLiveBackdrop, false)

            glass.backdropItem = null
            compare(glass.hasLiveBackdrop, false)
        }

        function test_glass_island_blur_disabled_switches_to_high_contrast_solid() {
            const glass = createTemporaryObject(glassComp, host)
            verify(glass !== null)
            const surface = findChild(glass, "glassIslandSurface")
            verify(surface !== null)
            const old = Theme.blurDisabled
            Theme.blurDisabled = false
            compare(glass.hasLiveBackdrop, false)
            compare(glass.surfaceColor, Theme.theaterGlassTint)
            compare(surface.color, Theme.theaterGlassTint)
            compare(surface.border.color, Theme.theaterGlassBorder)

            Theme.blurDisabled = true
            compare(glass.hasLiveBackdrop, false)
            compare(glass.surfaceColor, Theme.theaterGlassSolid)
            compare(surface.color, Theme.theaterGlassSolid)
            compare(surface.border.color, Qt.color("#3effffff"))

            Theme.blurDisabled = old
            compare(glass.hasLiveBackdrop, false)
            compare(glass.surfaceColor, old ? Theme.theaterGlassSolid : Theme.theaterGlassTint)
        }

        function test_glass_island_motion_active_false_keeps_surface_at_rest() {
            const oldReduced = Theme.reducedMotion
            Theme.reducedMotion = false

            const glass = createTemporaryObject(glassComp, host, {
                motionActive: false,
                radius: Theme.radiusControlLg
            })
            verify(glass !== null)
            compare(glass.motionActive, false)
            compare(glass.hasLiveBackdrop, false)
            compare(glass.radius, Theme.radiusControlLg)

            const surface = findChild(glass, "glassIslandSurface")
            verify(surface !== null)
            compare(surface.radius, Theme.radiusControlLg)

            const motionShell = findChild(glass, "glassIslandMotion")
            verify(motionShell !== null)
            compare(motionShell.active, true)
            compare(motionShell.opacity, 1.0)
            compare(motionShell.scale, 1.0)
            compare(motionShell.enterDuration, 0)
            compare(motionShell.exitDuration, 0)

            // Toggling visibility while motionActive is false must not trigger internal BentoMotion fade/scale
            glass.visible = false
            compare(motionShell.active, true)
            compare(motionShell.opacity, 1.0)
            compare(motionShell.scale, 1.0)
            glass.visible = true
            compare(motionShell.active, true)
            compare(motionShell.opacity, 1.0)
            compare(motionShell.scale, 1.0)

            Theme.reducedMotion = oldReduced
        }

        function test_vector_icon_svgtoqml_bank() {
            const icon = createTemporaryObject(iconComp, host)
            verify(icon !== null)
            compare(icon.name, "home")
            compare(icon.size, 18)
            compare(icon.width, 18)
            compare(icon.height, 18)
            compare(icon.vectorCount, 66)
            verify(icon.componentFor("home") !== null)
            verify(icon.componentFor("heart") !== null)
            wait(20)
            verify(icon.artReady)

            icon.size = 24
            compare(icon.width, 24)
            icon.name = "heart"
            icon.filled = true
            wait(20)
            verify(icon.artReady)
            icon.name = ""
            wait(0)
            compare(icon.artReady, false)
        }

        Component {
            id: keyboardHarnessComp
            Item {
                width: 320; height: 140
                property int parentSpaceCount: 0
                property int buttonClicks: 0
                property int toggleCount: 0
                property string segValue: "a"
                property alias btn: testBtn
                property alias sw: testSw
                property alias seg: testSeg

                Keys.onSpacePressed: parentSpaceCount++

                IconButton {
                    id: testBtn
                    x: 8; y: 8
                    label: "字幕"
                    onClicked: parent.buttonClicks++
                }
                ToggleSwitch {
                    id: testSw
                    x: 8; y: 50
                    onToggled: function(v) { checked = v; parent.toggleCount++ }
                }
                SegmentedControl {
                    id: testSeg
                    x: 8; y: 90
                    width: 240; height: 32
                    currentValue: parent.segValue
                    options: [
                        { value: "a", label: "全部" },
                        { value: "b", label: "未看完" },
                        { value: "c", label: "已看完" }
                    ]
                    onSelected: function(v) { parent.segValue = v }
                }
            }
        }

        function test_p1_08_keyboard_controls_consume_space_and_navigate() {
            const h = createTemporaryObject(keyboardHarnessComp, host)
            verify(h !== null)

            // IconButton exposes isInteractiveButton and consumes Space/Return without leaking to parent
            compare(h.btn.isInteractiveButton, true)
            h.btn.forceActiveFocus()
            verify(h.btn.activeFocus)
            keyClick(Qt.Key_Space)
            keyClick(Qt.Key_Return)
            compare(h.buttonClicks, 2)
            compare(h.parentSpaceCount, 0)

            // ToggleSwitch exposes isInteractiveControl and consumes Space without leaking to parent
            compare(h.sw.isInteractiveControl, true)
            h.sw.forceActiveFocus()
            verify(h.sw.activeFocus)
            keyClick(Qt.Key_Space)
            compare(h.sw.checked, true)
            compare(h.toggleCount, 1)
            compare(h.parentSpaceCount, 0)
        }

        Component {
            id: bentoMotionComp
            BentoMotion {
                width: 160
                height: 90
                animateOnMount: false
            }
        }

        function test_theme_motion_tokens_and_reduced_motion() {
            const oldReduced = Theme.reducedMotion
            Theme.reducedMotion = false

            // Legacy motion tokens remain intact
            compare(Theme.durPress, 115)
            compare(Theme.durRelease, 75)
            compare(Theme.durFast, 120)
            compare(Theme.durBase, 190)
            compare(Theme.durSlow, 280)

            // Standardized motion token ranges
            verify(Theme.durFeedbackFast >= 120 && Theme.durFeedbackFast <= 240)
            verify(Theme.durFeedback >= 120 && Theme.durFeedback <= 240)
            verify(Theme.durFeedbackSlow >= 120 && Theme.durFeedbackSlow <= 240)
            verify(Theme.durDrawerExit >= 240 && Theme.durDrawerExit <= 380)
            verify(Theme.durDrawerEnter >= 240 && Theme.durDrawerEnter <= 380)
            verify(Theme.durRoute >= 240 && Theme.durRoute <= 380)
            verify(Theme.durSheet >= 240 && Theme.durSheet <= 380)
            verify(Theme.durStaggerStep >= 30 && Theme.durStaggerStep <= 60)
            verify(Theme.durStaggerCap >= Theme.durStaggerStep)

            // Easing and restrained spring bounds (bounce <= 1.08, enterScale in [0.94, 0.97])
            compare(Theme.easeOut, Easing.OutCubic)
            compare(Theme.easeOutEmphasized, Easing.OutQuint)
            verify(Theme.springBounceMax <= 1.08)
            verify(Theme.springStiffness > 0 && Theme.springDamping > 0)
            verify(Theme.bentoEnterScale >= 0.94 && Theme.bentoEnterScale <= 0.97)
            verify(Theme.bentoHoverScale <= Theme.springBounceMax)

            // Stagger helper increases monotonically and respects cap
            compare(Theme.staggerDelay(0), 0)
            compare(Theme.staggerDelay(1), Theme.durStaggerStep)
            compare(Theme.staggerDelay(100), Theme.durStaggerCap)

            // reducedMotion snaps all durations and stagger delays to 0
            Theme.reducedMotion = true
            compare(Theme.durFeedbackFast, 0)
            compare(Theme.durFeedback, 0)
            compare(Theme.durFeedbackSlow, 0)
            compare(Theme.durDrawerExit, 0)
            compare(Theme.durDrawerEnter, 0)
            compare(Theme.durRoute, 0)
            compare(Theme.durSheet, 0)
            compare(Theme.durStaggerStep, 0)
            compare(Theme.durStaggerCap, 0)
            compare(Theme.staggerDelay(3), 0)

            Theme.reducedMotion = oldReduced
        }

        function test_bento_motion_clamps_scale_and_honors_reduced_motion() {
            const oldReduced = Theme.reducedMotion
            Theme.reducedMotion = true

            // Never animates from scale(0): enterScale is clamped to [0.94, 0.97]
            const motion = createTemporaryObject(bentoMotionComp, host, {
                active: false,
                enterScale: 0.0,
                manageVisible: true
            })
            verify(motion !== null)
            verify(motion.safeEnterScale >= 0.94 && motion.safeEnterScale <= 0.97)
            verify(motion.scale >= 0.94)
            compare(motion.opacity, 0.0)
            compare(motion.visible, false)

            // Activating under reducedMotion snaps immediately to resting state
            motion.active = true
            compare(motion.opacity, 1.0)
            compare(motion.scale, 1.0)
            compare(motion.visible, true)

            // Upper bound clamp check
            motion.enterScale = 1.5
            verify(motion.safeEnterScale <= 0.97)

            Theme.reducedMotion = oldReduced
        }

        Component {
            id: bentoTileComp
            BentoTile {
                width: 220
                height: 120
            }
        }

        Component {
            id: bentoDrawerComp
            BentoDrawerFrame {
                height: 240
            }
        }

        function test_bento_radius_tokens_tile_and_drawer_frame() {
            const oldReduced = Theme.reducedMotion
            Theme.reducedMotion = true

            // Shared Bento radius tokens alongside legacy compatibility
            compare(Theme.radiusBentoTile, 22)
            compare(Theme.radiusBentoSheet, 22)
            compare(Theme.radiusCapsule, 999)

            // BentoTile defaults to 22px matte surface with 1px hairline border
            const tile = createTemporaryObject(bentoTileComp, host)
            verify(tile !== null)
            compare(tile.radius, 22)
            compare(tile.borderWidth, 1)
            const tileSurf = findChild(tile, "bentoTileSurface")
            verify(tileSurf !== null)
            compare(tileSurf.radius, 22)

            // BentoDrawerFrame standardizes width (372px), 22px radius, matte surface, and zero-ghosting swap
            const drawer = createTemporaryObject(bentoDrawerComp, host, {
                open: true,
                swappingAway: false
            })
            verify(drawer !== null)
            compare(drawer.width, 372)
            compare(drawer.radius, 22)
            compare(drawer.hasLiveBackdrop, false)
            compare(drawer.visible, true)
            compare(drawer.enabled, true)

            // Direct drawer swap snaps outgoing frame invisible immediately (zero ghosting)
            drawer.open = false
            drawer.swappingAway = true
            compare(drawer.visible, false)
            compare(drawer.enabled, false)

            Theme.reducedMotion = oldReduced
        }
    }
}
