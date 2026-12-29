pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

Item {
    id: btn

    property string iconName: ""
    property string glyph: ""
    property string label: ""
    property string tooltip: ""
    property string shortcutHint: ""
    property bool tooltipBelow: false
    property bool active: false
    property bool compact: false
    property bool accentFilled: false
    property bool secondaryAccent: false
    property bool danger: false
    property bool iconFilled: false
    property bool outlined: false
    property bool onDarkSurface: false
    property bool fullWidth: false
    property int buttonHeight: compact ? 30 : 34

    readonly property bool isInteractiveButton: true

    signal clicked()

    implicitHeight: buttonHeight
    implicitWidth: label.length > 0 ? Math.max(buttonHeight, row.implicitWidth + (compact ? 18 : 22)) : buttonHeight
    opacity: enabled ? 1.0 : 0.42
    activeFocusOnTab: enabled
    Accessible.role: Accessible.Button
    Accessible.name: label.length > 0 ? label : (tooltip.length > 0 ? tooltip : iconName)
    Keys.onReturnPressed: function(event) {
        if (btn.enabled) {
            btn.clicked()
            event.accepted = true
        }
    }
    Keys.onEnterPressed: function(event) {
        if (btn.enabled) {
            btn.clicked()
            event.accepted = true
        }
    }
    Keys.onSpacePressed: function(event) {
        if (btn.enabled) {
            btn.clicked()
            event.accepted = true
        }
    }
    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }

    readonly property color fgColor: {
        if (btn.accentFilled) return Theme.uiAccentFg
        if (btn.danger) return Theme.dangerSoft
        if (btn.secondaryAccent) return Theme.uiAccent
        if (btn.onDarkSurface) {
            if (btn.active) return Theme.uiAccent
            return ma.containsMouse ? "#ffffff" : "#e6eaf2"
        }
        if (btn.active) return Theme.uiAccent
        return Theme.ink1
    }

    property bool showTip: false
    property bool instantTip: false

    Timer {
        id: tipDelay
        interval: 360
        repeat: false
        onTriggered: {
            if (ma.containsMouse && btn.tooltip.length > 0) {
                btn.instantTip = false
                btn.showTip = true
                Theme.markTooltipWarm()
            }
        }
    }

    // Tactile press-scaled surface (Emil Kowalski / Apple pointer-down response)
    Item {
        id: surfaceWrap
        anchors.fill: parent
        scale: (ma.pressed && btn.enabled && !Theme.reducedMotion) ? 0.96 : 1.0
        Behavior on scale {
            enabled: !Theme.reducedMotion
            NumberAnimation { duration: ma.pressed ? Theme.durPress : Theme.durRelease; easing.type: Easing.OutCubic }
        }

        Rectangle {
            anchors.fill: parent
            radius: Theme.radiusControl
            color: {
                if (btn.accentFilled) {
                    if (ma.pressed) return Qt.darker(Theme.uiAccent, 1.06)
                    return ma.containsMouse ? Qt.lighter(Theme.uiAccent, 1.08) : Theme.uiAccent
                }
                if (btn.danger) {
                    if (ma.pressed || ma.containsMouse) return Qt.rgba(Theme.dangerSoft.r, Theme.dangerSoft.g, Theme.dangerSoft.b, btn.onDarkSurface ? 0.18 : 0.12)
                    return btn.outlined ? (btn.onDarkSurface ? "#10ffffff" : Theme.bgRaised) : "transparent"
                }
                if (btn.secondaryAccent) {
                    return Qt.rgba(Theme.uiAccent.r, Theme.uiAccent.g, Theme.uiAccent.b, ma.containsMouse ? 0.26 : 0.17)
                }
                if (btn.onDarkSurface) {
                    if (btn.active) return Theme.uiAccentSoft
                    if (ma.pressed) return "#2effffff"
                    if (ma.containsMouse) return "#1effffff"
                    return btn.outlined ? "#10ffffff" : "transparent"
                }
                if (btn.active) return Theme.uiAccentSoft
                if (ma.pressed) return Theme.bgControlHover
                if (ma.containsMouse) return Theme.bgControl
                return btn.outlined ? Theme.bgRaised : "transparent"
            }
            border.width: btn.activeFocus ? 1.5 : (((btn.active && !btn.accentFilled) || btn.outlined || btn.secondaryAccent) ? 1 : 0)
            border.color: {
                if (btn.activeFocus) return Theme.uiAccent
                if (btn.danger) return Qt.rgba(Theme.dangerSoft.r, Theme.dangerSoft.g, Theme.dangerSoft.b, btn.outlined || ma.containsMouse ? 0.28 : 0.0)
                if (btn.secondaryAccent) return Qt.rgba(Theme.uiAccent.r, Theme.uiAccent.g, Theme.uiAccent.b, 0.38)
                if (btn.active && !btn.accentFilled) return Qt.rgba(Theme.uiAccent.r, Theme.uiAccent.g, Theme.uiAccent.b, 0.38)
                if (btn.outlined) return btn.onDarkSurface ? Theme.cardRim : Theme.borderSubtle
                return "transparent"
            }

            Behavior on color { ColorAnimation { duration: Theme.durFast } }
        }

        Row {
            id: row
            anchors.verticalCenter: parent.verticalCenter
            x: btn.fullWidth ? 10 : Math.round((parent.width - implicitWidth) * 0.5)
            width: btn.fullWidth ? Math.max(0, parent.width - 20) : implicitWidth
            spacing: 6

            VectorIcon {
                visible: btn.iconName.length > 0
                name: btn.iconName
                color: btn.fgColor
                filled: btn.iconFilled || (btn.iconName === "heart" && btn.active)
                size: btn.compact ? 14 : 16
                anchors.verticalCenter: parent.verticalCenter
            }

            Text {
                visible: btn.iconName.length === 0 && btn.glyph.length > 0
                text: btn.glyph
                color: btn.fgColor
                font.pixelSize: btn.compact ? 13 : 15
                anchors.verticalCenter: parent.verticalCenter
            }

            Text {
                visible: btn.label.length > 0
                text: btn.label
                color: btn.fgColor
                font.pixelSize: btn.compact ? Theme.textXs : Theme.textSm
                font.weight: btn.active || btn.accentFilled ? Font.DemiBold : Font.Medium
                elide: Text.ElideRight
                width: btn.fullWidth ? (parent.width - (btn.iconName.length > 0 ? 22 : 0)) : implicitWidth
                anchors.verticalCenter: parent.verticalCenter
            }
        }
    }

    // Warm-group, window-edge-clamped Tooltip with shortcut keycap (0ms on adjacent hover!)
    Rectangle {
        id: tipBox
        visible: opacity > 0.01 && btn.tooltip.length > 0
        opacity: btn.showTip ? 1.0 : 0.0
        scale: btn.showTip ? 1.0 : 0.96
        transformOrigin: btn.tooltipBelow ? Item.Top : Item.Bottom
        z: 120
        y: btn.tooltipBelow ? (btn.height + 8) : (-height - 8)
        x: {
            var desired = (btn.width - width) * 0.5
            if (!btn.Window.window) return desired
            var pt = btn.mapToItem(null, 0, 0)
            var minX = 8 - pt.x
            var maxX = btn.Window.window.width - width - 8 - pt.x
            return Math.max(minX, Math.min(maxX, desired))
        }
        width: tipRow.implicitWidth + 16
        height: 26
        radius: 7
        color: "#f4111319"
        border.width: 1
        border.color: "#38ffffff"

        Behavior on opacity {
            enabled: !Theme.reducedMotion && !btn.instantTip
            NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutQuint }
        }
        Behavior on scale {
            enabled: !Theme.reducedMotion && !btn.instantTip
            NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutQuint }
        }

        Row {
            id: tipRow
            anchors.centerIn: parent
            spacing: 6

            Text {
                text: btn.tooltip
                color: "#f3f5f8"
                font.family: Theme.fontSans
                font.pixelSize: 11
                anchors.verticalCenter: parent.verticalCenter
            }

            Rectangle {
                visible: btn.shortcutHint.length > 0
                height: 17
                width: scTxt.implicitWidth + 10
                radius: 4
                color: "#26ffffff"
                border.width: 1
                border.color: "#36ffffff"
                anchors.verticalCenter: parent.verticalCenter

                Text {
                    id: scTxt
                    anchors.centerIn: parent
                    text: btn.shortcutHint
                    color: "#e2e6ef"
                    font.family: Theme.fontMono
                    font.pixelSize: 10
                    font.weight: Font.Medium
                }
            }
        }
    }

    MouseArea {
        id: ma
        anchors.fill: parent
        enabled: btn.enabled
        hoverEnabled: true
        cursorShape: btn.enabled ? Qt.PointingHandCursor : Qt.ArrowCursor
        onEntered: {
            if (btn.tooltip.length > 0) {
                if (Theme.isTooltipWarm()) {
                    btn.instantTip = true
                    btn.showTip = true
                    Theme.markTooltipWarm()
                } else {
                    tipDelay.restart()
                }
            }
        }
        onExited: {
            tipDelay.stop()
            if (btn.showTip) Theme.markTooltipWarm()
            btn.showTip = false
        }
        onClicked: {
            tipDelay.stop()
            btn.showTip = false
            btn.clicked()
        }
    }
}
