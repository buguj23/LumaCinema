pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema
import QtQuick.Dialogs

Item {
    id: playerRoot
    focus: foreground

    property bool foreground: true
    property bool fullscreen: false
    property bool alwaysOnTop: false
    // Unified drawer state: "" | "hdr" | "subtitle" | "audio" | "info" | "channels" | "queue"
    property string activeDrawer: ""
    property bool showStatsOverlay: false
    onShowStatsOverlayChanged: Player.setStatsOverlayActive(showStatsOverlay)
    property bool chromeVisible: true
    property bool topBarHovered: false
    readonly property bool moreMenuOpen: controlBar.moreMenuOpen
    readonly property bool chromeHovered: windowHover.hovered && (topBarHovered || controlBar.barHovered)
    property var targetWindow: null
    readonly property bool chromePinned: !Player.hasMedia || Player.paused || Player.isAudioOnly || Player.directHdrActive
                                       || activeDrawer !== "" || contextMenuOpen || controlBar.moreMenuOpen || chromeHovered
    readonly property bool effectiveChromeVisible: chromePinned || chromeVisible
    readonly property int topSafeMargin: effectiveChromeVisible ? 56 : 16
    readonly property int bottomSafeMargin: effectiveChromeVisible ? 114 : 20

    // Live backdrop for real in-app frosted glass (video frame or post-processed output).
    // Null when no video frame is on screen so GlassIsland falls back to acrylic cleanly.
    readonly property var glassBackdrop: (Player.hasVideoFrame && !Player.isAudioOnly && !Player.directHdrActive)
                                         ? (postEffect.visible ? postEffect : videoLoader.item)
                                         : null

    // Root pointer-leave detector: when cursor slides outside the player window during playback,
    // immediately dismiss top/bottom HUD bars instead of lingering for 3s or getting stuck hovered!
    HoverHandler {
        id: windowHover
        onHoveredChanged: {
            if (hovered) {
                windowExitHideTimer.stop()
                playerRoot.pokeChrome()
            } else {
                hideTimer.stop()
                windowExitHideTimer.restart()
            }
        }
    }

    Timer {
        id: windowExitHideTimer
        interval: 160
        repeat: false
        onTriggered: {
            if (!windowHover.hovered && !playerRoot.chromePinned) {
                playerRoot.chromeVisible = false
            }
        }
    }

    readonly property bool windowActive: Window.active
    onWindowActiveChanged: {
        if (!windowActive && !windowHover.hovered && !playerRoot.chromePinned) {
            playerRoot.chromeVisible = false
        }
    }
    property bool contextMenuOpen: false
    property real contextMenuX: 0
    property real contextMenuY: 0
    property string ticketCueShownForPath: ""
    property string autoForgedForPath: ""
    property bool ticketCueVisible: false
    property string nextEpDismissedForPath: ""
    property real watchedSeconds: 0.0
    property string watchedPath: ""
    property int pausedClockTick: 0
    property string activeAspectGuide: "off"
    readonly property bool midnightMode: !!(PipeWire && PipeWire.nightModeEnabled)

    function captureScrapbookMoment() {
        if (!Player.hasMedia || Player.isAudioOnly || Player.isLiveStream) return
        var subLine = Player.currentSubtitleText()
        if (!Theme.reducedMotion) shutterFlashAnim.restart()
        Hub.captureScrapbookFrame(Player.currentPath, Player.mediaTitle, Player.position, subLine, "")
    }

    function triggerSeekFlash(deltaSec) {
        if (!Player.hasMedia || Player.isAudioOnly || Player.directHdrActive) return
        var absSec = Math.max(1, Math.round(Math.abs(deltaSec)))
        seekFlashHud.forward = (deltaSec >= 0)
        seekFlashHud.labelText = (deltaSec >= 0 ? "+" : "-") + absSec + " 秒"
        if (!Theme.reducedMotion) {
            seekFlashAnim.restart()
        }
    }

    function computeEndingAtLabel(tick) {
        if (!Player.hasMedia || Player.duration <= 30 || Player.isLiveStream) return ""
        var remSec = Math.max(0, (Player.duration - Player.position) / Math.max(0.25, Player.speed))
        var remMin = Math.max(1, Math.round(remSec / 60))
        var finish = new Date(Date.now() + remSec * 1000)
        var hh = String(finish.getHours()).padStart(2, "0")
        var mm = String(finish.getMinutes()).padStart(2, "0")
        return "将在 " + hh + ":" + mm + " 散场 · 剩余 " + remMin + " 分钟"
    }

    Timer {
        id: pausedClockTimer
        interval: 15000
        repeat: true
        running: playerRoot.foreground && Player.hasMedia && Player.paused && !Player.isLiveStream && !Player.isAudioOnly
        onTriggered: playerRoot.pausedClockTick += 1
    }

    readonly property bool nextEpCountdownActive: Player.hasMedia
                                                  && !Player.isAudioOnly
                                                  && !Player.isLiveStream
                                                  && !Player.directHdrActive
                                                  && Player.hasNextInQueue
                                                  && Player.autoPlayNext
                                                  && Player.duration > 40
                                                  && (Player.duration - Player.position) <= 15.0
                                                  && (Player.duration - Player.position) > 0.4
                                                  && nextEpDismissedForPath !== Player.currentPath
                                                  && activeDrawer === ""

    function buildTicketSpecs() {
        var parts = []
        if (Player.mediaInfo.videoCodec) {
            let vc = Player.mediaInfo.videoCodec.toUpperCase()
            if ((Player.mediaInfo.bitDepth || 0) >= 10) vc += " " + Player.mediaInfo.bitDepth + "-bit"
            parts.push(vc)
        }
        if ((Player.mediaInfo.width || 0) > 0 && (Player.mediaInfo.height || 0) > 0) {
            let res = Player.mediaInfo.width + "×" + Player.mediaInfo.height
            let fpsVal = Number(Player.mediaInfo.fps || 0)
            if (fpsVal > 1.0) res += "@" + fpsVal.toFixed(fpsVal % 1 > 0.05 ? 3 : 0)
            parts.push(res)
        }
        parts.push(Player.mediaInfo.isHdr ? (Player.hdrFormatTag || "HDR") : "SDR")
        var prim = (Player.effectiveTargetPrimaries || "").toLowerCase()
        if (prim.indexOf("p3") >= 0) parts.push("DP3")
        else if (prim.indexOf("2020") >= 0) parts.push("BT.2020")
        else if (prim.indexOf("adobe") >= 0) parts.push("AdobeRGB")
        else parts.push("Rec.709")
        parts.push(Player.directHdrActive ? "Vulkan gpu-next" : "libmpv")
        if (Player.mediaInfo.audioCodec) {
            let ac = Player.mediaInfo.audioCodec.toUpperCase()
            if ((Player.mediaInfo.audioBitDepth || 0) >= 24) ac += " " + Player.mediaInfo.audioBitDepth + "-bit"
            parts.push("PW " + ac)
        }
        return parts.join(" · ")
    }

    Timer {
        id: watchAccumulator
        interval: 1000
        repeat: true
        running: Player.hasMedia && !Player.paused && !Player.eofReached && !Player.isLiveStream
        onTriggered: {
            if (Player.currentPath === playerRoot.watchedPath) {
                playerRoot.watchedSeconds += 1.0
            }
        }
    }

    signal backToLibrary()
    signal toggleFullscreen()
    signal toggleAlwaysOnTop()
    signal openFileRequested()
    signal openTicketModal(string path, string title, string specs, int sourceId, double timestampSec)

    function toggleDrawer(name) {
        contextMenuOpen = false
        controlBar.moreMenuOpen = false
        if (activeDrawer === name) activeDrawer = ""
        else activeDrawer = name
        pokeChrome()
    }

    function setOverlay(name, visible) {
        contextMenuOpen = false
        if (name === "stats") {
            showStatsOverlay = visible
            return
        }
        if (!visible) {
            if (activeDrawer === name || (name === "tracks" && (activeDrawer === "subtitle" || activeDrawer === "audio"))) {
                activeDrawer = ""
            }
            return
        }
        if (name === "hdr") activeDrawer = "hdr"
        else if (name === "mediainfo" || name === "info") activeDrawer = "info"
        else if (name === "tracks" || name === "subtitle") activeDrawer = "subtitle"
        else if (name === "audio") activeDrawer = "audio"
        else if (name === "channels") activeDrawer = "channels"
        else if (name === "queue") activeDrawer = "queue"
        pokeChrome()
    }

    function closeAllOverlays() {
        activeDrawer = ""
        contextMenuOpen = false
        controlBar.moreMenuOpen = false
        showStatsOverlay = false
        if (foreground) {
            playerRoot.forceActiveFocus()
        }
    }

    function pokeChrome() {
        chromeVisible = true
        if (!chromePinned && Theme.hudHideDelayMs > 0) {
            hideTimer.interval = Theme.hudHideDelayMs
            hideTimer.restart()
        } else {
            hideTimer.stop()
        }
    }

    Connections {
        target: Player
        function onHdrSplashTriggered(tag) {
            hdrSplash.trigger(tag)
        }
        function onResumeHintChanged() {
            if (Player.resumedFromSec > 5.0) resumeCueTimer.restart()
        }
        function onMediaStateChanged() {
            if (Player.currentPath !== playerRoot.watchedPath) {
                playerRoot.watchedPath = Player.currentPath
                playerRoot.watchedSeconds = 0.0
                if (Player.currentPath.length > 0 && !Player.isAudioOnly && !Theme.reducedMotion) {
                    cinemaOpeningAnim.restart()
                }
            }
            if (Player.currentPath !== playerRoot.ticketCueShownForPath) {
                playerRoot.ticketCueVisible = false
            }
        }
        function onPositionChanged() {
            var minWatch = Math.min(30.0, Player.duration * 0.5)
            if (!Player.isLiveStream && !Player.isAudioOnly && Player.duration >= 15.0 &&
                playerRoot.watchedSeconds >= minWatch &&
                Player.position >= Player.duration * 0.90 &&
                Player.currentPath.length > 0 &&
                Player.currentPath !== playerRoot.ticketCueShownForPath) {
                playerRoot.ticketCueShownForPath = Player.currentPath
                playerRoot.ticketCueVisible = true
                ticketCueHideTimer.restart()
            }
        }
        function onPlaybackFinished(path, pos, dur, sourceId) {
            // Only auto-launch the Ticket Forging Ceremony if the viewer genuinely watched the film
            // (never on scrubbing to the final second!) AND not when auto-advancing to the next episode!
            var minWatch = (dur > 0) ? Math.min(30.0, dur * 0.5) : 30.0
            var willAutoPlayNext = Player.hasNextInQueue && Player.autoPlayNext
                                   && playerRoot.nextEpDismissedForPath !== path
            if (!Player.isLiveStream && !Player.isAudioOnly && !Player.directHdrActive &&
                !willAutoPlayNext && !playerRoot.nextEpCountdownActive &&
                playerRoot.watchedSeconds >= minWatch &&
                path && path.length > 0 &&
                path !== playerRoot.autoForgedForPath) {
                playerRoot.autoForgedForPath = path
                playerRoot.ticketCueVisible = false
                let safeTs = (dur > 10.0) ? Math.max(2.0, dur * 0.45) : Math.max(0.0, pos)
                playerRoot.openTicketModal(path, Player.mediaTitle, playerRoot.buildTicketSpecs(), sourceId || Player.currentSourceId, safeTs)
            }
        }
    }

    Timer {
        id: resumeCueTimer
        interval: 6000
        repeat: false
        onTriggered: Player.clearResumeHint()
    }

    Timer {
        id: ticketCueHideTimer
        interval: 12000
        repeat: false
        onTriggered: playerRoot.ticketCueVisible = false
    }

    FileDialog {
        id: subDialog
        title: "选择外挂字幕文件"
        nameFilters: ["Subtitle Files (*.ass *.ssa *.srt *.vtt *.sup *.sub *.idx)", "All Files (*)"]
        onAccepted: Player.addExternalSubtitle(selectedFile.toString())
    }

    Timer {
        id: hideTimer
        interval: 3000
        onTriggered: {
            if (!playerRoot.chromePinned) {
                playerRoot.chromeVisible = false
            }
        }
    }

    // P0 FIX (#8): 220ms single-click debounce so double-click toggles fullscreen WITHOUT pausing!
    Timer {
        id: clickDebounceTimer
        interval: 220
        repeat: false
        onTriggered: {
            if (Player.hasMedia && !Player.directHdrActive) {
                Player.togglePause()
            }
        }
    }

    // Pure theater black (100% immune to Light Mode)
    Rectangle {
        anchors.fill: parent
        color: Theme.theaterBg
    }

    // =========================================================================
    // FLOATING CINEMA TOP BAR (Translucent vignette over full-bleed 16:9 canvas!)
    // =========================================================================
    Item {
        id: topBar
        z: 25
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        height: 52
        opacity: playerRoot.effectiveChromeVisible ? 1.0 : 0.0
        visible: opacity > 0.01
        enabled: playerRoot.effectiveChromeVisible
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutQuint } }

        Rectangle {
            anchors.fill: parent
            anchors.bottomMargin: -20
            gradient: Gradient {
                GradientStop { position: 0.0; color: "#dc06070a" }
                GradientStop { position: 0.65; color: "#9806070a" }
                GradientStop { position: 1.0; color: "#0006070a" }
            }
        }

        HoverHandler {
            onHoveredChanged: {
                playerRoot.topBarHovered = hovered
                if (hovered) playerRoot.pokeChrome()
            }
        }

        MouseArea {
            anchors.fill: parent
            onPressed: if (playerRoot.targetWindow && !playerRoot.fullscreen) playerRoot.targetWindow.startSystemMove()
            onDoubleClicked: playerRoot.toggleFullscreen()
        }

        // Left: Back + Title + Whisper-Quiet Optical Spec Readout (zero noisy white boxes!)
        Row {
            id: topLeftRow
            anchors.left: parent.left
            anchors.leftMargin: 16
            anchors.verticalCenter: parent.verticalCenter
            spacing: 10

            IconButton {
                iconName: "back"
                compact: true
                onDarkSurface: true
                tooltip: "返回放映厅"
                tooltipBelow: true
                onClicked: {
                    Player.flushProgress()
                    playerRoot.backToLibrary()
                }
            }

            Text {
                text: Player.mediaTitle || "LumaCinema"
                color: Theme.theaterInk1
                font.family: Theme.fontSans
                font.pixelSize: 14
                font.weight: Font.DemiBold
                elide: Text.ElideRight
                width: Math.min(implicitWidth, Math.max(100, topBar.width - topRightRow.implicitWidth - 320))
                anchors.verticalCenter: parent.verticalCenter
            }

            Text {
                visible: text.length > 0
                text: {
                    var list = []
                    if (Player.isAudioOnly) {
                        if (Player.mediaInfo.audioCodec) list.push(Player.mediaInfo.audioCodec.toUpperCase())
                        if ((Player.mediaInfo.audioBitDepth || 0) > 0) list.push(Player.mediaInfo.audioBitDepth + "-BIT")
                        if ((Player.mediaInfo.audioSampleRate || 0) > 0) list.push(((Player.mediaInfo.audioSampleRate || 0) / 1000.0).toFixed(1) + " KHZ")
                    } else {
                        if ((Player.mediaInfo.height || 0) >= 2000) list.push("4K")
                        else if ((Player.mediaInfo.height || 0) >= 1000) list.push("1080P")
                        else if ((Player.mediaInfo.height || 0) >= 700) list.push("720P")
                        if (Player.mediaInfo.isHdr) list.push(Player.hdrFormatTag || "HDR")
                        if (Player.mediaInfo.videoCodec) list.push(Player.mediaInfo.videoCodec.toUpperCase())
                        if ((Player.mediaInfo.bitDepth || 0) >= 10) list.push(Player.mediaInfo.bitDepth + "-BIT")
                        if (Player.mediaInfo.audioCodec) list.push(Player.mediaInfo.audioCodec.toUpperCase())
                    }
                    return list.join(" · ")
                }
                color: "#9aa2b1"
                font.family: Theme.fontMono
                font.pixelSize: 10
                anchors.verticalCenter: parent.verticalCenter
            }
        }

        // Right: Quiet Optical Direct HDR Status + Pin + Minimal Window Controls
        Row {
            id: topRightRow
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            spacing: 4

            Rectangle {
                id: directPill
                visible: !Player.isAudioOnly
                height: 26
                width: directRow.implicitWidth + 16
                radius: 8
                opacity: (Player.directHdrActive || Player.mediaInfo.isHdr || directMa.containsMouse) ? 1.0 : 0.72
                color: Player.directHdrActive ? "#2a3b82f6"
                     : (Player.mediaInfo.isHdr ? "#26d99a26" : (directMa.containsMouse ? "#20ffffff" : "#12ffffff"))
                border.width: 1
                border.color: Player.directHdrActive ? "#7060a5fa"
                            : (Player.mediaInfo.isHdr ? "#60f5c451" : "#22ffffff")
                scale: (directMa.pressed && !Theme.reducedMotion) ? 0.96 : 1.0
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }
                anchors.verticalCenter: parent.verticalCenter

                readonly property string directTooltip: Player.directHdrActive
                    ? "退出独立 Direct HDR 窗口并返回内嵌播放器"
                    : ("点击切换至独立 Vulkan Direct HDR 窗口（原生 mpv gpu-next 渲染；当前内嵌：" + Player.backendMode + "）")

                Row {
                    id: directRow
                    anchors.centerIn: parent
                    spacing: 6
                    Rectangle {
                        visible: Player.directHdrActive
                        width: 6; height: 6; radius: 3
                        color: "#60a5fa"
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    VectorIcon {
                        visible: !Player.directHdrActive
                        name: "external"
                        size: 11
                        color: Player.mediaInfo.isHdr ? "#f5c451" : "#c5cbd6"
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Text {
                        text: Player.directHdrActive
                              ? "Direct HDR"
                              : (Player.mediaInfo.isHdr ? "HDR 直出" : "影院直出")
                        color: Player.mediaInfo.isHdr && !Player.directHdrActive ? "#fde68a" : "#e6e8ee"
                        font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Medium
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }

                // Window-clamped explanatory tooltip (P3-05)
                Rectangle {
                    id: directTipBox
                    visible: directMa.containsMouse
                    z: 140
                    y: directPill.height + 8
                    x: {
                        var desired = (directPill.width - width) * 0.5
                        if (!playerRoot.targetWindow) return desired
                        var pt = directPill.mapToItem(null, 0, 0)
                        var minX = 8 - pt.x
                        var maxX = playerRoot.targetWindow.width - width - 8 - pt.x
                        return Math.max(minX, Math.min(maxX, desired))
                    }
                    width: directTipTxt.implicitWidth + 16
                    height: 26
                    radius: 7
                    color: "#f4111319"
                    border.width: 1
                    border.color: "#38ffffff"
                    Text {
                        id: directTipTxt
                        anchors.centerIn: parent
                        text: directPill.directTooltip
                        color: "#f3f5f8"
                        font.family: Theme.fontSans
                        font.pixelSize: 11
                    }
                }

                MouseArea {
                    id: directMa
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        if (Player.directHdrActive) Player.stopCinemaDirectHdr()
                        else Player.launchCinemaDirectHdr()
                    }
                }
            }

            IconButton {
                iconName: "pin"
                compact: true
                onDarkSurface: true
                active: playerRoot.alwaysOnTop
                tooltip: playerRoot.alwaysOnTop ? "取消窗口置顶" : "窗口置顶"
                shortcutHint: "Alt T"
                tooltipBelow: true
                onClicked: playerRoot.toggleAlwaysOnTop()
            }

            IconButton {
                iconName: "minimize"
                compact: true
                onDarkSurface: true
                tooltip: "最小化"
                tooltipBelow: true
                onClicked: if (playerRoot.targetWindow) playerRoot.targetWindow.showMinimized()
            }
            IconButton {
                iconName: "maximize"
                compact: true
                onDarkSurface: true
                tooltip: "最大化 / 还原"
                tooltipBelow: true
                onClicked: {
                    if (!playerRoot.targetWindow) return
                    if (playerRoot.targetWindow.visibility === Window.Maximized) playerRoot.targetWindow.showNormal()
                    else playerRoot.targetWindow.showMaximized()
                }
            }
            IconButton {
                iconName: "close"
                compact: true
                onDarkSurface: true
                tooltip: "关闭"
                tooltipBelow: true
                onClicked: if (playerRoot.targetWindow) playerRoot.targetWindow.close()
            }
        }
    }

    // =========================================================================
    // FULL-BLEED CINEMA VIDEO VIEWPORT (Edge-to-Edge 16:9 canvas in windowed & fullscreen!)
    // =========================================================================
    Item {
        id: videoStage
        anchors.fill: parent
        clip: true

        // LAZY MpvVideoItem Loader: avoids allocating libmpv & GL_RGBA16F FBO until first media plays!
        Loader {
            id: videoLoader
            anchors.fill: parent
            active: Player.engineActive && !Player.directHdrActive
            sourceComponent: MpvVideoItem {
                controller: Player
            }
        }

        // Only engages offscreen FBO + ShaderEffect when enhancement, A/B split, or HDR scope is active!
        ShaderEffectSource {
            id: videoSrc
            sourceItem: videoLoader.item as Item
            live: postEffect.visible && videoLoader.item !== null
            hideSource: postEffect.visible && videoLoader.item !== null
            visible: false
            smooth: true
        }

        ShaderEffect {
            id: postEffect
            anchors.fill: parent
            visible: Player.hasMedia && !Player.directHdrActive && Player.postShaderNeeded && videoLoader.item !== null
            fragmentShader: "qrc:/luma/luma_post.frag.qsb"

            property variant source: videoSrc
            property real abActive: Player.abSplitEnabled ? 1.0 : 0.0
            property real abSplitX: Player.abSplitPos
            property real toneLift: Player.toneLiftFactor
            property real casStrength: Player.effectiveEnhanceStrength
            property real sdrBoost: Player.sdrToHdrEnabled ? (Player.sdrToHdrPeak / 1000.0) : 0.0
            property real hdrSat: Player.hdrSaturation / 100.0
            property real hdrAnalysisMode: Player.hdrAnalysisMode
            property real outPrimaries: Player.shaderOutPrimaries
            property vector2d texSize: Qt.vector2d(
                Math.max(1, width * (playerRoot.Window.window ? playerRoot.Window.window.devicePixelRatio : 1.0)),
                Math.max(1, height * (playerRoot.Window.window ? playerRoot.Window.window.devicePixelRatio : 1.0))
            )
            property vector4d vidRect: Qt.vector4d(
                Player.videoRect.x,
                Player.videoRect.y,
                Math.max(0.01, Player.videoRect.width),
                Math.max(0.01, Player.videoRect.height)
            )
        }

        // Stale-frame blackout curtain: never show a previous video's last frame while loading or on 404/error!
        Rectangle {
            anchors.fill: parent
            z: 3
            color: "#000000"
            visible: Player.hasMedia && !Player.hasVideoFrame && !Player.isAudioOnly && !Player.directHdrActive
        }

        // Mouse & wheel controls — z: 5 so empty/Direct-HDR card (z: 18) and A/B handle (z: 20) stay clickable!
        MouseArea {
            id: stageMouseArea
            z: 5
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: (!playerRoot.effectiveChromeVisible && Player.hasMedia && !Player.paused && !Player.isAudioOnly && !Player.directHdrActive)
                         ? Qt.BlankCursor : Qt.ArrowCursor
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            onPositionChanged: playerRoot.pokeChrome()
            onExited: {
                if (!windowHover.hovered) windowExitHideTimer.restart()
            }
            onClicked: function(mouse) {
                playerRoot.pokeChrome()
                if (mouse.button === Qt.RightButton) {
                    playerRoot.activeDrawer = ""
                    controlBar.moreMenuOpen = false
                    playerRoot.contextMenuX = mouse.x
                    playerRoot.contextMenuY = mouse.y
                    playerRoot.contextMenuOpen = true
                    return
                }
                if (playerRoot.contextMenuOpen) {
                    playerRoot.contextMenuOpen = false
                    return
                }
                if (controlBar.moreMenuOpen) {
                    controlBar.moreMenuOpen = false
                    return
                }
                if (mouse.button === Qt.LeftButton && Player.hasMedia) {
                    if (playerRoot.activeDrawer !== "") {
                        playerRoot.activeDrawer = ""
                    } else {
                        clickDebounceTimer.restart()
                    }
                }
            }
            onDoubleClicked: function(mouse) {
                if (mouse.button !== Qt.LeftButton) return
                clickDebounceTimer.stop()
                playerRoot.contextMenuOpen = false
                playerRoot.toggleFullscreen()
            }
            onWheel: function(wheel) {
                playerRoot.pokeChrome()
                Player.setVolume(Player.volume + (wheel.angleDelta.y > 0 ? 5 : -5))
            }
        }

        // P0 FIX (#2): Empty / Direct-HDR Notice at z: 18 ABOVE stageMouseArea (z: 5)!
        Item {
            z: 18
            anchors.centerIn: parent
            width: Math.min(460, parent.width - 48)
            height: 214
            visible: !Player.hasMedia || Player.directHdrActive

            GlassIsland {
                anchors.fill: parent
                radius: 16
                backdropItem: playerRoot.glassBackdrop

                Column {
                    anchors.centerIn: parent
                    spacing: 12
                    width: parent.width - 44

                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        text: Player.directHdrActive
                              ? (Desktop.isWayland ? "Cinema Direct HDR 已接管" : "Vulkan 独立直出已接管")
                              : "LumaCinema 影院引擎就绪"
                        color: "#ffffff"
                        font.family: Theme.fontSans; font.pixelSize: 18; font.weight: Font.DemiBold
                    }

                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        text: Player.directHdrActive
                              ? (Desktop.isWayland
                                 ? "原生 mpv (vo=gpu-next · libplacebo · wp_color_manager_v1) 正在独立窗口零拷贝输出 10-bit HDR 与 Direct Scanout；退出后将自动同步观看进度。"
                                 : "原生 mpv (vo=gpu-next · libplacebo · Vulkan) 正在独立窗口以独立渲染管线播放；退出后将自动同步观看进度。")
                              : "拖放本地视频、无损音频或外挂字幕 (.srt/.ass/.sup) 到窗口，或点击下方打开影片；支持 HDR 观感、真实前后 A/B 分屏与实时亮度示波器。"
                        color: "#c5cbd6"
                        font.family: Theme.fontSans; font.pixelSize: 13; lineHeight: 1.45
                    }

                    Row {
                        anchors.horizontalCenter: parent.horizontalCenter
                        spacing: 10
                        IconButton {
                            visible: !Player.directHdrActive
                            iconName: "plus"
                            label: "打开本地影片"
                            accentFilled: true
                            onClicked: playerRoot.openFileRequested()
                        }
                        IconButton {
                            visible: Player.directHdrActive
                            iconName: "close"
                            label: "返回内嵌窗口"
                            accentFilled: true
                            onClicked: Player.stopCinemaDirectHdr()
                        }
                    }
                }
            }
        }

        // P0 FIX (#10.1): Pixel-Exact A/B Split-Screen Overlay mapped strictly inside player.videoRect!
        Item {
            id: abOverlay
            anchors.fill: parent
            visible: Player.hasMedia && Player.abSplitEnabled && !Player.directHdrActive
            z: 20

            readonly property real videoLeftPx: Player.videoRect.x * width
            readonly property real videoTopPx: Player.videoRect.y * height
            readonly property real videoWidthPx: Math.max(1, Player.videoRect.width * width)
            readonly property real splitLineX: videoLeftPx + Player.abSplitPos * videoWidthPx

            Rectangle {
                x: Math.max(16, abOverlay.videoLeftPx + 14)
                y: Math.max(
                    abLoopPill.visible ? (abLoopPill.y + abLoopPill.height + 8)
                                       : (statsHud.visible ? (statsHud.y + statsHud.height + 10) : playerRoot.topSafeMargin),
                    abOverlay.videoTopPx + 14)
                width: lblA.implicitWidth + 22; height: 24; radius: 12
                color: "#cc0e1014"; border.width: 1; border.color: "#44ffffff"
                Text { id: lblA; anchors.centerIn: parent; text: "A · 原始画面"; color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 11; font.weight: Font.DemiBold }
            }

            // Hide right B-label pill while any right-side drawer is open so sharp text NEVER bleeds through GlassIsland!
            Rectangle {
                visible: playerRoot.activeDrawer === ""
                x: Math.min(abOverlay.width - width - 16, abOverlay.videoLeftPx + abOverlay.videoWidthPx - width - 14)
                y: Math.max(playerRoot.topSafeMargin, abOverlay.videoTopPx + 14)
                width: lblB.implicitWidth + 22; height: 24; radius: 12
                color: Player.hasActiveEnhancement ? "#dd2563eb" : "#cc334155"
                border.width: 1; border.color: Player.hasActiveEnhancement ? "#93c5fd" : "#64748b"
                Text {
                    id: lblB
                    anchors.centerIn: parent
                    text: {
                        if (!Player.hasActiveEnhancement) return "B · 无增强（请在右侧面板开启）"
                        var parts = []
                        if (Player.toneLiftFactor > 1.01) parts.push(Player.toneMode === "bright" ? "明亮" : "动态")
                        if (Player.enhanceEnabled) parts.push("CAS " + Math.round(Player.enhanceStrength * 100) + "%")
                        if (Player.sdrToHdrEnabled) parts.push("SDR→HDR")
                        if (Player.hdrSaturation > 0) parts.push("饱和+" + Player.hdrSaturation + "%")
                        return "B · " + parts.join(" + ")
                    }
                    color: "#ffffff"
                    font.family: Theme.fontSans; font.pixelSize: 11; font.weight: Font.DemiBold
                }
            }

            Rectangle {
                id: splitHandle
                x: abOverlay.splitLineX - width / 2
                y: abOverlay.videoTopPx + (Player.videoRect.height * abOverlay.height) * 0.5 - height / 2
                width: 32; height: 32; radius: 16
                color: "#eb111318"
                border.width: 1.5; border.color: "#f2ffffff"
                VectorIcon { anchors.centerIn: parent; name: "split"; size: 15; color: "#ffffff" }
                MouseArea {
                    anchors.fill: parent
                    cursorShape: Qt.SplitHCursor
                    preventStealing: true
                    onPositionChanged: function(mouse) {
                        var globalX = splitHandle.x + mouse.x
                        var normInVideo = (globalX - abOverlay.videoLeftPx) / abOverlay.videoWidthPx
                        Player.setAbSplitPos(normInVideo)
                    }
                }
            }
        }

        // OSD Toast Feedback Pill
        Rectangle {
            z: 40
            visible: Player.osdText.length > 0
            anchors.top: parent.top
            anchors.topMargin: playerRoot.topSafeMargin + 4
            anchors.horizontalCenter: parent.horizontalCenter
            height: 34
            width: Math.min(parent.width - 64, osdLbl.implicitWidth + 28)
            radius: 17
            color: "#e212141a"
            border.width: 1; border.color: "#44ffffff"

            Text {
                id: osdLbl
                anchors.centerIn: parent
                width: Math.min(implicitWidth, parent.width - 24)
                elide: Text.ElideRight
                text: Player.osdText
                color: "#ffffff"
                font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.Medium
            }
        }

        // False Color IRE / Exposure Legend Pill — 1:1 aligned with luma_post.frag falseColorLut(y),
        // docked at top-left below OSD/Stats/A-B Loop so it NEVER collides with subtitles or OSD!
        Rectangle {
            z: 22
            visible: Player.hasMedia && Player.hdrAnalysisMode === 1 && !Player.directHdrActive && !Player.isAudioOnly
            anchors.left: parent.left; anchors.top: parent.top
            anchors.leftMargin: 16
            anchors.topMargin: Math.max(
                Player.osdText.length > 0 ? (playerRoot.topSafeMargin + 44) : playerRoot.topSafeMargin,
                abLoopPill.visible ? (abLoopPill.y + abLoopPill.height + 8)
                                   : (statsHud.visible ? (statsHud.y + statsHud.height + 10) : playerRoot.topSafeMargin))
            Behavior on anchors.topMargin { enabled: !Theme.reducedMotion; NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
            height: 28
            width: Math.min(parent.width - 32, fcLegendRow.implicitWidth + 20)
            radius: 14
            clip: true
            color: "#e60c0e14"; border.width: 1; border.color: "#38ffffff"
            Row {
                id: fcLegendRow
                anchors.centerIn: parent; spacing: 7
                Text { text: "IRE 伪色"; color: "#9aa2b1"; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold; anchors.verticalCenter: parent.verticalCenter }
                Repeater {
                    model: [
                        { c: "#2e0f5c", t: "<4% 黑位" },
                        { c: "#1440a3", t: "4–14% 暗部" },
                        { c: "#1a8594", t: "14–30% 阴影" },
                        { c: "#3dad57", t: "30–52% 肤色" },
                        { c: "#e0c733", t: "52–72% 亮部" },
                        { c: "#f2731f", t: "72–88% 高光" },
                        { c: "#f52461", t: "≥88% 裁切" }
                    ]
                    Row {
                        id: rowObj814
                        required property var modelData
                        spacing: 4; anchors.verticalCenter: parent.verticalCenter
                        Rectangle {
                            width: 8; height: 8; radius: 4
                            color: rowObj814.modelData.c
                            border.width: 1; border.color: "#44ffffff"
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Text { text: rowObj814.modelData.t; color: "#e2e6ef"; font.family: Theme.fontMono; font.pixelSize: 10; anchors.verticalCenter: parent.verticalCenter }
                    }
                }
            }
        }

        // Cinema Opening Lights-Dim Aperture (0.45s soft curtain fade on film start)
        Rectangle {
            id: cinemaOpeningCurtain
            z: 28
            anchors.fill: parent
            color: "#040507"
            opacity: 0.0
            visible: opacity > 0.005

            SequentialAnimation {
                id: cinemaOpeningAnim
                PropertyAction { target: cinemaOpeningCurtain; property: "opacity"; value: 0.92 }
                PauseAnimation { duration: 70 }
                NumberAnimation { target: cinemaOpeningCurtain; property: "opacity"; to: 0.0; duration: 450; easing.type: Easing.OutCubic }
            }
        }

        // Tactile Camera Shutter Flash when capturing a Frame Scrapbook moment (Shift+G)
        Rectangle {
            id: shutterFlashOverlay
            z: 44
            anchors.fill: parent
            color: "#faf8f2"
            opacity: 0.0
            visible: opacity > 0.005
            SequentialAnimation {
                id: shutterFlashAnim
                NumberAnimation { target: shutterFlashOverlay; property: "opacity"; to: 0.34; duration: 45; easing.type: Easing.OutQuad }
                NumberAnimation { target: shutterFlashOverlay; property: "opacity"; to: 0.0; duration: 165; easing.type: Easing.OutCubic }
            }
        }

        // Directional Optical Seek Flash (« 10 秒 / 10 秒 ») on keyboard seek
        Item {
            id: seekFlashHud
            z: 41
            anchors.verticalCenter: parent.verticalCenter
            x: forward ? (parent.width * 0.72 - width * 0.5) : (parent.width * 0.28 - width * 0.5)
            width: seekFlashRow.implicitWidth + 28
            height: 44
            property bool forward: true
            property string labelText: "+10 秒"
            opacity: 0.0
            visible: opacity > 0.01
            transform: Translate { id: seekFlashTx; x: 0 }

            Rectangle {
                anchors.fill: parent
                radius: 22
                color: "#d80c0e14"
                border.width: 1
                border.color: "#38ffffff"
                Row {
                    id: seekFlashRow
                    anchors.centerIn: parent
                    spacing: 6
                    VectorIcon {
                        visible: !seekFlashHud.forward
                        name: "back10"; size: 15; color: "#f5f4f0"
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Text {
                        text: seekFlashHud.labelText
                        color: "#f5f4f0"
                        font.family: Theme.fontMono; font.pixelSize: 13; font.weight: Font.DemiBold
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    VectorIcon {
                        visible: seekFlashHud.forward
                        name: "fwd10"; size: 15; color: "#f5f4f0"
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }
            }

            SequentialAnimation {
                id: seekFlashAnim
                ParallelAnimation {
                    NumberAnimation { target: seekFlashHud; property: "opacity"; from: 0.0; to: 0.96; duration: 90; easing.type: Easing.OutCubic }
                    NumberAnimation { target: seekFlashTx; property: "x"; from: seekFlashHud.forward ? -10 : 10; to: 0; duration: 120; easing.type: Easing.OutQuint }
                }
                PauseAnimation { duration: 180 }
                ParallelAnimation {
                    NumberAnimation { target: seekFlashHud; property: "opacity"; to: 0.0; duration: 180; easing.type: Easing.OutCubic }
                    NumberAnimation { target: seekFlashTx; property: "x"; to: seekFlashHud.forward ? 8 : -8; duration: 180; easing.type: Easing.OutCubic }
                }
            }
        }

        // Cinema Viewfinder Optical Safe-Frame Reticle Overlay (2.39:1 / 1.85:1 / 4:3)
        Item {
            id: aspectGuideOverlay
            z: 22
            anchors.fill: parent
            visible: playerRoot.showStatsOverlay && playerRoot.activeAspectGuide !== "off" && !Player.isAudioOnly && !Player.directHdrActive
            readonly property real targetAspect: playerRoot.activeAspectGuide === "2.39" ? 2.39
                                               : (playerRoot.activeAspectGuide === "1.85" ? 1.85 : (4.0 / 3.0))
            readonly property real stageAspect: height > 0 ? (width / height) : 1.777
            readonly property real boxW: stageAspect >= targetAspect ? (height * targetAspect) : width
            readonly property real boxH: stageAspect >= targetAspect ? height : (width / targetAspect)

            Item {
                anchors.centerIn: parent
                width: aspectGuideOverlay.boxW
                height: aspectGuideOverlay.boxH

                // Outer razor-thin cinema frame border
                Rectangle {
                    anchors.fill: parent
                    color: "transparent"
                    border.width: 1
                    border.color: "#5ce8b44c"
                }

                // 4 Optical ARRI Corner Reticle Brackets
                Rectangle { x: -1; y: -1; width: 20; height: 2; color: "#e8b44c" }
                Rectangle { x: -1; y: -1; width: 2; height: 20; color: "#e8b44c" }
                Rectangle { anchors.right: parent.right; anchors.rightMargin: -1; y: -1; width: 20; height: 2; color: "#e8b44c" }
                Rectangle { anchors.right: parent.right; anchors.rightMargin: -1; y: -1; width: 2; height: 20; color: "#e8b44c" }
                Rectangle { x: -1; anchors.bottom: parent.bottom; anchors.bottomMargin: -1; width: 20; height: 2; color: "#e8b44c" }
                Rectangle { x: -1; anchors.bottom: parent.bottom; anchors.bottomMargin: -1; width: 2; height: 20; color: "#e8b44c" }
                Rectangle { anchors.right: parent.right; anchors.rightMargin: -1; anchors.bottom: parent.bottom; anchors.bottomMargin: -1; width: 20; height: 2; color: "#e8b44c" }
                Rectangle { anchors.right: parent.right; anchors.rightMargin: -1; anchors.bottom: parent.bottom; anchors.bottomMargin: -1; width: 2; height: 20; color: "#e8b44c" }

                // Subtle center crosshair
                Rectangle { anchors.centerIn: parent; width: 12; height: 1; color: "#55e8b44c" }
                Rectangle { anchors.centerIn: parent; width: 1; height: 12; color: "#55e8b44c" }

                // Corner ratio readout tag
                Text {
                    anchors.right: parent.right; anchors.bottom: parent.bottom; anchors.margins: 8
                    text: playerRoot.activeAspectGuide + (playerRoot.activeAspectGuide.indexOf(":") < 0 ? ":1" : "") + " 画幅参考"
                    color: "#cce8b44c"; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                }
            }
        }

        // Warm Paused Human Readout ("将在 HH:MM 散场 · 剩余 X 分钟")
        Rectangle {
            id: endingAtPlaque
            z: 32
            readonly property bool shown: Player.hasMedia
                                       && Player.paused
                                       && !Player.isLiveStream
                                       && !Player.isAudioOnly
                                       && !Player.directHdrActive
                                       && Player.duration > 30
                                       && playerRoot.activeDrawer === ""
                                       && !playerRoot.ticketCueVisible
                                       && !playerRoot.nextEpCountdownActive
            opacity: shown ? (playerRoot.midnightMode ? 0.68 : 0.94) : 0.0
            visible: opacity > 0.01
            anchors.right: parent.right
            anchors.rightMargin: 22
            anchors.bottom: parent.bottom
            anchors.bottomMargin: playerRoot.bottomSafeMargin + 10
            height: 30
            width: endingAtRow.implicitWidth + 22
            radius: 15
            color: playerRoot.midnightMode ? "#d8060709" : "#dc0b0c10"
            border.width: 1
            border.color: playerRoot.midnightMode ? "#20ffffff" : "#2effffff"
            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutCubic } }

            // Directional top highlight
            Rectangle {
                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.topMargin: 1
                height: 1; color: "#22ffffff"
            }

            Row {
                id: endingAtRow
                anchors.centerIn: parent
                spacing: 8
                Rectangle {
                    width: 5; height: 5; radius: 2.5
                    anchors.verticalCenter: parent.verticalCenter
                    color: playerRoot.midnightMode ? "#94a3b8" : "#e8b44c"
                }
                Text {
                    text: {
                        var base = playerRoot.computeEndingAtLabel(playerRoot.pausedClockTick)
                        return playerRoot.midnightMode ? ("深夜放映 · " + base) : base
                    }
                    color: playerRoot.midnightMode ? "#a8b0be" : "#e6e8ee"
                    font.family: Theme.fontSans
                    font.pixelSize: 11
                    font.weight: Font.Medium
                }
            }
        }

        // P1-9: Centered Fatal Playback / Stream 404 Error Overlay with Reconnect action (when no video frame is active)
        Item {
            z: 43
            visible: Player.lastError.length > 0 && !Player.hasVideoFrame && !Player.isAudioOnly && !Player.directHdrActive
            anchors.centerIn: parent
            width: Math.min(480, parent.width - 48)
            height: fatalErrCol.implicitHeight + 40

            GlassIsland {
                anchors.fill: parent
                radius: 16
                backdropItem: playerRoot.glassBackdrop

                Column {
                    id: fatalErrCol
                    anchors.centerIn: parent
                    width: parent.width - 40
                    spacing: 12

                    Row {
                        anchors.horizontalCenter: parent.horizontalCenter
                        spacing: 8
                        Rectangle { width: 10; height: 10; radius: 5; color: "#ef4444"; anchors.verticalCenter: parent.verticalCenter }
                        Text {
                            text: Player.isLiveStream ? "直播流连接失败或中断" : "媒体播放失败"
                            color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 16; font.weight: Font.DemiBold
                        }
                    }

                    Text {
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        text: Player.lastError
                        color: "#fca5a5"; font.family: Theme.fontSans; font.pixelSize: 12; lineHeight: 1.4
                    }

                    Row {
                        anchors.horizontalCenter: parent.horizontalCenter
                        spacing: 8
                        IconButton {
                            visible: Player.currentPath.length > 0
                            iconName: "refresh"; label: Player.isLiveStream ? "重新连接" : "重试加载"
                            accentFilled: true
                            onClicked: {
                                var p = Player.currentPath
                                var t = Player.mediaTitle
                                var sid = Player.currentSourceId
                                var live = Player.isLiveStream
                                var pos = Math.max(0, Player.position)
                                Player.clearError()
                                if (live) {
                                    let ua = "", ref = ""
                                    for (let i = 0; i < Hub.iptvChannels.length; ++i) {
                                        if (Hub.iptvChannels[i].url === p) {
                                            ua = Hub.iptvChannels[i].userAgent || ""
                                            ref = Hub.iptvChannels[i].referrer || ""
                                            break
                                        }
                                    }
                                    Player.loadLiveChannel(p, t, ua, ref)
                                } else {
                                    Player.loadMedia(p, pos, t, [], sid, false)
                                }
                            }
                        }
                        IconButton {
                            iconName: "back"; label: "返回片库"; onDarkSurface: true
                            onClicked: { Player.clearError(); Player.stop(); playerRoot.backToLibrary() }
                        }
                        IconButton {
                            iconName: "close"; label: "忽略"; onDarkSurface: true
                            onClicked: Player.clearError()
                        }
                    }
                }
            }
        }

        // Vinyl Turntable Stage when playing lossless audio-only tracks (FLAC/WAV/MP3/OPUS)
        MusicStage {
            z: 10
            foreground: playerRoot.foreground
            visible: playerRoot.foreground && Player.hasMedia && Player.isAudioOnly && !Player.directHdrActive
        }

        // TV-grade HDR Opening Badge (Dolby Vision / HDR10+ / HDR10 / HLG) — never overlaps drawers, A/B tag, or ticket cue!
        HdrSplash {
            id: hdrSplash
            z: 36
            allowed: playerRoot.activeDrawer === "" && !playerRoot.ticketCueVisible && !Player.abSplitEnabled
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.topMargin: playerRoot.topSafeMargin + 4
            anchors.rightMargin: 22
        }

        // Optical center Play/Pause tactile ripple feedback (260ms, composite-only GPU scale + opacity!)
        Item {
            id: centerRipple
            z: 34
            anchors.centerIn: parent
            width: 68; height: 68
            visible: opacity > 0.01
            opacity: 0.0
            scale: 0.85
            property string iconName: "play"

            function pulse(pausedNow) {
                if (Theme.reducedMotion || !Player.hasMedia || Player.isAudioOnly) return
                iconName = pausedNow ? "pause" : "play"
                rippleAnim.stop()
                opacity = 0.90
                scale = 0.85
                rippleAnim.start()
            }

            Rectangle {
                anchors.fill: parent; radius: 34
                color: "#96080a0e"; border.width: 1; border.color: "#38ffffff"
                VectorIcon {
                    anchors.centerIn: parent
                    name: centerRipple.iconName
                    size: 24; color: "#f8f9fb"
                }
            }

            ParallelAnimation {
                id: rippleAnim
                NumberAnimation { target: centerRipple; property: "scale"; from: 0.85; to: 1.14; duration: 260; easing.type: Easing.OutCubic }
                NumberAnimation { target: centerRipple; property: "opacity"; from: 0.90; to: 0.0; duration: 260; easing.type: Easing.OutQuad }
            }

            Connections {
                target: Player
                property bool lastPaused: true
                function onPlaybackStateChanged() {
                    if (Player.hasMedia && Player.paused !== lastPaused) {
                        lastPaused = Player.paused
                        centerRipple.pulse(Player.paused)
                    }
                }
            }
        }

        // Shift+I Live Playback Telemetry & ARRI/Sony Venice Cinema Viewfinder HUD
        StatsOverlay {
            id: statsHud
            z: 35
            foreground: playerRoot.foreground
            visible: playerRoot.foreground && playerRoot.showStatsOverlay
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.topMargin: playerRoot.topSafeMargin + 2
            anchors.leftMargin: 16
            aspectGuide: playerRoot.activeAspectGuide
            onAspectGuidePicked: function(g) { playerRoot.activeAspectGuide = g }
            onCloseRequested: playerRoot.showStatsOverlay = false
        }

        // Resume-From-xx:xx Floating Pill
        Rectangle {
            id: resumeHintPill
            z: 28
            visible: Player.hasMedia && Player.resumedFromSec > 5.0 && !Player.isLiveStream
            anchors.left: parent.left; anchors.bottom: parent.bottom
            anchors.leftMargin: 18; anchors.bottomMargin: playerRoot.bottomSafeMargin
            height: 36; width: resRow.implicitWidth + 24; radius: 18
            color: "#e612141a"; border.width: 1; border.color: "#44ffffff"
            Row {
                id: resRow
                anchors.centerIn: parent; spacing: 10
                Text { text: "已从 " + Theme.formatTime(Player.resumedFromSec) + " 继续播放 · 按 Home 从头开始"; color: "#f3f5f8"; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                IconButton {
                    label: "从头播放"; compact: true; buttonHeight: 24; onDarkSurface: true; active: true
                    onClicked: { Player.seekAbsolute(0); Player.clearResumeHint() }
                }
            }
        }

        // A-B Loop Indicator Pill (top-left below Stats when active)
        Rectangle {
            id: abLoopPill
            z: 34
            visible: Player.hasMedia && Player.abLoopA >= 0 && !Player.isLiveStream
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.leftMargin: 16
            anchors.topMargin: statsHud.visible ? (statsHud.y + statsHud.height + 10) : playerRoot.topSafeMargin
            height: 30; width: abLoopRow.implicitWidth + 20; radius: 15
            color: "#e412151f"; border.width: 1; border.color: Player.abLoopActive ? "#8860a5fa" : "#55fbbf24"
            Row {
                id: abLoopRow
                anchors.centerIn: parent; spacing: 8
                Text {
                    text: Player.abLoopActive
                          ? ("A-B 循环 " + Theme.formatTime(Player.abLoopA) + " → " + Theme.formatTime(Player.abLoopB))
                          : ("A 点 " + Theme.formatTime(Player.abLoopA) + " · 按 Shift+L 设 B 点")
                    color: "#f1f5f9"; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.Medium
                    anchors.verticalCenter: parent.verticalCenter
                }
                IconButton {
                    iconName: "close"; compact: true; buttonHeight: 20; onDarkSurface: true
                    onClicked: Player.clearAbLoop()
                }
            }
        }

        // Next-Episode 15s Auto-Play Countdown Card (Infuse / Apple TV+ style)
        Rectangle {
            id: nextEpCard
            z: 29
            visible: opacity > 0.01
            enabled: playerRoot.nextEpCountdownActive
            opacity: playerRoot.nextEpCountdownActive ? 1.0 : 0.0
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.rightMargin: 18
            anchors.bottomMargin: playerRoot.bottomSafeMargin
            transform: Translate {
                x: playerRoot.nextEpCountdownActive ? 0 : 14
                Behavior on x { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutQuint } }
            }
            width: Math.min(320, parent.width - 36)
            height: nextEpCol.implicitHeight + 22
            radius: 14
            color: "#eb11141c"
            border.width: 1; border.color: "#4460a5fa"
            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutQuint } }

            Column {
                id: nextEpCol
                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                anchors.margins: 12; spacing: 8
                Text {
                    text: "即将自动播放下一集 · " + Math.max(1, Math.ceil(Player.duration - Player.position)) + "s"
                    color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold
                }
                Text {
                    width: parent.width
                    text: Player.nextQueueTitle || "下一集"
                    color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.DemiBold
                    elide: Text.ElideRight
                }
                Row {
                    spacing: 8
                    IconButton {
                        iconName: "play"; label: "立即播放"; compact: true; buttonHeight: 26; accentFilled: true
                        onClicked: Player.playNextInQueue()
                    }
                    IconButton {
                        label: "取消"; compact: true; buttonHeight: 26; onDarkSurface: true; outlined: true
                        onClicked: {
                            playerRoot.nextEpDismissedForPath = Player.currentPath
                            Player.suppressAutoPlayForCurrent()
                        }
                    }
                }
            }
        }

        // End-of-Playback Replay + Forge Ticket Pill
        Row {
            z: 28
            visible: Player.hasMedia && Player.eofReached && !Player.isLiveStream && !Player.directHdrActive
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom; anchors.bottomMargin: playerRoot.bottomSafeMargin + 8
            spacing: 10

            Rectangle {
                height: 38; width: repRow.implicitWidth + 28; radius: 19
                color: "#ec14161c"; border.width: 1; border.color: "#55ffffff"
                Row {
                    id: repRow
                    anchors.centerIn: parent; spacing: 8
                    VectorIcon { name: "refresh"; size: 14; color: "#ffffff"; anchors.verticalCenter: parent.verticalCenter }
                    Text { text: "播放完毕 · 按 Space 或点此重播"; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium; anchors.verticalCenter: parent.verticalCenter }
                }
                MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: Player.replayFromStart() }
            }

            Rectangle {
                visible: !Player.isAudioOnly
                height: 38; width: forgePillRow.implicitWidth + 26; radius: 19
                color: "#ec19150c"; border.width: 1; border.color: "#aae6c27a"
                Row {
                    id: forgePillRow
                    anchors.centerIn: parent; spacing: 7
                    VectorIcon { name: "sparkles"; size: 13; color: "#f3d285"; anchors.verticalCenter: parent.verticalCenter }
                    Text { text: "锻造纪念票根"; color: "#faf2dc"; font.pixelSize: 12; font.weight: Font.DemiBold; anchors.verticalCenter: parent.verticalCenter }
                }
                MouseArea {
                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                    onClicked: playerRoot.openTicketModal(Player.currentPath, Player.mediaTitle, playerRoot.buildTicketSpecs(), Player.currentSourceId, Math.max(0, Player.duration * 0.45))
                }
            }
        }

        // Tactile Drag-to-Tear End-Credits Cinema Ticket Ritual (>=90% runtime, once per film!)
        TicketTearOverlay {
            z: 36
            active: playerRoot.ticketCueVisible && playerRoot.activeDrawer === ""
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.topMargin: playerRoot.topSafeMargin + 8
            anchors.rightMargin: 12
            filmTitle: Player.mediaTitle
            specsLine: playerRoot.buildTicketSpecs()
            onTearCompleted: {
                playerRoot.ticketCueVisible = false
                playerRoot.openTicketModal(Player.currentPath, Player.mediaTitle, playerRoot.buildTicketSpecs(), Player.currentSourceId, Player.position)
            }
            onDismissed: playerRoot.ticketCueVisible = false
        }

        // Chapter-Aware Skip Intro / Outro / Next Episode Pill
        SkipButton {
            z: 28
            allowed: playerRoot.activeDrawer === "" && !playerRoot.nextEpCountdownActive
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.rightMargin: 18
            anchors.bottomMargin: playerRoot.bottomSafeMargin
        }

        // Single-Layer Darkroom Drawers — Zero-Ghosting Choreography!
        // When swapping directly from Drawer A -> Drawer B, the outgoing drawer snaps closed (0ms) so two drawers NEVER overlap or ghost!
        HdrEnhanceDrawer {
            id: hdrDrawer
            z: 30
            readonly property bool drawerOpen: playerRoot.activeDrawer === "hdr"
            readonly property bool swappingAway: !drawerOpen && playerRoot.activeDrawer !== ""
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.rightMargin: 18
            anchors.bottomMargin: playerRoot.bottomSafeMargin
            opacity: drawerOpen ? 1.0 : 0.0
            visible: !swappingAway && opacity > 0.01
            enabled: drawerOpen
            backdropItem: playerRoot.glassBackdrop
            transform: Translate {
                x: hdrDrawer.drawerOpen ? 0 : 14
                Behavior on x { enabled: !Theme.reducedMotion && !hdrDrawer.swappingAway; NumberAnimation { duration: hdrDrawer.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
            }
            Behavior on opacity { enabled: !Theme.reducedMotion && !hdrDrawer.swappingAway; NumberAnimation { duration: hdrDrawer.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
        }

        TrackDrawer {
            id: trackDrawer
            z: 30
            readonly property bool drawerOpen: playerRoot.activeDrawer === "subtitle" || playerRoot.activeDrawer === "audio"
            readonly property bool swappingAway: !drawerOpen && playerRoot.activeDrawer !== ""
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.rightMargin: 18
            anchors.bottomMargin: playerRoot.bottomSafeMargin
            activeTab: playerRoot.activeDrawer === "audio" ? "audio" : "subtitle"
            opacity: drawerOpen ? 1.0 : 0.0
            visible: !swappingAway && opacity > 0.01
            enabled: drawerOpen
            backdropItem: playerRoot.glassBackdrop
            transform: Translate {
                x: trackDrawer.drawerOpen ? 0 : 14
                Behavior on x { enabled: !Theme.reducedMotion && !trackDrawer.swappingAway; NumberAnimation { duration: trackDrawer.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
            }
            Behavior on opacity { enabled: !Theme.reducedMotion && !trackDrawer.swappingAway; NumberAnimation { duration: trackDrawer.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
            onTabSelected: function(tab) { playerRoot.activeDrawer = tab }
            onLoadExternalSubtitleRequested: subDialog.open()
        }

        MediaInfoSheet {
            id: mediaInfoSheet
            z: 30
            readonly property bool drawerOpen: playerRoot.activeDrawer === "info"
            readonly property bool swappingAway: !drawerOpen && playerRoot.activeDrawer !== ""
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.rightMargin: 18
            anchors.topMargin: playerRoot.topSafeMargin + 4
            opacity: drawerOpen ? 1.0 : 0.0
            visible: !swappingAway && opacity > 0.01
            enabled: drawerOpen
            backdropItem: playerRoot.glassBackdrop
            transform: Translate {
                x: mediaInfoSheet.drawerOpen ? 0 : 14
                Behavior on x { enabled: !Theme.reducedMotion && !mediaInfoSheet.swappingAway; NumberAnimation { duration: mediaInfoSheet.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
            }
            Behavior on opacity { enabled: !Theme.reducedMotion && !mediaInfoSheet.swappingAway; NumberAnimation { duration: mediaInfoSheet.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
        }

        ChannelsCard {
            id: channelsCard
            z: 30
            readonly property bool drawerOpen: playerRoot.activeDrawer === "channels"
            readonly property bool swappingAway: !drawerOpen && playerRoot.activeDrawer !== ""
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.rightMargin: 18
            anchors.bottomMargin: playerRoot.bottomSafeMargin
            opacity: drawerOpen ? 1.0 : 0.0
            visible: !swappingAway && opacity > 0.01
            enabled: drawerOpen
            backdropItem: playerRoot.glassBackdrop
            transform: Translate {
                x: channelsCard.drawerOpen ? 0 : 14
                Behavior on x { enabled: !Theme.reducedMotion && !channelsCard.swappingAway; NumberAnimation { duration: channelsCard.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
            }
            Behavior on opacity { enabled: !Theme.reducedMotion && !channelsCard.swappingAway; NumberAnimation { duration: channelsCard.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
            onChannelPicked: function(url, name, userAgent, referrer) {
                Player.loadLiveChannel(url, name, userAgent || "", referrer || "")
            }
        }

        QueueCard {
            id: queueCard
            z: 30
            readonly property bool drawerOpen: playerRoot.activeDrawer === "queue"
            readonly property bool swappingAway: !drawerOpen && playerRoot.activeDrawer !== ""
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.rightMargin: 18
            anchors.bottomMargin: playerRoot.bottomSafeMargin
            opacity: drawerOpen ? 1.0 : 0.0
            visible: !swappingAway && opacity > 0.01
            enabled: drawerOpen
            backdropItem: playerRoot.glassBackdrop
            transform: Translate {
                x: queueCard.drawerOpen ? 0 : 14
                Behavior on x { enabled: !Theme.reducedMotion && !queueCard.swappingAway; NumberAnimation { duration: queueCard.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
            }
            Behavior on opacity { enabled: !Theme.reducedMotion && !queueCard.swappingAway; NumberAnimation { duration: queueCard.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
        }
    }

    // Hoisted Non-fatal Playback Error Banner (z: 52 above topBar so it is NEVER occluded!)
    Rectangle {
        z: 52
        visible: Player.lastError.length > 0 && (Player.hasVideoFrame || Player.isAudioOnly || Player.directHdrActive)
        anchors.top: parent.top
        anchors.topMargin: playerRoot.topSafeMargin + 6
        anchors.horizontalCenter: parent.horizontalCenter
        width: Math.min(580, parent.width - 48)
        height: errRow.implicitHeight + 20
        radius: 12
        color: "#ee7f1d1d"
        border.width: 1; border.color: "#f87171"

        Row {
            id: errRow
            anchors.fill: parent; anchors.margins: 10
            spacing: 10
            Text {
                text: Player.lastError
                color: "#ffffff"
                font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.Medium
                wrapMode: Text.Wrap
                width: parent.width - 36
                anchors.verticalCenter: parent.verticalCenter
            }
            IconButton {
                iconName: "close"; compact: true; onDarkSurface: true
                anchors.verticalCenter: parent.verticalCenter
                onClicked: Player.clearError()
            }
        }
    }

    // Hoisted Right-Click Quick Context Menu (z: 55 above topBar & controlBar, dynamically clamped!)
    GlassIsland {
        id: ctxMenuCard
        z: 55
        readonly property bool isOpen: playerRoot.contextMenuOpen
        opacity: isOpen ? 1.0 : 0.0
        visible: opacity > 0.01
        enabled: isOpen
        x: Math.min(Math.max(12, playerRoot.contextMenuX), Math.max(12, playerRoot.width - width - 12))
        y: Math.min(Math.max(12, playerRoot.contextMenuY), Math.max(12, playerRoot.height - height - 16))
        width: 214
        height: ctxCol.implicitHeight + 16
        radius: 12
        backdropItem: playerRoot.glassBackdrop
        transformOrigin: Item.TopLeft
        scale: isOpen ? 1.0 : 0.96
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: ctxMenuCard.isOpen ? Theme.durFast : 100; easing.type: Easing.OutQuint } }
        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: ctxMenuCard.isOpen ? Theme.durFast : 100; easing.type: Easing.OutQuint } }

        Column {
            id: ctxCol
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.margins: 8
            spacing: 2

            IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: Player.paused ? "play" : "pause"; label: Player.paused ? "播放 (Space)" : "暂停 (Space)"; onClicked: { Player.togglePause(); playerRoot.contextMenuOpen = false } }
            IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "fullscreen"; label: playerRoot.fullscreen ? "退出全屏 (F)" : "进入全屏 (F)"; onClicked: { playerRoot.toggleFullscreen(); playerRoot.contextMenuOpen = false } }
            IconButton { visible: !Player.isAudioOnly; width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "split"; label: Player.abSplitEnabled ? "关闭 A/B 对比 (B)" : "开启 A/B 对比 (B)"; active: Player.abSplitEnabled; onClicked: { Player.setAbSplitEnabled(!Player.abSplitEnabled); playerRoot.contextMenuOpen = false } }
            IconButton { visible: !Player.isLiveStream; width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "refresh"; label: Player.abLoopActive ? "取消 A-B 片段循环 (Shift+L)" : (Player.abLoopA >= 0 ? "设定循环终点 B (Shift+L)" : "设定 A-B 循环起点 (Shift+L)"); active: Player.abLoopA >= 0; onClicked: { Player.cycleAbLoop(); playerRoot.contextMenuOpen = false } }
            IconButton { visible: !Player.isAudioOnly; width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "sparkles"; label: "画质与 HDR 面板 (H)"; onClicked: playerRoot.toggleDrawer("hdr") }
            IconButton { visible: !Player.isAudioOnly; width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "subtitles"; label: "加载外挂字幕…"; onClicked: { playerRoot.contextMenuOpen = false; subDialog.open() } }
            IconButton { visible: !Player.isAudioOnly; width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "rotate"; label: "画面顺时针旋转 90°"; onClicked: { Player.setVideoRotate(Player.videoRotate + 90); playerRoot.contextMenuOpen = false } }
            IconButton { visible: !Player.isAudioOnly; width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "camera"; label: "截取当前画面 (S)"; onClicked: { Player.takeScreenshot(""); playerRoot.contextMenuOpen = false } }
            IconButton {
                visible: Player.hasMedia && !Player.isAudioOnly && !Player.isLiveStream && Player.currentPath.indexOf("://") < 0
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "palette"; label: "定格名场面 · 分镜本 (Shift+G)"
                onClicked: { playerRoot.contextMenuOpen = false; playerRoot.captureScrapbookMoment() }
            }
            IconButton {
                visible: Player.hasMedia && !Player.isAudioOnly && !Player.isLiveStream && Player.currentPath.indexOf("://") < 0
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "gallery"; label: "截取当前帧设为展示封面"
                onClicked: { playerRoot.contextMenuOpen = false; Hub.captureStillAsCover(Player.currentPath, Player.position) }
            }
            IconButton {
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "moon"
                label: playerRoot.midnightMode ? "退出深夜独映模式 (Shift+N)" : "开启深夜独映模式 (Shift+N)"
                active: playerRoot.midnightMode
                onClicked: {
                    playerRoot.contextMenuOpen = false
                    var next = !PipeWire.nightModeEnabled
                    PipeWire.nightModeEnabled = next
                    Hub.setSetting("nightMode", next ? "1" : "0")
                    Player.showOsd(next ? "深夜独映模式已开启 · 动态压限 + 暗房微光" : "已退出深夜独映模式")
                }
            }
            IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "info"; label: "MediaInfo 规格 (I)"; onClicked: playerRoot.toggleDrawer("info") }
        }
    }

    // =========================================================================
    // FLOATING CINEMA BOTTOM CONTROL BAR (Translucent Vignette + Pill Islands)
    // =========================================================================
    PlayerControlBar {
        id: controlBar
        z: 25
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        fullscreenMode: playerRoot.fullscreen
        activeDrawer: playerRoot.activeDrawer
        opacity: playerRoot.effectiveChromeVisible ? 1.0 : 0.0
        visible: opacity > 0.01
        enabled: playerRoot.effectiveChromeVisible
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutQuint } }
        onBarHoveredChanged: {
            if (barHovered && windowHover.hovered) playerRoot.pokeChrome()
            else if (!barHovered && !windowHover.hovered) windowExitHideTimer.restart()
        }

        onToggleHdrDrawer: playerRoot.toggleDrawer("hdr")
        onToggleSubDrawer: playerRoot.toggleDrawer("subtitle")
        onToggleAudioDrawer: playerRoot.toggleDrawer("audio")
        onToggleMediaInfo: playerRoot.toggleDrawer("info")
        onToggleChannelsDrawer: playerRoot.toggleDrawer("channels")
        onToggleQueueDrawer: playerRoot.toggleDrawer("queue")
        onToggleStatsHud: playerRoot.showStatsOverlay = !playerRoot.showStatsOverlay
        onToggleFullscreen: playerRoot.toggleFullscreen()
        onGenerateTicket: {
            if (Player.hasMedia) {
                playerRoot.openTicketModal(Player.currentPath, Player.mediaTitle, playerRoot.buildTicketSpecs(), Player.currentSourceId, Player.position)
            }
        }
    }
}
