pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema
import QtQuick.Layouts

// LumaCinema v0.6 — Cinema Atelier Playback Chronicle (HistoryView)
// Full-bleed darkroom header, spring-gliding status segmented control,
// widescreen film stills matching 放映厅, and smooth hover lift choreography.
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
        var src = Hub.historyItems || []
        var q = searchFilter.trim().toLowerCase()
        var out = []
        for (let i = 0; i < src.length; ++i) {
            let it = src[i]
            let fin = isItemFinished(it)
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
        for (let i = 0; i < filteredItems.length; ++i) {
            let it = filteredItems[i]
            let b = bucketFor(it.lastPlayedAt)
            if (b !== lastBucket) {
                out.push({ isHeader: true, headerTitle: b })
                lastBucket = b
            }
            out.push({ isHeader: false, item: it })
        }
        return out
    }

    readonly property string latestHistBackdrop: {
        var src = Hub.historyItems || []
        for (let i = 0; i < src.length; ++i) {
            if (src[i].backdropPath && src[i].backdropPath.length > 0) return "file://" + src[i].backdropPath
            if (src[i].posterPath && src[i].posterPath.length > 0) return "file://" + src[i].posterPath
        }
        return ""
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        AtelierPageHeader {
            Layout.fillWidth: true
            eyebrow: ""
            title: "播放记录"
            subtitle: Hub.historyItems.length > 0
                      ? ("共 " + histView.filteredItems.length + " 条记录，自动保存断点时间码")
                      : "播放本地或远程影片后自动记录断点时间码"
            accentTint: "#3f4c63"
            backdropUrl: histView.latestHistBackdrop
            sidePadding: 28

            IconButton {
                visible: Hub.historyItems.length > 0
                iconName: "trash"; label: "清空记录"; compact: true; onDarkSurface: Theme.darkMode; outlined: true
                onClicked: histView.confirmClearHistory()
            }

            bottomContent: [
                SegmentedControl {
                    width: 244
                    height: 32
                    onDarkSurface: Theme.darkMode
                    currentValue: histView.statusFilter
                    options: [
                        { value: "all",      label: "全部" },
                        { value: "watching", label: "未看完" },
                        { value: "finished", label: "已看完" }
                    ]
                    onSelected: function(v) { histView.statusFilter = v }
                },
                Rectangle {
                    visible: Hub.historyItems.length > 0
                    width: 200; height: 32; radius: 16
                    color: Theme.darkMode ? "#22ffffff" : "#ffffff"; border.width: 1
                    border.color: histSearch.activeFocus
                                  ? (Theme.darkMode ? "#90ffffff" : Theme.accent)
                                  : (Theme.darkMode ? "#26ffffff" : Theme.borderSubtle)
                    Row {
                        anchors.fill: parent; anchors.leftMargin: 12; anchors.rightMargin: 12; spacing: 8
                        VectorIcon { name: "search"; size: 12; color: Theme.darkMode ? "#cfd4de" : Theme.ink3; anchors.verticalCenter: parent.verticalCenter }
                        TextInput {
                            id: histSearch
                            width: parent.width - 24; anchors.verticalCenter: parent.verticalCenter
                            color: Theme.darkMode ? "#f5f4f0" : Theme.ink1; font.pixelSize: 12; clip: true
                            activeFocusOnTab: true
                            Accessible.role: Accessible.EditableText
                            Accessible.name: "筛选播放记录"
                            onTextChanged: histView.searchFilter = text
                            Text { visible: histSearch.text.length === 0; text: "筛选记录"; color: Theme.darkMode ? "#9ba3b2" : Theme.ink3; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                        }
                    }
                }
            ]
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: 28
            Layout.rightMargin: 28
            Layout.topMargin: 16
            Layout.bottomMargin: 20

            Rectangle {
                visible: histView.filteredItems.length === 0
                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                height: 172; radius: 14
                color: Theme.darkMode ? "#8812151b" : Theme.bgRaised
                border.width: 1; border.color: Theme.borderSubtle
                Column {
                    anchors.centerIn: parent; spacing: 8
                    VectorIcon { anchors.horizontalCenter: parent.horizontalCenter; name: "clock"; size: 28; color: Theme.ink3 }
                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        text: Hub.historyItems.length === 0 ? "暂无播放记录" : "当前筛选下无匹配记录"
                        color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold
                    }
                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        text: "播放任意本地或远程影片后，将自动记录断点时间码。"
                        color: Theme.ink3; font.pixelSize: 12
                    }
                }
            }

            ListView {
                visible: histView.filteredItems.length > 0
                anchors.fill: parent
                spacing: 8
                clip: true
                highlightFollowsCurrentItem: false
                highlightResizeDuration: 0
                highlightMoveDuration: 0
                boundsBehavior: Flickable.StopAtBounds
                model: histView.flatModel

                delegate: Item {
                    id: itemObj187
                    required property var modelData
                    width: ListView.view.width
                    height: modelData.isHeader ? 28 : 84

                    // Time Bucket Marker
                    Row {
                        visible: !!itemObj187.modelData.isHeader
                        anchors.left: parent.left; anchors.bottom: parent.bottom; anchors.bottomMargin: 4
                        spacing: 8
                        Text {
                            text: itemObj187.modelData.headerTitle || ""
                            color: Theme.ink2; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.DemiBold
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Rectangle {
                            width: 48; height: 1; color: Theme.borderSubtle
                            anchors.verticalCenter: parent.verticalCenter
                        }
                    }

                    Rectangle {
                        id: histCard
                        visible: !itemObj187.modelData.isHeader
                        anchors.fill: parent; radius: 12
                        color: rowMa.containsMouse
                               ? (Theme.darkMode ? "#1b1f29" : Theme.bgRaised)
                               : (Theme.darkMode ? "#cc13161c" : Theme.bgRaised)
                        border.width: 1
                        border.color: rowMa.containsMouse
                                      ? (Theme.darkMode ? "#52ffffff" : Theme.accent)
                                      : Theme.borderSubtle
                        scale: (rowMa.pressed && !Theme.reducedMotion) ? 0.992 : 1.0
                        transform: Translate {
                            y: (rowMa.containsMouse && !rowMa.pressed && !Theme.reducedMotion) ? -2 : 0
                            Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 150; easing.type: Easing.OutCubic } }
                        }
                        Behavior on color { ColorAnimation { duration: Theme.durFast } }
                        Behavior on border.color { ColorAnimation { duration: Theme.durFast } }
                        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }

                        readonly property var it: itemObj187.modelData.item || ({})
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

                        // 16:9 Cinema Still Frame with Hover Play Emblem
                        Rectangle {
                            id: histThumbBox
                            anchors.left: parent.left; anchors.leftMargin: 12; anchors.verticalCenter: parent.verticalCenter
                            width: 118; height: 66; radius: 8
                            color: Theme.bgSunken
                            border.width: 1; border.color: Theme.borderSubtle
                            clip: true

                            RoundedImage {
                                id: histThumbImg
                                anchors.fill: parent; anchors.margins: 1; radius: 7
                                source: histCard.thumbUrl; maxDecodeWidth: 260
                            }
                            Text {
                                visible: !histThumbImg.ready
                                anchors.centerIn: parent
                                text: (histCard.it.title || "L").substring(0, 1).toUpperCase()
                                color: Theme.ink4; font.pixelSize: 20; font.weight: Font.Bold
                            }
                            Rectangle {
                                anchors.centerIn: parent; width: 30; height: 30; radius: 15
                                color: "#dc090a0c"; border.width: 1; border.color: "#52ffffff"
                                opacity: rowMa.containsMouse ? 1.0 : 0.0
                                scale: rowMa.containsMouse ? 1.0 : 0.85
                                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }
                                Behavior on scale { enabled: !Theme.reducedMotion; SpringAnimation { spring: 6.0; damping: 0.45 } }
                                VectorIcon { anchors.centerIn: parent; name: "play"; size: 11; color: "#ffffff" }
                            }
                            // 2px optical hairline progress at bottom of still
                            Rectangle {
                                anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom; height: 2
                                color: "#55000000"
                                Rectangle {
                                    height: parent.height
                                    width: parent.width * (histCard.finished ? 1.0 : Math.min(1.0, histCard.it.progress || 0))
                                    color: histCard.finished ? "#34d399" : "#f5f4f0"
                                }
                            }
                        }

                        Column {
                            anchors.left: histThumbBox.right; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                            width: Math.max(140, parent.width - 340)
                            spacing: 4
                            Row {
                                width: parent.width; spacing: 8
                                Text {
                                    text: histCard.it.title + (histCard.it.seasonEpisode ? (" · " + histCard.it.seasonEpisode) : "")
                                    color: Theme.ink1; font.family: Theme.fontSans; font.pixelSize: 14; font.weight: Font.DemiBold
                                    elide: Text.ElideRight; width: Math.min(implicitWidth, parent.width - 130)
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                                Rectangle {
                                    height: 20; width: srcLbl.implicitWidth + 12; radius: 4
                                    color: histCard.isRemote ? "#240ea5e9" : Theme.bgSunken
                                    anchors.verticalCenter: parent.verticalCenter
                                    Text { id: srcLbl; anchors.centerIn: parent; text: histCard.isRemote ? "远程" : "本地"; color: histCard.isRemote ? "#38bdf8" : Theme.ink3; font.family: Theme.fontSans; font.pixelSize: 10; font.weight: Font.Medium }
                                }
                                Rectangle {
                                    visible: histCard.finished
                                    height: 20; width: finLbl.implicitWidth + 12; radius: 4
                                    color: "#2216a34a"
                                    anchors.verticalCenter: parent.verticalCenter
                                    Text { id: finLbl; anchors.centerIn: parent; text: "已看完"; color: "#34d399"; font.pixelSize: 10; font.weight: Font.Medium }
                                }
                            }
                            Row {
                                spacing: 12
                                Text {
                                    readonly property string endClock: !histCard.finished ? Theme.formatEndsAt(histCard.it.durationSec || 0, histCard.it.resumeSec || 0) : ""
                                    text: histCard.finished
                                          ? ("总长 " + Theme.formatTime(histCard.it.durationSec))
                                          : ("看到 " + Theme.formatTime(histCard.it.resumeSec) + " / " + Theme.formatTime(histCard.it.durationSec)
                                             + (endClock.length > 0 ? (" · " + endClock + " 播完") : ""))
                                    color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 11
                                }
                                Text { text: histCard.it.lastPlayedAt || ""; color: Theme.ink4; font.family: Theme.fontMono; font.pixelSize: 11 }
                            }
                        }

                        Row {
                            z: 5
                            anchors.right: parent.right; anchors.rightMargin: 14; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                            Text {
                                text: histCard.pct + "%"
                                color: histCard.finished ? "#34d399" : Theme.ink3
                                font.family: Theme.fontMono; font.pixelSize: 12; font.weight: Font.DemiBold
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
}
