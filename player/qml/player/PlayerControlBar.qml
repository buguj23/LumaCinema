pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// LumaCinema — Floating Cinema Control Pill
// - Single-layer darkroom obsidian surface with no live backdrop blur in the control bar itself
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

    // Scrubbing preview & target-confirmed seek state (P2-07)
    property bool scrubbing: false
    property real scrubRatio: 0.0
    property real hoverRatio: 0.0
    property real pendingSeekSec: -1
    property real lastSentSeekSec: -1
    property real releaseSeekTargetSec: -1
    property bool showSeekSpinner: false
    property bool showTotalTime: false
    property string previewThumbPath: ""
    property real previewThumbTs: -1
    property string previewMediaPath: ""

    // Chromatic Timeline: pull film Color DNA / 96-slice Movie Barcode for the active media path
    readonly property var filmColorDna: {
        var cur = Player.currentPath || ""
        if (cur.length > 0 && Hub) {
            // 1. Check tickets first (contains full 96-slice Oklab Movie Barcode!)
            let tks = Hub.tickets || []
            for (let i = 0; i < tks.length; ++i) {
                if (tks[i] && tks[i].path === cur && tks[i].barcode && tks[i].barcode.length >= 4) {
                    return tks[i].barcode
                }
            }
            // 2. Check Frame Scrapbook stills for this film (5-color Oklab palettes!)
            let scraps = Hub.scrapbookFrames || []
            for (let s = 0; s < scraps.length; ++s) {
                if (scraps[s] && scraps[s].mediaPath === cur && scraps[s].palette && scraps[s].palette.length >= 2) {
                    return scraps[s].palette
                }
            }
            // 3. Fall back to library item ambient accentColor (synthesizes a rich darkroom tonal ramp)
            let lib = Hub.allLibraryItems || Hub.libraryItems || []
            for (let j = 0; j < lib.length; ++j) {
                if (lib[j] && lib[j].path === cur && lib[j].accentColor && /^#[0-9a-fA-F]{6}$/.test(lib[j].accentColor)) {
                    let c = Qt.color(lib[j].accentColor)
                    return [
                        Qt.darker(c, 1.55).toString(),
                        c.toString(),
                        Qt.lighter(c, 1.25).toString(),
                        Qt.darker(c, 1.25).toString()
                    ]
                }
            }
        }
        return []
    }

    function dnaColorAt(ratio) {
        var dna = filmColorDna
        if (!dna || dna.length === 0) return "#d99a26"
        var idx = Math.min(dna.length - 1, Math.max(0, Math.floor(ratio * dna.length)))
        return String(dna[idx] || "#d99a26")
    }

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
            if ((scrubMa.containsMouse || bar.scrubbing) && Player.hasMedia && !Player.isLiveStream && !Player.isAudioOnly && Player.duration > 1) {
                bar.previewMediaPath = Player.currentPath
                Hub.requestFramePreview(Player.currentPath, bar.hoverRatio * Player.duration)
            }
        }
    }

    Connections {
        target: Hub
        function onFramePreviewReady(imgPath, ts) {
            if (Player.currentPath === bar.previewMediaPath) {
                bar.previewThumbPath = imgPath
                bar.previewThumbTs = ts
            }
        }
    }

    Connections {
        target: Player
        function onMediaStateChanged() {
            if (Player.currentPath !== bar.previewMediaPath) {
                bar.previewThumbPath = ""
                bar.previewThumbTs = -1
                bar.previewMediaPath = Player.currentPath
                bar.scrubbing = false
                bar.releaseSeekTargetSec = -1
                bar.showSeekSpinner = false
                seekSpinnerDelay.stop()
                scrubHoldTimer.stop()
            }
        }
        function onSeekPendingChanged() {
            if (Player.seekPending) {
                seekSpinnerDelay.restart()
            } else {
                seekSpinnerDelay.stop()
                bar.showSeekSpinner = false
                bar.checkScrubReleaseArrival()
            }
        }
    }

    Connections {
        target: Player
        enabled: bar.scrubbing && bar.releaseSeekTargetSec >= 0
        function onPositionChanged() {
            bar.checkScrubReleaseArrival()
        }
    }

    function checkScrubReleaseArrival() {
        if (!scrubMa.pressed && bar.scrubbing && bar.releaseSeekTargetSec >= 0) {
            if (!Player.seekPending && Math.abs(Player.position - bar.releaseSeekTargetSec) <= 1.5) {
                scrubHoldTimer.stop()
                bar.releaseSeekTargetSec = -1
                bar.scrubbing = false
            }
        }
    }

    // Delayed seeking indicator (>120ms) so fast local SSD seeks never flash a spinner (P2-07)
    Timer {
        id: seekSpinnerDelay
        interval: 120
        repeat: false
        onTriggered: if (Player.seekPending) bar.showSeekSpinner = true
    }

    // Generous 2.0s fallback guard (replaces blind 180ms rebound timer!)
    Timer {
        id: scrubHoldTimer
        interval: 2000
        repeat: false
        onTriggered: {
            bar.releaseSeekTargetSec = -1
            bar.scrubbing = false
        }
    }

    Timer {
        id: seekThrottle
        interval: 60
        repeat: false
        onTriggered: {
            if (bar.pendingSeekSec >= 0) {
                bar.lastSentSeekSec = bar.pendingSeekSec
                Player.seekAbsolute(bar.pendingSeekSec)
                bar.pendingSeekSec = -1
            }
        }
    }

    function queueSeek(sec) {
        // P2-07: On remote HTTP/WebDAV streams, do NOT fire 60ms live seek bursts during drag
        // (avoids canceling/re-downloading overlapping Range chunks; seek once cleanly on release).
        if (Player.isRemoteMedia) {
            return
        }
        pendingSeekSec = sec
        if (!seekThrottle.running) {
            lastSentSeekSec = sec
            Player.seekAbsolute(sec)
            pendingSeekSec = -1
            seekThrottle.start()
        }
    }

    function chapterNameAt(sec) {
        if (!Player.chapters || Player.chapters.length === 0) return ""
        var title = ""
        for (let i = 0; i < Player.chapters.length; ++i) {
            let ch = Player.chapters[i]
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
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: morePopover.isOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }
        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: morePopover.isOpen ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }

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
                visible: !Player.isLiveStream
                width: parent.width; spacing: 5
                Item {
                    width: parent.width; height: 18
                    Text { anchors.left: parent.left; text: "播放倍速"; color: "#a9afb9"; font.pixelSize: 11 }
                    Text { anchors.right: parent.right; text: Theme.formatSpeed(Player.speed); color: "#f5f6f8"; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.DemiBold }
                }
                Row {
                    width: parent.width; spacing: 4
                    Repeater {
                        model: [0.75, 1.0, 1.25, 1.5, 2.0]
                        Rectangle {
                            id: speedChip
                            required property real modelData
                            readonly property bool sel: Math.round(Player.speed * 100) === Math.round(speedChip.modelData * 100)
                            width: Math.floor((parent.width - 16) / 5); height: 26; radius: 6
                            color: sel ? "#f5f4f0" : (spMa.containsMouse ? "#24ffffff" : "#14ffffff")
                            Text {
                                anchors.centerIn: parent
                                text: Theme.formatSpeed(speedChip.modelData)
                                color: speedChip.sel ? "#090a0c" : "#d8dce4"
                                font.family: Theme.fontMono; font.pixelSize: 10; font.weight: speedChip.sel ? Font.Bold : Font.Normal
                            }
                            MouseArea {
                                id: spMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: Player.setSpeed(speedChip.modelData)
                            }
                        }
                    }
                }
                Rectangle { width: parent.width; height: 1; color: "#1cffffff" }
            }

            IconButton {
                visible: !Player.isAudioOnly
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "split"; active: Player.abSplitEnabled
                label: Player.abSplitEnabled ? "关闭 A/B 对比 (B)" : "A/B 前后分屏对比 (B)"
                onClicked: { Player.setAbSplitEnabled(!Player.abSplitEnabled); bar.moreMenuOpen = false }
            }
            IconButton {
                visible: !Player.isAudioOnly
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "scope"; active: Player.hdrAnalysisMode > 0
                label: "HDR 示波器 / 斑马纹 (G)"
                onClicked: { Player.setHdrAnalysisMode((Player.hdrAnalysisMode + 1) % 4); bar.moreMenuOpen = false }
            }
            IconButton {
                visible: !Player.isAudioOnly
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "camera"; label: "异步高清截图 (S)"
                onClicked: { Player.takeScreenshot(""); bar.moreMenuOpen = false }
            }
            IconButton {
                visible: Player.hasMedia && !Player.isAudioOnly && !Player.isLiveStream && Player.currentPath.indexOf("://") < 0
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "gallery"; label: "截取当前帧设为展示封面"
                onClicked: { Hub.captureStillAsCover(Player.currentPath, Player.position); bar.moreMenuOpen = false }
            }
            IconButton {
                visible: !Player.isAudioOnly && !Player.isLiveStream
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "ticket"; label: "生成纪念观影票根"
                onClicked: { bar.moreMenuOpen = false; bar.generateTicket() }
            }
            IconButton {
                visible: !Player.isLiveStream && Player.queueCount > 1
                width: parent.width; fullWidth: true; compact: true; onDarkSurface: true
                iconName: "list"; active: bar.activeDrawer === "queue"
                label: "播放队列 (" + (Player.queueIndex + 1) + "/" + Player.queueCount + ") (P)"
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
                visible: Player.isLiveStream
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
                        text: Player.mediaTitle + (Player.queueCount > 1 ? ("  (" + (Player.queueIndex + 1) + "/" + Player.queueCount + ")") : "")
                        color: "#f5f6f8"; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.Medium
                        width: Math.max(80, parent.parent.width - 296)
                        elide: Text.ElideRight
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }

                Row {
                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 4
                    IconButton { iconName: "prev"; label: "上一台"; compact: true; buttonHeight: 24; onDarkSurface: true; onClicked: Player.playPrevInQueue() }
                    IconButton { iconName: "next"; label: "下一台"; compact: true; buttonHeight: 24; onDarkSurface: true; onClicked: Player.playNextInQueue() }
                    IconButton { iconName: "list"; label: "频道"; compact: true; buttonHeight: 24; onDarkSurface: true; active: bar.activeDrawer === "channels"; onClicked: bar.toggleChannelsDrawer() }
                }
            }

            // ROW 1B: Optical Frame Ruler Scrubber (Current | Chapter-Notched Track + Real Preview | Remaining/Total)
            Row {
                visible: !Player.isLiveStream
                width: parent.width
                height: 22
                spacing: 12

                Text {
                    id: curTimeTxt
                    text: !bar.visible
                          ? ""
                          : (Theme.formatTime(bar.scrubbing ? (bar.scrubRatio * Player.duration) : Player.positionSeconds)
                             + (bar.showSeekSpinner ? " · 缓冲中" : ""))
                    color: bar.showSeekSpinner ? Theme.accent : "#e6e8ee"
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
                        id: previewBubble
                        visible: (scrubMa.containsMouse || bar.scrubbing) && Player.duration > 0
                        z: 40
                        readonly property real hoverSec: bar.hoverRatio * Player.duration
                        readonly property bool thumbFresh: bar.previewThumbPath.length > 0 && bar.previewThumbTs >= 0
                            && Math.abs(bar.previewThumbTs - hoverSec) <= Math.max(5.0, Player.duration * 0.04)
                        readonly property bool hasThumb: thumbFresh && !Player.isAudioOnly
                        width: Math.min(284, hasThumb ? Math.max(168, previewTxt.width + 20) : (previewTxt.width + 18))
                        height: hasThumb ? 124 : 24
                        y: -height - 12
                        radius: 8
                        x: Math.min(Math.max(0, bar.hoverRatio * trackArea.width - width / 2), Math.max(0, trackArea.width - width))
                        color: "#f40b0c10"
                        border.width: 1.5
                        border.color: bar.filmColorDna.length > 0 ? Qt.lighter(bar.dnaColorAt(bar.hoverRatio), 1.25) : "#44ffffff"
                        Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }

                        // Subtle accent top glow matching hovered film Color DNA
                        Rectangle {
                            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                            anchors.leftMargin: 10; anchors.rightMargin: 10; anchors.topMargin: 1
                            height: 1.5; radius: 1
                            color: bar.dnaColorAt(bar.hoverRatio)
                            opacity: 0.8
                        }

                        Column {
                            anchors.centerIn: parent
                            spacing: 4
                            RoundedImage {
                                visible: previewBubble.hasThumb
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
                                    var t = bar.hoverRatio * Player.duration
                                    var ch = bar.chapterNameAt(t)
                                    return ch.length > 0 ? (Theme.formatTime(t) + " · " + ch) : Theme.formatTime(t)
                                }
                                color: "#ffffff"
                                font.family: Theme.fontMono; font.pixelSize: 11
                            }
                        }
                    }

                    // Chromatic Timeline Rail: quiet 3px hairline when idle, expands smoothly via GPU Scale.yScale!
                    Item {
                        id: timelineRail
                        anchors.verticalCenter: parent.verticalCenter
                        width: parent.width
                        readonly property bool expanded: scrubMa.containsMouse || bar.scrubbing
                        readonly property real progressRatio: !bar.visible
                                ? 0.0
                                : (bar.scrubbing
                                   ? bar.scrubRatio
                                   : (Player.duration > 0 ? Math.min(1.0, Math.max(0.0, Player.position / Player.duration)) : 0))
                        height: bar.filmColorDna.length > 0 ? 11 : 6
                        transform: Scale {
                            origin.x: timelineRail.width * 0.5
                            origin.y: timelineRail.height * 0.5
                            yScale: timelineRail.expanded ? 1.0 : (3.0 / Math.max(3.0, timelineRail.height))
                            Behavior on yScale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFeedback; easing.type: Theme.easeOutEmphasized } }
                        }

                        Rectangle {
                            anchors.fill: parent
                            radius: height * 0.5
                            color: "#2cffffff"
                            clip: true

                            // Continuous Movie Color DNA spectrum strip (fixed-height 11px Canvas; repaints only on data/theme changes)
                            Canvas {
                                id: dnaCanvas
                                width: parent.width
                                height: 11
                                anchors.verticalCenter: parent.verticalCenter
                                visible: bar.filmColorDna.length > 0
                                opacity: timelineRail.expanded ? 0.96 : 0.28
                                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 180 } }
                                onWidthChanged: if (visible) requestPaint()
                                Connections {
                                    target: bar
                                    function onFilmColorDnaChanged() { dnaCanvas.requestPaint() }
                                }
                                onPaint: {
                                    var ctx = getContext("2d")
                                    ctx.clearRect(0, 0, width, height)
                                    var dna = bar.filmColorDna
                                    if (!dna || dna.length === 0 || width <= 0) return
                                    var grad = ctx.createLinearGradient(0, 0, width, 0)
                                    var n = dna.length
                                    for (let i = 0; i < n; ++i) {
                                        let stop = n === 1 ? 0.0 : (i / (n - 1))
                                        grad.addColorStop(stop, String(dna[i]))
                                    }
                                    ctx.fillStyle = grad
                                    ctx.fillRect(0, 0, width, height)
                                }
                            }

                            // Fallback solid optical progress fill when film has no Color DNA yet
                            Rectangle {
                                visible: bar.filmColorDna.length === 0
                                height: parent.height
                                radius: parent.radius
                                width: parent.width * timelineRail.progressRatio
                                color: "#f5f4f0"
                            }

                            // When Color DNA is visible, softly dim the unplayed future portion so current progress reads immediately
                            Rectangle {
                                visible: bar.filmColorDna.length > 0
                                x: parent.width * timelineRail.progressRatio
                                width: Math.max(0, parent.width - x)
                                height: parent.height
                                color: timelineRail.expanded ? "#6e06070a" : "#b806070a"
                            }

                            // Luminous top rim on played portion
                            Rectangle {
                                height: 1.5
                                width: parent.width * timelineRail.progressRatio
                                color: "#99ffffff"
                            }

                            // Chapter notches
                            Repeater {
                                model: Player.chapters.length > 1 ? Player.chapters : 0
                                Rectangle {
                                    required property int index
                                    required property var modelData
                                    visible: index > 0 && Player.duration > 0
                                    x: parent.width * Math.min(1.0, Math.max(0.0, (modelData.time || 0) / Math.max(0.1, Player.duration)))
                                    width: 1.5
                                    height: parent.height
                                    color: "#e606070a"
                                }
                            }
                        }
                    }

                    // Precision Optical Playhead Needle
                    Rectangle {
                        visible: (scrubMa.containsMouse || bar.scrubbing) && Player.duration > 0
                        x: trackArea.width * timelineRail.progressRatio - width * 0.5
                        anchors.verticalCenter: parent.verticalCenter
                        width: bar.filmColorDna.length > 0 ? 3 : 11
                        height: bar.filmColorDna.length > 0 ? 15 : 11
                        radius: bar.filmColorDna.length > 0 ? 1.5 : 5.5
                        color: "#ffffff"
                        border.width: bar.filmColorDna.length > 0 ? 0.5 : 0
                        border.color: "#88000000"
                    }

                    MouseArea {
                        id: scrubMa
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onPressed: function(mouse) {
                            if (Player.duration <= 0) return
                            scrubHoldTimer.stop()
                            bar.releaseSeekTargetSec = -1
                            var r = Math.min(1.0, Math.max(0.0, mouse.x / Math.max(1, width)))
                            bar.scrubbing = true
                            bar.scrubRatio = r
                            bar.hoverRatio = r
                            bar.queueSeek(r * Player.duration)
                        }
                        onPositionChanged: function(mouse) {
                            var r = Math.min(1.0, Math.max(0.0, mouse.x / Math.max(1, width)))
                            bar.hoverRatio = r
                            previewDebounce.restart()
                            if (pressed && Player.duration > 0) {
                                bar.scrubRatio = r
                                bar.queueSeek(r * Player.duration)
                            }
                        }
                        onExited: previewDebounce.stop()
                        onReleased: function(mouse) {
                            if (bar.scrubbing && Player.duration > 0) {
                                let r = Math.min(1.0, Math.max(0.0, mouse.x / Math.max(1, width)))
                                bar.scrubRatio = r
                                seekThrottle.stop()
                                bar.pendingSeekSec = -1
                                let targetSec = r * Player.duration
                                bar.releaseSeekTargetSec = targetSec
                                if (Player.isRemoteMedia || bar.lastSentSeekSec < 0 || Math.abs(targetSec - bar.lastSentSeekSec) > 0.15) {
                                    bar.lastSentSeekSec = targetSec
                                    Player.seekAbsolute(targetSec)
                                }
                                scrubHoldTimer.restart()
                            } else {
                                bar.releaseSeekTargetSec = -1
                                bar.scrubbing = false
                            }
                        }
                    }
                }

                // Clickable Remaining Time <-> Total Duration Toggle
                Text {
                    id: remTimeTxt
                    text: !bar.visible
                          ? ""
                          : (bar.showTotalTime
                             ? Theme.formatTime(Player.duration)
                             : Theme.formatRemaining(bar.scrubbing ? (bar.scrubRatio * Player.duration) : Player.positionSeconds, Player.duration))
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
                    readonly property bool singleSeekMode: !Player.isLiveStream && Player.chapters.length <= 1 && Player.queueCount <= 1
                    readonly property int largeSeekSec: Math.max(Player.seekStepSec * 3, 15)
                    readonly property bool prevQueueEnabled: Player.queueIndex > 0
                    readonly property bool nextQueueEnabled: Player.hasNextInQueue

                    IconButton {
                        iconName: leftCluster.singleSeekMode ? "back10" : "prev"
                        compact: true; buttonHeight: 28; onDarkSurface: true
                        enabled: Player.isLiveStream
                                 ? leftCluster.prevQueueEnabled
                                 : (Player.chapters.length > 1
                                    ? true
                                    : (Player.queueCount > 1 ? leftCluster.prevQueueEnabled : (Player.duration > 0)))
                        tooltip: Player.isLiveStream
                                 ? (leftCluster.prevQueueEnabled ? "上一频道" : "已是第一个频道")
                                 : (Player.chapters.length > 1
                                    ? "上一章节"
                                    : (Player.queueCount > 1
                                       ? (leftCluster.prevQueueEnabled ? "上一项" : "已是第一项")
                                       : ("大步后退 " + leftCluster.largeSeekSec + " 秒")))
                        onClicked: {
                            if (Player.isLiveStream) {
                                if (leftCluster.prevQueueEnabled) Player.playPrevInQueue()
                            } else if (Player.chapters.length > 1) {
                                Player.prevChapter()
                            } else if (Player.queueCount > 1) {
                                if (leftCluster.prevQueueEnabled) Player.playPrevInQueue()
                            } else {
                                Player.seekRelative(-leftCluster.largeSeekSec)
                            }
                        }
                    }
                    IconButton { visible: !Player.isLiveStream; iconName: "back10"; compact: true; buttonHeight: 28; onDarkSurface: true; tooltip: "后退 " + Player.seekStepSec + " 秒"; onClicked: Player.seekRelative(-Player.seekStepSec) }

                    // Pure-white circular Play/Pause centerpiece
                    Rectangle {
                        id: playPauseBtn
                        width: 30; height: 30; radius: 15
                        color: ppMa.containsMouse ? "#ffffff" : "#f0efe9"
                        border.width: playPauseBtn.activeFocus ? 2 : 0
                        border.color: "#60a5fa"
                        activeFocusOnTab: true
                        Accessible.role: Accessible.Button
                        Accessible.name: Player.paused ? "播放" : "暂停"
                        Keys.onReturnPressed: Player.togglePause()
                        Keys.onSpacePressed: Player.togglePause()
                        scale: (ppMa.pressed && !Theme.reducedMotion) ? 0.92 : 1.0
                        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                        anchors.verticalCenter: parent.verticalCenter
                        VectorIcon {
                            anchors.centerIn: parent
                            name: Player.paused ? "play" : "pause"
                            size: 12
                            color: "#090a0c"
                        }
                        MouseArea {
                            id: ppMa
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: Player.togglePause()
                        }
                    }

                    IconButton { visible: !Player.isLiveStream; iconName: "fwd10"; compact: true; buttonHeight: 28; onDarkSurface: true; tooltip: "前进 " + Player.seekStepSec + " 秒"; onClicked: Player.seekRelative(Player.seekStepSec) }
                    IconButton {
                        iconName: leftCluster.singleSeekMode ? "fwd10" : "next"
                        compact: true; buttonHeight: 28; onDarkSurface: true
                        enabled: Player.isLiveStream
                                 ? leftCluster.nextQueueEnabled
                                 : (Player.chapters.length > 1
                                    ? true
                                    : (Player.queueCount > 1 ? leftCluster.nextQueueEnabled : (Player.duration > 0)))
                        tooltip: Player.isLiveStream
                                 ? (leftCluster.nextQueueEnabled ? "下一频道" : "已是最后一个频道")
                                 : (Player.chapters.length > 1
                                    ? "下一章节"
                                    : (Player.queueCount > 1
                                       ? (leftCluster.nextQueueEnabled ? "下一项" : "已是最后一项")
                                       : ("大步前进 " + leftCluster.largeSeekSec + " 秒")))
                        onClicked: {
                            if (Player.isLiveStream) {
                                if (leftCluster.nextQueueEnabled) Player.playNextInQueue()
                            } else if (Player.chapters.length > 1) {
                                Player.nextChapter()
                            } else if (Player.queueCount > 1) {
                                if (leftCluster.nextQueueEnabled) Player.playNextInQueue()
                            } else {
                                Player.seekRelative(leftCluster.largeSeekSec)
                            }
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
                                name: (Player.muted || Player.volume <= 0) ? "mute" : "volume"
                                size: 14
                                color: (Player.muted || Player.volume <= 0) ? "#808794" : "#e6e8ee"
                                anchors.verticalCenter: parent.verticalCenter
                                MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: Player.setMuted(!Player.muted) }
                            }
                            Item {
                                id: volTrackWrap
                                width: 68; height: 22; anchors.verticalCenter: parent.verticalCenter
                                readonly property real volRatio: Player.muted ? 0 : Math.min(1.0, Math.max(0.0, Player.volume / 150.0))
                                Rectangle {
                                    anchors.verticalCenter: parent.verticalCenter
                                    width: parent.width; height: volMa.containsMouse || volMa.pressed ? 4 : 3
                                    radius: 2; color: "#36ffffff"
                                    Rectangle { x: parent.width * (100.0 / 150.0); y: -1.5; width: 1.5; height: 7; radius: 1; color: "#78ffffff" }
                                    Rectangle {
                                        height: parent.height; radius: 2
                                        width: parent.width * volTrackWrap.volRatio
                                        color: Player.volume > 100 ? "#60a5fa" : "#f5f4f0"
                                    }
                                }
                                // Tactile circular thumb knob (grows cleanly on hover/drag via GPU scale)
                                Rectangle {
                                    width: 11
                                    height: 11; radius: 5.5
                                    x: Math.max(0, Math.min(parent.width - width, parent.width * volTrackWrap.volRatio - width * 0.5))
                                    anchors.verticalCenter: parent.verticalCenter
                                    color: Player.volume > 100 ? "#93c5fd" : "#ffffff"
                                    opacity: (volMa.containsMouse || volMa.pressed) ? 1.0 : 0.82
                                    scale: (volMa.containsMouse || volMa.pressed) ? 1.0 : (7.0 / 11.0)
                                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast; easing.type: Theme.easeOut } }
                                    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }
                                }
                                MouseArea {
                                    id: volMa
                                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onPressed: function(mouse) { if (Player.muted) Player.setMuted(false); Player.setVolume((mouse.x / Math.max(1, width)) * 150.0) }
                                    onPositionChanged: function(mouse) { if (pressed) { if (Player.muted) Player.setMuted(false); Player.setVolume((mouse.x / Math.max(1, width)) * 150.0) } }
                                    onWheel: function(wheel) {
                                        if (Player.muted) Player.setMuted(false)
                                        var delta = wheel.angleDelta.y > 0 ? 5 : -5
                                        Player.setVolume(Math.max(0, Math.min(150, Player.volume + delta)))
                                        wheel.accepted = true
                                    }
                                }
                            }
                            Text {
                                text: Player.muted ? "静音" : (Math.round(Player.volume) + "%")
                                color: Player.volume > 100 ? "#93c5fd" : "#9aa2b1"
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
                        if (Player.chapters.length > 1 && Player.chapterTitle && Player.chapterTitle.length > 0) {
                            return Player.chapterTitle
                        }
                        if (Player.isAudioOnly) {
                            let aParts = []
                            if (Player.mediaInfo.audioCodec) aParts.push(Player.mediaInfo.audioCodec.toUpperCase())
                            if ((Player.mediaInfo.audioSampleRate || 0) > 0) aParts.push(((Player.mediaInfo.audioSampleRate || 0) / 1000.0).toFixed(1) + " kHz")
                            if ((Player.mediaInfo.audioBitDepth || 0) > 0) aParts.push(Player.mediaInfo.audioBitDepth + "-bit")
                            if ((Player.mediaInfo.audioBitrateKbps || 0) > 1) aParts.push(Math.round(Player.mediaInfo.audioBitrateKbps) + " kbps")
                            return aParts.length > 0 ? aParts.join(" · ") : "Hi-Res Audio"
                        }
                        if ((Player.mediaInfo.width || 0) > 0) {
                            let parts = [Player.mediaInfo.width + "×" + Player.mediaInfo.height, Player.hwdecDisplayLabel]
                            if (Player.chapters.length > 0 && Player.chapterIndex >= 0) {
                                parts.unshift("第 " + (Player.chapterIndex + 1) + "/" + Player.chapters.length + " 章")
                            } else if (Player.videoBitrateKbps > 0.1) {
                                let est = !!(Player.liveStats.bitrateEstimated || Player.mediaInfo.bitrateEstimated)
                                let brStr = Player.videoBitrateKbps >= 1000.0
                                            ? ((Player.videoBitrateKbps / 1000.0).toFixed(1) + " Mbps")
                                            : (Math.round(Player.videoBitrateKbps) + " kbps")
                                parts.push((est ? "~" : "") + brStr)
                            } else if ((Player.mediaInfo.avgVideoBitrateKbps || 0) > 0.1) {
                                let avgK = Player.mediaInfo.avgVideoBitrateKbps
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
                        visible: !Player.isLiveStream && Math.abs(Player.speed - 1.0) > 0.01
                        label: Theme.formatSpeed(Player.speed)
                        compact: true; buttonHeight: 28; onDarkSurface: true; active: true
                        tooltip: "当前倍速（点击恢复 1.0×）"
                        onClicked: Player.setSpeed(1.0)
                    }

                    IconButton {
                        visible: !Player.isAudioOnly
                        iconName: "sparkles"
                        compact: true; buttonHeight: 28; onDarkSurface: true
                        active: Player.hasActiveEnhancement || Player.hdrAnalysisMode > 0
                                || Player.shaderPreset !== "none" || Player.interpolationMode !== "off"
                                || bar.activeDrawer === "hdr"
                        tooltip: "画质 · 超分 · 补帧"
                        shortcutHint: "H"
                        onClicked: bar.toggleHdrDrawer()
                    }

                    IconButton {
                        visible: !Player.isAudioOnly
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
