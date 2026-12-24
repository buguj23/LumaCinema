import QtQuick
import "../components"

// Shift+I Live Playback Stats & 60s Bitrate Sparkline HUD
Rectangle {
    id: hud
    width: 336
    height: col.implicitHeight + 24
    radius: 12
    color: "#e20e1016"
    border.width: 1
    border.color: "#34ffffff"

    signal closeRequested()

    // Repaint bitrate sparkline ONLY while visible and when new 1 Hz sample arrives!
    Connections {
        target: player
        enabled: hud.visible
        function onBitrateChanged() {
            sparkCanvas.requestPaint()
        }
    }

    onVisibleChanged: {
        if (visible) {
            vulkan.ensureInitialized()
            sparkCanvas.requestPaint()
        }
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
            width: parent.width; height: 22
            Row {
                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                VectorIcon { name: "stats"; size: 13; color: "#60a5fa"; anchors.verticalCenter: parent.verticalCenter }
                Text { text: "实时统计与码率监测 (Shift+I)"; color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.DemiBold; anchors.verticalCenter: parent.verticalCenter }
            }
            IconButton {
                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                iconName: "close"; compact: true; buttonHeight: 22; onDarkSurface: true
                onClicked: hud.closeRequested()
            }
        }

        // Live 60s Bitrate Sparkline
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
                    // Reserve top 16px headroom so top-right bitrate label NEVER overlaps the sparkline
                    var topPad = 16
                    var bottomPad = 3
                    var plotH = Math.max(8, height - topPad - bottomPad)

                    // Grid line at mid-range of plot area
                    ctx.strokeStyle = "rgba(255,255,255,0.10)"
                    ctx.lineWidth = 1
                    ctx.beginPath()
                    ctx.moveTo(0, topPad + plotH * 0.5); ctx.lineTo(width, topPad + plotH * 0.5)
                    ctx.stroke()

                    // Sparkline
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

        // Static bound rows — ZERO 1Hz Repeater QQuickItem churn!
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
            v: (player.mediaInfo.primaries || "bt.709") + " / " + (player.mediaInfo.gamma || "bt.1886")
               + (player.hdrFormatTag ? (" · " + player.hdrFormatTag) : " · SDR")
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
               + (vulkan.vramBudgetMB > 0 ? (" · VRAM " + Math.round(vulkan.vramUsedMB) + "/" + Math.round(vulkan.vramBudgetMB) + " MB") : "")
        }
    }
}
