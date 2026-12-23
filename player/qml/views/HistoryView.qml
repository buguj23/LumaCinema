import QtQuick
import QtQuick.Layouts
import "../components"

// Time-Grouped Virtualized History View (今天 / 昨天 / 本周 / 更早 + Source Pill!)
Item {
    id: histView
    signal playMedia(string path, double resumeSec, bool directHdr, string title, int sourceId)
    signal confirmClearHistory()

    function bucketFor(tsStr) {
        if (!tsStr || tsStr.length < 10) return "更早"
        var d = new Date(tsStr.replace(" ", "T"))
        if (isNaN(d.getTime())) return "更早"
        var now = new Date()
        var startToday = new Date(now.getFullYear(), now.getMonth(), now.getDate()).getTime()
        var t = d.getTime()
        var dayMs = 86400000
        if (t >= startToday) return "今天"
        if (t >= startToday - dayMs) return "昨天"
        if (t >= startToday - 7 * dayMs) return "本周"
        return "更早"
    }

    readonly property var flatModel: {
        var out = []
        var lastBucket = ""
        for (var i = 0; i < hub.historyItems.length; ++i) {
            var it = hub.historyItems[i]
            var b = bucketFor(it.lastPlayedAt)
            if (b !== lastBucket) {
                out.push({ isHeader: true, headerTitle: b })
                lastBucket = b
            }
            out.push({ isHeader: false, item: it })
        }
        return out
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.topMargin: 64
        anchors.leftMargin: 24
        anchors.rightMargin: 24
        anchors.bottomMargin: 16
        spacing: 14

        Item {
            Layout.fillWidth: true; Layout.preferredHeight: 32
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
            Layout.fillWidth: true; Layout.preferredHeight: 150; radius: Theme.radiusCard
            color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
            Text { anchors.centerIn: parent; text: "暂无播放记录 · 播放任意影片后会自动记录断点进度"; color: Theme.ink3; font.pixelSize: 13 }
        }

        ListView {
            visible: hub.historyItems.length > 0
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 8
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: histView.flatModel

            delegate: Item {
                required property var modelData
                width: ListView.view.width
                height: modelData.isHeader ? 26 : 72

                Text {
                    visible: !!modelData.isHeader
                    anchors.left: parent.left; anchors.bottom: parent.bottom; anchors.bottomMargin: 2
                    text: modelData.headerTitle || ""
                    color: Theme.ink3; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.DemiBold
                }

                Rectangle {
                    visible: !modelData.isHeader
                    anchors.fill: parent; radius: 12
                    color: Theme.bgRaised
                    border.width: 1; border.color: rowMa.containsMouse ? Theme.accent : Theme.borderSubtle

                    readonly property var it: modelData.item || ({})
                    readonly property bool isRemote: !!(it.path && (it.path.indexOf("http://") === 0 || it.path.indexOf("https://") === 0))

                    MouseArea {
                        id: rowMa
                        z: 0; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: histView.playMedia(parent.it.path, parent.it.resumeSec || 0, false, parent.it.title || "", parent.it.sourceId || 0)
                    }

                    Column {
                        anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                        width: parent.width - 182
                        spacing: 4
                        Row {
                            width: parent.width; spacing: 8
                            Text {
                                text: parent.parent.parent.it.title + (parent.parent.parent.it.seasonEpisode ? (" · " + parent.parent.parent.it.seasonEpisode) : "")
                                color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium
                                elide: Text.ElideRight; width: Math.min(implicitWidth, parent.width - 62)
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            Rectangle {
                                height: 18; width: srcLbl.implicitWidth + 10; radius: 4
                                color: parent.parent.parent.isRemote ? "#240ea5e9" : Theme.bgSunken
                                anchors.verticalCenter: parent.verticalCenter
                                Text {
                                    id: srcLbl; anchors.centerIn: parent
                                    text: parent.parent.parent.parent.isRemote ? "远程流" : "本机"
                                    color: parent.parent.parent.parent.isRemote ? "#0284c7" : Theme.ink3
                                    font.pixelSize: 10
                                }
                            }
                        }
                        Row {
                            spacing: 10
                            Text {
                                text: (parent.parent.parent.it.resumeSec || 0) > 1
                                      ? ("看到 " + Theme.formatTime(parent.parent.parent.it.resumeSec) + " / " + Theme.formatTime(parent.parent.parent.it.durationSec))
                                      : ("已看完 · 总长 " + Theme.formatTime(parent.parent.parent.it.durationSec))
                                color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                            }
                            Text { text: parent.parent.parent.it.lastPlayedAt || ""; color: Theme.ink4; font.family: Theme.fontMono; font.pixelSize: 11 }
                        }
                        Rectangle {
                            width: Math.min(260, parent.width); height: 3; radius: 1.5; color: Theme.bgSunken
                            Rectangle { height: parent.height; radius: 1.5; width: parent.width * Math.min(1.0, parent.parent.parent.it.progress || 0); color: Theme.accent }
                        }
                    }

                    Row {
                        z: 5
                        anchors.right: parent.right; anchors.rightMargin: 14; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                        IconButton {
                            iconName: "play"
                            label: (parent.parent.it.resumeSec || 0) > 1 ? "继续" : "重播"
                            compact: true; accentFilled: true
                            onClicked: histView.playMedia(parent.parent.it.path, parent.parent.it.resumeSec || 0, false, parent.parent.it.title || "", parent.parent.it.sourceId || 0)
                        }
                        IconButton { iconName: "trash"; compact: true; tooltip: "删除记录"; onClicked: hub.removeHistory(parent.parent.it.path) }
                    }
                }
            }
        }
    }
}
