pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Frosted-glass segmented filter bar (single semi-transparent container + smooth gliding capsule)
Item {
    id: root
    property var options: []
    property string current: "all"
    property color accent: Theme.uiAccent
    property color ink: "#e0e3dc"
    property color paper: "#11181b"
    property color lineColor: "#22667478"
    property bool darkTextOnAccent: true

    signal picked(string filterId)

    readonly property int currentIndex: {
        for (let i = 0; i < options.length; ++i) {
            if (String(options[i].id) === current) return i
        }
        return 0
    }
    readonly property Item activeItem: {
        var idx = Math.max(0, Math.min(options.length - 1, currentIndex))
        return (options.length > 0 && segRepeater.count === options.length) ? segRepeater.itemAt(idx) : null
    }

    implicitWidth: track.width
    implicitHeight: track.height
    width: implicitWidth
    height: implicitHeight

    Rectangle {
        id: track
        width: segRow.implicitWidth + 8
        height: 36
        radius: 18
        color: Qt.rgba(root.paper.r, root.paper.g, root.paper.b, Theme.darkMode ? 0.72 : 0.78)
        border.width: 1
        border.color: root.lineColor

        // Frosted top inner specular rim
        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.leftMargin: 18
            anchors.rightMargin: 18
            anchors.topMargin: 1
            height: 1
            radius: 0.5
            color: Theme.darkMode ? "#1fffffff" : "#d9ffffff"
        }

        // Soft capsule shadow (shares GPU transforms with active pill)
        Rectangle {
            visible: root.activeItem !== null
            x: pill.x
            y: pill.y + 2
            width: pill.width
            height: pill.height
            radius: pill.radius
            color: "#38000000"
            transform: [
                Scale { origin.x: 0; origin.y: pill.height * 0.5; xScale: pillScale.xScale },
                Translate { x: pillTx.x }
            ]
        }

        // Smooth gliding active capsule (GPU-composited Translate + Scale)
        Rectangle {
            id: pill
            readonly property real baseWidth: 72
            readonly property real targetX: root.activeItem ? root.activeItem.x : 0
            readonly property real targetWidth: root.activeItem ? Math.max(24, root.activeItem.width) : baseWidth
            x: 4
            y: 4
            width: baseWidth
            height: track.height - 8
            radius: height / 2
            color: root.accent
            border.width: 0
            visible: root.activeItem !== null

            transform: [
                Scale {
                    id: pillScale
                    origin.x: 0
                    origin.y: pill.height * 0.5
                    xScale: Math.max(0.25, pill.targetWidth / pill.baseWidth)
                    Behavior on xScale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized } }
                },
                Translate {
                    id: pillTx
                    x: pill.targetX
                    Behavior on x { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized } }
                }
            ]
        }

        Row {
            id: segRow
            x: 4
            y: 4
            height: track.height - 8
            spacing: 0

            Repeater {
                id: segRepeater
                model: root.options
                delegate: Item {
                    id: cell
                    required property var modelData
                    readonly property bool sel: root.current === String(modelData.id)
                    width: optLabel.implicitWidth + 28
                    height: segRow.height

                    Text {
                        id: optLabel
                        anchors.centerIn: parent
                        text: String(cell.modelData.label)
                        color: cell.sel ? (root.darkTextOnAccent ? "#15110a" : "#ffffff") : root.ink
                        font.family: Theme.fontSans
                        font.pixelSize: 12
                        font.weight: cell.sel ? Font.DemiBold : Font.Medium
                        Behavior on color { ColorAnimation { duration: Theme.durFast } }
                    }
                    MouseArea {
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: root.picked(String(cell.modelData.id))
                    }
                }
            }
        }
    }
}
