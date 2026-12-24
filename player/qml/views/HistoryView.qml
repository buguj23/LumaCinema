import QtQuick
import QtQuick.Layouts
import "../components"

// Time-Grouped Virtualized History View with Filter Pills (全部 / 未看完 / 已看完) & Quick Search
Item {
    id: histView
    property string statusFilter: "all" // all | watching | finished
    property string searchFilter: ""

    signal playMedia(string path, double resumeSec, bool directHdr, string title, int sourceId)
    signal deleteHistoryRequested(var item)
    signal confirmClearHistory()

    function isItemFinished(it) {
        if (!it) return false
        if (it.isWatched) return true
        var dur = it.durationSec || 0
        var pos = it.resumeSec || 0
        if (dur > 0 && (pos / dur) >= 0.95) return true
        return false
    }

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

    readonly property var filteredItems: {
        var src = hub.historyItems || []
        var q = searchFilter.trim().toLowerCase()
        var out = []
        for (var i = 0; i < src.length; ++i) {
            var it = src[i]
            var fin = isItemFinished(it)
            if (statusFilter === "watching" && fin) continue
            if (statusFilter === "finished" && !fin) continue
            if (q.length > 0 && String(it.title || "").toLowerCase().indexOf(q) < 0) continue
            out.push(it)
        }
        return out
    }

    readonly property var flatModel: {
        var out = []
        var lastBucket = ""
        for (var i = 0; i < filteredItems.length; ++i) {
            var it = filteredItems[i]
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
            Layout.fillWidth: true; Layout.preferredHeight: 34

            Row {
                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                spacing: 12

                Text {
                    text: "播放记录 · " + histView.filteredItems.length
                    color: Theme.ink1; font.pixelSize: 16; font.weight: Font.DemiBold
                    anchors.verticalCenter: parent.verticalCenter
                }

                Rectangle {
                    height: 28; width: hfRow.implicitWidth + 6; radius: Theme.radiusPill
                    color: Theme.bgSunken; border.width: 1; border.color: Theme.borderSubtle
                    anchors.verticalCenter: parent.verticalCenter
                    Row {
                        id: hfRow; anchors.centerIn: parent; spacing: 2
                        Repeater {
                            model: [
                                { id: "all",      label: "全部" },
                                { id: "watching", label: "未看完" },
                                { id: "finished", label: "已看完" }
                            ]
                            Rectangle {
                                required property var modelData
                                readonly property bool sel: histView.statusFilter === modelData.id
                                height: 22; width: hfl.implicitWidth + 14; radius: Theme.radiusPill
                                color: sel ? Theme.bgRaised : (hfma.containsMouse ? Theme.bgControl : "transparent")
                                border.width: sel ? 1 : 0; border.color: Theme.borderSubtle
                                Text { id: hfl; anchors.centerIn: parent; text: modelData.label; color: sel ? Theme.ink1 : Theme.ink2; font.pixelSize: 11; font.weight: sel ? Font.DemiBold : Font.Normal }
                                MouseArea { id: hfma; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: histView.statusFilter = modelData.id }
                            }
                        }
                    }
                }
            }

            Row {
                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                spacing: 8

                Rectangle {
                    visible: hub.historyItems.length > 0
                    width: 180; height: 28; radius: Theme.radiusPill
                    color: Theme.bgRaised; border.width: 1
                    border.color: histSearch.activeFocus ? Theme.accent : Theme.borderSubtle
                    anchors.verticalCenter: parent.verticalCenter
                    Row {
                        anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 8; spacing: 6
                        VectorIcon { name: "search"; size: 12; color: Theme.ink3; anchors.verticalCenter: parent.verticalCenter }
                        TextInput {
                            id: histSearch
                            width: parent.width - 22; anchors.verticalCenter: parent.verticalCenter
                            color: Theme.ink1; font.pixelSize: 11; clip: true
                            onTextChanged: histView.searchFilter = text
                            Text { visible: histSearch.text.length === 0; text: "筛选记录"; color: Theme.ink3; font.pixelSize: 11; anchors.verticalCenter: parent.verticalCenter }
                        }
                    }
                }

                IconButton {
                    visible: hub.historyItems.length > 0
                    iconName: "trash"; label: "清空记录"; compact: true; buttonHeight: 28; outlined: true
                    onClicked: histView.confirmClearHistory()
                }
            }
        }

        Rectangle {
            visible: histView.filteredItems.length === 0
            Layout.fillWidth: true; Layout.preferredHeight: 150; radius: Theme.radiusCard
            color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
            Text {
                anchors.centerIn: parent
                text: hub.historyItems.length === 0
                      ? "暂无播放记录 · 播放任意影片后自动记录断点进度"
                      : "当前筛选条件下没有匹配的观看记录"
                color: Theme.ink3; font.pixelSize: 13
            }
        }

        ListView {
            visible: histView.filteredItems.length > 0
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 8
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: histView.flatModel

            delegate: Item {
                required property var modelData
                width: ListView.view.width
                height: modelData.isHeader ? 26 : 74

                Text {
                    visible: !!modelData.isHeader
                    anchors.left: parent.left; anchors.bottom: parent.bottom; anchors.bottomMargin: 2
                    text: modelData.headerTitle || ""
                    color: Theme.ink3; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.DemiBold
                }

                Rectangle {
                    id: histCard
                    visible: !modelData.isHeader
                    anchors.fill: parent; radius: 12
                    color: Theme.bgRaised
                    border.width: 1; border.color: rowMa.containsMouse ? Theme.accent : Theme.borderSubtle
                    scale: (rowMa.pressed && !Theme.reducedMotion) ? 0.994 : 1.0
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }

                    readonly property var it: modelData.item || ({})
                    readonly property bool finished: histView.isItemFinished(it)
                    readonly property bool isRemote: !!(it.path && (it.path.indexOf("http://") === 0 || it.path.indexOf("https://") === 0))
                    readonly property int pct: finished ? 100 : Math.min(99, Math.max(0, Math.round((it.progress || 0) * 100)))
                    readonly property string thumbUrl: (it.backdropPath && it.backdropPath.length > 0)
                                                       ? ("file://" + it.backdropPath)
                                                       : ((it.posterPath && it.posterPath.length > 0) ? ("file://" + it.posterPath) : "")

                    MouseArea {
                        id: rowMa
                        z: 0; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: histView.playMedia(histCard.it.path, histCard.finished ? 0 : (histCard.it.resumeSec || 0), false, histCard.it.title || "", histCard.it.sourceId || 0)
                    }

                    Rectangle {
                        id: histThumbBox
                        anchors.left: parent.left; anchors.leftMargin: 12; anchors.verticalCenter: parent.verticalCenter
                        width: 96; height: 54; radius: 8
                        color: Theme.bgSunken
                        border.width: 1; border.color: Theme.borderSubtle

                        RoundedImage {
                            id: histThumbImg
                            anchors.fill: parent; anchors.margins: 1; radius: 7
                            source: histCard.thumbUrl; maxDecodeWidth: 200
                        }
                        Text {
                            visible: !histThumbImg.ready
                            anchors.centerIn: parent
                            text: (histCard.it.title || "L").substring(0, 1).toUpperCase()
                            color: Theme.ink4; font.pixelSize: 18; font.weight: Font.Bold
                        }
                    }

                    Column {
                        anchors.left: histThumbBox.right; anchors.leftMargin: 14; anchors.verticalCenter: parent.verticalCenter
                        width: parent.width - 340
                        spacing: 4
                        Row {
                            width: parent.width; spacing: 8
                            Text {
                                text: histCard.it.title + (histCard.it.seasonEpisode ? (" · " + histCard.it.seasonEpisode) : "")
                                color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium
                                elide: Text.ElideRight; width: Math.min(implicitWidth, parent.width - 120)
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            Rectangle {
                                height: 18; width: srcLbl.implicitWidth + 10; radius: 4
                                color: histCard.isRemote ? "#240ea5e9" : Theme.bgSunken
                                anchors.verticalCenter: parent.verticalCenter
                                Text {
                                    id: srcLbl; anchors.centerIn: parent
                                    text: histCard.isRemote ? "远程流" : "本机"
                                    color: histCard.isRemote ? "#0284c7" : Theme.ink3
                                    font.pixelSize: 10
                                }
                            }
                            Rectangle {
                                visible: histCard.finished
                                height: 18; width: finLbl.implicitWidth + 10; radius: 4
                                color: "#2216a34a"
                                anchors.verticalCenter: parent.verticalCenter
                                Text { id: finLbl; anchors.centerIn: parent; text: "已看完"; color: "#22c55e"; font.pixelSize: 10; font.weight: Font.Medium }
                            }
                        }
                        Row {
                            spacing: 12
                            Text {
                                text: histCard.finished
                                      ? ("总长 " + Theme.formatTime(histCard.it.durationSec))
                                      : ("看到 " + Theme.formatTime(histCard.it.resumeSec) + " / " + Theme.formatTime(histCard.it.durationSec))
                                color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                            }
                            Text { text: histCard.it.lastPlayedAt || ""; color: Theme.ink4; font.family: Theme.fontMono; font.pixelSize: 11 }
                        }
                        Rectangle {
                            width: Math.min(280, parent.width); height: 3; radius: 1.5; color: Theme.bgSunken
                            Rectangle { height: parent.height; radius: 1.5; width: parent.width * (histCard.finished ? 1.0 : Math.min(1.0, histCard.it.progress || 0)); color: histCard.finished ? Theme.badgeOk : Theme.accent }
                        }
                    }

                    Row {
                        z: 5
                        anchors.right: parent.right; anchors.rightMargin: 14; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                        Text {
                            text: histCard.pct + "%"
                            color: histCard.finished ? Theme.badgeOk : Theme.ink3
                            font.family: Theme.fontMono; font.pixelSize: 12; font.weight: Font.Medium
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        IconButton {
                            iconName: histCard.finished ? "refresh" : "play"
                            label: histCard.finished ? "重播" : "继续"
                            compact: true; accentFilled: !histCard.finished; outlined: histCard.finished
                            onClicked: histView.playMedia(histCard.it.path, histCard.finished ? 0 : (histCard.it.resumeSec || 0), false, histCard.it.title || "", histCard.it.sourceId || 0)
                        }
                        IconButton { iconName: "trash"; compact: true; tooltip: "删除记录（可撤销）"; onClicked: histView.deleteHistoryRequested(histCard.it) }
                    }
                }
            }
        }
    }
}
