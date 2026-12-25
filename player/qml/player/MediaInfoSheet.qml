import QtQuick
import "../components"

GlassIsland {
    id: sheet
    width: 384
    height: Math.min(540, Math.min(parent ? Math.max(220, parent.height - 178) : 540, infoCol.implicitHeight + 36))
    radius: 16

    onVisibleChanged: {
        if (visible) vulkan.ensureInitialized()
    }

    function formatVideoBitrate() {
        if (player.isAudioOnly) return "—"
        var liveK = player.liveStats.videoBitrateKbps !== undefined
                    ? player.liveStats.videoBitrateKbps
                    : (player.mediaInfo.videoBitrateKbps || 0)
        var estFlag = (player.liveStats.bitrateEstimated !== undefined)
                      ? !!player.liveStats.bitrateEstimated
                      : !!player.mediaInfo.bitrateEstimated
        var avgK = player.liveStats.avgVideoBitrateKbps || player.mediaInfo.avgVideoBitrateKbps || 0
        if (!estFlag && liveK > 0.1) {
            return (liveK >= 1000.0 ? ((liveK / 1000.0).toFixed(2) + " Mbps") : (Math.round(liveK) + " kbps")) + " (实时)"
        }
        var estVal = avgK > 0.1 ? avgK : player.videoBitrateKbps
        if (estVal > 0.1) {
            return "平均 ~" + (estVal >= 1000.0 ? ((estVal / 1000.0).toFixed(2) + " Mbps") : (Math.round(estVal) + " kbps")) + " (容器估算)"
        }
        return "测量中 / VBR"
    }

    component InfoRow: Row {
        property string k: ""
        property string v: ""
        width: infoCol.width
        spacing: 8
        Text { text: k; color: "#a5adbd"; font.family: Theme.fontSans; font.pixelSize: 12; width: 66 }
        Text { text: v; color: "#f3f5f8"; font.family: Theme.fontMono; font.pixelSize: 11; wrapMode: Text.Wrap; width: infoCol.width - 74 }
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
                            "Title: " + (player.mediaTitle || "-"),
                            "Backend: " + player.backendMode,
                            "HwDec: " + (player.hwdecActive || "software") + " (" + (player.mediaInfo.pixelFormat || "-") + " " + (player.mediaInfo.bitDepth || 8) + "-bit)",
                            "Video: " + (player.mediaInfo.videoCodec || "-").toUpperCase() + " " + (player.mediaInfo.width || 0) + "x" + (player.mediaInfo.height || 0) + " @ " + Number(player.mediaInfo.fps || 0).toFixed(3) + " fps",
                            "Bitrate: " + sheet.formatVideoBitrate(),
                            "Color: " + (player.mediaInfo.primaries || "bt.709") + " / " + (player.mediaInfo.gamma || "bt.1886") + " · " + player.colorPipelineSummary,
                            "HDR: " + (player.mediaInfo.isHdr ? (player.hdrFormatTag || "HDR") : "SDR"),
                            "Audio: " + (player.mediaInfo.audioCodec || "-").toUpperCase() + " " + (player.mediaInfo.audioChannels || "-") + " " + (player.mediaInfo.audioSampleRate || 0) + " Hz",
                            "GPU: " + (vulkan.primaryGpuName || "-") + " (" + Math.round(vulkan.vramUsedMB) + " / " + Math.round(vulkan.vramTotalMB) + " MB)"
                        ]
                        desktop.copyText(lines.join("\n"), "完整 MediaInfo 规格报告已复制到剪贴板")
                    }
                }
            }

            // Static bound rows — ZERO 1Hz Repeater QQuickItem churn!
            InfoRow { k: "渲染后端"; v: player.backendMode }
            InfoRow {
                k: "硬件解码"
                v: (player.hwdecActive || "software")
                   + " · " + (player.mediaInfo.pixelFormat || "-")
                   + ((player.mediaInfo.bitDepth || 0) > 0 ? (" (" + player.mediaInfo.bitDepth + "-bit)") : "")
                   + (player.mediaInfo.surfaceFormat && player.mediaInfo.surfaceFormat !== player.mediaInfo.pixelFormat ? (" / " + player.mediaInfo.surfaceFormat) : "")
            }
            InfoRow {
                k: "视频规格"
                v: player.isAudioOnly
                   ? "纯音频模式（无视频轨）"
                   : (((player.mediaInfo.videoCodec || "-").toUpperCase()) + " · " + (player.mediaInfo.width || 0) + "×" + (player.mediaInfo.height || 0) + " @ " + ((player.mediaInfo.fps || 0).toFixed(2)) + "fps")
            }
            InfoRow { k: "视频码率"; v: sheet.formatVideoBitrate() }
            InfoRow { k: "色彩空间"; v: (player.mediaInfo.primaries || "bt.709") + " / " + (player.mediaInfo.gamma || "bt.1886") }
            InfoRow { k: "HDR 观感"; v: player.toneMode + " · " + player.toneMapping + " · Lift " + player.toneLiftFactor.toFixed(2) + "×" }
            InfoRow { k: "HDR 峰值"; v: player.mediaInfo.isHdr ? ("HDR · Peak " + ((player.mediaInfo.maxCll || (player.mediaInfo.sigPeak || 1) * 203).toFixed(0)) + " nits") : "SDR" }
            InfoRow {
                k: "音频规格"
                v: ((player.mediaInfo.audioCodec || "-").toUpperCase())
                   + ((player.mediaInfo.audioBitDepth || 0) > 0 ? (" " + player.mediaInfo.audioBitDepth + "-bit") : "")
                   + " · " + (player.mediaInfo.audioChannels || "-")
                   + " · " + (player.mediaInfo.audioSampleRate || 0) + " Hz"
                   + ((player.mediaInfo.audioBitrateKbps || 0) > 1 ? (" · " + Math.round(player.mediaInfo.audioBitrateKbps) + " kbps") : "")
            }
            InfoRow {
                k: "图形芯片"
                v: (vulkan.primaryGpuName || "检测中")
                   + (vulkan.vulkanApiVersion && vulkan.vulkanApiVersion.length > 0 ? (" (" + vulkan.vulkanApiVersion + ")") : "")
            }
            InfoRow {
                k: "显存遥测"
                v: vulkan.vramTotalMB > 0
                   ? ("已用 " + Math.round(vulkan.vramUsedMB) + " / 总 " + Math.round(vulkan.vramTotalMB) + " MB (可用 " + Math.round(vulkan.vramAvailableMB) + " MB · " + vulkan.budgetTier + ")")
                   : "待检测 / 共享显存"
            }
            InfoRow {
                k: "PipeWire"
                v: pipewire.available
                   ? ((pipewire.runtimeVersion && pipewire.runtimeVersion.length > 0 ? ("v" + pipewire.runtimeVersion + " · ") : "") + pipewire.audioSinks.length + " sinks")
                   : "Unavailable"
            }
        }
    }
}
