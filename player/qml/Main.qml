import QtQuick
import QtQuick.Window
import QtQuick.Dialogs
import "theme"
import "components"
import "player"
import "views"

Window {
    id: win
    width: 1280
    height: 780
    minimumWidth: 960
    minimumHeight: 600
    visible: true
    color: Theme.bgWindow
    flags: Qt.Window | Qt.FramelessWindowHint | (alwaysOnTop ? Qt.WindowStaysOnTopHint : 0)
    title: player.hasMedia ? (player.mediaTitle + " — LumaCinema") : "LumaCinema"

    property string currentRoute: player.hasMedia ? "player" : "library"
    property string activeFolderFilter: ""
    property string activeLibFilter: "all"
    property string activeSearchQuery: ""
    property string lastLoadedMediaPath: ""
    property bool pendingDirectHdr: false
    property bool alwaysOnTop: false
    property bool isFullscreen: win.visibility === Window.FullScreen

    // Preserve LibraryView state across lazy route switches (scroll position & active Hero index)
    property real savedLibraryScrollY: 0
    property int savedHeroIndex: 0
    property real libraryScrollY: 0

    property string activeSettingsSection: "appearance"
    property string toastText: ""
    property bool toastError: false

    function syncRouteData(route) {
        if (!hub.connected) return
        if (route === "library") {
            hub.refreshLibrary(activeSearchQuery, activeLibFilter, activeFolderFilter)
            hub.refreshFolders()
            hub.refreshHistory()
            hub.refreshTickets()
        } else if (route === "favorites") {
            hub.refreshFavorites()
        } else if (route === "tickets") {
            hub.refreshTickets()
        } else if (route === "history") {
            hub.refreshHistory()
        } else if (route === "servers") {
            hub.refreshSources()
        } else if (route === "iptv") {
            hub.refreshIptv("", "")
        } else if (route === "settings") {
            hub.refreshMcpInfo()
        }
    }

    // Pause background video when leaving "player" — NEVER pause background Hi-Res audio playback!
    onCurrentRouteChanged: {
        if (currentRoute !== "player" && player.hasMedia && !player.paused && !player.directHdrActive && !player.isAudioOnly) {
            player.setPaused(true)
        }
        syncRouteData(currentRoute)
    }

    readonly property bool isEditingText: {
        var f = win.activeFocusItem
        if (!f) return false
        return f.hasOwnProperty("cursorPosition") || f.hasOwnProperty("selectionStart")
    }

    readonly property bool playerShortcutsReady: win.currentRoute === "player"
                                              && !win.isEditingText
                                              && !confirmDlg.open
                                              && !ticketModal.open
                                              && !openUrlModal.open

    function showToast(msg, isErr) {
        toastText = msg
        toastError = !!isErr
        toastTimer.restart()
    }

    function toggleFullscreenMode() {
        if (win.visibility === Window.FullScreen) win.showNormal()
        else win.showFullScreen()
    }

    function openAndPlay(path, resumeSec, directHdr, displayTitle, httpHeaders, sourceId, liveStream) {
        currentRoute = "player"
        if (directHdr) {
            player.loadMediaDirectHdr(path, resumeSec || 0, displayTitle || "", httpHeaders || [], sourceId || 0, !!liveStream)
        } else {
            player.loadMedia(path, resumeSec || 0, displayTitle || "", httpHeaders || [], sourceId || 0, !!liveStream)
        }
    }

    function playMediaSmart(path, resumeSec, directHdr, displayTitle, sourceId) {
        if (!path || path.length === 0) return
        if (path.indexOf("http://") === 0 || path.indexOf("https://") === 0) {
            pendingDirectHdr = !!directHdr
            hub.resolveAndPlay(path, resumeSec || 0, displayTitle || "", sourceId || 0)
        } else {
            openAndPlay(path, resumeSec || 0, !!directHdr, displayTitle || "", [], sourceId || 0, false)
        }
    }

    function isSubtitleFile(urlOrPath) {
        var lower = (urlOrPath || "").toLowerCase()
        return /\.(srt|ass|ssa|vtt|sup|sub|idx)(\?.*)?$/.test(lower)
    }

    // Restores persisted settings once on Hub startup or after reset (zero OSD spam)
    function applyPersistedSettings() {
        player.beginSettingsRestore()

        var tp = hub.getSetting("themePreference", "")
        if (tp.length > 0) {
            Theme.applyThemePreference(tp, desktop.systemDark)
        } else {
            var dm = hub.getSetting("darkMode", "")
            if (dm === "0") Theme.applyThemePreference("light", desktop.systemDark)
            else if (dm === "1") Theme.applyThemePreference("dark", desktop.systemDark)
            else Theme.applyThemePreference("dark", desktop.systemDark)
        }

        Theme.accentName = hub.getSetting("accentName", "graphite") || "graphite"
        Theme.customAccentHex = hub.getSetting("customAccentHex", "#3b82f6") || "#3b82f6"
        Theme.homeStyle = hub.getSetting("homeStyle", "library") || "library"

        var hudMs = parseInt(hub.getSetting("hudHideDelayMs", "3000"))
        Theme.hudHideDelayMs = isNaN(hudMs) ? 3000 : hudMs

        var bd = hub.getSetting("blurDisabled", "0")
        Theme.blurDisabled = (bd === "1")
        player.setIslandGlassEnabled(!Theme.blurDisabled)

        var rm = hub.getSetting("reducedMotion", "0")
        Theme.reducedMotion = (rm === "1")

        player.setToneMode(hub.getSetting("toneMode", "standard") || "standard")
        player.setToneMapping(hub.getSetting("toneMapping", "spline") || "spline")
        player.setGamutMode(hub.getSetting("gamutMode", "perceptual") || "perceptual")
        player.setShaderPreset(hub.getSetting("shaderPreset", "none") || "none")
        player.setInterpolationMode(hub.getSetting("interpolationMode", "off") || "off")

        var enh = hub.getSetting("enhanceEnabled", "0")
        player.setEnhanceEnabled(enh === "1")
        var enhStr = parseFloat(hub.getSetting("enhanceStrength", "0.50"))
        player.setEnhanceStrength(isNaN(enhStr) ? 0.50 : enhStr)

        var sdr = hub.getSetting("sdrToHdrEnabled", "0")
        player.setSdrToHdrEnabled(sdr === "1")
        var sdrPeak = parseInt(hub.getSetting("sdrToHdrPeak", "500"))
        player.setSdrToHdrPeak(isNaN(sdrPeak) ? 500 : sdrPeak)

        var sat = parseInt(hub.getSetting("hdrSaturation", "0"))
        player.setHdrSaturation(isNaN(sat) ? 0 : sat)

        var step = parseInt(hub.getSetting("seekStepSec", "10"))
        player.setSeekStepSec((!isNaN(step) && step >= 2) ? step : 10)

        player.setEndAction(hub.getSetting("endAction", "pause") || "pause")
        player.setScreenshotMode(hub.getSetting("screenshotMode", "save") || "save")

        player.setHdrSubtitleDim(hub.getSetting("hdrSubtitleDim", "1") !== "0")
        player.setSubAssPreserve(hub.getSetting("subAssPreserve", "1") !== "0")

        var sc = parseFloat(hub.getSetting("subScale", "1.0"))
        player.setSubScale((!isNaN(sc) && sc >= 0.4) ? sc : 1.0)
        var spPos = parseInt(hub.getSetting("subPos", "96"))
        player.setSubPos((!isNaN(spPos) && spPos >= 10) ? spPos : 96)
        player.setSubFont(hub.getSetting("subFont", "Noto Sans CJK SC") || "Noto Sans CJK SC")
        player.setSubColor(hub.getSetting("subColor", "#FFFFFF") || "#FFFFFF")
        var sBorder = parseFloat(hub.getSetting("subBorderSize", "2.5"))
        player.setSubBorderSize(isNaN(sBorder) ? 2.5 : sBorder)
        var sBg = parseFloat(hub.getSetting("subBgOpacity", "0.0"))
        player.setSubBgOpacity(isNaN(sBg) ? 0.0 : sBg)
        player.setSecondarySubPos(hub.getSetting("secondarySubPos", "top") || "top")

        player.setHwdecEnabled(hub.getSetting("hwdecEnabled", "1") !== "0")
        player.setAutoPlayNext(hub.getSetting("autoPlayNext", "1") !== "0")
        player.setReplayGainMode(hub.getSetting("replayGainMode", "no") || "no")

        var savedShaders = hub.getSetting("activeCustomShaders", "")
        if (savedShaders.length > 0) {
            player.setActiveCustomShaders(savedShaders.split(",").filter(function(s) { return s.length > 0 }))
        } else {
            player.setActiveCustomShaders([])
        }

        player.selectAudioDevice(hub.getSetting("audioDevice", "auto") || "auto")

        pipewire.spatialProfile = hub.getSetting("spatialProfile", "stereo") || "stereo"
        pipewire.passthroughEnabled = (hub.getSetting("passthrough", "0") === "1")
        pipewire.nightModeEnabled = (hub.getSetting("nightMode", "0") === "1")
        var db = parseFloat(hub.getSetting("dialogueBoostDb", "0.0"))
        pipewire.dialogueBoostDb = isNaN(db) ? 0.0 : db

        player.endSettingsRestore()
    }

    Timer {
        id: toastTimer
        interval: 3200
        onTriggered: win.toastText = ""
    }

    Connections {
        target: desktop
        function onSystemDarkChanged() {
            if (Theme.themePreference === "system") {
                Theme.darkMode = desktop.systemDark
            }
        }
        function onActionMessage(msg, isError) { win.showToast(msg, isError) }
    }

    Connections {
        target: hub
        function onSettingsLoaded() { win.applyPersistedSettings() }
        function onToastMessage(msg, isError) { win.showToast(msg, isError) }
        function onResolvedStreamReady(path, resumeSec, title, httpHeaders, sourceId) {
            var direct = win.pendingDirectHdr
            win.pendingDirectHdr = false
            win.openAndPlay(path, resumeSec, direct, title, httpHeaders, sourceId, false)
        }
    }

    Connections {
        target: player
        function onMediaStateChanged() {
            if (!player.hasMedia) {
                win.lastLoadedMediaPath = ""
                return
            }
            if (player.currentPath !== win.lastLoadedMediaPath) {
                win.lastLoadedMediaPath = player.currentPath
                win.currentRoute = "player"
            }
        }
        function onClosePlayerRequested() {
            player.stop()
            win.currentRoute = "library"
        }
        function onQueueRemoteItemRequested(path, title, sourceId) {
            win.playMediaSmart(path, 0, false, title, sourceId)
        }
    }

    Connections {
        target: verifyServer
        function onUiRouteRequested(route) {
            if (route === "theme:light") { Theme.applyThemePreference("light", desktop.systemDark); return }
            if (route === "theme:dark") { Theme.applyThemePreference("dark", desktop.systemDark); return }
            if (route === "theme:system") { Theme.applyThemePreference("system", desktop.systemDark); return }
            if (route.length > 0) {
                if (win.currentRoute === route) win.syncRouteData(route)
                else win.currentRoute = route
            }
        }
        function onUiThemeRequested(mode) {
            Theme.applyThemePreference(mode, desktop.systemDark)
        }
        function onUiOverlayRequested(overlay, visible) {
            if (overlay === "chrome") playerView.chromeVisible = visible
            else playerView.setOverlay(overlay, visible)
        }
    }

    // Window-level Cinema Keyboard Shortcuts
    Shortcut {
        sequence: "Ctrl+K"
        enabled: !confirmDlg.open && !ticketModal.open
        onActivated: {
            if (win.currentRoute === "player") win.currentRoute = "library"
            topBarShell.focusSearchInput()
        }
    }
    Shortcut {
        sequence: "Ctrl+O"
        enabled: !confirmDlg.open && !ticketModal.open && !openUrlModal.open
        onActivated: fileDialog.open()
    }
    Shortcut {
        sequence: "Ctrl+U"
        enabled: !confirmDlg.open && !ticketModal.open && !openUrlModal.open
        onActivated: openUrlModal.showModal()
    }
    Shortcut { sequence: "Shift+I";     enabled: win.playerShortcutsReady; onActivated: playerView.showStatsOverlay = !playerView.showStatsOverlay }
    Shortcut { sequence: "PgUp";        enabled: win.playerShortcutsReady; onActivated: { if (player.isLiveStream) player.playPrevInQueue(); else player.prevChapter() } }
    Shortcut { sequence: "PgDown";      enabled: win.playerShortcutsReady; onActivated: { if (player.isLiveStream) player.playNextInQueue(); else player.nextChapter() } }
    Shortcut { sequence: "Space";       enabled: win.playerShortcutsReady; onActivated: { player.togglePause(); playerView.pokeChrome() } }
    Shortcut { sequence: "K";           enabled: win.playerShortcutsReady; onActivated: { player.togglePause(); playerView.pokeChrome() } }
    Shortcut { sequence: "J";           enabled: win.playerShortcutsReady; onActivated: { player.seekRelative(-player.seekStepSec); playerView.pokeChrome() } }
    Shortcut { sequence: "L";           enabled: win.playerShortcutsReady; onActivated: { player.seekRelative(player.seekStepSec); playerView.pokeChrome() } }
    Shortcut { sequence: "Left";        enabled: win.playerShortcutsReady; onActivated: { player.seekRelative(-player.seekStepSec); playerView.pokeChrome() } }
    Shortcut { sequence: "Right";       enabled: win.playerShortcutsReady; onActivated: { player.seekRelative(player.seekStepSec); playerView.pokeChrome() } }
    Shortcut { sequence: "Shift+Left";  enabled: win.playerShortcutsReady; onActivated: { player.seekRelative(-player.seekStepSec * 3); playerView.pokeChrome() } }
    Shortcut { sequence: "Shift+Right"; enabled: win.playerShortcutsReady; onActivated: { player.seekRelative(player.seekStepSec * 3); playerView.pokeChrome() } }
    Shortcut { sequence: "Home";        enabled: win.playerShortcutsReady; onActivated: { player.seekAbsolute(0); player.clearResumeHint(); playerView.pokeChrome() } }
    Shortcut { sequence: "End";         enabled: win.playerShortcutsReady; onActivated: { if (player.duration > 10) player.seekAbsolute(player.duration - 5); playerView.pokeChrome() } }
    Shortcut { sequence: "Up";          enabled: win.playerShortcutsReady; onActivated: { player.setVolume(player.volume + 5); playerView.pokeChrome() } }
    Shortcut { sequence: "Down";        enabled: win.playerShortcutsReady; onActivated: { player.setVolume(player.volume - 5); playerView.pokeChrome() } }
    Shortcut { sequence: "[";           enabled: win.playerShortcutsReady; onActivated: { player.setSpeed(Math.round((player.speed - 0.1) * 10) / 10); playerView.pokeChrome() } }
    Shortcut { sequence: "]";           enabled: win.playerShortcutsReady; onActivated: { player.setSpeed(Math.round((player.speed + 0.1) * 10) / 10); playerView.pokeChrome() } }
    Shortcut { sequence: "Backspace";   enabled: win.playerShortcutsReady; onActivated: { player.setSpeed(1.0); playerView.pokeChrome() } }
    Shortcut { sequence: "F";           enabled: win.playerShortcutsReady; onActivated: win.toggleFullscreenMode() }
    Shortcut { sequence: "M";           enabled: win.playerShortcutsReady; onActivated: { player.setMuted(!player.muted); playerView.pokeChrome() } }
    Shortcut { sequence: "I";           enabled: win.playerShortcutsReady; onActivated: playerView.toggleDrawer("info") }
    Shortcut { sequence: "H";           enabled: win.playerShortcutsReady; onActivated: playerView.toggleDrawer("hdr") }
    Shortcut { sequence: "P";           enabled: win.playerShortcutsReady; onActivated: playerView.toggleDrawer("queue") }
    Shortcut { sequence: "B";           enabled: win.playerShortcutsReady; onActivated: { player.setAbSplitEnabled(!player.abSplitEnabled); playerView.pokeChrome() } }
    Shortcut { sequence: "Shift+L";     enabled: win.playerShortcutsReady; onActivated: { player.cycleAbLoop(); playerView.pokeChrome() } }
    Shortcut { sequence: "Alt+L";       enabled: win.playerShortcutsReady; onActivated: { player.clearAbLoop(); playerView.pokeChrome() } }
    Shortcut { sequence: "Alt+T";       enabled: win.playerShortcutsReady; onActivated: { win.alwaysOnTop = !win.alwaysOnTop; player.showOsd(win.alwaysOnTop ? "窗口已置顶 (Alt+T)" : "已取消窗口置顶") } }
    Shortcut { sequence: "G";           enabled: win.playerShortcutsReady; onActivated: { player.setHdrAnalysisMode((player.hdrAnalysisMode + 1) % 4); playerView.pokeChrome() } }
    Shortcut { sequence: "S";           enabled: win.playerShortcutsReady; onActivated: player.takeScreenshot("") }
    Shortcut { sequence: ".";           enabled: win.playerShortcutsReady; onActivated: { player.frameStep(); playerView.pokeChrome() } }
    Shortcut { sequence: ",";           enabled: win.playerShortcutsReady; onActivated: { player.frameBackStep(); playerView.pokeChrome() } }
    // 0..9 jump to 0%..90% of video; Alt+0..3 select HDR optical scope modes directly
    Shortcut { sequence: "0"; enabled: win.playerShortcutsReady; onActivated: player.seekFraction(0.0) }
    Shortcut { sequence: "1"; enabled: win.playerShortcutsReady; onActivated: player.seekFraction(0.1) }
    Shortcut { sequence: "2"; enabled: win.playerShortcutsReady; onActivated: player.seekFraction(0.2) }
    Shortcut { sequence: "3"; enabled: win.playerShortcutsReady; onActivated: player.seekFraction(0.3) }
    Shortcut { sequence: "4"; enabled: win.playerShortcutsReady; onActivated: player.seekFraction(0.4) }
    Shortcut { sequence: "5"; enabled: win.playerShortcutsReady; onActivated: player.seekFraction(0.5) }
    Shortcut { sequence: "6"; enabled: win.playerShortcutsReady; onActivated: player.seekFraction(0.6) }
    Shortcut { sequence: "7"; enabled: win.playerShortcutsReady; onActivated: player.seekFraction(0.7) }
    Shortcut { sequence: "8"; enabled: win.playerShortcutsReady; onActivated: player.seekFraction(0.8) }
    Shortcut { sequence: "9"; enabled: win.playerShortcutsReady; onActivated: player.seekFraction(0.9) }
    Shortcut { sequence: "Alt+0"; enabled: win.playerShortcutsReady; onActivated: player.setHdrAnalysisMode(0) }
    Shortcut { sequence: "Alt+1"; enabled: win.playerShortcutsReady; onActivated: player.setHdrAnalysisMode(1) }
    Shortcut { sequence: "Alt+2"; enabled: win.playerShortcutsReady; onActivated: player.setHdrAnalysisMode(2) }
    Shortcut { sequence: "Alt+3"; enabled: win.playerShortcutsReady; onActivated: player.setHdrAnalysisMode(3) }
    Shortcut {
        sequence: "Escape"
        onActivated: {
            if (confirmDlg.open) { confirmDlg.open = false; return }
            if (ticketModal.open) { ticketModal.open = false; return }
            if (openUrlModal.open) { openUrlModal.open = false; return }
            if (ctxMenu.open) { ctxMenu.dismiss(); return }
            if (libLoader.item && libLoader.item.showcaseOpen) { libLoader.item.closeShowcase(); return }
            if (libLoader.item && libLoader.item.detailOpen) { libLoader.item.closeDetail(); return }
            if (favLoader.item && favLoader.item.detailOpen) { favLoader.item.closeDetail(); return }
            if (ticketsLoader.item && ticketsLoader.item.showcaseOpen) { ticketsLoader.item.closeShowcase(); return }
            if (win.currentRoute === "player") {
                if (playerView.activeDrawer !== "" || playerView.contextMenuOpen || playerView.showStatsOverlay) {
                    playerView.closeAllOverlays()
                } else if (win.visibility === Window.FullScreen) {
                    win.showNormal()
                }
            }
        }
    }

    FileDialog {
        id: fileDialog
        title: "选择视频、音频或蓝光 ISO 文件"
        nameFilters: ["Media Files (*.mkv *.mp4 *.m4v *.mov *.ts *.m2ts *.webm *.avi *.iso *.flac *.wav *.mp3 *.opus *.aac *.m4a)", "All Files (*)"]
        onAccepted: win.openAndPlay(selectedFile.toString(), 0, false, "", [], 0, false)
    }

    DropArea {
        id: globalDropArea
        anchors.fill: parent
        onDropped: function(drop) {
            if (!drop.hasUrls || drop.urls.length === 0) return
            var first = drop.urls[0].toString()
            if (win.isSubtitleFile(first) && player.hasMedia) {
                player.addExternalSubtitle(first)
                win.showToast("已加载外挂字幕", false)
            } else {
                win.openAndPlay(first, 0, false, "", [], 0, false)
            }
        }
    }

    Item {
        id: rootScope
        anchors.fill: parent

        // LAYER 0: PlayerView (MpvVideoItem lazily mounted once engineActive is true)
        PlayerView {
            id: playerView
            anchors.fill: parent
            z: win.currentRoute === "player" ? 20 : 0
            fullscreen: win.isFullscreen
            alwaysOnTop: win.alwaysOnTop
            targetWindow: win
            enabled: win.currentRoute === "player"
            onBackToLibrary: win.currentRoute = "library"
            onToggleFullscreen: win.toggleFullscreenMode()
            onToggleAlwaysOnTop: {
                win.alwaysOnTop = !win.alwaysOnTop
                player.showOsd(win.alwaysOnTop ? "窗口已置顶 (Alt+T)" : "已取消窗口置顶")
            }
            onOpenFileRequested: fileDialog.open()
            onOpenTicketModal: function(path, title, specs, sourceId, ts) { ticketModal.openFor(path, title, specs, sourceId, ts) }
        }

        // LAYER 1: Full-Bleed Cinema Atelier Shell (No SaaS Sidebar, No Nested Rounded Canvas!)
        Rectangle {
            id: shellView
            anchors.fill: parent
            z: 10
            visible: win.currentRoute !== "player"
            color: Theme.bgCanvas
            clip: true

            // On-demand lazy route Loaders — only the active route is instantiated
            Loader {
                id: libLoader
                anchors.fill: parent
                active: win.currentRoute === "library"
                sourceComponent: LibraryView {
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
                        var paths = [], titles = [], sids = []
                        for (var i = 0; i < items.length; ++i) {
                            if (items[i] && items[i].path) {
                                paths.push(items[i].path)
                                titles.push(items[i].title || "")
                                sids.push(items[i].sourceId || 0)
                            }
                        }
                        if (paths.length > 0) {
                            var idx = Math.max(0, Math.min(startIdx, paths.length - 1))
                            player.setQueue(paths, titles, idx, sids, [])
                            var chosen = items[idx]
                            win.playMediaSmart(chosen.path, chosen.resumeSec || 0, false, chosen.title || "", chosen.sourceId || 0)
                        }
                    }
                    onScanRequested: function(folderPath) { hub.scanFolder(folderPath) }
                    onOpenFileRequested: fileDialog.open()
                    onOpenUrlRequested: openUrlModal.showModal()
                    onOpenHistoryRequested: win.currentRoute = "history"
                    onOpenFavoritesRequested: win.currentRoute = "favorites"
                    onOpenServersRequested: win.currentRoute = "servers"
                    onOpenTicketsRequested: win.currentRoute = "tickets"
                    onFolderFilterSelected: function(f) { win.activeFolderFilter = f }
                    onClearFolderFilterRequested: win.activeFolderFilter = ""
                    onRemoveFolderBookmarkRequested: function(folderPath, folderName) {
                        confirmDlg.ask(
                            "移除目录收藏",
                            "确定移除目录「" + folderName + "」？该目录下的入库影片记录也会一并从片库中清理（不会删除磁盘原文件）。",
                            "移除目录",
                            function() {
                                if (win.activeFolderFilter === folderPath) win.activeFolderFilter = ""
                                hub.removeFolderBookmark(folderPath, true)
                            }
                        )
                    }
                    onFilterChanged: function(f) { win.activeLibFilter = f }
                    onConfirmDeleteMedia: function(path, title) {
                        confirmDlg.ask("移出片库", "确定将「" + title + "」从片库中移除？（不会删除磁盘原文件）", "移出", function() {
                            hub.deleteMediaItem(path)
                        })
                    }
                    onPosterContextMenuRequested: function(gx, gy, item) {
                        if (!item || !item.path) return
                        ctxMenu.popup(gx, gy, [
                            { icon: "play",     label: "立即播放", callback: function() { win.playMediaSmart(item.path, item.resumeSec || 0, false, item.title || "", item.sourceId || 0) } },
                            { icon: "sparkles", label: desktop.isWayland ? "Wayland HDR 直出" : "Vulkan 独立直出", callback: function() { win.playMediaSmart(item.path, item.resumeSec || 0, true, item.title || "", item.sourceId || 0) } },
                            { separator: true },
                            { icon: "heart",    label: item.isFavorite ? "取消收藏" : "加入收藏", callback: function() { hub.toggleFavorite(item.path, item.sourceId || 0) } },
                            { icon: "check",    label: item.isWatched ? "标为未看" : "标为已看", callback: function() { hub.toggleWatched(item.path) } },
                            { icon: "external", label: "在文件管理器中显示", callback: function() { desktop.revealInFileManager(item.path) } },
                            { icon: "copy",     label: "复制文件路径", callback: function() { desktop.copyText(item.path); win.showToast("路径已复制到剪贴板", false) } },
                            { separator: true },
                            { icon: "trash",    label: "移出片库", danger: true, callback: function() {
                                confirmDlg.ask("移出片库", "确定将「" + (item.title || "未命名") + "」从片库中移除？", "移出", function() { hub.deleteMediaItem(item.path) })
                            } }
                        ])
                    }
                }
            }

            Loader {
                anchors.fill: parent
                active: win.currentRoute === "servers"
                sourceComponent: ServersView {
                    onPlayMedia: function(path, resumeSec, directHdr, title, httpHeaders, sourceId) {
                        win.openAndPlay(path, resumeSec, directHdr, title, httpHeaders, sourceId, false)
                    }
                    onConfirmDeleteSource: function(id, name) {
                        confirmDlg.ask("删除媒体服务器", "确定删除服务器「" + name + "」及其保存的认证凭据？", "删除", function() {
                            hub.deleteRemoteSource(id)
                        })
                    }
                }
            }

            Loader {
                anchors.fill: parent
                active: win.currentRoute === "history"
                sourceComponent: HistoryView {
                    onPlayMedia: function(path, resumeSec, directHdr, title, sourceId) {
                        win.playMediaSmart(path, resumeSec, directHdr, title, sourceId)
                    }
                    onConfirmClearHistory: confirmDlg.ask("清空播放记录", "确定清空所有历史观看进度？此操作不可撤销。", "全部清空", function() {
                        hub.clearHistory()
                    })
                }
            }

            Loader {
                id: favLoader
                anchors.fill: parent
                active: win.currentRoute === "favorites"
                sourceComponent: FavoritesView {
                    onPlayMedia: function(path, resumeSec, directHdr, title, sourceId) {
                        win.playMediaSmart(path, resumeSec, directHdr, title, sourceId)
                    }
                    onConfirmDeleteMedia: function(path, title) {
                        confirmDlg.ask("移出片库", "确定将「" + title + "」从片库中移除？（不会删除磁盘原文件）", "移出", function() {
                            hub.deleteMediaItem(path)
                        })
                    }
                }
            }

            Loader {
                id: ticketsLoader
                anchors.fill: parent
                active: win.currentRoute === "tickets"
                sourceComponent: TicketWalletView {
                    onOpenNewTicketModal: ticketModal.openFor("", "", "", 0, -1.0)
                    onConfirmDeleteTicket: function(id, title) {
                        confirmDlg.ask("删除观影票根", "确定删除纪念票根「" + title + "」？", "删除", function() {
                            hub.deleteTicket(id)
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
                active: win.currentRoute === "iptv"
                sourceComponent: IptvView {
                    onPlayChannel: function(url, name) {
                        var chPaths = [], chTitles = [], startIdx = 0
                        for (var i = 0; i < hub.iptvChannels.length; ++i) {
                            var ch = hub.iptvChannels[i]
                            chPaths.push(ch.url)
                            chTitles.push(ch.name)
                            if (ch.url === url) startIdx = i
                        }
                        if (chPaths.length > 0) player.setQueue(chPaths, chTitles, startIdx, [], [])
                        win.openAndPlay(url, 0, false, name, [], 0, true)
                    }
                    onConfirmClearIptv: confirmDlg.ask("清空直播频道", "确定清空全部已导入的 IPTV 频道？", "全部清空", function() {
                        hub.clearIptv()
                    })
                }
            }

            Loader {
                anchors.fill: parent
                active: win.currentRoute === "settings"
                sourceComponent: SettingsView {
                    activeSection: win.activeSettingsSection
                    onConfirmResetSettings: confirmDlg.ask(
                        "恢复默认设置",
                        "确定将所有外观、HDR 观感、快捷键和播放设置恢复默认值？（片库、收藏、服务器和票根不受影响）",
                        "恢复默认",
                        function() { hub.resetSettings() }
                    )
                }
            }

            // Floating Cinema Atelier Top Navigation Bar
            ProgressiveTopBar {
                id: topBarShell
                z: 30
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                currentRoute: win.currentRoute
                activeFilter: win.activeLibFilter
                overDarkHero: win.currentRoute === "library" && Theme.homeStyle !== "welcome" && win.libraryScrollY < 260
                targetWindow: win
                onRouteSelected: function(r) {
                    if (win.currentRoute === r) win.syncRouteData(r)
                    else win.currentRoute = r
                }
                onSearchSubmitted: function(q) {
                    if (win.currentRoute === "iptv" && iptvLoader.item) {
                        iptvLoader.item.applyExternalSearch(q)
                    } else {
                        win.activeSearchQuery = q
                        hub.refreshLibrary(q, win.activeLibFilter, win.activeFolderFilter)
                        if (q.length > 0 && win.currentRoute !== "library") win.currentRoute = "library"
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
                    for (var i = 0; i < hub.iptvChannels.length; ++i) {
                        var c = hub.iptvChannels[i]
                        chPaths.push(c.url)
                        chTitles.push(c.name)
                        if (c.url === ch.url) startIdx = i
                    }
                    if (chPaths.length > 0) player.setQueue(chPaths, chTitles, startIdx, [], [])
                    win.openAndPlay(ch.url, 0, false, ch.name || "", [], 0, true)
                }
                onCommandTriggered: function(cmdId) {
                    if (cmdId === "open_file") fileDialog.open()
                    else if (cmdId === "open_url") openUrlModal.showModal()
                    else if (cmdId === "theme_dark") { Theme.applyThemePreference("dark", desktop.systemDark); hub.setSetting("themePreference", "dark"); hub.setSetting("darkMode", "1") }
                    else if (cmdId === "theme_light") { Theme.applyThemePreference("light", desktop.systemDark); hub.setSetting("themePreference", "light"); hub.setSetting("darkMode", "0") }
                    else if (cmdId === "route_settings_shortcuts") { win.activeSettingsSection = "shortcuts"; win.currentRoute = "settings" }
                    else if (cmdId === "route_settings_hw") { win.activeSettingsSection = "library"; win.currentRoute = "settings" }
                    else if (cmdId === "route_settings_ai") { win.activeSettingsSection = "ai"; win.currentRoute = "settings" }
                }
            }

            // Floating Compact Now-Playing Mini-Bar (keeps Hi-Res audio alive & lets you jump straight back to theater!)
            Rectangle {
                id: miniPlayerPill
                z: 32
                visible: player.hasMedia && win.currentRoute !== "player"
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
                        width: parent.width * (player.duration > 0 ? Math.min(1.0, Math.max(0.0, player.position / player.duration)) : 0)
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
                        VectorIcon { anchors.centerIn: parent; name: player.paused ? "play" : "pause"; size: 11; color: "#090a0c" }
                        MouseArea {
                            id: miniPlayMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: player.togglePause()
                        }
                    }

                    Column {
                        width: parent.width - 74
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 1
                        Text {
                            width: parent.width
                            text: player.mediaTitle || "正在播放"
                            color: "#f5f6f8"; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.Medium
                            elide: Text.ElideRight
                        }
                        Text {
                            width: parent.width
                            text: (player.isAudioOnly ? "后台无损播放 · " : "暂停中 · ") + Theme.formatTime(player.position) + (player.duration > 0 ? (" / " + Theme.formatTime(player.duration)) : "")
                            color: "#9aa2b1"; font.family: Theme.fontMono; font.pixelSize: 10
                            elide: Text.ElideRight
                        }
                    }

                    IconButton {
                        iconName: "close"; compact: true; buttonHeight: 24; onDarkSurface: true
                        tooltip: "停止播放"
                        anchors.verticalCenter: parent.verticalCenter
                        onClicked: player.stop()
                    }
                }
            }
        }
    }

    ConfirmDialog { id: confirmDlg }
    TicketModal { id: ticketModal }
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
        width: Math.min(parent.width - 64, toastLbl.implicitWidth + 32)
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

        Text {
            id: toastLbl
            anchors.centerIn: parent
            width: Math.min(implicitWidth, parent.width - 24)
            elide: Text.ElideRight
            text: toastPill.showing ? win.toastText : toastPill.cachedText
            color: "#ffffff"
            font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.Medium
        }
    }

    // 8-Direction Frameless Window Resize Handles
    Item {
        id: resizeHandles
        anchors.fill: parent
        z: 95
        visible: !win.isFullscreen && win.visibility !== Window.Maximized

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
        visible: !win.isFullscreen
        color: "transparent"
        border.width: 1
        border.color: Theme.borderSubtle
    }
}
