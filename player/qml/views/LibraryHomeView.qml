pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// LumaCinema 首页 — 极简电影档案馆
//   Hero:   单张全幅电影海报（未观看/无票根/未看完；无封装海报则每次启动随机截帧）
//   Body:   Fladder 横版续播大卡 + 圆角筛选胶囊 + 极简海报墙（Folia PICTURE 揭画动效）
//   Wall:   Folia Bravais 晶格分镜故事墙全屏覆盖层
// 回退契约与 LibraryView 完全一致，Main.qml 双 Loader 运行时热切换；原 LibraryView.qml 零改动。
Item {
    id: libView

    property string folderFilter: ""
    property bool routeActive: true
    property bool detailWarmed: false
    property string searchQuery: ""
    property string activeFilter: "all"
    property real initialScrollY: 0
    property int initialHeroIndex: 0
    property int selectedIndex: 0
    readonly property int heroIndex: selectedIndex
    property var selectedDetail: null
    property bool storyboardOpen: false
    property bool sortMenuOpen: false
    property bool scanBarOpen: false
    property real sortPopupX: 0
    property real sortPopupY: 0
    property int displayLimit: 36
    property int entranceEpoch: 0
    property int columnGroupIdx: 0
    property bool bodyRevealed: false
    property string scanDirText: (Hub.settings && Hub.settings.lastScanDir) ? String(Hub.settings.lastScanDir) : ""

    readonly property bool detailOpen: selectedDetail !== null
    readonly property var showcaseOverlayItem: homeTicketShowcaseLoader.item
    readonly property bool showcaseOpen: showcaseOverlayItem ? showcaseOverlayItem.open : false
    readonly property bool popoversOpen: sortMenuOpen || storyboardOpen

    signal playMedia(string path, double resumeSec, bool directHdr, string title, int sourceId)
    signal playQueue(var items, int startIdx)
    signal scanRequested(string folderPath)
    signal indexDialoguesRequested()
    signal openFileRequested()
    signal openUrlRequested()
    signal openHistoryRequested()
    signal openServersRequested()
    signal openTicketsRequested()
    signal folderFilterSelected(string folderPath)
    signal clearFolderFilterRequested()
    signal clearSearchRequested()
    signal removeFolderBookmarkRequested(string folderPath, string folderName)
    signal filterChanged(string filterId)
    signal confirmDeleteMedia(string path, string title)
    signal confirmDeleteTicket(int id, string title)
    signal posterContextMenuRequested(real gx, real gy, var item)
    signal scrollPositionUpdated(real yVal)
    signal heroIndexUpdated(int idx)

    // Smooth theme palette (#e8e5e1 light / #11181b dark)
    function mixColor(lh, dh, t) {
        var a = Qt.color(lh), b = Qt.color(dh)
        var c = Math.max(0, Math.min(1, t))
        return Qt.rgba(a.r + (b.r - a.r) * c, a.g + (b.g - a.g) * c, a.b + (b.b - a.b) * c, 1.0)
    }
    property real themeMix: Theme.darkMode ? 1.0 : 0.0
    Behavior on themeMix { NumberAnimation { duration: 500; easing.type: Easing.OutCubic } }
    readonly property real tb: themeMix
    readonly property color rlPaper: mixColor("#e8e5e1", "#11181b", tb)
    readonly property color rSurface: mixColor("#efece7", "#172024", tb)
    readonly property color rInk: mixColor("#171a17", "#e0e3dc", tb)
    readonly property color rMuted: mixColor("#6e6b62", "#8f999a", tb)
    readonly property color rAccent: mixColor("#9b7247", "#c5a16b", tb)
    readonly property color rLine: Qt.rgba(rInk.r, rInk.g, rInk.b, 0.15)

    function closeDetail() { selectedDetail = null }
    function openDetail(item) {
        if (!item) return
        detailWarmed = true
        selectedDetail = item
        if (item.path && !item.detailsLoaded) Hub.fetchMediaDetails(item.path)
    }
    function closeShowcase() {
        if (showcaseOverlayItem) showcaseOverlayItem.dismiss()
        storyboardOpen = false
        closeDetail()
    }
    function closePopovers() {
        sortMenuOpen = false
        scanBarOpen = false
        storyboardOpen = false
    }
    function switchToLegacy() {
        closePopovers(); closeDetail()
        homeFlick.contentY = 0
        scrollPositionUpdated(0)
        Theme.homeShell = "legacy"
        Hub.setSetting("homeShell", "legacy")
    }
    function toggleTheme() {
        var next = Theme.darkMode ? "light" : "dark"
        Theme.applyThemePreference(next, typeof Desktop !== "undefined" ? Desktop.systemDark : false)
        Hub.setSetting("themePreference", next)
        Hub.setSetting("darkMode", Theme.darkMode ? "1" : "0")
    }

    function isAudioContainer(c) {
        var low = String(c || "").toLowerCase()
        return low === "flac" || low === "wav" || low === "mp3" || low === "aac" || low === "m4a" || low === "ogg"
    }
    function playItem(item) {
        if (!item || !item.path) return
        if (item.episodes && item.episodes.length > 1) playQueue(item.episodes, 0)
        else playMedia(item.path, item.isWatched ? 0 : Number(item.resumeSec || 0), false, item.title || "", item.sourceId || 0)
    }
    function toggleFav(item) {
        if (!item) return
        Hub.toggleFavorite(item.path, item.sourceId || 0)
    }
    function localArt(p) {
        if (!p) return ""
        var s = String(p)
        return s.indexOf("/") === 0 ? ("file://" + s) : s
    }
    function heroMetaLine(it) {
        if (!it) return ""
        var parts = []
        if (it.year && Number(it.year) > 1900) parts.push(String(it.year))
        var dur = Number(it.durationSec || 0)
        if (dur >= 60) {
            var mins = Math.round(dur / 60)
            var h = Math.floor(mins / 60), m = mins % 60
            parts.push(h > 0 ? (h + "h" + (m > 0 ? (" " + m + "m") : "")) : (m + "m"))
        }
        var badges = it.badges || []
        var res = "", codec = "", audio = ""
        for (let i = 0; i < badges.length; ++i) {
            var b = String(badges[i]).toUpperCase()
            if (!res && (b === "4K" || b === "2160P" || b === "1080P" || b === "720P")) res = (b === "2160P" ? "4K" : b)
            if (!codec && (b === "HEVC" || b === "AV1" || b === "AVC" || b === "H.265" || b === "H.264")) codec = (b === "H.265" ? "HEVC" : (b === "H.264" ? "AVC" : b))
            if (!audio && (b === "ATMOS" || b === "TRUEHD" || b === "FLAC" || b === "DTS")) audio = (b === "TRUEHD" ? "TrueHD" : (b === "FLAC" ? "Hi-Res" : "Dolby Atmos"))
        }
        if (!res && it.container) res = String(it.container).toUpperCase()
        if (res) parts.push(res)
        if (codec) parts.push(codec)
        if (audio) parts.push(audio)
        return parts.join(" · ")
    }

    readonly property var rawItems: {
        var _a = Hub.libraryItems, _b = Hub.libraryModel.count, _c = Hub.libraryModel.sortBy, _d = Hub.libraryModel.sortAsc
        return Hub.libraryModel.displayItems(0, 800)
    }
    function matchesFilter(it, f) {
        if (!it) return false
        if (f === "all") return true
        if (f === "4k") {
            var b = it.badges || []
            for (let i = 0; i < b.length; ++i) {
                let u = String(b[i]).toUpperCase()
                if (u.indexOf("4K") >= 0 || u.indexOf("HDR") >= 0 || u.indexOf("DV") >= 0 || u.indexOf("2160") >= 0) return true
            }
            return false
        }
        if (f === "series") return (it.episodeCount || 0) > 1
        if (f === "unwatched") return !it.isWatched && Number(it.resumeSec || 0) < 2
        if (f === "favorites") return !!it.isFavorite
        return true
    }
    readonly property var filteredItems: {
        var src = rawItems, out = []
        var q = searchQuery.trim().toLowerCase()
        for (let i = 0; i < src.length; ++i) {
            let it = src[i]
            if (!it || it.isExtra || isAudioContainer(it.container)) continue
            if (folderFilter.length > 0 && String(it.path || "").indexOf(folderFilter) !== 0) continue
            if (q.length > 0 && String(it.title || "").toLowerCase().indexOf(q) < 0) continue
            if (!matchesFilter(it, activeFilter)) continue
            out.push(it)
        }
        return out
    }
    readonly property var archiveItems: filteredItems
    readonly property var shownItems: filteredItems.slice(0, displayLimit)
    readonly property var safeSelectedIdx: Math.max(0, Math.min(selectedIndex, Math.max(0, archiveItems.length - 1)))
    readonly property var selectedItem: archiveItems.length > 0 ? archiveItems[safeSelectedIdx] : null
    readonly property string selectedArtUrl: {
        if (!selectedItem) return ""
        var b = selectedItem.backdropPath ? String(selectedItem.backdropPath) : ""
        return localArt(b)
    }
    readonly property string selectedPosterUrl: {
        if (!selectedItem) return ""
        return localArt(selectedItem.posterPath || "")
    }

    readonly property var continueWatchingItems: {
        var src = Hub.historyItems || [], out = []
        for (let i = 0; i < src.length && out.length < 8; ++i) {
            let it = src[i]
            if (it && !it.isWatched && Number(it.resumeSec || 0) > 2) out.push(it)
        }
        return out
    }
    readonly property var allTickets: (Hub.tickets || []).slice(0, 5)

    readonly property var filterOptions: [
        { id: "all", label: "全部" },
        { id: "4k", label: "4K" },
        { id: "series", label: "剧集" },
        { id: "unwatched", label: "未看" },
        { id: "favorites", label: "收藏" }
    ]

    function stepArchive(d) {
        var n = archiveItems.length
        if (n <= 1) return
        selectedIndex = ((safeSelectedIdx + d) % n + n) % n
    }
    function selectMatrixIndex(idx) {
        if (idx < 0 || idx >= archiveItems.length) return
        selectedIndex = idx
    }
    function openActiveArchive() { if (selectedItem) openDetail(selectedItem) }
    function openFilmStoryboardStage(a, b) { storyboardOpen = true }
    function showArchiveStage() { storyboardOpen = false }

    onRouteActiveChanged: if (!libView.routeActive) libView.closePopovers()
    onVisibleChanged: if (!libView.visible) libView.closePopovers()
    onSelectedIndexChanged: libView.heroIndexUpdated(libView.selectedIndex)
    onActiveFilterChanged: {
        libView.selectedIndex = 0
        if (libView.bodyRevealed) libView.entranceEpoch++
        Qt.callLater(function() { photoWall.triggerReveal() })
    }

    readonly property real heroHeight: Math.max(660, Math.round(height))
    readonly property real bodySnapY: heroHeight
    readonly property real libraryRevealY: bodySnapY
    readonly property bool heroDominant: homeFlick.contentY < bodySnapY * 0.45
    property double snapLockUntilMs: 0
    function clampScrollY(v) { return Math.max(0, Math.min(v, Math.max(0, homeFlick.contentHeight - homeFlick.height))) }
    function snapTo(v, durMs) {
        var target = clampScrollY(v)
        if (Theme.reducedMotion) { scrollAnim.stop(); homeFlick.contentY = target; return }
        if (scrollAnim.running && Math.abs(scrollAnim.to - target) < 0.5) return
        scrollAnim.stop()
        scrollAnim.to = target
        scrollAnim.duration = durMs || 340
        scrollAnim.easing.type = Easing.OutQuint
        scrollAnim.start()
    }
    function freeScrollTo(v) {
        var target = clampScrollY(v)
        if (Theme.reducedMotion) { scrollAnim.stop(); homeFlick.contentY = target; return }
        scrollAnim.stop()
        scrollAnim.to = target
        scrollAnim.duration = 240
        scrollAnim.easing.type = Easing.OutCubic
        scrollAnim.start()
    }
    function smoothScrollTo(v) { snapTo(v, 340) }
    function scrollToLibrary() { snapTo(bodySnapY, 340) }
    function scrollToHeroTop() { snapTo(0, 340) }

    NumberAnimation { id: scrollAnim; target: homeFlick; property: "contentY"; duration: 340; easing.type: Easing.OutQuint }

    Shortcut { sequence: "Left"; enabled: libView.routeActive && !libView.detailOpen && !libView.storyboardOpen && !libView.showcaseOpen; onActivated: libView.stepArchive(-1) }
    Shortcut { sequence: "Right"; enabled: libView.routeActive && !libView.detailOpen && !libView.storyboardOpen && !libView.showcaseOpen; onActivated: libView.stepArchive(1) }

    Rectangle { anchors.fill: parent; color: libView.rlPaper }

    Flickable {
        id: homeFlick
        anchors.fill: parent
        contentWidth: width
        contentHeight: scrollCol.height
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        onContentYChanged: {
            libView.scrollPositionUpdated(contentY)
            if (!libView.bodyRevealed && contentY > libView.heroHeight * 0.22) {
                libView.bodyRevealed = true
                libView.entranceEpoch++
            }
        }

        WheelHandler {
            target: homeFlick
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            onWheel: function(e) {
                e.accepted = true
                var rawY = e.pixelDelta.y !== 0 ? e.pixelDelta.y : e.angleDelta.y
                if (Math.abs(rawY) < 0.5) return
                var now = Date.now()
                // Trackpad inertia tail guard: never re-trigger or reverse a committed section snap
                if (now < libView.snapLockUntilMs) return
                var goingDown = rawY < 0  // wheel down / two-finger upward scroll -> contentY increases
                var bodyY = libView.clampScrollY(libView.bodySnapY)
                var edgeZone = 72
                var curY = homeFlick.contentY
                if (goingDown) {
                    if (curY < bodyY - edgeZone) {
                        libView.snapLockUntilMs = now + 520
                        libView.snapTo(bodyY, 340)
                    } else {
                        var stepD = e.pixelDelta.y !== 0 ? (-rawY * 1.15) : (-rawY * 1.5)
                        var baseD = scrollAnim.running ? scrollAnim.to : curY
                        libView.freeScrollTo(baseD + stepD)
                    }
                } else {
                    if (curY <= bodyY + edgeZone) {
                        if (curY > 1) {
                            libView.snapLockUntilMs = now + 520
                            libView.snapTo(0, 340)
                        }
                    } else {
                        var stepU = e.pixelDelta.y !== 0 ? (-rawY * 1.15) : (-rawY * 1.5)
                        var baseU = scrollAnim.running ? scrollAnim.to : curY
                        libView.freeScrollTo(baseU + stepU)
                    }
                }
            }
        }

        Item {
            id: scrollCol
            width: homeFlick.width
            height: heroSec.height + bodySec.height + bottomBreath.height

            // ================= HERO: 单张全幅电影海报 / 票根静帧 =================
            Item {
                id: heroSec
                width: parent.width
                height: libView.heroHeight

                Rectangle { anchors.fill: parent; color: libView.rlPaper }

                PhotoWallHero {
                    id: photoWall
                    anchors.fill: parent
                    item: libView.selectedItem
                    tickets: Hub.tickets || []
                    paper: libView.rlPaper
                    darkMode: Theme.darkMode
                    reducedMotion: Theme.reducedMotion
                    onPlayRequested: function(it) { libView.playItem(it) }
                }

                // Top-center: minimal 2-char filter pills
                Row {
                    anchors.horizontalCenter: parent.horizontalCenter
                    y: 66
                    z: 12
                    spacing: 8

                    FilterPillsRow {
                        options: libView.filterOptions
                        current: libView.activeFilter
                        accent: libView.rAccent
                        ink: Theme.darkMode ? "#e8e6e0" : "#2b2822"
                        paper: Theme.darkMode ? "#101216" : "#f6f3ec"
                        lineColor: Theme.darkMode ? "#24ffffff" : "#24181612"
                        darkTextOnAccent: Theme.darkMode
                        onPicked: function(fid) { libView.activeFilter = fid; libView.filterChanged(fid) }
                    }
                    Rectangle {
                        visible: libView.folderFilter.length > 0
                        width: 30; height: 30; radius: 15
                        color: libView.rAccent
                        Text { anchors.centerIn: parent; text: "×"; color: "#11181b"; font.pixelSize: 16; font.weight: Font.Bold }
                        MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: libView.clearFolderFilterRequested() }
                    }
                }

                // Bottom-left: serif film title + Play / Info (only essential words)
                Item {
                    anchors.left: parent.left; anchors.leftMargin: 36
                    anchors.bottom: parent.bottom; anchors.bottomMargin: 34
                    z: 12
                    readonly property real maxTitleW: Math.max(180, Math.min(620, libView.width * 0.46))
                    readonly property string metaText: libView.heroMetaLine(libView.selectedItem)
                    width: Math.max(heroTitle.width, metaTxt.width)
                    height: heroTitle.height + (metaTxt.visible ? (metaTxt.height + 6) : 0) + 14 + playRow.height

                    Text {
                        id: heroTitle
                        anchors.left: parent.left; anchors.top: parent.top
                        width: Math.min(implicitWidth, parent.maxTitleW)
                        text: libView.selectedItem ? String(libView.selectedItem.title || "") : "片库空空如也"
                        color: libView.rInk
                        font.family: Theme.fontSerif
                        font.pixelSize: Math.min(38, Math.max(24, Math.round(libView.width * 0.027)))
                        font.weight: Font.DemiBold
                        font.letterSpacing: -0.4
                        elide: Text.ElideRight
                    }

                    Text {
                        id: metaTxt
                        anchors.left: parent.left
                        anchors.top: heroTitle.bottom; anchors.topMargin: 6
                        visible: parent.metaText.length > 0
                        text: parent.metaText
                        color: Qt.rgba(libView.rInk.r, libView.rInk.g, libView.rInk.b, 0.72)
                        font.family: Theme.fontSans
                        font.pixelSize: 12
                        font.weight: Font.Medium
                        font.letterSpacing: 0.4
                    }

                    Row {
                        id: playRow
                        anchors.left: parent.left
                        anchors.top: metaTxt.visible ? metaTxt.bottom : heroTitle.bottom; anchors.topMargin: 14
                        spacing: 10

                        Rectangle {
                            width: playRowInner.implicitWidth + 30
                            height: 40
                            radius: 20
                            color: playMa.containsMouse ? Qt.lighter(libView.rAccent, 1.12) : libView.rAccent

                            Row {
                                id: playRowInner
                                anchors.centerIn: parent
                                spacing: 7
                                VectorIcon { name: "play"; size: 14; color: Theme.darkMode ? "#11181b" : "#ffffff"; anchors.verticalCenter: parent.verticalCenter }
                                Text {
                                    text: "播放"
                                    color: Theme.darkMode ? "#11181b" : "#ffffff"
                                    font.family: Theme.fontSans
                                    font.pixelSize: 13; font.weight: Font.DemiBold
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                            }
                            MouseArea { id: playMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: libView.playItem(libView.selectedItem) }
                        }

                        Rectangle {
                            width: 40; height: 40; radius: 20
                            color: infoMa.containsMouse ? libView.rSurface : Qt.rgba(libView.rlPaper.r, libView.rlPaper.g, libView.rlPaper.b, 0.55)
                            border.width: 1; border.color: infoMa.containsMouse ? libView.rAccent : libView.rLine
                            VectorIcon { anchors.centerIn: parent; name: "info"; size: 16; color: libView.rInk }
                            MouseArea { id: infoMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: libView.openActiveArchive() }
                        }
                    }
                }

                // Bottom-right: frosted theme toggle circle (topbar theme toggle hides in this Hero state)
                Rectangle {
                    id: heroThemeCircle
                    anchors.right: parent.right; anchors.rightMargin: 36
                    anchors.bottom: parent.bottom; anchors.bottomMargin: 34
                    z: 12
                    width: 40; height: 40; radius: 20
                    color: themeCircleMa.containsMouse ? libView.rSurface : Qt.rgba(libView.rlPaper.r, libView.rlPaper.g, libView.rlPaper.b, 0.62)
                    border.width: 1; border.color: themeCircleMa.containsMouse ? libView.rAccent : libView.rLine
                    scale: themeCircleMa.pressed ? 0.92 : 1.0
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }
                    Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
                    VectorIcon {
                        anchors.centerIn: parent
                        name: Theme.darkMode ? "sun" : "moon"
                        size: 16
                        color: themeCircleMa.containsMouse ? libView.rAccent : libView.rInk
                    }
                    MouseArea {
                        id: themeCircleMa
                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: libView.toggleTheme()
                    }
                }
            }

            // ================= BODY: Fladder 横卡 + 极简海报墙 =================
            Item {
                id: bodySec
                y: heroSec.height
                width: parent.width
                height: bodyCol.implicitHeight + 44

                Rectangle { anchors.fill: parent; color: libView.rlPaper }

                Column {
                    id: bodyCol
                    x: 34
                    width: parent.width - 68
                    spacing: 26

                    Item { width: 1; height: 52 }

                    // Continue watching — pure 16:9 image cards
                    Column {
                        width: parent.width
                        spacing: 14
                        visible: libView.continueWatchingItems.length > 0

                        Item {
                            width: parent.width
                            height: 24
                            Text {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                text: "继续观看"
                                color: libView.rInk
                                font.family: Theme.fontSans; font.pixelSize: 16; font.weight: Font.DemiBold
                            }
                            Item {
                                anchors.right: parent.right
                                width: 28; height: 24
                                VectorIcon { anchors.centerIn: parent; name: "arrow-right"; size: 15; color: libView.rMuted }
                                MouseArea { anchors.fill: parent; anchors.margins: -6; cursorShape: Qt.PointingHandCursor; onClicked: libView.openHistoryRequested() }
                            }
                        }

                        Row {
                            width: parent.width
                            spacing: 18
                            Repeater {
                                model: libView.continueWatchingItems.slice(0, bodyCol.width > 1100 ? 4 : 3)
                                delegate: ArchiveResumeCard {
                                    required property var modelData
                                    width: (bodyCol.width - 18 * ((bodyCol.width > 1100 ? 4 : 3) - 1)) / (bodyCol.width > 1100 ? 4 : 3)
                                    itemData: modelData
                                    accentColor: libView.rAccent
                                    bgColor: libView.rlPaper
                                    onPlayRequested: function(it) { libView.playItem(it) }
                                    onDetailRequested: function(it) { libView.openDetail(it) }
                                    onContextMenuRequested: function(gx, gy, it) { libView.posterContextMenuRequested(gx, gy, it) }
                                }
                            }
                        }
                    }

                    // Filter toolbar
                    Item {
                        width: parent.width
                        height: 32

                        Row {
                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                            spacing: 10

                            FilterPillsRow {
                                anchors.verticalCenter: parent.verticalCenter
                                options: libView.filterOptions
                                current: libView.activeFilter
                                accent: libView.rAccent
                                ink: libView.rInk
                                paper: libView.rlPaper
                                lineColor: libView.rLine
                                darkTextOnAccent: Theme.darkMode
                                onPicked: function(fid) { libView.activeFilter = fid; libView.filterChanged(fid) }
                            }

                            Rectangle {
                                visible: libView.searchQuery.trim().length > 0
                                height: 28; width: homeSearchChipRow.implicitWidth + 16; radius: 14
                                color: libView.rSurface
                                border.width: 1; border.color: libView.rAccent
                                anchors.verticalCenter: parent.verticalCenter
                                Row {
                                    id: homeSearchChipRow
                                    anchors.centerIn: parent; spacing: 6
                                    Text {
                                        text: "搜索：“" + (libView.searchQuery.trim().length > 14 ? (libView.searchQuery.trim().slice(0, 13) + "…") : libView.searchQuery.trim()) + "”"
                                        color: libView.rInk; font.pixelSize: 11; font.weight: Font.Medium
                                        anchors.verticalCenter: parent.verticalCenter
                                    }
                                    VectorIcon { name: "close"; size: 10; color: libView.rMuted; anchors.verticalCenter: parent.verticalCenter }
                                }
                                MouseArea {
                                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onClicked: libView.clearSearchRequested()
                                }
                            }
                        }

                        Row {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                            spacing: 8
                            IconButton {
                                iconName: "layers"
                                compact: true
                                buttonHeight: 32
                                tooltip: "切回经典视图"
                                onClicked: libView.switchToLegacy()
                            }
                            Rectangle {
                                width: 32; height: 32; radius: 16
                                color: libView.sortMenuOpen ? libView.rAccent : "transparent"
                                border.width: 1; border.color: libView.rLine
                                VectorIcon { anchors.centerIn: parent; name: "sort"; size: 15; color: libView.sortMenuOpen ? "#11181b" : libView.rInk }
                                MouseArea {
                                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                    onClicked: {
                                        var p = mapToItem(libView, -116, 40)
                                        libView.sortPopupX = Math.max(16, p.x)
                                        libView.sortPopupY = p.y
                                        libView.sortMenuOpen = !libView.sortMenuOpen
                                    }
                                }
                            }
                            Rectangle {
                                width: 32; height: 32; radius: 16
                                color: libView.scanBarOpen ? libView.rAccent : "transparent"
                                border.width: 1; border.color: libView.rLine
                                VectorIcon { anchors.centerIn: parent; name: "folder-open"; size: 15; color: libView.scanBarOpen ? "#11181b" : libView.rInk }
                                MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: libView.scanBarOpen = !libView.scanBarOpen }
                            }
                            Rectangle {
                                width: 32; height: 32; radius: 16; color: "transparent"; border.width: 1; border.color: libView.rLine
                                VectorIcon { anchors.centerIn: parent; name: "subtitles"; size: 15; color: libView.rInk }
                                MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: libView.indexDialoguesRequested() }
                            }
                        }
                    }

                    Item {
                        width: parent.width
                        height: libView.scanBarOpen ? 40 : 0
                        visible: height > 0
                        Rectangle {
                            anchors.left: parent.left; anchors.right: scanBtn.left; anchors.rightMargin: 10; anchors.verticalCenter: parent.verticalCenter
                            height: 34; radius: 17; color: libView.rSurface; border.width: 1; border.color: libView.rAccent
                            TextInput {
                                anchors.left: parent.left; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                anchors.leftMargin: 14; anchors.rightMargin: 14
                                text: libView.scanDirText; color: libView.rInk; font.pixelSize: 12; clip: true
                                onTextChanged: libView.scanDirText = text
                                Keys.onReturnPressed: libView.scanRequested(text)
                            }
                        }
                        Rectangle {
                            id: scanBtn; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                            width: 76; height: 34; radius: 17; color: libView.rAccent
                            Text { anchors.centerIn: parent; text: "扫描"; color: "#11181b"; font.pixelSize: 12; font.weight: Font.Bold }
                            MouseArea { anchors.fill: parent; onClicked: libView.scanRequested(libView.scanDirText) }
                        }
                    }

                    // Poster wall — Folia PICTURE uncover on entry
                    Grid {
                        id: posterGrid
                        property int cols: libView.width < 1060 ? 4 : (libView.width < 1360 ? 5 : 6)
                        property real cellW: Math.floor((posterGrid.width - (posterGrid.cols - 1) * posterGrid.columnSpacing) / posterGrid.cols)
                        width: parent.width
                        columns: posterGrid.cols
                        columnSpacing: 20; rowSpacing: 22

                        Repeater {
                            model: libView.shownItems
                            delegate: Item {
                                id: cw
                                required property var modelData
                                required property int index
                                width: posterGrid.cellW
                                height: pc.height

                                ArchiveUncover {
                                    id: unc
                                    width: posterGrid.cellW
                                    height: pc.height
                                    playOnStart: false

                                    PosterCard {
                                        id: pc
                                        width: posterGrid.cellW
                                        landscapeMode: false
                                        itemData: cw.modelData
                                        onClicked: function(it) { libView.openDetail(it) }
                                        onPlayClicked: function(it) { libView.playItem(it) }
                                        onFavoriteToggled: function(it) { libView.toggleFav(it) }
                                        onContextMenuRequested: function(gx, gy, it) { libView.posterContextMenuRequested(gx, gy, it) }
                                    }
                                }
                                SequentialAnimation {
                                    id: enterSeq
                                    PauseAnimation { duration: Math.min(cw.index, 16) * 34 }
                                    ScriptAction { script: unc.play() }
                                }
                                Connections {
                                    target: libView
                                    function onEntranceEpochChanged() {
                                        if (libView.bodyRevealed) enterSeq.restart()
                                    }
                                }
                            }
                        }
                    }

                    // Cinema ticket stills — explicit section header + 16:9 12px-rounded strip
                    Column {
                        width: parent.width
                        spacing: 12
                        visible: libView.allTickets.length > 0

                        Row {
                            spacing: 10
                            Text {
                                text: "观影票根"
                                color: libView.rInk
                                font.family: Theme.fontSans; font.pixelSize: 16; font.weight: Font.DemiBold
                            }
                            Text {
                                anchors.verticalCenter: parent.verticalCenter
                                text: libView.allTickets.length + " 张收藏静帧 · 点击装裱"
                                color: libView.rMuted
                                font.family: Theme.fontSans; font.pixelSize: 12
                            }
                        }

                        Row {
                            width: parent.width
                            spacing: 18

                            Repeater {
                                model: libView.allTickets.slice(0, 5)
                                delegate: Rectangle {
                                    id: tkCard
                                    required property var modelData
                                    width: (parent.width - 4 * 18) / 5
                                    height: Math.round(width * 9 / 16)
                                    radius: 12
                                    clip: true
                                    color: libView.rSurface
                                    border.width: 1
                                    border.color: tkMa.containsMouse ? Qt.rgba(libView.rAccent.r, libView.rAccent.g, libView.rAccent.b, 0.6) : Theme.cardRim

                                    Item {
                                        anchors.fill: parent
                                        scale: tkMa.containsMouse ? 1.04 : 1.0
                                        Behavior on scale { NumberAnimation { duration: 260; easing.type: Easing.OutQuint } }
                                        RoundedImage {
                                            anchors.fill: parent
                                            source: tkCard.modelData.stillPath ? libView.localArt(tkCard.modelData.stillPath) : ""
                                            radius: 12
                                            maxDecodeWidth: 480
                                        }
                                    }
                                    MouseArea {
                                        id: tkMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                        onClicked: {
                                            homeTicketShowcaseLoader.pendingTicket = tkCard.modelData
                                            homeTicketShowcaseLoader.pendingSerial = 1
                                            if (libView.showcaseOverlayItem) libView.showcaseOverlayItem.present(tkCard.modelData, 1)
                                            else homeTicketShowcaseLoader.active = true
                                        }
                                    }
                                }
                            }
                        }
                    }

                    // Quiet footer (only shown when more posters remain)
                    Item {
                        width: parent.width
                        visible: libView.shownItems.length < libView.filteredItems.length
                        height: visible ? 24 : 0
                        Text {
                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                            text: "加载更多影片 (" + libView.shownItems.length + " / " + libView.filteredItems.length + ") +"
                            color: libView.rMuted; font.pixelSize: 12
                            MouseArea { anchors.fill: parent; anchors.margins: -8; cursorShape: Qt.PointingHandCursor; onClicked: libView.displayLimit += 36 }
                        }
                    }
                }
            }

            // Bottom breathing space ensures heroHeight scroll target is always reachable
            Item {
                id: bottomBreath
                width: parent.width
                height: Math.max(40, homeFlick.height - bodySec.height)
            }
        }
    }

    // Sort popover
    MouseArea { anchors.fill: parent; z: 35; visible: libView.sortMenuOpen; onClicked: libView.sortMenuOpen = false }

    Rectangle {
        z: 38
        x: libView.sortPopupX; y: libView.sortPopupY
        width: 148
        height: sortCol.implicitHeight + 12
        radius: 12
        color: libView.rSurface
        border.width: 1; border.color: libView.rLine
        visible: libView.sortMenuOpen

        Column {
            id: sortCol
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.topMargin: 6
            Repeater {
                model: [{ id: "recent", label: "最近" }, { id: "title", label: "片名" }, { id: "year", label: "年份" }, { id: "rating", label: "评分" }, { id: "duration", label: "时长" }]
                delegate: Item {
                    required property var modelData
                    width: sortCol.width; height: 32
                    Text {
                        anchors.left: parent.left; anchors.leftMargin: 14; anchors.verticalCenter: parent.verticalCenter
                        text: modelData.label
                        color: Hub.libraryModel.sortBy === modelData.id ? libView.rAccent : libView.rInk
                        font.pixelSize: 12
                    }
                    MouseArea {
                        anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            if (Hub.libraryModel.sortBy === modelData.id) {
                                Hub.libraryModel.setSort(modelData.id, !Hub.libraryModel.sortAsc)
                            } else {
                                Hub.libraryModel.setSort(modelData.id, modelData.id === "title" || modelData.id === "spectrum")
                            }
                            Hub.setSetting("librarySortBy", Hub.libraryModel.sortBy)
                            Hub.setSetting("librarySortAsc", Hub.libraryModel.sortAsc ? "1" : "0")
                            libView.sortMenuOpen = false
                            if (libView.bodyRevealed) libView.entranceEpoch++
                        }
                    }
                }
            }
        }
    }

    Loader {
        id: detailLoader
        anchors.fill: parent
        z: 40
        active: libView.selectedDetail !== null || libView.detailWarmed
        sourceComponent: DetailSheet {
            itemData: libView.selectedDetail
            onClosed: libView.closeDetail()
            onPlayItem: function(item, directHdr) { libView.playMedia(item.path, item.resumeSec || 0, directHdr, item.title || "", item.sourceId || 0) }
            onPlayEpisodeQueue: function(eps, startIdx) { libView.playQueue(eps, startIdx) }
            onConfirmDeleteItem: function(item) { libView.confirmDeleteMedia(item.path, item.title || "未命名影片") }
        }
    }

    Loader {
        id: homeTicketShowcaseLoader
        anchors.fill: parent
        z: 45
        active: false
        property var pendingTicket: null
        property int pendingSerial: 1
        onLoaded: {
            if (libView.showcaseOverlayItem && pendingTicket) {
                libView.showcaseOverlayItem.present(pendingTicket, pendingSerial)
                pendingTicket = null
            }
        }
        sourceComponent: TicketPokerFanOverlay {
            onPlayRequested: function(path, resumeSec, title, sourceId) { libView.playMedia(path, resumeSec || 0, false, title, sourceId || 0) }
            onDeleteRequested: function(id, title) { libView.confirmDeleteTicket(id, title || "该观影票根") }
            onVisibleChanged: if (!visible && !open) Qt.callLater(function() { homeTicketShowcaseLoader.active = false })
        }
    }

    Component.onCompleted: {
        Hub.refreshTickets()
        Hub.refreshScrapbook()
        selectedIndex = initialHeroIndex
        homeFlick.contentY = clampScrollY(initialScrollY)
        if (homeFlick.contentY > heroHeight * 0.22) libView.bodyRevealed = true
    }
}
