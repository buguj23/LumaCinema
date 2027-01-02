pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema
import QtQuick.Window
import QtQuick.Dialogs

Window {
    id: win
    width: 1280
    height: 780
    minimumWidth: 960
    minimumHeight: 600
    // LNX-19: Start hidden so main.cpp calls setGraphicsConfiguration() strictly BEFORE win->show().
    visible: false
    // Frameless mode and in-window video-hole embedding use a transparent root surface so
    // the compositor reveals rounded corners and the underlying video subsurface cleanly.
    color: (win.framelessRounded || (win.currentRoute === "player" && Player.videoHoleActive))
           ? "transparent"
           : Theme.bgWindow
    flags: Qt.Window | (nativeWindowFrame ? 0 : Qt.FramelessWindowHint) | (alwaysOnTop ? Qt.WindowStaysOnTopHint : 0)
    title: Player.hasMedia ? (Player.mediaTitle + " — LumaCinema") : "LumaCinema"

    property string currentRoute: Player.hasMedia ? "player" : "library"
    property string activeFolderFilter: ""
    property string activeLibFilter: "all"
    property string activeSearchQuery: ""
    property string lastLoadedMediaPath: ""
    property bool alwaysOnTop: false
    property bool nativeWindowFrame: false
    property bool isFullscreen: win.visibility === Window.FullScreen
    readonly property bool backgroundIdle: !win.visible || win.visibility === Window.Minimized || !win.active
    onBackgroundIdleChanged: {
        if (backgroundIdle) lastHistoryRefreshMs = 0
        Hub.setBackgroundIdle(backgroundIdle)
        if (!backgroundIdle && Hub.connected) {
            syncRouteData(currentRoute)
        }
    }
    readonly property bool framelessRounded: !win.nativeWindowFrame && !win.isFullscreen && win.visibility !== Window.Maximized
    readonly property real windowCornerRadius: win.framelessRounded ? 12 : 0

    // Preserve LibraryView & secondary route states across lazy route switches (P2-04)
    property real savedLibraryScrollY: 0
    property int savedHeroIndex: 0
    property real libraryScrollY: 0
    property bool libraryWarmed: currentRoute === "library"
    property bool playerWarmed: false
    property bool playerSearchOpen: false
    property bool playerSearchOverlayMounted: false

    onPlayerSearchOpenChanged: {
        if (playerSearchOpen) playerSearchOverlayMounted = true
    }

    // Bounded LRU warm cache (max 2 secondary routes) + persistent state snapshot for HistoryView
    property var warmSecondaryRoutes: []
    property string savedHistoryStatusFilter: "all"
    property string savedHistorySearchFilter: ""
    property real savedHistoryScrollY: 0
    property double lastHistoryRefreshMs: 0

    function touchWarmRoute(route) {
        if (route !== "history" && route !== "favorites" && route !== "tickets"
                && route !== "servers" && route !== "iptv" && route !== "settings") {
            return
        }
        let prev = warmSecondaryRoutes
        let next = [route]
        for (let i = 0; i < prev.length; ++i) {
            if (prev[i] !== route && next.length < 2) {
                next.push(prev[i])
            }
        }
        warmSecondaryRoutes = next
        for (let j = 0; j < prev.length; ++j) {
            if (next.indexOf(prev[j]) < 0) {
                if (prev[j] === "history") lastHistoryRefreshMs = 0
                Hub.evictRouteCache(prev[j])
            }
        }
    }

    function isRouteWarm(route) {
        return currentRoute === route || warmSecondaryRoutes.indexOf(route) >= 0
    }

    property string activeSettingsSection: "appearance"
    property string toastText: ""
    property bool toastError: false
    property string toastUndoLabel: ""
    property var toastUndoAction: null

    function syncRouteData(route) {
        if (!Hub.connected) return
        if (route === "library") {
            // P2-04: Only refresh what library actually needs; NEVER pull 1 MiB history.list or tickets.list here!
            Hub.refreshLibrary(activeSearchQuery, activeLibFilter, activeFolderFilter)
            Hub.refreshFolders()
        } else if (route === "favorites") {
            Hub.refreshFavorites()
        } else if (route === "tickets") {
            Hub.refreshTickets()
            Hub.refreshScrapbook()
        } else if (route === "history") {
            const nowMs = Date.now()
            const qSync = Hub.historyQuery === savedHistorySearchFilter.trim()
                     && Hub.historyStatusFilter === savedHistoryStatusFilter
            const fresh = lastHistoryRefreshMs > 0 && (nowMs - lastHistoryRefreshMs) < 5000 && qSync
                       && Hub.historyItems && Hub.historyItems.length > 0
            if (!fresh) {
                lastHistoryRefreshMs = nowMs
                Hub.refreshHistory(savedHistorySearchFilter, savedHistoryStatusFilter)
            }
        } else if (route === "servers") {
            Hub.refreshSources()
            if (!Hub.browseEntries || Hub.browseEntries.length === 0) {
                Hub.browseFolder(Hub.browsePath)
            }
        } else if (route === "iptv") {
            Hub.refreshIptv("", "")
        } else if (route === "settings") {
            Hub.refreshCacheStats()
        }
    }

    // Pause background video when leaving "player" — NEVER pause background Hi-Res audio playback!
    onCurrentRouteChanged: {
        if (currentRoute === "library") libraryWarmed = true
        if (currentRoute === "player") {
            playerWarmed = true
            Desktop.trimPixmapCache()
        }
        touchWarmRoute(currentRoute)
        if (currentRoute !== "player" && Player.hasMedia && !Player.paused && !Player.externalDirectWindowActive && !Player.isAudioOnly) {
            Player.setPaused(true)
        }
        syncRouteData(currentRoute)
    }

    readonly property bool isEditingText: {
        var f = win.activeFocusItem
        if (!f) return false
        return f.hasOwnProperty("cursorPosition") || f.hasOwnProperty("selectionStart")
    }

    readonly property var playerItem: playerLoader.item
    readonly property var playerSearchItem: playerSearchOverlayLoader.item
    readonly property var forgeItem: forgeLoader.item
    readonly property var libItem: Theme.homeShell === "legacy" ? legacyLibLoader.item : figmaLibLoader.item
    readonly property var favItem: favLoader.item
    readonly property var ticketsItem: ticketsLoader.item
    readonly property bool forgeOpen: forgeItem ? forgeItem.open : false
    readonly property bool homeStoryboardActive: (Theme.homeShell !== "legacy")
                                              && (win.currentRoute === "library")
                                              && (libItem ? libItem.storyboardOpen === true : false)

    function ensurePlayerView() {
        if (!win.playerWarmed) win.playerWarmed = true
        return playerLoader.item
    }

    function openPlayerSearchOverlay() {
        win.playerSearchOverlayMounted = true
        win.playerSearchOpen = true
        if (playerSearchItem) playerSearchItem.focusSearchInput()
    }

    function closePlayerSearchOverlay() {
        if (!win.playerSearchOpen) return
        if (playerSearchItem) playerSearchItem.prepareClose()
        win.playerSearchOpen = false
        Hub.clearSearchResults()
        Hub.clearDialogueHits()
        if (win.currentRoute === "player" && playerItem) {
            playerItem.forceActiveFocus()
        }
    }

    function openTicketForge(path, title, specs, sourceId, ts, quote) {
        forgeLoader.active = true
        if (forgeItem) {
            forgeItem.walletTargetX = topBarShell.walletTabCenterX()
            forgeItem.openFor(path, title, specs, sourceId, ts, quote)
        }
    }

    function dismissTicketForge() {
        if (forgeItem) forgeItem.dismiss()
        Qt.callLater(function() { forgeLoader.active = false })
    }

    readonly property bool focusOnInteractiveButton: {
        const f = win.activeFocusItem
        if (!f) return false
        return Boolean((f.hasOwnProperty("isInteractiveButton") && f["isInteractiveButton"])
                       || (f.hasOwnProperty("isInteractiveControl") && f["isInteractiveControl"]))
    }

    readonly property bool playerOverlayOpen: win.currentRoute === "player"
                                           && playerItem !== null
                                           && (playerItem.activeDrawer !== ""
                                               || playerItem.moreMenuOpen
                                               || playerItem.contextMenuOpen)

    readonly property bool anyModalOpen: confirmDlg.open
                                      || win.forgeOpen
                                      || openUrlModal.open
                                      || ctxMenu.open
                                      || topBarShell.searchDropOpen
                                      || win.playerSearchOpen
                                      || (libItem ? (libItem.detailOpen || libItem.showcaseOpen) : false)
                                      || (favItem ? favItem.detailOpen : false)
                                      || (ticketsItem ? ticketsItem.showcaseOpen : false)

    readonly property bool playerShortcutsReady: win.currentRoute === "player"
                                              && !win.isEditingText
                                              && !win.anyModalOpen
                                              && !win.playerOverlayOpen

    function showToast(msg, isErr) {
        toastText = msg
        toastError = !!isErr
        toastUndoLabel = ""
        toastUndoAction = null
        toastTimer.interval = 3200
        toastTimer.restart()
    }

    function showUndoToast(msg, undoLabel, undoCallback) {
        toastText = msg
        toastError = false
        toastUndoLabel = undoLabel || "撤销"
        toastUndoAction = undoCallback || null
        toastTimer.interval = 5500
        toastTimer.restart()
    }

    function buildIptvHeaders(userAgent, referrer) {
        var h = []
        var cleanUa = userAgent ? String(userAgent).replace(/[\r\n\x00-\x1f\x7f]/g, "").trim() : ""
        var cleanRef = referrer ? String(referrer).replace(/[\r\n\x00-\x1f\x7f]/g, "").trim() : ""
        if (cleanUa.length > 0) h.push("User-Agent: " + cleanUa)
        if (cleanRef.length > 0) h.push("Referer: " + cleanRef)
        return h
    }

    function playQueueItems(items, startIdx) {
        if (!items || items.length === 0) return
        var paths = [], titles = [], sids = [], clipStarts = [], clipEnds = [], logicalPaths = [], validItems = []
        var mappedStart = -1
        for (let i = 0; i < items.length; ++i) {
            if (items[i] && items[i].path) {
                if (i === startIdx) mappedStart = validItems.length
                let backing = (items[i].backingPath && items[i].backingPath.length > 0) ? items[i].backingPath : items[i].path
                paths.push(backing)
                titles.push(items[i].title || "")
                sids.push(items[i].sourceId || 0)
                clipStarts.push(Number(items[i].clipStartSec || 0))
                clipEnds.push(Number(items[i].clipEndSec || 0))
                logicalPaths.push(items[i].path)
                validItems.push(items[i])
            }
        }
        if (validItems.length > 0) {
            let idx = mappedStart >= 0 ? mappedStart : Math.max(0, Math.min(startIdx, validItems.length - 1))
            Player.setQueue(paths, titles, idx, sids, [], clipStarts, clipEnds, logicalPaths)
            let chosen = validItems[idx]
            let chosenTarget = (chosen.backingPath && chosen.backingPath.length > 0) ? chosen.backingPath : chosen.path
            win.playMediaSmart(chosenTarget, chosen.resumeSec || 0, false, chosen.title || "", chosen.sourceId || 0,
                               Number(chosen.clipStartSec || 0), Number(chosen.clipEndSec || 0), chosen.path)
        }
    }

    function openPosterContextMenu(gx, gy, item) {
        if (!item || !item.path) return
        var isGrouped = !!(item.episodes && item.episodes.length > 1)
        var epPaths = []
        if (isGrouped) {
            for (let i = 0; i < item.episodes.length; ++i) {
                if (item.episodes[i] && item.episodes[i].path) epPaths.push(item.episodes[i].path)
            }
        }
        ctxMenu.popup(gx, gy, [
            { icon: "play",     label: "立即播放", callback: function() { win.playMediaSmart(item.path, item.resumeSec || 0, false, item.title || "", item.sourceId || 0) } },
            { icon: "sparkles", label: Desktop.isWayland ? "Wayland HDR 直出" : "Vulkan 独立直出", callback: function() { win.playMediaSmart(item.path, item.resumeSec || 0, true, item.title || "", item.sourceId || 0) } },
            { separator: true },
            { icon: "heart",    label: item.isFavorite ? (isGrouped ? "取消整剧收藏" : "取消收藏") : (isGrouped ? "收藏整部剧集" : "加入收藏"), callback: function() {
                if (isGrouped && epPaths.length > 0) Hub.setFavoriteBatch(epPaths, !item.isFavorite, item.sourceId || 0)
                else Hub.toggleFavorite(item.path, item.sourceId || 0)
            } },
            { icon: "check",    label: item.isWatched ? (isGrouped ? "整剧标为未看" : "标为未看") : (isGrouped ? "整剧标为已看" : "标为已看"), callback: function() {
                if (isGrouped && epPaths.length > 0) Hub.setWatchedBatch(epPaths, !item.isWatched)
                else Hub.toggleWatched(item.path)
            } },
            { icon: "external", label: "在文件管理器中显示", callback: function() { Desktop.revealInFileManager(item.path) } },
            { icon: "copy",     label: "复制文件路径", callback: function() { Desktop.copyText(item.path); win.showToast("路径已复制到剪贴板", false) } },
            { separator: true },
            { icon: "trash",    label: "移出片库", danger: true, callback: function() {
                confirmDlg.ask("移出片库", "确定将「" + (item.title || "未命名") + "」从片库中移除？", "移出", function() { Hub.deleteMediaItem(item.path) })
            } }
        ])
    }

    function toggleFullscreenMode() {
        if (win.visibility === Window.FullScreen) win.showNormal()
        else win.showFullScreen()
    }

    function openAndPlay(path, resumeSec, directHdr, displayTitle, httpHeaders, sourceId, liveStream, clipStartSec, clipEndSec, logicalPath) {
        currentRoute = "player"
        var cs = Number(clipStartSec || 0)
        var ce = Number(clipEndSec || 0)
        var lp = logicalPath || ""
        if (directHdr) {
            Player.loadMediaDirectHdr(path, resumeSec || 0, displayTitle || "", httpHeaders || [], sourceId || 0, !!liveStream, cs, ce, lp)
        } else {
            Player.loadMedia(path, resumeSec || 0, displayTitle || "", httpHeaders || [], sourceId || 0, !!liveStream, cs, ce, lp)
        }
    }

    function playMediaSmart(path, resumeSec, directHdr, displayTitle, sourceId, clipStartSec, clipEndSec, logicalPath) {
        if (!path || path.length === 0) return
        if (path.indexOf("http://") === 0 || path.indexOf("https://") === 0) {
            Hub.resolveAndPlay(path, resumeSec || 0, displayTitle || "", sourceId || 0, !!directHdr)
        } else {
            openAndPlay(path, resumeSec || 0, !!directHdr, displayTitle || "", [], sourceId || 0, false, clipStartSec || 0, clipEndSec || 0, logicalPath || "")
        }
    }

    function isSubtitleFile(urlOrPath) {
        var lower = (urlOrPath || "").toLowerCase()
        return /\.(srt|ass|ssa|vtt|sup|sub|idx)(\?.*)?$/.test(lower)
    }

    // Restores persisted settings once on Hub startup or after reset (zero OSD spam)
    function applyPersistedSettings() {
        Player.beginSettingsRestore()

        var tp = Hub.getSetting("themePreference", "")
        if (tp.length > 0) {
            Theme.applyThemePreference(tp, Desktop.systemDark)
        } else {
            let dm = Hub.getSetting("darkMode", "")
            if (dm === "0") Theme.applyThemePreference("light", Desktop.systemDark)
            else if (dm === "1") Theme.applyThemePreference("dark", Desktop.systemDark)
            else Theme.applyThemePreference("dark", Desktop.systemDark)
        }

        Theme.accentName = Hub.getSetting("accentName", "graphite") || "graphite"
        Theme.customAccentHex = Hub.getSetting("customAccentHex", "#c5a16b") || "#c5a16b"
        Theme.homeStyle = Hub.getSetting("homeStyle", "library") || "library"
        Theme.homeShell = Hub.getSetting("homeShell", "figma") || "figma"

        var hudMs = parseInt(Hub.getSetting("hudHideDelayMs", "3000"))
        Theme.hudHideDelayMs = isNaN(hudMs) ? 3000 : hudMs

        var bd = Hub.getSetting("blurDisabled", "0")
        Theme.blurDisabled = (bd === "1")

        var rm = Hub.getSetting("reducedMotion", "0")
        Theme.reducedMotion = (rm === "1")

        Player.setToneMode(Hub.getSetting("toneMode", "standard") || "standard")
        Player.setToneMapping(Hub.getSetting("toneMapping", "spline") || "spline")
        Player.setGamutMode(Hub.getSetting("gamutMode", "perceptual") || "perceptual")
        Player.setDisplayColorMode(Hub.getSetting("displayColorMode", "auto") || "auto")
        Player.setDisplayPrimaries(Hub.getSetting("displayPrimaries", "auto") || "auto")
        Player.setDisplayTrc(Hub.getSetting("displayTrc", "auto") || "auto")
        Player.setCustomIccPath(Hub.getSetting("customIccPath", "") || "")
        Player.setFilmGamutMode(Hub.getSetting("filmGamutMode", "reference") || "reference")
        Player.setSourcePrimariesOverride(Hub.getSetting("sourcePrimariesOverride", "auto") || "auto")
        Player.setShaderPreset(Hub.getSetting("shaderPreset", "none") || "none")
        Player.setInterpolationMode(Hub.getSetting("interpolationMode", "off") || "off")

        var enh = Hub.getSetting("enhanceEnabled", "0")
        Player.setEnhanceEnabled(enh === "1")
        var enhStr = parseFloat(Hub.getSetting("enhanceStrength", "0.50"))
        Player.setEnhanceStrength(isNaN(enhStr) ? 0.50 : enhStr)

        var sdr = Hub.getSetting("sdrToHdrEnabled", "0")
        Player.setSdrToHdrEnabled(sdr === "1")
        var sdrPeak = parseInt(Hub.getSetting("sdrToHdrPeak", "500"))
        Player.setSdrToHdrPeak(isNaN(sdrPeak) ? 500 : sdrPeak)

        var sat = parseInt(Hub.getSetting("hdrSaturation", "0"))
        Player.setHdrSaturation(isNaN(sat) ? 0 : sat)

        var step = parseInt(Hub.getSetting("seekStepSec", "10"))
        Player.setSeekStepSec((!isNaN(step) && step >= 2) ? step : 10)

        Player.setEndAction(Hub.getSetting("endAction", "pause") || "pause")
        Player.setScreenshotMode(Hub.getSetting("screenshotMode", "save") || "save")
        Player.setScreenshotFormat(Hub.getSetting("screenshotFormat", "png") || "png")
        Player.setScreenshotDir(Hub.getSetting("screenshotDir", "") || "")
        Player.setSubCodepage(Hub.getSetting("subCodepage", "auto") || "auto")
        Player.setPreferredAudioLang(Hub.getSetting("preferredAudioLang", "ja,jpn,zh,chi,en,eng") || "ja,jpn,zh,chi,en,eng")
        Player.setPreferredSubLang(Hub.getSetting("preferredSubLang", "zh,chi,chs,cht,zho,en,eng") || "zh,chi,chs,cht,zho,en,eng")
        var locMb = parseInt(Hub.getSetting("localCacheMB", "64"))
        Player.setLocalCacheMB(!isNaN(locMb) ? locMb : 64)
        var remMb = parseInt(Hub.getSetting("remoteCacheMB", "192"))
        Player.setRemoteCacheMB(!isNaN(remMb) ? remMb : 192)

        var hdrSubtitleDim = Hub.getSetting("hdrSubtitleDim", "1") !== "0"
        var subAssPreserve = Hub.getSetting("subAssPreserve", "1") !== "0"

        var sc = parseFloat(Hub.getSetting("subScale", "1.0"))
        var subScale = (!isNaN(sc) && sc >= 0.4) ? sc : 1.0
        var spPos = parseInt(Hub.getSetting("subPos", "96"))
        var subPos = (!isNaN(spPos) && spPos >= 10) ? spPos : 96
        var subFont = Hub.getSetting("subFont", "Noto Sans CJK SC") || "Noto Sans CJK SC"
        var subColor = Hub.getSetting("subColor", "#FFFFFF") || "#FFFFFF"
        var sBorder = parseFloat(Hub.getSetting("subBorderSize", "2.5"))
        var subBorderSize = isNaN(sBorder) ? 2.5 : sBorder
        var sBg = parseFloat(Hub.getSetting("subBgOpacity", "0.0"))
        var subBgOpacity = isNaN(sBg) ? 0.0 : sBg
        var secondarySubPos = Hub.getSetting("secondarySubPos", "top") || "top"

        Player.setHdrSubtitleDim(hdrSubtitleDim)
        Player.setSubAssPreserve(subAssPreserve)
        Player.setSubScale(subScale)
        Player.setSubPos(subPos)
        Player.setSubFont(subFont)
        Player.setSubColor(subColor)
        Player.setSubBorderSize(subBorderSize)
        Player.setSubBgOpacity(subBgOpacity)
        Player.setSecondarySubPos(secondarySubPos)

        Player.setHwdecEnabled(Hub.getSetting("hwdecEnabled", "1") !== "0")
        Player.setAutoPlayNext(Hub.getSetting("autoPlayNext", "1") !== "0")

        Player.setReplayGainMode(Hub.getSetting("replayGainMode", "no") || "no")

        var savedShaders = Hub.getSetting("activeCustomShaders", "")
        if (savedShaders.length > 0) {
            Player.setActiveCustomShaders(savedShaders.split(",").filter(function(s) { return s.length > 0 }))
        } else {
            Player.setActiveCustomShaders([])
        }

        var savedAudioDev = Hub.getSetting("audioDevice", "auto") || "auto"
        Player.selectAudioDevice(savedAudioDev)
        PipeWire.selectedSink = savedAudioDev

        PipeWire.spatialProfile = Hub.getSetting("spatialProfile", "stereo") || "stereo"
        PipeWire.passthroughEnabled = (Hub.getSetting("passthrough", "0") === "1")
        PipeWire.nightModeEnabled = (Hub.getSetting("nightMode", "0") === "1")
        PipeWire.loudnormEnabled = (Hub.getSetting("loudnorm", "0") === "1")
        PipeWire.soxrEnabled = (Hub.getSetting("soxr", "0") === "1")
        PipeWire.camillaDspEnabled = (Hub.getSetting("camillaDspEnabled", "0") === "1")
        PipeWire.camillaCrossoverEnabled = (Hub.getSetting("camillaCrossoverEnabled", "0") === "1")
        PipeWire.camillaCrossoverFamily = Hub.getSetting("camillaCrossoverFamily", "linkwitz-riley") || "linkwitz-riley"
        var xoverOrder = parseInt(Hub.getSetting("camillaCrossoverOrder", "4"), 10)
        PipeWire.camillaCrossoverOrder = isNaN(xoverOrder) ? 4 : xoverOrder
        var xoverFreq = parseFloat(Hub.getSetting("camillaCrossoverFreqHz", "80"))
        PipeWire.camillaCrossoverFreqHz = isNaN(xoverFreq) ? 80.0 : xoverFreq
        PipeWire.camillaDitherEnabled = (Hub.getSetting("camillaDitherEnabled", "0") === "1")
        PipeWire.camillaDitherType = Hub.getSetting("camillaDitherType", "lipshitz") || "lipshitz"
        var ditherBits = parseInt(Hub.getSetting("camillaDitherBits", "24"), 10)
        PipeWire.camillaDitherBits = isNaN(ditherBits) ? 24 : ditherBits
        PipeWire.spectrumEnabled = (Hub.getSetting("audioSpectrumEnabled", "1") !== "0")
        win.nativeWindowFrame = (Hub.getSetting("nativeWindowFrame", "0") === "1")
        var db = parseFloat(Hub.getSetting("dialogueBoostDb", "0.0"))
        PipeWire.dialogueBoostDb = isNaN(db) ? 0.0 : db

        Player.endSettingsRestore()
    }

    Timer {
        id: toastTimer
        interval: 3200
        onTriggered: {
            win.toastText = ""
            win.toastUndoLabel = ""
            win.toastUndoAction = null
        }
    }

    Connections {
        target: Desktop
        function onSystemDarkChanged() {
            if (Theme.themePreference === "system") {
                Theme.darkMode = Desktop.systemDark
            }
        }
        function onActionMessage(msg, isError) { win.showToast(msg, isError) }
    }

    Connections {
        target: Hub
        function onSettingsLoaded() { win.applyPersistedSettings() }
        function onToastMessage(msg, isError) { win.showToast(msg, isError) }
        function onHistoryRemoved(path, snapshot) {
            var title = (snapshot && snapshot.title) ? snapshot.title : "该条记录"
            win.showUndoToast("已移除「" + title + "」的观看记录", "撤销", function() {
                Hub.restoreHistory(snapshot)
            })
        }
        function onResolvedStreamReady(path, resumeSec, title, httpHeaders, sourceId, directHdr) {
            win.openAndPlay(path, resumeSec, !!directHdr, title, httpHeaders, sourceId, false)
        }
    }

    Connections {
        target: Player
        function onMediaStateChanged() {
            if (!Player.hasMedia) {
                win.lastLoadedMediaPath = ""
                return
            }
            if (Player.currentPath !== win.lastLoadedMediaPath) {
                win.lastLoadedMediaPath = Player.currentPath
                win.currentRoute = "player"
            }
        }
        function onClosePlayerRequested() {
            Player.stop()
            win.currentRoute = "library"
        }
        function onQueueRemoteItemRequested(path, title, sourceId) {
            win.playMediaSmart(path, 0, false, title, sourceId)
        }
        function onSeekPendingChanged() {
            if (Player.seekPending && win.forgeOpen && win.currentRoute === "player") {
                win.dismissTicketForge()
            }
        }
    }

    Connections {
        target: VerifyServer
        function onUiRouteRequested(route) {
            if (route === "theme:light") { Theme.applyThemePreference("light", Desktop.systemDark); return }
            if (route === "theme:dark") { Theme.applyThemePreference("dark", Desktop.systemDark); return }
            if (route === "theme:system") { Theme.applyThemePreference("system", Desktop.systemDark); return }
            if (route === "tickets:archive" || route === "tickets:folia" || route === "tickets:folia_film" || route === "tickets:mosaic") {
                win.dismissTicketForge()
                win.currentRoute = "tickets"
                let mode = route.split(":")[1]
                Qt.callLater(function() {
                    if (!ticketsItem) return
                    if (mode === "folia_film") {
                        let tk = ticketsItem.activeTicket
                        ticketsItem.enterFilmStoryboards(tk ? String(tk.path || "") : "", tk ? String(tk.title || "") : "")
                    } else {
                        ticketsItem.setWalletMode(mode)
                    }
                })
                return
            }
            if (route === "tickets:poker" || route.indexOf("tickets:showcase") === 0) {
                win.dismissTicketForge()
                win.currentRoute = "tickets"
                Qt.callLater(function() {
                    if (ticketsItem) {
                        ticketsItem.setWalletMode("archive")
                        ticketsItem.openActiveTicketShowcase()
                    }
                })
                return
            }
            if (route.indexOf("tickets:forge") === 0) {
                let sub = route.split(":")[2] || ""
                let first = (Hub.libraryModel && Hub.libraryModel.count > 0)
                            ? Hub.libraryModel.itemAt(0)
                            : ((Hub.allLibraryItems && Hub.allLibraryItems.length > 0) ? Hub.allLibraryItems[0] : null)
                let fp = first ? (first.path || "") : (Player.currentPath || "")
                let ft = first ? (first.title || "未命名影片") : (Player.mediaTitle || "未命名影片")
                win.openTicketForge(fp, ft, "1080P · HEVC 10-bit · FLAC 24-bit", 0, 120.0, "")
                let tf = forgeItem
                if (!tf) return
                if (sub === "title") {
                    tf.spiralProgress = 1.0
                    tf.stage = "title"
                } else if (sub === "draw") {
                    tf.spiralProgress = 1.0
                    tf.titleChars = Array.from(ft).slice(0, 28)
                    tf.stampedCharCount = tf.titleChars.length
                    tf.titleStamped = true
                    tf.stage = "draw"
                    tf.gachaFlipped = true
                } else if (sub === "custom") {
                    tf.spiralProgress = 1.0
                    tf.titleChars = Array.from(ft).slice(0, 28)
                    tf.stampedCharCount = tf.titleChars.length
                    tf.titleStamped = true
                    tf.stage = "draw"
                    tf.gachaFlipped = true
                    tf.enterCustomVisualPicker()
                } else if (sub === "material") {
                    tf.spiralProgress = 1.0
                    tf.titleChars = Array.from(ft).slice(0, 28)
                    tf.stampedCharCount = tf.titleChars.length
                    tf.titleStamped = true
                    tf.framePressedIn = true
                    if (tf.gachaCards.length > 0) tf.finalStillPath = tf.gachaCards[0].imagePath
                    else if (first && (first.backdropPath || first.posterPath)) tf.finalStillPath = first.backdropPath || first.posterPath
                    tf.stage = "material"
                    tf.triggerMaterialRoll("holo")
                }
                return
            }
            if (route.indexOf("settings:") === 0) {
                let sec = route.split(":")[1]
                let okSecs = ["appearance", "playback", "shortcuts", "audio", "library", "ai", "about"]
                if (okSecs.indexOf(sec) >= 0) win.activeSettingsSection = sec
                win.dismissTicketForge()
                win.currentRoute = "settings"
                return
            }
            if (route === "tickets:list") {
                win.dismissTicketForge()
                win.currentRoute = "tickets"
                Qt.callLater(function() {
                    if (ticketsItem) {
                        ticketsItem.setWalletMode("archive")
                        ticketsItem.compactListOpen = true
                    }
                })
                return
            }
            if (route === "detail" || route === "storyboard") {
                win.dismissTicketForge()
                win.currentRoute = "library"
                Theme.homeShell = "figma"
                Qt.callLater(function() {
                    let lv = figmaLibLoader.item
                    if (!lv) return
                    if (route === "detail") {
                        let firstDetail = (Hub.libraryModel && Hub.libraryModel.count > 0)
                                          ? Hub.libraryModel.itemAt(0)
                                          : ((Hub.allLibraryItems && Hub.allLibraryItems.length > 0) ? Hub.allLibraryItems[0] : null)
                        if (firstDetail && firstDetail.path) {
                            lv.detailWarmed = true
                            lv.selectedDetail = firstDetail
                        }
                    } else {
                        lv.openFilmStoryboardStage(0, 0)
                    }
                })
                return
            }
            if (route.length > 0) {
                win.dismissTicketForge()
                let validRoutes = ["library", "servers", "history", "favorites", "tickets", "iptv", "settings", "player"]
                let safeRoute = validRoutes.indexOf(route) >= 0 ? route : "library"
                if (win.currentRoute === safeRoute) win.syncRouteData(safeRoute)
                else win.currentRoute = safeRoute
            }
        }
        function onUiThemeRequested(mode) {
            Theme.applyThemePreference(mode, Desktop.systemDark)
        }
        function onUiOverlayRequested(overlay, visible) {
            const pv = win.ensurePlayerView()
            if (!pv) return
            if (overlay === "chrome") pv.chromeVisible = visible
            else pv.setOverlay(overlay, visible)
        }
    }

    function handleQuickJumpDialogue(hit) {
        if (!hit || !hit.mediaPath) return
        if (Player.hasMedia && Player.currentPath === hit.mediaPath) {
            Player.seekAbsolute(Number(hit.startSec || 0))
            if (win.currentRoute !== "player") win.currentRoute = "player"
        } else {
            win.playMediaSmart(hit.mediaPath, Number(hit.startSec || 0), false, hit.title || "", hit.sourceId || 0)
        }
        win.showToast("台词瞬移 ↦ " + Theme.formatTime(hit.startSec || 0), false)
    }

    function handleGlobalCommand(cmdId) {
        if (cmdId === "open_file") fileDialog.open()
        else if (cmdId === "open_url") openUrlModal.showModal()
        else if (cmdId === "index_dialogues") { Hub.indexDialogues(); win.showToast("正在扫描片库字幕建立台词索引…", false) }
        else if (cmdId === "theme_dark") { Theme.applyThemePreference("dark", Desktop.systemDark); Hub.setSetting("themePreference", "dark"); Hub.setSetting("darkMode", "1") }
        else if (cmdId === "theme_light") { Theme.applyThemePreference("light", Desktop.systemDark); Hub.setSetting("themePreference", "light"); Hub.setSetting("darkMode", "0") }
        else if (cmdId === "route_settings_shortcuts") { win.activeSettingsSection = "shortcuts"; win.currentRoute = "settings" }
        else if (cmdId === "route_settings_hw") { win.activeSettingsSection = "library"; win.currentRoute = "settings" }
    }

    // Window-level Cinema Keyboard Shortcuts
    Shortcut {
        sequence: "Ctrl+K"
        enabled: !confirmDlg.open && !win.forgeOpen && !openUrlModal.open && !ctxMenu.open
        onActivated: {
            if (win.currentRoute === "player") {
                // P1-05: Keep playing in-place; open cross-route search overlay above PlayerView!
                if (win.playerSearchOpen) win.closePlayerSearchOverlay()
                else win.openPlayerSearchOverlay()
            } else {
                topBarShell.focusSearchInput()
            }
        }
    }
    Shortcut {
        sequence: "Ctrl+O"
        enabled: !win.anyModalOpen
        onActivated: fileDialog.open()
    }
    Shortcut {
        sequence: "Ctrl+U"
        enabled: !win.anyModalOpen
        onActivated: openUrlModal.showModal()
    }
    Shortcut { sequence: "Shift+I";     enabled: win.currentRoute === "player" && !win.isEditingText && !win.anyModalOpen; onActivated: if (playerItem) playerItem.showStatsOverlay = !playerItem.showStatsOverlay }
    Shortcut { sequence: "PgUp";        enabled: win.playerShortcutsReady; onActivated: { if (Player.isLiveStream) Player.playPrevInQueue(); else Player.prevChapter() } }
    Shortcut { sequence: "PgDown";      enabled: win.playerShortcutsReady; onActivated: { if (Player.isLiveStream) Player.playNextInQueue(); else Player.nextChapter() } }
    Shortcut { sequence: "Space";       enabled: win.playerShortcutsReady && !win.focusOnInteractiveButton; onActivated: { if (playerItem && Player.hasMedia) playerItem.suppressNextPauseRipple = true; Player.togglePause(); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "K";           enabled: win.playerShortcutsReady; onActivated: { if (playerItem && Player.hasMedia) playerItem.suppressNextPauseRipple = true; Player.togglePause(); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "J";           enabled: win.playerShortcutsReady; onActivated: { Player.seekRelative(-Player.seekStepSec); if (playerItem) { playerItem.showSeekHud(-Player.seekStepSec); playerItem.pokeChrome() } } }
    Shortcut { sequence: "L";           enabled: win.playerShortcutsReady; onActivated: { Player.seekRelative(Player.seekStepSec); if (playerItem) { playerItem.showSeekHud(Player.seekStepSec); playerItem.pokeChrome() } } }
    Shortcut { sequence: "Left";        enabled: win.playerShortcutsReady; onActivated: { Player.seekRelative(-Player.seekStepSec); if (playerItem) { playerItem.showSeekHud(-Player.seekStepSec); playerItem.pokeChrome() } } }
    Shortcut { sequence: "Right";       enabled: win.playerShortcutsReady; onActivated: { Player.seekRelative(Player.seekStepSec); if (playerItem) { playerItem.showSeekHud(Player.seekStepSec); playerItem.pokeChrome() } } }
    Shortcut { sequence: "Shift+Left";  enabled: win.playerShortcutsReady; onActivated: { Player.seekRelative(-Player.seekStepSec * 3); if (playerItem) { playerItem.showSeekHud(-Player.seekStepSec * 3); playerItem.pokeChrome() } } }
    Shortcut { sequence: "Shift+Right"; enabled: win.playerShortcutsReady; onActivated: { Player.seekRelative(Player.seekStepSec * 3); if (playerItem) { playerItem.showSeekHud(Player.seekStepSec * 3); playerItem.pokeChrome() } } }
    Shortcut { sequence: "Home";        enabled: win.playerShortcutsReady; onActivated: { Player.seekAbsolute(0); Player.clearResumeHint(); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "End";         enabled: win.playerShortcutsReady; onActivated: { if (Player.duration > 10) Player.seekAbsolute(Player.duration - 5); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "Up";          enabled: win.playerShortcutsReady; onActivated: { Player.setVolume(Player.volume + 5); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "Down";        enabled: win.playerShortcutsReady; onActivated: { Player.setVolume(Player.volume - 5); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "[";           enabled: win.playerShortcutsReady; onActivated: { Player.setSpeed(Math.round((Player.speed - 0.1) * 10) / 10); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "]";           enabled: win.playerShortcutsReady; onActivated: { Player.setSpeed(Math.round((Player.speed + 0.1) * 10) / 10); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "Backspace";   enabled: win.playerShortcutsReady; onActivated: { Player.setSpeed(1.0); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "F";           enabled: win.playerShortcutsReady; onActivated: win.toggleFullscreenMode() }
    Shortcut { sequence: "M";           enabled: win.playerShortcutsReady; onActivated: { Player.setMuted(!Player.muted); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "I";           enabled: win.playerShortcutsReady || (win.currentRoute === "player" && !win.isEditingText && !win.anyModalOpen && playerItem !== null && playerItem.activeDrawer === "info"); onActivated: if (playerItem) playerItem.toggleDrawer("info") }
    Shortcut { sequence: "H";           enabled: win.playerShortcutsReady || (win.currentRoute === "player" && !win.isEditingText && !win.anyModalOpen && playerItem !== null && playerItem.activeDrawer === "hdr"); onActivated: if (playerItem) playerItem.toggleDrawer("hdr") }
    Shortcut { sequence: "P";           enabled: win.playerShortcutsReady || (win.currentRoute === "player" && !win.isEditingText && !win.anyModalOpen && playerItem !== null && playerItem.activeDrawer === "queue"); onActivated: if (playerItem) playerItem.toggleDrawer("queue") }
    Shortcut { sequence: "B";           enabled: win.playerShortcutsReady; onActivated: { Player.setAbSplitEnabled(!Player.abSplitEnabled); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "Shift+L";     enabled: win.playerShortcutsReady; onActivated: { Player.cycleAbLoop(); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "Alt+L";       enabled: win.playerShortcutsReady; onActivated: { Player.clearAbLoop(); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "Alt+T";       enabled: win.playerShortcutsReady; onActivated: { win.alwaysOnTop = !win.alwaysOnTop; Player.showOsd(win.alwaysOnTop ? "窗口已置顶 (Alt+T)" : "已取消窗口置顶") } }
    Shortcut { sequence: "G";           enabled: win.playerShortcutsReady; onActivated: { Player.setHdrAnalysisMode((Player.hdrAnalysisMode + 1) % 4); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: "Shift+G";     enabled: win.playerShortcutsReady; onActivated: if (playerItem) playerItem.captureScrapbookMoment(true) }
    Shortcut { sequence: "Shift+N";     enabled: win.playerShortcutsReady; onActivated: {
        var next = !PipeWire.nightModeEnabled
        PipeWire.nightModeEnabled = next
        Hub.setSetting("nightMode", next ? "1" : "0")
        Player.showOsd(next ? "深夜独映模式已开启 · 动态压限 + 对白增强" : "已退出深夜独映模式")
    } }
    Shortcut { sequence: "S";           enabled: win.playerShortcutsReady; onActivated: Player.takeScreenshot("") }
    Shortcut { sequence: ".";           enabled: win.playerShortcutsReady; onActivated: { Player.frameStep(); if (playerItem) playerItem.pokeChrome() } }
    Shortcut { sequence: ",";           enabled: win.playerShortcutsReady; onActivated: { Player.frameBackStep(); if (playerItem) playerItem.pokeChrome() } }
    // 0..9 jump to 0%..90% of video; Alt+0..3 select HDR optical scope modes directly
    Shortcut { sequence: "0"; enabled: win.playerShortcutsReady; onActivated: Player.seekFraction(0.0) }
    Shortcut { sequence: "1"; enabled: win.playerShortcutsReady; onActivated: Player.seekFraction(0.1) }
    Shortcut { sequence: "2"; enabled: win.playerShortcutsReady; onActivated: Player.seekFraction(0.2) }
    Shortcut { sequence: "3"; enabled: win.playerShortcutsReady; onActivated: Player.seekFraction(0.3) }
    Shortcut { sequence: "4"; enabled: win.playerShortcutsReady; onActivated: Player.seekFraction(0.4) }
    Shortcut { sequence: "5"; enabled: win.playerShortcutsReady; onActivated: Player.seekFraction(0.5) }
    Shortcut { sequence: "6"; enabled: win.playerShortcutsReady; onActivated: Player.seekFraction(0.6) }
    Shortcut { sequence: "7"; enabled: win.playerShortcutsReady; onActivated: Player.seekFraction(0.7) }
    Shortcut { sequence: "8"; enabled: win.playerShortcutsReady; onActivated: Player.seekFraction(0.8) }
    Shortcut { sequence: "9"; enabled: win.playerShortcutsReady; onActivated: Player.seekFraction(0.9) }
    Shortcut { sequence: "Alt+0"; enabled: win.playerShortcutsReady; onActivated: Player.setHdrAnalysisMode(0) }
    Shortcut { sequence: "Alt+1"; enabled: win.playerShortcutsReady; onActivated: Player.setHdrAnalysisMode(1) }
    Shortcut { sequence: "Alt+2"; enabled: win.playerShortcutsReady; onActivated: Player.setHdrAnalysisMode(2) }
    Shortcut { sequence: "Alt+3"; enabled: win.playerShortcutsReady; onActivated: Player.setHdrAnalysisMode(3) }
    Shortcut {
        sequence: "Escape"
        onActivated: {
            if (confirmDlg.open) { confirmDlg.open = false; return }
            if (win.forgeOpen) { win.dismissTicketForge(); return }
            if (openUrlModal.open) { openUrlModal.open = false; return }
            if (ctxMenu.open) { ctxMenu.dismiss(); return }
            if (win.playerSearchOpen) { win.closePlayerSearchOverlay(); return }
            if (topBarShell.searchDropOpen) { topBarShell.closeSearch(); return }
            if (libItem && libItem.showcaseOpen) { libItem.closeShowcase(); return }
            if (libItem && libItem.detailOpen) { libItem.closeDetail(); return }
            if (libItem && libItem.popoversOpen) { libItem.closePopovers(); return }
            if (favItem && favItem.detailOpen) { favItem.closeDetail(); return }
            if (ticketsItem && ticketsItem.showcaseOpen) { ticketsItem.closeShowcase(); return }
            if (win.currentRoute === "library" && (win.activeSearchQuery.length > 0 || topBarShell.searchText.length > 0)) {
                // clearSearch() -> searchSubmitted("") already updates activeSearchQuery & refreshes once.
                topBarShell.clearSearch()
                return
            }
            if (win.currentRoute === "iptv" && topBarShell.searchText.length > 0) {
                // clearSearch() -> searchSubmitted("") already triggers applyExternalSearch("").
                topBarShell.clearSearch()
                return
            }
            if (win.currentRoute === "player") {
                if (playerItem && (playerItem.activeDrawer !== "" || playerItem.contextMenuOpen || playerItem.showStatsOverlay || playerItem.moreMenuOpen)) {
                    playerItem.closeAllOverlays()
                } else if (win.visibility === Window.FullScreen) {
                    win.showNormal()
                }
            }
        }
    }

    FileDialog {
        id: fileDialog
        title: "选择本地视频或音频文件"
        nameFilters: ["Media Files (*.mkv *.mp4 *.m4v *.mov *.ts *.m2ts *.webm *.avi *.flac *.wav *.mp3 *.opus *.aac *.m4a)", "All Files (*)"]
        onAccepted: win.openAndPlay(selectedFile.toString(), 0, false, "", [], 0, false)
    }

    DropArea {
        id: globalDropArea
        anchors.fill: parent
        onDropped: function(drop) {
            if (!drop.hasUrls || drop.urls.length === 0) return
            var first = drop.urls[0].toString()
            if (win.isSubtitleFile(first) && Player.hasMedia) {
                Player.addExternalSubtitle(first)
                win.showToast("已加载外挂字幕", false)
            } else if (/\.(m3u8?)(\?.*)?$/i.test(first)) {
                Hub.importIptv(first)
                win.currentRoute = "iptv"
            } else {
                win.openAndPlay(first, 0, false, "", [], 0, false)
            }
        }
    }

    Item {
        id: rootScope
        anchors.fill: parent

        // LAYER 0: PlayerView (synchronous on-demand Loader + Cinema Curtain Transition)
        Loader {
            id: playerLoader
            anchors.fill: parent
            z: win.currentRoute === "player" ? 20 : 0
            active: win.playerWarmed || win.currentRoute === "player" || Player.engineActive || Player.hasMedia
            opacity: win.currentRoute === "player" ? 1.0 : 0.0
            visible: opacity > 0.01
            scale: win.currentRoute === "player" ? 1.0 : (Theme.reducedMotion ? 1.0 : 0.985)
            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durDrawerEnter; easing.type: Theme.easeOutEmphasized } }
            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durRoute; easing.type: Theme.easeOutEmphasized } }
            enabled: win.currentRoute === "player"
            sourceComponent: PlayerView {
                foreground: win.currentRoute === "player"
                fullscreen: win.isFullscreen
                alwaysOnTop: win.alwaysOnTop
                targetWindow: win
                onBackToLibrary: win.currentRoute = "library"
                onToggleFullscreen: win.toggleFullscreenMode()
                onToggleAlwaysOnTop: {
                    win.alwaysOnTop = !win.alwaysOnTop
                    Player.showOsd(win.alwaysOnTop ? "窗口已置顶 (Alt+T)" : "已取消窗口置顶")
                }
                onOpenFileRequested: fileDialog.open()
                onOpenTicketModal: function(path, title, specs, sourceId, ts) {
                    win.openTicketForge(path, title, specs, sourceId, ts, "")
                }
            }
        }

        // LAYER 1: Full-Bleed Cinema Atelier Shell (No SaaS Sidebar, No Nested Rounded Canvas!)
        Rectangle {
            id: shellView
            anchors.fill: parent
            z: 10
            opacity: win.currentRoute !== "player" ? 1.0 : 0.0
            visible: opacity > 0.01
            enabled: win.currentRoute !== "player"
            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }
            color: Theme.bgCanvas
            radius: win.windowCornerRadius
            clip: true

            // Lightweight static atmospheric canvas (zero fragment shader / offscreen FBO passes):
            // subtle Oklab ambient poster spill + darkroom vignette / museum cotton-paper tone.
            Item {
                id: atelierCanvasFx
                anchors.fill: parent
                z: 0
                visible: shellView.visible && win.currentRoute !== "tickets"

                readonly property real clampedSpill: Math.max(0.0, Math.min(0.14, Theme.ambientSpillStrength))
                readonly property real spillAlpha: Theme.darkMode ? clampedSpill : (clampedSpill * 0.45)

                // Overhead diffuse ambient poster bounce
                Rectangle {
                    anchors.fill: parent
                    radius: shellView.radius
                    gradient: Gradient {
                        GradientStop {
                            position: 0.0
                            color: Qt.rgba(Theme.ambientSpillColor.r, Theme.ambientSpillColor.g, Theme.ambientSpillColor.b, atelierCanvasFx.spillAlpha)
                        }
                        GradientStop {
                            position: 0.28
                            color: Qt.rgba(Theme.ambientSpillColor.r, Theme.ambientSpillColor.g, Theme.ambientSpillColor.b, atelierCanvasFx.spillAlpha * 0.52)
                        }
                        GradientStop {
                            position: 0.68
                            color: Qt.rgba(Theme.ambientSpillColor.r, Theme.ambientSpillColor.g, Theme.ambientSpillColor.b, atelierCanvasFx.spillAlpha * 0.08)
                        }
                        GradientStop {
                            position: 1.0
                            color: "transparent"
                        }
                    }
                }

                // Subtle darkroom vignette (dark mode) / warm cotton-paper depth wash (light mode)
                Rectangle {
                    anchors.fill: parent
                    radius: shellView.radius
                    gradient: Gradient {
                        GradientStop {
                            position: 0.0
                            color: Theme.darkMode
                                   ? Qt.rgba(0.0, 0.0, 0.0, 0.04)
                                   : Qt.rgba(Theme.bgCanvas.r, Theme.bgCanvas.g, Theme.bgCanvas.b, 0.0)
                        }
                        GradientStop {
                            position: 0.45
                            color: "transparent"
                        }
                        GradientStop {
                            position: 1.0
                            color: Theme.darkMode
                                   ? Qt.rgba(0.0, 0.0, 0.0, 0.08)
                                   : Qt.rgba(Theme.bgCanvas.r * 0.94, Theme.bgCanvas.g * 0.93, Theme.bgCanvas.b * 0.91, 0.14)
                        }
                    }
                }
            }

            // Route Transition Stage: choreographed depth settle on every route change
            Item {
                id: routeStage
                anchors.fill: parent
                z: 1
                transform: Translate { id: routeSlideTx; y: 0 }

                ParallelAnimation {
                    id: routeEnterAnim
                    NumberAnimation { target: routeStage; property: "opacity"; from: 0.0; to: 1.0; duration: Theme.durDrawerExit; easing.type: Theme.easeOut }
                    NumberAnimation { target: routeSlideTx; property: "y"; from: 14; to: 0; duration: Theme.durRoute; easing.type: Theme.easeOutEmphasized }
                }

                Connections {
                    target: win
                    function onCurrentRouteChanged() {
                        if (win.currentRoute !== "player" && !Theme.reducedMotion) {
                            routeEnterAnim.restart()
                        }
                    }
                }

            // On-demand lazy route Loaders — only the active route is instantiated
            Loader {
                id: legacyLibLoader
                anchors.fill: parent
                z: 1
                active: (win.currentRoute === "library" || win.libraryWarmed) && Theme.homeShell === "legacy"
                visible: win.currentRoute === "library" && Theme.homeShell === "legacy"
                enabled: win.currentRoute === "library" && Theme.homeShell === "legacy"
                sourceComponent: LibraryView {
                    routeActive: win.currentRoute === "library"
                    folderFilter: win.activeFolderFilter
                    activeFilter: win.activeLibFilter
                    searchQuery: win.activeSearchQuery
                    initialScrollY: win.savedLibraryScrollY
                    initialHeroIndex: win.savedHeroIndex
                    onScrollPositionUpdated: function(yVal) {
                        win.libraryScrollY = yVal
                        win.savedLibraryScrollY = yVal
                    }
                    onHeroIndexUpdated: function(idx) { win.savedHeroIndex = idx }
                    onPlayMedia: function(path, resumeSec, directHdr, title, sourceId) {
                        win.playMediaSmart(path, resumeSec, directHdr, title, sourceId)
                    }
                    onPlayQueue: function(items, startIdx) {
                        win.playQueueItems(items, startIdx)
                    }
                    onScanRequested: function(folderPath) { Hub.scanFolder(folderPath) }
                    onIndexDialoguesRequested: {
                        Hub.indexDialogues()
                        win.showToast("正在扫描片库字幕建立台词瞬移索引…", false)
                    }
                    onOpenFileRequested: fileDialog.open()
                    onOpenUrlRequested: openUrlModal.showModal()
                    onOpenHistoryRequested: win.currentRoute = "history"
                    onOpenServersRequested: win.currentRoute = "servers"
                    onOpenTicketsRequested: win.currentRoute = "tickets"
                    onFolderFilterSelected: function(f) { win.activeFolderFilter = f }
                    onClearFolderFilterRequested: win.activeFolderFilter = ""
                    onClearSearchRequested: {
                        // clearSearch() -> searchSubmitted("") updates activeSearchQuery & refreshes once.
                        topBarShell.clearSearch()
                    }
                    onRemoveFolderBookmarkRequested: function(folderPath, folderName) {
                        confirmDlg.ask(
                            "移除目录收藏",
                            "确定移除目录「" + folderName + "」？该目录下的入库影片记录也会一并从片库中清理（不会删除磁盘原文件）。",
                            "移除目录",
                            function() {
                                if (win.activeFolderFilter === folderPath) win.activeFolderFilter = ""
                                Hub.removeFolderBookmark(folderPath, true)
                            }
                        )
                    }
                    onFilterChanged: function(f) { win.activeLibFilter = f }
                    onConfirmDeleteMedia: function(path, title) {
                        confirmDlg.ask("移出片库", "确定将「" + title + "」从片库中移除？（不会删除磁盘原文件）", "移出", function() {
                            Hub.deleteMediaItem(path)
                        })
                    }
                    onConfirmDeleteTicket: function(id, title) {
                        confirmDlg.ask("删除观影票根", "确定删除纪念票根「" + title + "」？", "删除", function() {
                            Hub.deleteTicket(id)
                        })
                    }
                    onPosterContextMenuRequested: function(gx, gy, item) {
                        win.openPosterContextMenu(gx, gy, item)
                    }
                }
            }

            Loader {
                id: figmaLibLoader
                anchors.fill: parent
                z: 1
                active: (win.currentRoute === "library" || win.libraryWarmed) && Theme.homeShell !== "legacy"
                visible: win.currentRoute === "library" && Theme.homeShell !== "legacy"
                enabled: win.currentRoute === "library" && Theme.homeShell !== "legacy"
                sourceComponent: LibraryHomeView {
                    routeActive: win.currentRoute === "library"
                    folderFilter: win.activeFolderFilter
                    activeFilter: win.activeLibFilter
                    searchQuery: win.activeSearchQuery
                    initialScrollY: win.savedLibraryScrollY
                    initialHeroIndex: win.savedHeroIndex
                    onScrollPositionUpdated: function(yVal) {
                        win.libraryScrollY = yVal
                        win.savedLibraryScrollY = yVal
                    }
                    onHeroIndexUpdated: function(idx) { win.savedHeroIndex = idx }
                    onPlayMedia: function(path, resumeSec, directHdr, title, sourceId) {
                        win.playMediaSmart(path, resumeSec, directHdr, title, sourceId)
                    }
                    onPlayQueue: function(items, startIdx) {
                        win.playQueueItems(items, startIdx)
                    }
                    onScanRequested: function(folderPath) { Hub.scanFolder(folderPath) }
                    onIndexDialoguesRequested: {
                        Hub.indexDialogues()
                        win.showToast("正在扫描片库字幕建立台词瞬移索引…", false)
                    }
                    onOpenFileRequested: fileDialog.open()
                    onOpenUrlRequested: openUrlModal.showModal()
                    onOpenHistoryRequested: win.currentRoute = "history"
                    onOpenServersRequested: win.currentRoute = "servers"
                    onOpenTicketsRequested: win.currentRoute = "tickets"
                    onFolderFilterSelected: function(f) { win.activeFolderFilter = f }
                    onClearFolderFilterRequested: win.activeFolderFilter = ""
                    onClearSearchRequested: {
                        // clearSearch() -> searchSubmitted("") updates activeSearchQuery & refreshes once.
                        topBarShell.clearSearch()
                    }
                    onRemoveFolderBookmarkRequested: function(folderPath, folderName) {
                        confirmDlg.ask(
                            "移除目录收藏",
                            "确定移除目录「" + folderName + "」？该目录下的入库影片记录也会一并从片库中清理（不会删除磁盘原文件）。",
                            "移除目录",
                            function() {
                                if (win.activeFolderFilter === folderPath) win.activeFolderFilter = ""
                                Hub.removeFolderBookmark(folderPath, true)
                            }
                        )
                    }
                    onFilterChanged: function(f) { win.activeLibFilter = f }
                    onConfirmDeleteMedia: function(path, title) {
                        confirmDlg.ask("移出片库", "确定将「" + title + "」从片库中移除？（不会删除磁盘原文件）", "移出", function() {
                            Hub.deleteMediaItem(path)
                        })
                    }
                    onConfirmDeleteTicket: function(id, title) {
                        confirmDlg.ask("删除观影票根", "确定删除纪念票根「" + title + "」？", "删除", function() {
                            Hub.deleteTicket(id)
                        })
                    }
                    onPosterContextMenuRequested: function(gx, gy, item) {
                        win.openPosterContextMenu(gx, gy, item)
                    }
                }
            }

            Loader {
                id: serversLoader
                anchors.fill: parent
                active: win.isRouteWarm("servers")
                visible: win.currentRoute === "servers"
                enabled: win.currentRoute === "servers"
                sourceComponent: ServersView {
                    onPlayMedia: function(path, resumeSec, directHdr, title, httpHeaders, sourceId) {
                        win.openAndPlay(path, resumeSec, directHdr, title, httpHeaders, sourceId, false)
                    }
                    onConfirmDeleteSource: function(id, name) {
                        confirmDlg.ask("删除媒体服务器", "确定删除服务器「" + name + "」及其保存的认证凭据？", "删除", function() {
                            Hub.deleteRemoteSource(id)
                        })
                    }
                }
            }

            Loader {
                id: historyLoader
                anchors.fill: parent
                active: win.isRouteWarm("history")
                visible: win.currentRoute === "history"
                enabled: win.currentRoute === "history"
                sourceComponent: HistoryView {
                    routeActive: win.currentRoute === "history"
                    statusFilter: win.savedHistoryStatusFilter
                    searchFilter: win.savedHistorySearchFilter
                    initialScrollY: win.savedHistoryScrollY
                    onStatusFilterUpdated: function(st) {
                        win.savedHistoryStatusFilter = st
                        win.lastHistoryRefreshMs = Date.now()
                    }
                    onSearchFilterUpdated: function(q) {
                        win.savedHistorySearchFilter = q
                        win.lastHistoryRefreshMs = Date.now()
                    }
                    onScrollPositionUpdated: function(yVal) { win.savedHistoryScrollY = yVal }
                    onPlayMedia: function(path, resumeSec, directHdr, title, sourceId) {
                        win.playMediaSmart(path, resumeSec, directHdr, title, sourceId)
                    }
                    onDeleteHistoryRequested: function(item) {
                        if (!item || !item.path) return
                        Hub.removeHistory(item.path)
                    }
                    onConfirmClearHistory: confirmDlg.ask("清空播放记录", "确定清空所有历史观看进度？此操作不可撤销。", "全部清空", function() {
                        Hub.clearHistory()
                    })
                }
            }

            Loader {
                id: favLoader
                anchors.fill: parent
                active: win.isRouteWarm("favorites")
                visible: win.currentRoute === "favorites"
                enabled: win.currentRoute === "favorites"
                sourceComponent: FavoritesView {
                    onBrowseLibraryRequested: win.currentRoute = "library"
                    onPlayMedia: function(path, resumeSec, directHdr, title, sourceId) {
                        win.playMediaSmart(path, resumeSec, directHdr, title, sourceId)
                    }
                    onPlayQueue: function(items, startIdx) {
                        win.playQueueItems(items, startIdx)
                    }
                    onPosterContextMenuRequested: function(gx, gy, item) {
                        win.openPosterContextMenu(gx, gy, item)
                    }
                    onConfirmDeleteMedia: function(path, title) {
                        confirmDlg.ask("移出片库", "确定将「" + title + "」从片库中移除？（不会删除磁盘原文件）", "移出", function() {
                            Hub.deleteMediaItem(path)
                        })
                    }
                }
            }

            Loader {
                id: ticketsLoader
                anchors.fill: parent
                active: win.isRouteWarm("tickets")
                visible: win.currentRoute === "tickets"
                enabled: win.currentRoute === "tickets"
                sourceComponent: TicketWalletView {
                    onOpenNewTicketModal: {
                        win.openTicketForge("", "", "", 0, -1.0, "")
                    }
                    onOpenTicketFromScrapbook: function(path, title, timestampSec, quote) {
                        win.openTicketForge(path, title, "", 0, timestampSec, quote)
                    }
                    onConfirmDeleteTicket: function(id, title) {
                        confirmDlg.ask("删除观影票根", "确定删除纪念票根「" + title + "」？", "删除", function() {
                            Hub.deleteTicket(id)
                        })
                    }
                    onPlayMedia: function(path, resumeSec, directHdr, title, sourceId) {
                        win.playMediaSmart(path, resumeSec, directHdr, title, sourceId)
                    }
                }
            }

            Loader {
                id: iptvLoader
                anchors.fill: parent
                active: win.isRouteWarm("iptv")
                visible: win.currentRoute === "iptv"
                enabled: win.currentRoute === "iptv"
                sourceComponent: IptvView {
                    onBrowseLibraryRequested: win.currentRoute = "library"
                    onPlayChannel: function(url, name, userAgent, referrer) {
                        var chPaths = [], chTitles = [], startIdx = 0
                        var ua = userAgent || "", ref = referrer || ""
                        for (let i = 0; i < Hub.iptvModel.count; ++i) {
                            let ch = Hub.iptvModel.itemAt(i)
                            chPaths.push(ch.url)
                            chTitles.push(ch.name)
                            if (ch.url === url) {
                                startIdx = i
                                if (!ua && ch.userAgent) ua = ch.userAgent
                                if (!ref && ch.referrer) ref = ch.referrer
                            }
                        }
                        var headers = win.buildIptvHeaders(ua, ref)
                        if (chPaths.length > 0) Player.setQueue(chPaths, chTitles, startIdx, [], headers)
                        win.openAndPlay(url, 0, false, name, headers, 0, true)
                    }
                    onConfirmClearIptv: confirmDlg.ask("清空直播频道", "确定清空全部已导入的 IPTV 频道？", "全部清空", function() {
                        Hub.clearIptv()
                    })
                }
            }

            Loader {
                id: settingsLoader
                anchors.fill: parent
                active: win.isRouteWarm("settings")
                visible: win.currentRoute === "settings"
                enabled: win.currentRoute === "settings"
                sourceComponent: SettingsView {
                    activeSection: win.activeSettingsSection
                    nativeWindowFrame: win.nativeWindowFrame
                    onNativeWindowFrameChangeRequested: function(enabled) {
                        win.nativeWindowFrame = enabled
                        Hub.setSetting("nativeWindowFrame", enabled ? "1" : "0")
                    }
                    onSectionSelected: function(sec) { win.activeSettingsSection = sec }
                    onConfirmResetSettings: confirmDlg.ask(
                        "恢复默认设置",
                        "确定将所有外观、HDR 观感、快捷键和播放设置恢复默认值？（片库、收藏、服务器和票根不受影响）",
                        "恢复默认",
                        function() { Hub.resetSettings() }
                    )
                }
            }
            } // end routeStage

            // Floating Cinema Atelier Top Navigation Bar
            ProgressiveTopBar {
                id: topBarShell
                z: 30
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                currentRoute: win.currentRoute
                activeFilter: win.activeLibFilter
                customBackdropEnabled: false
                customBackdropColor: Theme.darkMode ? "#11181b" : "#e8e5e1"
                overDarkHero: win.currentRoute === "library"
                              && !(libItem && libItem.storyboardOpen)
                              && (Theme.homeShell === "legacy"
                                  ? (Theme.homeStyle !== "welcome" && win.libraryScrollY < Math.max(240, Math.round(win.height * 0.84) - 72))
                                  : (win.libraryScrollY < 110 && win.activeSearchQuery.length === 0))
                showThemeToggle: !(win.currentRoute === "library"
                                   && Theme.homeShell !== "legacy"
                                   && libItem
                                   && libItem.heroDominant
                                   && win.activeSearchQuery.length === 0
                                   && !(libItem && libItem.storyboardOpen))
                targetWindow: win
                nativeWindowFrame: win.nativeWindowFrame
                onRouteSelected: function(r) {
                    if (win.currentRoute === r) win.syncRouteData(r)
                    else win.currentRoute = r
                }
                onSearchSubmitted: function(q) {
                    if (win.currentRoute === "iptv" && iptvLoader.item) {
                        iptvLoader.item.applyExternalSearch(q)
                    } else {
                        win.activeSearchQuery = q
                        if (q.length > 0 && win.currentRoute !== "library") {
                            win.currentRoute = "library"
                        } else {
                            Hub.refreshLibrary(q, win.activeLibFilter, win.activeFolderFilter)
                        }
                    }
                }
                onFilterPicked: function(f) {
                    win.activeLibFilter = f
                    if (win.currentRoute !== "library") win.currentRoute = "library"
                }
                onOpenFileRequested: fileDialog.open()
                onOpenUrlRequested: openUrlModal.showModal()
                onQuickPlayMedia: function(item) {
                    if (item && item.path) win.playMediaSmart(item.path, item.resumeSec || 0, false, item.title || "", item.sourceId || 0)
                }
                onQuickPlayChannel: function(ch) {
                    if (!ch || !ch.url) return
                    var chPaths = [], chTitles = [], startIdx = 0
                    for (let i = 0; i < Hub.iptvModel.count; ++i) {
                        let c = Hub.iptvModel.itemAt(i)
                        chPaths.push(c.url)
                        chTitles.push(c.name)
                        if (c.url === ch.url) startIdx = i
                    }
                    var headers = win.buildIptvHeaders(ch.userAgent || "", ch.referrer || "")
                    if (chPaths.length > 0) Player.setQueue(chPaths, chTitles, startIdx, [], headers)
                    win.openAndPlay(ch.url, 0, false, ch.name || "", headers, 0, true)
                }
                onQuickJumpDialogue: function(hit) { win.handleQuickJumpDialogue(hit) }
                onCommandTriggered: function(cmdId) { win.handleGlobalCommand(cmdId) }
            }

            // Folia Storyboard Wall overlay for the new archive home (on-demand Loader, closed by window Escape Shortcut)
            Loader {
                id: homeStoryboardOverlayLoader
                anchors.fill: parent
                z: 60
                active: win.homeStoryboardActive
                visible: active
                sourceComponent: Item {
                    id: homeStoryboardOverlay
                    anchors.fill: parent

                    Rectangle { anchors.fill: parent; color: Theme.darkMode ? "#070707" : "#fafaf9" }

                    FoliaStoryboardWall {
                        id: homeFoliaWall
                        anchors.fill: parent
                        topInset: 54
                        wallActive: homeStoryboardOverlay.visible && (libItem ? libItem.routeActive : false)
                        filterMediaPath: ""
                        filterTitle: ""
                        onPlayFrameRequested: function(mp, ts, title) {
                            if (libItem) libItem.playMedia(mp, ts, false, title, 0)
                        }
                    }

                    // Dedicated frosted mini-header so back button & title never collide with wall index badges
                    Rectangle {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        height: 54
                        z: 25
                        color: Theme.darkMode ? "#e60b0d10" : "#f0f8f6f2"
                        border.width: 0
                        Rectangle {
                            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                            height: 1; color: Theme.borderSubtle
                        }
                        Row {
                            anchors.left: parent.left
                            anchors.leftMargin: 16
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 12
                            Rectangle {
                                width: 36; height: 36; radius: 18
                                anchors.verticalCenter: parent.verticalCenter
                                color: sbHomeBackMa.containsMouse ? Theme.uiAccentSoft : Theme.bgControl
                                border.width: 1; border.color: sbHomeBackMa.containsMouse ? Theme.uiAccent : Theme.borderSubtle
                                VectorIcon { anchors.centerIn: parent; name: "back"; size: 17; color: Theme.ink1 }
                                MouseArea {
                                    id: sbHomeBackMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onClicked: if (libItem) libItem.closePopovers()
                                }
                            }
                            Column {
                                anchors.verticalCenter: parent.verticalCenter
                                spacing: 1
                                Text {
                                    text: "分镜墙"
                                    color: Theme.ink1; font.family: Theme.fontSans; font.pixelSize: 14; font.weight: Font.DemiBold
                                }
                                Text {
                                    text: "横向滑动漫游 · 点击静帧聚焦 · Esc 返回放映厅"
                                    color: Theme.ink3; font.family: Theme.fontSans; font.pixelSize: 11
                                }
                            }
                        }
                    }

                    Component.onCompleted: {
                        homeFoliaWall.closeExpanded()
                        homeFoliaWall.pickRandomDrift(true)
                    }
                }
            }

            // Floating Compact Now-Playing Mini-Bar (keeps Hi-Res audio alive & lets you jump straight back to theater!)
            Rectangle {
                id: miniPlayerPill
                z: 32
                visible: Player.hasMedia && win.currentRoute !== "player"
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.rightMargin: 20
                anchors.bottomMargin: 20
                width: 272
                height: 48
                radius: 10
                color: "#eb101216"
                border.width: 1
                border.color: miniMa.containsMouse ? "#4cffffff" : "#26ffffff"
                scale: (miniMa.pressed && !Theme.reducedMotion) ? 0.985 : 1.0
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }

                MouseArea {
                    id: miniMa
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: win.currentRoute = "player"
                }

                // Bottom micro progress line
                Rectangle {
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    anchors.leftMargin: 10; anchors.rightMargin: 10; anchors.bottomMargin: 3
                    height: 2; radius: 1; color: "#28ffffff"
                    Rectangle {
                        height: parent.height; radius: 1; color: "#f3f2ef"
                        width: miniPlayerPill.visible
                               ? parent.width * (Player.duration > 0 ? Math.min(1.0, Math.max(0.0, Player.position / Player.duration)) : 0)
                               : 0
                    }
                }

                Row {
                    anchors.fill: parent
                    anchors.leftMargin: 10; anchors.rightMargin: 10; anchors.bottomMargin: 2
                    spacing: 10

                    Rectangle {
                        width: 28; height: 28; radius: 14
                        color: miniPlayMa.containsMouse ? "#ffffff" : "#e8e8ea"
                        anchors.verticalCenter: parent.verticalCenter
                        VectorIcon { anchors.centerIn: parent; name: Player.paused ? "play" : "pause"; size: 11; color: "#090a0c" }
                        MouseArea {
                            id: miniPlayMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: Player.togglePause()
                        }
                    }

                    Column {
                        width: parent.width - 74
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 1
                        Text {
                            width: parent.width
                            text: Player.mediaTitle || "正在播放"
                            color: "#f5f6f8"; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.Medium
                            elide: Text.ElideRight
                        }
                        Text {
                            width: parent.width
                            text: !miniPlayerPill.visible
                                  ? ""
                                  : ((Player.paused ? "暂停中 · " : (Player.isAudioOnly ? "后台无损播放 · " : "播放中 · "))
                                     + Theme.formatTime(Player.positionSeconds)
                                     + (Player.duration > 0 ? (" / " + Theme.formatTime(Player.duration)) : ""))
                            color: "#9aa2b1"; font.family: Theme.fontMono; font.pixelSize: 10
                            elide: Text.ElideRight
                        }
                    }

                    IconButton {
                        iconName: "close"; compact: true; buttonHeight: 24; onDarkSurface: true
                        tooltip: "停止播放"
                        anchors.verticalCenter: parent.verticalCenter
                        onClicked: Player.stop()
                    }
                }
            }
        }
    }

    ConfirmDialog { id: confirmDlg }
    Loader {
        id: forgeLoader
        anchors.fill: parent
        z: 86
        active: false
        sourceComponent: TicketForgeOverlay {
            onFlightStarted: {
                // Switch to RhineLab IMMEDIATELY underneath the fading backdrop so the forged ticket dives straight INTO the 3D array!
                win.currentRoute = "tickets"
                Qt.callLater(function() {
                    if (ticketsItem && forgeItem) {
                        let pos = ticketsItem.activeSlotScreenPos()
                        forgeItem.walletTargetX = pos.x
                        forgeItem.walletTargetY = pos.y
                    }
                })
            }
            onForgingCompleted: function() {
                Hub.refreshTickets()
                Hub.refreshScrapbook()
                if (ticketsItem) {
                    ticketsItem.receiveIncomingTicket()
                }
                Qt.callLater(function() { forgeLoader.active = false })
            }
            onDismissed: {
                Qt.callLater(function() { forgeLoader.active = false })
            }
        }
    }
    // P1-05: Cross-route floating Command & Search Overlay (Ctrl+K while playing NEVER switches route or pauses!)
    Loader {
        id: playerSearchOverlayLoader
        anchors.fill: parent
        z: 55
        active: win.playerSearchOpen || win.playerSearchOverlayMounted
        visible: active
        sourceComponent: BentoMotion {
            id: playerSearchOverlay
            anchors.fill: parent
            active: win.playerSearchOpen
            animateOnMount: true
            manageVisible: true
            enterOffsetY: -8

            onVisibleChanged: {
                if (!visible && !win.playerSearchOpen) {
                    Qt.callLater(function() {
                        if (!win.playerSearchOpen) win.playerSearchOverlayMounted = false
                    })
                }
            }

            function focusSearchInput() {
                playerSearchDropdown.instantOpen = true
                playerSearchInput.forceActiveFocus()
                playerSearchInput.selectAll()
            }

            function prepareClose() {
                playerSearchDebounce.stop()
                playerSearchInput.focus = false
            }

            Component.onCompleted: focusSearchInput()

            Timer {
                id: playerSearchDebounce
                interval: 280
                onTriggered: playerSearchDropdown.runServerSearch(playerSearchInput.text)
            }

            // Click outside to dismiss without touching playback state
            MouseArea {
                anchors.fill: parent
                enabled: win.playerSearchOpen
                onClicked: win.closePlayerSearchOverlay()
            }

            Column {
                anchors.top: parent.top
                anchors.topMargin: 56
                anchors.horizontalCenter: parent.horizontalCenter
                width: Math.min(parent.width - 48, 480)
                spacing: 8

                Rectangle {
                    width: parent.width
                    height: 44
                    radius: 14
                    color: "#f2101319"
                    border.width: 1
                    border.color: playerSearchInput.activeFocus ? Theme.uiAccent : "#38ffffff"

                    Row {
                        anchors.fill: parent
                        anchors.leftMargin: 14
                        anchors.rightMargin: 12
                        spacing: 10

                        VectorIcon { name: "search"; size: 15; color: "#c9d1de"; anchors.verticalCenter: parent.verticalCenter }

                        TextInput {
                            id: playerSearchInput
                            width: parent.width - 96
                            anchors.verticalCenter: parent.verticalCenter
                            color: "#f8fafc"
                            font.family: Theme.fontSans
                            font.pixelSize: 13
                            clip: true
                            Accessible.role: Accessible.EditableText
                            Accessible.name: "播放器全局搜索"
                            onTextChanged: {
                                playerSearchDropdown.resetSelection()
                                if (text.trim().length === 0) {
                                    playerSearchDebounce.stop()
                                    Hub.clearSearchResults()
                                    Hub.clearDialogueHits()
                                } else {
                                    playerSearchDebounce.restart()
                                }
                            }
                            onAccepted: {
                                playerSearchDebounce.stop()
                                if (playerSearchDropdown.activateSelected()) {
                                    win.closePlayerSearchOverlay()
                                    return
                                }
                                var q = text.trim()
                                if (q.length > 0) {
                                    topBarShell.recordSearchQuery(q)
                                    win.activeSearchQuery = q
                                    win.closePlayerSearchOverlay()
                                    win.currentRoute = "library"
                                } else {
                                    win.closePlayerSearchOverlay()
                                }
                            }
                            Keys.onDownPressed: function(ev) {
                                ev.accepted = true
                                playerSearchDropdown.moveSelection(1)
                            }
                            Keys.onUpPressed: function(ev) {
                                ev.accepted = true
                                playerSearchDropdown.moveSelection(-1)
                            }
                            Keys.onEscapePressed: function(ev) {
                                ev.accepted = true
                                win.closePlayerSearchOverlay()
                            }

                            Text {
                                visible: playerSearchInput.text.length === 0
                                text: "搜索影片、台词瞬移或命令…（播放不中断）"
                                color: "#94a3b8"
                                font.family: Theme.fontSans
                                font.pixelSize: 13
                                elide: Text.ElideRight
                                width: parent.width
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }

                        Rectangle {
                            height: 22; width: 42; radius: 5
                            color: "#22ffffff"; border.width: 1; border.color: "#28ffffff"
                            anchors.verticalCenter: parent.verticalCenter
                            Text { anchors.centerIn: parent; text: "ESC"; color: "#cbd5e1"; font.family: Theme.fontMono; font.pixelSize: 10 }
                        }
                    }
                }

                SearchDropdown {
                    id: playerSearchDropdown
                    open: win.playerSearchOpen
                    query: playerSearchInput.text
                    recentQueries: topBarShell.recentQueries
                    width: parent.width
                    height: Math.min(410, Math.max(220, win.height - 140))
                    onClosed: win.closePlayerSearchOverlay()
                    onPlayMedia: function(item) {
                        topBarShell.recordSearchQuery(playerSearchInput.text)
                        win.closePlayerSearchOverlay()
                        if (item && item.path) win.playMediaSmart(item.path, item.resumeSec || 0, false, item.title || "", item.sourceId || 0)
                    }
                    onPlayChannel: function(ch) {
                        topBarShell.recordSearchQuery(playerSearchInput.text)
                        win.closePlayerSearchOverlay()
                        topBarShell.quickPlayChannel(ch)
                    }
                    onJumpDialogue: function(hit) {
                        topBarShell.recordSearchQuery(playerSearchInput.text)
                        win.closePlayerSearchOverlay()
                        win.handleQuickJumpDialogue(hit)
                    }
                    onFilterPicked: function(f) {
                        win.closePlayerSearchOverlay()
                        win.activeLibFilter = f
                        win.currentRoute = "library"
                    }
                    onCommandTriggered: function(cmdId) {
                        win.closePlayerSearchOverlay()
                        win.handleGlobalCommand(cmdId)
                    }
                    onQueryPicked: function(q) {
                        playerSearchInput.text = q
                        playerSearchDropdown.runServerSearch(q)
                    }
                }
            }
        }
    }

    OpenUrlModal {
        id: openUrlModal
        onPlayUrl: function(url, title, isLive) {
            win.openAndPlay(url, 0, false, title, [], 0, isLive)
        }
    }
    ContextMenu { id: ctxMenu }
    DropGuide { active: globalDropArea.containsDrag }

    Rectangle {
        id: toastPill
        z: 92
        readonly property bool showing: win.toastText.length > 0
        property string cachedText: ""
        opacity: showing ? 1.0 : 0.0
        visible: opacity > 0.01
        enabled: showing
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 28
        anchors.horizontalCenter: parent.horizontalCenter
        width: Math.min(parent.width - 64, toastRow.implicitWidth + 28)
        height: 36
        radius: 10
        color: win.toastError ? "#ee991b1b" : "#eb101216"
        border.width: 1
        border.color: win.toastError ? "#f87171" : "#30ffffff"
        transform: Translate {
            y: toastPill.showing ? 0 : 8
            Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: toastPill.showing ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
        }
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: toastPill.showing ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }

        Connections {
            target: win
            function onToastTextChanged() {
                if (win.toastText.length > 0) toastPill.cachedText = win.toastText
            }
        }

        HoverHandler {
            onHoveredChanged: {
                if (!toastPill.showing) return
                if (hovered) toastTimer.stop()
                else toastTimer.restart()
            }
        }

        Row {
            id: toastRow
            anchors.centerIn: parent
            spacing: 10
            Text {
                id: toastLbl
                width: Math.min(implicitWidth, Math.max(120, win.width - 180))
                elide: Text.ElideRight
                text: toastPill.showing ? win.toastText : toastPill.cachedText
                color: "#ffffff"
                font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.Medium
                anchors.verticalCenter: parent.verticalCenter
            }
            Rectangle {
                visible: toastPill.showing && win.toastUndoAction !== null
                height: 22; width: undoLbl.implicitWidth + 14; radius: 6
                color: undoMa.containsMouse ? "#38ffffff" : "#22ffffff"
                border.width: 1; border.color: "#44ffffff"
                anchors.verticalCenter: parent.verticalCenter
                Text {
                    id: undoLbl
                    anchors.centerIn: parent
                    text: win.toastUndoLabel || "撤销"
                    color: "#f5f4f0"
                    font.family: Theme.fontSans; font.pixelSize: 11; font.weight: Font.DemiBold
                }
                MouseArea {
                    id: undoMa
                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        var cb = win.toastUndoAction
                        toastTimer.stop()
                        win.toastUndoAction = null
                        win.toastUndoLabel = ""
                        win.toastText = ""
                        if (cb) cb()
                    }
                }
            }
        }
    }

    // 8-Direction Frameless Window Resize Handles
    Item {
        id: resizeHandles
        anchors.fill: parent
        z: 95
        visible: !win.nativeWindowFrame && !win.isFullscreen && win.visibility !== Window.Maximized

        readonly property int edgeSize: 6
        readonly property int cornerSize: 12

        MouseArea { anchors.left: parent.left; anchors.top: parent.top; anchors.bottom: parent.bottom; anchors.topMargin: resizeHandles.cornerSize; anchors.bottomMargin: resizeHandles.cornerSize; width: resizeHandles.edgeSize; cursorShape: Qt.SizeHorCursor; onPressed: win.startSystemResize(Qt.LeftEdge) }
        MouseArea { anchors.right: parent.right; anchors.top: parent.top; anchors.bottom: parent.bottom; anchors.topMargin: resizeHandles.cornerSize; anchors.bottomMargin: resizeHandles.cornerSize; width: resizeHandles.edgeSize; cursorShape: Qt.SizeHorCursor; onPressed: win.startSystemResize(Qt.RightEdge) }
        MouseArea { anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right; anchors.leftMargin: resizeHandles.cornerSize; anchors.rightMargin: resizeHandles.cornerSize; height: resizeHandles.edgeSize; cursorShape: Qt.SizeVerCursor; onPressed: win.startSystemResize(Qt.TopEdge) }
        MouseArea { anchors.bottom: parent.bottom; anchors.left: parent.left; anchors.right: parent.right; anchors.leftMargin: resizeHandles.cornerSize; anchors.rightMargin: resizeHandles.cornerSize; height: resizeHandles.edgeSize; cursorShape: Qt.SizeVerCursor; onPressed: win.startSystemResize(Qt.BottomEdge) }

        MouseArea { anchors.left: parent.left; anchors.top: parent.top; width: resizeHandles.cornerSize; height: resizeHandles.cornerSize; cursorShape: Qt.SizeFDiagCursor; onPressed: win.startSystemResize(Qt.LeftEdge | Qt.TopEdge) }
        MouseArea { anchors.right: parent.right; anchors.top: parent.top; width: resizeHandles.cornerSize; height: resizeHandles.cornerSize; cursorShape: Qt.SizeBDiagCursor; onPressed: win.startSystemResize(Qt.RightEdge | Qt.TopEdge) }
        MouseArea { anchors.left: parent.left; anchors.bottom: parent.bottom; width: resizeHandles.cornerSize; height: resizeHandles.cornerSize; cursorShape: Qt.SizeBDiagCursor; onPressed: win.startSystemResize(Qt.LeftEdge | Qt.BottomEdge) }
        MouseArea { anchors.right: parent.right; anchors.bottom: parent.bottom; width: resizeHandles.cornerSize; height: resizeHandles.cornerSize; cursorShape: Qt.SizeFDiagCursor; onPressed: win.startSystemResize(Qt.RightEdge | Qt.BottomEdge) }
    }

    Rectangle {
        z: 100
        anchors.fill: parent
        visible: !win.nativeWindowFrame && !win.isFullscreen
        radius: win.windowCornerRadius
        color: "transparent"
        border.width: 1
        border.color: Theme.borderSubtle
    }
}
