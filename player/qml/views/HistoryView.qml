import QtQuick
import "../components"

// Virtualized ListView History with ENTIRE row clickable to resume playback!
Item {
    id: histView
    signal playMedia(string path, double resumeSec, bool directHdr, string title, int sourceId)
    signal confirmClearHistory()

    Column {
        anchors.fill: parent
        anchors.topMargin: 64
        anchors.leftMargin: 24
        anchors.rightMargin: 24
        anchors.bottomMargin: 16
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

        ListView {
            visible: hub.historyItems.length > 0
            width: parent.width
            height: Math.max(180, parent.height - 46)
            spacing: 10
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: hub.historyItems

            delegate: Rectangle {
                required property var modelData
                width: ListView.view.width; height: 70; radius: 12
                color: Theme.bgRaised
                border.width: 1
                border.color: rowMa.containsMouse ? Theme.accent : Theme.borderSubtle

                // Entire card row is clickable to resume playback!
                MouseArea {
                    id: rowMa
                    z: 0
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: histView.playMedia(modelData.path, modelData.resumeSec || 0, false, modelData.title || "", modelData.sourceId || 0)
                }

                Column {
                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                    width: parent.width - 178
                    spacing: 4
                    Text { text: modelData.title; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; elide: Text.ElideRight; width: parent.width }
                    Row {
                        spacing: 10
                        Text {
                            text: (modelData.resumeSec || 0) > 1
                                  ? ("看到 " + Theme.formatTime(modelData.resumeSec) + " / " + Theme.formatTime(modelData.durationSec))
                                  : ("已看完 · 总长 " + Theme.formatTime(modelData.durationSec))
                            color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                        }
                        Text { text: modelData.lastPlayedAt || ""; color: Theme.ink4; font.family: Theme.fontMono; font.pixelSize: 11 }
                    }
                    Rectangle {
                        width: Math.min(260, parent.width); height: 3; radius: 1.5; color: Theme.bgSunken
                        Rectangle { height: parent.height; radius: 1.5; width: parent.width * Math.min(1.0, modelData.progress || 0); color: Theme.accent }
                    }
                }

                Row {
                    z: 5
                    anchors.right: parent.right; anchors.rightMargin: 14; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                    IconButton {
                        iconName: "play"
                        label: (modelData.resumeSec || 0) > 1 ? "继续" : "重播"
                        compact: true; accentFilled: true
                        onClicked: histView.playMedia(modelData.path, modelData.resumeSec || 0, false, modelData.title || "", modelData.sourceId || 0)
                    }
                    IconButton { iconName: "trash"; compact: true; tooltip: "删除记录"; onClicked: hub.removeHistory(modelData.path) }
                }
            }
        }
    }
}
