pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Rich Media & Grouped-Series Detail Sheet with "Ends At HH:MM", Watched Toggle, Episode Picker & File Actions
Item {
    id: modal
    anchors.fill: parent
    readonly property bool isOpen: itemData !== null
    opacity: isOpen ? 1.0 : 0.0
    visible: opacity > 0.01
    enabled: isOpen
    Accessible.role: Accessible.Dialog
    Accessible.name: displayItem ? (displayItem.title || "影片详情") : "影片详情"
    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: modal.isOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }

    property var itemData: null
    property var displayItem: null
    property bool localFav: false
    property bool localWatched: false
    property int batchWatchedOverride: -1 // -1 = use per-ep isWatched, 0 = unwatched, 1 = watched
    property string lastDetailPath: ""
    onItemDataChanged: {
        if (itemData !== null) {
            displayItem = itemData
            const pathKey = String(itemData.path || "")
            // Details arrive asynchronously for the same selected item; keep local toggle state and shelf.
            if (pathKey.length > 0 && pathKey === lastDetailPath) return
            lastDetailPath = pathKey
            localFav = !!itemData.isFavorite
            localWatched = !!itemData.isWatched
            batchWatchedOverride = -1
            if (itemData.accentColor && /^#[0-9a-fA-F]{6}$/.test(itemData.accentColor)) {
                Hub.fetchSimilarColorFilms(itemData.path || "", itemData.accentColor, 5)
            } else {
                Hub.clearSimilarColorFilms()
            }
        }
    }
    onVisibleChanged: {
        if (!visible && itemData === null) {
            displayItem = null
            lastDetailPath = ""
        }
    }

    signal closed()
    signal playItem(var item, bool directHdr)
    signal playEpisodeQueue(var episodes, int startIdx)
    signal confirmDeleteItem(var item)

    readonly property var activeItem: itemData !== null ? itemData : displayItem
    readonly property var episodeList: (activeItem && activeItem.episodes && activeItem.episodes.length > 1) ? activeItem.episodes : []
    readonly property string artUrl: {
        if (!activeItem) return ""
        if (activeItem.posterPath && activeItem.posterPath.length > 0) return "file://" + activeItem.posterPath
        if (activeItem.backdropPath && activeItem.backdropPath.length > 0) return "file://" + activeItem.backdropPath
        return ""
    }
    readonly property string endsAtText: (!localWatched && activeItem && (activeItem.durationSec || 0) > 60)
                                         ? Theme.formatEndsAt(activeItem.durationSec, activeItem.resumeSec || 0) : ""
    readonly property string creditsLine: {
        if (!activeItem) return ""
        var fmtList = function(v) {
            if (Array.isArray(v)) return v.filter(function(x) { return String(x).trim().length > 0 }).join(" / ")
            return String(v || "").replace(/,(\S)/g, " / $1").trim()
        }
        var parts = []
        var g = fmtList(activeItem.genres)
        if (g.length > 0) parts.push("类型: " + g)
        if (activeItem.director && String(activeItem.director).trim().length > 0) parts.push("导演: " + String(activeItem.director).trim())
        if (activeItem.studio && String(activeItem.studio).trim().length > 0) parts.push("制片: " + String(activeItem.studio).trim())
        var a = fmtList(activeItem.actors)
        if (a.length > 0) parts.push("主演: " + a)
        return parts.join(" · ")
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.darkMode ? "#b806080b" : "#7814161c"
        MouseArea { anchors.fill: parent; enabled: modal.isOpen; onClicked: modal.closed() }
    }

    Rectangle {
        id: sheetCard
        anchors.centerIn: parent
        width: Math.min(700, parent.width - 56)
        height: Math.min(parent.height - 64, outerCol.implicitHeight + 52)
        radius: 18
        clip: true
        color: Theme.darkMode ? "#f011141a" : Theme.bgRaised
        border.width: 1
        border.color: Theme.darkMode ? "#34ffffff" : Theme.borderStrong
        scale: modal.isOpen ? 1.0 : 0.96
        transform: Translate {
            y: modal.isOpen ? 0 : (Theme.reducedMotion ? 0 : 12)
            Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: modal.isOpen ? 180 : 120; easing.type: modal.isOpen ? Easing.OutQuint : Easing.OutCubic } }
        }
        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: modal.isOpen ? 180 : 120; easing.type: modal.isOpen ? Easing.OutQuint : Easing.OutCubic } }

        // Atmospheric Cinema Backdrop Wash at top of DetailSheet (matches 放映厅 visual DNA!)
        Image {
            visible: modal.activeItem && ((modal.activeItem.backdropPath && modal.activeItem.backdropPath.length > 0) || modal.artUrl.length > 0)
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            height: 210
            source: modal.activeItem
                    ? ((modal.activeItem.backdropPath && modal.activeItem.backdropPath.length > 0)
                       ? ("file://" + modal.activeItem.backdropPath) : modal.artUrl)
                    : ""
            sourceSize.width: 720
            fillMode: Image.PreserveAspectCrop
            asynchronous: true; cache: true; smooth: true
            opacity: status === Image.Ready ? (Theme.darkMode ? 0.28 : 0.14) : 0.0
            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 360; easing.type: Easing.OutQuint } }
        }
        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            height: 212
            gradient: Gradient {
                GradientStop { position: 0.0; color: "transparent" }
                GradientStop { position: 0.65; color: Theme.darkMode ? "#d811141a" : "#d8faf9f5" }
                GradientStop { position: 1.0; color: Theme.darkMode ? "#ff11141a" : Theme.bgRaised }
            }
        }
        // Top optical catch-light hairline
        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.leftMargin: 24; anchors.rightMargin: 24; anchors.topMargin: 1
            height: 1; color: Theme.darkMode ? "#36ffffff" : "#60ffffff"
        }

        MouseArea { anchors.fill: parent }

        Flickable {
            anchors.fill: parent
            anchors.margins: 24
            contentWidth: width
            contentHeight: outerCol.implicitHeight
            clip: true
            boundsBehavior: Flickable.StopAtBounds

            Column {
                id: outerCol
                width: parent.width
                spacing: 16

                Row {
                    width: parent.width
                    spacing: 18

                    Rectangle {
                        visible: modal.artUrl.length > 0
                        width: 124; height: 180; radius: 12
                        color: Theme.bgSunken
                        border.width: 1; border.color: Theme.borderSubtle
                        RoundedImage {
                            anchors.fill: parent
                            anchors.margins: 1
                            radius: 11
                            source: modal.artUrl
                            maxDecodeWidth: 320
                        }
                    }

                    Column {
                        width: parent.width - (modal.artUrl.length > 0 ? 142 : 0)
                        spacing: 10

                        Row {
                            width: parent.width
                            Text {
                                text: modal.activeItem ? (modal.activeItem.title || "Untitled") : ""
                                color: Theme.ink1
                                font.family: Theme.fontSans; font.pixelSize: 20; font.weight: Font.Bold
                                width: parent.width - 36; elide: Text.ElideRight
                            }
                            IconButton { iconName: "close"; compact: true; tooltip: "关闭 (Esc)"; onClicked: modal.closed() }
                        }

                        // Metadata strip: Year · Container · Size · Duration · Ends At HH:MM
                        Text {
                            width: parent.width; wrapMode: Text.Wrap
                            color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 11
                            text: {
                                if (!modal.activeItem) return ""
                                var p = []
                                if (modal.activeItem.year) p.push(String(modal.activeItem.year))
                                if (modal.episodeList.length > 1) p.push("共 " + modal.episodeList.length + " 集")
                                else if (modal.activeItem.seasonEpisode) p.push(modal.activeItem.seasonEpisode)
                                if (modal.activeItem.container) p.push(modal.activeItem.container.toUpperCase())
                                var sz = Theme.formatSize(modal.activeItem.sizeBytes)
                                if (sz.length > 0) p.push(sz)
                                if ((modal.activeItem.durationSec || 0) > 60) p.push(Theme.formatTime(modal.activeItem.durationSec))
                                if (modal.endsAtText.length > 0) p.push("预计 " + modal.endsAtText + " 看完")
                                return p.join(" · ")
                            }
                        }

                        Flow {
                            width: parent.width; spacing: 6
                            Rectangle {
                                visible: !!(modal.activeItem && (modal.activeItem.rating || 0) > 0.05)
                                height: 22; width: rateTxt.implicitWidth + 14; radius: 6
                                color: "#22f59e0b"; border.width: 1; border.color: "#66f59e0b"
                                Text {
                                    id: rateTxt; anchors.centerIn: parent
                                    text: "★ " + Number((modal.activeItem && modal.activeItem.rating) || 0).toFixed(1)
                                    color: Theme.badgeHdr; font.pixelSize: 11; font.family: Theme.fontMono; font.weight: Font.Bold
                                }
                            }
                            Repeater {
                                model: modal.activeItem ? (modal.activeItem.badges || []) : []
                                Rectangle {
                                    id: badgeChip
                                    required property string modelData
                                    height: 22; width: bt.implicitWidth + 14; radius: 6
                                    color: Theme.bgSunken; border.width: 1; border.color: Theme.borderSubtle
                                    Text { id: bt; anchors.centerIn: parent; text: badgeChip.modelData; color: Theme.ink1; font.pixelSize: 11; font.family: Theme.fontMono }
                                }
                            }
                        }

                        Text {
                            visible: modal.creditsLine.length > 0
                            width: parent.width
                            text: modal.creditsLine
                            color: Theme.ink3
                            font.family: Theme.fontSans; font.pixelSize: 11; lineHeight: 1.4
                            wrapMode: Text.Wrap; maximumLineCount: 2; elide: Text.ElideRight
                        }

                        Text {
                            visible: !!(modal.activeItem && modal.activeItem.overview && modal.activeItem.overview.length > 0)
                            width: parent.width
                            text: (modal.activeItem && modal.activeItem.overview) ? modal.activeItem.overview : ""
                            color: Theme.ink2
                            font.family: Theme.fontSans; font.pixelSize: 12; lineHeight: 1.5
                            wrapMode: Text.Wrap; maximumLineCount: 4; elide: Text.ElideRight
                        }

                        Text {
                            width: parent.width
                            text: modal.activeItem ? (modal.activeItem.path || "未关联本地文件") : ""
                            color: Theme.ink3; font.pixelSize: 11; font.family: Theme.fontMono
                            wrapMode: Text.WrapAnywhere
                        }

                        Flow {
                            width: parent.width; spacing: 8
                            IconButton {
                                iconName: "play"
                                label: (modal.activeItem && (modal.activeItem.resumeSec || 0) > 5 && !modal.localWatched) ? ("继续播放 (" + Theme.formatTime(modal.activeItem.resumeSec) + ")") : "立即播放"
                                accentFilled: true
                                onClicked: {
                                    var item = modal.activeItem
                                    var eps = modal.episodeList
                                    modal.closed()
                                    if (eps.length > 1) modal.playEpisodeQueue(eps, 0)
                                    else if (item && item.path) modal.playItem(item, false)
                                }
                            }
                            IconButton {
                                iconName: "sparkles"
                                label: Desktop.isWayland ? "Wayland HDR 直出" : "Vulkan 独立直出"
                                onClicked: {
                                    var item = modal.activeItem
                                    modal.closed()
                                    if (item && item.path) modal.playItem(item, true)
                                }
                            }
                            IconButton {
                                iconName: "heart"
                                label: modal.localFav ? (modal.episodeList.length > 1 ? "已收藏全集" : "已收藏") : (modal.episodeList.length > 1 ? "收藏全集" : "收藏")
                                active: modal.localFav
                                onClicked: {
                                    if (modal.episodeList.length > 1) {
                                        let targetFav = !modal.localFav
                                        modal.localFav = targetFav
                                        let favPaths = []
                                        let sid = modal.activeItem ? (modal.activeItem.sourceId || 0) : 0
                                        for (let i = 0; i < modal.episodeList.length; ++i) {
                                            let ep = modal.episodeList[i]
                                            if (ep && ep.path) {
                                                favPaths.push(ep.path)
                                                if (!sid && ep.sourceId) sid = ep.sourceId
                                            }
                                        }
                                        if (favPaths.length > 0) Hub.setFavoriteBatch(favPaths, targetFav, sid)
                                    } else if (modal.activeItem && modal.activeItem.path) {
                                        modal.localFav = !modal.localFav
                                        Hub.toggleFavorite(modal.activeItem.path, modal.activeItem.sourceId || 0)
                                    }
                                }
                            }
                            IconButton {
                                iconName: "check"
                                label: modal.localWatched ? (modal.episodeList.length > 1 ? "全集已看" : "已看") : (modal.episodeList.length > 1 ? "全集标为已看" : "标为已看")
                                active: modal.localWatched
                                onClicked: {
                                    if (modal.episodeList.length > 1) {
                                        let targetW = !modal.localWatched
                                        modal.localWatched = targetW
                                        modal.batchWatchedOverride = targetW ? 1 : 0
                                        let wPaths = []
                                        for (let j = 0; j < modal.episodeList.length; ++j) {
                                            let ep2 = modal.episodeList[j]
                                            if (ep2 && ep2.path) wPaths.push(ep2.path)
                                        }
                                        if (wPaths.length > 0) Hub.setWatchedBatch(wPaths, targetW)
                                    } else if (modal.activeItem && modal.activeItem.path) {
                                        modal.localWatched = !modal.localWatched
                                        Hub.toggleWatched(modal.activeItem.path)
                                    }
                                }
                            }
                            IconButton {
                                visible: !!(modal.activeItem && modal.activeItem.path && modal.activeItem.path.indexOf("://") < 0)
                                iconName: "external"
                                label: "打开目录"
                                onClicked: Desktop.revealInFileManager(modal.activeItem.path)
                            }
                            IconButton {
                                visible: !!(modal.activeItem && modal.activeItem.path)
                                iconName: "copy"
                                label: "复制路径"
                                onClicked: {
                                    Desktop.copyText(modal.activeItem.path, "文件路径已复制到剪贴板")
                                }
                            }
                            IconButton {
                                iconName: "trash"
                                label: "移出片库"
                                onClicked: {
                                    var item = modal.activeItem
                                    modal.closed()
                                    if (item && item.path) modal.confirmDeleteItem(item)
                                }
                            }
                        }
                    }
                }

                // Grouped TV Series Episode Picker (shown when multiple SxxExx episodes share a series title!)
                Column {
                    visible: modal.episodeList.length > 1
                    width: parent.width
                    spacing: 8

                    Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }
                    Text {
                        text: "分集列表 (" + modal.episodeList.length + " 集 · 点击任意集连播)"
                        color: Theme.ink1; font.pixelSize: 14; font.weight: Font.DemiBold
                    }

                    Column {
                        width: parent.width; spacing: 4
                        Repeater {
                            model: modal.episodeList
                            Rectangle {
                                id: epRow
                                required property int index
                                required property var modelData
                                width: parent.width; height: 38; radius: 8
                                color: epMa.containsMouse ? Theme.bgControl : Theme.bgSunken

                                readonly property bool epWatched: modal.batchWatchedOverride >= 0 ? (modal.batchWatchedOverride === 1) : !!modelData.isWatched
                                Row {
                                    anchors.left: parent.left; anchors.leftMargin: 12
                                    anchors.right: parent.right; anchors.rightMargin: 12
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 10
                                    VectorIcon { name: epRow.epWatched ? "check" : "play"; size: 12; color: epRow.epWatched ? Theme.badgeOk : Theme.accent; anchors.verticalCenter: parent.verticalCenter }
                                    Text {
                                        text: (epRow.modelData.seasonEpisode || ("E" + (epRow.index + 1))) + "  ·  " + epRow.modelData.title
                                        color: Theme.ink1; font.pixelSize: 12; font.weight: Font.Medium
                                        elide: Text.ElideRight; width: parent.width - 110; anchors.verticalCenter: parent.verticalCenter
                                    }
                                    Text {
                                        text: (epRow.modelData.resumeSec || 0) > 5 ? ("看到 " + Theme.formatTime(epRow.modelData.resumeSec)) : Theme.formatSize(epRow.modelData.sizeBytes)
                                        color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 10
                                        width: 82; horizontalAlignment: Text.AlignRight; anchors.verticalCenter: parent.verticalCenter
                                    }
                                }
                                MouseArea {
                                    id: epMa
                                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onClicked: {
                                        var eps = modal.episodeList
                                        modal.closed()
                                        modal.playEpisodeQueue(eps, epRow.index)
                                    }
                                }
                            }
                        }
                    }
                }

                // Oklab Perceptual Color Curation Shelf ("同色系影片")
                Column {
                    visible: !!(modal.activeItem && modal.activeItem.accentColor && Hub.similarColorItems && Hub.similarColorItems.length > 0)
                    width: parent.width
                    spacing: 8

                    Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }
                    Row {
                        spacing: 8
                        Rectangle {
                            width: 10; height: 10; radius: 5; anchors.verticalCenter: parent.verticalCenter
                            color: (modal.activeItem && modal.activeItem.accentColor) ? modal.activeItem.accentColor : "#334155"
                            border.width: 1; border.color: Theme.borderStrong
                        }
                        Text {
                            text: "同色系影片 · Oklab 光谱策展"
                            color: Theme.ink1; font.pixelSize: 13; font.weight: Font.DemiBold
                        }
                    }
                    Row {
                        width: parent.width
                        spacing: 10
                        Repeater {
                            model: Hub.similarColorItems
                            Rectangle {
                                id: simCard
                                required property var modelData
                                width: Math.floor((parent.width - 40) / 5)
                                height: 118
                                radius: 8
                                color: simMa.containsMouse ? Theme.bgControl : Theme.bgSunken
                                border.width: 1
                                border.color: simMa.containsMouse ? Theme.accent : Theme.borderSubtle
                                clip: true

                                Column {
                                    anchors.fill: parent; spacing: 0
                                    Item {
                                        width: parent.width; height: 84
                                        RoundedImage {
                                            anchors.fill: parent; radius: 0
                                            source: (simCard.modelData.posterPath && simCard.modelData.posterPath.length > 0)
                                                    ? ("file://" + simCard.modelData.posterPath)
                                                    : ((simCard.modelData.backdropPath && simCard.modelData.backdropPath.length > 0) ? ("file://" + simCard.modelData.backdropPath) : "")
                                            maxDecodeWidth: 160
                                        }
                                        Rectangle {
                                            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                                            height: 4
                                            color: (simCard.modelData.accentColor && simCard.modelData.accentColor.length >= 7) ? simCard.modelData.accentColor : "#334155"
                                        }
                                    }
                                    Text {
                                        width: parent.width - 10; anchors.horizontalCenter: parent.horizontalCenter
                                        height: 32; verticalAlignment: Text.AlignVCenter
                                        text: simCard.modelData.title || "Untitled"
                                        color: Theme.ink1; font.pixelSize: 10; font.weight: Font.Medium
                                        elide: Text.ElideRight; maximumLineCount: 2; wrapMode: Text.Wrap
                                    }
                                }

                                MouseArea {
                                    id: simMa
                                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onClicked: modal.itemData = simCard.modelData
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
