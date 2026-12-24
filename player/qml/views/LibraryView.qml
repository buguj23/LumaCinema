import QtQuick
import QtQuick.Dialogs
import "../components"

Item {
    id: libView

    property string folderFilter: ""
    property string searchQuery: ""
    property string activeFilter: "all" // all | 4k | series | extras | favorites | unwatched
    property bool groupSeries: true
    property string viewMode: {
        var m = hub.settings ? String(hub.settings.libraryViewMode || "poster") : "poster"
        return (m === "gallery" || m === "list") ? m : "poster"
    }
    property int heroIndex: 0
    property var selectedDetail: null
    property bool scanBarOpen: false
    property bool sortMenuOpen: false

    Connections {
        target: hub
        function onSettingsChanged() {
            if (hub.settings && hub.settings.libraryViewMode) {
                var m = String(hub.settings.libraryViewMode)
                if (m === "poster" || m === "gallery" || m === "list") libView.viewMode = m
            }
            if (hub.settings && hub.settings.librarySortBy) {
                hub.libraryModel.sortBy = String(hub.settings.librarySortBy)
            }
            if (hub.settings && hub.settings.librarySortAsc !== undefined) {
                hub.libraryModel.sortAsc = (String(hub.settings.librarySortAsc) === "1")
            }
        }
    }

    FolderDialog {
        id: scanFolderDialog
        title: "选择要扫描入库的媒体目录"
        onAccepted: {
            var p = selectedFolder.toString().replace(/^file:\/\//, "")
            if (p.length > 0) {
                hub.setSetting("lastScanDir", p)
                libView.scanRequested(p)
                libView.scanBarOpen = false
            }
        }
    }

    function isAudioContainer(c) {
        var low = String(c || "").toLowerCase()
        return low === "flac" || low === "wav" || low === "mp3" || low === "aac"
            || low === "ogg" || low === "opus" || low === "m4a" || low === "dsf"
            || low === "dff" || low === "alac" || low === "ape"
    }

    function heroScore(it) {
        if (!it) return -1000
        var s = 0
        if (it.isExtra) s -= 200
        if (isAudioContainer(it.container)) s -= 300
        var prog = it.progress || 0
        if (prog > 0.01 && prog < 0.95 && !it.isWatched) s += 90
        if (it.backdropPath && it.backdropPath.length > 0) s += 55
        if (it.clearlogoPath && it.clearlogoPath.length > 0) s += 45
        if (it.overview && it.overview.length > 0) s += 30
        if ((it.rating || 0) >= 7.5) s += 20
        var badges = it.badges || []
        for (var i = 0; i < badges.length; ++i) {
            var b = String(badges[i] || "").toUpperCase()
            if (b === "DV" || b === "HDR10+" || b === "HDR" || b === "HDR10") s += 22
            else if (b === "4K" || b === "8K") s += 18
        }
        return s
    }

    readonly property var sortOptions: [
        { id: "recent",   label: "最近添加" },
        { id: "title",    label: "片名 A-Z" },
        { id: "year",     label: "发行年份" },
        { id: "rating",   label: "评分高低" },
        { id: "size",     label: "文件大小" },
        { id: "duration", label: "影片时长" }
    ]

    readonly property string activeSortLabel: {
        for (var i = 0; i < sortOptions.length; ++i) {
            if (sortOptions[i].id === hub.libraryModel.sortBy) return sortOptions[i].label
        }
        return "最近添加"
    }

    signal playMedia(string path, double resumeSec, bool directHdr, string title, int sourceId)
    signal playQueue(var items, int startIdx)
    signal scanRequested(string folderPath)
    signal openFileRequested()
    signal openUrlRequested()
    signal openHistoryRequested()
    signal openFavoritesRequested()
    signal openServersRequested()
    signal clearFolderFilterRequested()
    signal filterChanged(string filterId)
    signal confirmDeleteMedia(string path, string title)
    signal posterContextMenuRequested(real gx, real gy, var item)

    function reloadFiltered() {
        hub.refreshLibrary(searchQuery, activeFilter, folderFilter)
    }

    onFolderFilterChanged: reloadFiltered()
    onActiveFilterChanged: reloadFiltered()

    readonly property string timeGreeting: {
        var h = new Date().getHours()
        if (h < 6) return "夜深了"
        if (h < 12) return "早上好"
        if (h < 18) return "下午好"
        return "晚上好"
    }

    readonly property var displayItems: {
        var _dep1 = hub.libraryItems
        var _dep2 = hub.libraryModel.groupSeries
        var _dep3 = hub.libraryModel.sortBy
        var _dep4 = hub.libraryModel.sortAsc
        return hub.libraryModel.allDisplayItems()
    }

    // Only genuinely in-progress items appear in "继续观看" (excludes finished / 00:00 remaining!)
    readonly property var continueWatchingItems: {
        var src = hub.historyItems || []
        var out = []
        for (var i = 0; i < src.length && out.length < 12; ++i) {
            var it = src[i]
            var dur = it.durationSec || 0
            var pos = it.resumeSec || 0
            var prog = it.progress || (dur > 0 ? pos / dur : 0)
            var rem = Math.max(0, dur - pos)
            if (!it.isWatched && pos > 2 && prog < 0.95 && (dur <= 0 || rem > 3)) {
                out.push(it)
            }
        }
        return out
    }

    readonly property var heroPool: {
        var src = displayItems || []
        var curated = []
        for (var i = 0; i < src.length; ++i) {
            var it = src[i]
            if (!it.isExtra && !isAudioContainer(it.container)) {
                curated.push(it)
            }
        }
        if (curated.length === 0) curated = src.slice()
        if (curated.length > 0) {
            curated.sort(function(a, b) { return heroScore(b) - heroScore(a) })
            return curated.slice(0, 6)
        }
        return [{
            title: "LumaCinema",
            year: 2026,
            badges: ["4K", "HDR10", "10-bit"],
            path: "",
            posterPath: "",
            backdropPath: "",
            clearlogoPath: "",
            accentColor: "#2563eb",
            overview: "拖放本地视频到窗口，或点击「扫描目录」自动索引海报、剧集与 .nfo 资料。",
            rating: 0,
            container: "mkv"
        }]
    }

    readonly property var heroItem: heroPool[Math.min(heroIndex, heroPool.length - 1)] || heroPool[0]
    readonly property string heroArtUrl: {
        if (heroItem.backdropPath && heroItem.backdropPath.length > 0) return "file://" + heroItem.backdropPath
        if (heroItem.posterPath && heroItem.posterPath.length > 0) return "file://" + heroItem.posterPath
        return ""
    }
    readonly property string heroLogoUrl: (heroItem.clearlogoPath && heroItem.clearlogoPath.length > 0)
                                          ? ("file://" + heroItem.clearlogoPath) : ""
    readonly property color heroAccent: (heroItem.accentColor && /^#[0-9a-fA-F]{6}$/.test(heroItem.accentColor))
                                        ? heroItem.accentColor : "#2563eb"

    readonly property bool landscapeMode: viewMode === "gallery"
    readonly property bool listMode: viewMode === "list"
    readonly property real gridGap: 16
    readonly property real availGridW: Math.max(360, posterGrid.width - 10)
    readonly property int gridCols: listMode ? 1 : Math.max(2, Math.floor((availGridW + gridGap) / (landscapeMode ? 276 : 182)))
    readonly property real cardWidth: listMode ? availGridW : Math.floor((availGridW - (gridCols - 1) * gridGap) / gridCols)
    readonly property real cardHeight: listMode ? 68 : ((landscapeMode ? Math.round(cardWidth * 9 / 16) : Math.round(cardWidth * 1.40)) + 48)

    // Dismiss sort dropdown when clicking elsewhere
    MouseArea {
        visible: libView.sortMenuOpen
        z: 35
        anchors.fill: parent
        onClicked: libView.sortMenuOpen = false
    }

    GridView {
        id: posterGrid
        anchors.fill: parent
        anchors.leftMargin: 22
        anchors.rightMargin: 12
        topMargin: 62
        bottomMargin: 32
        clip: true
        cellWidth: libView.listMode ? libView.availGridW : (libView.cardWidth + libView.gridGap)
        cellHeight: libView.cardHeight + (libView.listMode ? 8 : 16)
        cacheBuffer: 600
        boundsBehavior: Flickable.StopAtBounds
        model: hub.libraryModel
        onOriginYChanged: {
            if (!moving && !dragging) contentY = originY - topMargin
        }

        header: Column {
            id: headerCol
            width: posterGrid.width - 10
            spacing: 20
            bottomPadding: 14

            // 0. Welcome Style Banner (when Theme.homeStyle === "welcome")
            Rectangle {
                visible: Theme.homeStyle === "welcome"
                width: parent.width; height: 104; radius: 16
                color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle

                Column {
                    anchors.left: parent.left; anchors.leftMargin: 24; anchors.verticalCenter: parent.verticalCenter
                    spacing: 4
                    Text { text: libView.timeGreeting + "，欢迎回到 LumaCinema"; color: Theme.ink1; font.pixelSize: 20; font.weight: Font.Bold }
                    Text { text: "已索引 " + hub.libraryItems.length + " 部媒体 · " + hub.sources.length + " 个媒体服务器 · " + hub.tickets.length + " 张观影票根"; color: Theme.ink3; font.pixelSize: 12 }
                }
                Row {
                    anchors.right: parent.right; anchors.rightMargin: 20; anchors.verticalCenter: parent.verticalCenter
                    spacing: 8
                    IconButton { iconName: "folder"; label: "打开影片"; compact: true; accentFilled: true; onClicked: libView.openFileRequested() }
                    IconButton { iconName: "link"; label: "网络流"; compact: true; outlined: true; onClicked: libView.openUrlRequested() }
                    IconButton { iconName: "server"; label: "服务器"; compact: true; outlined: true; onClicked: libView.openServersRequested() }
                }
            }

            // 0B. Media Hub Strip (when Theme.homeStyle === "hub")
            Rectangle {
                visible: Theme.homeStyle === "hub"
                width: parent.width; height: 84; radius: 14
                color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                Row {
                    anchors.left: parent.left; anchors.leftMargin: 20; anchors.verticalCenter: parent.verticalCenter; spacing: 14
                    VectorIcon { name: "server"; size: 20; color: Theme.accent; anchors.verticalCenter: parent.verticalCenter }
                    Column {
                        spacing: 2
                        Text { text: "媒体中心 · " + hub.sources.length + " 个服务器与 " + hub.folderBookmarks.length + " 个目录"; color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold }
                        Text { text: "支持 WebDAV / OpenList / Jellyfin / Emby 与本地多目录断点续播"; color: Theme.ink3; font.pixelSize: 12 }
                    }
                }
                IconButton {
                    anchors.right: parent.right; anchors.rightMargin: 18; anchors.verticalCenter: parent.verticalCenter
                    iconName: "server"; label: "管理服务器"; compact: true; accentFilled: true
                    onClicked: libView.openServersRequested()
                }
            }

            // 1. Editorial Cinema Hero Showcase (Clean 272px proportion — no filter clutter inside artwork!)
            Rectangle {
                id: heroBanner
                visible: Theme.homeStyle !== "welcome"
                width: parent.width
                height: 272
                radius: 16
                clip: true
                color: "#0c0f15"

                HoverHandler { id: heroHover }

                Rectangle {
                    anchors.fill: parent
                    radius: 16
                    gradient: Gradient {
                        orientation: Gradient.Horizontal
                        GradientStop { position: 0.0; color: Qt.darker(libView.heroAccent, 3.3) }
                        GradientStop { position: 0.55; color: Qt.darker(libView.heroAccent, 1.9) }
                        GradientStop { position: 1.0; color: "#11141c" }
                    }
                }

                Item {
                    anchors.fill: parent
                    anchors.margins: 1
                    clip: true

                    Image {
                        id: heroBgImg
                        anchors.centerIn: parent
                        width: parent.width * (Theme.reducedMotion ? 1.0 : 1.045)
                        height: parent.height * (Theme.reducedMotion ? 1.0 : 1.045)
                        source: libView.heroArtUrl
                        sourceSize.width: 1400
                        fillMode: Image.PreserveAspectCrop
                        asynchronous: true
                        cache: true
                        smooth: true
                        SequentialAnimation on scale {
                            running: heroBanner.visible && heroBgImg.status === Image.Ready && !Theme.reducedMotion
                            loops: Animation.Infinite
                            NumberAnimation { from: 1.0; to: 1.04; duration: 15000; easing.type: Easing.InOutSine }
                            NumberAnimation { from: 1.04; to: 1.0; duration: 15000; easing.type: Easing.InOutSine }
                        }
                    }
                }

                // 4 antialiased corner masks trimming Ken Burns to crisp radius:16 curves
                Repeater {
                    model: [
                        { left: true,  top: true  },
                        { left: false, top: true  },
                        { left: true,  top: false },
                        { left: false, top: false }
                    ]
                    Canvas {
                        required property var modelData
                        readonly property color bgColor: Theme.bgCanvas
                        z: 8
                        width: 20; height: 20
                        x: modelData.left ? 0 : (heroBanner.width - width)
                        y: modelData.top ? 0 : (heroBanner.height - height)
                        antialiasing: true
                        onBgColorChanged: requestPaint()
                        Component.onCompleted: requestPaint()
                        onPaint: {
                            var ctx = getContext("2d")
                            ctx.clearRect(0, 0, width, height)
                            ctx.fillStyle = bgColor.toString()
                            ctx.beginPath()
                            var r = 15.5
                            if (modelData.left && modelData.top) {
                                ctx.moveTo(-1, -1); ctx.lineTo(r, -1); ctx.lineTo(r, 0.5)
                                ctx.arc(r, r, r - 0.5, -Math.PI / 2, Math.PI, true)
                                ctx.lineTo(-1, r); ctx.closePath()
                            } else if (!modelData.left && modelData.top) {
                                ctx.moveTo(width + 1, -1); ctx.lineTo(width + 1, r); ctx.lineTo(width - 0.5, r)
                                ctx.arc(width - r, r, r - 0.5, 0, -Math.PI / 2, true)
                                ctx.lineTo(width - r, -1); ctx.closePath()
                            } else if (modelData.left && !modelData.top) {
                                ctx.moveTo(-1, height + 1); ctx.lineTo(-1, height - r); ctx.lineTo(0.5, height - r)
                                ctx.arc(r, height - r, r - 0.5, Math.PI, Math.PI / 2, true)
                                ctx.lineTo(r, height + 1); ctx.closePath()
                            } else {
                                ctx.moveTo(width + 1, height + 1); ctx.lineTo(width - r, height + 1); ctx.lineTo(width - r, height - 0.5)
                                ctx.arc(width - r, height - r, r - 0.5, Math.PI / 2, 0, true)
                                ctx.lineTo(width + 1, height - r); ctx.closePath()
                            }
                            ctx.fill()
                        }
                    }
                }

                Rectangle {
                    z: 9
                    anchors.fill: parent
                    radius: 16
                    color: "transparent"
                    border.width: 1
                    border.color: Qt.rgba(libView.heroAccent.r, libView.heroAccent.g, libView.heroAccent.b, 0.30)
                }

                // Editorial ambient scrim
                Rectangle {
                    anchors.fill: parent
                    radius: 16
                    gradient: Gradient {
                        orientation: Gradient.Horizontal
                        GradientStop { position: 0.0; color: Qt.rgba(libView.heroAccent.r * 0.16, libView.heroAccent.g * 0.16, libView.heroAccent.b * 0.20, 0.94) }
                        GradientStop { position: 0.46; color: Qt.rgba(0.05, 0.06, 0.09, 0.72) }
                        GradientStop { position: 1.0; color: Qt.rgba(0.04, 0.05, 0.08, 0.14) }
                    }
                }

                Rectangle {
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    height: 96; radius: 16
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: "#00080a0f" }
                        GradientStop { position: 1.0; color: "#cc080a0f" }
                    }
                }

                // Subtle Hover Prev/Next Carousel Controls (bottom-right, quiet chrome!)
                Row {
                    visible: libView.heroPool.length > 1
                    z: 10
                    anchors.right: parent.right; anchors.bottom: parent.bottom
                    anchors.rightMargin: 20; anchors.bottomMargin: 20
                    spacing: 6
                    opacity: heroHover.hovered ? 1.0 : 0.45
                    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }

                    IconButton {
                        iconName: "chevron-left"; compact: true; buttonHeight: 28; onDarkSurface: true; outlined: true
                        tooltip: "上一部精选"
                        onClicked: libView.heroIndex = (libView.heroIndex - 1 + libView.heroPool.length) % libView.heroPool.length
                    }
                    IconButton {
                        iconName: "chevron-right"; compact: true; buttonHeight: 28; onDarkSurface: true; outlined: true
                        tooltip: "下一部精选"
                        onClicked: libView.heroIndex = (libView.heroIndex + 1) % libView.heroPool.length
                    }
                }

                // Bottom-Left Editorial Hero Content
                Column {
                    anchors.left: parent.left; anchors.bottom: parent.bottom
                    anchors.leftMargin: 28; anchors.bottomMargin: 20
                    spacing: 9
                    width: Math.min(540, parent.width - 120)

                    Image {
                        id: heroLogoImg
                        visible: libView.heroLogoUrl.length > 0 && status === Image.Ready
                        source: libView.heroLogoUrl
                        fillMode: Image.PreserveAspectFit
                        horizontalAlignment: Image.AlignLeft
                        width: Math.min(320, parent.width)
                        height: Math.min(64, implicitHeight > 0 ? implicitHeight : 56)
                        asynchronous: true; smooth: true
                    }

                    Text {
                        visible: !heroLogoImg.visible
                        text: libView.heroItem.title || "LumaCinema"
                        color: "#ffffff"; font.pixelSize: 28; font.weight: Font.Bold
                        font.letterSpacing: -0.4
                        elide: Text.ElideRight; width: parent.width
                    }

                    // Disciplined Metadata Strip (Rating + Meta + Max 3 High-Priority Badges)
                    Row {
                        spacing: 8
                        Text {
                            visible: (libView.heroItem.rating || 0) > 0.05
                            text: "★ " + Number(libView.heroItem.rating || 0).toFixed(1)
                            color: "#fbbf24"; font.family: Theme.fontMono; font.pixelSize: 12; font.weight: Font.Bold
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Text {
                            text: {
                                var p = []
                                if (libView.heroItem.year) p.push("" + libView.heroItem.year)
                                if (libView.heroItem.seasonEpisode) p.push(libView.heroItem.seasonEpisode)
                                if ((libView.heroItem.durationSec || 0) > 60) p.push(Theme.formatTime(libView.heroItem.durationSec))
                                var sz = Theme.formatSize(libView.heroItem.sizeBytes)
                                if (sz.length > 0) p.push(sz)
                                return p.join(" · ") || "本地媒体库"
                            }
                            color: "#cfd6e4"; font.family: Theme.fontMono; font.pixelSize: 11
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Repeater {
                            model: (libView.heroItem.badges || []).slice(0, 3)
                            Rectangle {
                                required property string modelData
                                height: 18; width: hbTxt.implicitWidth + 10; radius: 4
                                color: (modelData === "DV") ? "#cc6d28d9"
                                     : ((modelData === "HDR" || modelData === "HDR10+" || modelData === "HDR10" || modelData === "HLG") ? "#ccb45309" : "#30ffffff")
                                border.width: 1; border.color: "#36ffffff"
                                anchors.verticalCenter: parent.verticalCenter
                                Text { id: hbTxt; anchors.centerIn: parent; text: modelData; color: "#f5f7fb"; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold }
                            }
                        }
                    }

                    Text {
                        visible: !!(libView.heroItem.overview && libView.heroItem.overview.length > 0)
                        width: Math.min(480, parent.width)
                        text: libView.heroItem.overview || ""
                        color: "#cfd5e2"; font.pixelSize: 13; lineHeight: 1.55; wrapMode: Text.Wrap; maximumLineCount: 2; elide: Text.ElideRight
                    }

                    Row {
                        spacing: 10; topPadding: 2
                        Rectangle {
                            height: 36; width: (libView.heroItem.resumeSec || 0) > 5 ? 120 : 102; radius: Theme.radiusPill
                            color: playHeroMa.containsMouse ? "#ffffff" : "#f0ffffff"
                            scale: (playHeroMa.pressed && !Theme.reducedMotion) ? 0.96 : 1.0
                            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                            Row {
                                anchors.centerIn: parent; spacing: 7
                                VectorIcon { name: "play"; size: 12; color: "#111214"; anchors.verticalCenter: parent.verticalCenter }
                                Text {
                                    text: (libView.heroItem.resumeSec || 0) > 5 ? "继续播放" : "立即播放"
                                    color: "#111214"; font.pixelSize: 13; font.weight: Font.DemiBold; anchors.verticalCenter: parent.verticalCenter
                                }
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
                            width: 36; height: 36; radius: 18
                            color: infoHeroMa.containsMouse ? "#42ffffff" : "#26ffffff"
                            border.width: 1; border.color: "#36ffffff"
                            scale: (infoHeroMa.pressed && !Theme.reducedMotion) ? 0.94 : 1.0
                            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                            VectorIcon { anchors.centerIn: parent; name: "info"; size: 15; color: "#ffffff" }
                            MouseArea {
                                id: infoHeroMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: libView.selectedDetail = libView.heroItem
                            }
                        }
                    }

                    Row {
                        visible: libView.heroPool.length > 1
                        spacing: 6; topPadding: 2
                        Repeater {
                            model: libView.heroPool.length
                            Rectangle {
                                required property int index
                                width: libView.heroIndex === index ? 22 : 6
                                height: 4; radius: 2
                                color: libView.heroIndex === index ? "#ffffff" : "#55ffffff"
                                Behavior on width { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutQuint } }
                                MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: libView.heroIndex = index }
                            }
                        }
                    }
                }
            }

            // 2. 继续观看 Row (Strictly in-progress films — ZERO finished 00:00 movies!)
            Column {
                width: parent.width; spacing: 10
                visible: libView.continueWatchingItems.length > 0

                Item {
                    width: parent.width; height: 22
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "继续观看"; color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold }
                    Text {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "全部记录 ›"; color: Theme.ink3; font.pixelSize: 12
                        MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: libView.openHistoryRequested() }
                    }
                }

                ListView {
                    width: parent.width; height: 136
                    orientation: ListView.Horizontal
                    spacing: 14; clip: true
                    model: libView.continueWatchingItems
                    delegate: Item {
                        required property var modelData
                        width: 240; height: 134

                        Rectangle {
                            anchors.fill: parent
                            radius: 12; clip: true
                            y: (cwMa.containsMouse && !Theme.reducedMotion) ? -2 : 0
                            scale: (cwMa.pressed && !Theme.reducedMotion) ? 0.98 : 1.0
                            border.width: cwMa.containsMouse ? 1.5 : 1
                            border.color: cwMa.containsMouse ? Theme.accent : Theme.borderSubtle
                            Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutCubic } }
                            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }

                            gradient: Gradient {
                                GradientStop { position: 0.0; color: "#232e40" }
                                GradientStop { position: 1.0; color: "#0c0f15" }
                            }

                            RoundedImage {
                                anchors.fill: parent; anchors.margins: 1; radius: 11
                                source: (modelData.backdropPath || modelData.posterPath) ? ("file://" + (modelData.backdropPath || modelData.posterPath)) : ""
                                maxDecodeWidth: 360
                            }

                            Rectangle {
                                anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom; height: 60
                                gradient: Gradient { GradientStop { position: 0.0; color: "#00000000" } GradientStop { position: 1.0; color: "#e0080a0e" } }
                            }

                            // Center hover play badge
                            Rectangle {
                                anchors.centerIn: parent; anchors.verticalCenterOffset: -6
                                width: 38; height: 38; radius: 19
                                color: "#d80c0e14"; border.width: 1; border.color: "#55ffffff"
                                opacity: cwMa.containsMouse ? 1.0 : 0.0
                                scale: cwMa.containsMouse ? 1.0 : 0.92
                                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }
                                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutQuint } }
                                VectorIcon { anchors.centerIn: parent; name: "play"; size: 14; color: "#ffffff" }
                            }

                            Text {
                                anchors.left: parent.left; anchors.leftMargin: 12; anchors.bottom: parent.bottom; anchors.bottomMargin: 15
                                text: modelData.title; color: "#f3f5f8"; font.pixelSize: 13; font.weight: Font.DemiBold; width: 138; elide: Text.ElideRight
                            }
                            Text {
                                anchors.right: parent.right; anchors.rightMargin: 12; anchors.bottom: parent.bottom; anchors.bottomMargin: 15
                                text: "剩余 " + Theme.formatTime(Math.max(0, (modelData.durationSec || 0) - (modelData.resumeSec || 0)))
                                color: "#c8cdd6"; font.family: Theme.fontMono; font.pixelSize: 10
                            }
                            Rectangle {
                                anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                                anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.bottomMargin: 6
                                height: 3; radius: 1.5; color: "#40ffffff"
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
            }

            // 3. Unified Editorial Library Toolbar: Title + Filters (moved out of Hero!) + Sort + 3-Mode View Switcher + Clean Scan Toggle
            Column {
                width: parent.width
                spacing: 10

                Item {
                    width: parent.width
                    height: 34

                    Row {
                        anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                        spacing: 10

                        Text {
                            text: (libView.folderFilter.length > 0 ? "目录筛选" : "片库") + " · " + hub.libraryModel.count
                            color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold
                            anchors.verticalCenter: parent.verticalCenter
                        }

                        // Filter pills right above the library they govern!
                        Rectangle {
                            height: 28; width: filtRow.implicitWidth + 6; radius: Theme.radiusPill
                            color: Theme.bgSunken; border.width: 1; border.color: Theme.borderSubtle
                            anchors.verticalCenter: parent.verticalCenter
                            Row {
                                id: filtRow
                                anchors.centerIn: parent; spacing: 2
                                Repeater {
                                    model: [
                                        { id: "all",       label: "全部" },
                                        { id: "4k",        label: "4K/HDR" },
                                        { id: "series",    label: "剧集" },
                                        { id: "unwatched", label: "未看" },
                                        { id: "extras",    label: "特典" }
                                    ]
                                    Rectangle {
                                        required property var modelData
                                        readonly property bool sel: libView.activeFilter === modelData.id
                                        height: 22; width: fltLbl.implicitWidth + 14; radius: Theme.radiusPill
                                        color: sel ? Theme.bgRaised : (fltMa.containsMouse ? Theme.bgControl : "transparent")
                                        border.width: sel ? 1 : 0; border.color: Theme.borderSubtle
                                        Text {
                                            id: fltLbl; anchors.centerIn: parent
                                            text: modelData.label
                                            color: sel ? Theme.ink1 : Theme.ink2
                                            font.pixelSize: 11; font.weight: sel ? Font.DemiBold : Font.Normal
                                        }
                                        MouseArea {
                                            id: fltMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                            onClicked: libView.filterChanged(modelData.id)
                                        }
                                    }
                                }
                            }
                        }

                        IconButton {
                            visible: libView.folderFilter.length > 0
                            iconName: "close"; label: "清除目录"; compact: true; outlined: true
                            onClicked: libView.clearFolderFilterRequested()
                        }
                    }

                    Row {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                        spacing: 6

                        // Sort dropdown trigger + direction flip
                        Item {
                            id: sortWrap
                            width: sortRowBtns.implicitWidth; height: 28
                            anchors.verticalCenter: parent.verticalCenter
                            Row {
                                id: sortRowBtns
                                spacing: 4
                                IconButton {
                                    iconName: "sort"
                                    label: libView.activeSortLabel + (hub.libraryModel.sortAsc ? " ↑" : " ↓")
                                    compact: true; buttonHeight: 28; outlined: true
                                    active: libView.sortMenuOpen
                                    tooltip: "切换片库排序方式"
                                    onClicked: libView.sortMenuOpen = !libView.sortMenuOpen
                                }
                            }

                            // Origin-anchored Sort Popover
                            Rectangle {
                                visible: libView.sortMenuOpen
                                z: 45
                                anchors.top: parent.bottom; anchors.topMargin: 6; anchors.right: parent.right
                                width: 148; height: sortCol.implicitHeight + 12; radius: 10
                                color: Theme.bgRaised; border.width: 1; border.color: Theme.borderStrong

                                Column {
                                    id: sortCol
                                    anchors.fill: parent; anchors.margins: 6; spacing: 2
                                    Repeater {
                                        model: libView.sortOptions
                                        IconButton {
                                            required property var modelData
                                            width: parent.width; fullWidth: true; compact: true; buttonHeight: 28
                                            active: hub.libraryModel.sortBy === modelData.id
                                            label: modelData.label + (hub.libraryModel.sortBy === modelData.id ? (hub.libraryModel.sortAsc ? "  ↑" : "  ↓") : "")
                                            onClicked: {
                                                if (hub.libraryModel.sortBy === modelData.id) {
                                                    hub.libraryModel.sortAsc = !hub.libraryModel.sortAsc
                                                } else {
                                                    hub.libraryModel.sortBy = modelData.id
                                                    hub.libraryModel.sortAsc = (modelData.id === "title")
                                                }
                                                hub.setSetting("librarySortBy", hub.libraryModel.sortBy)
                                                hub.setSetting("librarySortAsc", hub.libraryModel.sortAsc ? "1" : "0")
                                                libView.sortMenuOpen = false
                                            }
                                        }
                                    }
                                    Rectangle { width: parent.width - 10; height: 1; anchors.horizontalCenter: parent.horizontalCenter; color: Theme.borderSubtle }
                                    IconButton {
                                        width: parent.width; fullWidth: true; compact: true; buttonHeight: 28
                                        active: hub.libraryModel.groupSeries
                                        label: hub.libraryModel.groupSeries ? "✓ 剧集自动聚拢" : "   剧集自动聚拢"
                                        onClicked: {
                                            hub.libraryModel.groupSeries = !hub.libraryModel.groupSeries
                                            libView.groupSeries = hub.libraryModel.groupSeries
                                            libView.sortMenuOpen = false
                                        }
                                    }
                                }
                            }
                        }

                        // 3-Mode View Switcher: 海报 2:3 | 画廊 16:9 | 列表 (harmonized pill surface)
                        Rectangle {
                            height: 28; width: vmRow.implicitWidth + 6; radius: Theme.radiusPill
                            color: Theme.bgSunken; border.width: 1; border.color: Theme.borderSubtle
                            anchors.verticalCenter: parent.verticalCenter
                            Row {
                                id: vmRow
                                anchors.centerIn: parent; spacing: 2
                                Repeater {
                                    model: [
                                        { id: "poster",  icon: "grid",    tip: "竖版海报 (2:3)" },
                                        { id: "gallery", icon: "gallery", tip: "宽屏影廊 (16:9)" },
                                        { id: "list",    icon: "list",    tip: "紧凑列表" }
                                    ]
                                    Rectangle {
                                        required property var modelData
                                        readonly property bool sel: libView.viewMode === modelData.id
                                        width: 28; height: 22; radius: 11
                                        color: sel ? Theme.bgRaised : (vmMa.containsMouse ? Theme.bgControl : "transparent")
                                        border.width: sel ? 1 : 0; border.color: Theme.borderSubtle
                                        scale: (vmMa.pressed && !Theme.reducedMotion) ? 0.92 : 1.0
                                        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress } }
                                        VectorIcon { anchors.centerIn: parent; name: modelData.icon; size: 13; color: parent.sel ? Theme.ink1 : Theme.ink3 }
                                        MouseArea {
                                            id: vmMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                            onClicked: {
                                                libView.viewMode = modelData.id
                                                hub.setSetting("libraryViewMode", modelData.id)
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        // Clean On-Demand Scan Folder Button (replaces permanent debug path box!)
                        IconButton {
                            iconName: hub.scanning ? "refresh" : "folder-open"
                            label: hub.scanning ? "扫描中..." : "扫描目录"
                            compact: true; buttonHeight: 28
                            accentFilled: libView.scanBarOpen || hub.libraryItems.length === 0
                            outlined: !(libView.scanBarOpen || hub.libraryItems.length === 0)
                            onClicked: libView.scanBarOpen = !libView.scanBarOpen
                        }
                    }
                }

                // Expandable Clean Scan Bar (only shown when user clicks「扫描目录」!)
                Rectangle {
                    visible: libView.scanBarOpen
                    width: parent.width; height: 46; radius: 12
                    color: Theme.bgRaised; border.width: 1; border.color: Theme.borderStrong

                    Row {
                        anchors.fill: parent; anchors.leftMargin: 12; anchors.rightMargin: 12
                        spacing: 8
                        VectorIcon { name: "folder"; size: 15; color: Theme.ink3; anchors.verticalCenter: parent.verticalCenter }
                        Rectangle {
                            width: parent.width - 246; height: 30; radius: 8
                            color: Theme.fieldBg; border.width: 1
                            border.color: scanInput.activeFocus ? Theme.accent : Theme.borderSubtle
                            anchors.verticalCenter: parent.verticalCenter
                            TextInput {
                                id: scanInput
                                property bool userEdited: false
                                anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 10
                                verticalAlignment: TextInput.AlignVCenter
                                color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 11; clip: true
                                text: (hub.settings && hub.settings.lastScanDir && String(hub.settings.lastScanDir).length > 0)
                                      ? String(hub.settings.lastScanDir)
                                      : (desktop.defaultVideosDir || hub.defaultVideosDir)
                                onTextEdited: userEdited = true
                                onAccepted: {
                                    if (text.trim().length > 0) {
                                        hub.setSetting("lastScanDir", text.trim())
                                        libView.scanRequested(text.trim())
                                        libView.scanBarOpen = false
                                    }
                                }
                                Connections {
                                    target: hub
                                    function onSettingsChanged() {
                                        if (!scanInput.userEdited && !scanInput.activeFocus) {
                                            var saved = (hub.settings && hub.settings.lastScanDir) ? String(hub.settings.lastScanDir) : ""
                                            scanInput.text = saved.length > 0 ? saved : (desktop.defaultVideosDir || hub.defaultVideosDir)
                                        }
                                    }
                                }
                            }
                        }
                        IconButton {
                            iconName: "folder-open"; label: "选择..."; compact: true; buttonHeight: 30; outlined: true
                            anchors.verticalCenter: parent.verticalCenter
                            onClicked: scanFolderDialog.open()
                        }
                        IconButton {
                            iconName: "refresh"; label: "立即扫描"; compact: true; buttonHeight: 30; accentFilled: true
                            anchors.verticalCenter: parent.verticalCenter
                            onClicked: {
                                if (scanInput.text.trim().length > 0) {
                                    hub.setSetting("lastScanDir", scanInput.text.trim())
                                    libView.scanRequested(scanInput.text.trim())
                                    libView.scanBarOpen = false
                                }
                            }
                        }
                        IconButton {
                            iconName: "close"; compact: true; buttonHeight: 28
                            anchors.verticalCenter: parent.verticalCenter
                            onClicked: libView.scanBarOpen = false
                        }
                    }
                }
            }

            // Empty state
            Rectangle {
                visible: hub.libraryItems.length === 0
                width: parent.width; height: 148; radius: Theme.radiusCard
                color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                Column {
                    anchors.centerIn: parent; spacing: 10
                    Text { anchors.horizontalCenter: parent.horizontalCenter; text: "当前筛选下暂无影片"; color: Theme.ink2; font.pixelSize: 14; font.weight: Font.Medium }
                    Text { anchors.horizontalCenter: parent.horizontalCenter; text: "点击上方「扫描目录」导入本地视频文件夹，或直接拖放媒体文件到窗口"; color: Theme.ink3; font.pixelSize: 12 }
                    Row {
                        anchors.horizontalCenter: parent.horizontalCenter; spacing: 8
                        IconButton { iconName: "folder-open"; label: "选择文件夹扫描"; compact: true; accentFilled: true; onClicked: scanFolderDialog.open() }
                        IconButton { iconName: "play"; label: "打开单个文件"; compact: true; outlined: true; onClicked: libView.openFileRequested() }
                    }
                }
            }
        }

        delegate: Item {
            id: gridCell
            required property int index
            required property var itemData
            width: posterGrid.cellWidth
            height: posterGrid.cellHeight

            // Poster (2:3) & Gallery (16:9) Cards
            PosterCard {
                visible: !libView.listMode
                width: libView.cardWidth
                landscapeMode: libView.landscapeMode
                itemData: gridCell.itemData
                onClicked: function(item) { libView.selectedDetail = item }
                onPlayClicked: function(item) {
                    if (item.episodes && item.episodes.length > 1) libView.playQueue(item.episodes, 0)
                    else libView.playQueue(hub.libraryModel.allDisplayItems(), gridCell.index)
                }
                onFavoriteToggled: function(item) {
                    if (item.episodes && item.episodes.length > 1) {
                        var paths = []
                        for (var i = 0; i < item.episodes.length; ++i) {
                            if (item.episodes[i] && item.episodes[i].path) paths.push(item.episodes[i].path)
                        }
                        hub.setFavoriteBatch(paths, !item.isFavorite, item.sourceId || 0)
                    } else {
                        hub.toggleFavorite(item.path, item.sourceId || 0)
                    }
                }
                onContextMenuRequested: function(gx, gy, item) { libView.posterContextMenuRequested(gx, gy, item) }
            }

            // Compact Cinema List Row (3rd View Mode!)
            Rectangle {
                id: listRow
                visible: libView.listMode
                width: libView.availGridW
                height: 64
                radius: 11
                color: listMa.containsMouse ? Theme.bgRaised : Qt.rgba(Theme.bgRaised.r, Theme.bgRaised.g, Theme.bgRaised.b, 0.72)
                border.width: 1
                border.color: listMa.containsMouse ? Theme.accent : Theme.borderSubtle
                scale: (listMa.pressed && !Theme.reducedMotion) ? 0.994 : 1.0
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }

                readonly property var it: gridCell.itemData || ({})
                readonly property bool isFinished: !!(it.isWatched || (it.progress || 0) >= 0.95
                                                      || ((it.durationSec || 0) > 0 && (it.resumeSec || 0) > 0 && (it.durationSec - it.resumeSec) <= 3))
                readonly property var sortedBadges: {
                    var raw = it.badges || []
                    var prio = { "4K": 1, "2160P": 1, "1080P": 2, "720P": 3, "DV": 4, "HDR10+": 5, "HDR10": 6, "HDR": 7, "HLG": 8, "10-bit": 9, "Hi-Res": 10 }
                    return raw.slice().sort(function(a, b) {
                        var pa = prio[a] || 50
                        var pb = prio[b] || 50
                        return pa - pb
                    }).slice(0, 3)
                }
                readonly property string thumbUrl: (it.backdropPath && it.backdropPath.length > 0)
                                                   ? ("file://" + it.backdropPath)
                                                   : ((it.posterPath && it.posterPath.length > 0) ? ("file://" + it.posterPath) : "")

                MouseArea {
                    id: listMa
                    z: 0; anchors.fill: parent; hoverEnabled: true
                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                    cursorShape: Qt.PointingHandCursor
                    onClicked: function(m) {
                        if (m.button === Qt.RightButton) {
                            var pt = listMa.mapToItem(null, m.x, m.y)
                            libView.posterContextMenuRequested(pt.x, pt.y, gridCell.itemData)
                        } else {
                            libView.selectedDetail = gridCell.itemData
                        }
                    }
                }

                // Thumbnail
                Rectangle {
                    id: lThumb
                    anchors.left: parent.left; anchors.leftMargin: 10; anchors.verticalCenter: parent.verticalCenter
                    width: 84; height: 48; radius: 7
                    color: Theme.bgSunken; border.width: 1; border.color: Theme.borderSubtle
                    RoundedImage {
                        id: lImg; anchors.fill: parent; anchors.margins: 1; radius: 6
                        source: parent.parent.thumbUrl; maxDecodeWidth: 180
                    }
                    VectorIcon { visible: !lImg.ready; anchors.centerIn: parent; name: libView.isAudioContainer(parent.parent.it.container) ? "music" : "play"; size: 16; color: Theme.ink4 }
                }

                // Title + Badges + Meta
                Column {
                    anchors.left: lThumb.right; anchors.leftMargin: 12; anchors.verticalCenter: parent.verticalCenter
                    width: parent.width - 280; spacing: 4
                    Row {
                        width: parent.width; spacing: 6
                        Text {
                            text: gridCell.itemData.title || "Untitled"
                            color: Theme.ink1; font.pixelSize: 13; font.weight: Font.DemiBold
                            elide: Text.ElideRight; width: Math.min(implicitWidth, parent.width - 140)
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Repeater {
                            model: listRow.sortedBadges
                            Rectangle {
                                required property string modelData
                                height: 17; width: lbTxt.implicitWidth + 8; radius: 4
                                color: Theme.bgSunken; border.width: 1; border.color: Theme.borderSubtle
                                anchors.verticalCenter: parent.verticalCenter
                                Text { id: lbTxt; anchors.centerIn: parent; text: modelData; color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Medium }
                            }
                        }
                    }
                    Row {
                        spacing: 10
                        Text { visible: (gridCell.itemData.rating || 0) > 0.05; text: "★ " + Number(gridCell.itemData.rating || 0).toFixed(1); color: Theme.badgeHdr; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.DemiBold }
                        Text { visible: (gridCell.itemData.year || 0) > 0; text: String(gridCell.itemData.year || ""); color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11 }
                        Text { visible: (gridCell.itemData.durationSec || 0) > 1; text: Theme.formatTime(gridCell.itemData.durationSec); color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11 }
                        Text { visible: (gridCell.itemData.sizeBytes || 0) > 0; text: Theme.formatSize(gridCell.itemData.sizeBytes); color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11 }
                        Text { visible: (gridCell.itemData.episodeCount || 0) > 1; text: "共 " + gridCell.itemData.episodeCount + " 集"; color: Theme.accent; font.pixelSize: 11; font.weight: Font.Medium }
                    }
                }

                // Right Actions
                Row {
                    z: 5
                    anchors.right: parent.right; anchors.rightMargin: 12; anchors.verticalCenter: parent.verticalCenter
                    spacing: 6
                    IconButton {
                        iconName: "heart"; compact: true; buttonHeight: 28
                        active: !!gridCell.itemData.isFavorite
                        tooltip: gridCell.itemData.isFavorite ? "取消收藏" : "加入收藏"
                        onClicked: hub.toggleFavorite(gridCell.itemData.path, gridCell.itemData.sourceId || 0)
                    }
                    IconButton {
                        iconName: listRow.isFinished ? "refresh" : "play"
                        label: listRow.isFinished ? "重播" : ((gridCell.itemData.progress || 0) > 0.02 ? "继续" : "播放")
                        compact: true; buttonHeight: 28
                        accentFilled: !listRow.isFinished
                        outlined: listRow.isFinished
                        onClicked: {
                            var item = gridCell.itemData
                            if (listRow.isFinished) {
                                libView.playMedia(item.path, 0, false, item.title || "", item.sourceId || 0)
                            } else if (item.episodes && item.episodes.length > 1) {
                                libView.playQueue(item.episodes, 0)
                            } else {
                                libView.playQueue(hub.libraryModel.allDisplayItems(), gridCell.index)
                            }
                        }
                    }
                }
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
        onPlayEpisodeQueue: function(eps, startIdx) {
            libView.playQueue(eps, startIdx)
        }
        onConfirmDeleteItem: function(item) {
            libView.confirmDeleteMedia(item.path, item.title || "未命名影片")
        }
    }
}
