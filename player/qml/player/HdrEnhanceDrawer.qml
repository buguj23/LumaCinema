pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Tabbed Cinema HDR Look + Shaders + PipeWire Audio Drawer
// Split into two clean tabs (画质与 HDR | 着色器与音频) so every control fits without clipping.
GlassIsland {
    id: drawer
    width: 376
    height: Math.min(620, Math.min(parent ? Math.max(240, parent.height - 178) : 620, contentCol.implicitHeight + 32))
    radius: 16

    onVisibleChanged: {
        if (visible) {
            Vulkan.ensureInitialized()
            PipeWire.ensureAudioSubsystemInitialized()
            Player.ensureVapourSynthProbed()
        }
    }

    property string activeTab: "picture" // "picture" | "shaders"

    component MiniSlider: Item {
        id: ms
        property real value: 0.5
        property real minVal: 0.0
        property real maxVal: 1.0
        signal moved(real v)
        signal committed(real v)
        height: 22

        readonly property real norm: Math.min(1.0, Math.max(0.0, (value - minVal) / Math.max(0.0001, maxVal - minVal)))

        Rectangle {
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width; height: 4; radius: 2
            color: "#32ffffff"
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
            scale: (msMa.pressed || msMa.containsMouse) && !Theme.reducedMotion ? 1.22 : 1.0
            color: "#ffffff"
            border.width: msMa.pressed ? 2 : 0
            border.color: "#8860a5fa"
            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
        }
        MouseArea {
            id: msMa
            anchors.fill: parent
            hoverEnabled: true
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
        anchors.leftMargin: 16
        anchors.rightMargin: 20
        anchors.topMargin: 16
        anchors.bottomMargin: 16
        contentWidth: width
        contentHeight: contentCol.implicitHeight
        boundsBehavior: Flickable.StopAtBounds
        clip: true

        Column {
            id: contentCol
            width: parent.width
            spacing: 8

            // Header + Clean 2-Tab Gliding Switcher
            Row {
                width: parent.width
                spacing: 8
                Text {
                    text: "画质与音效"
                    color: "#ffffff"
                    font.family: Theme.fontSans; font.pixelSize: 15; font.weight: Font.DemiBold
                    anchors.verticalCenter: parent.verticalCenter
                    width: parent.width - 106
                }
                Rectangle {
                    visible: Player.hasMedia && !Player.isAudioOnly
                    height: 20; width: srcTagTxt.implicitWidth + 12; radius: 10
                    color: Player.mediaInfo.isHdr ? "#2ef59e0b" : "#1cffffff"
                    border.width: 1; border.color: Player.mediaInfo.isHdr ? "#66fbbf24" : "#2affffff"
                    anchors.verticalCenter: parent.verticalCenter
                    Text {
                        id: srcTagTxt; anchors.centerIn: parent
                        text: Player.mediaInfo.isHdr ? (Player.hdrFormatTag || "HDR") : "SDR 100 nit"
                        color: Player.mediaInfo.isHdr ? "#fde68a" : "#cfd5e0"
                        font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                    }
                }
            }

            SegmentedControl {
                width: parent.width; onDarkSurface: true
                currentValue: drawer.activeTab
                options: [
                    { value: "picture", label: "画质与 HDR" },
                    { value: "shaders", label: "着色器 · 音频" }
                ]
                onSelected: function(v) { drawer.activeTab = v; flick.contentY = 0 }
            }

            // =================================================================
            // TAB 1: PICTURE, HDR TONE CURVE, ENHANCEMENT & ANALYSIS SCOPE
            // =================================================================
            BentoMotion {
                visible: drawer.activeTab === "picture"
                active: drawer.visible && drawer.activeTab === "picture"
                width: parent.width
                height: pictureTabCol.implicitHeight
                enterOffsetY: 6
                enterDuration: Theme.durFeedbackSlow
                exitDuration: Theme.durFeedbackFast

                Column {
                    id: pictureTabCol
                    width: parent.width
                    spacing: 8

                // Concise 1-line honest SDR note (replaces giant 3-line warning block)
                Rectangle {
                    visible: Player.hasMedia && !Player.mediaInfo.isHdr && !Player.isAudioOnly
                    width: parent.width; height: 28; radius: 8
                    color: "#1cf59e0b"; border.width: 1; border.color: "#44fbbf24"
                    Row {
                        anchors.left: parent.left; anchors.right: parent.right
                        anchors.leftMargin: 10; anchors.rightMargin: 10
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 6
                        Rectangle { width: 6; height: 6; radius: 3; color: "#fbbf24"; anchors.verticalCenter: parent.verticalCenter }
                        Text {
                            text: "SDR 片源 · 色调/色域仅对 HDR 生效，观感提亮与锐化立即可用"
                            color: "#fde68a"; font.pixelSize: 10; elide: Text.ElideRight
                            width: parent.width - 14; anchors.verticalCenter: parent.verticalCenter
                        }
                    }
                }

                // 1. HDR Tone Look + Interactive Curve
                Column {
                    width: parent.width; spacing: 6
                    Row {
                        width: parent.width
                        Text { text: "观感提亮模式"; color: "#cfd5e0"; font.pixelSize: 11; width: parent.width - 80 }
                        Text { text: "Lift " + Player.toneLiftFactor.toFixed(2) + "×"; color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 10; horizontalAlignment: Text.AlignRight; width: 80 }
                    }
                    SegmentedControl {
                        width: parent.width; onDarkSurface: true
                        currentValue: Player.toneMode
                        options: [
                            { value: "standard", label: "标准" },
                            { value: "detail",   label: "层次" },
                            { value: "bright",   label: "明亮" },
                            { value: "dynamic",  label: "动态" }
                        ]
                        onSelected: function(v) { Player.setToneMode(v); Hub.setSetting("toneMode", v) }
                    }

                    // Interactive Algorithm-Aware Tone-Mapping Curve
                    Rectangle {
                        width: parent.width; height: 58; radius: 10
                        color: "#52080a0f"; border.width: 1; border.color: "#22ffffff"
                        Canvas {
                            id: toneCurveCanvas
                            anchors.fill: parent; anchors.margins: 8
                            readonly property real lift: Player.toneLiftFactor
                            readonly property string mode: Player.toneMode
                            readonly property string algo: Player.toneMapping
                            onLiftChanged: requestPaint()
                            onModeChanged: requestPaint()
                            onAlgoChanged: requestPaint()
                            onPaint: {
                                var ctx = getContext("2d")
                                ctx.clearRect(0, 0, width, height)
                                ctx.strokeStyle = "rgba(255,255,255,0.16)"
                                ctx.setLineDash([3, 3])
                                ctx.lineWidth = 1
                                ctx.beginPath(); ctx.moveTo(0, height); ctx.lineTo(width, 0); ctx.stroke()
                                ctx.setLineDash([])

                                var g = Math.max(1.0, Player.toneLiftFactor)
                                var algo = Player.toneMapping
                                ctx.strokeStyle = g > 1.01 ? "#60a5fa"
                                                : (Player.toneMode === "detail" ? "#f59e0b"
                                                : (algo === "bt.2446a" ? "#34d399"
                                                : (algo === "spline" ? "#c084fc"
                                                : (algo === "st2094-40" ? "#fb923c" : "#e2e6ef"))))
                                ctx.lineWidth = 2
                                ctx.beginPath()
                                // Authentic physical HDR EETF tone-mapping response curves (ITU-R BT.2390 Hermite, BT.2446a, Spline, ST2094-40)
                                var peakNits = Player.mediaInfo.isHdr ? Math.max(250, Number(Player.mediaInfo.maxCll || 1000)) : 203.0
                                var srcRatio = Math.max(1.0, peakNits / 203.0)
                                for (let i = 0; i <= 64; ++i) {
                                    let x = i / 64.0
                                    let tm = x
                                    if (algo === "bt.2390") {
                                        // Genuine ITU-R BT.2390 EETF Hermite spline roll-off from knee point ks -> 1.0
                                        let ks = Math.max(0.32, 1.5 / srcRatio - 0.5)
                                        ks = Math.min(0.70, Math.max(0.38, ks))
                                        if (x > ks) {
                                            let b = (x - ks) / Math.max(0.01, 1.0 - ks)
                                            let b2 = b * b, b3 = b2 * b
                                            tm = (2 * b3 - 3 * b2 + 1) * ks
                                                 + (b3 - 2 * b2 + b) * (1.0 - ks)
                                                 + (-2 * b3 + 3 * b2) * 1.0
                                        }
                                    } else if (algo === "bt.2446a") {
                                        // ITU-R BT.2446 Method A logarithmic highlight compression
                                        tm = Math.log(1.0 + (2.0 + srcRatio * 0.5) * x) / Math.log(3.0 + srcRatio * 0.5)
                                    } else if (algo === "spline") {
                                        // libplacebo adaptive Hermite spline: linear shadow toe + smooth highlight roll-off
                                        let knee = 0.52
                                        if (x <= knee) {
                                            tm = x * 1.08
                                        } else {
                                            let u = (x - knee) / (1.0 - knee)
                                            let y0 = knee * 1.08
                                            tm = y0 + (1.0 - y0) * (1.0 - Math.pow(1.0 - u, 2.35))
                                        }
                                    } else if (algo === "st2094-40") {
                                        // SMPTE ST 2094-40 (HDR10+): Bezier highlight preservation with sharp upper knee
                                        let k40 = 0.62
                                        if (x <= k40) {
                                            tm = x * 1.06
                                        } else {
                                            let u40 = (x - k40) / (1.0 - k40)
                                            let y40 = k40 * 1.06
                                            tm = y40 + (1.0 - y40) * (1.0 - Math.pow(1.0 - u40, 2.8))
                                        }
                                    }
                                    let y = (g * tm) / (1.0 + (g - 1.0) * tm)
                                    if (Player.toneMode === "detail") {
                                        y = y + 0.04 * Math.sin(x * Math.PI * 2.0) * (1.0 - x)
                                    }
                                    y = Math.min(1.0, Math.max(0.0, y))
                                    let px = x * width
                                    let py = (1.0 - y) * height
                                    if (i === 0) ctx.moveTo(px, py); else ctx.lineTo(px, py)
                                }
                                ctx.stroke()
                            }
                        }
                        Text {
                            anchors.left: parent.left; anchors.top: parent.top; anchors.margins: 6
                            text: "响应曲线 · " + Player.toneMapping.toUpperCase()
                            color: "#8e96a6"; font.family: Theme.fontMono; font.pixelSize: 9
                        }
                        Text {
                            anchors.right: parent.right; anchors.bottom: parent.bottom; anchors.margins: 6
                            text: Player.mediaInfo.isHdr ? ("Peak " + Math.round(Player.mediaInfo.maxCll || 1000) + " nit") : "100 nit"
                            color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 9
                        }
                    }
                }

                // 2. Tone Mapping & Gamut (quietly dimmed on SDR)
                Column {
                    width: parent.width; spacing: 6
                    opacity: Player.mediaInfo.isHdr ? 1.0 : 0.62
                    Text { text: "HDR 色调与色域映射"; color: "#cfd5e0"; font.pixelSize: 11 }
                    SegmentedControl {
                        width: parent.width; onDarkSurface: true
                        currentValue: Player.toneMapping
                        options: [
                            { value: "bt.2390",   label: "BT.2390" },
                            { value: "bt.2446a",  label: "BT.2446a" },
                            { value: "spline",    label: "Spline" },
                            { value: "st2094-40", label: "ST2094" }
                        ]
                        onSelected: function(v) { Player.setToneMapping(v); Hub.setSetting("toneMapping", v) }
                    }
                    SegmentedControl {
                        width: parent.width; onDarkSurface: true
                        currentValue: Player.gamutMode
                        options: [
                            { value: "perceptual", label: "感知色域" },
                            { value: "relative",   label: "相对色域" },
                            { value: "saturation", label: "饱和优先" },
                            { value: "clip",       label: "直接裁切" }
                        ]
                        onSelected: function(v) { Player.setGamutMode(v); Hub.setSetting("gamutMode", v) }
                    }
                }

                // 2.5 Film Display Gamut & Source Primaries Override (works on both SDR & HDR)
                Rectangle {
                    width: parent.width; height: gamutCol.implicitHeight + 24; radius: 12
                    color: "#18ffffff"; border.width: 1; border.color: "#20ffffff"
                    Column {
                        id: gamutCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                        anchors.margins: 12; spacing: 8
                        Column {
                            width: parent.width; spacing: 3
                            Text { text: "影片显示色域"; color: "#cfd5e0"; font.pixelSize: 11 }
                            Text {
                                width: parent.width
                                text: Player.colorPipelineSummary
                                color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 10
                                elide: Text.ElideRight
                            }
                        }
                        SegmentedControl {
                            width: parent.width; onDarkSurface: true
                            currentValue: Player.filmGamutMode
                            options: [
                                { value: "reference", label: "标准参考" },
                                { value: "cinema_p3", label: "影院 DP3" },
                                { value: "native",    label: "原生直通" }
                            ]
                            onSelected: function(v) { Player.setFilmGamutMode(v); Hub.setSetting("filmGamutMode", v) }
                        }
                        Row {
                            width: parent.width
                            Text { text: "片源色域标记覆写"; color: "#9ea6b5"; font.pixelSize: 10; width: parent.width - 112 }
                            Text {
                                text: DisplayColor.summaryTag
                                color: "#a5b4fc"; font.family: Theme.fontMono; font.pixelSize: 9
                                horizontalAlignment: Text.AlignRight; width: 112
                            }
                        }
                        SegmentedControl {
                            width: parent.width; onDarkSurface: true
                            currentValue: Player.sourcePrimariesOverride
                            options: [
                                { value: "auto",       label: "自动" },
                                { value: "bt.709",     label: "Rec.709" },
                                { value: "display-p3", label: "DP3" },
                                { value: "bt.2020",    label: "BT.2020" }
                            ]
                            onSelected: function(v) { Player.setSourcePrimariesOverride(v); Hub.setSetting("sourcePrimariesOverride", v) }
                        }
                    }
                }

                // 3. Real-time GPU Post-Processing Card
                Rectangle {
                    width: parent.width; height: swCol.implicitHeight + 24; radius: 12
                    color: "#1cffffff"; border.width: 1; border.color: "#1cffffff"
                    Column {
                        id: swCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                        anchors.margins: 12; spacing: 8

                        Column {
                            width: parent.width; spacing: 4
                            Item {
                                width: parent.width; height: 24
                                Text {
                                    anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                    text: "CAS 自适应锐化 (" + Math.round(Player.enhanceStrength * 100) + "%"
                                          + (Player.shaderPreset !== "none" ? " · 神经柔化" : "") + ")"
                                    color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium
                                }
                                ToggleSwitch {
                                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true
                                    checked: Player.enhanceEnabled
                                    onToggled: function(v) { Player.setEnhanceEnabled(v); Hub.setSetting("enhanceEnabled", v ? "1" : "0") }
                                }
                            }
                            MiniSlider {
                                visible: Player.enhanceEnabled
                                width: parent.width; minVal: 0.0; maxVal: 1.0; value: Player.enhanceStrength
                                onMoved: function(v) { Player.setEnhanceStrength(v) }
                                onCommitted: function(v) { Hub.setSetting("enhanceStrength", v.toFixed(2)) }
                            }
                        }

                        Column {
                            width: parent.width; spacing: 4
                            Item {
                                width: parent.width; height: 24
                                Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "SDR→HDR 高光扩展 (" + Player.sdrToHdrPeak + " nits)"; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium }
                                ToggleSwitch {
                                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true
                                    checked: Player.sdrToHdrEnabled
                                    onToggled: function(v) { Player.setSdrToHdrEnabled(v); Hub.setSetting("sdrToHdrEnabled", v ? "1" : "0") }
                                }
                            }
                            MiniSlider {
                                visible: Player.sdrToHdrEnabled
                                width: parent.width; minVal: 200; maxVal: 1000; value: Player.sdrToHdrPeak
                                onMoved: function(v) { Player.setSdrToHdrPeak(Math.round(v / 50) * 50) }
                                onCommitted: function(v) { Hub.setSetting("sdrToHdrPeak", String(Math.round(v / 50) * 50)) }
                            }
                        }

                        Column {
                            width: parent.width; spacing: 4
                            Item {
                                width: parent.width; height: 20
                                Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "Oklab 感知色度增强"; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium }
                                Text { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "+" + Player.hdrSaturation + "%"; color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 11 }
                            }
                            MiniSlider {
                                width: parent.width; minVal: 0; maxVal: 30; value: Player.hdrSaturation
                                onMoved: function(v) { Player.setHdrSaturation(Math.round(v)) }
                                onCommitted: function(v) { Hub.setSetting("hdrSaturation", String(Math.round(v))) }
                            }
                        }

                        Rectangle { width: parent.width; height: 1; color: "#20ffffff" }

                        Item {
                            width: parent.width; height: 24
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "A/B 前后实时分屏对比"; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium }
                            ToggleSwitch { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true; checked: Player.abSplitEnabled; onToggled: function(v) { Player.setAbSplitEnabled(v) } }
                        }

                        Rectangle { width: parent.width; height: 1; color: "#20ffffff" }

                        // Basic Picture Calibration (Brightness / Contrast / Saturation / Gamma + Reset)
                        Item {
                            width: parent.width; height: 22
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "基础画面微调"; color: "#cfd5e0"; font.pixelSize: 11; font.weight: Font.Medium }
                            IconButton {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                label: "复位"; compact: true; buttonHeight: 20; onDarkSurface: true; outlined: true
                                visible: Player.brightness !== 0 || Player.contrast !== 0 || Player.saturation !== 0 || Player.gammaAdjust !== 0
                                onClicked: Player.resetPictureAdjustments()
                            }
                        }
                        Column {
                            width: parent.width; spacing: 3
                            Item {
                                width: parent.width; height: 18
                                Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "亮度"; color: "#b6bfce"; font.pixelSize: 11 }
                                Text { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: (Player.brightness > 0 ? "+" : "") + Player.brightness; color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 10 }
                            }
                            MiniSlider { width: parent.width; minVal: -50; maxVal: 50; value: Player.brightness; onMoved: function(v) { Player.setBrightness(Math.round(v)) } }
                        }
                        Column {
                            width: parent.width; spacing: 3
                            Item {
                                width: parent.width; height: 18
                                Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "对比度"; color: "#b6bfce"; font.pixelSize: 11 }
                                Text { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: (Player.contrast > 0 ? "+" : "") + Player.contrast; color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 10 }
                            }
                            MiniSlider { width: parent.width; minVal: -50; maxVal: 50; value: Player.contrast; onMoved: function(v) { Player.setContrast(Math.round(v)) } }
                        }
                        Column {
                            width: parent.width; spacing: 3
                            Item {
                                width: parent.width; height: 18
                                Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "饱和度"; color: "#b6bfce"; font.pixelSize: 11 }
                                Text { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: (Player.saturation > 0 ? "+" : "") + Player.saturation; color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 10 }
                            }
                            MiniSlider { width: parent.width; minVal: -50; maxVal: 50; value: Player.saturation; onMoved: function(v) { Player.setSaturation(Math.round(v)) } }
                        }
                    }
                }

                // 4. Visual Reference Overlay
                Column {
                    width: parent.width; spacing: 8
                    Text { text: "画面亮度参考叠加 (G)"; color: "#cfd5e0"; font.pixelSize: 11 }
                    SegmentedControl {
                        width: parent.width; onDarkSurface: true
                        currentValue: Player.hdrAnalysisMode
                        options: [
                            { value: 0, label: "关" },
                            { value: 1, label: "伪色图" },
                            { value: 2, label: "亮度波形" },
                            { value: 3, label: "高光斑马" }
                        ]
                        onSelected: function(v) { Player.setHdrAnalysisMode(v) }
                    }
                    Text {
                        width: parent.width; wrapMode: Text.Wrap
                        text: "基于输出帧的视觉参考叠加（非外接校色仪测量）"
                        color: "#8e96a6"; font.pixelSize: 10
                    }
                }
                }
            }

            // =================================================================
            // TAB 2: SCALERS, CUSTOM GLSL CHAIN, PIPEWIRE AUDIO & GPU TELEMETRY
            // =================================================================
            BentoMotion {
                visible: drawer.activeTab === "shaders"
                active: drawer.visible && drawer.activeTab === "shaders"
                width: parent.width
                height: shadersTabCol.implicitHeight
                enterOffsetY: 6
                enterDuration: Theme.durFeedbackSlow
                exitDuration: Theme.durFeedbackFast

                Column {
                    id: shadersTabCol
                    width: parent.width
                    spacing: 12

                // Neural GLSL Upscaler + CfL_Prediction + SSimDownscaler Presets
                Column {
                    width: parent.width; spacing: 8
                    Text { text: "神经超分与色度着色器"; color: "#cfd5e0"; font.pixelSize: 11 }
                    SegmentedControl {
                        width: parent.width; onDarkSurface: true
                        currentValue: Player.shaderPreset
                        options: [
                            { value: "none",    label: "原画" },
                            { value: "artcnn",  label: "ArtCNN" },
                            { value: "cunny",   label: "CuNNy" },
                            { value: "fsrcnnx", label: "FSRCNNX" },
                            { value: "chroma",  label: "CfL色度" }
                        ]
                        onSelected: function(v) { Player.setShaderPreset(v); Hub.setSetting("shaderPreset", v) }
                    }
                    Text {
                        width: parent.width; wrapMode: Text.Wrap
                        text: Player.shaderPreset === "none"    ? "原生 Spline36 + Mitchell 下采样，无神经网络负载"
                            : Player.shaderPreset === "artcnn"  ? "ArtCNN_C4F32 + CfL_Prediction + SSimDownscaler + 去色带（通用动画与实拍）"
                            : Player.shaderPreset === "cunny"   ? "CuNNy 4x32 DS（直出支持 Vulkan DP4a 加速）+ CfL + SSim（适合线条锐利的动画片源）"
                            : Player.shaderPreset === "fsrcnnx" ? "FSRCNNX 16-0-4-1 + CfL_Prediction + SSimDownscaler（保留实拍胶片颗粒）"
                            : "CfL_Prediction 色度超分 + SSimDownscaler + 去色带（适合原生 4K 低开销播放）"
                        color: "#9aa2b1"; font.pixelSize: 11; lineHeight: 1.4
                    }
                }

                // Motion Interpolation (Native Oversample + 16-bit MVTools + Practical-RIFE 4.26/4.25)
                Column {
                    width: parent.width; spacing: 8
                    Text { text: "运动补帧"; color: "#cfd5e0"; font.pixelSize: 11 }
                    SegmentedControl {
                        width: parent.width; onDarkSurface: true
                        currentValue: Player.interpolationMode
                        options: [
                            { value: "off",        label: "关" },
                            { value: "oversample", label: "防抖动" },
                            { value: "nvof",       label: "NVOF" },
                            { value: "mvtools",    label: "MVTools" },
                            { value: "rife",       label: "RIFE" }
                        ]
                        onSelected: function(v) {
                            Player.setInterpolationMode(v)
                            Hub.setSetting("interpolationMode", Player.interpolationMode)
                        }
                    }
                    Text {
                        width: parent.width; wrapMode: Text.Wrap
                        text: Player.interpolationMode === "off"        ? "保持 24fps 原始帧率节奏"
                            : Player.interpolationMode === "oversample" ? "mpv tscale=oversample 消除 3:2 顿挫，不改变原始动作观感"
                            : Player.interpolationMode === "nvof"       ? (Player.nvofAvailable ? "NVIDIA VK_NV_optical_flow 硬件 OFA 光流补帧（8-16bit 保真、低显存、含转场保护）" : "未检测到 NVOF 插件（需 NVIDIA RTX 光流引擎与 libluma_nvof.so）")
                            : Player.interpolationMode === "mvtools"    ? (Player.mvtoolsAvailable ? "VapourSynth 16-bit MVTools 60fps 光流补帧（含转场保护与源片色彩标记传递）" : "未检测到 VapourSynth MVTools 插件")
                            : (Player.rifeAvailable
                               ? (Player.directHdrActive || Player.rifeEmbeddedSupported
                                  ? "Practical-RIFE 4.26/4.25 光流补帧已就绪（≤1080p SDR；HDR 片源自动直通保护）"
                                  : "RIFE 需先点击顶部「HDR 直出」在独立进程中运行（当前内嵌模式会自动回退防抖动以防爆显存）")
                               : "未检测到 RIFE 运行时（需安装 vs-mlrt 或 librife 及对应模型）")
                        color: "#9aa2b1"; font.pixelSize: 11; lineHeight: 1.4
                    }
                }

                // Custom GLSL Shader Chain Manager
                Rectangle {
                    width: parent.width; height: csCol.implicitHeight + 24; radius: 12
                    color: "#1cffffff"; border.width: 1; border.color: "#1cffffff"
                    Column {
                        id: csCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                        anchors.margins: 12; spacing: 8

                        Item {
                            width: parent.width; height: 24
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                                Text {
                                    text: "自定义 GLSL 着色器链"
                                    color: "#eef2f8"; font.pixelSize: 12; font.weight: Font.DemiBold
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                                Rectangle {
                                    visible: Player.activeCustomShaders.length > 0
                                    height: 16; width: csBadge.implicitWidth + 10; radius: 8
                                    color: "#2563eb"
                                    anchors.verticalCenter: parent.verticalCenter
                                    Text {
                                        id: csBadge; anchors.centerIn: parent
                                        text: Player.activeCustomShaders.length + " 已启用"
                                        color: "#ffffff"; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                                    }
                                }
                            }
                            Row {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 4
                                IconButton {
                                    iconName: "refresh"; compact: true; buttonHeight: 24; onDarkSurface: true; outlined: true
                                    tooltip: "重新扫描着色器目录"
                                    onClicked: Player.refreshCustomShaders()
                                }
                                IconButton {
                                    visible: Player.activeCustomShaders.length > 0
                                    label: "清空"; compact: true; buttonHeight: 24; onDarkSurface: true; outlined: true
                                    onClicked: {
                                        Player.clearCustomShaders()
                                        Hub.setSetting("activeCustomShaders", "")
                                    }
                                }
                                IconButton {
                                    iconName: "folder-open"; label: "目录"; compact: true; buttonHeight: 24; onDarkSurface: true; outlined: true
                                    tooltip: "打开着色器文件夹"
                                    onClicked: Player.openCustomShadersFolder()
                                }
                            }
                        }

                        Text {
                            visible: Player.availableCustomShaders.length === 0
                            width: parent.width; wrapMode: Text.Wrap
                            text: "将 Anime4K / FSRCNNX / KrigBilateral 等 .glsl 或 .hook 放入着色器目录，点击刷新即可按顺序挂载。"
                            color: "#9aa2b1"; font.pixelSize: 11; lineHeight: 1.45
                        }

                        Flow {
                            visible: Player.availableCustomShaders.length > 0
                            width: parent.width; spacing: 6
                            Repeater {
                                model: Player.availableCustomShaders
                                Rectangle {
                                    id: rectangleObj630
                                    required property string modelData
                                    readonly property int activeIdx: Player.activeCustomShaders.indexOf(modelData)
                                    readonly property bool isOn: activeIdx >= 0
                                    height: 26; width: Math.min(parent.width, shTxt.implicitWidth + 18); radius: 13
                                    color: isOn ? "#2563eb" : "#22ffffff"
                                    border.width: 1; border.color: isOn ? "#93c5fd" : "#2cffffff"
                                    scale: (shMa.pressed && !Theme.reducedMotion) ? 0.96 : 1.0
                                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                                    Text {
                                        id: shTxt; anchors.centerIn: parent
                                        width: Math.min(implicitWidth, parent.width - 14)
                                        elide: Text.ElideRight
                                        text: (parent.isOn ? ("#" + (parent.activeIdx + 1) + " ") : "") + rectangleObj630.modelData
                                        color: "#ffffff"; font.family: Theme.fontMono; font.pixelSize: 10
                                    }
                                    MouseArea {
                                        id: shMa
                                        anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                        onClicked: {
                                            Player.toggleCustomShader(rectangleObj630.modelData)
                                            Hub.setSetting("activeCustomShaders", Player.activeCustomShaders.join(","))
                                        }
                                    }
                                }
                            }
                        }

                        Column {
                            visible: Player.activeCustomShaders.length > 1
                            width: parent.width; spacing: 4
                            Rectangle { width: parent.width; height: 1; color: "#20ffffff" }
                            Text { text: "执行顺序（自上而下挂载）"; color: "#9aa2b1"; font.pixelSize: 10 }
                            Repeater {
                                model: Player.activeCustomShaders
                                Rectangle {
                                    id: rectangleObj660
                                    required property int index
                                    required property string modelData
                                    width: parent.width; height: 28; radius: 8
                                    color: "#1c2563eb"; border.width: 1; border.color: "#4493c5fd"
                                    Text {
                                        anchors.left: parent.left; anchors.leftMargin: 8; anchors.verticalCenter: parent.verticalCenter
                                        width: parent.width - 66; elide: Text.ElideRight
                                        text: "#" + (rectangleObj660.index + 1) + "  " + rectangleObj660.modelData
                                        color: "#eef2f8"; font.family: Theme.fontMono; font.pixelSize: 10
                                    }
                                    Row {
                                        anchors.right: parent.right; anchors.rightMargin: 4; anchors.verticalCenter: parent.verticalCenter; spacing: 4
                                        Rectangle {
                                            width: 22; height: 20; radius: 5
                                            color: upMa.containsMouse && rectangleObj660.index > 0 ? "#44ffffff" : "#22ffffff"
                                            opacity: rectangleObj660.index > 0 ? 1.0 : 0.35
                                            Text { anchors.centerIn: parent; text: "↑"; color: "#ffffff"; font.pixelSize: 10; font.weight: Font.Bold }
                                            MouseArea {
                                                id: upMa; anchors.fill: parent; hoverEnabled: true
                                                enabled: rectangleObj660.index > 0; cursorShape: Qt.PointingHandCursor
                                                onClicked: {
                                                    Player.moveCustomShader(rectangleObj660.modelData, -1)
                                                    Hub.setSetting("activeCustomShaders", Player.activeCustomShaders.join(","))
                                                }
                                            }
                                        }
                                        Rectangle {
                                            width: 22; height: 20; radius: 5
                                            color: dnMa.containsMouse && rectangleObj660.index + 1 < Player.activeCustomShaders.length ? "#44ffffff" : "#22ffffff"
                                            opacity: rectangleObj660.index + 1 < Player.activeCustomShaders.length ? 1.0 : 0.35
                                            Text { anchors.centerIn: parent; text: "↓"; color: "#ffffff"; font.pixelSize: 10; font.weight: Font.Bold }
                                            MouseArea {
                                                id: dnMa; anchors.fill: parent; hoverEnabled: true
                                                enabled: rectangleObj660.index + 1 < Player.activeCustomShaders.length; cursorShape: Qt.PointingHandCursor
                                                onClicked: {
                                                    Player.moveCustomShader(rectangleObj660.modelData, 1)
                                                    Hub.setSetting("activeCustomShaders", Player.activeCustomShaders.join(","))
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                // PipeWire Audio Processing & Hardware Card
                Rectangle {
                    width: parent.width; height: hwCol.implicitHeight + 24; radius: 12
                    color: "#1cffffff"; border.width: 1; border.color: "#1cffffff"
                    Column {
                        id: hwCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                        anchors.margins: 12; spacing: 12

                        Item {
                            width: parent.width; height: 24
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "PipeWire 深夜动态压限"; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true
                                checked: PipeWire.nightModeEnabled
                                onToggled: function(v) {
                                    PipeWire.nightModeEnabled = v
                                    Hub.setSetting("nightMode", v ? "1" : "0")
                                }
                            }
                        }

                        Item {
                            width: parent.width; height: 24
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "EBU R128 响度均衡 (loudnorm)"; color: "#d5dbe5"; font.pixelSize: 12 }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true
                                checked: PipeWire.loudnormEnabled
                                onToggled: function(v) {
                                    PipeWire.loudnormEnabled = v
                                    Hub.setSetting("loudnorm", v ? "1" : "0")
                                }
                            }
                        }

                        Column {
                            width: parent.width; spacing: 4
                            Item {
                                width: parent.width; height: 20
                                Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "人声对白清晰度 (1–4 kHz)"; color: "#d5dbe5"; font.pixelSize: 11 }
                                Text { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "+" + PipeWire.dialogueBoostDb.toFixed(1) + " dB"; color: "#93c5fd"; font.family: Theme.fontMono; font.pixelSize: 11 }
                            }
                            MiniSlider {
                                width: parent.width; minVal: 0.0; maxVal: 12.0; value: PipeWire.dialogueBoostDb
                                onMoved: function(v) { PipeWire.dialogueBoostDb = Math.round(v * 2) / 2 }
                                onCommitted: function(v) { Hub.setSetting("dialogueBoostDb", (Math.round(v * 2) / 2).toFixed(1)) }
                            }
                        }

                        // PipeWire Output Device Switcher (exposes live hot-plugged sinks!)
                        Column {
                            visible: PipeWire.audioSinks && PipeWire.audioSinks.length > 0
                            width: parent.width; spacing: 4
                            Text { text: "PipeWire 音频输出设备"; color: "#cfd5e0"; font.pixelSize: 11 }
                            Flow {
                                width: parent.width; spacing: 4
                                IconButton {
                                    label: "系统默认"; compact: true; buttonHeight: 24; onDarkSurface: true; outlined: true
                                    active: PipeWire.selectedSink === "auto" || PipeWire.selectedSink === ""
                                    onClicked: { PipeWire.selectedSink = "auto"; Hub.setSetting("audioDevice", "auto") }
                                }
                                Repeater {
                                    model: PipeWire.audioSinks
                                    IconButton {
                                        required property var modelData
                                        label: String(modelData.description || modelData.name || "输出设备").slice(0, 22)
                                        compact: true; buttonHeight: 24; onDarkSurface: true; outlined: true
                                        active: PipeWire.selectedSink === String(modelData.name || "")
                                        onClicked: {
                                            var nm = String(modelData.name || "auto")
                                            PipeWire.selectedSink = nm
                                            Hub.setSetting("audioDevice", nm)
                                        }
                                    }
                                }
                            }
                        }

                        Rectangle { width: parent.width; height: 1; color: "#20ffffff" }

                        Text {
                            width: parent.width; wrapMode: Text.Wrap
                            text: (Vulkan.primaryGpuName || "GPU 检测中")
                                + (Vulkan.vramTotalMB > 0
                                   ? ("\nVRAM 已用 " + Math.round(Vulkan.vramUsedMB) + " / 总 " + Math.round(Vulkan.vramTotalMB)
                                      + " MB · 可用 " + Math.round(Vulkan.vramAvailableMB) + " MB · " + Vulkan.budgetTier
                                      + (Vulkan.dp4aSupported ? " · DP4a" : "")
                                      + (Vulkan.supportsVkVp9 ? " · VK-VP9" : "")
                                      + (Vulkan.supportsNvOpticalFlow ? " · OFA" : ""))
                                   : (Vulkan.dp4aSupported ? " · DP4a" : ""))
                            color: "#a8b2c4"; font.family: Theme.fontMono; font.pixelSize: 10; lineHeight: 1.4
                        }
                    }
                }
            }
            }
        }
    }

    // Subtle proportional scrollbar only when scrolling is actually needed
    Rectangle {
        visible: flick.contentHeight > flick.height + 2
        anchors.right: parent.right; anchors.rightMargin: 6
        anchors.top: parent.top; anchors.topMargin: 16
        anchors.bottom: parent.bottom; anchors.bottomMargin: 16
        width: 3; radius: 1.5; color: "#1cffffff"
        Rectangle {
            width: parent.width; radius: 1.5; color: "#78ffffff"
            height: Math.max(28, parent.height * (flick.height / Math.max(1, flick.contentHeight)))
            y: Math.max(0, Math.min(parent.height - height,
                (flick.contentY / Math.max(1, flick.contentHeight - flick.height)) * (parent.height - height)))
        }
    }
}
