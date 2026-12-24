import QtQuick
import "../components"

// LumaCinema v0.4 — IINA-Grade Floating Cinema Control Pill
// - Single-layer darkroom obsidian surface (ZERO 4-pass GPU MultiEffect blur -> silky 4K60 P99!)
// - Centered floating pill (max 860px wide, 20px above bottom edge)
// - Upper optical Frame Ruler scrubber with chapter notches + live frame thumbnail preview
// - Lower 3-zone hierarchy: Transport + Volume | Chapter/Telemetry | 5 disciplined controls + More Popover
Item {
    id: bar
    height: 110

    property bool fullscreenMode: false
    property string activeDrawer: ""
    property bool barHovered: false
    property bool moreMenuOpen: false

    // Scrubbing preview & throttle state
    property bool scrubbing: false
    property real scrubRatio: 0.0
    property real hoverRatio: 0.0
    property real pendingSeekSec: -1
    property bool showTotalTime: false
    property string previewThumbPath: ""
    property real previewThumbTs: -1
    property string previewMediaPath: ""

    signal toggleHdrDrawer()
    signal toggleSubDrawer()
    signal toggleAudioDrawer()
    signal toggleMediaInfo()
    signal toggleChannelsDrawer()
    signal toggleQueueDrawer()
    signal toggleStatsHud()
    signal toggleFullscreen()
    signal generateTicket()

    onVisibleChanged: if (!visible) moreMenuOpen = false
    onActiveDrawerChanged: if (activeDrawer !== "") moreMenuOpen = false

    Timer {
        id: previewDebounce
        interval: 140
        repeat: false
        onTriggered: {
            if ((scrubMa.containsMouse || bar.scrubbing) && player.hasMedia && !player.isLiveStream && !player.isAudioOnly && player.duration > 1) {
                bar.previewMediaPath = player.currentPath
                hub.requestFramePreview(player.currentPath, bar.hoverRatio * player.duration)
            }
        }
    }

    Connections {
        target: hub
        function onFramePreviewReady(imgPath, ts) {
            if (player.currentPath === bar.previewMediaPath) {
                bar.previewThumbPath = imgPath
                bar.previewThumbTs = ts
            }
        }
    }

    Connections {
        target: player
        function onMediaStateChanged() {
            if (player.currentPath !== bar.previewMediaPath) {
                bar.previewThumbPath = ""
                bar.previewThumbTs = -1
                bar.previewMediaPath = player.currentPath
            }
        }
    }

    Timer {
        id: scrubHoldTimer
        interval: 180
        repeat: false
        onTriggered: bar.scrubbing = false
    }

    Timer {
        id: seekThrottle
        interval: 60
        repeat: false
        onTriggered: {
            if (bar.pendingSeekSec >= 0) {
                player.seekAbsolute(bar.pendingSeekSec)
                bar.pendingSeekSec = -1
            }
        }
    }

    function queueSeek(sec) {
        pendingSeekSec = sec
        if (!seekThrottle.running) {
            player.seekAbsolute(sec)
            pendingSeekSec = -1
            seekThrottle.start()
        }
    }

    function chapterNameAt(sec) {
        if (!player.chapters || player.chapters.length === 0) return ""
        var title = ""
        for (var i = 0; i < player.chapters.length; ++i) {
            var ch = player.chapters[i]
            if ((ch.time || 0) <= sec) title = ch.title || ("章节 " + (i + 1))
            else break
        }
        return title
    }

    // Subtle edge vignette at very bottom of screen (recedes completely so film breathes)
    Rectangle {
        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
        height: 120
        gradient: Gradient {
            GradientStop { position: 0.0; color: "#00050608" }
            GradientStop { position: 1.0; color: "#7a050608" }
        }
    }

    // Click outside popover dismisses "More" tools menu
    MouseArea {
        visible: bar.moreMenuOpen
        anchors.fill: parent
        z: 35
        onClicked: bar.moreMenuOpen = false
    }

    // Origin-anchored "More" Tools Popover (floating cleanly above the right side of the Cinema Pill)
    Rectangle {
        id: morePopover
        z: 45
        readonly property bool isOpen: bar.moreMenuOpen
        opacity: isOpen ? 1.0 : 0.0
        visible: opacity > 0.01
        enabled: isOpen
        anchors.bottom: floatingPill.top
        anchors.bottomMargin: 10
        anchors.right: floatingPill.right
        width: 244
        height: moreCol.implicitHeight + 20
        radius: 12
        color: Theme.blurDisabled ? "#ff0a0b0e" : "#f20d0f14"
        border.width: 1
        border.color: Theme.blurDisabled ? "#40ffffff" : "#2cffffff"
        transformOrigin: Item.BottomRight
        scale: isOpen ? 1.0 : 0.95
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: isOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: isOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }

        HoverHandler {
            id: moreHover
            onHoveredChanged: bar.barHovered = pillHover.hovered || moreHover.hovered
        }

        MouseArea { anchors.fill: parent; onClicked: function(m) { m.accepted = true } }

        Column {
            id: moreCol
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.margins: 10
            spacing: 6

            // Speed selector row (hidden on Live TV)
            Column {
                visible: !player.isLiveStream
                width: parent.width; spacing: 5
                Item {
                    width: parent.width; height: 18
                    Text { anchors.left: parent.left; text: "播放倍速"; color: "#a9afb9"; font.pixelSize: 11 }
                    Text { anchors.right: parent.right; text: Theme.formatSpeed(player.speed); color: "#f5f6f8"; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.DemiBold }
                }
                Row {
                    width: parent.width; spacing: 4
                    Repeater {
                        model: [0.75, 1.0, 1.25, 1.5, 2.0]
                        Rectangle {
                            required property real modelData
                            readonly property bool sel: Math.round(player.speed * 100) === Math.round(modelData * 100)
                            width: Math.floor((parent.width - 16) / 5); height: 26; radius: 6
                            color: sel ? "#f5f4f0" : (spMa.containsMouse ? "#24ffffff" : "#14ffffff")
                            Text {
                                anchors.centerIn: parent
                                text: Theme.formatSpeed(modelData)
                                color: sel ? "#090a0c" : "#d8dce4"
                                font.family: Theme.fontMono; font.pixelSize: 10; font.weight: sel ? Font.Bold : Font.Normal
                            }
                            MouseArea {
                                id: spMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: player.setSpeed(modelData)
                            }
                        }
                    }
                }
                Rectangle { width: parent.width; height: 1; color: "#1cffffff" }
            }

            IconButton {
                visible: !player.isAudioOnly
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "split"; active: player.abSplitEnabled
                label: player.abSplitEnabled ? "关闭 A/B 对比 (B)" : "A/B 前后分屏对比 (B)"
                onClicked: { player.setAbSplitEnabled(!player.abSplitEnabled); bar.moreMenuOpen = false }
            }
            IconButton {
                visible: !player.isAudioOnly
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "scope"; active: player.hdrAnalysisMode > 0
                label: "HDR 示波器 / 斑马纹 (G)"
                onClicked: { player.setHdrAnalysisMode((player.hdrAnalysisMode + 1) % 4); bar.moreMenuOpen = false }
            }
            IconButton {
                visible: !player.isAudioOnly
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "camera"; label: "异步高清截图 (S)"
                onClicked: { player.takeScreenshot(""); bar.moreMenuOpen = false }
            }
            IconButton {
                visible: player.hasMedia && !player.isAudioOnly && !player.isLiveStream && player.currentPath.indexOf("://") < 0
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "gallery"; label: "截取当前帧设为展示封面"
                onClicked: { hub.captureStillAsCover(player.currentPath, player.position); bar.moreMenuOpen = false }
            }
            IconButton {
                visible: !player.isAudioOnly && !player.isLiveStream
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "ticket"; label: "生成纪念观影票根"
                onClicked: { bar.moreMenuOpen = false; bar.generateTicket() }
            }
            IconButton {
                visible: !player.isLiveStream && player.queueCount > 1
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "list"; active: bar.activeDrawer === "queue"
                label: "播放队列 (" + (player.queueIndex + 1) + "/" + player.queueCount + ") (P)"
                onClicked: { bar.moreMenuOpen = false; bar.toggleQueueDrawer() }
            }
            IconButton {
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "info"; active: bar.activeDrawer === "info"
                label: "MediaInfo 媒体规格 (I)"
                onClicked: { bar.moreMenuOpen = false; bar.toggleMediaInfo() }
            }
            IconButton {
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "stats"; label: "实时码率与帧时 HUD (Shift+I)"
                onClicked: { bar.moreMenuOpen = false; bar.toggleStatsHud() }
            }
        }
    }

    // =========================================================================
    // CENTERED FLOATING CINEMA CONTROL PILL (IINA-Grade Single-Layer Darkroom)
    // =========================================================================
    Rectangle {
        id: floatingPill
        z: 30
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 20
        width: Math.min(860, Math.max(540, bar.width - 40))
        height: 82
        radius: 14
        color: Theme.blurDisabled ? "#ff0a0b0e" : Theme.theaterPill
        border.width: 1
        border.color: Theme.blurDisabled ? "#3effffff" : Theme.theaterPillBorder

        // Subtle optical top hairline
        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.leftMargin: 16; anchors.rightMargin: 16; anchors.topMargin: 1
            height: 1; color: "#22ffffff"
        }

        HoverHandler {
            id: pillHover
            onHoveredChanged: bar.barHovered = pillHover.hovered || moreHover.hovered
        }

        // Prevent clicks inside pill from toggling pause on background video stage
        MouseArea {
            anchors.fill: parent
            onClicked: function(m) { m.accepted = true }
            onWheel: function(w) { w.accepted = true }
        }

        Column {
            anchors.fill: parent
            anchors.leftMargin: 16
            anchors.rightMargin: 16
            anchors.topMargin: 10
            anchors.bottomMargin: 10
            spacing: 8

            // ROW 1A: LIVE TV Strip (replaces film scrubber automatically on IPTV)
            Item {
                visible: player.isLiveStream
                width: parent.width
                height: 22

                Row {
                    anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                    Rectangle {
                        height: 20; width: 54; radius: 6; color: "#c82822"
                        anchors.verticalCenter: parent.verticalCenter
                        Text { anchors.centerIn: parent; text: "● LIVE"; color: "#ffffff"; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold }
                    }
                    Text {
                        text: player.mediaTitle + (player.queueCount > 1 ? ("  (" + (player.queueIndex + 1) + "/" + player.queueCount + ")") : "")
                        color: "#f5f6f8"; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.Medium
                        width: Math.max(80, parent.parent.width - 296)
                        elide: Text.ElideRight
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }

                Row {
                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 4
                    IconButton { iconName: "prev"; label: "上一台"; compact: true; buttonHeight: 24; onDarkSurface: true; onClicked: player.playPrevInQueue() }
                    IconButton { iconName: "next"; label: "下一台"; compact: true; buttonHeight: 24; onDarkSurface: true; onClicked: player.playNextInQueue() }
                    IconButton { iconName: "list"; label: "频道"; compact: true; buttonHeight: 24; onDarkSurface: true; active: bar.activeDrawer === "channels"; onClicked: bar.toggleChannelsDrawer() }
                }
            }

            // ROW 1B: Optical Frame Ruler Scrubber (Current | Chapter-Notched Track + Real Preview | Remaining/Total)
            Row {
                visible: !player.isLiveStream
                width: parent.width
                height: 22
                spacing: 12

                Text {
                    id: curTimeTxt
                    text: Theme.formatTime(bar.scrubbing ? (bar.scrubRatio * player.duration) : player.position)
                    color: "#e6e8ee"
                    font.family: Theme.fontMono
                    font.pixelSize: 11
                    width: Math.max(50, implicitWidth)
                    anchors.verticalCenter: parent.verticalCenter
                }

                Item {
                    id: trackArea
                    width: Math.max(120, parent.width - curTimeTxt.width - remTimeTxt.width - 24)
                    height: 20
                    anchors.verticalCenter: parent.verticalCenter

                    // Hover Frame Thumbnail + Time + Chapter Preview Bubble
                    Rectangle {
                        visible: (scrubMa.containsMouse || bar.scrubbing) && player.duration > 0
                        z: 40
                        readonly property real hoverSec: bar.hoverRatio * player.duration
                        readonly property bool thumbFresh: bar.previewThumbPath.length > 0 && bar.previewThumbTs >= 0
                            && Math.abs(bar.previewThumbTs - hoverSec) <= Math.max(5.0, player.duration * 0.04)
                        readonly property bool hasThumb: thumbFresh && !player.isAudioOnly
                        width: Math.min(284, hasThumb ? Math.max(168, previewTxt.width + 20) : (previewTxt.width + 18))
                        height: hasThumb ? 124 : 24
                        y: -height - 12
                        radius: 8
                        x: Math.min(Math.max(0, bar.hoverRatio * trackArea.width - width / 2), Math.max(0, trackArea.width - width))
                        color: "#f20d0f14"
                        border.width: 1; border.color: "#38ffffff"

                        Column {
                            anchors.centerIn: parent
                            spacing: 4
                            RoundedImage {
                                visible: parent.parent.hasThumb
                                width: 156; height: 88; radius: 5
                                source: bar.previewThumbPath.length > 0 ? ("file://" + bar.previewThumbPath) : ""
                                maxDecodeWidth: 240
                                anchors.horizontalCenter: parent.horizontalCenter
                            }
                            Text {
                                id: previewTxt
                                anchors.horizontalCenter: parent.horizontalCenter
                                width: Math.min(implicitWidth, 260)
                                horizontalAlignment: Text.AlignHCenter
                                elide: Text.ElideRight
                                text: {
                                    var t = bar.hoverRatio * player.duration
                                    var ch = bar.chapterNameAt(t)
                                    return ch.length > 0 ? (Theme.formatTime(t) + " · " + ch) : Theme.formatTime(t)
                                }
                                color: "#ffffff"
                                font.family: Theme.fontMono; font.pixelSize: 11
                            }
                        }
                    }

                    // Optical hairline rail (GPU Scale only — zero layout height reflow!)
                    Rectangle {
                        anchors.verticalCenter: parent.verticalCenter
                        width: parent.width
                        height: 3.5
                        radius: 2
                        color: "#2cffffff"
                        transform: Scale {
                            origin.y: 1.75
                            yScale: (scrubMa.containsMouse || bar.scrubbing) ? 1.45 : 0.85
                            Behavior on yScale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutQuint } }
                        }

                        Rectangle {
                            height: parent.height
                            radius: 2
                            width: {
                                var r = bar.scrubbing
                                      ? bar.scrubRatio
                                      : (player.duration > 0 ? Math.min(1.0, Math.max(0.0, player.position / player.duration)) : 0)
                                return parent.width * r
                            }
                            color: "#f5f4f0"
                        }

                        // Chapter notches
                        Repeater {
                            model: player.chapters.length > 1 ? player.chapters : 0
                            Rectangle {
                                required property int index
                                required property var modelData
                                visible: index > 0 && player.duration > 0
                                x: parent.width * Math.min(1.0, Math.max(0.0, (modelData.time || 0) / Math.max(0.1, player.duration)))
                                width: 2
                                height: parent.height
                                color: "#f0090a0c"
                            }
                        }
                    }

                    // Playhead knob
                    Rectangle {
                        visible: (scrubMa.containsMouse || bar.scrubbing) && player.duration > 0
                        x: {
                            var r = bar.scrubbing
                                  ? bar.scrubRatio
                                  : (player.duration > 0 ? Math.min(1.0, Math.max(0.0, player.position / player.duration)) : 0)
                            return trackArea.width * r - 5.5
                        }
                        anchors.verticalCenter: parent.verticalCenter
                        width: 11; height: 11; radius: 5.5
                        color: "#ffffff"
                    }

                    MouseArea {
                        id: scrubMa
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onPressed: function(mouse) {
                            if (player.duration <= 0) return
                            scrubHoldTimer.stop()
                            var r = Math.min(1.0, Math.max(0.0, mouse.x / Math.max(1, width)))
                            bar.scrubbing = true
                            bar.scrubRatio = r
                            bar.hoverRatio = r
                            bar.queueSeek(r * player.duration)
                        }
                        onPositionChanged: function(mouse) {
                            var r = Math.min(1.0, Math.max(0.0, mouse.x / Math.max(1, width)))
                            bar.hoverRatio = r
                            previewDebounce.restart()
                            if (pressed && player.duration > 0) {
                                bar.scrubRatio = r
                                bar.queueSeek(r * player.duration)
                            }
                        }
                        onExited: previewDebounce.stop()
                        onReleased: function(mouse) {
                            if (bar.scrubbing && player.duration > 0) {
                                var r = Math.min(1.0, Math.max(0.0, mouse.x / Math.max(1, width)))
                                bar.scrubRatio = r
                                seekThrottle.stop()
                                bar.pendingSeekSec = -1
                                player.seekAbsolute(r * player.duration)
                                scrubHoldTimer.restart()
                            } else {
                                bar.scrubbing = false
                            }
                        }
                    }
                }

                // Clickable Remaining Time <-> Total Duration Toggle
                Text {
                    id: remTimeTxt
                    text: bar.showTotalTime
                          ? Theme.formatTime(player.duration)
                          : Theme.formatRemaining(bar.scrubbing ? (bar.scrubRatio * player.duration) : player.position, player.duration)
                    color: timeToggleMa.containsMouse ? "#ffffff" : "#9aa2b1"
                    font.family: Theme.fontMono
                    font.pixelSize: 11
                    horizontalAlignment: Text.AlignRight
                    width: Math.max(56, implicitWidth)
                    anchors.verticalCenter: parent.verticalCenter
                    MouseArea {
                        id: timeToggleMa
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: bar.showTotalTime = !bar.showTotalTime
                    }
                }
            }

            // ROW 2: Disciplined 3-Zone Controls (Transport + Volume | Chapter/Spec | 5 Core Keys)
            Item {
                width: parent.width
                height: 32

                // Left: Transport + Volume
                Row {
                    id: leftCluster
                    anchors.left: parent.left
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 4

                    IconButton {
                        iconName: "prev"; compact: true; buttonHeight: 28; onDarkSurface: true
                        tooltip: player.isLiveStream ? "上一频道" : (player.chapters.length > 1 ? "上一章节" : (player.queueCount > 1 ? "上一项" : "后退 30 秒"))
                        onClicked: {
                            if (player.isLiveStream) player.playPrevInQueue()
                            else if (player.chapters.length > 1) player.prevChapter()
                            else if (!player.playPrevInQueue()) player.seekRelative(-30)
                        }
                    }
                    IconButton { visible: !player.isLiveStream; iconName: "back10"; compact: true; buttonHeight: 28; onDarkSurface: true; tooltip: "后退 " + player.seekStepSec + " 秒"; onClicked: player.seekRelative(-player.seekStepSec) }

                    // Pure-white circular Play/Pause centerpiece
                    Rectangle {
                        id: playPauseBtn
                        width: 30; height: 30; radius: 15
                        color: ppMa.containsMouse ? "#ffffff" : "#f0efe9"
                        border.width: playPauseBtn.activeFocus ? 2 : 0
                        border.color: "#60a5fa"
                        activeFocusOnTab: true
                        Accessible.role: Accessible.Button
                        Accessible.name: player.paused ? "播放" : "暂停"
                        Keys.onReturnPressed: player.togglePause()
                        Keys.onSpacePressed: player.togglePause()
                        scale: (ppMa.pressed && !Theme.reducedMotion) ? 0.92 : 1.0
                        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                        anchors.verticalCenter: parent.verticalCenter
                        VectorIcon {
                            anchors.centerIn: parent
                            name: player.paused ? "play" : "pause"
                            size: 12
                            color: "#090a0c"
                        }
                        MouseArea {
                            id: ppMa
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: player.togglePause()
                        }
                    }

                    IconButton { visible: !player.isLiveStream; iconName: "fwd10"; compact: true; buttonHeight: 28; onDarkSurface: true; tooltip: "前进 " + player.seekStepSec + " 秒"; onClicked: player.seekRelative(player.seekStepSec) }
                    IconButton {
                        iconName: "next"; compact: true; buttonHeight: 28; onDarkSurface: true
                        tooltip: player.isLiveStream ? "下一频道" : (player.chapters.length > 1 ? "下一章节" : (player.queueCount > 1 ? "下一项" : "前进 30 秒"))
                        onClicked: {
                            if (player.isLiveStream) player.playNextInQueue()
                            else if (player.chapters.length > 1) player.nextChapter()
                            else if (!player.playNextInQueue()) player.seekRelative(30)
                        }
                    }

                    // Quiet hairline divider
                    Rectangle { width: 1; height: 14; color: "#22ffffff"; anchors.verticalCenter: parent.verticalCenter }

                    // Volume inline control (0..150% with 100% unity notch)
                    Item {
                        width: 118; height: 28
                        anchors.verticalCenter: parent.verticalCenter
                        Row {
                            anchors.fill: parent; anchors.leftMargin: 4; spacing: 6
                            VectorIcon {
                                name: (player.muted || player.volume <= 0) ? "mute" : "volume"
                                size: 14
                                color: (player.muted || player.volume <= 0) ? "#808794" : "#e6e8ee"
                                anchors.verticalCenter: parent.verticalCenter
                                MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: player.setMuted(!player.muted) }
                            }
                            Item {
                                width: 62; height: 18; anchors.verticalCenter: parent.verticalCenter
                                Rectangle {
                                    anchors.verticalCenter: parent.verticalCenter
                                    width: parent.width; height: 3; radius: 1.5; color: "#36ffffff"
                                    Rectangle { x: parent.width * (100.0 / 150.0); y: -1.5; width: 1.5; height: 6; radius: 1; color: "#78ffffff" }
                                    Rectangle {
                                        height: parent.height; radius: 1.5
                                        width: parent.width * (player.muted ? 0 : Math.min(1.0, Math.max(0.0, player.volume / 150.0)))
                                        color: player.volume > 100 ? "#60a5fa" : "#f5f4f0"
                                    }
                                }
                                MouseArea {
                                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                    onPressed: function(mouse) { if (player.muted) player.setMuted(false); player.setVolume((mouse.x / Math.max(1, width)) * 150.0) }
                                    onPositionChanged: function(mouse) { if (pressed) { if (player.muted) player.setMuted(false); player.setVolume((mouse.x / Math.max(1, width)) * 150.0) } }
                                }
                            }
                            Text {
                                text: player.muted ? "静音" : (Math.round(player.volume) + "%")
                                color: player.volume > 100 ? "#93c5fd" : "#9aa2b1"
                                font.family: Theme.fontMono; font.pixelSize: 10
                                width: 28; horizontalAlignment: Text.AlignRight
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }
                    }
                }

                // Center: Quiet Chapter Title or Live Decode Telemetry
                Text {
                    anchors.left: leftCluster.right
                    anchors.right: rightCluster.left
                    anchors.leftMargin: 12
                    anchors.rightMargin: 12
                    anchors.verticalCenter: parent.verticalCenter
                    horizontalAlignment: Text.AlignHCenter
                    elide: Text.ElideRight
                    text: {
                        if (player.chapters.length > 0 && player.chapterTitle && player.chapterTitle.length > 0) {
                            return player.chapterTitle
                        }
                        if (player.isAudioOnly) {
                            var aParts = []
                            if (player.mediaInfo.audioCodec) aParts.push(player.mediaInfo.audioCodec.toUpperCase())
                            if ((player.mediaInfo.audioSampleRate || 0) > 0) aParts.push(((player.mediaInfo.audioSampleRate || 0) / 1000.0).toFixed(1) + " kHz")
                            if ((player.mediaInfo.audioBitDepth || 0) > 0) aParts.push(player.mediaInfo.audioBitDepth + "-bit")
                            if ((player.mediaInfo.audioBitrateKbps || 0) > 1) aParts.push(Math.round(player.mediaInfo.audioBitrateKbps) + " kbps")
                            return aParts.length > 0 ? aParts.join(" · ") : "Hi-Res Audio"
                        }
                        if ((player.mediaInfo.width || 0) > 0) {
                            var parts = [player.mediaInfo.width + "×" + player.mediaInfo.height, player.hwdecActive || "software"]
                            if (player.chapters.length > 0 && player.chapterIndex >= 0) {
                                parts.unshift("第 " + (player.chapterIndex + 1) + "/" + player.chapters.length + " 章")
                            } else if (player.videoBitrateKbps > 0.1) {
                                var est = !!(player.liveStats.bitrateEstimated || player.mediaInfo.bitrateEstimated)
                                var brStr = player.videoBitrateKbps >= 1000.0
                                            ? ((player.videoBitrateKbps / 1000.0).toFixed(1) + " Mbps")
                                            : (Math.round(player.videoBitrateKbps) + " kbps")
                                parts.push((est ? "~" : "") + brStr)
                            } else if ((player.mediaInfo.avgVideoBitrateKbps || 0) > 0.1) {
                                var avgK = player.mediaInfo.avgVideoBitrateKbps
                                parts.push("~" + (avgK >= 1000.0 ? ((avgK / 1000.0).toFixed(1) + " Mbps") : (Math.round(avgK) + " kbps")))
                            }
                            return parts.join(" · ")
                        }
                        return ""
                    }
                    color: "#8f96a6"
                    font.family: Theme.fontMono
                    font.pixelSize: 11
                }

                // Right: 5 Disciplined Core Controls (画质着色器 · 字幕 · 音轨/章节 · 更多 · 全屏)
                Row {
                    id: rightCluster
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 4

                    // Speed badge shown quietly ONLY when != 1.0x
                    IconButton {
                        visible: !player.isLiveStream && Math.abs(player.speed - 1.0) > 0.01
                        label: Theme.formatSpeed(player.speed)
                        compact: true; buttonHeight: 28; onDarkSurface: true; active: true
                        tooltip: "当前倍速（点击恢复 1.0×）"
                        onClicked: player.setSpeed(1.0)
                    }

                    IconButton {
                        visible: !player.isAudioOnly
                        iconName: "sparkles"
                        compact: true; buttonHeight: 28; onDarkSurface: true
                        active: player.hasActiveEnhancement || player.hdrAnalysisMode > 0
                                || player.shaderPreset !== "none" || player.interpolationMode !== "off"
                                || bar.activeDrawer === "hdr"
                        tooltip: "画质 · 超分 · 补帧"
                        shortcutHint: "H"
                        onClicked: bar.toggleHdrDrawer()
                    }

                    IconButton {
                        visible: !player.isAudioOnly
                        iconName: "subtitles"
                        compact: true; buttonHeight: 28; onDarkSurface: true
                        active: bar.activeDrawer === "subtitle"
                        tooltip: "字幕与双语样式"
                        onClicked: bar.toggleSubDrawer()
                    }

                    IconButton {
                        iconName: "audio"
                        compact: true; buttonHeight: 28; onDarkSurface: true
                        active: bar.activeDrawer === "audio"
                        tooltip: "音轨 · 画面 · 章节"
                        onClicked: bar.toggleAudioDrawer()
                    }

                    IconButton {
                        iconName: "more"
                        compact: true; buttonHeight: 28; onDarkSurface: true
                        active: bar.moreMenuOpen || bar.activeDrawer === "info" || bar.activeDrawer === "queue"
                        tooltip: "更多工具（倍速 · 截图 · 票根 · 示波器）"
                        onClicked: bar.moreMenuOpen = !bar.moreMenuOpen
                    }

                    Rectangle { width: 1; height: 14; color: "#22ffffff"; anchors.verticalCenter: parent.verticalCenter }

                    IconButton {
                        iconName: "fullscreen"
                        compact: true; buttonHeight: 28; onDarkSurface: true
                        tooltip: bar.fullscreenMode ? "退出全屏" : "全屏播放"
                        shortcutHint: "F"
                        onClicked: bar.toggleFullscreen()
                    }
                }
            }
        }
    }
}
