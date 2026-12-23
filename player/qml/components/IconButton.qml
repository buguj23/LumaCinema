import QtQuick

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
    property bool onDarkSurface: false
    property bool fullWidth: false
    property int buttonHeight: compact ? 30 : 34

    signal clicked()

    implicitHeight: buttonHeight
    implicitWidth: label.length > 0 ? Math.max(buttonHeight, row.implicitWidth + (compact ? 18 : 22)) : buttonHeight

    readonly property color fgColor: {
        if (btn.accentFilled) return Theme.accentFg
        if (btn.onDarkSurface) {
            return btn.active ? "#ffffff" : (ma.containsMouse ? "#ffffff" : "#e6eaf2")
        }
        if (btn.active) return Theme.accent
        return Theme.ink1
    }

    property bool showTip: false

    Timer {
        id: tipDelay
        interval: 340
        repeat: false
        onTriggered: {
            if (ma.containsMouse && btn.tooltip.length > 0) {
                btn.showTip = true
            }
        }
    }

    Rectangle {
        anchors.fill: parent
        radius: Theme.radiusControl
        color: {
            if (btn.accentFilled) return ma.containsMouse ? Qt.lighter(Theme.accent, 1.08) : Theme.accent
            if (btn.onDarkSurface) {
                if (btn.active) return "#3c3b82f6"
                if (ma.pressed) return "#28ffffff"
                if (ma.containsMouse) return "#1cffffff"
                return "transparent"
            }
            if (btn.active) return Theme.accentSoft
            if (ma.pressed) return Theme.bgControlHover
            if (ma.containsMouse) return Theme.bgControl
            return "transparent"
        }
        border.width: btn.active && !btn.accentFilled ? 1 : 0
        border.color: btn.onDarkSurface ? "#7860a5fa" : Theme.accent

        Behavior on color { ColorAnimation { duration: Theme.durFast } }
    }

    Row {
        id: row
        anchors.verticalCenter: parent.verticalCenter
        anchors.horizontalCenter: btn.fullWidth ? undefined : parent.horizontalCenter
        anchors.left: btn.fullWidth ? parent.left : undefined
        anchors.right: btn.fullWidth ? parent.right : undefined
        anchors.leftMargin: btn.fullWidth ? 10 : 0
        anchors.rightMargin: btn.fullWidth ? 10 : 0
        spacing: 6

        VectorIcon {
            visible: btn.iconName.length > 0
            name: btn.iconName
            color: btn.fgColor
            size: btn.compact ? 15 : 16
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

    // Delayed, window-edge-clamped Tooltip with optional shortcut keycap pill
    Rectangle {
        id: tipBox
        visible: btn.showTip && btn.tooltip.length > 0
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
        color: "#f414161c"
        border.width: 1
        border.color: "#3dffffff"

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
                color: "#2affffff"
                border.width: 1
                border.color: "#38ffffff"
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
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onEntered: {
            if (btn.tooltip.length > 0) tipDelay.restart()
        }
        onExited: {
            tipDelay.stop()
            btn.showTip = false
        }
        onClicked: {
            tipDelay.stop()
            btn.showTip = false
            btn.clicked()
        }
    }
}
