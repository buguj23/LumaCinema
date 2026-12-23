import QtQuick
import "../components"

Item {
    id: histView
    signal playMedia(string path, double resumeSec, bool directHdr)
    signal confirmClearHistory()

    Flickable {
        anchors.fill: parent
        contentWidth: width
        contentHeight: col.implicitHeight + 60
        clip: true

        Column {
            id: col
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.topMargin: 64; anchors.leftMargin: 24; anchors.rightMargin: 24
            spacing: 14

            Item {
                width: parent.width; height: 32
                Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "全部播放记录 (" + hub.historyItems.length + ")"; color: Theme.ink1; font.pixelSize: 16; font.weight: Font.DemiBold }
                IconButton {
                    visible: hub.historyItems.length > 0
                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                    iconName: "trash"; label: "清空记录"; compact: true
                    onClicked: histView.confirmClearHistory()
                }
            }

            Rectangle {
                visible: hub.historyItems.length === 0
                width: parent.width; height: 150; radius: Theme.radiusCard
                color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                Text { anchors.centerIn: parent; text: "暂无播放记录 · 播放任意影片后会自动记录断点进度"; color: Theme.ink3; font.pixelSize: 13 }
            }

            Repeater {
                model: hub.historyItems
                Rectangle {
                    required property var modelData
                    width: parent.width; height: 70; radius: 12
                    color: Theme.bgRaised; border.width: 1; border.color: rowMa.containsMouse ? Theme.accent : Theme.borderSubtle

                    MouseArea { id: rowMa; anchors.fill: parent; z: 0; hoverEnabled: true }

                    Column {
                        z: 1
                        anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                        width: parent.width - 210; spacing: 4
                        Text { text: modelData.title; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.DemiBold; elide: Text.ElideRight; width: parent.width }
                        Row {
                            spacing: 10
                            Text { text: "已看 " + Theme.formatTime(modelData.resumeSec) + " / " + Theme.formatTime(modelData.durationSec); color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 11 }
                            Text { text: modelData.lastPlayedAt || ""; color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11 }
                        }
                        Rectangle {
                            width: Math.min(260, parent.width); height: 3; radius: 1.5; color: Theme.bgControl
                            Rectangle { height: parent.height; radius: 1.5; width: parent.width * Math.min(1.0, modelData.progress || 0); color: Theme.accent }
                        }
                    }

                    Row {
                        z: 2
                        anchors.right: parent.right; anchors.rightMargin: 14; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                        IconButton { iconName: "play"; label: "继续播放"; compact: true; accentFilled: true; onClicked: histView.playMedia(modelData.path, modelData.resumeSec || 0, false) }
                        IconButton { iconName: "trash"; compact: true; tooltip: "移出记录"; onClicked: hub.removeHistory(modelData.path) }
                    }
                }
            }
        }
    }
}
