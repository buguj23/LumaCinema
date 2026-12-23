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
    flags: Qt.Window | Qt.FramelessWindowHint
    title: player.hasMedia ? (player.mediaTitle + " — LumaCinema") : "LumaCinema"

    property string currentRoute: player.hasMedia ? "player" : "library"
    property string activeFolderFilter: ""
    property string activeLibFilter: "all"
    property string lastLoadedMediaPath: ""
    property bool isFullscreen: win.visibility === Window.FullScreen

    property string toastText: ""
    property bool toastError: false

    // Pause background video whenever leaving "player" route via ANY path (Back, Sidebar, Ctrl+K, route switch)!
    onCurrentRouteChanged: {
        if (currentRoute !== "player" && player.hasMedia && !player.paused && !player.directHdrActive) {
            player.setPaused(true)
        }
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

    function showToast(msg, isErr) {
        toastText = msg
        toastError = !!isErr
        toastTimer.restart()
    }

    function toggleFullscreenMode() {
        if (win.visibility === Window.FullScreen) win.showNormal()
        else win.showFullScreen()
    }

    function openAndPlay(path, resumeSec, directHdr, displayTitle, httpHeaders) {
        currentRoute = "player"
        player.loadMedia(path, resumeSec || 0, displayTitle || "", httpHeaders || [])
        if (directHdr) directLaunchDelay.restart()
    }

    function isSubtitleFile(urlOrPath) {
        var lower = (urlOrPath || "").toLowerCase()
        return /\.(srt|ass|ssa|vtt|sup|sub|idx)(\?.*)?$/.test(lower)
    }

    function applyPersistedSettings() {
        var dm = hub.getSetting("darkMode", "")
        if (dm === "0") Theme.darkMode = false
        else if (dm === "1") Theme.darkMode = true

        var acc = hub.getSetting("accentName", "")
        if (acc.length > 0) Theme.accentName = acc

        var hex = hub.getSetting("customAccentHex", "")
        if (hex.length > 0) Theme.customAccentHex = hex

        var bd = hub.getSetting("blurDisabled", "")
        if (bd === "1" || bd === "0") {
            Theme.blurDisabled = (bd === "1")
            player.setIslandGlassEnabled(!Theme.blurDisabled)
        }

        var rm = hub.getSetting("reducedMotion", "")
        if (rm === "1" || rm === "0") Theme.reducedMotion = (rm === "1")

        var tmode = hub.getSetting("toneMode", "")
        if (tmode.length > 0) player.setToneMode(tmode)

        var tm = hub.getSetting("toneMapping", "")
        if (tm.length > 0) player.setToneMapping(tm)

        var gm = hub.getSetting("gamutMode", "")
        if (gm.length > 0) player.setGamutMode(gm)

        var enh = hub.getSetting("enhanceEnabled", "")
        if (enh === "1" || enh === "0") player.setEnhanceEnabled(enh === "1")
        var enhStr = parseFloat(hub.getSetting("enhanceStrength", ""))
        if (!isNaN(enhStr)) player.setEnhanceStrength(enhStr)

        var sdr = hub.getSetting("sdrToHdrEnabled", "")
        if (sdr === "1" || sdr === "0") player.setSdrToHdrEnabled(sdr === "1")
        var sdrPeak = parseInt(hub.getSetting("sdrToHdrPeak", ""))
        if (!isNaN(sdrPeak)) player.setSdrToHdrPeak(sdrPeak)

        var sat = parseInt(hub.getSetting("hdrSaturation", ""))
        if (!isNaN(sat)) player.setHdrSaturation(sat)

        var step = parseInt(hub.getSetting("seekStepSec", "10"))
        if (!isNaN(step) && step >= 2) player.setSeekStepSec(step)

        var dim = hub.getSetting("hdrSubtitleDim", "")
        if (dim === "1" || dim === "0") player.setHdrSubtitleDim(dim === "1")

        var sc = parseFloat(hub.getSetting("subScale", ""))
        if (!isNaN(sc) && sc >= 0.4) player.setSubScale(sc)
        var spPos = parseInt(hub.getSetting("subPos", ""))
        if (!isNaN(spPos) && spPos >= 10) player.setSubPos(spPos)

        var hw = hub.getSetting("hwdecEnabled", "")
        if (hw === "1" || hw === "0") player.setHwdecEnabled(hw === "1")

        var autoNext = hub.getSetting("autoPlayNext", "")
        if (autoNext === "1" || autoNext === "0") player.setAutoPlayNext(autoNext === "1")

        var adev = hub.getSetting("audioDevice", "")
        if (adev.length > 0) player.selectAudioDevice(adev)

        var sp = hub.getSetting("spatialProfile", "")
        if (sp.length > 0) pipewire.spatialProfile = sp

        var pt = hub.getSetting("passthrough", "")
        if (pt === "1" || pt === "0") pipewire.passthroughEnabled = (pt === "1")

        var nm = hub.getSetting("nightMode", "")
        if (nm === "1" || nm === "0") pipewire.nightModeEnabled = (nm === "1")

        var db = parseFloat(hub.getSetting("dialogueBoostDb", ""))
        if (!isNaN(db)) pipewire.dialogueBoostDb = db
    }

    Timer {
        id: directLaunchDelay
        interval: 220
        onTriggered: player.launchCinemaDirectHdr()
    }

    Timer {
        id: toastTimer
        interval: 3200
        onTriggered: win.toastText = ""
    }

    Connections {
        target: hub
        function onSettingsChanged() { win.applyPersistedSettings() }
        function onToastMessage(msg, isError) { win.showToast(msg, isError) }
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
    }

    Connections {
        target: verifyServer
        function onUiRouteRequested(route) {
            if (route === "theme:light") { Theme.darkMode = false; return }
            if (route === "theme:dark") { Theme.darkMode = true; return }
            if (route.length > 0) win.currentRoute = route
        }
        function onUiOverlayRequested(overlay, visible) {
            if (overlay === "chrome") playerView.chromeVisible = visible
            else playerView.setOverlay(overlay, visible)
        }
    }

    // Window-level Shortcuts (never lost after focusing any text input!)
    Shortcut {
        sequence: "Ctrl+K"
        enabled: !confirmDlg.open && !ticketModal.open
        onActivated: {
            if (win.currentRoute === "player") win.currentRoute = "library"
            topBarShell.focusSearchInput()
        }
    }
    Shortcut { sequence: "Space"; enabled: win.playerShortcutsReady; onActivated: { player.togglePause(); playerView.pokeChrome() } }
    Shortcut { sequence: "Left";  enabled: win.playerShortcutsReady; onActivated: { player.seekRelative(-player.seekStepSec); playerView.pokeChrome() } }
    Shortcut { sequence: "Right"; enabled: win.playerShortcutsReady; onActivated: { player.seekRelative(player.seekStepSec); playerView.pokeChrome() } }
    Shortcut { sequence: "Up";    enabled: win.playerShortcutsReady; onActivated: { player.setVolume(player.volume + 5); playerView.pokeChrome() } }
    Shortcut { sequence: "Down";  enabled: win.playerShortcutsReady; onActivated: { player.setVolume(player.volume - 5); playerView.pokeChrome() } }
    Shortcut { sequence: "F";     enabled: win.playerShortcutsReady; onActivated: win.toggleFullscreenMode() }
    Shortcut { sequence: "M";     enabled: win.playerShortcutsReady; onActivated: { player.setMuted(!player.muted); playerView.pokeChrome() } }
    Shortcut { sequence: "I";     enabled: win.playerShortcutsReady; onActivated: playerView.toggleDrawer("info") }
    Shortcut { sequence: "H";     enabled: win.playerShortcutsReady; onActivated: playerView.toggleDrawer("hdr") }
    Shortcut { sequence: "B";     enabled: win.playerShortcutsReady; onActivated: { player.setAbSplitEnabled(!player.abSplitEnabled); playerView.pokeChrome() } }
    Shortcut { sequence: "S";     enabled: win.playerShortcutsReady; onActivated: player.takeScreenshot("") }
    Shortcut { sequence: ".";     enabled: win.playerShortcutsReady; onActivated: { player.frameStep(); playerView.pokeChrome() } }
    Shortcut { sequence: ",";     enabled: win.playerShortcutsReady; onActivated: { player.frameBackStep(); playerView.pokeChrome() } }
    Shortcut { sequence: "0";     enabled: win.playerShortcutsReady; onActivated: player.setHdrAnalysisMode(0) }
    Shortcut { sequence: "1";     enabled: win.playerShortcutsReady; onActivated: player.setHdrAnalysisMode(1) }
    Shortcut { sequence: "2";     enabled: win.playerShortcutsReady; onActivated: player.setHdrAnalysisMode(2) }
    Shortcut { sequence: "3";     enabled: win.playerShortcutsReady; onActivated: player.setHdrAnalysisMode(3) }
    Shortcut {
        sequence: "Escape"
        onActivated: {
            if (confirmDlg.open) { confirmDlg.open = false; return }
            if (ticketModal.open) { ticketModal.open = false; return }
            if (win.currentRoute === "player") {
                if (playerView.activeDrawer !== "" || playerView.contextMenuOpen) {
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
        nameFilters: ["Media Files (*.mkv *.mp4 *.m4v *.mov *.ts *.m2ts *.webm *.avi *.iso *.flac *.wav *.mp3)", "All Files (*)"]
        onAccepted: win.openAndPlay(selectedFile.toString(), 0, false, "", [])
    }

    DropArea {
        anchors.fill: parent
        onDropped: function(drop) {
            if (!drop.hasUrls || drop.urls.length === 0) return
            var first = drop.urls[0].toString()
            if (win.isSubtitleFile(first) && player.hasMedia) {
                player.addExternalSubtitle(first)
                win.showToast("已加载外挂字幕", false)
            } else {
                win.openAndPlay(first, 0, false, "", [])
            }
        }
    }

    Item {
        id: rootScope
        anchors.fill: parent

        // LAYER 0: PlayerView (MpvVideoItem inside is lazily mounted only once player.engineActive is true!)
        PlayerView {
            id: playerView
            anchors.fill: parent
            z: win.currentRoute === "player" ? 20 : 0
            fullscreen: win.isFullscreen
            targetWindow: win
            enabled: win.currentRoute === "player"
            onBackToLibrary: win.currentRoute = "library"
            onToggleFullscreen: win.toggleFullscreenMode()
            onOpenFileRequested: fileDialog.open()
            onOpenTicketModal: function(path, title, specs) { ticketModal.openFor(path, title, specs) }
        }

        // LAYER 1: Two-Column Shell (Sidebar + Rounded Canvas Card)
        Item {
            id: shellView
            anchors.fill: parent
            z: 10
            visible: win.currentRoute !== "player"

            Rectangle { anchors.fill: parent; color: Theme.bgWindow }

            Sidebar {
                id: sidebar
                anchors.left: parent.left
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                currentRoute: win.currentRoute
                activeFolderFilter: win.activeFolderFilter
                targetWindow: win
                onRouteSelected: function(r) { win.currentRoute = r }
                onFolderSelected: function(f) { win.activeFolderFilter = f }
                onRemoveFolderRequested: function(folderPath, folderName) {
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
            }

            Rectangle {
                id: canvasCard
                anchors.left: sidebar.right
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.topMargin: 8
                anchors.rightMargin: 8
                anchors.bottomMargin: 8
                radius: Theme.radiusCanvas
                color: Theme.bgCanvas
                border.width: 1
                border.color: Theme.borderSubtle
                clip: true

                LibraryView {
                    id: libViewPage
                    anchors.fill: parent
                    visible: win.currentRoute === "library"
                    folderFilter: win.activeFolderFilter
                    activeFilter: win.activeLibFilter
                    onPlayMedia: function(path, resumeSec, directHdr) { win.openAndPlay(path, resumeSec, directHdr, "", []) }
                    onPlayQueue: function(items, startIdx) {
                        var paths = [], titles = []
                        for (var i = 0; i < items.length; ++i) {
                            if (items[i] && items[i].path) {
                                paths.push(items[i].path)
                                titles.push(items[i].title || "")
                            }
                        }
                        if (paths.length > 0) {
                            var idx = Math.max(0, Math.min(startIdx, paths.length - 1))
                            player.setQueue(paths, titles, idx)
                            var chosen = items[idx]
                            win.openAndPlay(chosen.path, chosen.resumeSec || 0, false, chosen.title || "", [])
                        }
                    }
                    onScanRequested: function(folderPath) { hub.scanFolder(folderPath) }
                    onOpenFileRequested: fileDialog.open()
                    onOpenHistoryRequested: win.currentRoute = "history"
                    onOpenFavoritesRequested: win.currentRoute = "favorites"
                    onClearFolderFilterRequested: win.activeFolderFilter = ""
                    onFilterChanged: function(f) { win.activeLibFilter = f }
                    onConfirmDeleteMedia: function(path, title) {
                        confirmDlg.ask("移出片库", "确定将「" + title + "」从片库中移除？（不会删除磁盘原文件）", "移出", function() {
                            hub.deleteMediaItem(path)
                        })
                    }
                }

                ServersView {
                    anchors.fill: parent
                    visible: win.currentRoute === "servers"
                    onPlayMedia: function(path, resumeSec, directHdr, title, httpHeaders) {
                        win.openAndPlay(path, resumeSec, directHdr, title, httpHeaders)
                    }
                    onConfirmDeleteSource: function(id, name) {
                        confirmDlg.ask("删除媒体服务器", "确定删除服务器「" + name + "」及其保存的认证凭据？", "删除", function() {
                            hub.deleteRemoteSource(id)
                        })
                    }
                }

                HistoryView {
                    anchors.fill: parent
                    visible: win.currentRoute === "history"
                    onPlayMedia: function(path, resumeSec, directHdr) { win.openAndPlay(path, resumeSec, directHdr, "", []) }
                    onConfirmClearHistory: confirmDlg.ask("清空播放记录", "确定清空所有历史观看进度？此操作不可撤销。", "全部清空", function() {
                        hub.clearHistory()
                    })
                }

                FavoritesView {
                    anchors.fill: parent
                    visible: win.currentRoute === "favorites"
                    onPlayMedia: function(path, resumeSec, directHdr) { win.openAndPlay(path, resumeSec, directHdr, "", []) }
                    onConfirmDeleteMedia: function(path, title) {
                        confirmDlg.ask("移出片库", "确定将「" + title + "」从片库中移除？（不会删除磁盘原文件）", "移出", function() {
                            hub.deleteMediaItem(path)
                        })
                    }
                }

                TicketWalletView {
                    anchors.fill: parent
                    visible: win.currentRoute === "tickets"
                    onOpenNewTicketModal: ticketModal.openFor("", "", "")
                    onConfirmDeleteTicket: function(id, title) {
                        confirmDlg.ask("删除观影票根", "确定删除纪念票根「" + title + "」？", "删除", function() {
                            hub.deleteTicket(id)
                        })
                    }
                    onPlayMedia: function(path, resumeSec, directHdr, title) { win.openAndPlay(path, resumeSec, directHdr, title, []) }
                }

                IptvView {
                    id: iptvViewPage
                    anchors.fill: parent
                    visible: win.currentRoute === "iptv"
                    onPlayChannel: function(url, name) { win.openAndPlay(url, 0, false, name, []) }
                    onConfirmClearIptv: confirmDlg.ask("清空直播频道", "确定清空全部已导入的 IPTV 频道？", "全部清空", function() {
                        hub.clearIptv()
                    })
                }

                SettingsView {
                    anchors.fill: parent
                    visible: win.currentRoute === "settings"
                }

                ProgressiveTopBar {
                    id: topBarShell
                    z: 30
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    currentRoute: win.currentRoute
                    activeFilter: win.activeLibFilter
                    targetWindow: win
                    onSearchSubmitted: function(q) {
                        if (win.currentRoute === "iptv") {
                            iptvViewPage.applyExternalSearch(q)
                        } else {
                            libViewPage.searchQuery = q
                            libViewPage.reloadFiltered()
                            if (q.length > 0 && win.currentRoute !== "library") win.currentRoute = "library"
                        }
                    }
                    onFilterPicked: function(f) {
                        win.activeLibFilter = f
                        if (win.currentRoute !== "library") win.currentRoute = "library"
                    }
                    onOpenFileRequested: fileDialog.open()
                }
            }
        }
    }

    ConfirmDialog { id: confirmDlg }
    TicketModal { id: ticketModal }

    Rectangle {
        z: 92
        visible: win.toastText.length > 0
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 28
        anchors.horizontalCenter: parent.horizontalCenter
        width: Math.min(parent.width - 64, toastLbl.implicitWidth + 32)
        height: 36
        radius: 18
        color: win.toastError ? "#ee991b1b" : "#eb181a20"
        border.width: 1
        border.color: win.toastError ? "#f87171" : "#3dffffff"

        Text {
            id: toastLbl
            anchors.centerIn: parent
            width: Math.min(implicitWidth, parent.width - 24)
            elide: Text.ElideRight
            text: win.toastText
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
