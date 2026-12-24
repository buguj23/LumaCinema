import QtQuick
import "../components"

GlassIsland {
    id: sheet
    width: 384
    height: infoCol.implicitHeight + 36
    radius: 16
    liveBlur: player.islandGlassEnabled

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

    Column {
        id: infoCol
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
        anchors.margins: 18
        spacing: 9

        Text {
            text: "MediaInfo 与色彩渲染管线"
            color: "#ffffff"
            font.family: Theme.fontSans; font.pixelSize: 15; font.weight: Font.DemiBold
        }

        Repeater {
            model: [
                { k: "渲染后端", v: player.backendMode },
                { k: "硬件解码", v: (player.hwdecActive || "software")
                                  + " · " + (player.mediaInfo.pixelFormat || "-")
                                  + ((player.mediaInfo.bitDepth || 0) > 0 ? (" (" + player.mediaInfo.bitDepth + "-bit)") : "")
                                  + (player.mediaInfo.surfaceFormat && player.mediaInfo.surfaceFormat !== player.mediaInfo.pixelFormat ? (" / " + player.mediaInfo.surfaceFormat) : "") },
                { k: "视频规格", v: player.isAudioOnly
                                  ? "纯音频模式（无视频轨）"
                                  : (((player.mediaInfo.videoCodec || "-").toUpperCase()) + " · " + (player.mediaInfo.width || 0) + "×" + (player.mediaInfo.height || 0) + " @ " + ((player.mediaInfo.fps || 0).toFixed(2)) + "fps") },
                { k: "视频码率", v: sheet.formatVideoBitrate() },
                { k: "色彩空间", v: (player.mediaInfo.primaries || "bt.709") + " / " + (player.mediaInfo.gamma || "bt.1886") },
                { k: "HDR 观感", v: player.toneMode + " · " + player.toneMapping + " · Lift " + player.toneLiftFactor.toFixed(2) + "×" },
                { k: "HDR 峰值", v: player.mediaInfo.isHdr ? ("HDR · Peak " + ((player.mediaInfo.maxCll || (player.mediaInfo.sigPeak || 1) * 203).toFixed(0)) + " nits") : "SDR" },
                { k: "音频规格", v: ((player.mediaInfo.audioCodec || "-").toUpperCase())
                                  + ((player.mediaInfo.audioBitDepth || 0) > 0 ? (" " + player.mediaInfo.audioBitDepth + "-bit") : "")
                                  + " · " + (player.mediaInfo.audioChannels || "-")
                                  + " · " + (player.mediaInfo.audioSampleRate || 0) + " Hz"
                                  + ((player.mediaInfo.audioBitrateKbps || 0) > 1 ? (" · " + Math.round(player.mediaInfo.audioBitrateKbps) + " kbps") : "") },
                { k: "图形芯片", v: vulkan.primaryGpuName + " (" + vulkan.vulkanApiVersion + ")" },
                { k: "显存遥测", v: Math.round(vulkan.vramUsedMB) + " / " + Math.round(vulkan.vramBudgetMB) + " MB (总 " + Math.round(vulkan.vramTotalMB) + " MB · " + vulkan.budgetTier + ")" },
                { k: "PipeWire", v: pipewire.available ? ("v" + pipewire.runtimeVersion + " · " + pipewire.audioSinks.length + " sinks") : "Unavailable" }
            ]

            Row {
                required property var modelData
                width: infoCol.width
                spacing: 8

                Text { text: modelData.k; color: "#a5adbd"; font.family: Theme.fontSans; font.pixelSize: 12; width: 66 }
                Text { text: modelData.v; color: "#f3f5f8"; font.family: Theme.fontMono; font.pixelSize: 11; wrapMode: Text.Wrap; width: infoCol.width - 74 }
            }
        }
    }
}
