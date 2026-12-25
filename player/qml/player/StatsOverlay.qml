import QtQuick
import "../components"

// LumaCinema v0.6 — Shift+I Live Playback Telemetry HUD & ARRI/Sony Venice Cinema Viewfinder
Rectangle {
    id: hud
    width: viewfinderMode ? 364 : 336
    height: col.implicitHeight + 24
    radius: 12
    color: viewfinderMode ? "#ea08090c" : "#e20e1016"
    border.width: 1
    border.color: viewfinderMode ? "#40e8b44c" : "#34ffffff"
    Behavior on width { enabled: !Theme.reducedMotion; NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }

    property bool viewfinderMode: false
    property string aspectGuide: "off" // off | 2.39 | 1.85 | 4:3

    signal closeRequested()
    signal aspectGuidePicked(string guide)

    readonly property bool wantAudioMeter: visible && viewfinderMode && player.hasMedia && !player.paused

    function syncAudioMeter() {
        if (!pipewire) return
        if (wantAudioMeter) pipewire.setSpectrumActive(true)
        else if (!player.isAudioOnly) pipewire.setSpectrumActive(false)
    }

    onWantAudioMeterChanged: syncAudioMeter()
    Component.onDestruction: {
        if (pipewire && !player.isAudioOnly) pipewire.setSpectrumActive(false)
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
        target: player
        enabled: hud.visible && !hud.viewfinderMode
        function onBitrateChanged() {
            sparkCanvas.requestPaint()
        }
    }

    onVisibleChanged: {
        if (visible) {
            vulkan.ensureInitialized()
            if (!viewfinderMode) sparkCanvas.requestPaint()
        }
        syncAudioMeter()
    }

    // Subtle top specular hairline
    Rectangle {
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
        anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.topMargin: 1
        height: 1; color: viewfinderMode ? "#40e8b44c" : "#22ffffff"
    }

    component StatRow: Row {
        property string k: ""
        property string v: ""
        width: col.width
        spacing: 8
        Text { text: k; color: "#8e96a6"; font.family: Theme.fontSans; font.pixelSize: 11; width: 66 }
        Text { text: v; color: "#f1f4f9"; font.family: Theme.fontMono; font.pixelSize: 10; width: col.width - 74; elide: Text.ElideRight }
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
                    color: player.paused ? "#eab308" : "#ef4444"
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
                Rectangle {
                    height: 22; width: modeTxt.implicitWidth + 12; radius: 5
                    color: modeMa.containsMouse ? "#30ffffff" : "#1cffffff"
                    border.width: 1; border.color: hud.viewfinderMode ? "#66e8b44c" : "#28ffffff"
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
                IconButton {
                    iconName: "close"; compact: true; buttonHeight: 22; onDarkSurface: true
                    onClicked: hud.closeRequested()
                }
            }
        }

        // =====================================================================
        // MODE A: LIVE PLAYBACK TELEMETRY & 60s BITRATE SPARKLINE
        // =====================================================================
        Column {
            visible: !hud.viewfinderMode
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
                        var samples = player.bitrateHistory || []
                        if (samples.length < 2) return
                        var maxV = 100.0
                        for (var i = 0; i < samples.length; ++i) {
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
                        for (var j = 0; j < samples.length; ++j) {
                            var px = (j / Math.max(1, samples.length - 1)) * width
                            var py = topPad + plotH - (Math.min(samples[j], maxV) / maxV) * plotH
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
                            if (player.isAudioOnly) {
                                var aK = player.liveStats.audioBitrateKbps || player.mediaInfo.audioBitrateKbps || 0
                                if (aK >= 1000.0) return (aK / 1000.0).toFixed(2) + " Mbps (音频)"
                                if (aK > 0.1) return Math.round(aK) + " kbps (音频)"
                                return "采样中…"
                            }
                            var liveK = player.liveStats.videoBitrateKbps !== undefined ? player.liveStats.videoBitrateKbps : (player.mediaInfo.videoBitrateKbps || 0)
                            var estFlag = (player.liveStats.bitrateEstimated !== undefined) ? !!player.liveStats.bitrateEstimated : !!player.mediaInfo.bitrateEstimated
                            if (!estFlag && liveK > 0.1) {
                                return liveK >= 1000.0 ? ((liveK / 1000.0).toFixed(2) + " Mbps") : (Math.round(liveK) + " kbps")
                            }
                            var avg = player.liveStats.avgVideoBitrateKbps || player.mediaInfo.avgVideoBitrateKbps || player.videoBitrateKbps || 0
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
                v: player.isAudioOnly
                   ? "纯音频模式"
                   : (((player.mediaInfo.videoCodec || "-").toUpperCase())
                      + ((player.mediaInfo.bitDepth || 0) >= 10 ? (" " + player.mediaInfo.bitDepth + "-bit") : "")
                      + " · " + (player.mediaInfo.width || 0) + "×" + (player.mediaInfo.height || 0)
                      + " · " + (player.hwdecActive || "sw")
                      + (player.mediaInfo.pixelFormat ? (" (" + player.mediaInfo.pixelFormat + ")") : ""))
            }
            StatRow {
                k: "帧率 / 丢帧"
                v: ((player.liveStats.estimatedFps || player.mediaInfo.fps || 0).toFixed(2))
                   + " fps · 丢帧 " + (player.liveStats.droppedFrames || 0)
                   + " / VO " + (player.liveStats.voDroppedFrames || 0)
            }
            StatRow {
                k: "音画同步"
                v: ((player.liveStats.avSyncMs || 0).toFixed(2))
                   + " ms · 缓存 " + ((player.liveStats.cacheDurationSec || 0).toFixed(1))
                   + "s (" + Math.round(player.liveStats.cacheSpeedKBps || 0) + " KB/s)"
            }
            StatRow {
                k: "色彩管线"
                v: player.colorPipelineSummary + (player.hdrFormatTag ? (" · " + player.hdrFormatTag) : " · SDR")
            }
            StatRow {
                k: "色调 / 增强"
                v: player.toneMode + " (" + player.toneLiftFactor.toFixed(2) + "×) · " + player.shaderPreset
                   + (player.enhanceEnabled ? (" + CAS " + Math.round(player.effectiveEnhanceStrength * 100) + "%") : "")
            }
            StatRow {
                k: "音频 / 显存"
                v: ((player.mediaInfo.audioCodec || "-").toUpperCase())
                   + ((player.mediaInfo.audioBitDepth || 0) >= 24 ? (" " + player.mediaInfo.audioBitDepth + "b") : "")
                   + " " + (player.mediaInfo.audioChannels || "")
                   + (vulkan.vramTotalMB > 0 ? (" · VRAM " + Math.round(vulkan.vramUsedMB) + "/" + Math.round(vulkan.vramTotalMB) + " MB") : "")
            }
        }

        // =====================================================================
        // MODE B: ARRI / SONY VENICE CINEMA VIEWFINDER HUD
        // =====================================================================
        Column {
            visible: hud.viewfinderMode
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
                            text: hud.formatSmpte(player.position, player.liveStats.estimatedFps || player.mediaInfo.fps || 24.0)
                            color: "#f8f4e8"; font.family: Theme.fontMono; font.pixelSize: 15; font.weight: Font.Bold
                        }
                    }
                    Item { width: Math.max(4, parent.width - 246); height: 1 }
                    Column {
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 1
                        Text {
                            text: ((player.liveStats.estimatedFps || player.mediaInfo.fps || 0).toFixed(3)) + " FPS"
                            color: "#f5d07a"; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.Bold
                            horizontalAlignment: Text.AlignRight; width: 108
                        }
                        Text {
                            text: (player.mediaInfo.width || 0) + "×" + (player.mediaInfo.height || 0)
                                  + ((player.mediaInfo.bitDepth || 0) >= 10 ? (" " + player.mediaInfo.bitDepth + "b") : "")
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
                            text: "LUFS " + ((pipewire && pipewire.momentaryLufs > -68.0) ? Number(pipewire.momentaryLufs).toFixed(1) : "-∞")
                                  + " · PK " + ((pipewire && pipewire.peakDbfs > -68.0) ? (Number(pipewire.peakDbfs).toFixed(1) + " dB") : "-∞")
                            color: (pipewire && pipewire.peakDbfs > -1.5) ? "#f87171" : "#6ee7b7"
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
                                required property var modelData
                                width: (parent.width - 40) / 6
                                height: 56
                                readonly property real lvl: (pipewire && pipewire.channelLevels && pipewire.channelLevels.length > modelData.idx)
                                                            ? Math.max(0.0, Math.min(1.0, Number(pipewire.channelLevels[modelData.idx] || 0))) : 0.0
                                Column {
                                    anchors.fill: parent; spacing: 3
                                    Rectangle {
                                        width: parent.width; height: 40; radius: 3
                                        color: "#1a1e28"; border.width: 1; border.color: "#22ffffff"
                                        clip: true
                                        Rectangle {
                                            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                                            height: Math.max(2, parent.height * parent.parent.parent.lvl)
                                            radius: 2
                                            color: parent.parent.parent.lvl > 0.88 ? "#ef4444"
                                                 : (parent.parent.parent.lvl > 0.68 ? "#f59e0b" : "#34d399")
                                        }
                                    }
                                    Text {
                                        width: parent.width; horizontalAlignment: Text.AlignHCenter
                                        text: modelData.lbl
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
                v: (displayColor ? displayColor.summaryTag : "Display") + " · " + player.colorPipelineSummary
            }
            StatRow {
                k: "渲染 / 显存"
                v: (player.directHdrActive ? "Vulkan Direct HDR" : ("libmpv " + (player.hwdecActive || "sw")))
                   + (vulkan.vramTotalMB > 0 ? (" · " + Math.round(vulkan.vramUsedMB) + " MB") : "")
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
                        Rectangle {
                            required property var modelData
                            readonly property bool active: hud.aspectGuide === modelData.id
                            height: 22; width: agTxt.implicitWidth + 12; radius: 5
                            color: active ? "#38e8b44c" : (agMa.containsMouse ? "#24ffffff" : "#14ffffff")
                            border.width: 1; border.color: active ? "#99e8b44c" : "#22ffffff"
                            Text {
                                id: agTxt; anchors.centerIn: parent
                                text: modelData.label
                                color: active ? "#fde68a" : "#cbd5e1"
                                font.family: Theme.fontMono; font.pixelSize: 9; font.weight: active ? Font.Bold : Font.Normal
                            }
                            MouseArea {
                                id: agMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    hud.aspectGuide = modelData.id
                                    hud.aspectGuidePicked(modelData.id)
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
