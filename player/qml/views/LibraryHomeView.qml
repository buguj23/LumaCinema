pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// LumaCinema 首页 — 极简电影档案馆
//   Hero:   rhine-lab-music 原生 3D 磨砂阵列矩阵（RhineArchiveItem 单次 GPU 批绘）+ 选中盒体抬升映射电影画面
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
    signal removeFolderBookmarkRequested(string folderPath, string folderName)
    signal filterChanged(string filterId)
    signal confirmDeleteMedia(string path, string title)
    signal confirmDeleteTicket(int id, string title)
    signal posterContextMenuRequested(real gx, real gy, var item)
    signal scrollPositionUpdated(real yVal)
    signal heroIndexUpdated(int idx)

    // Rhine palette — exact match to RhineArchiveItem fog colors (#e8e5e1 light / #11181b dark)
    function mixColor(lh, dh, t) {
        var a = Qt.color(lh), b = Qt.color(dh)
        var c = Math.max(0, Math.min(1, t))
        return Qt.rgba(a.r + (b.r - a.r) * c, a.g + (b.g - a.g) * c, a.b + (b.b - a.b) * c, 1.0)
    }
    readonly property real tb: rhineArchive.themeBlend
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
        rhineArchive.cancelExtraction()
        rhineArchive.cancelMomentum()
        selectedIndex = ((safeSelectedIdx + d) % n + n) % n
        rhineArchive.emitSelectionRipple(selectedIndex, libView.columnGroupIdx)
    }
    function selectMatrixIndex(idx) {
        if (idx < 0 || idx >= archiveItems.length) return
        if (idx !== safeSelectedIdx) {
            selectedIndex = idx
            rhineArchive.emitSelectionRipple(idx, libView.columnGroupIdx)
        }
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
        Qt.callLater(function() { rhineArchive.triggerEntranceWave() })
    }

    readonly property real heroHeight: Math.max(660, Math.round(height))
    readonly property real libraryRevealY: heroHeight - 58

    function clampScrollY(v) { return Math.max(0, Math.min(v, Math.max(0, homeFlick.contentHeight - homeFlick.height))) }
    function smoothScrollTo(v) {
        if (Theme.reducedMotion) { homeFlick.contentY = clampScrollY(v); return }
        scrollAnim.stop()
        scrollAnim.to = clampScrollY(v)
        scrollAnim.restart()
    }
    function scrollToLibrary() { smoothScrollTo(libraryRevealY) }
    function scrollToHeroTop() { smoothScrollTo(0) }

    NumberAnimation { id: scrollAnim; target: homeFlick; property: "contentY"; duration: 680; easing.type: Easing.OutQuint }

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
            onWheel: function(e) {
                var dy = e.pixelDelta.y !== 0 ? e.pixelDelta.y : e.angleDelta.y * 0.42
                var base = scrollAnim.running ? scrollAnim.to : homeFlick.contentY
                scrollAnim.stop()
                scrollAnim.to = libView.clampScrollY(base - dy * 1.6)
                scrollAnim.duration = 380
                scrollAnim.start()
                e.accepted = true
            }
        }

        Item {
            id: scrollCol
            width: homeFlick.width
            height: heroSec.height + bodySec.height

            // ================= HERO: Rhine Lab 原生 3D 胶片阵列 + 抬升画面 =================
            Item {
                id: heroSec
                width: parent.width
                height: libView.heroHeight

                Rectangle { anchors.fill: parent; color: libView.rlPaper }

                RhineArchiveItem {
                    id: rhineArchive
                    objectName: "rhineArchive"
                    anchors.fill: parent
                    darkTheme: Theme.darkMode
                    ticketCount: libView.archiveItems.length
                    selectedIndex: libView.safeSelectedIdx
                    columnGroup: libView.columnGroupIdx
                    previewLift: libView.archiveItems.length > 0 ? 1.45 : 0.0
                    ticketColors: []
                    activeBarcode: []
                    reducedMotion: Theme.reducedMotion
                    animEnabled: libView.visible && libView.routeActive && !libView.storyboardOpen && !libView.detailOpen

                    onDraggedSelectionStep: function(newIdx, newCol) {
                        if (newCol !== libView.columnGroupIdx) libView.columnGroupIdx = newCol
                        if (newIdx !== libView.selectedIndex && newIdx >= 0 && newIdx < libView.archiveItems.length) {
                            libView.selectedIndex = newIdx
                        }
                    }
                }

                // Selected cassette front face — pure cinema artwork mapped by exact 4x4 homography
                Item {
                    id: slabFaceOverlay
                    objectName: "slabFaceOverlay"
                    x: 0; y: 0
                    width: rhineArchive.overlayWidth
                    height: Math.max(0, Math.min(rhineArchive.overlayHeight, rhineArchive.selectedOverlayClipHeight))
                    clip: true
                    z: 4
                    opacity: rhineArchive.selectedOverlayOpacity
                    visible: opacity > 0.02 && height > 2
                    transform: Matrix4x4 { matrix: rhineArchive.selectedTransform }

                    Item {
                        width: rhineArchive.overlayWidth
                        height: rhineArchive.overlayHeight

                        CrossfadeImage {
                            anchors.fill: parent
                            source: libView.selectedArtUrl
                            fallbackSource: libView.selectedPosterUrl
                        }
                        Rectangle {
                            anchors.fill: parent
                            color: "transparent"
                            border.width: 1
                            border.color: Qt.rgba(1, 1, 1, 0.18)
                        }
                    }
                }

                // Unified pointer interaction: parallax hover, 3D plane drag, click to select
                property real pDownX: 0
                property real pDownY: 0
                property bool pMoved: false
                property bool planeMode: false

                MouseArea {
                    id: matrixMa
                    anchors.fill: parent
                    z: 6
                    hoverEnabled: true
                    cursorShape: libView.planeMode ? Qt.ClosedHandCursor : (hoveredSlabIdx >= 0 ? Qt.PointingHandCursor : Qt.OpenHandCursor)
                    property int hoveredSlabIdx: rhineArchive.hoveredIndex

                    onPressed: function(mouse) {
                        libView.pDownX = mouse.x
                        libView.pDownY = mouse.y
                        libView.pMoved = false
                        libView.planeMode = false
                        rhineArchive.cancelMomentum()
                    }
                    onPositionChanged: function(mouse) {
                        if (width <= 0 || height <= 0) return
                        rhineArchive.setPointerNormalized(mouse.x / width - 0.5, mouse.y / height - 0.5)
                        if (!pressed) return
                        var dx = mouse.x - libView.pDownX, dy = mouse.y - libView.pDownY
                        if (Math.hypot(dx, dy) > 8) libView.pMoved = true
                        if (libView.pMoved && !libView.planeMode) {
                            libView.planeMode = true
                            rhineArchive.beginPlaneDrag(libView.pDownX, libView.pDownY, Date.now() - 16)
                        }
                        if (libView.planeMode) rhineArchive.updatePlaneDrag(mouse.x, mouse.y, Date.now())
                    }
                    onReleased: function(mouse) {
                        if (libView.planeMode) {
                            rhineArchive.endPlaneDrag(Date.now(), true)
                        } else if (!libView.pMoved) {
                            var idx = rhineArchive.hitTestTicket(mouse.x, mouse.y)
                            if (idx >= 0) libView.selectMatrixIndex(idx)
                        }
                        libView.planeMode = false
                    }
                    onCanceled: {
                        if (libView.planeMode) rhineArchive.endPlaneDrag(Date.now(), false)
                        libView.planeMode = false
                    }
                    onExited: {
                        rhineArchive.setPointerNormalized(-99, -99)
                    }
                    onDoubleClicked: function(mouse) {
                        libView.playItem(libView.selectedItem)
                    }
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
                        ink: libView.rInk
                        paper: libView.rlPaper
                        lineColor: libView.rLine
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
                    width: heroTitle.width
                    height: heroTitle.height + playRow.height + 14

                    Text {
                        id: heroTitle
                        anchors.left: parent.left; anchors.top: parent.top
                        width: Math.min(implicitWidth, parent.maxTitleW)
                        text: libView.selectedItem ? String(libView.selectedItem.title || "") : "片库空空如也"
                        color: libView.rInk
                        font.family: "Noto Serif CJK SC"
                        font.pixelSize: Math.min(38, Math.max(24, Math.round(libView.width * 0.027)))
                        font.weight: Font.DemiBold
                        font.letterSpacing: -0.4
                        elide: Text.ElideRight
                    }

                    Row {
                        id: playRow
                        anchors.left: parent.left
                        anchors.top: heroTitle.bottom; anchors.topMargin: 14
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

                // Bottom-center: minimal archive index stepper (←  01 / 12  →)
                Row {
                    anchors.horizontalCenter: parent.horizontalCenter
                    anchors.bottom: parent.bottom; anchors.bottomMargin: 46
                    z: 12
                    spacing: 18

                    Text {
                        text: "←"
                        color: prevIdxMa.containsMouse ? libView.rAccent : libView.rInk
                        font.pixelSize: 18
                        anchors.verticalCenter: parent.verticalCenter
                        MouseArea { id: prevIdxMa; anchors.fill: parent; anchors.margins: -10; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: libView.stepArchive(-1) }
                    }
                    Text {
                        text: libView.archiveItems.length > 0
                              ? (("0" + (libView.safeSelectedIdx + 1)).slice(-2) + " / " + ("0" + libView.archiveItems.length).slice(-2))
                              : "00 / 00"
                        color: libView.rMuted
                        font.family: Theme.fontMono; font.pixelSize: 11
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Text {
                        text: "→"
                        color: nextIdxMa.containsMouse ? libView.rAccent : libView.rInk
                        font.pixelSize: 18
                        anchors.verticalCenter: parent.verticalCenter
                        MouseArea { id: nextIdxMa; anchors.fill: parent; anchors.margins: -10; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: libView.stepArchive(1) }
                    }
                }

                // Bottom-right: 3 icon-only circles (storyboard wall / theme / scroll down)
                Row {
                    anchors.right: parent.right; anchors.rightMargin: 34
                    anchors.bottom: parent.bottom; anchors.bottomMargin: 34
                    z: 12
                    spacing: 10

                    Repeater {
                        model: [
                            { icon: "gallery", act: "board" },
                            { icon: Theme.darkMode ? "sun" : "moon", act: "theme" },
                            { icon: "chevron-down", act: "down" }
                        ]
                        delegate: Rectangle {
                            required property var modelData
                            width: 40; height: 40; radius: 20
                            color: icMa.containsMouse ? libView.rAccent : Qt.rgba(libView.rlPaper.r, libView.rlPaper.g, libView.rlPaper.b, 0.72)
                            border.width: 1; border.color: icMa.containsMouse ? libView.rAccent : libView.rLine
                            VectorIcon { anchors.centerIn: parent; name: modelData.icon; size: 16; color: icMa.containsMouse ? "#11181b" : libView.rInk }
                            MouseArea {
                                id: icMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    if (modelData.act === "board") libView.storyboardOpen = true
                                    else if (modelData.act === "theme") libView.toggleTheme()
                                    else if (modelData.act === "down") libView.scrollToLibrary()
                                }
                            }
                        }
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

                    Item { width: 1; height: 6 }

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

                        FilterPillsRow {
                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                            options: libView.filterOptions
                            current: libView.activeFilter
                            accent: libView.rAccent
                            ink: libView.rInk
                            paper: libView.rlPaper
                            lineColor: libView.rLine
                            darkTextOnAccent: Theme.darkMode
                            onPicked: function(fid) { libView.activeFilter = fid; libView.filterChanged(fid) }
                        }

                        Row {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                            spacing: 8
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

                    // Cinema ticket stills — pure image strip (no captions)
                    Row {
                        width: parent.width
                        spacing: 18
                        visible: libView.allTickets.length > 0

                        Repeater {
                            model: libView.allTickets
                            delegate: Rectangle {
                                required property var modelData
                                width: (parent.width - 4 * 18) / 5
                                height: width * 0.56
                                radius: 12
                                clip: true
                                color: libView.rSurface

                                Image {
                                    anchors.fill: parent
                                    source: modelData.stillPath ? libView.localArt(modelData.stillPath) : ""
                                    fillMode: Image.PreserveAspectCrop
                                    asynchronous: true
                                    scale: tkMa.containsMouse ? 1.05 : 1.0
                                    Behavior on scale { NumberAnimation { duration: 260; easing.type: Easing.OutQuint } }
                                }
                                MouseArea {
                                    id: tkMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onClicked: {
                                        homeTicketShowcaseLoader.pendingTicket = modelData
                                        homeTicketShowcaseLoader.pendingSerial = 1
                                        if (libView.showcaseOverlayItem) libView.showcaseOverlayItem.present(modelData, 1)
                                        else homeTicketShowcaseLoader.active = true
                                    }
                                }
                            }
                        }
                    }

                    // Quiet footer
                    Item {
                        width: parent.width
                        height: 24
                        Text {
                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                            text: libView.shownItems.length < libView.filteredItems.length ? "更多 +" : ""
                            color: libView.rMuted; font.pixelSize: 12
                            MouseArea { anchors.fill: parent; anchors.margins: -8; cursorShape: Qt.PointingHandCursor; onClicked: libView.displayLimit += 36 }
                        }
                        Text {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                            text: "切回经典"
                            color: libView.rMuted
                            font.family: Theme.fontSans; font.pixelSize: 11
                            MouseArea { anchors.fill: parent; anchors.margins: -10; cursorShape: Qt.PointingHandCursor; onClicked: libView.switchToLegacy() }
                        }
                    }
                }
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
                            if (Hub.libraryModel.sortBy === modelData.id) Hub.libraryModel.sortAsc = !Hub.libraryModel.sortAsc
                            else Hub.libraryModel.sortBy = modelData.id
                            Hub.setSetting("librarySortBy", Hub.libraryModel.sortBy)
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
        if (rhineArchive) rhineArchive.forceSnap(selectedIndex, 0)
        homeFlick.contentY = clampScrollY(initialScrollY)
        if (homeFlick.contentY > heroHeight * 0.22) libView.bodyRevealed = true
        Qt.callLater(function() { if (rhineArchive) rhineArchive.triggerEntranceWave() })
    }
}
