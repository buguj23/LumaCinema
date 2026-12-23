import QtQuick

Item {
    id: btn

    property string iconName: ""
    property string glyph: ""
    property string label: ""
    property string tooltip: ""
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
            return btn.active ? "#ffffff" : (ma.containsMouse ? "#ffffff" : "#e2e6ef")
        }
        if (btn.active) return Theme.accent
        return Theme.ink1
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

    // Auto-flipping Tooltip (tooltipBelow: true prevents top-bar clipping!)
    Rectangle {
        visible: btn.tooltip.length > 0 && ma.containsMouse
        z: 99
        anchors.bottom: btn.tooltipBelow ? undefined : parent.top
        anchors.bottomMargin: btn.tooltipBelow ? 0 : 8
        anchors.top: btn.tooltipBelow ? parent.bottom : undefined
        anchors.topMargin: btn.tooltipBelow ? 8 : 0
        anchors.horizontalCenter: parent.horizontalCenter
        width: tipText.implicitWidth + 16
        height: 24
        radius: 6
        color: "#f414161c"
        border.width: 1
        border.color: "#38ffffff"

        Text {
            id: tipText
            anchors.centerIn: parent
            text: btn.tooltip
            color: "#f3f5f8"
            font.pixelSize: 11
        }
    }

    MouseArea {
        id: ma
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: btn.clicked()
    }
}
