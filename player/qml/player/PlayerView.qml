import QtQuick
import QtQuick.Dialogs
import LumaCinema
import "../components"

Item {
    id: playerRoot

    property bool fullscreen: false
    // Unified drawer state: "" | "hdr" | "subtitle" | "audio" | "info" | "channels"
    property string activeDrawer: ""
    property bool showStatsOverlay: false
    property bool showHdrDrawer: activeDrawer === "hdr"
    property bool showMediaInfo: activeDrawer === "info"
    property bool showTrackDrawer: activeDrawer === "subtitle" || activeDrawer === "audio"
    property bool chromeVisible: true
    property var targetWindow: null
    property bool contextMenuOpen: false
    property real contextMenuX: 0
    property real contextMenuY: 0
    property string ticketCueShownForPath: ""
    property bool ticketCueVisible: false

    signal backToLibrary()
    signal toggleFullscreen()
    signal openFileRequested()
    signal openTicketModal(string path, string title, string specs, int sourceId)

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
        pokeChrome()
    }

    function closeAllOverlays() {
        activeDrawer = ""
        contextMenuOpen = false
        showStatsOverlay = false
    }

    function pokeChrome() {
        chromeVisible = true
        if (fullscreen && !player.paused && activeDrawer === "" && !contextMenuOpen && Theme.hudHideDelayMs > 0) {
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
        function onMediaStateChanged() {
            if (player.resumedFromSec > 5.0) resumeCueTimer.restart()
            if (player.currentPath !== playerRoot.ticketCueShownForPath) {
                playerRoot.ticketCueVisible = false
            }
        }
        function onPositionChanged() {
            if (!player.isLiveStream && !player.isAudioOnly && player.duration >= 15.0 &&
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
            if (playerRoot.fullscreen && player.hasMedia && !player.paused &&
                playerRoot.activeDrawer === "" && !playerRoot.contextMenuOpen) {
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
    // TOP BAR (Windowed: 48px theater strip; Fullscreen: floating overlay)
    // All buttons use tooltipBelow: true so tooltips are NEVER clipped off-screen!
    // =========================================================================
    Item {
        id: topBar
        z: 25
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        height: 48
        opacity: (!playerRoot.fullscreen || playerRoot.chromeVisible) ? 1.0 : 0.0
        visible: opacity > 0.01
        Behavior on opacity { NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutCubic } }

        Rectangle {
            anchors.fill: parent
            color: playerRoot.fullscreen ? "#b80a0b0d" : Theme.theaterBg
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
                visible: (player.mediaInfo.height || 0) >= 720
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
                    if (player.mediaInfo.isHdr) list.push("HDR")
                    if (player.mediaInfo.videoCodec) list.push(player.mediaInfo.videoCodec.toUpperCase())
                    if (player.mediaInfo.audioCodec) list.push(player.mediaInfo.audioCodec.toUpperCase())
                    if (player.mediaInfo.audioChannels) list.push(player.mediaInfo.audioChannels)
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
                height: 26
                width: directRow.implicitWidth + 18
                radius: Theme.radiusPill
                color: player.directHdrActive ? "#2563eb" : "#1cffffff"
                border.width: 1
                border.color: player.directHdrActive ? "#60a5fa" : "#2cffffff"
                anchors.verticalCenter: parent.verticalCenter

                Row {
                    id: directRow
                    anchors.centerIn: parent
                    spacing: 5
                    VectorIcon { name: "sparkles"; size: 12; color: "#ffffff"; anchors.verticalCenter: parent.verticalCenter }
                    Text {
                        text: player.directHdrActive ? "Direct HDR 运行中" : "Wayland HDR 直出"
                        color: "#ffffff"
                        font.family: Theme.fontSans; font.pixelSize: 11; font.weight: Font.Medium
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }

                MouseArea {
                    anchors.fill: parent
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
                tooltip: "画质增强与 PipeWire 音频 (H)"
                tooltipBelow: true
                onClicked: playerRoot.toggleDrawer("hdr")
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
    // VIDEO VIEWPORT (16-bit FBO MpvVideoItem + Zero-Recompile Qt RHI Post Shader)
    // =========================================================================
    Item {
        id: videoStage
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: playerRoot.fullscreen ? parent.top : topBar.bottom
        anchors.bottom: playerRoot.fullscreen ? parent.bottom : controlBar.top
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

        // Mouse & wheel controls — z: 5 so empty/Direct-HDR card (z: 18) and A/B handle (z: 20) stay clickable!
        MouseArea {
            id: stageMouseArea
            z: 5
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            onPositionChanged: playerRoot.pokeChrome()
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
                        text: player.directHdrActive ? "Cinema Direct HDR 已接管" : "LumaCinema 影院引擎就绪"
                        color: "#ffffff"
                        font.family: Theme.fontSans; font.pixelSize: 18; font.weight: Font.DemiBold
                    }

                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        text: player.directHdrActive
                              ? "原生 mpv 0.42 (vo=gpu-next · libplacebo · wp_color_manager_v1) 正在独立窗口零拷贝输出 10-bit HDR 与 Direct Scanout；退出后将自动同步观看进度。"
                              : "拖放本地视频 / 蓝光 ISO 或外挂字幕 (.srt/.ass/.sup) 到窗口，或点击下方打开影片；支持 MyPlayerGO HDR 观感、真实前后 A/B 分屏与实时亮度示波器。"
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
                y: Math.max(16, abOverlay.videoTopPx + 14)
                width: lblA.implicitWidth + 22; height: 24; radius: 12
                color: "#cc0e1014"; border.width: 1; border.color: "#44ffffff"
                Text { id: lblA; anchors.centerIn: parent; text: "A · 原始画面"; color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 11; font.weight: Font.DemiBold }
            }

            // Hide right B-label pill while any right-side drawer is open so sharp text NEVER bleeds through GlassIsland!
            Rectangle {
                visible: playerRoot.activeDrawer === ""
                x: Math.min(abOverlay.width - width - 16, abOverlay.videoLeftPx + abOverlay.videoWidthPx - width - 14)
                y: Math.max(16, abOverlay.videoTopPx + 14)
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
            anchors.topMargin: 18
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

        // P0 FIX (#20): Playback Error Banner (never silently black-screen!)
        Rectangle {
            z: 42
            visible: player.lastError.length > 0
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
                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "sparkles"; label: "画质与 HDR 面板 (H)"; onClicked: playerRoot.toggleDrawer("hdr") }
                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "subtitles"; label: "加载外挂字幕..."; onClicked: { playerRoot.contextMenuOpen = false; subDialog.open() } }
                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "rotate"; label: "画面顺时针旋转 90°"; onClicked: { player.setVideoRotate(player.videoRotate + 90); playerRoot.contextMenuOpen = false } }
                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "camera"; label: "截取当前画面 (S)"; onClicked: { player.takeScreenshot(""); playerRoot.contextMenuOpen = false } }
                IconButton { width: parent.width; fullWidth: true; compact: true; onDarkSurface: true; iconName: "info"; label: "MediaInfo 规格 (I)"; onClicked: playerRoot.toggleDrawer("info") }
            }
        }

        // MyPlayerGO-style Vinyl Turntable Stage when playing audio-only tracks (FLAC/WAV/MP3/OPUS)
        MusicStage {
            z: 10
            visible: player.hasMedia && player.isAudioOnly && !player.directHdrActive
        }

        // TV-grade HDR Opening Badge (Dolby Vision / HDR10+ / HDR10 / HLG)
        HdrSplash {
            id: hdrSplash
            z: 36
            allowed: playerRoot.activeDrawer === "" || videoStage.height >= 600
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.topMargin: 18
            anchors.rightMargin: 22
        }

        // Shift+I Live Playback Telemetry & 60s Bitrate Sparkline HUD
        StatsOverlay {
            id: statsHud
            z: 35
            visible: playerRoot.showStatsOverlay
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.topMargin: 16
            anchors.leftMargin: 16
            onCloseRequested: playerRoot.showStatsOverlay = false
        }

        // Resume-From-xx:xx Floating Pill (MyPlayerGO Resume Cue)
        Rectangle {
            z: 28
            visible: player.hasMedia && player.resumedFromSec > 5.0 && !player.isLiveStream
            anchors.left: parent.left; anchors.bottom: parent.bottom
            anchors.leftMargin: 18; anchors.bottomMargin: 16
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

        // End-of-Playback Replay Pill
        Rectangle {
            z: 28
            visible: player.hasMedia && player.eofReached && !player.isLiveStream && !player.directHdrActive
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom; anchors.bottomMargin: 24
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
            anchors.topMargin: 18; anchors.rightMargin: 18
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
                        var specs = ((player.mediaInfo.videoCodec || "").toUpperCase())
                                  + " · " + (player.mediaInfo.width || 0) + "×" + (player.mediaInfo.height || 0)
                                  + " · " + (player.hwdecActive || "gpu")
                        playerRoot.openTicketModal(player.currentPath, player.mediaTitle, specs, player.currentSourceId)
                    }
                }
                IconButton { iconName: "close"; compact: true; buttonHeight: 24; onDarkSurface: true; onClicked: playerRoot.ticketCueVisible = false }
            }
        }

        // Chapter-Aware Skip Intro / Outro / Next Episode Pill
        SkipButton {
            z: 28
            allowed: playerRoot.activeDrawer === ""
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.rightMargin: 18
            anchors.bottomMargin: 16
        }

        // Live GPU Island Glass Drawers (sample postEffect when active, otherwise lazy videoLoader.item!)
        readonly property Item liveBackdrop: (player.hasMedia && !player.directHdrActive && videoLoader.item !== null)
                                             ? (postEffect.visible ? postEffect : videoLoader.item) : null

        HdrEnhanceDrawer {
            z: 30
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.rightMargin: 18
            anchors.bottomMargin: 14
            backdropItem: videoStage.liveBackdrop
            coordinateRoot: videoStage
            visible: playerRoot.activeDrawer === "hdr"
        }

        TrackDrawer {
            z: 30
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.rightMargin: 18
            anchors.bottomMargin: 14
            backdropItem: videoStage.liveBackdrop
            coordinateRoot: videoStage
            activeTab: playerRoot.activeDrawer === "audio" ? "audio" : "subtitle"
            visible: playerRoot.activeDrawer === "subtitle" || playerRoot.activeDrawer === "audio"
            onTabSelected: function(tab) { playerRoot.activeDrawer = tab }
            onLoadExternalSubtitleRequested: subDialog.open()
        }

        MediaInfoSheet {
            z: 30
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.rightMargin: 18
            anchors.topMargin: 14
            backdropItem: videoStage.liveBackdrop
            coordinateRoot: videoStage
            visible: playerRoot.activeDrawer === "info"
        }

        ChannelsCard {
            z: 30
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.rightMargin: 18
            anchors.bottomMargin: 14
            backdropItem: videoStage.liveBackdrop
            coordinateRoot: videoStage
            visible: playerRoot.activeDrawer === "channels"
            onChannelPicked: function(url, name) {
                player.loadLiveChannel(url, name)
            }
        }
    }

    // =========================================================================
    // BOTTOM CONTROL BAR (1:1 MyPlayerGO Grouped Pill Islands, Narrow-Window Safe)
    // =========================================================================
    PlayerControlBar {
        id: controlBar
        z: 25
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        fullscreenMode: playerRoot.fullscreen
        activeDrawer: playerRoot.activeDrawer
        opacity: (!playerRoot.fullscreen || playerRoot.chromeVisible) ? 1.0 : 0.0
        visible: opacity > 0.01
        Behavior on opacity { NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutCubic } }

        onToggleHdrDrawer: playerRoot.toggleDrawer("hdr")
        onToggleSubDrawer: playerRoot.toggleDrawer("subtitle")
        onToggleAudioDrawer: playerRoot.toggleDrawer("audio")
        onToggleMediaInfo: playerRoot.toggleDrawer("info")
        onToggleChannelsDrawer: playerRoot.toggleDrawer("channels")
        onToggleStatsHud: playerRoot.showStatsOverlay = !playerRoot.showStatsOverlay
        onToggleFullscreen: playerRoot.toggleFullscreen()
        onGenerateTicket: {
            if (player.hasMedia) {
                var specs = ((player.mediaInfo.videoCodec || "").toUpperCase())
                          + " · " + (player.mediaInfo.width || 0) + "×" + (player.mediaInfo.height || 0)
                          + " · " + (player.hwdecActive || "gpu")
                playerRoot.openTicketModal(player.currentPath, player.mediaTitle, specs, player.currentSourceId)
            }
        }
    }
}
