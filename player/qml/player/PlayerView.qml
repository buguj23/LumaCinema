import QtQuick
import QtQuick.Dialogs
import LumaCinema
import "../components"

Item {
    id: playerRoot

    property bool fullscreen: false
    property bool alwaysOnTop: false
    // Unified drawer state: "" | "hdr" | "subtitle" | "audio" | "info" | "channels" | "queue"
    property string activeDrawer: ""
    property bool showStatsOverlay: false
    property bool showHdrDrawer: activeDrawer === "hdr"
    property bool showMediaInfo: activeDrawer === "info"
    property bool showTrackDrawer: activeDrawer === "subtitle" || activeDrawer === "audio"
    property bool chromeVisible: true
    property bool topBarHovered: false
    readonly property bool chromeHovered: windowHover.hovered && (topBarHovered || controlBar.barHovered)
    property var targetWindow: null
    readonly property bool chromePinned: !player.hasMedia || player.paused || player.isAudioOnly || player.directHdrActive
                                       || activeDrawer !== "" || contextMenuOpen || chromeHovered
    readonly property bool effectiveChromeVisible: chromePinned || chromeVisible
    readonly property int topSafeMargin: effectiveChromeVisible ? 56 : 16
    readonly property int bottomSafeMargin: effectiveChromeVisible ? 102 : 18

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

    Connections {
        target: Qt.application
        function onStateChanged() {
            if (Qt.application.state !== Qt.ApplicationActive && !windowHover.hovered && !playerRoot.chromePinned) {
                playerRoot.chromeVisible = false
            }
        }
    }
    property bool contextMenuOpen: false
    property real contextMenuX: 0
    property real contextMenuY: 0
    property string ticketCueShownForPath: ""
    property bool ticketCueVisible: false
    property string nextEpDismissedForPath: ""
    property real watchedSeconds: 0.0
    property string watchedPath: ""

    readonly property bool nextEpCountdownActive: player.hasMedia
                                                  && !player.isAudioOnly
                                                  && !player.isLiveStream
                                                  && !player.directHdrActive
                                                  && player.hasNextInQueue
                                                  && player.autoPlayNext
                                                  && player.duration > 40
                                                  && (player.duration - player.position) <= 15.0
                                                  && (player.duration - player.position) > 0.4
                                                  && nextEpDismissedForPath !== player.currentPath
                                                  && activeDrawer === ""

    function buildTicketSpecs() {
        var parts = []
        if (player.mediaInfo.videoCodec) {
            var vc = player.mediaInfo.videoCodec.toUpperCase()
            if ((player.mediaInfo.bitDepth || 0) >= 10) vc += " " + player.mediaInfo.bitDepth + "-bit"
            parts.push(vc)
        }
        if ((player.mediaInfo.width || 0) > 0 && (player.mediaInfo.height || 0) > 0) {
            parts.push(player.mediaInfo.width + "×" + player.mediaInfo.height)
        }
        if (player.mediaInfo.audioCodec) {
            var ac = player.mediaInfo.audioCodec.toUpperCase()
            if ((player.mediaInfo.audioBitDepth || 0) >= 24) ac += " " + player.mediaInfo.audioBitDepth + "-bit"
            parts.push(ac)
        }
        parts.push(player.mediaInfo.isHdr ? (player.hdrFormatTag || "HDR") : "SDR")
        return parts.join(" · ")
    }

    Timer {
        id: watchAccumulator
        interval: 1000
        repeat: true
        running: player.hasMedia && !player.paused && !player.eofReached && !player.isLiveStream
        onTriggered: {
            if (player.currentPath === playerRoot.watchedPath) {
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
        showStatsOverlay = false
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
        target: player
        function onHdrSplashTriggered(tag) {
            hdrSplash.trigger(tag)
        }
        function onResumeHintChanged() {
            if (player.resumedFromSec > 5.0) resumeCueTimer.restart()
        }
        function onMediaStateChanged() {
            if (player.currentPath !== playerRoot.watchedPath) {
                playerRoot.watchedPath = player.currentPath
                playerRoot.watchedSeconds = 0.0
            }
            if (player.currentPath !== playerRoot.ticketCueShownForPath) {
                playerRoot.ticketCueVisible = false
            }
        }
        function onPositionChanged() {
            var minWatch = Math.min(30.0, player.duration * 0.5)
            if (!player.isLiveStream && !player.isAudioOnly && player.duration >= 15.0 &&
                playerRoot.watchedSeconds >= minWatch &&
                player.position >= player.duration * 0.92 &&
                player.currentPath.length > 0 &&
                player.currentPath !== playerRoot.ticketCueShownForPath) {
                playerRoot.ticketCueShownForPath = player.currentPath
                playerRoot.ticketCueVisible = true
                ticketCueHideTimer.restart()
            }
        }
    }

    Timer {
        id: resumeCueTimer
        interval: 6000
        repeat: false
        onTriggered: player.clearResumeHint()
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
        onAccepted: player.addExternalSubtitle(selectedFile.toString())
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
            if (player.hasMedia && !player.directHdrActive) {
                player.togglePause()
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

        // Left: Back + Title + Real MediaInfo Spec Badges
        Row {
            id: topLeftRow
            anchors.left: parent.left
            anchors.leftMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            spacing: 8

            IconButton {
                iconName: "back"
                compact: true
                onDarkSurface: true
                tooltip: "返回片库"
                tooltipBelow: true
                onClicked: {
                    player.flushProgress()
                    playerRoot.backToLibrary()
                }
            }

            Text {
                text: player.mediaTitle || "LumaCinema"
                color: Theme.theaterInk1
                font.family: Theme.fontSans
                font.pixelSize: 15
                font.weight: Font.DemiBold
                elide: Text.ElideRight
                width: Math.min(340, Math.max(100, topBar.width - topRightRow.implicitWidth - 260))
                anchors.verticalCenter: parent.verticalCenter
            }

            Rectangle {
                visible: !player.isAudioOnly && (player.mediaInfo.height || 0) >= 720
                height: 20; width: resBadge.implicitWidth + 12; radius: 4
                color: "#f2f4f8"
                anchors.verticalCenter: parent.verticalCenter
                Text {
                    id: resBadge
                    anchors.centerIn: parent
                    text: (player.mediaInfo.height || 0) >= 2000 ? "4K" : ((player.mediaInfo.height || 0) >= 1000 ? "1080P" : "720P")
                    color: "#0c0d10"
                    font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold
                }
            }

            Repeater {
                model: {
                    var list = []
                    if (player.isAudioOnly) {
                        if (player.mediaInfo.audioCodec) list.push(player.mediaInfo.audioCodec.toUpperCase())
                        if ((player.mediaInfo.audioBitDepth || 0) > 0) list.push(player.mediaInfo.audioBitDepth + "-bit")
                        if ((player.mediaInfo.audioSampleRate || 0) > 0) list.push(((player.mediaInfo.audioSampleRate || 0) / 1000.0).toFixed(1) + " kHz")
                        if (player.mediaInfo.audioChannels) list.push(player.mediaInfo.audioChannels)
                    } else {
                        if (player.mediaInfo.isHdr) list.push("HDR")
                        if (player.mediaInfo.videoCodec) list.push(player.mediaInfo.videoCodec.toUpperCase())
                        if (player.mediaInfo.audioCodec) list.push(player.mediaInfo.audioCodec.toUpperCase())
                        if (player.mediaInfo.audioChannels) list.push(player.mediaInfo.audioChannels)
                    }
                    return list
                }
                Rectangle {
                    required property string modelData
                    height: 20; width: sbTxt.implicitWidth + 12; radius: 4
                    color: "transparent"
                    border.width: 1; border.color: "#48ffffff"
                    anchors.verticalCenter: parent.verticalCenter
                    Text {
                        id: sbTxt
                        anchors.centerIn: parent
                        text: modelData
                        color: "#e2e6ef"
                        font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.DemiBold
                    }
                }
            }
        }

        // Right: Direct HDR toggle + Audio/Enhance quick button + Window Controls
        Row {
            id: topRightRow
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: parent.verticalCenter
            spacing: 6

            Rectangle {
                visible: !player.isAudioOnly
                height: 28
                width: directRow.implicitWidth + 18
                radius: Theme.radiusPill
                opacity: (player.directHdrActive || player.mediaInfo.isHdr || directMa.containsMouse) ? 1.0 : 0.72
                color: player.directHdrActive ? "#2563eb"
                     : (player.mediaInfo.isHdr ? "#2ef59e0b" : (directMa.containsMouse ? "#28ffffff" : "#18ffffff"))
                border.width: 1
                border.color: player.directHdrActive ? "#60a5fa"
                            : (player.mediaInfo.isHdr ? "#70fbbf24" : "#26ffffff")
                scale: (directMa.pressed && !Theme.reducedMotion) ? 0.96 : 1.0
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }
                anchors.verticalCenter: parent.verticalCenter

                Row {
                    id: directRow
                    anchors.centerIn: parent
                    spacing: 5
                    VectorIcon { name: "sparkles"; size: 12; color: player.mediaInfo.isHdr && !player.directHdrActive ? "#fde68a" : "#ffffff"; anchors.verticalCenter: parent.verticalCenter }
                    Text {
                        text: player.directHdrActive
                              ? (desktop.isWayland ? "Direct HDR 运行中" : "独立直出运行中")
                              : (player.mediaInfo.isHdr ? (desktop.isWayland ? "Wayland HDR 直出" : "Vulkan HDR 直出") : "独立窗口直出")
                        color: player.mediaInfo.isHdr && !player.directHdrActive ? "#fef3c7" : "#ffffff"
                        font.family: Theme.fontSans; font.pixelSize: 11; font.weight: Font.Medium
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }

                MouseArea {
                    id: directMa
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        if (player.directHdrActive) player.stopCinemaDirectHdr()
                        else player.launchCinemaDirectHdr()
                    }
                }
            }

            IconButton {
                iconName: "headphones"
                compact: true
                onDarkSurface: true
                active: pipewire.nightModeEnabled || pipewire.passthroughEnabled || playerRoot.activeDrawer === "hdr"
                tooltip: "画质与音频"
                shortcutHint: "H"
                tooltipBelow: true
                onClicked: playerRoot.toggleDrawer("hdr")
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
            active: player.engineActive && !player.directHdrActive
            sourceComponent: MpvVideoItem {
                controller: player
            }
        }

        // Only engages offscreen FBO + ShaderEffect when enhancement, A/B split, or HDR scope is active!
        ShaderEffectSource {
            id: videoSrc
            sourceItem: videoLoader.item
            live: postEffect.visible && videoLoader.item !== null
            hideSource: postEffect.visible && videoLoader.item !== null
            visible: false
            smooth: true
        }

        ShaderEffect {
            id: postEffect
            anchors.fill: parent
            visible: player.hasMedia && !player.directHdrActive && player.postShaderNeeded && videoLoader.item !== null
            fragmentShader: "qrc:/luma/luma_post.frag.qsb"

            property variant source: videoSrc
            property real abActive: player.abSplitEnabled ? 1.0 : 0.0
            property real abSplitX: player.abSplitPos
            property real toneLift: player.toneLiftFactor
            property real casStrength: player.enhanceEnabled ? player.enhanceStrength : 0.0
            property real sdrBoost: player.sdrToHdrEnabled ? (player.sdrToHdrPeak / 1000.0) : 0.0
            property real hdrSat: player.hdrSaturation / 100.0
            property real hdrAnalysisMode: player.hdrAnalysisMode
            property vector2d texSize: Qt.vector2d(Math.max(1, width), Math.max(1, height))
            property vector4d vidRect: Qt.vector4d(
                player.videoRect.x,
                player.videoRect.y,
                Math.max(0.01, player.videoRect.width),
                Math.max(0.01, player.videoRect.height)
            )
        }

        // Stale-frame blackout curtain: never show a previous video's last frame while loading or on 404/error!
        Rectangle {
            anchors.fill: parent
            z: 3
            color: "#000000"
            visible: player.hasMedia && !player.hasVideoFrame && !player.isAudioOnly && !player.directHdrActive
        }

        // Mouse & wheel controls — z: 5 so empty/Direct-HDR card (z: 18) and A/B handle (z: 20) stay clickable!
        MouseArea {
            id: stageMouseArea
            z: 5
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: (!playerRoot.effectiveChromeVisible && player.hasMedia && !player.paused && !player.isAudioOnly && !player.directHdrActive)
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
                    playerRoot.contextMenuX = Math.min(Math.max(12, mouse.x), Math.max(12, videoStage.width - 216))
                    playerRoot.contextMenuY = Math.min(Math.max(12, mouse.y), Math.max(12, videoStage.height - 290))
                    playerRoot.contextMenuOpen = true
                    return
                }
                if (playerRoot.contextMenuOpen) {
                    playerRoot.contextMenuOpen = false
                    return
                }
                if (mouse.button === Qt.LeftButton && player.hasMedia) {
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
                player.setVolume(player.volume + (wheel.angleDelta.y > 0 ? 5 : -5))
            }
        }

        // P0 FIX (#2): Empty / Direct-HDR Notice at z: 18 ABOVE stageMouseArea (z: 5)!
        Item {
            z: 18
            anchors.centerIn: parent
            width: Math.min(460, parent.width - 48)
            height: 214
            visible: !player.hasMedia || player.directHdrActive

            GlassIsland {
                anchors.fill: parent
                liveBlur: false
                radius: 16

                Column {
                    anchors.centerIn: parent
                    spacing: 12
                    width: parent.width - 44

                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        text: player.directHdrActive
                              ? (desktop.isWayland ? "Cinema Direct HDR 已接管" : "Vulkan 独立直出已接管")
                              : "LumaCinema 影院引擎就绪"
                        color: "#ffffff"
                        font.family: Theme.fontSans; font.pixelSize: 18; font.weight: Font.DemiBold
                    }

                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        text: player.directHdrActive
                              ? (desktop.isWayland
                                 ? "原生 mpv (vo=gpu-next · libplacebo · wp_color_manager_v1) 正在独立窗口零拷贝输出 10-bit HDR 与 Direct Scanout；退出后将自动同步观看进度。"
                                 : "原生 mpv (vo=gpu-next · libplacebo · Vulkan) 正在独立窗口以独立渲染管线播放；退出后将自动同步观看进度。")
                              : "拖放本地视频 / 蓝光 ISO 或外挂字幕 (.srt/.ass/.sup) 到窗口，或点击下方打开影片；支持 HDR 观感、真实前后 A/B 分屏与实时亮度示波器。"
                        color: "#c5cbd6"
                        font.family: Theme.fontSans; font.pixelSize: 13; lineHeight: 1.45
                    }

                    Row {
                        anchors.horizontalCenter: parent.horizontalCenter
                        spacing: 10
                        IconButton {
                            visible: !player.directHdrActive
                            iconName: "plus"
                            label: "打开本地影片"
                            accentFilled: true
                            onClicked: playerRoot.openFileRequested()
                        }
                        IconButton {
                            visible: player.directHdrActive
                            iconName: "close"
                            label: "返回内嵌窗口"
                            accentFilled: true
                            onClicked: player.stopCinemaDirectHdr()
                        }
                    }
                }
            }
        }

        // P0 FIX (#10.1): Pixel-Exact A/B Split-Screen Overlay mapped strictly inside player.videoRect!
        Item {
            id: abOverlay
            anchors.fill: parent
            visible: player.hasMedia && player.abSplitEnabled && !player.directHdrActive
            z: 20

            readonly property real videoLeftPx: player.videoRect.x * width
            readonly property real videoTopPx: player.videoRect.y * height
            readonly property real videoWidthPx: Math.max(1, player.videoRect.width * width)
            readonly property real splitLineX: videoLeftPx + player.abSplitPos * videoWidthPx

            Rectangle {
                x: Math.max(16, abOverlay.videoLeftPx + 14)
                y: Math.max(playerRoot.topSafeMargin, abOverlay.videoTopPx + 14)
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
                color: player.hasActiveEnhancement ? "#dd2563eb" : "#cc334155"
                border.width: 1; border.color: player.hasActiveEnhancement ? "#93c5fd" : "#64748b"
                Text {
                    id: lblB
                    anchors.centerIn: parent
                    text: {
                        if (!player.hasActiveEnhancement) return "B · 无增强（请在右侧面板开启）"
                        var parts = []
                        if (player.toneLiftFactor > 1.01) parts.push(player.toneMode === "bright" ? "明亮" : "动态")
                        if (player.enhanceEnabled) parts.push("CAS " + Math.round(player.enhanceStrength * 100) + "%")
                        if (player.sdrToHdrEnabled) parts.push("SDR→HDR")
                        if (player.hdrSaturation > 0) parts.push("饱和+" + player.hdrSaturation + "%")
                        return "B · " + parts.join(" + ")
                    }
                    color: "#ffffff"
                    font.family: Theme.fontSans; font.pixelSize: 11; font.weight: Font.DemiBold
                }
            }

            Rectangle {
                id: splitHandle
                x: abOverlay.splitLineX - width / 2
                y: abOverlay.videoTopPx + (player.videoRect.height * abOverlay.height) * 0.5 - height / 2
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
                        player.setAbSplitPos(normInVideo)
                    }
                }
            }
        }

        // OSD Toast Feedback Pill
        Rectangle {
            z: 40
            visible: player.osdText.length > 0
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
                text: player.osdText
                color: "#ffffff"
                font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.Medium
            }
        }

        // False Color IRE / Exposure Legend Pill — 1:1 aligned with luma_post.frag falseColorLut(y),
        // docked at top-left below OSD/Stats/A-B Loop so it NEVER collides with subtitles or OSD!
        Rectangle {
            z: 22
            visible: player.hasMedia && player.hdrAnalysisMode === 1 && !player.directHdrActive && !player.isAudioOnly
            anchors.left: parent.left; anchors.top: parent.top
            anchors.leftMargin: 16
            anchors.topMargin: Math.max(
                player.osdText.length > 0 ? (playerRoot.topSafeMargin + 44) : playerRoot.topSafeMargin,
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
                        required property var modelData
                        spacing: 4; anchors.verticalCenter: parent.verticalCenter
                        Rectangle {
                            width: 8; height: 8; radius: 4
                            color: modelData.c
                            border.width: 1; border.color: "#44ffffff"
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Text { text: modelData.t; color: "#e2e6ef"; font.family: Theme.fontMono; font.pixelSize: 10; anchors.verticalCenter: parent.verticalCenter }
                    }
                }
            }
        }

        // P1-9: Centered Fatal Playback / Stream 404 Error Overlay with Reconnect action (when no video frame is active)
        Item {
            z: 43
            visible: player.lastError.length > 0 && !player.hasVideoFrame && !player.isAudioOnly && !player.directHdrActive
            anchors.centerIn: parent
            width: Math.min(480, parent.width - 48)
            height: fatalErrCol.implicitHeight + 40

            GlassIsland {
                anchors.fill: parent
                liveBlur: false
                radius: 16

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
                            text: player.isLiveStream ? "直播流连接失败或中断" : "媒体播放失败"
                            color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 16; font.weight: Font.DemiBold
                        }
                    }

                    Text {
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        text: player.lastError
                        color: "#fca5a5"; font.family: Theme.fontSans; font.pixelSize: 12; lineHeight: 1.4
                    }

                    Row {
                        anchors.horizontalCenter: parent.horizontalCenter
                        spacing: 8
                        IconButton {
                            visible: player.currentPath.length > 0
                            iconName: "refresh"; label: player.isLiveStream ? "重新连接" : "重试加载"
                            accentFilled: true
                            onClicked: {
                                var p = player.currentPath
                                var t = player.mediaTitle
                                var sid = player.currentSourceId
                                var live = player.isLiveStream
                                player.clearError()
                                if (live) player.loadLiveChannel(p, t)
                                else player.loadMedia(p, 0, t, [], sid, false)
                            }
                        }
                        IconButton {
                            iconName: "back"; label: "返回片库"; onDarkSurface: true
                            onClicked: { player.clearError(); player.stop(); playerRoot.backToLibrary() }
                        }
                        IconButton {
                            iconName: "close"; label: "忽略"; onDarkSurface: true
                            onClicked: player.clearError()
                        }
                    }
                }
            }
        }

        // Non-fatal Playback Error Banner (when video/audio IS active)
        Rectangle {
            z: 42
            visible: player.lastError.length > 0 && (player.hasVideoFrame || player.isAudioOnly || player.directHdrActive)
            anchors.top: parent.top
            anchors.topMargin: 16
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
                    text: player.lastError
                    color: "#ffffff"
                    font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.Medium
                    wrapMode: Text.Wrap
                    width: parent.width - 36
                    anchors.verticalCenter: parent.verticalCenter
                }
                IconButton {
                    iconName: "close"; compact: true; onDarkSurface: true
                    anchors.verticalCenter: parent.verticalCenter
                    onClicked: player.clearError()
                }
            }
        }

        // Right-Click Quick Context Menu
        GlassIsland {
            z: 45
            visible: playerRoot.contextMenuOpen
            x: playerRoot.contextMenuX
            y: playerRoot.contextMenuY
            width: 204
            height: ctxCol.implicitHeight + 16
            radius: 12
            liveBlur: false

            Column {
                id: ctxCol
                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                anchors.margins: 8
                spacing: 2

                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: player.paused ? "play" : "pause"; label: player.paused ? "播放 (Space)" : "暂停 (Space)"; onClicked: { player.togglePause(); playerRoot.contextMenuOpen = false } }
                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "fullscreen"; label: playerRoot.fullscreen ? "退出全屏 (F)" : "进入全屏 (F)"; onClicked: { playerRoot.toggleFullscreen(); playerRoot.contextMenuOpen = false } }
                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "split"; label: player.abSplitEnabled ? "关闭 A/B 对比 (B)" : "开启 A/B 对比 (B)"; active: player.abSplitEnabled; onClicked: { player.setAbSplitEnabled(!player.abSplitEnabled); playerRoot.contextMenuOpen = false } }
                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "refresh"; label: player.abLoopActive ? "取消 A-B 片段循环 (Shift+L)" : (player.abLoopA >= 0 ? "设定循环终点 B (Shift+L)" : "设定 A-B 循环起点 (Shift+L)"); active: player.abLoopA >= 0; onClicked: { player.cycleAbLoop(); playerRoot.contextMenuOpen = false } }
                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "sparkles"; label: "画质与 HDR 面板 (H)"; onClicked: playerRoot.toggleDrawer("hdr") }
                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "subtitles"; label: "加载外挂字幕…"; onClicked: { playerRoot.contextMenuOpen = false; subDialog.open() } }
                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "rotate"; label: "画面顺时针旋转 90°"; onClicked: { player.setVideoRotate(player.videoRotate + 90); playerRoot.contextMenuOpen = false } }
                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "camera"; label: "截取当前画面 (S)"; onClicked: { player.takeScreenshot(""); playerRoot.contextMenuOpen = false } }
                IconButton {
                    visible: player.hasMedia && !player.isAudioOnly && !player.isLiveStream && player.currentPath.indexOf("://") < 0
                    width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "gallery"; label: "截取当前帧设为展示封面"
                    onClicked: { playerRoot.contextMenuOpen = false; hub.captureStillAsCover(player.currentPath, player.position) }
                }
                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "info"; label: "MediaInfo 规格 (I)"; onClicked: playerRoot.toggleDrawer("info") }
            }
        }

        // MyPlayerGO-style Vinyl Turntable Stage when playing audio-only tracks (FLAC/WAV/MP3/OPUS)
        MusicStage {
            z: 10
            visible: player.hasMedia && player.isAudioOnly && !player.directHdrActive
        }

        // TV-grade HDR Opening Badge (Dolby Vision / HDR10+ / HDR10 / HLG) — never overlaps right drawers!
        HdrSplash {
            id: hdrSplash
            z: 36
            allowed: playerRoot.activeDrawer === ""
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.topMargin: playerRoot.topSafeMargin + 4
            anchors.rightMargin: 22
        }

        // Shift+I Live Playback Telemetry & 60s Bitrate Sparkline HUD
        StatsOverlay {
            id: statsHud
            z: 35
            visible: playerRoot.showStatsOverlay
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.topMargin: playerRoot.topSafeMargin + 2
            anchors.leftMargin: 16
            onCloseRequested: playerRoot.showStatsOverlay = false
        }

        // Resume-From-xx:xx Floating Pill (MyPlayerGO Resume Cue)
        Rectangle {
            id: resumeHintPill
            z: 28
            visible: player.hasMedia && player.resumedFromSec > 5.0 && !player.isLiveStream
            anchors.left: parent.left; anchors.bottom: parent.bottom
            anchors.leftMargin: 18; anchors.bottomMargin: playerRoot.bottomSafeMargin
            height: 36; width: resRow.implicitWidth + 24; radius: 18
            color: "#e612141a"; border.width: 1; border.color: "#44ffffff"
            Row {
                id: resRow
                anchors.centerIn: parent; spacing: 10
                Text { text: "已从 " + Theme.formatTime(player.resumedFromSec) + " 继续播放 · 按 Home 从头开始"; color: "#f3f5f8"; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                IconButton {
                    label: "从头播放"; compact: true; buttonHeight: 24; onDarkSurface: true; active: true
                    onClicked: { player.seekAbsolute(0); player.clearResumeHint() }
                }
            }
        }

        // A-B Loop Indicator Pill (top-left below Stats when active)
        Rectangle {
            id: abLoopPill
            z: 34
            visible: player.hasMedia && player.abLoopA >= 0 && !player.isLiveStream
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.leftMargin: 16
            anchors.topMargin: statsHud.visible ? (statsHud.y + statsHud.height + 10) : playerRoot.topSafeMargin
            height: 30; width: abLoopRow.implicitWidth + 20; radius: 15
            color: "#e412151f"; border.width: 1; border.color: player.abLoopActive ? "#8860a5fa" : "#55fbbf24"
            Row {
                id: abLoopRow
                anchors.centerIn: parent; spacing: 8
                Text {
                    text: player.abLoopActive
                          ? ("A-B 循环 " + Theme.formatTime(player.abLoopA) + " → " + Theme.formatTime(player.abLoopB))
                          : ("A 点 " + Theme.formatTime(player.abLoopA) + " · 按 Shift+L 设 B 点")
                    color: "#f1f5f9"; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.Medium
                    anchors.verticalCenter: parent.verticalCenter
                }
                IconButton {
                    iconName: "close"; compact: true; buttonHeight: 20; onDarkSurface: true
                    onClicked: player.clearAbLoop()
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
                    text: "即将自动播放下一集 · " + Math.max(1, Math.ceil(player.duration - player.position)) + "s"
                    color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold
                }
                Text {
                    width: parent.width
                    text: player.nextQueueTitle || "下一集"
                    color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.DemiBold
                    elide: Text.ElideRight
                }
                Row {
                    spacing: 8
                    IconButton {
                        iconName: "play"; label: "立即播放"; compact: true; buttonHeight: 26; accentFilled: true
                        onClicked: player.playNextInQueue()
                    }
                    IconButton {
                        label: "取消"; compact: true; buttonHeight: 26; onDarkSurface: true; outlined: true
                        onClicked: {
                            playerRoot.nextEpDismissedForPath = player.currentPath
                            player.suppressAutoPlayForCurrent()
                        }
                    }
                }
            }
        }

        // End-of-Playback Replay Pill
        Rectangle {
            z: 28
            visible: player.hasMedia && player.eofReached && !player.isLiveStream && !player.directHdrActive
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom; anchors.bottomMargin: playerRoot.bottomSafeMargin + 8
            height: 38; width: repRow.implicitWidth + 28; radius: 19
            color: "#ec14161c"; border.width: 1; border.color: "#55ffffff"
            Row {
                id: repRow
                anchors.centerIn: parent; spacing: 8
                VectorIcon { name: "refresh"; size: 14; color: "#ffffff"; anchors.verticalCenter: parent.verticalCenter }
                Text { text: "播放完毕 · 按 Space 或点此重新播放"; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium; anchors.verticalCenter: parent.verticalCenter }
            }
            MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: player.replayFromStart() }
        }

        // TicketCue Auto-Prompt near end of film (once per film!)
        Rectangle {
            z: 34
            visible: playerRoot.ticketCueVisible && playerRoot.activeDrawer === ""
            anchors.top: parent.top; anchors.right: parent.right
            anchors.topMargin: playerRoot.topSafeMargin + 4; anchors.rightMargin: 18
            height: 40; width: tcRow.implicitWidth + 24; radius: 20
            color: "#eb14161c"; border.width: 1; border.color: "#60f59e0b"
            Row {
                id: tcRow
                anchors.centerIn: parent; spacing: 10
                VectorIcon { name: "ticket"; size: 15; color: Theme.badgeHdr; anchors.verticalCenter: parent.verticalCenter }
                Text { text: "观影即将完成 · 生成纪念票根？"; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium; anchors.verticalCenter: parent.verticalCenter }
                IconButton {
                    label: "生成"; compact: true; buttonHeight: 26; accentFilled: true
                    onClicked: {
                        playerRoot.ticketCueVisible = false
                        playerRoot.openTicketModal(player.currentPath, player.mediaTitle, playerRoot.buildTicketSpecs(), player.currentSourceId, player.position)
                    }
                }
                IconButton { iconName: "close"; compact: true; buttonHeight: 24; onDarkSurface: true; onClicked: playerRoot.ticketCueVisible = false }
            }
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

        // Live GPU Island Glass Drawers — Zero-Ghosting Choreography!
        // When swapping directly from Drawer A -> Drawer B, the outgoing drawer snaps closed (0ms) so two drawers NEVER overlap or ghost!
        readonly property Item liveBackdrop: (player.hasMedia && !player.directHdrActive && videoLoader.item !== null)
                                             ? (postEffect.visible ? postEffect : videoLoader.item) : null

        HdrEnhanceDrawer {
            id: hdrDrawer
            z: 30
            readonly property bool drawerOpen: playerRoot.activeDrawer === "hdr"
            readonly property bool swappingAway: !drawerOpen && playerRoot.activeDrawer !== ""
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.rightMargin: 18
            anchors.bottomMargin: playerRoot.bottomSafeMargin
            backdropItem: videoStage.liveBackdrop
            coordinateRoot: videoStage
            opacity: drawerOpen ? 1.0 : 0.0
            visible: !swappingAway && opacity > 0.01
            enabled: drawerOpen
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
            backdropItem: videoStage.liveBackdrop
            coordinateRoot: videoStage
            activeTab: playerRoot.activeDrawer === "audio" ? "audio" : "subtitle"
            opacity: drawerOpen ? 1.0 : 0.0
            visible: !swappingAway && opacity > 0.01
            enabled: drawerOpen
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
            backdropItem: videoStage.liveBackdrop
            coordinateRoot: videoStage
            opacity: drawerOpen ? 1.0 : 0.0
            visible: !swappingAway && opacity > 0.01
            enabled: drawerOpen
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
            backdropItem: videoStage.liveBackdrop
            coordinateRoot: videoStage
            opacity: drawerOpen ? 1.0 : 0.0
            visible: !swappingAway && opacity > 0.01
            enabled: drawerOpen
            transform: Translate {
                x: channelsCard.drawerOpen ? 0 : 14
                Behavior on x { enabled: !Theme.reducedMotion && !channelsCard.swappingAway; NumberAnimation { duration: channelsCard.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
            }
            Behavior on opacity { enabled: !Theme.reducedMotion && !channelsCard.swappingAway; NumberAnimation { duration: channelsCard.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
            onChannelPicked: function(url, name) {
                player.loadLiveChannel(url, name)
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
            backdropItem: videoStage.liveBackdrop
            coordinateRoot: videoStage
            opacity: drawerOpen ? 1.0 : 0.0
            visible: !swappingAway && opacity > 0.01
            enabled: drawerOpen
            transform: Translate {
                x: queueCard.drawerOpen ? 0 : 14
                Behavior on x { enabled: !Theme.reducedMotion && !queueCard.swappingAway; NumberAnimation { duration: queueCard.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
            }
            Behavior on opacity { enabled: !Theme.reducedMotion && !queueCard.swappingAway; NumberAnimation { duration: queueCard.drawerOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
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
        backdropItem: videoStage.liveBackdrop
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
            if (player.hasMedia) {
                playerRoot.openTicketModal(player.currentPath, player.mediaTitle, playerRoot.buildTicketSpecs(), player.currentSourceId, player.position)
            }
        }
    }
}
