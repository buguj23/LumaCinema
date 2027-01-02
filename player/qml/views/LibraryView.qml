pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema
import QtQuick.Dialogs
import QtQuick.Window

// LumaCinema v0.6 — Full-Bleed Cinema Stage + Contact Sheet + Ticket Strip + Archival Poster Wall + Darkroom Light Table
Item {
    id: libView

    property string folderFilter: ""
    property bool routeActive: true
    property bool detailWarmed: false
    property string searchQuery: ""
    property string activeFilter: "all" // all | 4k | series | extras | favorites | unwatched
    property real initialScrollY: 0
    property int initialHeroIndex: 0
    property string prevSortBeforeLightTable: "recent"
    property bool prevSortAscBeforeLightTable: false
    property string viewMode: {
        var m = Hub.settings ? String(Hub.settings.libraryViewMode || "poster") : "poster"
        return (m === "gallery" || m === "list" || m === "lighttable") ? m : "poster"
    }
    onViewModeChanged: {
        if (viewMode === "lighttable") {
            if (Hub.libraryModel.sortBy !== "spectrum") {
                prevSortBeforeLightTable = Hub.libraryModel.sortBy
                prevSortAscBeforeLightTable = Hub.libraryModel.sortAsc
                Hub.libraryModel.setSort("spectrum", true)
            }
        } else if (Hub.libraryModel.sortBy === "spectrum") {
            Hub.libraryModel.setSort(prevSortBeforeLightTable || "recent", prevSortAscBeforeLightTable)
        }
    }
    property int heroIndex: 0
    property var selectedDetail: null
    readonly property bool detailOpen: selectedDetail !== null
    readonly property var showcaseOverlayItem: homeTicketShowcaseLoader.item
    readonly property bool showcaseOpen: showcaseOverlayItem ? showcaseOverlayItem.open : false
    readonly property bool popoversOpen: sortMenuOpen || folderMenuOpen
    function closeDetail() { selectedDetail = null }
    function openDetail(item) {
        if (!item) return
        detailWarmed = true
        selectedDetail = item
        if (item.path && !item.detailsLoaded) Hub.fetchMediaDetails(item.path)
    }
    function closeShowcase() { if (showcaseOverlayItem) showcaseOverlayItem.dismiss() }
    function closePopovers() { sortMenuOpen = false; folderMenuOpen = false }
    function openHomeTicketShowcase(ticketData, serialIdx) {
        homeTicketShowcaseLoader.pendingTicket = ticketData
        homeTicketShowcaseLoader.pendingSerial = serialIdx
        if (showcaseOverlayItem) {
            showcaseOverlayItem.present(ticketData, serialIdx)
        } else {
            homeTicketShowcaseLoader.active = true
        }
    }

    // 84% Cinema Stage Hero -> Naturally peeks 16% of Library / Light Canvas below the fold!
    readonly property real heroFullHeight: Math.max(440, Math.round(libView.height * 0.84))
    readonly property real heroCompactHeight: Math.max(320, Math.min(396, Math.round(libView.height * 0.44)))
    readonly property real libraryRevealY: Theme.homeStyle === "welcome" ? 0 : Math.max(0, heroFullHeight - heroCompactHeight)
    readonly property real currentScrollY: Math.max(0, posterGrid.contentY - posterGrid.originY)
    readonly property real heroCollapseRatio: libraryRevealY > 1 ? Math.max(0, Math.min(1, currentScrollY / libraryRevealY)) : 1.0

    function stepHero(delta) {
        if (heroPool.length <= 1) return
        heroIndex = (safeHeroIdx + delta + heroPool.length) % heroPool.length
    }

    function scrollToLibrary(instant) {
        if (Theme.homeStyle === "welcome") return
        var maxScroll = Math.max(0, posterGrid.contentHeight - posterGrid.height)
        var target = posterGrid.originY + Math.min(libraryRevealY, maxScroll)
        wheelGlideAnim.stop()
        wheelAnimating = false
        heroScrollAnim.stop()
        if (instant || Theme.reducedMotion) {
            posterGrid.contentY = target
        } else {
            heroScrollAnim.from = posterGrid.contentY
            heroScrollAnim.to = target
            heroScrollAnim.start()
        }
    }

    function scrollToHeroTop() {
        wheelGlideAnim.stop()
        wheelAnimating = false
        if (Theme.reducedMotion) {
            posterGrid.contentY = posterGrid.originY
        } else {
            heroScrollAnim.stop()
            heroScrollAnim.from = posterGrid.contentY
            heroScrollAnim.to = posterGrid.originY
            heroScrollAnim.start()
        }
    }

    property real wheelTargetY: 0
    property bool wheelAnimating: false

    function clampScrollY(yVal) {
        var maxScroll = Math.max(0, posterGrid.contentHeight - posterGrid.height)
        return Math.max(posterGrid.originY, Math.min(posterGrid.originY + maxScroll, yVal))
    }

    function applySilkyWheel(pixelDy, angleDy) {
        var maxScroll = Math.max(0, posterGrid.contentHeight - posterGrid.height)
        if (maxScroll <= 1) return

        // Native, uninterrupted free scrolling — no wheel hijack / forced snap.
        if (heroScrollAnim.running) heroScrollAnim.stop()
        if (Math.abs(pixelDy) > 0) {
            // Fast 1:1 zero-damping native trackpad / two-finger touch tracking
            wheelGlideAnim.stop()
            wheelAnimating = false
            posterGrid.contentY = clampScrollY(posterGrid.contentY - pixelDy * 1.35)
            wheelTargetY = posterGrid.contentY
        } else if (Math.abs(angleDy) > 0) {
            // Fast, crisp mouse wheel glide (240px/notch, zero syrup)
            let base = wheelAnimating ? wheelTargetY : posterGrid.contentY
            let step = -(angleDy / 120.0) * 240.0
            wheelTargetY = clampScrollY(base + step)
            if (Theme.reducedMotion) {
                posterGrid.contentY = wheelTargetY
            } else {
                wheelGlideAnim.stop()
                wheelGlideAnim.from = posterGrid.contentY
                wheelGlideAnim.to = wheelTargetY
                wheelAnimating = true
                wheelGlideAnim.start()
            }
        }
    }

    NumberAnimation {
        id: wheelGlideAnim
        target: posterGrid
        property: "contentY"
        duration: Theme.durFast
        easing.type: Theme.easeOutEmphasized
        onStopped: libView.wheelAnimating = false
    }

    NumberAnimation {
        id: heroScrollAnim
        target: posterGrid
        property: "contentY"
        duration: Theme.durDrawerExit
        easing.type: Theme.easeOutEmphasized
    }

    readonly property bool textInputFocused: {
        var w = libView.Window.window
        var f = w ? w.activeFocusItem : null
        return f !== null && f.hasOwnProperty("cursorVisible")
    }

    // Keyboard navigation on the full-screen Hero showcase (yields to any focused TextInput)
    Shortcut {
        sequence: "Left"
        enabled: libView.routeActive && !libView.detailOpen && !libView.showcaseOpen && !libView.popoversOpen
                 && libView.heroPool.length > 1 && libView.currentScrollY < libView.heroFullHeight * 0.72
                 && !libView.textInputFocused
        onActivated: libView.stepHero(-1)
    }
    Shortcut {
        sequence: "Right"
        enabled: libView.routeActive && !libView.detailOpen && !libView.showcaseOpen && !libView.popoversOpen
                 && libView.heroPool.length > 1 && libView.currentScrollY < libView.heroFullHeight * 0.72
                 && !libView.textInputFocused
        onActivated: libView.stepHero(1)
    }
    Shortcut {
        sequence: "Down"
        enabled: libView.routeActive && !libView.detailOpen && !libView.showcaseOpen && !libView.popoversOpen
                 && Theme.homeStyle !== "welcome" && libView.currentScrollY < 16
                 && !libView.textInputFocused
        onActivated: libView.scrollToLibrary(true)
    }
    property bool scanBarOpen: false
    property bool sortMenuOpen: false
    property bool folderMenuOpen: false
    property real sortPopupX: 0
    property real sortPopupY: 0
    property real folderPopupX: 0
    property real folderPopupY: 0
    property bool restoredScroll: false

    onHeroIndexChanged: heroIndexUpdated(heroIndex)

    Component.onCompleted: {
        if (initialHeroIndex > 0) heroIndex = initialHeroIndex
        restoreScrollTimer.start()
    }

    Timer {
        id: restoreScrollTimer
        interval: 30
        repeat: false
        onTriggered: {
            if (!libView.restoredScroll && libView.initialScrollY > 4 && posterGrid.contentHeight > posterGrid.height) {
                posterGrid.contentY = Math.min(posterGrid.originY + libView.initialScrollY,
                                               posterGrid.originY + Math.max(0, posterGrid.contentHeight - posterGrid.height))
            }
            libView.restoredScroll = true
            libView.scrollPositionUpdated(Math.max(0, posterGrid.contentY - posterGrid.originY))
        }
    }

    Connections {
        target: Hub
        function onMediaDetailsReady(path, details) {
            if (!libView.selectedDetail) return
            if (String(libView.selectedDetail.path || "") !== String(path || "")) return
            var merged = Object.assign({}, libView.selectedDetail, details)
            if (libView.selectedDetail.episodes) merged.episodes = libView.selectedDetail.episodes
            if (libView.selectedDetail.episodeCount) merged.episodeCount = libView.selectedDetail.episodeCount
            merged.detailsLoaded = true
            libView.selectedDetail = merged
        }
        function onSettingsChanged() {
            var m = (Hub.settings && Hub.settings.libraryViewMode) ? String(Hub.settings.libraryViewMode) : "poster"
            libView.viewMode = (m === "gallery" || m === "list" || m === "lighttable") ? m : "poster"
            if (libView.viewMode === "lighttable") {
                Hub.libraryModel.setSort("spectrum", true)
            } else {
                const targetSort = (Hub.settings && Hub.settings.librarySortBy) ? String(Hub.settings.librarySortBy) : "recent"
                const targetAsc = (Hub.settings && Hub.settings.librarySortAsc !== undefined)
                                    ? (String(Hub.settings.librarySortAsc) === "1") : false
                Hub.libraryModel.setSort(targetSort, targetAsc)
            }
        }
    }

    FolderDialog {
        id: scanFolderDialog
        title: "选择要扫描入库的媒体目录"
        onAccepted: {
            var p = selectedFolder.toString().replace(/^file:\/\//, "")
            if (p.length > 0) {
                Hub.setSetting("lastScanDir", p)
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
        if (prog > 0.01 && !it.isWatched) s += 90
        if (it.backdropPath && it.backdropPath.length > 0) s += 55
        if (it.clearlogoPath && it.clearlogoPath.length > 0) s += 45
        if (it.overview && it.overview.length > 0) s += 30
        if ((it.rating || 0) >= 7.5) s += 20
        var badges = it.badges || []
        for (let i = 0; i < badges.length; ++i) {
            let b = String(badges[i] || "").toUpperCase()
            if (b === "DV" || b === "HDR10+" || b === "HDR" || b === "HDR10") s += 22
            else if (b === "4K" || b === "8K") s += 18
        }
        return s
    }

    readonly property var sortOptions: [
        { id: "recent",   label: "最近添加" },
        { id: "spectrum", label: "暗房光谱 (Oklab)" },
        { id: "title",    label: "片名 A-Z" },
        { id: "year",     label: "发行年份" },
        { id: "rating",   label: "评分高低" },
        { id: "size",     label: "文件大小" },
        { id: "duration", label: "影片时长" }
    ]

    readonly property string activeSortLabel: {
        for (let i = 0; i < sortOptions.length; ++i) {
            if (sortOptions[i].id === Hub.libraryModel.sortBy) return sortOptions[i].label
        }
        return "最近添加"
    }

    readonly property string activeFolderName: {
        if (!folderFilter || folderFilter.length === 0) return ""
        var parts = folderFilter.replace(/\/+$/, "").split("/")
        return parts.length > 0 ? parts[parts.length - 1] : folderFilter
    }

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

    function reloadFiltered() {
        Hub.refreshLibrary(searchQuery, activeFilter, folderFilter)
    }

    onFolderFilterChanged: {
        reloadFiltered()
        if (folderFilter && folderFilter.length > 0 && currentScrollY < libraryRevealY * 0.6) {
            scrollToLibrary()
        }
    }
    onActiveFilterChanged: reloadFiltered()
    onSearchQueryChanged: {
        if (searchQuery && searchQuery.length > 0 && currentScrollY < libraryRevealY * 0.6) {
            scrollToLibrary()
        }
    }

    // P3-06: Hero carousel only needs a tiny head slice (<=20 items), not a 600-item QVariantMap copy on every count change.
    readonly property var displayItems: {
        var _dep1 = Hub.libraryItems
        var _dep2 = Hub.libraryModel.count
        var _dep3 = Hub.libraryModel.groupSeries
        var _dep4 = Hub.libraryModel.sortBy
        var _dep5 = Hub.libraryModel.sortAsc
        return Hub.libraryModel.displayItems(0, 20)
    }

    // Strictly genuinely in-progress items for Continue Watching (excludes finished items)
    readonly property var continueWatchingItems: {
        var src = Hub.historyItems || []
        var out = []
        for (let i = 0; i < src.length && out.length < 12; ++i) {
            let it = src[i]
            let pos = it.resumeSec || 0
            if (!it.isWatched && pos > 2) {
                out.push(it)
            }
        }
        return out
    }

    readonly property var recentTickets: (Hub.tickets || []).slice(0, 6)

    readonly property var heroPool: {
        var src = displayItems || []
        var top = []
        var scores = []
        var hasCurated = false
        function consider(it) {
            var sc = heroScore(it)
            if (top.length >= 8 && !(sc > scores[7])) return
            var pos = top.length
            while (pos > 0 && scores[pos - 1] < sc) --pos
            top.splice(pos, 0, it)
            scores.splice(pos, 0, sc)
            if (top.length > 8) {
                top.pop()
                scores.pop()
            }
        }
        for (let i = 0; i < src.length; ++i) {
            let it = src[i]
            if (!it.isExtra && !isAudioContainer(it.container)) {
                hasCurated = true
                consider(it)
            }
        }
        if (!hasCurated) {
            for (let j = 0; j < src.length; ++j) consider(src[j])
        }
        if (top.length > 0) return top
        return [{
            title: "LumaCinema",
            year: 2026,
            badges: ["4K", "HDR10", "10-bit"],
            path: "",
            posterPath: "",
            backdropPath: "",
            clearlogoPath: "",
            accentColor: "#2c3442",
            overview: "拖放本地视频到窗口，或点击「扫描目录」自动建立个人影院片库与观影票根档案。",
            rating: 0,
            container: "mkv"
        }]
    }

    readonly property int safeHeroIdx: Math.max(0, Math.min(heroIndex, Math.max(0, heroPool.length - 1)))
    readonly property var heroItem: heroPool[safeHeroIdx] || heroPool[0]
    readonly property string heroArtUrl: {
        if (heroItem.backdropPath && heroItem.backdropPath.length > 0) return "file://" + heroItem.backdropPath
        if (heroItem.posterPath && heroItem.posterPath.length > 0) return "file://" + heroItem.posterPath
        return ""
    }
    readonly property string heroLogoUrl: (heroItem.clearlogoPath && heroItem.clearlogoPath.length > 0)
                                          ? ("file://" + heroItem.clearlogoPath) : ""
    readonly property color heroAccent: (heroItem.accentColor && /^#[0-9a-fA-F]{6}$/.test(heroItem.accentColor))
                                        ? heroItem.accentColor : "#2b3340"
    onHeroAccentChanged: {
        if (heroItem && heroItem.accentColor) Theme.setAmbientFromHex(heroItem.accentColor)
    }

    // Full-bleed responsive poster wall geometry (pixel-symmetric side padding!)
    readonly property bool landscapeMode: viewMode === "gallery"
    readonly property bool listMode: viewMode === "list"
    readonly property bool lightTableMode: viewMode === "lighttable"
    readonly property real pagePad: 28
    readonly property real gridGap: lightTableMode ? 8 : 16
    readonly property real availGridW: Math.max(360, posterGrid.width - pagePad * 2)
    readonly property int gridCols: listMode ? 1
                                  : Math.max(2, Math.floor((availGridW + gridGap) / (landscapeMode ? 280 : (lightTableMode ? 132 : 184))))
    readonly property real cardWidth: listMode ? availGridW : Math.floor((availGridW - (gridCols - 1) * gridGap) / gridCols)
    readonly property real cardHeight: listMode ? 68
                                     : (lightTableMode ? Math.round(cardWidth * 1.44 + 14)
                                                       : ((landscapeMode ? Math.round(cardWidth * 9 / 16) : Math.round(cardWidth * 1.44)) + 44))
    readonly property real symmetricSidePad: listMode ? pagePad
                                                      : Math.max(pagePad, Math.floor((posterGrid.width - (gridCols * cardWidth + (gridCols - 1) * gridGap)) / 2))

    // Dismiss sort or folder popover when clicking elsewhere
    MouseArea {
        visible: libView.sortMenuOpen || libView.folderMenuOpen
        z: 35
        anchors.fill: parent
        onClicked: {
            libView.sortMenuOpen = false
            libView.folderMenuOpen = false
        }
    }

    readonly property int maxContactThumbs: libView.width < 1080 ? 4 : (libView.width < 1380 ? 6 : 8)
    readonly property var contactSheetEntries: {
        var total = heroPool.length
        if (total <= 1) return []
        var maxN = Math.min(total, maxContactThumbs)
        var start = Math.max(0, Math.min(safeHeroIdx - Math.floor(maxN / 2), total - maxN))
        var out = []
        for (let i = 0; i < maxN; ++i) {
            out.push({ origIdx: start + i, item: heroPool[start + i] })
        }
        return out
    }

    GridView {
        id: posterGrid
        anchors.fill: parent
        topMargin: 0
        bottomMargin: 44
        clip: true
        highlightFollowsCurrentItem: false
        highlightMoveDuration: 0
        cellWidth: libView.listMode ? posterGrid.width : (libView.cardWidth + libView.gridGap)
        cellHeight: libView.cardHeight + (libView.listMode ? 8 : (libView.lightTableMode ? 8 : 20))
        cacheBuffer: 640
        boundsBehavior: Flickable.StopAtBounds
        flickDeceleration: 1800
        maximumFlickVelocity: 7500
        model: Hub.libraryModel
        delegate: libView.listMode ? listDelegateComp : (libView.lightTableMode ? lightTableDelegateComp : posterDelegateComp)
        footer: Item {
            width: posterGrid.width
            height: Math.max(120, Math.round(libView.height * 0.34))

            Column {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.top: parent.top
                anchors.topMargin: 8
                spacing: 10
                visible: Hub.libraryHasMore || Hub.libraryLoading || (Hub.libraryTotal > Hub.libraryLoadedCount)

                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: Hub.libraryLoading
                          ? "正在载入下一批…"
                          : ("已加载 " + Hub.libraryLoadedCount + " / 共 " + Hub.libraryTotal + " 部")
                    color: Theme.ink3
                    font.family: Theme.fontMono; font.pixelSize: 11
                }
                IconButton {
                    anchors.horizontalCenter: parent.horizontalCenter
                    visible: Hub.libraryHasMore && !Hub.libraryLoading
                    iconName: "chevron-down"; label: "继续加载"; compact: true; outlined: true
                    onClicked: Hub.loadMoreLibrary()
                }
            }
        }

        onMovementStarted: { heroScrollAnim.stop(); wheelGlideAnim.stop(); libView.wheelAnimating = false }
        onContentYChanged: {
            if (libView.sortMenuOpen || libView.folderMenuOpen) {
                libView.closePopovers()
            }
            if (libView.restoredScroll) {
                libView.scrollPositionUpdated(Math.max(0, contentY - originY))
            }
            if (Hub.libraryHasMore && !Hub.libraryLoading
                    && contentY + height > contentHeight - Math.max(640, Math.round(height * 0.85))) {
                Hub.loadMoreLibrary()
            }
        }
        onOriginYChanged: {
            if (!moving && !dragging && !libView.restoredScroll) {
                contentY = originY
            }
        }

        // Root silky wheel / touchpad two-finger 4-way handler (instant Hero snap + fast wheel!)
        WheelHandler {
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad | PointerDevice.TouchScreen
            onWheel: function(event) {
                var px = event.pixelDelta ? event.pixelDelta.x : 0
                var py = event.pixelDelta ? event.pixelDelta.y : 0
                var ax = event.angleDelta ? event.angleDelta.x : 0
                var ay = event.angleDelta ? event.angleDelta.y : 0
                var absX = Math.abs(px) > 0 ? Math.abs(px) : Math.abs(ax)
                var absY = Math.abs(py) > 0 ? Math.abs(py) : Math.abs(ay)
                var horizontalIntent = (absX > absY * 1.25 && absX > 6)
                                       || ((event.modifiers & Qt.ShiftModifier) && absY > 6)
                if (horizontalIntent && libView.heroPool.length > 1 && libView.currentScrollY < libView.heroFullHeight * 0.78) {
                    event.accepted = true
                    if (!heroWheelCooldown.running) {
                        let delta = absX > absY ? (Math.abs(px) > 0 ? px : ax) : (Math.abs(py) > 0 ? py : ay)
                        libView.stepHero(delta < 0 ? 1 : -1)
                        heroWheelCooldown.start()
                    }
                    return
                }
                event.accepted = true
                libView.applySilkyWheel(py, ay)
            }
        }

        // Shared 4-Way Snappy Gesture Helper (Middle-Button Mouse + Touchscreen Finger)
        Item {
            id: gestureLogic
            property string lockAxis: ""
            property bool firedAction: false
            property real startX: 0
            property real startY: 0
            property real lastY: 0
            property double lastMs: 0
            property real velY: 0

            function begin(px, py) {
                lockAxis = ""
                firedAction = false
                startX = px
                startY = py
                lastY = py
                lastMs = Date.now()
                velY = 0
                heroScrollAnim.stop()
                wheelGlideAnim.stop()
                libView.wheelAnimating = false
            }

            function move(px, py) {
                var dx = px - startX
                var dy = py - startY
                if (lockAxis === "" && (Math.abs(dx) > 10 || Math.abs(dy) > 10)) {
                    lockAxis = (Math.abs(dx) > Math.abs(dy) * 1.12) ? "x" : "y"
                }
                if (lockAxis === "x") {
                    if (!firedAction && Math.abs(dx) >= 22 && libView.heroPool.length > 1) {
                        firedAction = true
                        libView.stepHero(dx < 0 ? 1 : -1)
                    }
                } else if (lockAxis === "y") {
                    if (!firedAction) {
                        let now = Date.now()
                        let dt = Math.max(4, now - lastMs)
                        let stepY = lastY - py
                        velY = ((py - lastY) / dt) * 1000.0
                        lastY = py
                        lastMs = now
                        posterGrid.contentY = libView.clampScrollY(posterGrid.contentY + stepY * 1.35)
                    }
                }
            }

            function finish() {
                if (lockAxis === "y" && !firedAction && Math.abs(velY) > 180) {
                    let coast = -velY * 0.22
                    libView.wheelTargetY = libView.clampScrollY(posterGrid.contentY + coast)
                    if (!Theme.reducedMotion) {
                        wheelGlideAnim.stop()
                        wheelGlideAnim.from = posterGrid.contentY
                        wheelGlideAnim.to = libView.wheelTargetY
                        libView.wheelAnimating = true
                        wheelGlideAnim.start()
                    } else {
                        posterGrid.contentY = libView.wheelTargetY
                    }
                }
                lockAxis = ""
                firedAction = false
            }
        }

        DragHandler {
            id: middleBtnGesture
            enabled: !libView.detailOpen && !libView.showcaseOpen && !libView.popoversOpen
            target: null
            acceptedButtons: Qt.MiddleButton
            acceptedDevices: PointerDevice.Mouse
            dragThreshold: 6
            grabPermissions: PointerHandler.CanTakeOverFromItems | PointerHandler.CanTakeOverFromHandlersOfDifferentType
            onActiveChanged: {
                if (active) gestureLogic.begin(centroid.position.x, centroid.position.y)
                else gestureLogic.finish()
            }
            onCentroidChanged: if (active) gestureLogic.move(centroid.position.x, centroid.position.y)
        }

        DragHandler {
            id: touchScreenGesture
            enabled: !libView.detailOpen && !libView.showcaseOpen && !libView.popoversOpen
            target: null
            acceptedButtons: Qt.LeftButton
            acceptedDevices: PointerDevice.TouchScreen
            dragThreshold: 8
            grabPermissions: PointerHandler.CanTakeOverFromItems | PointerHandler.CanTakeOverFromHandlersOfDifferentType
            onActiveChanged: {
                if (active) gestureLogic.begin(centroid.position.x, centroid.position.y)
                else gestureLogic.finish()
            }
            onCentroidChanged: if (active) gestureLogic.move(centroid.position.x, centroid.position.y)
        }

        Timer {
            id: heroWheelCooldown
            interval: 210
            repeat: false
        }

        header: Column {
            id: headerCol
            width: posterGrid.width
            spacing: 0

            // =================================================================
            // 1. FULL-VIEWPORT CINEMA STAGE HERO
            // =================================================================
            Item {
                id: cinemaStage
                visible: Theme.homeStyle !== "welcome"
                width: parent.width
                height: libView.heroFullHeight
                clip: true

                HoverHandler { id: heroStageHover }

                // Non-blocking horizontal carousel (interactive=false so vertical touch/wheel NEVER gets trapped!)
                ListView {
                    id: heroCarousel
                    anchors.fill: parent
                    orientation: ListView.Horizontal
                    snapMode: ListView.SnapOneItem
                    highlightRangeMode: ListView.StrictlyEnforceRange
                    highlightMoveDuration: Theme.reducedMotion ? 0 : 240
                    highlightMoveVelocity: -1
                    boundsBehavior: Flickable.StopAtBounds
                    interactive: false
                    clip: true
                    cacheBuffer: width
                    model: libView.heroPool

                    Component.onCompleted: {
                        if (libView.safeHeroIdx > 0 && libView.safeHeroIdx < count) {
                            positionViewAtIndex(libView.safeHeroIdx, ListView.Beginning)
                            currentIndex = libView.safeHeroIdx
                        }
                    }

                    onWidthChanged: {
                        if (width > 0 && currentIndex >= 0 && !moving && !dragging) {
                            contentX = originX + currentIndex * width
                        }
                    }

                    onCurrentIndexChanged: {
                        if (currentIndex >= 0 && currentIndex !== libView.heroIndex) {
                            libView.heroIndex = currentIndex
                        }
                    }

                    onMovementEnded: {
                        if (width > 0 && count > 0) {
                            let snapped = Math.max(0, Math.min(count - 1, Math.round((contentX - originX) / width)))
                            if (currentIndex !== snapped) currentIndex = snapped
                        }
                    }

                    Connections {
                        target: libView
                        function onHeroIndexChanged() {
                            if (heroCarousel.count > 0 && heroCarousel.currentIndex !== libView.safeHeroIdx) {
                                heroCarousel.currentIndex = libView.safeHeroIdx
                            }
                        }
                    }

                    delegate: Item {
                        id: heroSlide
                        required property int index
                        required property var modelData
                        width: heroCarousel.width
                        height: heroCarousel.height
                        clip: true

                        readonly property string slideArtUrl: {
                            if (modelData.backdropPath && modelData.backdropPath.length > 0) return "file://" + modelData.backdropPath
                            if (modelData.posterPath && modelData.posterPath.length > 0) return "file://" + modelData.posterPath
                            return ""
                        }
                        readonly property string slideLogoUrl: (modelData.clearlogoPath && modelData.clearlogoPath.length > 0)
                                                               ? ("file://" + modelData.clearlogoPath) : ""
                        readonly property color slideAccent: (modelData.accentColor && /^#[0-9a-fA-F]{6}$/.test(modelData.accentColor))
                                                             ? modelData.accentColor : "#2b3340"
                        // Live normalized horizontal swipe offset (-1..0..+1) for Apple TV+ depth parallax!
                        readonly property real swipeDelta: heroCarousel.width > 0
                                                           ? Math.max(-1.2, Math.min(1.2, (heroSlide.x - heroCarousel.contentX) / heroCarousel.width))
                                                           : 0.0

                        // Deep darkroom canvas base with ultra-restrained Oklch ambient undertone
                        Rectangle {
                            anchors.fill: parent
                            gradient: Gradient {
                                orientation: Gradient.Horizontal
                                GradientStop { position: 0.0; color: Qt.darker(heroSlide.slideAccent, 3.8) }
                                GradientStop { position: 0.55; color: Qt.darker(heroSlide.slideAccent, 2.5) }
                                GradientStop { position: 1.0; color: "#0a0b0e" }
                            }
                        }

                        // Full-bleed film still (calm, sharp — zero looping Ken Burns zoom or scroll jitter)
                        Image {
                            id: slideBgImg
                            anchors.fill: parent
                            source: heroSlide.slideArtUrl
                            sourceSize.width: 1600
                            fillMode: Image.PreserveAspectCrop
                            asynchronous: true
                            cache: true
                            smooth: true
                            opacity: status === Image.Ready ? Math.max(0.35, 1.0 - Math.abs(heroSlide.swipeDelta) * 0.45) : 0.0
                            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durSlow; easing.type: Easing.OutQuint } }
                        }

                        // Optical left-to-right readability veil (keeps right half of photograph vivid!)
                        Rectangle {
                            anchors.fill: parent
                            gradient: Gradient {
                                orientation: Gradient.Horizontal
                                GradientStop { position: 0.0;  color: Qt.rgba(0.035, 0.039, 0.047, 0.90) }
                                GradientStop { position: 0.44; color: Qt.rgba(0.035, 0.039, 0.047, 0.58) }
                                GradientStop { position: 0.78; color: Qt.rgba(0.035, 0.039, 0.047, 0.14) }
                                GradientStop { position: 1.0;  color: Qt.rgba(0.035, 0.039, 0.047, 0.24) }
                            }
                        }

                        // 5-stop optical bottom feathering seamlessly melting into Darkroom Canvas
                        Rectangle {
                            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                            height: Math.round(parent.height * 0.54)
                            gradient: Gradient {
                                GradientStop { position: 0.0;  color: "#00090a0c" }
                                GradientStop { position: 0.38; color: "#4d090a0c" }
                                GradientStop { position: 0.72; color: "#be090a0c" }
                                GradientStop { position: 0.92; color: Theme.darkMode ? "#f0090a0c" : "#e8090a0c" }
                                GradientStop { position: 1.0;  color: Theme.darkMode ? "#ff090a0c" : "#f6090a0c" }
                            }
                        }

                        // Bottom-Left Curated Editorial Hero Block (glides with heightened foreground parallax during swipe!)
                        Column {
                            anchors.left: parent.left
                            anchors.bottom: parent.bottom
                            anchors.leftMargin: 32
                            anchors.bottomMargin: Math.round(52 - libView.heroCollapseRatio * 24)
                            spacing: 10
                            width: Math.min(540, Math.max(300, parent.width - (contactSheetWrap.visible ? (contactSheetWrap.width + 88) : 88)))
                            opacity: Math.max(0.0, 1.0 - Math.abs(heroSlide.swipeDelta) * 1.4)
                            transform: Translate { x: Theme.reducedMotion ? 0 : heroSlide.swipeDelta * 64 }

                            Image {
                                id: slideLogoImg
                                visible: heroSlide.slideLogoUrl.length > 0 && status === Image.Ready
                                source: heroSlide.slideLogoUrl
                                fillMode: Image.PreserveAspectFit
                                horizontalAlignment: Image.AlignLeft
                                width: Math.min(340, parent.width)
                                height: Math.min(72, implicitHeight > 0 ? implicitHeight : 60)
                                asynchronous: true; smooth: true
                            }

                            Text {
                                visible: !slideLogoImg.visible
                                text: heroSlide.modelData.title || "LumaCinema"
                                color: "#f7f6f2"
                                font.family: Theme.fontSans
                                font.pixelSize: Math.round(38 - libView.heroCollapseRatio * 4)
                                font.weight: Font.Bold
                                font.letterSpacing: -0.7
                                elide: Text.ElideRight
                                width: parent.width
                            }

                            // Single-line Optical Film Spec Ruler (tabular mono — zero noisy rainbow pills!)
                            Row {
                                spacing: 8
                                Text {
                                    visible: (heroSlide.modelData.rating || 0) > 0.05
                                    text: "★ " + Number(heroSlide.modelData.rating || 0).toFixed(1)
                                    color: "#f5c451"
                                    font.family: Theme.fontMono; font.pixelSize: 12; font.weight: Font.Bold
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                                Text {
                                    visible: (heroSlide.modelData.rating || 0) > 0.05
                                    text: "·"
                                    color: "#6e7482"
                                    font.family: Theme.fontMono; font.pixelSize: 11
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                                Text {
                                    text: {
                                        var p = []
                                        if (heroSlide.modelData.year) p.push(String(heroSlide.modelData.year))
                                        if (heroSlide.modelData.seasonEpisode) p.push(heroSlide.modelData.seasonEpisode)
                                        var prio = { "8K": 1, "4K": 1, "2160P": 1, "1080P": 2, "DV": 3, "HDR10+": 4, "HDR10": 5, "HDR": 6, "HLG": 7, "10-BIT": 8, "HEVC": 9, "AV1": 10 }
                                        var badges = (heroSlide.modelData.badges || []).slice().sort(function(a, b) {
                                            return (prio[String(a).toUpperCase()] || 50) - (prio[String(b).toUpperCase()] || 50)
                                        })
                                        for (let i = 0; i < Math.min(3, badges.length); ++i) p.push(String(badges[i]).toUpperCase())
                                        if ((heroSlide.modelData.durationSec || 0) > 60) p.push(Theme.formatTime(heroSlide.modelData.durationSec))
                                        return p.join(" · ") || "本地媒体"
                                    }
                                    color: "#c9ced8"
                                    font.family: Theme.fontMono; font.pixelSize: 11
                                    elide: Text.ElideRight
                                    width: Math.min(implicitWidth, parent.parent.width - ((heroSlide.modelData.rating || 0) > 0.05 ? 72 : 0))
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                            }

                            Text {
                                visible: !!(heroSlide.modelData.overview && heroSlide.modelData.overview.length > 0)
                                width: Math.min(480, parent.width)
                                text: heroSlide.modelData.overview || ""
                                color: "#cfd4de"
                                font.family: Theme.fontSans; font.pixelSize: 13; lineHeight: 1.55
                                wrapMode: Text.Wrap; maximumLineCount: 2; elide: Text.ElideRight
                            }

                            // Strictly 1 Primary + 1 Secondary Action (unslop & Apple TV restraint)
                            Row {
                                spacing: 10
                                topPadding: 4

                                Rectangle {
                                    height: 38
                                    width: heroPlayRow.implicitWidth + 32
                                    radius: 8
                                    color: playHeroMa.containsMouse ? "#ffffff" : "#f2f1ed"
                                    scale: (playHeroMa.pressed && !Theme.reducedMotion) ? 0.97 : 1.0
                                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                                    Row {
                                        id: heroPlayRow
                                        anchors.centerIn: parent; spacing: 8
                                        VectorIcon { name: "play"; size: 12; color: "#090a0c"; anchors.verticalCenter: parent.verticalCenter }
                                        Text {
                                            text: (heroSlide.modelData.resumeSec || 0) > 5
                                                  ? ("继续放映  " + Theme.formatTime(heroSlide.modelData.resumeSec))
                                                  : "立即放映"
                                            color: "#090a0c"
                                            font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.DemiBold
                                            anchors.verticalCenter: parent.verticalCenter
                                        }
                                    }
                                    MouseArea {
                                        id: playHeroMa
                                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                        onClicked: {
                                            if (heroSlide.modelData.path && heroSlide.modelData.path.length > 0) {
                                                libView.playMedia(heroSlide.modelData.path, heroSlide.modelData.resumeSec || 0, false, heroSlide.modelData.title || "", heroSlide.modelData.sourceId || 0)
                                            } else {
                                                libView.openFileRequested()
                                            }
                                        }
                                    }
                                }

                                Rectangle {
                                    visible: !!(heroSlide.modelData.path && heroSlide.modelData.path.length > 0)
                                    height: 38
                                    width: 76
                                    radius: 8
                                    color: infoHeroMa.containsMouse ? "#30ffffff" : "#1cffffff"
                                    border.width: 1; border.color: "#38ffffff"
                                    scale: (infoHeroMa.pressed && !Theme.reducedMotion) ? 0.97 : 1.0
                                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                                    Text {
                                        anchors.centerIn: parent
                                        text: "详情"
                                        color: "#f5f4f0"
                                        font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.Medium
                                    }
                                    MouseArea {
                                        id: infoHeroMa
                                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                        onClicked: libView.openDetail(heroSlide.modelData)
                                    }
                                }
                            }
                        }
                    }
                }

                // Subtle bottom hairline separator only in Light Ivory mode
                Rectangle {
                    visible: !Theme.darkMode
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    height: 1; color: "#28090a0c"
                }

                // Subtle Left / Right Swipe Arrows (appear smoothly on hover when >1 film)
                Rectangle {
                    visible: libView.heroPool.length > 1
                    anchors.left: parent.left; anchors.leftMargin: 20
                    anchors.verticalCenter: parent.verticalCenter
                    width: 40; height: 40; radius: 20
                    color: prevHeroMa.containsMouse ? "#90090a0c" : "#52090a0c"
                    border.width: 1; border.color: prevHeroMa.containsMouse ? "#60ffffff" : "#26ffffff"
                    opacity: (heroStageHover.hovered || prevHeroMa.containsMouse) ? (1.0 - libView.heroCollapseRatio * 0.65) : 0.0
                    scale: (prevHeroMa.pressed && !Theme.reducedMotion) ? 0.92 : 1.0
                    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                    VectorIcon { anchors.centerIn: parent; name: "chevron-left"; size: 18; color: "#f5f4f0" }
                    MouseArea {
                        id: prevHeroMa
                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: libView.stepHero(-1)
                    }
                }

                Rectangle {
                    visible: libView.heroPool.length > 1
                    anchors.right: parent.right; anchors.rightMargin: 20
                    anchors.verticalCenter: parent.verticalCenter
                    width: 40; height: 40; radius: 20
                    color: nextHeroMa.containsMouse ? "#90090a0c" : "#52090a0c"
                    border.width: 1; border.color: nextHeroMa.containsMouse ? "#60ffffff" : "#26ffffff"
                    opacity: (heroStageHover.hovered || nextHeroMa.containsMouse) ? (1.0 - libView.heroCollapseRatio * 0.65) : 0.0
                    scale: (nextHeroMa.pressed && !Theme.reducedMotion) ? 0.92 : 1.0
                    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                    VectorIcon { anchors.centerIn: parent; name: "chevron-right"; size: 18; color: "#f5f4f0" }
                    MouseArea {
                        id: nextHeroMa
                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: libView.stepHero(1)
                    }
                }

                // Bottom-Right 35mm Contact Sheet Filmstrip (Signature Detail! Synced with swipe carousel)
                Column {
                    id: contactSheetWrap
                    visible: libView.heroPool.length > 1
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.rightMargin: 32
                    anchors.bottomMargin: Math.round(52 - libView.heroCollapseRatio * 24)
                    spacing: 6

                    Text {
                        anchors.right: parent.right
                        text: "0" + (libView.safeHeroIdx + 1) + " / 0" + libView.heroPool.length
                        color: "#b4bac6"
                        font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Medium
                    }

                    Row {
                        spacing: 8
                        Repeater {
                            model: libView.contactSheetEntries
                            Item {
                                id: itemObj962
                                required property var modelData
                                readonly property int origIdx: modelData.origIdx
                                readonly property var entry: modelData.item || ({})
                                readonly property bool activeFrame: libView.safeHeroIdx === origIdx
                                readonly property string thumbPath: (entry.backdropPath && entry.backdropPath.length > 0)
                                                                    ? ("file://" + entry.backdropPath)
                                                                    : ((entry.posterPath && entry.posterPath.length > 0) ? ("file://" + entry.posterPath) : "")
                                width: 74; height: 44

                                Rectangle {
                                    anchors.fill: parent
                                    radius: 4
                                    color: "#151820"
                                    border.width: itemObj962.activeFrame ? 1.5 : 1
                                    border.color: itemObj962.activeFrame ? "#ffffff" : (csMa.containsMouse ? "#78ffffff" : "#2effffff")
                                    opacity: itemObj962.activeFrame ? 1.0 : (csMa.containsMouse ? 0.90 : 0.62)
                                    scale: (csMa.pressed && !Theme.reducedMotion) ? 0.96 : 1.0
                                    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }
                                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }

                                    RoundedImage {
                                        anchors.fill: parent; anchors.margins: 1; radius: 3
                                        source: itemObj962.thumbPath
                                        maxDecodeWidth: 320
                                    }

                                    // Quiet frame index stamp
                                    Rectangle {
                                        anchors.right: parent.right; anchors.bottom: parent.bottom
                                        anchors.margins: 3
                                        width: 16; height: 12; radius: 2
                                        color: "#b8090a0c"
                                        Text {
                                            anchors.centerIn: parent
                                            text: "0" + (itemObj962.origIdx + 1)
                                            color: itemObj962.activeFrame ? "#ffffff" : "#b8bcc4"
                                            font.family: Theme.fontMono; font.pixelSize: 8; font.weight: Font.Bold
                                        }
                                    }
                                }

                                MouseArea {
                                    id: csMa
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: libView.heroIndex = itemObj962.origIdx
                                }
                            }
                        }
                    }
                }

                // Explicit one-click "browse library" affordance (replaces forced wheel snap)
                Rectangle {
                    id: diveLibraryBtn
                    visible: libView.libraryRevealY > 40 && libView.currentScrollY < libView.libraryRevealY * 0.5
                    z: 12
                    anchors.horizontalCenter: parent.horizontalCenter
                    anchors.bottom: parent.bottom
                    anchors.bottomMargin: 22
                    height: 34
                    width: diveRow.implicitWidth + 30
                    radius: 17
                    color: diveMa.containsMouse ? "#e60c0d10" : "#9c0c0d10"
                    border.width: 1
                    border.color: diveMa.containsMouse ? "#70ffffff" : "#30ffffff"
                    scale: (diveMa.pressed && !Theme.reducedMotion) ? 0.96 : 1.0
                    Behavior on color { ColorAnimation { duration: Theme.durFast } }
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                    Accessible.role: Accessible.Button
                    Accessible.name: "浏览片库"
                    Row {
                        id: diveRow
                        anchors.centerIn: parent
                        spacing: 6
                        Text {
                            text: "浏览片库"
                            color: "#f5f4f0"
                            font.family: Theme.fontSans
                            font.pixelSize: 12
                            font.weight: Font.Medium
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        VectorIcon {
                            name: "chevron-down"
                            size: 12
                            color: "#f5f4f0"
                            anchors.verticalCenter: parent.verticalCenter
                        }
                    }
                    MouseArea {
                        id: diveMa
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: libView.scrollToLibrary()
                    }
                }
            }

            // =================================================================
            // 2. LOWER MAGAZINE RHYTHM CANVAS (28px horizontal rhythm)
            // =================================================================
            Column {
                id: lowerHeaderCol
                x: libView.symmetricSidePad
                width: Math.max(360, posterGrid.width - libView.symmetricSidePad * 2)
                topPadding: Theme.homeStyle === "welcome" ? 68 : 28
                bottomPadding: 16
                spacing: 28

                // Welcome Style Compact Banner (when user selects "welcome" Home Style)
                Rectangle {
                    visible: Theme.homeStyle === "welcome"
                    width: parent.width; height: 96; radius: 10
                    color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle

                    Column {
                        anchors.left: parent.left; anchors.leftMargin: 24; anchors.verticalCenter: parent.verticalCenter
                        width: Math.max(180, parent.width - welcomeActions.implicitWidth - 64)
                        spacing: 4
                        Text { width: parent.width; text: "我的影院"; color: Theme.ink1; font.pixelSize: 20; font.weight: Font.Bold; elide: Text.ElideRight }
                        Text { width: parent.width; text: "已索引 " + Hub.libraryTotal + " 部媒体" + (Hub.libraryHasMore ? "（已加载 " + Hub.libraryLoadedCount + "）" : "") + " · " + Hub.sources.length + " 个媒体源 · " + Hub.tickets.length + " 张观影票根"; color: Theme.ink3; font.pixelSize: 12; elide: Text.ElideRight }
                    }
                    Row {
                        id: welcomeActions
                        anchors.right: parent.right; anchors.rightMargin: 20; anchors.verticalCenter: parent.verticalCenter
                        spacing: 8
                        IconButton { iconName: "folder"; label: "打开影片"; compact: true; accentFilled: true; onClicked: libView.openFileRequested() }
                        IconButton { iconName: "link"; label: "网络流"; compact: true; outlined: true; onClicked: libView.openUrlRequested() }
                        IconButton { iconName: "server"; label: "媒体源"; compact: true; outlined: true; onClicked: libView.openServersRequested() }
                    }
                }

                // Media Hub Compact Strip (when user selects "hub" Home Style)
                Rectangle {
                    visible: Theme.homeStyle === "hub"
                    width: parent.width; height: 76; radius: 10
                    color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                    Row {
                        anchors.left: parent.left; anchors.leftMargin: 20; anchors.verticalCenter: parent.verticalCenter; spacing: 12
                        width: Math.max(180, parent.width - hubManageBtn.implicitWidth - 56)
                        VectorIcon { name: "server"; size: 18; color: Theme.ink2; anchors.verticalCenter: parent.verticalCenter }
                        Column {
                            width: Math.max(120, parent.width - 30)
                            spacing: 2
                            Text { width: parent.width; text: "媒体中心 · " + Hub.sources.length + " 个远程服务器与 " + Hub.folderBookmarks.length + " 个本地目录"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.DemiBold; elide: Text.ElideRight }
                            Text { width: parent.width; text: "支持 WebDAV / OpenList / Jellyfin / Emby 与本地多目录断点续播"; color: Theme.ink3; font.pixelSize: 12; elide: Text.ElideRight }
                        }
                    }
                    IconButton {
                        id: hubManageBtn
                        anchors.right: parent.right; anchors.rightMargin: 16; anchors.verticalCenter: parent.verticalCenter
                        iconName: "server"; label: "管理媒体源"; compact: true; outlined: true
                        onClicked: libView.openServersRequested()
                    }
                }

                // ROW 1 — 继续放映 (16:9 Widescreen Still Cards + Ends At HH:MM)
                Column {
                    width: parent.width; spacing: 12
                    visible: libView.continueWatchingItems.length > 0

                    Item {
                        width: parent.width; height: 24
                        Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "继续放映"; color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold }
                        Text {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "全部记录 ›"; color: Theme.ink3; font.pixelSize: 12
                            MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: libView.openHistoryRequested() }
                        }
                    }

                    ListView {
                        width: parent.width; height: 166
                        orientation: ListView.Horizontal
                        highlightFollowsCurrentItem: false
                        highlightResizeDuration: 0
                        highlightMoveDuration: 0
                        spacing: 16; clip: true
                        model: libView.continueWatchingItems
                        delegate: Item {
                            id: itemObj1148
                            required property var modelData
                            width: 288; height: 162

                            Rectangle {
                                anchors.fill: parent
                                radius: 6; clip: true
                                scale: (cwMa.pressed && !Theme.reducedMotion) ? 0.985 : 1.0
                                border.width: cwMa.containsMouse ? 1.5 : 1
                                border.color: cwMa.containsMouse ? (Theme.darkMode ? "#b8ffffff" : Theme.accent) : Theme.borderSubtle
                                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                                Behavior on border.color { ColorAnimation { duration: Theme.durFast } }

                                gradient: Gradient {
                                    GradientStop { position: 0.0; color: "#1c2230" }
                                    GradientStop { position: 1.0; color: "#0b0d12" }
                                }

                                RoundedImage {
                                    anchors.fill: parent; anchors.margins: 1; radius: 5
                                    source: (itemObj1148.modelData.backdropPath || itemObj1148.modelData.posterPath) ? ("file://" + (itemObj1148.modelData.backdropPath || itemObj1148.modelData.posterPath)) : ""
                                    maxDecodeWidth: 480
                                }

                                Rectangle {
                                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom; height: 74
                                    gradient: Gradient { GradientStop { position: 0.0; color: "#00000000" } GradientStop { position: 1.0; color: "#e607080a" } }
                                }

                                // Quiet centered play emblem on hover (GPU opacity/scale only)
                                Rectangle {
                                    anchors.centerIn: parent; anchors.verticalCenterOffset: -10
                                    width: 38; height: 38; radius: 19
                                    color: "#dc090a0c"; border.width: 1; border.color: "#52ffffff"
                                    opacity: cwMa.containsMouse ? 1.0 : 0.0
                                    scale: cwMa.containsMouse ? 1.0 : 0.92
                                    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }
                                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutQuint } }
                                    VectorIcon { anchors.centerIn: parent; name: "play"; size: 14; color: "#ffffff" }
                                }

                                Column {
                                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                                    anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.bottomMargin: 14
                                    spacing: 2
                                    Text {
                                        width: parent.width
                                        text: itemObj1148.modelData.title || "未命名"
                                        color: "#f5f4f0"; font.pixelSize: 13; font.weight: Font.DemiBold; elide: Text.ElideRight
                                    }
                                    Text {
                                        width: parent.width
                                        readonly property string endClock: Theme.formatEndsAt(itemObj1148.modelData.durationSec || 0, itemObj1148.modelData.resumeSec || 0)
                                        text: Theme.formatRemainingMinutes(itemObj1148.modelData.resumeSec || 0, itemObj1148.modelData.durationSec || 0)
                                              + (endClock.length > 0 ? (" · " + endClock + " 播完") : "")
                                        color: "#b8bec9"; font.family: Theme.fontMono; font.pixelSize: 10; elide: Text.ElideRight
                                    }
                                }

                                // 2px optical hairline progress bar
                                Rectangle {
                                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                                    anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.bottomMargin: 6
                                    height: 2; radius: 1; color: "#3dffffff"
                                    Rectangle { height: parent.height; radius: 1; width: parent.width * Math.max(0.03, Math.min(1.0, itemObj1148.modelData.progress || 0)); color: "#ffffff" }
                                }

                                MouseArea {
                                    id: cwMa
                                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onClicked: libView.playMedia(itemObj1148.modelData.path, itemObj1148.modelData.resumeSec || 0, false, itemObj1148.modelData.title || "", itemObj1148.modelData.sourceId || 0)
                                }
                            }
                        }
                    }
                }

                // ROW 2 — 近期观影票根 (LumaCinema's Signature Physical Boarding-Pass Strip on Home!)
                Column {
                    width: parent.width; spacing: 12
                    visible: libView.recentTickets.length > 0

                    Item {
                        width: parent.width; height: 24
                        Row {
                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                            Text { text: "近期观影票根"; color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold; anchors.verticalCenter: parent.verticalCenter }
                            Text { text: Hub.tickets.length + " 张典藏"; color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11; anchors.verticalCenter: parent.verticalCenter }
                        }
                        Text {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "进入票夹 ›"; color: Theme.ink3; font.pixelSize: 12
                            MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: libView.openTicketsRequested() }
                        }
                    }

                    ListView {
                        width: parent.width; height: 108
                        orientation: ListView.Horizontal
                        highlightFollowsCurrentItem: false
                        highlightResizeDuration: 0
                        highlightMoveDuration: 0
                        spacing: 14; clip: true
                        model: libView.recentTickets
                        delegate: Item {
                            id: itemObj1271
                            required property int index
                            required property var modelData
                            readonly property var bc: modelData.barcode || []
                            readonly property string stillPath: (modelData.stillPath && modelData.stillPath.length > 0) ? ("file://" + modelData.stillPath) : ""
                            width: 304; height: 104

                            Rectangle {
                                anchors.fill: parent
                                radius: 8
                                color: Theme.darkMode ? "#12141a" : "#ffffff"
                                border.width: 1
                                border.color: tkMa.containsMouse ? "#c8a96a" : (Theme.darkMode ? "#30d4b375" : "#28b48c46")
                                clip: true
                                scale: (tkMa.pressed && !Theme.reducedMotion) ? 0.985 : 1.0
                                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                                Behavior on border.color { ColorAnimation { duration: Theme.durFast } }

                                // Subtle physical ticket tear notches aligned cleanly to the perforation seam (1 node!)
                                Rectangle { x: -5; y: 73; width: 10; height: 10; radius: 5; color: Theme.bgCanvas; border.width: 1; border.color: parent.border.color; z: 5 }
                                Rectangle { x: parent.width - 5; y: 73; width: 10; height: 10; radius: 5; color: Theme.bgCanvas; border.width: 1; border.color: parent.border.color; z: 5 }
                                Rectangle {
                                    anchors.left: parent.left; anchors.right: parent.right
                                    anchors.leftMargin: 12; anchors.rightMargin: 12
                                    y: 77; height: 1
                                    color: Theme.darkMode ? "#28d4b375" : "#22b48c46"
                                }

                                Row {
                                    anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
                                    anchors.margins: 10
                                    height: 62
                                    spacing: 12

                                    Rectangle {
                                        width: 96; height: 58; radius: 4
                                        color: "#151922"; border.width: 1; border.color: Theme.borderSubtle
                                        anchors.verticalCenter: parent.verticalCenter
                                        RoundedImage {
                                            id: miniStill; anchors.fill: parent; anchors.margins: 1; radius: 3
                                            source: itemObj1271.stillPath; maxDecodeWidth: 280
                                        }
                                        VectorIcon { visible: !miniStill.ready; anchors.centerIn: parent; name: "ticket"; size: 16; color: "#48ffffff" }
                                    }

                                    Column {
                                        width: parent.width - 108
                                        anchors.verticalCenter: parent.verticalCenter
                                        spacing: 3
                                        Text {
                                            width: parent.width
                                            text: itemObj1271.modelData.title || "Cinema Pass"
                                            color: Theme.ink1; font.pixelSize: 13; font.weight: Font.DemiBold; elide: Text.ElideRight
                                        }
                                        Row {
                                            spacing: 8
                                            Text {
                                                text: "★".repeat(Math.max(1, Math.min(5, itemObj1271.modelData.rating || 5)))
                                                color: Theme.badgeHdr; font.pixelSize: 10
                                            }
                                            Text {
                                                text: itemObj1271.modelData.watchedAt || ""
                                                color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 10
                                            }
                                        }
                                        Text {
                                            width: parent.width
                                            text: itemObj1271.modelData.specs || itemObj1271.modelData.note || "LumaCinema 观影留念"
                                            color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 10; elide: Text.ElideRight
                                        }
                                    }
                                }

                                // Real 96-Slice HD Movie Barcode Strip along ticket stub bottom (single-pass Canvas!)
                                Item {
                                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                                    anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.bottomMargin: 8
                                    height: 10
                                    Canvas {
                                        anchors.fill: parent
                                        property var colors: itemObj1271.bc
                                        onColorsChanged: requestPaint()
                                        onWidthChanged: requestPaint()
                                        onPaint: {
                                            var ctx = getContext("2d")
                                            ctx.clearRect(0, 0, width, height)
                                            if (!colors || colors.length === 0 || width <= 0) return
                                            var n = colors.length
                                            var step = width / n
                                            for (let i = 0; i < n; ++i) {
                                                ctx.fillStyle = String(colors[i])
                                                ctx.fillRect(Math.floor(i * step), 0, Math.ceil(step) + 1, height)
                                            }
                                        }
                                    }
                                    Rectangle { anchors.fill: parent; color: "transparent"; border.width: 1; border.color: Theme.borderSubtle }
                                }

                                MouseArea {
                                    id: tkMa
                                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onClicked: libView.openHomeTicketShowcase(itemObj1271.modelData, Math.max(1, Hub.tickets.length - itemObj1271.index))
                                }
                            }
                        }
                    }
                }

                // ROW 3 — 典藏片库 Header Toolbar (Responsive at 960px + Hoisted Popovers!)
                Column {
                    width: parent.width
                    spacing: 12

                    Item {
                        id: toolbarRow
                        readonly property bool stacked: width < (leftToolRow.implicitWidth + rightToolRow.implicitWidth + 16)
                        width: parent.width
                        height: stacked ? 68 : 32

                        Row {
                            id: leftToolRow
                            anchors.left: parent.left
                            y: toolbarRow.stacked ? 2 : Math.round((parent.height - height) / 2)
                            spacing: 10

                            Text {
                                readonly property string baseTitle: libView.folderFilter.length > 0 ? libView.activeFolderName : "典藏片库"
                                readonly property int totalItems: Math.max(Hub.libraryTotal, Hub.libraryLoadedCount)
                                readonly property bool seriesGrouped: Hub.libraryModel.groupSeries && Hub.libraryModel.count > 0 && Hub.libraryModel.count !== Hub.libraryLoadedCount
                                text: {
                                    var main = baseTitle + " · " + totalItems + " 部"
                                    if (Hub.libraryHasMore) {
                                        return main + "（已载 " + Hub.libraryLoadedCount + (seriesGrouped ? (" · " + Hub.libraryModel.count + " 组") : "") + "）"
                                    }
                                    return seriesGrouped ? (main + "（" + Hub.libraryModel.count + " 组）") : main
                                }
                                color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold
                                width: Math.min(implicitWidth, Math.max(260, toolbarRow.width - 36)); elide: Text.ElideRight
                                anchors.verticalCenter: parent.verticalCenter
                            }

                            // Active search filter clear chip (P3-01)
                            Rectangle {
                                visible: libView.searchQuery.trim().length > 0
                                height: 26; width: searchChipRow.implicitWidth + 14; radius: 8
                                color: Theme.accentSoft
                                border.width: 1; border.color: Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.38)
                                anchors.verticalCenter: parent.verticalCenter
                                Row {
                                    id: searchChipRow
                                    anchors.centerIn: parent
                                    spacing: 6
                                    Text {
                                        text: "搜索：“" + (libView.searchQuery.trim().length > 14 ? (libView.searchQuery.trim().slice(0, 13) + "…") : libView.searchQuery.trim()) + "”"
                                        color: Theme.ink1
                                        font.pixelSize: 11; font.weight: Font.Medium
                                        anchors.verticalCenter: parent.verticalCenter
                                    }
                                    VectorIcon { name: "close"; size: 10; color: Theme.ink2; anchors.verticalCenter: parent.verticalCenter }
                                }
                                MouseArea {
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: libView.clearSearchRequested()
                                }
                            }

                            // Clean filter pills
                            Rectangle {
                                height: 28; width: filtRow.implicitWidth + 6; radius: 8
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
                                            id: rectangleObj1387
                                            required property var modelData
                                            readonly property bool sel: libView.activeFilter === modelData.id
                                            height: 22; width: fltLbl.implicitWidth + 14; radius: 6
                                            color: sel ? Theme.bgRaised : (fltMa.containsMouse ? Theme.bgControl : "transparent")
                                            border.width: sel ? 1 : 0; border.color: Theme.borderSubtle
                                            Text {
                                                id: fltLbl; anchors.centerIn: parent
                                                text: rectangleObj1387.modelData.label
                                                color: rectangleObj1387.sel ? Theme.ink1 : Theme.ink2
                                                font.pixelSize: 11; font.weight: rectangleObj1387.sel ? Font.DemiBold : Font.Normal
                                            }
                                            MouseArea {
                                                id: fltMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                                onClicked: libView.filterChanged(rectangleObj1387.modelData.id)
                                            }
                                        }
                                    }
                                }
                            }

                            // Folder Bookmarks Filter Trigger (menu hoisted to libView root z:45 so delegates NEVER cover it!)
                            IconButton {
                                id: fBtn
                                visible: Hub.folderBookmarks.length > 0
                                iconName: "folder"
                                label: {
                                    if (libView.folderFilter.length === 0) return "目录 (" + Hub.folderBookmarks.length + ")"
                                    var n = libView.activeFolderName
                                    return n.length > 14 ? (n.slice(0, 13) + "…") : n
                                }
                                compact: true; buttonHeight: 28; outlined: true
                                active: libView.folderFilter.length > 0 || libView.folderMenuOpen
                                tooltip: libView.folderFilter.length > 0 ? libView.folderFilter : "按已扫描目录筛选"
                                anchors.verticalCenter: parent.verticalCenter
                                onClicked: {
                                    var pt = fBtn.mapToItem(libView, 0, fBtn.height + 6)
                                    libView.folderPopupX = Math.max(12, Math.min(pt.x, libView.width - 252))
                                    libView.folderPopupY = Math.max(56, Math.min(pt.y, libView.height - 260))
                                    libView.sortMenuOpen = false
                                    libView.folderMenuOpen = !libView.folderMenuOpen
                                }
                            }
                        }

                        Row {
                            id: rightToolRow
                            anchors.right: parent.right
                            y: toolbarRow.stacked ? 38 : Math.round((parent.height - height) / 2)
                            spacing: 8

                            // Sort dropdown trigger (menu hoisted to libView root z:45!)
                            IconButton {
                                id: sortBtn
                                iconName: "sort"
                                label: libView.activeSortLabel + (Hub.libraryModel.sortAsc ? " ↑" : " ↓")
                                compact: true; buttonHeight: 28; outlined: true
                                active: libView.sortMenuOpen
                                tooltip: "切换片库排序方式"
                                anchors.verticalCenter: parent.verticalCenter
                                onClicked: {
                                    var pt = sortBtn.mapToItem(libView, sortBtn.width - 168, sortBtn.height + 6)
                                    libView.sortPopupX = Math.max(12, Math.min(pt.x, libView.width - 180))
                                    libView.sortPopupY = Math.max(56, Math.min(pt.y, libView.height - 280))
                                    libView.folderMenuOpen = false
                                    libView.sortMenuOpen = !libView.sortMenuOpen
                                }
                            }

                            // 4-Mode View Switcher: 海报 2:3 | 影廊 16:9 | 暗房观片台 (Oklab 光谱) | 列表
                            Rectangle {
                                height: 28; width: vmRow.implicitWidth + 6; radius: 8
                                color: Theme.bgSunken; border.width: 1; border.color: Theme.borderSubtle
                                anchors.verticalCenter: parent.verticalCenter
                                Row {
                                    id: vmRow
                                    anchors.centerIn: parent; spacing: 2
                                    Repeater {
                                        model: [
                                            { id: "poster",     icon: "grid",    tip: "竖版海报 (2:3)" },
                                            { id: "gallery",    icon: "gallery", tip: "宽屏影廊 (16:9)" },
                                            { id: "lighttable", icon: "palette", tip: "暗房观片台 (Oklab 色谱排列)" },
                                            { id: "list",       icon: "list",    tip: "紧凑列表" }
                                        ]
                                        IconButton {
                                            required property var modelData
                                            iconName: modelData.icon
                                            compact: true; buttonHeight: 22
                                            active: libView.viewMode === modelData.id
                                            tooltip: modelData.tip
                                            tooltipBelow: true
                                            onClicked: {
                                                libView.viewMode = modelData.id
                                                Hub.setSetting("libraryViewMode", modelData.id)
                                            }
                                        }
                                    }
                                }
                            }

                            // Visible Dialogue Subtitle FTS5 Indexer Trigger (makes 台词瞬移 directly discoverable!)
                            IconButton {
                                visible: Hub.libraryItems.length > 0
                                iconName: "subtitles"
                                label: "台词索引"
                                compact: true; buttonHeight: 28; outlined: true
                                tooltip: "扫描片库字幕建立台词全文瞬移索引（Ctrl+K 检索台词）"
                                tooltipBelow: true
                                anchors.verticalCenter: parent.verticalCenter
                                onClicked: libView.indexDialoguesRequested()
                            }

                            // On-demand Scan Folder trigger
                            IconButton {
                                iconName: Hub.scanning ? "refresh" : "folder-open"
                                label: Hub.scanning ? "扫描中…" : "扫描目录"
                                compact: true; buttonHeight: 28
                                accentFilled: libView.scanBarOpen || Hub.libraryItems.length === 0
                                outlined: !(libView.scanBarOpen || Hub.libraryItems.length === 0)
                                anchors.verticalCenter: parent.verticalCenter
                                onClicked: libView.scanBarOpen = !libView.scanBarOpen
                            }
                        }
                    }

                    // Expandable Clean Scan Bar
                    BentoMotion {
                        id: scanBarMotion
                        active: libView.scanBarOpen
                        manageVisible: true
                        enterOffsetY: -6
                        width: parent.width; height: 46

                        Rectangle {
                            anchors.fill: parent; radius: 10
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
                                    text: (Hub.settings && Hub.settings.lastScanDir && String(Hub.settings.lastScanDir).length > 0)
                                          ? String(Hub.settings.lastScanDir)
                                          : (Desktop.defaultVideosDir || Hub.defaultVideosDir)
                                    onTextEdited: userEdited = true
                                    onAccepted: {
                                        if (text.trim().length > 0) {
                                            Hub.setSetting("lastScanDir", text.trim())
                                            libView.scanRequested(text.trim())
                                            libView.scanBarOpen = false
                                        }
                                    }
                                    Connections {
                                        target: Hub
                                        function onSettingsChanged() {
                                            if (!scanInput.userEdited && !scanInput.activeFocus) {
                                                let saved = (Hub.settings && Hub.settings.lastScanDir) ? String(Hub.settings.lastScanDir) : ""
                                                scanInput.text = saved.length > 0 ? saved : (Desktop.defaultVideosDir || Hub.defaultVideosDir)
                                            }
                                        }
                                    }
                                }
                            }
                            IconButton {
                                iconName: "folder-open"; label: "选择…"; compact: true; buttonHeight: 30; outlined: true
                                anchors.verticalCenter: parent.verticalCenter
                                onClicked: scanFolderDialog.open()
                            }
                            IconButton {
                                iconName: "refresh"; label: "立即扫描"; compact: true; buttonHeight: 30; accentFilled: true
                                anchors.verticalCenter: parent.verticalCenter
                                onClicked: {
                                    if (scanInput.text.trim().length > 0) {
                                        Hub.setSetting("lastScanDir", scanInput.text.trim())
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
                }

                // Empty library state
                Rectangle {
                    visible: Hub.libraryItems.length === 0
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
        }

    }

    // 3 Lean View-Mode Delegate Components (eliminates 67% wasted hidden QML nodes per GridView cell!)
    Component {
        id: posterDelegateComp
        Item {
            id: pCell
            required property int index
            required property var itemData
            width: posterGrid.cellWidth
            height: posterGrid.cellHeight

            PosterCard {
                x: libView.symmetricSidePad
                width: libView.cardWidth
                landscapeMode: libView.landscapeMode
                itemData: pCell.itemData
                onClicked: function(item) { libView.openDetail(item) }
                onPlayClicked: function(item) {
                    if (item.episodes && item.episodes.length > 1) libView.playQueue(item.episodes, 0)
                    else libView.playMedia(item.path, item.resumeSec || 0, false, item.title || "", item.sourceId || 0)
                }
                onFavoriteToggled: function(item) {
                    if (item.episodes && item.episodes.length > 1) {
                        let paths = []
                        for (let i = 0; i < item.episodes.length; ++i) {
                            if (item.episodes[i] && item.episodes[i].path) paths.push(item.episodes[i].path)
                        }
                        Hub.setFavoriteBatch(paths, !item.isFavorite, item.sourceId || 0)
                    } else {
                        Hub.toggleFavorite(item.path, item.sourceId || 0)
                    }
                }
                onContextMenuRequested: function(gx, gy, item) { libView.posterContextMenuRequested(gx, gy, item) }
            }
        }
    }

    Component {
        id: lightTableDelegateComp
        Item {
            id: ltCell
            required property int index
            required property var itemData
            width: posterGrid.cellWidth
            height: posterGrid.cellHeight

            // Darkroom Light Table Mode: illuminated contact-sheet slides sorted along Oklab Hue rainbow!
            Rectangle {
                id: lightSlide
                x: libView.symmetricSidePad
                width: libView.cardWidth
                height: Math.round(width * 1.44) + 12
                radius: 4
                readonly property var it: ltCell.itemData || ({})
                readonly property string artUrl: (it.posterPath && it.posterPath.length > 0)
                                                 ? ("file://" + it.posterPath)
                                                 : ((it.backdropPath && it.backdropPath.length > 0) ? ("file://" + it.backdropPath) : "")
                readonly property color filmHue: (it.accentColor && /^#[0-9a-fA-F]{6}$/.test(it.accentColor))
                                                 ? it.accentColor : "#2d323e"
                color: Theme.darkMode ? "#111317" : "#f7f5f0"
                border.width: ltMa.containsMouse ? 1.5 : 1
                border.color: ltMa.containsMouse ? Qt.lighter(filmHue, 1.35) : Qt.rgba(filmHue.r, filmHue.g, filmHue.b, 0.45)
                scale: ltMa.containsMouse && !Theme.reducedMotion ? 1.03 : 1.0
                z: ltMa.containsMouse ? 10 : 1
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: 150; easing.type: Easing.OutCubic } }

                RoundedImage {
                    id: ltImg
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                    anchors.margins: 2
                    height: parent.height - 14
                    radius: 3
                    source: lightSlide.artUrl
                    maxDecodeWidth: 280
                }

                Rectangle {
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    anchors.margins: 2
                    height: 8; radius: 2
                    color: lightSlide.filmHue
                    opacity: ltMa.containsMouse ? 1.0 : 0.84
                }

                Rectangle {
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    anchors.bottomMargin: 12; anchors.leftMargin: 2; anchors.rightMargin: 2
                    height: 36; radius: 2
                    opacity: ltMa.containsMouse ? 1.0 : 0.0
                    visible: opacity > 0.01
                    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 130 } }
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: "#0007080a" }
                        GradientStop { position: 1.0; color: "#e607080a" }
                    }
                    Text {
                        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                        anchors.margins: 6
                        text: lightSlide.it.title || "Untitled"
                        color: "#f5f4f0"; font.pixelSize: 11; font.weight: Font.Medium
                        elide: Text.ElideRight
                    }
                }

                MouseArea {
                    id: ltMa
                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                    onEntered: if (lightSlide.it.accentColor) Theme.setAmbientFromHex(lightSlide.it.accentColor)
                    onClicked: function(m) {
                        if (m.button === Qt.RightButton) {
                            let pt = ltMa.mapToItem(null, m.x, m.y)
                            libView.posterContextMenuRequested(pt.x, pt.y, ltCell.itemData)
                        } else {
                            libView.openDetail(ltCell.itemData)
                        }
                    }
                    onDoubleClicked: {
                        if (lightSlide.it.episodes && lightSlide.it.episodes.length > 1) libView.playQueue(lightSlide.it.episodes, 0)
                        else libView.playMedia(lightSlide.it.path, lightSlide.it.resumeSec || 0, false, lightSlide.it.title || "", lightSlide.it.sourceId || 0)
                    }
                }
            }
        }
    }

    Component {
        id: listDelegateComp
        Item {
            id: listCell
            required property int index
            required property var itemData
            width: posterGrid.cellWidth
            height: posterGrid.cellHeight

            // Compact Cinema List Row
            Rectangle {
                id: listRow
                x: libView.pagePad
                width: libView.availGridW
                height: 64
                radius: 8
                color: listMa.containsMouse ? Theme.bgRaised : Qt.rgba(Theme.bgRaised.r, Theme.bgRaised.g, Theme.bgRaised.b, 0.72)
                border.width: 1
                border.color: listMa.containsMouse ? Theme.borderStrong : Theme.borderSubtle
                scale: (listMa.pressed && !Theme.reducedMotion) ? 0.994 : 1.0
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }

                readonly property var it: listCell.itemData || ({})
                readonly property bool isFinished: !!(it.isWatched)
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
                            let pt = listMa.mapToItem(null, m.x, m.y)
                            libView.posterContextMenuRequested(pt.x, pt.y, listCell.itemData)
                        } else {
                            libView.openDetail(listCell.itemData)
                        }
                    }
                }

                Rectangle {
                    id: lThumb
                    anchors.left: parent.left; anchors.leftMargin: 10; anchors.verticalCenter: parent.verticalCenter
                    width: 84; height: 48; radius: 5
                    color: Theme.bgSunken; border.width: 1; border.color: Theme.borderSubtle
                    RoundedImage {
                        id: lImg; anchors.fill: parent; anchors.margins: 1; radius: 4
                        source: listRow.thumbUrl; maxDecodeWidth: 180
                    }
                    VectorIcon { visible: !lImg.ready; anchors.centerIn: parent; name: libView.isAudioContainer(listRow.it.container) ? "music" : "play"; size: 16; color: Theme.ink4 }
                }

                Column {
                    anchors.left: lThumb.right; anchors.leftMargin: 12; anchors.verticalCenter: parent.verticalCenter
                    width: parent.width - 280; spacing: 4
                    Row {
                        width: parent.width; spacing: 6
                        Text {
                            text: listCell.itemData.title || "Untitled"
                            color: Theme.ink1; font.pixelSize: 13; font.weight: Font.DemiBold
                            elide: Text.ElideRight; width: Math.min(implicitWidth, parent.width - 140)
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Repeater {
                            model: listRow.sortedBadges
                            Rectangle {
                                id: rectangleObj1801
                                required property string modelData
                                height: 17; width: lbTxt.implicitWidth + 8; radius: 4
                                color: Theme.bgSunken; border.width: 1; border.color: Theme.borderSubtle
                                anchors.verticalCenter: parent.verticalCenter
                                Text { id: lbTxt; anchors.centerIn: parent; text: rectangleObj1801.modelData; color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Medium }
                            }
                        }
                    }
                    Row {
                        spacing: 10
                        Text { visible: (listCell.itemData.rating || 0) > 0.05; text: "★ " + Number(listCell.itemData.rating || 0).toFixed(1); color: Theme.badgeHdr; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.DemiBold }
                        Text { visible: (listCell.itemData.year || 0) > 0; text: String(listCell.itemData.year || ""); color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11 }
                        Text { visible: (listCell.itemData.durationSec || 0) > 1; text: Theme.formatTime(listCell.itemData.durationSec); color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11 }
                        Text { visible: (listCell.itemData.sizeBytes || 0) > 0; text: Theme.formatSize(listCell.itemData.sizeBytes); color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11 }
                        Text { visible: (listCell.itemData.episodeCount || 0) > 1; text: "共 " + listCell.itemData.episodeCount + " 集"; color: Theme.ink1; font.pixelSize: 11; font.weight: Font.Medium }
                    }
                }

                Row {
                    z: 5
                    anchors.right: parent.right; anchors.rightMargin: 12; anchors.verticalCenter: parent.verticalCenter
                    spacing: 6
                    IconButton {
                        iconName: "heart"; compact: true; buttonHeight: 28
                        active: !!listCell.itemData.isFavorite
                        tooltip: listCell.itemData.isFavorite ? "取消收藏" : "加入收藏"
                        onClicked: {
                            var item = listCell.itemData
                            if (item.episodes && item.episodes.length > 1) {
                                let paths = []
                                for (let i = 0; i < item.episodes.length; ++i) {
                                    if (item.episodes[i] && item.episodes[i].path) paths.push(item.episodes[i].path)
                                }
                                Hub.setFavoriteBatch(paths, !item.isFavorite, item.sourceId || 0)
                            } else {
                                Hub.toggleFavorite(item.path, item.sourceId || 0)
                            }
                        }
                    }
                    IconButton {
                        iconName: listRow.isFinished ? "refresh" : "play"
                        label: listRow.isFinished ? "重播" : ((listCell.itemData.progress || 0) > 0.02 ? "继续" : "播放")
                        compact: true; buttonHeight: 28
                        accentFilled: !listRow.isFinished
                        outlined: listRow.isFinished
                        onClicked: {
                            var item = listCell.itemData
                            if (listRow.isFinished) {
                                libView.playMedia(item.path, 0, false, item.title || "", item.sourceId || 0)
                            } else if (item.episodes && item.episodes.length > 1) {
                                libView.playQueue(item.episodes, 0)
                            } else {
                                libView.playMedia(item.path, item.resumeSec || 0, false, item.title || "", item.sourceId || 0)
                            }
                        }
                    }
                }
            }
        }
    }

    // Hoisted Folder Bookmarks Popover (z: 38 above posterGrid delegates so it is NEVER clipped or occluded!)
    Rectangle {
        id: folderPopover
        z: 38
        readonly property bool isOpen: libView.folderMenuOpen
        opacity: isOpen ? 1.0 : 0.0
        visible: opacity > 0.01
        enabled: isOpen
        x: libView.folderPopupX
        y: libView.folderPopupY
        width: 240
        height: Math.min(280, folderCol.implicitHeight + 12)
        radius: 10
        color: Theme.bgRaised
        border.width: 1
        border.color: Theme.borderStrong
        transformOrigin: Item.TopLeft
        scale: isOpen ? 1.0 : 0.96
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: folderPopover.isOpen ? Theme.durFast : 100; easing.type: Easing.OutQuint } }
        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: folderPopover.isOpen ? Theme.durFast : 100; easing.type: Easing.OutQuint } }

        Flickable {
            anchors.fill: parent; anchors.margins: 6
            contentWidth: width; contentHeight: folderCol.implicitHeight
            clip: true; boundsBehavior: Flickable.StopAtBounds
            interactive: contentHeight > height

            Column {
                id: folderCol
                width: parent.width; spacing: 2

                IconButton {
                    width: parent.width; fullWidth: true; compact: true; buttonHeight: 28
                    active: libView.folderFilter.length === 0
                    label: "全部已扫描目录"
                    onClicked: {
                        libView.folderMenuOpen = false
                        libView.clearFolderFilterRequested()
                    }
                }

                Repeater {
                    model: Hub.folderBookmarks
                    Item {
                        id: itemObj1908
                        required property var modelData
                        width: folderCol.width; height: 28
                        Row {
                            anchors.fill: parent; spacing: 4
                            IconButton {
                                width: parent.width - 30; fullWidth: true; compact: true; buttonHeight: 28
                                active: libView.folderFilter === itemObj1908.modelData.path
                                label: itemObj1908.modelData.name || itemObj1908.modelData.path
                                onClicked: {
                                    libView.folderMenuOpen = false
                                    libView.folderFilterSelected(itemObj1908.modelData.path)
                                }
                            }
                            IconButton {
                                iconName: "trash"; compact: true; buttonHeight: 26
                                tooltip: "移除目录收藏"
                                anchors.verticalCenter: parent.verticalCenter
                                onClicked: {
                                    libView.folderMenuOpen = false
                                    libView.removeFolderBookmarkRequested(itemObj1908.modelData.path, itemObj1908.modelData.name || itemObj1908.modelData.path)
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Hoisted Sort Popover (z: 38 above posterGrid delegates!)
    Rectangle {
        id: sortPopover
        z: 38
        readonly property bool isOpen: libView.sortMenuOpen
        opacity: isOpen ? 1.0 : 0.0
        visible: opacity > 0.01
        enabled: isOpen
        x: libView.sortPopupX
        y: libView.sortPopupY
        width: 168
        height: sortCol.implicitHeight + 12
        radius: 10
        color: Theme.bgRaised
        border.width: 1
        border.color: Theme.borderStrong
        transformOrigin: Item.TopRight
        scale: isOpen ? 1.0 : 0.96
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: sortPopover.isOpen ? Theme.durFast : 100; easing.type: Easing.OutQuint } }
        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: sortPopover.isOpen ? Theme.durFast : 100; easing.type: Easing.OutQuint } }

        Column {
            id: sortCol
            anchors.fill: parent; anchors.margins: 6; spacing: 2
            Repeater {
                model: libView.sortOptions
                IconButton {
                    required property var modelData
                    width: parent.width; fullWidth: true; compact: true; buttonHeight: 28
                    active: Hub.libraryModel.sortBy === modelData.id
                    label: modelData.label + (Hub.libraryModel.sortBy === modelData.id ? (Hub.libraryModel.sortAsc ? "  ↑" : "  ↓") : "")
                    onClicked: {
                        if (Hub.libraryModel.sortBy === modelData.id) {
                            Hub.libraryModel.setSort(modelData.id, !Hub.libraryModel.sortAsc)
                        } else {
                            Hub.libraryModel.setSort(modelData.id, modelData.id === "title" || modelData.id === "spectrum")
                        }
                        Hub.setSetting("librarySortBy", Hub.libraryModel.sortBy)
                        Hub.setSetting("librarySortAsc", Hub.libraryModel.sortAsc ? "1" : "0")
                        libView.sortMenuOpen = false
                    }
                }
            }
            Rectangle { width: parent.width - 10; height: 1; anchors.horizontalCenter: parent.horizontalCenter; color: Theme.borderSubtle }
            IconButton {
                width: parent.width; fullWidth: true; compact: true; buttonHeight: 28
                active: Hub.libraryModel.groupSeries
                label: Hub.libraryModel.groupSeries ? "✓ 剧集自动聚拢" : "   剧集自动聚拢"
                onClicked: {
                    Hub.libraryModel.groupSeries = !Hub.libraryModel.groupSeries
                    libView.sortMenuOpen = false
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
            onPlayRequested: function(path, resumeSec, title, sourceId) {
                libView.playMedia(path, resumeSec || 0, false, title, sourceId || 0)
            }
            onDeleteRequested: function(id, title) {
                libView.confirmDeleteTicket(id, title || "该观影票根")
            }
            onVisibleChanged: {
                if (!visible && !open) {
                    Qt.callLater(function() { homeTicketShowcaseLoader.active = false })
                }
            }
        }
    }
}
