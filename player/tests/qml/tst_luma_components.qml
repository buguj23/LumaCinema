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

        function test_vector_icon_svgtoqml_bank() {
            const icon = createTemporaryObject(iconComp, host)
            verify(icon !== null)
            compare(icon.name, "home")
            compare(icon.size, 18)
            compare(icon.width, 18)
            compare(icon.height, 18)
            compare(icon.vectorCount, 68)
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
    }
}
