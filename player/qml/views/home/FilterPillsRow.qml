pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Compact Fladder/Rhine filter capsule row (active accent fill, hairline inactive).
Row {
    id: root
    property var options: []
    property string current: "all"
    property color accent: "#c5a16b"
    property color ink: "#e0e3dc"
    property color paper: "#11181b"
    property color lineColor: "#22667478"
    property bool darkTextOnAccent: true

    signal picked(string filterId)

    spacing: 8

    Repeater {
        model: root.options
        delegate: Rectangle {
            id: chip
            required property var modelData
            readonly property bool sel: root.current === String(modelData.id)
            width: chipLabel.implicitWidth + 26
            height: 30
            radius: 15
            color: sel ? root.accent : Qt.rgba(root.paper.r, root.paper.g, root.paper.b, 0.78)
            border.width: 1
            border.color: sel ? root.accent : root.lineColor

            Text {
                id: chipLabel
                anchors.centerIn: parent
                text: String(modelData.label)
                color: chip.sel ? (root.darkTextOnAccent ? "#11181b" : "#ffffff") : root.ink
                font.family: Theme.fontSans
                font.pixelSize: 12
                font.weight: chip.sel ? Font.DemiBold : Font.Medium
            }
            MouseArea {
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: root.picked(String(chip.modelData.id))
            }
        }
    }
}
