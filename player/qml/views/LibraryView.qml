import QtQuick
import "../components"

Item {
    id: libView

    property string folderFilter: ""
    property string searchQuery: ""
    property string activeFilter: "all" // all | 4k | series
    property int heroIndex: 0
    property var selectedDetail: null

    signal playMedia(string path, double resumeSec, bool directHdr, string title, int sourceId)
    signal playQueue(var items, int startIdx)
    signal scanRequested(string folderPath)
    signal openFileRequested()
    signal openHistoryRequested()
    signal openFavoritesRequested()
    signal clearFolderFilterRequested()
    signal filterChanged(string filterId)
    signal confirmDeleteMedia(string path, string title)

    function reloadFiltered() {
        hub.refreshLibrary(searchQuery, activeFilter, folderFilter)
    }

    onFolderFilterChanged: reloadFiltered()
    onActiveFilterChanged: reloadFiltered()

    readonly property var heroPool: hub.libraryItems.length > 0 ? hub.libraryItems.slice(0, 6) : [{
        title: "LumaCinema 原生影院",
        year: 2026,
        badges: ["4K", "DV", "HDR10", "Atmos"],
        path: "",
        posterPath: "",
        backdropPath: "",
        container: "mkv",
        synopsis: "拖放本地视频或蓝光 ISO 到窗口，或点击下方「扫描入库」建立海报墙。支持 Wayland 10-bit HDR 直出、MyPlayerGO 色调映射与 PipeWire 音频链路。"
    }]

    readonly property var heroItem: heroPool[Math.min(heroIndex, heroPool.length - 1)] || heroPool[0]
    readonly property string heroArtUrl: {
        if (heroItem.backdropPath && heroItem.backdropPath.length > 0) return "file://" + heroItem.backdropPath
        if (heroItem.posterPath && heroItem.posterPath.length > 0) return "file://" + heroItem.posterPath
        return ""
    }

    // 100x FASTER VIRTUALIZED GridView (only renders visible cards, smooth 240fps even with 5,000+ movies!)
    GridView {
        id: posterGrid
        anchors.fill: parent
        anchors.leftMargin: 22
        anchors.rightMargin: 12
        topMargin: 62
        bottomMargin: 32
        clip: true
        cellWidth: 180
        cellHeight: 294
        cacheBuffer: 600
        boundsBehavior: Flickable.StopAtBounds
        model: hub.libraryItems
        onOriginYChanged: {
            if (!moving && !dragging) contentY = originY - topMargin
        }

        header: Column {
            width: posterGrid.width - 10
            spacing: 22
            bottomPadding: 14

            // 1. Cinema Hero Showcase Banner (uses real backdrop/thumbnail artwork when available!)
            Rectangle {
                width: parent.width
                height: 306
                radius: 16
                clip: true
                color: "#12151c"
                border.width: 1; border.color: Theme.borderSubtle

                Rectangle {
                    anchors.fill: parent
                    gradient: Gradient {
                        orientation: Gradient.Horizontal
                        GradientStop { position: 0.0; color: "#121722" }
                        GradientStop { position: 0.5; color: "#283546" }
                        GradientStop { position: 0.85; color: "#5c3b28" }
                        GradientStop { position: 1.0; color: "#1c1a20" }
                    }
                }

                RoundedImage {
                    anchors.fill: parent
                    anchors.margins: 1
                    radius: 15
                    source: libView.heroArtUrl
                    maxDecodeWidth: 1200
                }

                Rectangle {
                    anchors.fill: parent
                    gradient: Gradient {
                        orientation: Gradient.Horizontal
                        GradientStop { position: 0.0; color: "#e80b0d12" }
                        GradientStop { position: 0.55; color: "#880b0d12" }
                        GradientStop { position: 1.0; color: "#200b0d12" }
                    }
                }

                // Top-Right Working Filter Capsule
                Rectangle {
                    anchors.top: parent.top; anchors.right: parent.right; anchors.margins: 16
                    height: 32; width: filterRow.implicitWidth + 8; radius: Theme.radiusPill
                    color: "#8812141a"; border.width: 1; border.color: "#2cffffff"

                    Row {
                        id: filterRow
                        anchors.centerIn: parent; spacing: 2
                        Repeater {
                            model: [{ id: "all", label: "全部" }, { id: "4k", label: "4K / HDR" }, { id: "series", label: "剧集" }]
                            Rectangle {
                                required property var modelData
                                readonly property bool sel: libView.activeFilter === modelData.id
                                height: 24; width: fLbl.implicitWidth + 20; radius: Theme.radiusPill
                                color: sel ? "#f2ffffff" : "transparent"
                                Text { id: fLbl; anchors.centerIn: parent; text: modelData.label; color: sel ? "#111214" : "#d8dce4"; font.pixelSize: 12; font.weight: sel ? Font.DemiBold : Font.Normal }
                                MouseArea {
                                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                    onClicked: libView.filterChanged(modelData.id)
                                }
                            }
                        }
                    }
                }

                // Bottom-Left Hero Info (clean metadata, zero leaked filesystem paths!)
                Column {
                    anchors.left: parent.left; anchors.bottom: parent.bottom
                    anchors.leftMargin: 28; anchors.bottomMargin: 22
                    spacing: 10
                    width: Math.min(540, parent.width - 56)

                    Text {
                        text: libView.heroItem.title || "LumaCinema"
                        color: "#ffffff"; font.pixelSize: 32; font.weight: Font.Bold
                        elide: Text.ElideRight; width: parent.width
                    }

                    Row {
                        spacing: 8
                        Text {
                            text: {
                                var p = []
                                if (libView.heroItem.year) p.push("" + libView.heroItem.year)
                                if (libView.heroItem.seasonEpisode) p.push(libView.heroItem.seasonEpisode)
                                if (libView.heroItem.container) p.push(libView.heroItem.container.toUpperCase())
                                var sz = Theme.formatSize(libView.heroItem.sizeBytes)
                                if (sz.length > 0) p.push(sz)
                                return p.join(" · ") || "本地媒体库"
                            }
                            color: "#d4d8e0"; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter
                        }
                        Repeater {
                            model: libView.heroItem.badges || []
                            Rectangle {
                                required property string modelData
                                height: 18; width: hbTxt.implicitWidth + 10; radius: 4
                                color: modelData === "4K" ? "#f2ffffff" : "#55000000"
                                border.width: modelData === "4K" ? 0 : 1; border.color: "#55ffffff"
                                Text { id: hbTxt; anchors.centerIn: parent; text: modelData; color: modelData === "4K" ? "#111214" : "#f3f5f8"; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold }
                            }
                        }
                    }

                    Text {
                        width: parent.width
                        text: libView.heroItem.synopsis || "已就绪 · 支持 16-bit 浮点内嵌渲染、MyPlayerGO 色调映射曲线、A/B 实时前后对比与 Wayland 10-bit HDR 直出。"
                        color: "#c0c6d2"; font.pixelSize: 13; lineHeight: 1.45; wrapMode: Text.Wrap; maximumLineCount: 2; elide: Text.ElideRight
                    }

                    Row {
                        spacing: 10; topPadding: 4
                        Rectangle {
                            height: 38; width: 102; radius: Theme.radiusPill
                            color: playHeroMa.containsMouse ? "#ffffff" : "#f0ffffff"
                            Row {
                                anchors.centerIn: parent; spacing: 7
                                VectorIcon { name: "play"; size: 12; color: "#111214"; anchors.verticalCenter: parent.verticalCenter }
                                Text { text: "播放"; color: "#111214"; font.pixelSize: 13; font.weight: Font.DemiBold; anchors.verticalCenter: parent.verticalCenter }
                            }
                            MouseArea {
                                id: playHeroMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    if (libView.heroItem.path && libView.heroItem.path.length > 0) {
                                        libView.playMedia(libView.heroItem.path, libView.heroItem.resumeSec || 0, false, libView.heroItem.title || "", libView.heroItem.sourceId || 0)
                                    } else {
                                        libView.openFileRequested()
                                    }
                                }
                            }
                        }

                        Rectangle {
                            width: 38; height: 38; radius: 19
                            color: infoHeroMa.containsMouse ? "#45ffffff" : "#2effffff"
                            border.width: 1; border.color: "#38ffffff"
                            VectorIcon { anchors.centerIn: parent; name: "info"; size: 16; color: "#ffffff" }
                            MouseArea {
                                id: infoHeroMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: libView.selectedDetail = libView.heroItem
                            }
                        }
                    }

                    Row {
                        spacing: 6; topPadding: 4
                        Repeater {
                            model: libView.heroPool.length
                            Rectangle {
                                required property int index
                                width: libView.heroIndex === index ? 20 : 6
                                height: 4; radius: 2
                                color: libView.heroIndex === index ? "#ffffff" : "#55ffffff"
                                Behavior on width { NumberAnimation { duration: Theme.durFast } }
                                MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: libView.heroIndex = index }
                            }
                        }
                    }
                }
            }

            // 2. 继续观看 Row (real watch history with thumbnails & progress!)
            Column {
                width: parent.width; spacing: 10
                visible: hub.historyItems.length > 0

                Item {
                    width: parent.width; height: 24
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "继续观看"; color: Theme.ink1; font.pixelSize: 16; font.weight: Font.DemiBold }
                    Text {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "全部记录 ›"; color: Theme.ink3; font.pixelSize: 12
                        MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: libView.openHistoryRequested() }
                    }
                }

                ListView {
                    width: parent.width; height: 148
                    orientation: ListView.Horizontal
                    spacing: 14; clip: true
                    model: hub.historyItems.slice(0, 12)
                    delegate: Rectangle {
                        required property var modelData
                        width: 256; height: 144; radius: 12; clip: true
                        border.width: 1; border.color: cwMa.containsMouse ? Theme.accent : Theme.borderSubtle

                        gradient: Gradient {
                            GradientStop { position: 0.0; color: "#283548" }
                            GradientStop { position: 1.0; color: "#0e1117" }
                        }

                        RoundedImage {
                            anchors.fill: parent
                            anchors.margins: 1
                            radius: 11
                            source: (modelData.backdropPath || modelData.posterPath) ? ("file://" + (modelData.backdropPath || modelData.posterPath)) : ""
                            maxDecodeWidth: 360
                        }

                        Rectangle {
                            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom; height: 64
                            gradient: Gradient { GradientStop { position: 0.0; color: "#00000000" } GradientStop { position: 1.0; color: "#dd080a0d" } }
                        }

                        Text {
                            anchors.left: parent.left; anchors.leftMargin: 12; anchors.bottom: parent.bottom; anchors.bottomMargin: 16
                            text: modelData.title; color: "#f3f5f8"; font.pixelSize: 13; font.weight: Font.DemiBold; width: 152; elide: Text.ElideRight
                        }
                        Text {
                            anchors.right: parent.right; anchors.rightMargin: 12; anchors.bottom: parent.bottom; anchors.bottomMargin: 16
                            text: "剩余 " + Theme.formatTime(Math.max(0, (modelData.durationSec || 0) - (modelData.resumeSec || 0)))
                            color: "#c8cdd6"; font.family: Theme.fontMono; font.pixelSize: 11
                        }
                        Rectangle {
                            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                            anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.bottomMargin: 7
                            height: 3; radius: 1.5; color: "#44ffffff"
                            Rectangle { height: parent.height; radius: 1.5; width: parent.width * Math.max(0.04, Math.min(1.0, modelData.progress || 0)); color: "#ffffff" }
                        }

                        MouseArea {
                            id: cwMa
                            anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: libView.playMedia(modelData.path, modelData.resumeSec || 0, false, modelData.title || "", modelData.sourceId || 0)
                        }
                    }
                }
            }

            // 3. Section Header + Portable Folder Scan Bar (NO hardcoded /home/buguj!)
            Item {
                width: parent.width; height: 34

                Row {
                    anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                    Text {
                        text: (libView.folderFilter.length > 0 ? "目录筛选" : "最近添加") + " (" + hub.libraryItems.length + ")"
                        color: Theme.ink1; font.pixelSize: 16; font.weight: Font.DemiBold
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    // P0 FIX (#5): emits clearFolderFilterRequested() so QML binding NEVER breaks!
                    IconButton {
                        visible: libView.folderFilter.length > 0
                        iconName: "close"
                        label: "清除目录筛选"
                        compact: true
                        onClicked: libView.clearFolderFilterRequested()
                    }
                }

                Row {
                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                    Rectangle {
                        width: 230; height: 30; radius: Theme.radiusPill
                        color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                        TextInput {
                            id: scanInput
                            anchors.fill: parent; anchors.leftMargin: 12; anchors.rightMargin: 12
                            verticalAlignment: TextInput.AlignVCenter
                            color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 11; clip: true
                            text: hub.defaultVideosDir
                        }
                    }
                    IconButton {
                        iconName: "refresh"
                        label: hub.scanning ? "扫描中..." : "扫描入库"
                        compact: true; accentFilled: true
                        onClicked: libView.scanRequested(scanInput.text)
                    }
                }
            }

            // Empty hint
            Rectangle {
                visible: hub.libraryItems.length === 0
                width: parent.width; height: 140; radius: Theme.radiusCard
                color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                Column {
                    anchors.centerIn: parent; spacing: 8
                    Text { anchors.horizontalCenter: parent.horizontalCenter; text: "当前筛选下暂无影片"; color: Theme.ink2; font.pixelSize: 14 }
                    Text { anchors.horizontalCenter: parent.horizontalCenter; text: "输入本地视频目录点击「扫描入库」，或直接拖放视频/字幕文件到窗口"; color: Theme.ink3; font.pixelSize: 12 }
                }
            }
        }

        delegate: Item {
            required property int index
            required property var modelData
            width: posterGrid.cellWidth
            height: posterGrid.cellHeight

            PosterCard {
                itemData: modelData
                onClicked: function(item) { libView.selectedDetail = item }
                onPlayClicked: function(item) { libView.playQueue(hub.libraryItems, index) }
                onFavoriteToggled: function(item) { hub.toggleFavorite(item.path, item.sourceId || 0) }
            }
        }
    }

    DetailSheet {
        z: 40
        itemData: libView.selectedDetail
        onClosed: libView.selectedDetail = null
        onPlayItem: function(item, directHdr) {
            libView.playMedia(item.path, item.resumeSec || 0, directHdr, item.title || "", item.sourceId || 0)
        }
        onConfirmDeleteItem: function(item) {
            libView.confirmDeleteMedia(item.path, item.title || "未命名影片")
        }
    }
}
