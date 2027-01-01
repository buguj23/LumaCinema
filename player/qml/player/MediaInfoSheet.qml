pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

GlassIsland {
    id: sheet
    width: 384
    height: Math.min(540, Math.min(parent ? Math.max(220, parent.height - 178) : 540, infoCol.implicitHeight + 36))
    radius: 16

    onVisibleChanged: {
        if (visible) {
            Vulkan.ensureInitialized()
            PipeWire.ensureAudioSubsystemInitialized()
        }
    }

    function formatVideoBitrate() {
        if (Player.isAudioOnly) return "—"
        var liveK = Player.liveStats.videoBitrateKbps !== undefined
                    ? Player.liveStats.videoBitrateKbps
                    : (Player.mediaInfo.videoBitrateKbps || 0)
        var estFlag = (Player.liveStats.bitrateEstimated !== undefined)
                      ? !!Player.liveStats.bitrateEstimated
                      : !!Player.mediaInfo.bitrateEstimated
        var avgK = Player.liveStats.avgVideoBitrateKbps || Player.mediaInfo.avgVideoBitrateKbps || 0
        if (!estFlag && liveK > 0.1) {
            return (liveK >= 1000.0 ? ((liveK / 1000.0).toFixed(2) + " Mbps") : (Math.round(liveK) + " kbps")) + " (实时)"
        }
        var estVal = avgK > 0.1 ? avgK : Player.videoBitrateKbps
        if (estVal > 0.1) {
            return "平均 ~" + (estVal >= 1000.0 ? ((estVal / 1000.0).toFixed(2) + " Mbps") : (Math.round(estVal) + " kbps")) + " (容器估算)"
        }
        return "测量中 / VBR"
    }

    component InfoRow: BentoMotion {
        id: rowObj39
        property string k: ""
        property string v: ""
        width: infoCol.width
        height: innerRow.implicitHeight
        active: sheet.visible
        enterOffsetY: 6
        enterDuration: Theme.durFeedbackSlow
        exitDuration: Theme.durFeedbackFast
        Row {
            id: innerRow
            width: parent.width
            spacing: 8
            Text { text: rowObj39.k; color: "#a5adbd"; font.family: Theme.fontSans; font.pixelSize: 12; width: 66 }
            Text { text: rowObj39.v; color: "#f3f5f8"; font.family: Theme.fontMono; font.pixelSize: 11; wrapMode: Text.Wrap; width: infoCol.width - 74 }
        }
    }

    Flickable {
        id: infoFlick
        anchors.fill: parent
        anchors.margins: 18
        contentWidth: width
        contentHeight: infoCol.implicitHeight
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        interactive: contentHeight > height

        Column {
            id: infoCol
            width: parent.width
            spacing: 9

            Item {
                width: parent.width; height: 26
                Text {
                    anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                    text: "MediaInfo 与色彩渲染管线"
                    color: "#ffffff"
                    font.family: Theme.fontSans; font.pixelSize: 15; font.weight: Font.DemiBold
                }
                IconButton {
                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                    iconName: "copy"; label: "复制报告"; compact: true; buttonHeight: 24
                    onDarkSurface: true; outlined: true
                    tooltip: "复制完整 MediaInfo 规格报告到剪贴板"
                    onClicked: {
                        var lines = [
                            "LumaCinema MediaInfo Report",
                            "Title: " + (Player.mediaTitle || "-"),
                            "Backend: " + Player.backendMode,
                            "Decode: " + Player.hwdecDisplayLabel + " (" + (Player.mediaInfo.pixelFormat || "-") + " " + (Player.mediaInfo.bitDepth || 8) + "-bit)",
                            "Video: " + (Player.mediaInfo.videoCodec || "-").toUpperCase() + " " + (Player.mediaInfo.width || 0) + "x" + (Player.mediaInfo.height || 0) + " @ " + Number(Player.mediaInfo.fps || 0).toFixed(3) + " fps",
                            "Bitrate: " + sheet.formatVideoBitrate(),
                            "Color: " + (Player.mediaInfo.primaries || "bt.709") + " / " + (Player.mediaInfo.gamma || "bt.1886") + " · " + Player.colorPipelineSummary,
                            "HDR: " + (Player.mediaInfo.isHdr ? (Player.hdrFormatTag || "HDR") : "SDR"),
                            "Audio: " + (Player.mediaInfo.audioCodec || "-").toUpperCase() + " " + (Player.mediaInfo.audioChannels || "-") + " " + (Player.mediaInfo.audioSampleRate || 0) + " Hz",
                            "GPU: " + (Vulkan.primaryGpuName || "-") + " (" + Math.round(Vulkan.vramUsedMB) + " / " + Math.round(Vulkan.vramTotalMB) + " MB)"
                        ]
                        Desktop.copyText(lines.join("\n"), "完整 MediaInfo 规格报告已复制到剪贴板")
                    }
                }
            }

            // Static bound rows — ZERO 1Hz Repeater QQuickItem churn!
            InfoRow { k: "渲染后端"; v: Player.backendMode }
            InfoRow {
                k: "视频解码"
                v: Player.hwdecDisplayLabel
                   + " · " + (Player.mediaInfo.pixelFormat || "-")
                   + ((Player.mediaInfo.bitDepth || 0) > 0 ? (" (" + Player.mediaInfo.bitDepth + "-bit)") : "")
                   + (Player.mediaInfo.surfaceFormat && Player.mediaInfo.surfaceFormat !== Player.mediaInfo.pixelFormat ? (" / " + Player.mediaInfo.surfaceFormat) : "")
            }
            InfoRow {
                k: "视频规格"
                v: Player.isAudioOnly
                   ? "纯音频模式（无视频轨）"
                   : (((Player.mediaInfo.videoCodec || "-").toUpperCase()) + " · " + (Player.mediaInfo.width || 0) + "×" + (Player.mediaInfo.height || 0) + " @ " + ((Player.mediaInfo.fps || 0).toFixed(2)) + "fps")
            }
            InfoRow { k: "视频码率"; v: sheet.formatVideoBitrate() }
            InfoRow { k: "色彩空间"; v: (Player.mediaInfo.primaries || "bt.709") + " / " + (Player.mediaInfo.gamma || "bt.1886") }
            InfoRow { k: "HDR 观感"; v: Player.toneMode + " · " + Player.toneMapping + " · Lift " + Player.toneLiftFactor.toFixed(2) + "×" }
            InfoRow { k: "HDR 峰值"; v: Player.mediaInfo.isHdr ? ((Player.hdrFormatTag || "HDR") + " · Peak " + ((Player.mediaInfo.maxCll || (Player.mediaInfo.sigPeak || 1) * 203).toFixed(0)) + " nits") : "SDR" }
            InfoRow {
                k: "音频规格"
                v: ((Player.mediaInfo.audioCodec || "-").toUpperCase())
                   + ((Player.mediaInfo.audioBitDepth || 0) > 0 ? (" " + Player.mediaInfo.audioBitDepth + "-bit") : "")
                   + " · " + (Player.mediaInfo.audioChannels || "-")
                   + " · " + (Player.mediaInfo.audioSampleRate || 0) + " Hz"
                   + ((Player.mediaInfo.audioBitrateKbps || 0) > 1 ? (" · " + Math.round(Player.mediaInfo.audioBitrateKbps) + " kbps") : "")
            }
            InfoRow {
                k: "图形芯片"
                v: (Vulkan.primaryGpuName || "检测中")
                   + (Vulkan.vulkanApiVersion && Vulkan.vulkanApiVersion.length > 0 ? (" (" + Vulkan.vulkanApiVersion + ")") : "")
            }
            InfoRow {
                k: "显存遥测"
                v: Vulkan.vramTotalMB > 0
                   ? ("已用 " + Math.round(Vulkan.vramUsedMB) + " / 总 " + Math.round(Vulkan.vramTotalMB) + " MB (可用 " + Math.round(Vulkan.vramAvailableMB) + " MB · " + Vulkan.budgetTier + ")")
                   : "待检测 / 共享显存"
            }
            InfoRow {
                k: "PipeWire"
                v: PipeWire.available
                   ? ((PipeWire.runtimeVersion && PipeWire.runtimeVersion.length > 0 ? ("v" + PipeWire.runtimeVersion + " · ") : "") + PipeWire.audioSinks.length + " sinks")
                   : "Unavailable"
            }
        }
    }
}
