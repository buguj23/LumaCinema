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
                radius: 16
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

        function test_glass_island_live_backdrop_gating() {
            const backdrop = createTemporaryObject(backdropComp, host)
            verify(backdrop !== null)
            const glass = createTemporaryObject(glassComp, host)
            verify(glass !== null)
            compare(glass.radius, 16)
            compare(glass.hasLiveBackdrop, false)

            glass.backdropItem = backdrop
            wait(20)
            compare(glass.hasLiveBackdrop, true)

            glass.visible = false
            compare(glass.hasLiveBackdrop, false)
            glass.visible = true
            compare(glass.hasLiveBackdrop, true)

            glass.backdropItem = null
            compare(glass.hasLiveBackdrop, false)
        }

        function test_glass_island_blur_disabled_falls_back() {
            const backdrop = createTemporaryObject(backdropComp, host)
            const glass = createTemporaryObject(glassComp, host)
            glass.backdropItem = backdrop
            compare(glass.hasLiveBackdrop, true)
            const old = Theme.blurDisabled
            Theme.blurDisabled = true
            compare(glass.hasLiveBackdrop, false)
            Theme.blurDisabled = old
            compare(glass.hasLiveBackdrop, true)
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
    }
}
