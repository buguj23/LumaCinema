pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// LumaCinema v0.6 — Shift+I Live Playback Telemetry HUD & ARRI/Sony Venice Cinema Viewfinder
Rectangle {
    id: hud
    width: viewfinderMode ? 364 : 336
    height: col.implicitHeight + 24
    radius: 12
    color: viewfinderMode ? "#ea08090c" : "#e20e1016"
    border.width: 1
    border.color: viewfinderMode ? "#40e8b44c" : "#34ffffff"
    Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
    Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }

    property bool foreground: true
    property bool viewfinderMode: false
    property string aspectGuide: "off" // off | 2.39 | 1.85 | 4:3

    signal closeRequested()
    signal aspectGuidePicked(string guide)

    readonly property bool windowActive: hud.Window.active
    readonly property bool wantAudioMeter: foreground && visible && windowActive && viewfinderMode && Player.hasMedia && !Player.paused && PipeWire && PipeWire.spectrumEnabled

    function syncAudioMeter() {
        if (!PipeWire) return
        if (wantAudioMeter) PipeWire.setSpectrumActive(true)
        else if (!Player.isAudioOnly || !foreground || !windowActive) PipeWire.setSpectrumActive(false)
    }

    onWantAudioMeterChanged: syncAudioMeter()
    Component.onDestruction: {
        if (PipeWire && !Player.isAudioOnly) PipeWire.setSpectrumActive(false)
    }

    function formatSmpte(sec, fpsVal) {
        var f = (fpsVal && fpsVal > 1.0) ? fpsVal : 24.0
        var nominalFps = Math.max(1, Math.round(f))
        var s = Math.max(0.0, Number(sec || 0))
        var whole = Math.floor(s)
        var hh = Math.floor(whole / 3600)
        var mm = Math.floor((whole % 3600) / 60)
        var ss = whole % 60
        var ff = Math.min(nominalFps - 1, Math.floor((s - whole) * nominalFps))
        return String(hh).padStart(2, "0") + ":" + String(mm).padStart(2, "0") + ":"
             + String(ss).padStart(2, "0") + ":" + String(Math.max(0, ff)).padStart(2, "0")
    }

    // Repaint bitrate sparkline ONLY while visible and when new 1 Hz sample arrives!
    Connections {
        target: Player
        enabled: hud.visible && hud.windowActive && !hud.viewfinderMode
        function onBitrateChanged() {
            sparkCanvas.requestPaint()
        }
    }

    onVisibleChanged: {
        if (visible) {
            Vulkan.ensureInitialized()
            PipeWire.ensureAudioSubsystemInitialized()
            if (!viewfinderMode) sparkCanvas.requestPaint()
        }
        syncAudioMeter()
    }

    // Subtle top specular hairline
    Rectangle {
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
        anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.topMargin: 1
        height: 1; color: hud.viewfinderMode ? "#40e8b44c" : "#22ffffff"
    }

    component StatRow: Row {
        id: statRow
        property string k: ""
        property string v: ""
        width: col.width
        spacing: 8
        Text { text: statRow.k; color: "#8e96a6"; font.family: Theme.fontSans; font.pixelSize: 11; width: 66 }
        Text { text: statRow.v; color: "#f1f4f9"; font.family: Theme.fontMono; font.pixelSize: 10; width: col.width - 74; elide: Text.ElideRight }
    }

    Column {
        id: col
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
        anchors.margins: 12
        spacing: 8

        Item {
            width: parent.width; height: 24
            Row {
                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                Rectangle {
                    visible: hud.viewfinderMode
                    width: 6; height: 6; radius: 3; anchors.verticalCenter: parent.verticalCenter
                    color: Player.paused ? "#eab308" : "#ef4444"
                }
                VectorIcon {
                    visible: !hud.viewfinderMode
                    name: "stats"; size: 13; color: "#60a5fa"; anchors.verticalCenter: parent.verticalCenter
                }
                Text {
                    text: hud.viewfinderMode ? "电影取景器" : "实时统计 (Shift+I)"
                    color: hud.viewfinderMode ? "#f5d07a" : "#ffffff"
                    font.family: Theme.fontSans
                    font.pixelSize: 11; font.weight: Font.DemiBold
                    anchors.verticalCenter: parent.verticalCenter
                }
            }
            Row {
                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 4
                BentoMotion {
                    height: 22; width: modeTxt.implicitWidth + 12
                    hovered: modeMa.containsMouse
                    pressed: modeMa.pressed
                    hoverScale: 1.03
                    pressScale: Theme.bentoPressScale
                    Rectangle {
                        anchors.fill: parent; radius: 5
                        color: modeMa.containsMouse ? "#30ffffff" : "#1cffffff"
                        border.width: 1; border.color: hud.viewfinderMode ? "#66e8b44c" : "#28ffffff"
                        Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
                        Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
                        Text {
                            id: modeTxt; anchors.centerIn: parent
                            text: hud.viewfinderMode ? "统计" : "取景器"
                            color: hud.viewfinderMode ? "#fde68a" : "#cfd6e4"
                            font.family: Theme.fontSans; font.pixelSize: 10; font.weight: Font.Medium
                        }
                        MouseArea {
                            id: modeMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: hud.viewfinderMode = !hud.viewfinderMode
                        }
                    }
                }
                IconButton {
                    iconName: "close"; compact: true; buttonHeight: 22; onDarkSurface: true
                    onClicked: hud.closeRequested()
                }
            }
        }

        // =====================================================================
        // MODE A: LIVE PLAYBACK TELEMETRY & 60s BITRATE SPARKLINE
        // =====================================================================
        BentoMotion {
            visible: !hud.viewfinderMode
            active: hud.visible && !hud.viewfinderMode
            width: parent.width
            height: telemetryCol.implicitHeight
            enterOffsetY: 6
            enterDuration: Theme.durFeedbackSlow
            exitDuration: Theme.durFeedbackFast

            Column {
                id: telemetryCol
                width: parent.width
                spacing: 8

            Rectangle {
                width: parent.width; height: 58; radius: 8
                color: "#90080a0f"; border.width: 1; border.color: "#22ffffff"

                Canvas {
                    id: sparkCanvas
                    anchors.fill: parent
                    anchors.margins: 4
                    onPaint: {
                        var ctx = getContext("2d")
                        ctx.clearRect(0, 0, width, height)
                        var samples = Player.bitrateHistory || []
                        if (samples.length < 2) return
                        var maxV = 100.0
                        for (let i = 0; i < samples.length; ++i) {
                            if (samples[i] > maxV) maxV = samples[i]
                        }
                        var topPad = 16
                        var bottomPad = 3
                        var plotH = Math.max(8, height - topPad - bottomPad)

                        ctx.strokeStyle = "rgba(255,255,255,0.10)"
                        ctx.lineWidth = 1
                        ctx.beginPath()
                        ctx.moveTo(0, topPad + plotH * 0.5); ctx.lineTo(width, topPad + plotH * 0.5)
                        ctx.stroke()

                        ctx.beginPath()
                        for (let j = 0; j < samples.length; ++j) {
                            let px = (j / Math.max(1, samples.length - 1)) * width
                            let py = topPad + plotH - (Math.min(samples[j], maxV) / maxV) * plotH
                            if (j === 0) ctx.moveTo(px, py)
                            else ctx.lineTo(px, py)
                        }
                        ctx.strokeStyle = "#60a5fa"
                        ctx.lineWidth = 1.6
                        ctx.stroke()
                    }
                }

                Rectangle {
                    anchors.top: parent.top; anchors.right: parent.right; anchors.margins: 4
                    height: 16; width: brValTxt.implicitWidth + 10; radius: 4
                    color: "#cc080a0f"
                    Text {
                        id: brValTxt
                        anchors.centerIn: parent
                        text: {
                            if (Player.isAudioOnly) {
                                let aK = Player.liveStats.audioBitrateKbps || Player.mediaInfo.audioBitrateKbps || 0
                                if (aK >= 1000.0) return (aK / 1000.0).toFixed(2) + " Mbps (音频)"
                                if (aK > 0.1) return Math.round(aK) + " kbps (音频)"
                                return "采样中…"
                            }
                            var liveK = Player.liveStats.videoBitrateKbps !== undefined ? Player.liveStats.videoBitrateKbps : (Player.mediaInfo.videoBitrateKbps || 0)
                            var estFlag = (Player.liveStats.bitrateEstimated !== undefined) ? !!Player.liveStats.bitrateEstimated : !!Player.mediaInfo.bitrateEstimated
                            if (!estFlag && liveK > 0.1) {
                                return liveK >= 1000.0 ? ((liveK / 1000.0).toFixed(2) + " Mbps") : (Math.round(liveK) + " kbps")
                            }
                            var avg = Player.liveStats.avgVideoBitrateKbps || Player.mediaInfo.avgVideoBitrateKbps || Player.videoBitrateKbps || 0
                            if (avg >= 1000.0) return "平均 ~" + (avg / 1000.0).toFixed(2) + " Mbps"
                            if (avg > 0.1) return "平均 ~" + Math.round(avg) + " kbps"
                            return "采样中…"
                        }
                        color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.DemiBold
                    }
                }
            }

            StatRow {
                k: "视频解码"
                v: Player.isAudioOnly
                   ? "纯音频模式"
                   : (((Player.mediaInfo.videoCodec || "-").toUpperCase())
                      + ((Player.mediaInfo.bitDepth || 0) >= 10 ? (" " + Player.mediaInfo.bitDepth + "-bit") : "")
                      + " · " + (Player.mediaInfo.width || 0) + "×" + (Player.mediaInfo.height || 0)
                      + " · " + Player.hwdecDisplayLabel
                      + (Player.mediaInfo.pixelFormat ? (" (" + Player.mediaInfo.pixelFormat + ")") : ""))
            }
            StatRow {
                k: "帧率 / 丢帧"
                v: ((Player.liveStats.estimatedFps || Player.mediaInfo.fps || 0).toFixed(2))
                   + " fps · 丢帧 " + (Player.liveStats.droppedFrames || 0)
                   + " / VO " + (Player.liveStats.voDroppedFrames || 0)
            }
            StatRow {
                k: "音画同步"
                v: ((Player.liveStats.avSyncMs || 0).toFixed(2))
                   + " ms · 缓存 " + ((Player.liveStats.cacheDurationSec || 0).toFixed(1))
                   + "s (" + Math.round(Player.liveStats.cacheSpeedKBps || 0) + " KB/s)"
            }
            StatRow {
                k: "色彩管线"
                v: Player.colorPipelineSummary + (Player.hdrFormatTag ? (" · " + Player.hdrFormatTag) : " · SDR")
            }
            StatRow {
                k: "色调 / 增强"
                v: Player.toneMode + " (" + Player.toneLiftFactor.toFixed(2) + "×) · " + Player.shaderPreset
                   + (Player.enhanceEnabled ? (" + CAS " + Math.round(Player.effectiveEnhanceStrength * 100) + "%") : "")
            }
            StatRow {
                k: "渲染管线"
                v: "T" + Player.activeDecodeTier
                   + " · " + Player.interopSyncMode
                   + " · FBO=" + Player.fboCopiesPerFrame
                   + (Player.zeroCopyScanout ? " · DirectScanout" : "")
                   + " · " + Math.round(Player.presentationRefreshHz) + "Hz"
            }
            StatRow {
                k: "音频 / 显存"
                v: ((Player.mediaInfo.audioCodec || "-").toUpperCase())
                   + ((Player.mediaInfo.audioBitDepth || 0) >= 24 ? (" " + Player.mediaInfo.audioBitDepth + "b") : "")
                   + " " + (Player.mediaInfo.audioChannels || "")
                   + (PipeWire && PipeWire.bitPerfectActive ? " · Bit-Perfect" : "")
                   + (PipeWire && PipeWire.camillaDspActive ? (" · Camilla " + Math.round(PipeWire.camillaDspLatencyMs) + "ms") : "")
                   + (Vulkan.vramTotalMB > 0 ? (" · VRAM " + Math.round(Vulkan.vramUsedMB) + "/" + Math.round(Vulkan.vramTotalMB) + " MB") : "")
            }
            }
        }

        // =====================================================================
        // MODE B: ARRI / SONY VENICE CINEMA VIEWFINDER HUD
        // =====================================================================
        BentoMotion {
            visible: hud.viewfinderMode
            active: hud.visible && hud.viewfinderMode
            width: parent.width
            height: viewfinderCol.implicitHeight
            enterOffsetY: 6
            enterDuration: Theme.durFeedbackSlow
            exitDuration: Theme.durFeedbackFast

            Column {
                id: viewfinderCol
                width: parent.width
                spacing: 9

            // SMPTE Timecode & Camera Gate Strip
            Rectangle {
                width: parent.width; height: 42; radius: 7
                color: "#b0050608"; border.width: 1; border.color: "#2ee8b44c"
                Row {
                    anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 10
                    spacing: 10
                    Column {
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 1
                        Text { text: "时间码 · SMPTE"; color: "#8c93a2"; font.family: Theme.fontSans; font.pixelSize: 9 }
                        Text {
                            text: (hud.visible && hud.viewfinderMode)
                                  ? hud.formatSmpte(Player.position, Player.liveStats.estimatedFps || Player.mediaInfo.fps || 24.0)
                                  : ""
                            color: "#f8f4e8"; font.family: Theme.fontMono; font.pixelSize: 15; font.weight: Font.Bold
                        }
                    }
                    Item { width: Math.max(4, parent.width - 246); height: 1 }
                    Column {
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 1
                        Text {
                            text: ((Player.liveStats.estimatedFps || Player.mediaInfo.fps || 0).toFixed(3)) + " FPS"
                            color: "#f5d07a"; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.Bold
                            horizontalAlignment: Text.AlignRight; width: 108
                        }
                        Text {
                            text: (Player.mediaInfo.width || 0) + "×" + (Player.mediaInfo.height || 0)
                                  + ((Player.mediaInfo.bitDepth || 0) >= 10 ? (" " + Player.mediaInfo.bitDepth + "b") : "")
                            color: "#9aa2b2"; font.family: Theme.fontMono; font.pixelSize: 9
                            horizontalAlignment: Text.AlignRight; width: 108
                        }
                    }
                }
            }

            // Live PipeWire 6-Channel PPM Audio Meter + Momentary LUFS / Peak dBFS
            Rectangle {
                width: parent.width; height: 92; radius: 7
                color: "#a8050608"; border.width: 1; border.color: "#22ffffff"
                Column {
                    anchors.fill: parent; anchors.margins: 8; spacing: 5
                    Row {
                        width: parent.width
                        Text {
                            text: "响度电平 · BS.1770-4"
                            color: "#94a3b8"; font.family: Theme.fontSans; font.pixelSize: 10; font.weight: Font.DemiBold
                            width: parent.width - 182
                        }
                        Text {
                            text: "LUFS " + ((PipeWire && PipeWire.momentaryLufs > -68.0) ? Number(PipeWire.momentaryLufs).toFixed(1) : "-∞")
                                  + " · PK " + ((PipeWire && PipeWire.peakDbfs > -68.0) ? (Number(PipeWire.peakDbfs).toFixed(1) + " dB") : "-∞")
                            color: (PipeWire && PipeWire.peakDbfs > -1.5) ? "#f87171" : "#6ee7b7"
                            font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                            horizontalAlignment: Text.AlignRight; width: 182
                        }
                    }

                    Row {
                        width: parent.width; spacing: 8; height: 56
                        Repeater {
                            model: [
                                { idx: 0, lbl: "L" },
                                { idx: 1, lbl: "R" },
                                { idx: 2, lbl: "C" },
                                { idx: 3, lbl: "LFE" },
                                { idx: 4, lbl: "Ls" },
                                { idx: 5, lbl: "Rs" }
                            ]
                            Item {
                                id: chBar
                                required property var modelData
                                width: (parent.width - 40) / 6
                                height: 56
                                readonly property real lvl: (PipeWire && PipeWire.channelLevels && PipeWire.channelLevels.length > modelData.idx)
                                                            ? Math.max(0.0, Math.min(1.0, Number(PipeWire.channelLevels[modelData.idx] || 0))) : 0.0
                                Column {
                                    anchors.fill: parent; spacing: 3
                                    Rectangle {
                                        width: parent.width; height: 40; radius: 3
                                        color: "#1a1e28"; border.width: 1; border.color: "#22ffffff"
                                        clip: true
                                        Rectangle {
                                            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                                            height: Math.max(2, parent.height * chBar.lvl)
                                            radius: 2
                                            color: chBar.lvl > 0.88 ? "#ef4444"
                                                 : (chBar.lvl > 0.68 ? "#f59e0b" : "#34d399")
                                        }
                                    }
                                    Text {
                                        width: parent.width; horizontalAlignment: Text.AlignHCenter
                                        text: chBar.modelData.lbl
                                        color: "#8e96a6"; font.family: Theme.fontMono; font.pixelSize: 8
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // Optical Color Space & Hardware Bus Readout
            StatRow {
                k: "屏幕 / 链路"
                v: (DisplayColor ? DisplayColor.summaryTag : "Display") + " · " + Player.colorPipelineSummary
            }
            StatRow {
                k: "渲染 / 显存"
                v: (Player.directHdrActive
                        ? (Player.backendMode + " · " + Player.hwdecDisplayLabel)
                        : ("libmpv · " + Player.hwdecDisplayLabel))
                   + (Vulkan.vramTotalMB > 0 ? (" · " + Math.round(Vulkan.vramUsedMB) + " MB") : "")
            }

            // Cinema Aspect Safe-Frame Guide Selector
            Row {
                width: parent.width; spacing: 6
                Text {
                    text: "画幅安全框"
                    color: "#94a3b8"; font.family: Theme.fontSans; font.pixelSize: 10
                    width: 64; anchors.verticalCenter: parent.verticalCenter
                }
                Row {
                    spacing: 4
                    Repeater {
                        model: [
                            { id: "off",  label: "关" },
                            { id: "2.39", label: "2.39:1" },
                            { id: "1.85", label: "1.85:1" },
                            { id: "4:3",  label: "4:3" }
                        ]
                        BentoMotion {
                            id: agChip
                            required property var modelData
                            readonly property bool active: hud.aspectGuide === modelData.id
                            height: 22; width: agTxt.implicitWidth + 12
                            hovered: agMa.containsMouse
                            pressed: agMa.pressed
                            hoverScale: 1.03
                            pressScale: Theme.bentoPressScale
                            Rectangle {
                                anchors.fill: parent; radius: 5
                                color: agChip.active ? "#38e8b44c" : (agMa.containsMouse ? "#24ffffff" : "#14ffffff")
                                border.width: 1; border.color: agChip.active ? "#99e8b44c" : "#22ffffff"
                                Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
                                Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
                                Text {
                                    id: agTxt; anchors.centerIn: parent
                                    text: agChip.modelData.label
                                    color: agChip.active ? "#fde68a" : "#cbd5e1"
                                    font.family: Theme.fontMono; font.pixelSize: 9; font.weight: agChip.active ? Font.Bold : Font.Normal
                                }
                                MouseArea {
                                    id: agMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onClicked: {
                                        hud.aspectGuide = agChip.modelData.id
                                        hud.aspectGuidePicked(agChip.modelData.id)
                                    }
                                }
                            }
                        }
                    }
                }
            }
            }
        }
    }
}
