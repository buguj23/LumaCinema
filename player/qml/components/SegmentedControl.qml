pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Tactile Gliding-Pill Segmented Control (smooth OutQuint sliding indicator + pointer-down feedback)
Rectangle {
    id: seg
    height: 32
    radius: Theme.radiusPill
    property bool onDarkSurface: true
    property var options: [] // [{ value: ..., label: "..." }]
    property var currentValue: null
    signal selected(var value)

    readonly property int currentIndex: {
        for (let i = 0; i < options.length; ++i) {
            if (options[i].value === currentValue) return i
        }
        return -1
    }
    readonly property real itemWidth: (width - 6) / Math.max(1, options.length)

    color: onDarkSurface ? "#1effffff" : Theme.bgSunken
    border.width: 1
    border.color: onDarkSurface ? "#1affffff" : Theme.borderSubtle

    // Smoothly gliding active capsule indicator
    Rectangle {
        id: activePill
        visible: seg.currentIndex >= 0
        x: 3 + seg.currentIndex * seg.itemWidth
        y: 3
        width: Math.max(0, seg.itemWidth)
        height: Math.max(0, seg.height - 6)
        radius: Theme.radiusPill
        color: seg.onDarkSurface ? "#3cffffff" : (Theme.darkMode ? "#2a2f3a" : "#ffffff")
        border.width: 1
        border.color: seg.onDarkSurface ? "#36ffffff" : (Theme.darkMode ? "#24ffffff" : Theme.borderSubtle)

        Behavior on x {
            enabled: !Theme.reducedMotion
            NumberAnimation { duration: 180; easing.type: Easing.OutQuint }
        }
        Behavior on width {
            enabled: !Theme.reducedMotion
            NumberAnimation { duration: 180; easing.type: Easing.OutQuint }
        }

        // Subtle 1px top specular catch-light
        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.leftMargin: 10; anchors.rightMargin: 10; anchors.topMargin: 1
            height: 1; radius: 0.5
            color: seg.onDarkSurface ? "#40ffffff" : (Theme.darkMode ? "#26ffffff" : "#ffffff")
        }
    }

    Row {
        anchors.fill: parent
        anchors.margins: 3

        Repeater {
            model: seg.options

            Item {
                id: segOpt
                required property var modelData
                readonly property bool isCurrent: seg.currentValue === modelData.value
                width: seg.itemWidth
                height: parent.height
                activeFocusOnTab: true
                Accessible.role: Accessible.RadioButton
                Accessible.name: modelData.label || ""
                Keys.onReturnPressed: seg.selected(modelData.value)
                Keys.onEnterPressed: seg.selected(modelData.value)
                Keys.onSpacePressed: seg.selected(modelData.value)

                Rectangle {
                    anchors.fill: parent
                    radius: Theme.radiusPill
                    color: (!segOpt.isCurrent && ma.containsMouse)
                           ? (seg.onDarkSurface ? "#14ffffff" : Theme.bgControl)
                           : "transparent"
                    border.width: segOpt.activeFocus ? 1.5 : 0
                    border.color: seg.onDarkSurface ? "#93c5fd" : Theme.accent
                    Behavior on color { ColorAnimation { duration: Theme.durFast } }
                }

                Text {
                    anchors.centerIn: parent
                    width: Math.max(8, parent.width - 8)
                    horizontalAlignment: Text.AlignHCenter
                    elide: Text.ElideRight
                    text: segOpt.modelData.label
                    scale: (ma.pressed && !Theme.reducedMotion) ? 0.96 : 1.0
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                    color: {
                        if (seg.onDarkSurface) return segOpt.isCurrent ? "#ffffff" : (ma.containsMouse ? "#eef2f8" : "#c4cbd8")
                        return segOpt.isCurrent ? Theme.ink1 : (ma.containsMouse ? Theme.ink1 : Theme.ink2)
                    }
                    font.family: Theme.fontSans
                    font.pixelSize: 12
                    font.weight: segOpt.isCurrent ? Font.DemiBold : Font.Normal
                }

                MouseArea {
                    id: ma
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: seg.selected(segOpt.modelData.value)
                }
            }
        }
    }
}
