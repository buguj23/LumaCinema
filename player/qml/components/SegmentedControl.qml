import QtQuick

Rectangle {
    id: seg
    height: 32
    radius: Theme.radiusPill
    property bool onDarkSurface: true
    property var options: [] // [{ value: ..., label: "..." }]
    property var currentValue: null
    signal selected(var value)

    color: onDarkSurface ? "#24ffffff" : Theme.bgSunken
    border.width: 1
    border.color: onDarkSurface ? "#18ffffff" : Theme.borderSubtle

    Row {
        anchors.fill: parent
        anchors.margins: 3

        Repeater {
            model: seg.options

            Rectangle {
                required property var modelData
                readonly property bool isCurrent: seg.currentValue === modelData.value
                width: (seg.width - 6) / Math.max(1, seg.options.length)
                height: parent.height
                radius: Theme.radiusPill
                color: {
                    if (seg.onDarkSurface) {
                        return isCurrent ? "#42ffffff" : (ma.containsMouse ? "#1affffff" : "transparent")
                    }
                    return isCurrent ? Theme.bgRaised : (ma.containsMouse ? Theme.bgControl : "transparent")
                }
                border.width: (!seg.onDarkSurface && isCurrent) ? 1 : 0
                border.color: Theme.borderSubtle
                Behavior on color { ColorAnimation { duration: Theme.durFast } }

                Text {
                    anchors.centerIn: parent
                    text: modelData.label
                    color: {
                        if (seg.onDarkSurface) return isCurrent ? "#ffffff" : "#cfd5df"
                        return isCurrent ? Theme.ink1 : Theme.ink2
                    }
                    font.family: Theme.fontSans
                    font.pixelSize: 12
                    font.weight: isCurrent ? Font.DemiBold : Font.Normal
                }

                MouseArea {
                    id: ma
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: seg.selected(modelData.value)
                }
            }
        }
    }
}
