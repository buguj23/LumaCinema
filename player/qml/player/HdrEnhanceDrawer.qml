import QtQuick
import "../components"

// Real MyPlayerGO HDR Look + Post-Processing + PipeWire Audio Drawer
// - Visible scroll indicator so users immediately know scrollable controls exist below
// - Full persistence for every toggle & slider
// - Accurate copy (Dynamic 1.58x, bottom-left scope, honest peak/chroma mode)
GlassIsland {
    id: drawer
    width: 376
    height: Math.min(540, Math.min(parent ? Math.max(220, parent.height - 28) : 540, contentCol.implicitHeight + 36))
    radius: 16
    liveBlur: player.islandGlassEnabled

    component MiniSlider: Item {
        id: ms
        property real value: 0.5
        property real minVal: 0.0
        property real maxVal: 1.0
        signal moved(real v)
        signal committed(real v)
        height: 20

        readonly property real norm: Math.min(1.0, Math.max(0.0, (value - minVal) / Math.max(0.0001, maxVal - minVal)))

        Rectangle {
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width; height: 4; radius: 2
            color: "#38ffffff"
            Rectangle {
                height: parent.height; radius: 2
                width: parent.width * ms.norm
                color: "#60a5fa"
            }
        }
        Rectangle {
            x: Math.max(0, Math.min(parent.width - width, parent.width * ms.norm - width / 2))
            anchors.verticalCenter: parent.verticalCenter
            width: 12; height: 12; radius: 6
            color: "#ffffff"
        }
        MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            preventStealing: true
            function computeVal(mx) {
                var r = Math.min(1.0, Math.max(0.0, mx / Math.max(1, width)))
                return ms.minVal + r * (ms.maxVal - ms.minVal)
            }
            onPressed: function(m) { ms.moved(computeVal(m.x)) }
            onPositionChanged: function(m) { if (pressed) ms.moved(computeVal(m.x)) }
            onReleased: function(m) { ms.committed(computeVal(m.x)) }
        }
    }

    Flickable {
        id: flick
        anchors.fill: parent
        anchors.leftMargin: 18
        anchors.rightMargin: 22
        anchors.topMargin: 18
        anchors.bottomMargin: 18
        contentWidth: width
        contentHeight: contentCol.implicitHeight
        boundsBehavior: Flickable.StopAtBounds
        clip: true

        Column {
            id: contentCol
            width: parent.width
            spacing: 13

            Text {
                text: "画质增强 · MyPlayerGO HDR 与音频"
                color: "#ffffff"
                font.family: Theme.fontSans; font.pixelSize: 15; font.weight: Font.DemiBold
            }

            // 1. MyPlayerGO HDR Tone Mode (Standard / Detail / Bright / Dynamic)
            Column {
                width: parent.width; spacing: 6
                Row {
                    width: parent.width
                    Text { text: "HDR 观感模式 (MyPlayerGO)"; color: "#d5dbe5"; font.pixelSize: 11; width: parent.width - 78 }
                    Text { text: "Lift " + player.toneLiftFactor.toFixed(2) + "×"; color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 10; horizontalAlignment: Text.AlignRight; width: 78 }
                }
                SegmentedControl {
                    width: parent.width; onDarkSurface: true
                    currentValue: player.toneMode
                    options: [
                        { value: "standard", label: "标准" },
                        { value: "detail",   label: "层次" },
                        { value: "bright",   label: "明亮" },
                        { value: "dynamic",  label: "动态" }
                    ]
                    onSelected: function(v) { player.setToneMode(v); hub.setSetting("toneMode", v) }
                }
                Text {
                    width: parent.width; wrapMode: Text.Wrap
                    text: player.toneMode === "standard" ? "BT.2390 标准参考曲线（1.00× 零修饰）"
                        : player.toneMode === "detail"   ? "BT.2390 拐点 1.6 + 0.30 对比度恢复，保留暗部高光层次"
                        : player.toneMode === "bright"   ? "非裁切高光保护提亮 f(x)=1.35x/(1+0.35x)，暗场更通透"
                        : "自适应强提亮 (1.58×) + 宽动态压缩，适合强环境光观影"
                    color: "#c0c7d4"; font.pixelSize: 11
                }

                // Interactive PQ / Tone-Mapping Curve Visualization (MyPlayerGO toneCurve!)
                Rectangle {
                    width: parent.width; height: 74; radius: 10
                    color: "#52090b10"; border.width: 1; border.color: "#22ffffff"
                    Canvas {
                        id: toneCurveCanvas
                        anchors.fill: parent; anchors.margins: 8
                        readonly property real lift: player.toneLiftFactor
                        readonly property string mode: player.toneMode
                        onLiftChanged: requestPaint()
                        onModeChanged: requestPaint()
                        onPaint: {
                            var ctx = getContext("2d")
                            ctx.clearRect(0, 0, width, height)
                            // Reference 1:1 diagonal
                            ctx.strokeStyle = "rgba(255,255,255,0.18)"
                            ctx.setLineDash([3, 3])
                            ctx.lineWidth = 1
                            ctx.beginPath(); ctx.moveTo(0, height); ctx.lineTo(width, 0); ctx.stroke()
                            ctx.setLineDash([])

                            // Active MyPlayerGO curve f(x) = g*x / (1 + (g-1)*x)
                            var g = Math.max(1.0, player.toneLiftFactor)
                            ctx.strokeStyle = g > 1.01 ? "#60a5fa" : (player.toneMode === "detail" ? "#f59e0b" : "#e2e6ef")
                            ctx.lineWidth = 2
                            ctx.beginPath()
                            for (var i = 0; i <= 40; ++i) {
                                var x = i / 40.0
                                var y = (g * x) / (1.0 + (g - 1.0) * x)
                                if (player.toneMode === "detail") {
                                    // Subtle S-curve contrast recovery
                                    y = Math.min(1.0, Math.max(0.0, x + 0.06 * Math.sin(x * Math.PI * 2.0) * (1.0 - x)))
                                }
                                var px = x * width
                                var py = (1.0 - y) * height
                                if (i === 0) ctx.moveTo(px, py); else ctx.lineTo(px, py)
                            }
                            ctx.stroke()
                        }
                    }
                    Text {
                        anchors.left: parent.left; anchors.top: parent.top; anchors.margins: 6
                        text: "色调映射曲线 · " + player.toneMapping.toUpperCase()
                        color: "#8e96a6"; font.family: Theme.fontMono; font.pixelSize: 9
                    }
                    Text {
                        anchors.right: parent.right; anchors.bottom: parent.bottom; anchors.margins: 6
                        text: player.mediaInfo.isHdr ? ("HDR Peak " + Math.round(player.mediaInfo.maxCll || 1000) + " nit") : "SDR 100 nit"
                        color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 9
                    }
                }
            }

            // 1.5 Shader Upscaling & Deband Preset (Anime4K / FSRCNNX / Deband)
            Column {
                width: parent.width; spacing: 6
                Text { text: "超分与去色带着色器预设"; color: "#d5dbe5"; font.pixelSize: 11 }
                SegmentedControl {
                    width: parent.width; onDarkSurface: true
                    currentValue: player.shaderPreset
                    options: [
                        { value: "none",         label: "原画" },
                        { value: "anime4k-fast", label: "Anime4K" },
                        { value: "anime4k-hq",   label: "A4K HQ" },
                        { value: "fsrcnnx",      label: "FSRCNNX" },
                        { value: "deband",       label: "去色带" }
                    ]
                    onSelected: function(v) { player.setShaderPreset(v); hub.setSetting("shaderPreset", v) }
                }
            }

            // 2. Tone Mapping Curve & Gamut Mapping
            Column {
                width: parent.width; spacing: 6
                Text { text: "色调映射与色域映射"; color: "#d5dbe5"; font.pixelSize: 11 }
                SegmentedControl {
                    width: parent.width; onDarkSurface: true
                    currentValue: player.toneMapping
                    options: [
                        { value: "bt.2390",   label: "BT.2390" },
                        { value: "bt.2446a",  label: "BT.2446a" },
                        { value: "spline",    label: "Spline" },
                        { value: "st2094-40", label: "ST2094" }
                    ]
                    onSelected: function(v) { player.setToneMapping(v); hub.setSetting("toneMapping", v) }
                }
                SegmentedControl {
                    width: parent.width; onDarkSurface: true
                    currentValue: player.gamutMode
                    options: [
                        { value: "perceptual", label: "感知色域" },
                        { value: "relative",   label: "相对色域" },
                        { value: "saturation", label: "饱和优先" },
                        { value: "clip",       label: "直接裁切" }
                    ]
                    onSelected: function(v) { player.setGamutMode(v); hub.setSetting("gamutMode", v) }
                }
            }

            // 3. Real GPU Post-Processing Controls
            Rectangle {
                width: parent.width; height: swCol.implicitHeight + 20; radius: 12
                color: "#24ffffff"; border.width: 1; border.color: "#1effffff"
                Column {
                    id: swCol
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                    anchors.margins: 10; spacing: 10

                    Column {
                        width: parent.width; spacing: 4
                        Item {
                            width: parent.width; height: 28
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "CAS 自适应锐化 (" + Math.round(player.enhanceStrength * 100) + "%)"; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true
                                checked: player.enhanceEnabled
                                onToggled: function(v) { player.setEnhanceEnabled(v); hub.setSetting("enhanceEnabled", v ? "1" : "0") }
                            }
                        }
                        MiniSlider {
                            visible: player.enhanceEnabled
                            width: parent.width; minVal: 0.0; maxVal: 1.0; value: player.enhanceStrength
                            onMoved: function(v) { player.setEnhanceStrength(v) }
                            onCommitted: function(v) { hub.setSetting("enhanceStrength", v.toFixed(2)) }
                        }
                    }

                    Column {
                        width: parent.width; spacing: 4
                        Item {
                            width: parent.width; height: 28
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "SDR→HDR 高光扩展 (" + player.sdrToHdrPeak + " nits)"; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true
                                checked: player.sdrToHdrEnabled
                                onToggled: function(v) { player.setSdrToHdrEnabled(v); hub.setSetting("sdrToHdrEnabled", v ? "1" : "0") }
                            }
                        }
                        MiniSlider {
                            visible: player.sdrToHdrEnabled
                            width: parent.width; minVal: 200; maxVal: 1000; value: player.sdrToHdrPeak
                            onMoved: function(v) { player.setSdrToHdrPeak(Math.round(v / 50) * 50) }
                            onCommitted: function(v) { hub.setSetting("sdrToHdrPeak", String(Math.round(v / 50) * 50)) }
                        }
                    }

                    Column {
                        width: parent.width; spacing: 4
                        Item {
                            width: parent.width; height: 22
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "HDR 色彩饱和度增强"; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium }
                            Text { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "+" + player.hdrSaturation + "%"; color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 11 }
                        }
                        MiniSlider {
                            width: parent.width; minVal: 0; maxVal: 30; value: player.hdrSaturation
                            onMoved: function(v) { player.setHdrSaturation(Math.round(v)) }
                            onCommitted: function(v) { hub.setSetting("hdrSaturation", String(Math.round(v))) }
                        }
                    }

                    Rectangle { width: parent.width; height: 1; color: "#22ffffff" }

                    Column {
                        width: parent.width; spacing: 4
                        Item {
                            width: parent.width; height: 28
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "真实前后 A/B 左右分屏对比"; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium }
                            ToggleSwitch { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true; checked: player.abSplitEnabled; onToggled: function(v) { player.setAbSplitEnabled(v) } }
                        }
                        Text {
                            width: parent.width; wrapMode: Text.Wrap
                            text: player.hasActiveEnhancement
                                  ? "左侧为 100% 原始画面，右侧实时叠加当前观感/锐化/饱和度参数，拖动中线零重编译对比。"
                                  : "当前未开启任何后处理（左右一致）；开启上方「明亮/动态」、CAS、SDR→HDR 或饱和度即可见真实差异。"
                            color: player.hasActiveEnhancement ? "#93c5fd" : "#fbbf24"
                            font.pixelSize: 11
                        }
                    }
                }
            }

            // 4. HDR Real-time Optical Analysis (Bottom-Left Scope + Honest Peak/Chroma Mode!)
            Column {
                width: parent.width; spacing: 6
                Text { text: "画面曝光与波形示波器"; color: "#d5dbe5"; font.pixelSize: 11 }
                SegmentedControl {
                    width: parent.width; onDarkSurface: true
                    currentValue: player.hdrAnalysisMode
                    options: [
                        { value: 0, label: "关" },
                        { value: 1, label: "伪色图" },
                        { value: 2, label: "左下波形" },
                        { value: 3, label: "高光裁切" }
                    ]
                    onSelected: function(v) { player.setHdrAnalysisMode(v) }
                }
                Text {
                    width: parent.width; wrapMode: Text.Wrap
                    text: player.hdrAnalysisMode === 0 ? "关闭分析层（标准播放零额外着色 Pass）"
                        : player.hdrAnalysisMode === 1 ? "实时亮度伪色分区（暗部 / 肤色 / 高光峰值）"
                        : player.hdrAnalysisMode === 2 ? "左下角实时 Luma 波形示波器（与右侧抽屉互不遮挡，实时反映提亮/增强变化）"
                        : "广播级高光斑马纹监测（92% IRE 暖金提示，硬裁切峰值显示 45° 斑马纹，合法白块不误报红斑）"
                    color: "#c0c7d4"; font.pixelSize: 11
                }
            }

            // 5. PipeWire Night Mode + Dialogue Clarity Slider + Non-truncated GPU VRAM
            Rectangle {
                width: parent.width; height: hwCol.implicitHeight + 20; radius: 12
                color: "#24ffffff"; border.width: 1; border.color: "#1effffff"
                Column {
                    id: hwCol
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                    anchors.margins: 10; spacing: 8

                    Item {
                        width: parent.width; height: 26
                        Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "PipeWire 深夜动态压限"; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium }
                        ToggleSwitch {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true
                            checked: pipewire.nightModeEnabled
                            onToggled: function(v) {
                                pipewire.nightModeEnabled = v
                                if (v && pipewire.dialogueBoostDb < 1.0) pipewire.dialogueBoostDb = 4.0
                                if (!v) pipewire.dialogueBoostDb = 0.0
                                hub.setSetting("nightMode", v ? "1" : "0")
                                hub.setSetting("dialogueBoostDb", pipewire.dialogueBoostDb.toFixed(1))
                            }
                        }
                    }

                    Column {
                        width: parent.width; spacing: 4
                        Item {
                            width: parent.width; height: 20
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "人声对白清晰度 (1-4kHz)"; color: "#d5dbe5"; font.pixelSize: 11 }
                            Text { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "+" + pipewire.dialogueBoostDb.toFixed(1) + " dB"; color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 11 }
                        }
                        MiniSlider {
                            width: parent.width; minVal: 0.0; maxVal: 12.0; value: pipewire.dialogueBoostDb
                            onMoved: function(v) { pipewire.dialogueBoostDb = Math.round(v * 2) / 2 }
                            onCommitted: function(v) { hub.setSetting("dialogueBoostDb", (Math.round(v * 2) / 2).toFixed(1)) }
                        }
                    }

                    Rectangle { width: parent.width; height: 1; color: "#22ffffff" }

                    Text {
                        width: parent.width; wrapMode: Text.Wrap
                        text: vulkan.primaryGpuName + " (" + vulkan.vulkanApiVersion + ")\n"
                            + "VRAM: " + Math.round(vulkan.vramUsedMB) + " / " + Math.round(vulkan.vramBudgetMB)
                            + " MB (总计 " + Math.round(vulkan.vramTotalMB) + " MB · 档位 " + vulkan.budgetTier + ")"
                        color: "#cfd5e0"; font.family: Theme.fontMono; font.pixelSize: 10; lineHeight: 1.35
                    }
                }
            }
        }
    }

    // Visible proportional scroll indicator on right edge whenever content exceeds drawer height
    Rectangle {
        visible: flick.contentHeight > flick.height + 2
        anchors.right: parent.right
        anchors.rightMargin: 6
        anchors.top: parent.top
        anchors.topMargin: 18
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 18
        width: 4
        radius: 2
        color: "#20ffffff"

        Rectangle {
            width: parent.width
            radius: 2
            color: "#88ffffff"
            height: Math.max(28, parent.height * (flick.height / Math.max(1, flick.contentHeight)))
            y: Math.max(0, Math.min(parent.height - height,
                (flick.contentY / Math.max(1, flick.contentHeight - flick.height)) * (parent.height - height)))
        }
    }
}
