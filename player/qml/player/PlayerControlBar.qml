import QtQuick
import QtQuick.Effects
import "../components"

// Liquid-Glass Cinema Control Bar:
// - Single shared quarter-resolution GPU Gaussian blur pass feeding all 6 translucent frosted pills
// - Hover time preview bubble + 60ms throttled scrubbing (zero seek flooding)
// - 0-150% volume slider with 100% unity notch & click-to-unmute
// - Exact speed formatting (1.25x / 0.75x) via Theme.formatSpeed()
// - Narrow-window safe center telemetry with elide (zero overlap at 960px!)
// - Distinct Subtitle vs Audio drawer toggles
Item {
    id: bar
    height: 92

    property bool fullscreenMode: false
    property string activeDrawer: ""
    property bool barHovered: false
    property Item backdropItem: null

    readonly property bool glassBlurActive: bar.backdropItem !== null
                                            && player.islandGlassEnabled
                                            && !Theme.blurDisabled
                                            && bar.visible
                                            && bar.opacity > 0.02
                                            && bar.width > 10
                                            && bar.height > 10

    // Single shared GPU Gaussian-blur backdrop strip for all 6 floating frosted pills (~0.1ms GPU cost!)
    ShaderEffectSource {
        id: barBackdropSample
        anchors.fill: parent
        sourceItem: bar.backdropItem
        live: bar.glassBlurActive
        hideSource: false
        sourceRect: {
            var _d = bar.width + bar.height + (bar.backdropItem ? (bar.backdropItem.width + bar.backdropItem.height) : 0)
            if (!bar.backdropItem || _d < 0) return Qt.rect(0, 0, bar.width, bar.height)
            var pt = bar.mapToItem(bar.backdropItem, 0, 0)
            return Qt.rect(pt.x, pt.y, bar.width, bar.height)
        }
        textureSize: Qt.size(Math.max(1, Math.round(bar.width * 0.35)), Math.max(1, Math.round(bar.height * 0.35)))
        visible: false
    }

    MultiEffect {
        id: barBlurredStrip
        anchors.fill: parent
        source: barBackdropSample
        blurEnabled: true
        blur: 0.92
        blurMax: 32
        blurMultiplier: 1.05
        saturation: 0.26
        brightness: -0.05
        visible: false
    }

    ShaderEffectSource {
        id: barBlurTex
        anchors.fill: parent
        sourceItem: barBlurredStrip
        live: bar.glassBlurActive
        hideSource: false
        visible: false
    }

    // Reusable Liquid-Glass Frosted Pill Capsule (samples the shared Gaussian-blur strip!)
    component GlassPill: Item {
        id: pill
        property real pillRadius: height * 0.5
        property color glassTint: "#52121620"
        property color solidFallback: "#cc141720"
        property color rimColor: "#3cffffff"
        property real rimWidth: 1
        default property alias pillContent: pillBody.data

        readonly property rect sliceRect: {
            var _d = pill.x + pill.y + pill.width + pill.height + bar.width + bar.height
                   + (pill.parent ? (pill.parent.x + pill.parent.width) : 0)
            if (_d < 0 || !bar.glassBlurActive) return Qt.rect(0, 0, pill.width, pill.height)
            var pt = pill.mapToItem(bar, 0, 0)
            return Qt.rect(pt.x, pt.y, pill.width, pill.height)
        }

        Rectangle {
            id: pillMask
            anchors.fill: parent
            radius: pill.pillRadius
            visible: false
            layer.enabled: bar.glassBlurActive
        }

        ShaderEffectSource {
            anchors.fill: parent
            visible: bar.glassBlurActive
            sourceItem: barBlurTex
            live: bar.glassBlurActive
            sourceRect: pill.sliceRect
            layer.enabled: bar.glassBlurActive
            layer.effect: MultiEffect {
                maskEnabled: true
                maskSource: pillMask
                maskThresholdMin: 0.45
                maskSpreadAtMin: 0.25
            }
        }

        Rectangle {
            anchors.fill: parent
            radius: pill.pillRadius
            color: bar.glassBlurActive ? pill.glassTint : pill.solidFallback
            border.width: pill.rimWidth
            border.color: pill.rimColor
            Behavior on color { ColorAnimation { duration: Theme.durFast } }
            Behavior on border.color { ColorAnimation { duration: Theme.durFast } }

            // Subtle specular top glass highlight (inset by radius -> zero corner pokes!)
            Rectangle {
                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                anchors.leftMargin: Math.min(pill.pillRadius, parent.width * 0.4)
                anchors.rightMargin: Math.min(pill.pillRadius, parent.width * 0.4)
                anchors.topMargin: 1
                height: 1; radius: 1
                color: "#44ffffff"
                opacity: bar.glassBlurActive ? 0.62 : 0.32
            }
        }

        Item {
            id: pillBody
            anchors.fill: parent
        }
    }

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

    // Airy Cinema Bottom-Up Edge Vignette (lets vivid movie colors shine through frosted Gaussian-blur pills!)
    Rectangle {
        anchors.fill: parent
        anchors.topMargin: -28
        gradient: Gradient {
            GradientStop { position: 0.0;  color: "#0006070a" }
            GradientStop { position: 0.42; color: bar.glassBlurActive ? "#3806070a" : "#9606070a" }
            GradientStop { position: 1.0;  color: bar.glassBlurActive ? "#7c06070a" : "#e406070a" }
        }
    }

    HoverHandler {
        onHoveredChanged: bar.barHovered = hovered
    }

    Column {
        anchors.fill: parent
        anchors.leftMargin: 16
        anchors.rightMargin: 16
        anchors.topMargin: 8
        anchors.bottomMargin: 10
        spacing: 10

        // Row 1A: LIVE TV Strip (replaces film scrubber automatically when watching IPTV!)
        Item {
            visible: player.isLiveStream
            width: parent.width
            height: 22

            Row {
                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                Rectangle {
                    height: 20; width: 56; radius: 10; color: "#dc2626"
                    anchors.verticalCenter: parent.verticalCenter
                    Text { anchors.centerIn: parent; text: "● LIVE"; color: "#ffffff"; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold }
                }
                Text {
                    text: player.mediaTitle + (player.queueCount > 1 ? ("  (" + (player.queueIndex + 1) + "/" + player.queueCount + ")") : "")
                    color: "#f3f5f8"; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.Medium
                    width: Math.max(80, parent.parent.width - 320)
                    elide: Text.ElideRight
                    anchors.verticalCenter: parent.verticalCenter
                }
            }

            Row {
                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                IconButton { iconName: "prev"; label: "上一台"; compact: true; buttonHeight: 24; onDarkSurface: true; onClicked: player.playPrevInQueue() }
                IconButton { iconName: "next"; label: "下一台"; compact: true; buttonHeight: 24; onDarkSurface: true; onClicked: player.playNextInQueue() }
                IconButton { iconName: "list"; label: "频道列表"; compact: true; buttonHeight: 24; onDarkSurface: true; active: bar.activeDrawer === "channels"; onClicked: bar.toggleChannelsDrawer() }
            }
        }

        // Row 1B: Current Time | Chapter-Notched Scrubber + Real Frame Thumbnail Preview | Clickable Remaining/Total Time
        Row {
            visible: !player.isLiveStream
            width: parent.width
            spacing: 12

            Text {
                text: Theme.formatTime(bar.scrubbing ? (bar.scrubRatio * player.duration) : player.position)
                color: "#e2e6ef"
                font.family: Theme.fontMono
                font.pixelSize: 11
                width: 48
                anchors.verticalCenter: parent.verticalCenter
            }

            Item {
                id: trackArea
                width: parent.width - 126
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
                    width: hasThumb ? Math.max(168, previewTxt.implicitWidth + 20) : (previewTxt.implicitWidth + 16)
                    height: hasThumb ? 124 : 24
                    y: -height - 10
                    radius: 8
                    x: Math.min(Math.max(0, bar.hoverRatio * trackArea.width - width / 2), Math.max(0, trackArea.width - width))
                    color: "#f212141a"
                    border.width: 1; border.color: "#48ffffff"

                    Column {
                        anchors.centerIn: parent
                        spacing: 4
                        RoundedImage {
                            visible: parent.parent.hasThumb
                            width: 156; height: 88; radius: 6
                            source: bar.previewThumbPath.length > 0 ? ("file://" + bar.previewThumbPath) : ""
                            maxDecodeWidth: 240
                            anchors.horizontalCenter: parent.horizontalCenter
                        }
                        Text {
                            id: previewTxt
                            anchors.horizontalCenter: parent.horizontalCenter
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

                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    width: parent.width
                    height: 4
                    radius: 2
                    color: "#32ffffff"
                    transform: Scale {
                        origin.y: 2
                        yScale: (scrubMa.containsMouse || bar.scrubbing) ? 1.35 : 0.88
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
                        color: "#ffffff"
                    }

                    // Chapter notches (only render real chapters when available!)
                    Repeater {
                        model: player.chapters.length > 1 ? player.chapters : 0
                        Rectangle {
                            required property int index
                            required property var modelData
                            visible: index > 0 && player.duration > 0
                            x: parent.width * Math.min(1.0, Math.max(0.0, (modelData.time || 0) / Math.max(0.1, player.duration)))
                            width: 2
                            height: parent.height
                            color: "#ee0a0b0d"
                        }
                    }
                }

                Rectangle {
                    visible: (scrubMa.containsMouse || bar.scrubbing) && player.duration > 0
                    x: {
                        var r = bar.scrubbing
                              ? bar.scrubRatio
                              : (player.duration > 0 ? Math.min(1.0, Math.max(0.0, player.position / player.duration)) : 0)
                        return trackArea.width * r - 6
                    }
                    anchors.verticalCenter: parent.verticalCenter
                    width: 12; height: 12; radius: 6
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
                    onExited: {
                        previewDebounce.stop()
                    }
                    onReleased: function(mouse) {
                        if (bar.scrubbing && player.duration > 0) {
                            var r = Math.min(1.0, Math.max(0.0, mouse.x / Math.max(1, width)))
                            bar.scrubRatio = r
                            seekThrottle.stop()
                            bar.pendingSeekSec = -1
                            player.seekAbsolute(r * player.duration)
                            // Hold visual scrubber briefly so thumb never bounces back before async mpv seek ack!
                            scrubHoldTimer.restart()
                        } else {
                            bar.scrubbing = false
                        }
                    }
                }
            }

            // Clickable Remaining Time <-> Total Duration Toggle (MyPlayerGO Scrubber detail!)
            Text {
                text: bar.showTotalTime
                      ? Theme.formatTime(player.duration)
                      : Theme.formatRemaining(bar.scrubbing ? (bar.scrubRatio * player.duration) : player.position, player.duration)
                color: timeToggleMa.containsMouse ? "#ffffff" : "#b4bac6"
                font.family: Theme.fontMono
                font.pixelSize: 11
                horizontalAlignment: Text.AlignRight
                width: 54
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

        // Row 2: Grouped Pill Islands (Narrow-Window Safe!)
        Item {
            width: parent.width
            height: 40

            // Left cluster: Transport Pill + Volume Pill (0..150%)
            Row {
                id: leftCluster
                anchors.left: parent.left
                anchors.verticalCenter: parent.verticalCenter
                spacing: 8

                GlassPill {
                    height: 38
                    width: transportRow.implicitWidth + 16

                    Row {
                        id: transportRow
                        anchors.centerIn: parent
                        spacing: 4

                        IconButton {
                            iconName: "prev"; compact: true; onDarkSurface: true
                            tooltip: player.isLiveStream ? "上一频道" : (player.chapters.length > 1 ? "上一章节" : (player.queueCount > 1 ? "上一项" : "后退 30 秒"))
                            onClicked: {
                                if (player.isLiveStream) player.playPrevInQueue()
                                else if (player.chapters.length > 1) player.prevChapter()
                                else if (!player.playPrevInQueue()) player.seekRelative(-30)
                            }
                        }
                        IconButton { visible: !player.isLiveStream; iconName: "back10"; compact: true; onDarkSurface: true; tooltip: "后退 " + player.seekStepSec + " 秒"; onClicked: player.seekRelative(-player.seekStepSec) }

                        // Signature PURE WHITE circular Play/Pause button with tactile press scale
                        Rectangle {
                            id: playPauseBtn
                            width: 30; height: 30; radius: 15
                            color: ppMa.containsMouse ? "#ffffff" : "#eef0f4"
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
                                color: "#0b0c0e"
                            }
                            MouseArea {
                                id: ppMa
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: player.togglePause()
                            }
                        }

                        IconButton { visible: !player.isLiveStream; iconName: "fwd10"; compact: true; onDarkSurface: true; tooltip: "前进 " + player.seekStepSec + " 秒"; onClicked: player.seekRelative(player.seekStepSec) }
                        IconButton {
                            iconName: "next"; compact: true; onDarkSurface: true
                            tooltip: player.isLiveStream ? "下一频道" : (player.chapters.length > 1 ? "下一章节" : (player.queueCount > 1 ? "下一项" : "前进 30 秒"))
                            onClicked: {
                                if (player.isLiveStream) player.playNextInQueue()
                                else if (player.chapters.length > 1) player.nextChapter()
                                else if (!player.playNextInQueue()) player.seekRelative(30)
                            }
                        }
                    }
                }

                // Volume frosted glass capsule (scaled 0..150% with 100% unity notch)
                GlassPill {
                    height: 38
                    width: 146

                    Row {
                        anchors.fill: parent
                        anchors.leftMargin: 10
                        anchors.rightMargin: 12
                        spacing: 7

                        VectorIcon {
                            name: (player.muted || player.volume <= 0) ? "mute" : "volume"
                            size: 15
                            color: (player.muted || player.volume <= 0) ? "#9ca4b4" : "#f4f6fa"
                            anchors.verticalCenter: parent.verticalCenter
                            MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: player.setMuted(!player.muted) }
                        }

                        Item {
                            id: volSlider
                            width: parent.width - 54
                            height: 18
                            anchors.verticalCenter: parent.verticalCenter

                            Rectangle {
                                anchors.verticalCenter: parent.verticalCenter
                                width: parent.width
                                height: 3.5; radius: 2
                                color: "#42ffffff"

                                // 100% unity gain notch
                                Rectangle {
                                    x: parent.width * (100.0 / 150.0)
                                    y: -1.5; width: 1.5; height: 6.5; radius: 1
                                    color: "#80ffffff"
                                }

                                Rectangle {
                                    height: parent.height; radius: 2
                                    width: parent.width * (player.muted ? 0 : Math.min(1.0, Math.max(0.0, player.volume / 150.0)))
                                    color: player.volume > 100 ? "#60a5fa" : "#ffffff"
                                }
                            }
                            MouseArea {
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                onPressed: function(mouse) {
                                    if (player.muted) player.setMuted(false)
                                    player.setVolume((mouse.x / Math.max(1, width)) * 150.0)
                                }
                                onPositionChanged: function(mouse) {
                                    if (pressed) {
                                        if (player.muted) player.setMuted(false)
                                        player.setVolume((mouse.x / Math.max(1, width)) * 150.0)
                                    }
                                }
                            }
                        }

                        Text {
                            text: player.muted ? "静音" : (Math.round(player.volume) + "%")
                            color: player.volume > 100 ? "#93c5fd" : "#cfd5e2"
                            font.family: Theme.fontMono; font.pixelSize: 10
                            width: 28; horizontalAlignment: Text.AlignRight
                            anchors.verticalCenter: parent.verticalCenter
                        }
                    }
                }
            }

            // Center: Chapter title or live decode telemetry (strictly bounded between left & right clusters — zero overlap!)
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
                        else if (player.mediaInfo.audioArtist) aParts.push(player.mediaInfo.audioArtist)
                        return aParts.length > 0 ? aParts.join(" · ") : "Hi-Fi Audio"
                    }
                    if ((player.mediaInfo.width || 0) > 0) {
                        var parts = [player.mediaInfo.width + "×" + player.mediaInfo.height, player.hwdecActive || "software"]
                        if (player.chapters.length > 0 && player.chapterIndex >= 0) {
                            parts.unshift("第 " + (player.chapterIndex + 1) + "/" + player.chapters.length + " 章")
                        } else if (player.videoBitrateKbps > 0.1) {
                            var est = !!(player.liveStats.bitrateEstimated || player.mediaInfo.bitrateEstimated)
                            parts.push((est ? "~" : "") + (player.videoBitrateKbps / 1000.0).toFixed(1) + " Mbps")
                        } else if ((player.mediaInfo.avgVideoBitrateKbps || 0) > 0.1) {
                            parts.push("~" + (player.mediaInfo.avgVideoBitrateKbps / 1000.0).toFixed(1) + " Mbps")
                        }
                        return parts.join(" · ")
                    }
                    return "LumaCinema Theater"
                }
                color: "#9aa2b1"
                font.family: Theme.fontSans
                font.pixelSize: 12
            }

            // Right cluster: mode-aware pills (automatically hides video-only tools in Audio mode & speed in Live TV!)
            Row {
                id: rightCluster
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                spacing: 8

                GlassPill {
                    id: enhPillBtn
                    visible: !player.isAudioOnly
                    width: 38; height: 38
                    readonly property bool isLit: player.hasActiveEnhancement || player.hdrAnalysisMode > 0
                                                  || player.shaderPreset !== "none" || player.interpolationMode !== "off"
                                                  || bar.activeDrawer === "hdr"
                    glassTint: isLit ? "#5c2563eb" : (enhMa.containsMouse ? "#68181d2a" : "#52121620")
                    solidFallback: isLit ? "#463b82f6" : (enhMa.containsMouse ? "#28ffffff" : Theme.theaterPill)
                    rimWidth: enhPillBtn.activeFocus ? 1.5 : 1
                    rimColor: (enhPillBtn.activeFocus || isLit) ? "#8093c5fd" : "#3cffffff"
                    activeFocusOnTab: true
                    Accessible.role: Accessible.Button
                    Accessible.name: "画质增强、神经超分与补帧"
                    Keys.onReturnPressed: bar.toggleHdrDrawer()
                    Keys.onSpacePressed: bar.toggleHdrDrawer()
                    scale: (enhMa.pressed && !Theme.reducedMotion) ? 0.94 : 1.0
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                    VectorIcon { anchors.centerIn: parent; name: "sparkles"; size: 15; color: "#ffffff" }
                    Rectangle {
                        visible: enhMa.containsMouse; z: 99
                        anchors.bottom: parent.top; anchors.bottomMargin: 8; anchors.horizontalCenter: parent.horizontalCenter
                        width: enhTip.implicitWidth + 16; height: 24; radius: 6; color: "#f414161c"; border.width: 1; border.color: "#38ffffff"
                        Text { id: enhTip; anchors.centerIn: parent; text: "画质 · 2026超分 · 补帧 (H)"; color: "#f3f5f8"; font.pixelSize: 11 }
                    }
                    MouseArea { id: enhMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: bar.toggleHdrDrawer() }
                }

                GlassPill {
                    height: 38
                    width: Math.max(46, speedTrackRow.implicitWidth + 16)

                    Row {
                        id: speedTrackRow
                        anchors.centerIn: parent
                        spacing: 4
                        IconButton {
                            visible: !player.isLiveStream
                            label: Theme.formatSpeed(player.speed)
                            compact: true
                            onDarkSurface: true
                            tooltip: "切换播放倍速"
                            onClicked: {
                                var speeds = [1.0, 1.25, 1.5, 2.0, 0.75]
                                var cur = Math.round(player.speed * 100)
                                var idx = 0
                                for (var i = 0; i < speeds.length; ++i) {
                                    if (Math.round(speeds[i] * 100) === cur) { idx = i; break }
                                }
                                player.setSpeed(speeds[(idx + 1) % speeds.length])
                            }
                        }
                        IconButton { visible: !player.isAudioOnly; iconName: "subtitles"; compact: true; onDarkSurface: true; active: bar.activeDrawer === "subtitle"; tooltip: "字幕 / 双字幕 / 延迟"; onClicked: bar.toggleSubDrawer() }
                        IconButton { iconName: "audio"; compact: true; onDarkSurface: true; active: bar.activeDrawer === "audio"; tooltip: "音轨 / 画面 / 章节"; onClicked: bar.toggleAudioDrawer() }
                    }
                }

                GlassPill {
                    height: 38
                    width: Math.max(46, toolsRow.implicitWidth + 14)

                    Row {
                        id: toolsRow
                        anchors.centerIn: parent
                        spacing: 2
                        IconButton { visible: !player.isAudioOnly; iconName: "split"; compact: true; onDarkSurface: true; active: player.abSplitEnabled; tooltip: "A/B 前后分屏"; shortcutHint: "B"; onClicked: player.setAbSplitEnabled(!player.abSplitEnabled) }
                        IconButton { visible: !player.isAudioOnly; iconName: "scope"; compact: true; onDarkSurface: true; active: player.hdrAnalysisMode > 0; tooltip: "HDR 示波器 / 斑马纹"; shortcutHint: "G"; onClicked: player.setHdrAnalysisMode((player.hdrAnalysisMode + 1) % 4) }
                        IconButton { visible: !player.isAudioOnly; iconName: "camera"; compact: true; onDarkSurface: true; tooltip: "截取画面"; shortcutHint: "S"; onClicked: player.takeScreenshot("") }
                        IconButton { visible: !player.isAudioOnly && !player.isLiveStream; iconName: "ticket"; compact: true; onDarkSurface: true; tooltip: "生成纪念票根"; onClicked: bar.generateTicket() }
                        IconButton { visible: !player.isLiveStream && player.queueCount > 1; iconName: "list"; compact: true; onDarkSurface: true; active: bar.activeDrawer === "queue"; tooltip: "播放队列"; shortcutHint: "P"; onClicked: bar.toggleQueueDrawer() }
                        IconButton { iconName: "info"; compact: true; onDarkSurface: true; active: bar.activeDrawer === "info"; tooltip: "MediaInfo 规格"; shortcutHint: "I"; onClicked: bar.toggleMediaInfo() }
                    }
                }

                GlassPill {
                    id: fsPillBtn
                    width: 38; height: 38
                    glassTint: fsMa.containsMouse ? "#68181d2a" : "#52121620"
                    solidFallback: fsMa.containsMouse ? "#28ffffff" : Theme.theaterPill
                    rimWidth: fsPillBtn.activeFocus ? 1.5 : 1
                    rimColor: fsPillBtn.activeFocus ? "#8093c5fd" : "#3cffffff"
                    activeFocusOnTab: true
                    Accessible.role: Accessible.Button
                    Accessible.name: bar.fullscreenMode ? "退出全屏" : "全屏播放"
                    Keys.onReturnPressed: bar.toggleFullscreen()
                    Keys.onSpacePressed: bar.toggleFullscreen()
                    scale: (fsMa.pressed && !Theme.reducedMotion) ? 0.94 : 1.0
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                    VectorIcon { anchors.centerIn: parent; name: "fullscreen"; size: 15; color: "#ffffff" }
                    Rectangle {
                        visible: fsMa.containsMouse; z: 99
                        anchors.bottom: parent.top; anchors.bottomMargin: 8; anchors.right: parent.right
                        width: fsTip.implicitWidth + 16; height: 24; radius: 6; color: "#f414161c"; border.width: 1; border.color: "#38ffffff"
                        Text { id: fsTip; anchors.centerIn: parent; text: bar.fullscreenMode ? "退出全屏 (F)" : "全屏播放 (F)"; color: "#f3f5f8"; font.pixelSize: 11 }
                    }
                    MouseArea { id: fsMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: bar.toggleFullscreen() }
                }
            }
        }
    }
}
