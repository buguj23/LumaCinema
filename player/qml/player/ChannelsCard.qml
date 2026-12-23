import QtQuick
import "../components"

// In-Player Live TV Channel Switcher Glass Drawer (switch IPTV channels without leaving playback!)
GlassIsland {
    id: drawer
    width: 320
    height: Math.min(500, Math.max(220, parent ? parent.height - 28 : 420))
    radius: 16
    liveBlur: player.islandGlassEnabled

    signal channelPicked(string url, string name)

    Column {
        anchors.fill: parent
        anchors.margins: 16
        spacing: 10

        Row {
            width: parent.width
            Text {
                text: "电视直播频道 (" + hub.iptvChannels.length + ")"
                color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 14; font.weight: Font.DemiBold
                width: parent.width - 60; anchors.verticalCenter: parent.verticalCenter
            }
            Rectangle {
                height: 20; width: 46; radius: 10; color: "#dc2626"
                anchors.verticalCenter: parent.verticalCenter
                Text { anchors.centerIn: parent; text: "● LIVE"; color: "#ffffff"; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold }
            }
        }

        ListView {
            width: parent.width
            height: parent.height - 36
            spacing: 4
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: hub.iptvChannels

            delegate: Rectangle {
                required property var modelData
                readonly property bool isCurrent: modelData.url === player.currentPath
                width: ListView.view.width
                height: 38
                radius: 8
                color: isCurrent ? "#3c3b82f6" : (chMa.containsMouse ? "#1effffff" : "transparent")
                border.width: isCurrent ? 1 : 0
                border.color: "#7860a5fa"

                Row {
                    anchors.left: parent.left; anchors.leftMargin: 10
                    anchors.right: parent.right; anchors.rightMargin: 10
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 8
                    VectorIcon { name: isCurrent ? "play" : "tv"; size: 13; color: isCurrent ? "#93c5fd" : "#b4bac6"; anchors.verticalCenter: parent.verticalCenter }
                    Text {
                        text: modelData.name
                        color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: isCurrent ? Font.DemiBold : Font.Normal
                        elide: Text.ElideRight; width: parent.width - 82; anchors.verticalCenter: parent.verticalCenter
                    }
                    Text {
                        text: modelData.groupName || ""
                        color: "#9aa2b1"; font.pixelSize: 10; horizontalAlignment: Text.AlignRight; elide: Text.ElideRight
                        width: 56; anchors.verticalCenter: parent.verticalCenter
                    }
                }

                MouseArea {
                    id: chMa
                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    onClicked: drawer.channelPicked(modelData.url, modelData.name)
                }
            }
        }
    }
}
