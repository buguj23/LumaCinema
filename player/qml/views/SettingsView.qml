import QtQuick
import "../components"

// 1:1 MyPlayerGO Settings Layout — 960x600 Responsive Wrapping + Working Search + Lazy GPU Probe!
Item {
    id: settingsView
    property string activeSection: "appearance"
    property string filterText: ""

    onActiveSectionChanged: {
        if (activeSection === "library") vulkan.ensureInitialized()
        if (activeSection === "ai") hub.refreshMcpInfo()
    }
    onShowHardwareChanged: {
        if (showHardware) vulkan.ensureInitialized()
    }
    onShowAiChanged: {
        if (showAi) hub.refreshMcpInfo()
    }

    readonly property bool searching: filterText.trim().length > 0
    function matches(keywords) {
        if (!searching) return true
        return keywords.toLowerCase().indexOf(filterText.trim().toLowerCase()) >= 0
    }

    readonly property bool showAppearanceTheme: (activeSection === "appearance" || searching) && matches("外观 主题 浅色 深色 theme dark light")
    readonly property bool showAppearanceAccent: (activeSection === "appearance" || searching) && matches("强调色 颜色 hex accent color")
    readonly property bool showAppearanceMotion: (activeSection === "appearance" || searching) && matches("一致性 动效 模糊 毛玻璃 blur motion")
    readonly property bool showPlayback: (activeSection === "playback" || searching) && matches("播放 hdr 色调映射 观感 标准 层次 明亮 动态 快进 步长 字幕 硬解 软解 自动连播")
    readonly property bool showAudio: (activeSection === "audio" || searching) && matches("音频 pipewire 直通 深夜 对白 耳机 空间 声道 passthrough night")
    readonly property bool showHardware: (activeSection === "library" || searching) && matches("硬件 vulkan 显卡 显存 vram gpu 解码")
    readonly property bool showAi: (activeSection === "ai" || searching) && matches("ai mcp token 接口 助手")
    readonly property bool showAbout: (activeSection === "about" || searching) && matches("关于 版本 about version")

    readonly property bool hasAnyMatch: showAppearanceTheme || showAppearanceAccent || showAppearanceMotion
                                     || showPlayback || showAudio || showHardware || showAi || showAbout

    Row {
        anchors.fill: parent
        anchors.topMargin: 56

        // Left Category Nav
        Item {
            width: 186; height: parent.height
            Column {
                anchors.fill: parent; anchors.leftMargin: 16; anchors.rightMargin: 10; anchors.topMargin: 12; spacing: 10

                Rectangle {
                    width: parent.width; height: 32; radius: Theme.radiusPill
                    color: Theme.bgRaised; border.width: 1; border.color: setSearch.activeFocus ? Theme.accent : Theme.borderSubtle
                    Row {
                        anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 8; spacing: 6
                        VectorIcon { name: "search"; size: 13; color: Theme.ink3; anchors.verticalCenter: parent.verticalCenter }
                        TextInput {
                            id: setSearch
                            width: parent.width - 24; anchors.verticalCenter: parent.verticalCenter
                            color: Theme.ink1; font.pixelSize: 12; clip: true
                            onTextChanged: settingsView.filterText = text
                            Text { visible: setSearch.text.length === 0; text: "搜索设置"; color: Theme.ink3; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                        }
                    }
                }

                Column {
                    width: parent.width; spacing: 2
                    Repeater {
                        model: [
                            { id: "appearance", icon: "palette",    label: "外观" },
                            { id: "playback",   icon: "play",       label: "播放与 HDR" },
                            { id: "audio",      icon: "headphones", label: "音频与 PipeWire" },
                            { id: "library",    icon: "cpu",        label: "硬件与显存" },
                            { id: "ai",         icon: "bot",        label: "AI 与安全 MCP" },
                            { id: "about",      icon: "info",       label: "关于" }
                        ]
                        Rectangle {
                            id: catBtn
                            required property var modelData
                            readonly property bool sel: !settingsView.searching && settingsView.activeSection === modelData.id
                            width: parent.width; height: 36; radius: 10
                            color: catBtn.sel ? Theme.bgRaised : (sMa.containsMouse ? Theme.bgControl : "transparent")
                            border.width: catBtn.sel ? 1 : 0; border.color: Theme.borderSubtle

                            Row {
                                anchors.left: parent.left; anchors.leftMargin: 12; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                                VectorIcon { name: modelData.icon; size: 15; color: catBtn.sel ? Theme.ink1 : Theme.ink2; anchors.verticalCenter: parent.verticalCenter }
                                Text { text: modelData.label; color: catBtn.sel ? Theme.ink1 : Theme.ink2; font.pixelSize: 13; font.weight: catBtn.sel ? Font.DemiBold : Font.Normal; anchors.verticalCenter: parent.verticalCenter }
                            }
                            MouseArea {
                                id: sMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: { setSearch.text = ""; settingsView.activeSection = modelData.id }
                            }
                        }
                    }
                }
            }
        }

        // Right Content (960x600 responsive — every text has bounded width & wrapMode!)
        Flickable {
            width: parent.width - 186; height: parent.height
            contentWidth: width; contentHeight: rightCol.implicitHeight + 48
            boundsBehavior: Flickable.StopAtBounds
            clip: true

            Column {
                id: rightCol
                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                anchors.leftMargin: 10; anchors.rightMargin: 24; anchors.topMargin: 12
                spacing: 16

                // Empty search state
                Rectangle {
                    visible: settingsView.searching && !settingsView.hasAnyMatch
                    width: parent.width; height: 120; radius: 14
                    color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                    Text {
                        anchors.centerIn: parent
                        text: "未找到匹配「" + settingsView.filterText.trim() + "」的设置项"
                        color: Theme.ink3; font.pixelSize: 13
                    }
                }

                // ========== 外观 ==========
                Column {
                    visible: settingsView.showAppearanceTheme
                    width: parent.width; spacing: 8
                    Text { text: "主题"; color: Theme.ink2; font.pixelSize: 12 }
                    Rectangle {
                        width: parent.width; height: Math.max(64, themeRowCol.implicitHeight + 26); radius: 14
                        color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                        Row {
                            anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                            width: Math.max(120, parent.width - 196); spacing: 12
                            Rectangle { width: 34; height: 34; radius: 17; color: Theme.bgSunken; anchors.verticalCenter: parent.verticalCenter; VectorIcon { anchors.centerIn: parent; name: Theme.darkMode ? "moon" : "sun"; size: 16; color: Theme.ink2 } }
                            Column {
                                id: themeRowCol
                                width: parent.width - 46; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                                Text { text: "外观模式"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "浅色或深色界面；播放器影院栏始终保持纯黑高对比度"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                        }
                        SegmentedControl {
                            anchors.right: parent.right; anchors.rightMargin: 16; anchors.verticalCenter: parent.verticalCenter
                            width: 148; onDarkSurface: false
                            currentValue: Theme.darkMode ? "dark" : "light"
                            options: [{ value: "light", label: "浅色" }, { value: "dark", label: "深色" }]
                            onSelected: function(v) { Theme.darkMode = (v === "dark"); hub.setSetting("darkMode", Theme.darkMode ? "1" : "0") }
                        }
                    }
                }

                Column {
                    visible: settingsView.showAppearanceAccent
                    width: parent.width; spacing: 8
                    Text { text: "强调色"; color: Theme.ink2; font.pixelSize: 12 }
                    Rectangle {
                        width: parent.width; height: swatchCol.implicitHeight + 32; radius: 14; color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                        Column {
                            id: swatchCol
                            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 14
                            Text { text: "用于按钮、选中状态与高亮元素；浅色自定义值自动切换深色前景色防隐身。"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            Flow {
                                width: parent.width; spacing: 10
                                Repeater {
                                    model: Theme.accentSwatches
                                    Rectangle {
                                        required property var modelData
                                        readonly property bool sel: Theme.accentName === modelData.id
                                        width: 34; height: 34; radius: 17
                                        color: Theme.darkMode ? modelData.darkHex : modelData.hex
                                        border.width: sel ? 3 : 1; border.color: sel ? Theme.ink1 : Theme.borderSubtle
                                        MouseArea {
                                            anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                            onClicked: { Theme.accentName = modelData.id; hub.setSetting("accentName", modelData.id) }
                                        }
                                    }
                                }
                            }
                            Flow {
                                width: parent.width; spacing: 12
                                Rectangle {
                                    width: 142; height: 32; radius: 8; color: Theme.fieldBg; border.width: 1; border.color: Theme.borderSubtle
                                    Row {
                                        anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 8; spacing: 6
                                        Text { text: "HEX"; color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11; anchors.verticalCenter: parent.verticalCenter }
                                        TextInput {
                                            id: hexIn
                                            width: 86; anchors.verticalCenter: parent.verticalCenter
                                            color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 12
                                            text: Theme.activeAccentHex
                                            function commitHex() {
                                                if (/^#[0-9a-fA-F]{6}$/.test(text.trim())) {
                                                    Theme.customAccentHex = text.trim()
                                                    Theme.accentName = "custom"
                                                    hub.setSetting("accentName", "custom")
                                                    hub.setSetting("customAccentHex", Theme.customAccentHex)
                                                }
                                            }
                                            onAccepted: commitHex()
                                        }
                                    }
                                }
                                IconButton {
                                    label: "应用"
                                    compact: true
                                    accentFilled: /^#[0-9a-fA-F]{6}$/.test(hexIn.text.trim()) && hexIn.text.trim().toLowerCase() !== Theme.activeAccentHex.toLowerCase()
                                    onClicked: hexIn.commitHex()
                                }
                                Text { text: "当前：" + Theme.accentLabel + " (" + Theme.activeAccentHex + ")"; color: Theme.ink3; font.pixelSize: 12; height: 32; verticalAlignment: Text.AlignVCenter }
                            }
                        }
                    }
                }

                Column {
                    visible: settingsView.showAppearanceMotion
                    width: parent.width; spacing: 8
                    Text { text: "一致性"; color: Theme.ink2; font.pixelSize: 12 }
                    Rectangle {
                        width: parent.width; height: motionCardCol.implicitHeight; radius: 14; color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                        Column {
                            id: motionCardCol
                            width: parent.width
                            Item {
                                width: parent.width; height: Math.max(64, motTxtCol.implicitHeight + 24)
                                Row {
                                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 176); spacing: 12
                                    Rectangle { width: 34; height: 34; radius: 17; color: Theme.bgSunken; anchors.verticalCenter: parent.verticalCenter; VectorIcon { anchors.centerIn: parent; name: "sparkles"; size: 15; color: Theme.ink2 } }
                                    Column {
                                        id: motTxtCol; width: parent.width - 46; anchors.verticalCenter: parent.verticalCenter
                                        Text { text: "界面动效"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                        Text { text: "独立于系统设置，保持所有桌面一致手感"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                    }
                                }
                                SegmentedControl {
                                    anchors.right: parent.right; anchors.rightMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: 132; onDarkSurface: false
                                    currentValue: Theme.reducedMotion ? "reduced" : "full"
                                    options: [{ value: "full", label: "完整" }, { value: "reduced", label: "减弱" }]
                                    onSelected: function(v) { Theme.reducedMotion = (v === "reduced"); hub.setSetting("reducedMotion", Theme.reducedMotion ? "1" : "0") }
                                }
                            }
                            Rectangle { width: parent.width - 32; height: 1; anchors.horizontalCenter: parent.horizontalCenter; color: Theme.borderSubtle }
                            Item {
                                width: parent.width; height: Math.max(64, blurTxtCol.implicitHeight + 24)
                                Row {
                                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 96); spacing: 12
                                    Rectangle { width: 34; height: 34; radius: 17; color: Theme.bgSunken; anchors.verticalCenter: parent.verticalCenter; VectorIcon { anchors.centerIn: parent; name: "sliders"; size: 15; color: Theme.ink2 } }
                                    Column {
                                        id: blurTxtCol; width: parent.width - 46; anchors.verticalCenter: parent.verticalCenter
                                        Text { text: "关闭实时片上毛玻璃"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                        Text { text: "浮层改为实色，降低 GPU 实时模糊功耗"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                    }
                                }
                                ToggleSwitch {
                                    anchors.right: parent.right; anchors.rightMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    checked: Theme.blurDisabled
                                    onToggled: function(v) { Theme.blurDisabled = v; player.setIslandGlassEnabled(!v); hub.setSetting("blurDisabled", v ? "1" : "0") }
                                }
                            }
                        }
                    }
                }

                // ========== 播放与 HDR (960px responsive!) ==========
                Rectangle {
                    visible: settingsView.showPlayback
                    width: parent.width; height: pbCol.implicitHeight + 32; radius: 14; color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                    Column {
                        id: pbCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 14

                        Item {
                            width: parent.width; height: Math.max(44, pb1Col.implicitHeight + 4)
                            Column {
                                id: pb1Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 234)
                                Text { text: "HDR 观感模式 (MyPlayerGO)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "标准 / 层次(BT.2390+对比恢复) / 明亮(1.35×) / 动态(1.58×)"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 220; onDarkSurface: false
                                currentValue: player.toneMode
                                options: [{ value: "standard", label: "标准" }, { value: "detail", label: "层次" }, { value: "bright", label: "明亮" }, { value: "dynamic", label: "动态" }]
                                onSelected: function(v) { player.setToneMode(v); hub.setSetting("toneMode", v) }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(44, pb2Col.implicitHeight + 4)
                            Column {
                                id: pb2Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 254)
                                Text { text: "HDR 色调映射曲线"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "libplacebo 动态峰值映射曲线"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 240; onDarkSurface: false
                                currentValue: player.toneMapping
                                options: [{ value: "bt.2390", label: "BT.2390" }, { value: "bt.2446a", label: "BT.2446a" }, { value: "spline", label: "Spline" }, { value: "st2094-40", label: "ST2094" }]
                                onSelected: function(v) { player.setToneMapping(v); hub.setSetting("toneMapping", v) }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(44, pb3Col.implicitHeight + 4)
                            Column {
                                id: pb3Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 224)
                                Text { text: "快进 / 快退步长"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "左右方向键及工具栏快进退单次跳转秒数"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 210; onDarkSurface: false
                                currentValue: player.seekStepSec
                                options: [{ value: 5, label: "5 秒" }, { value: 10, label: "10 秒" }, { value: 15, label: "15 秒" }, { value: 30, label: "30 秒" }]
                                onSelected: function(v) { player.setSeekStepSec(v); hub.setSetting("seekStepSec", "" + v) }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(42, pb4Col.implicitHeight + 4)
                            Column {
                                id: pb4Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 68)
                                Text { text: "硬件视频解码 (NVDEC / Vulkan Video)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                Text { text: "关闭后切至 CPU 软解，可用于排查异常片源"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            ToggleSwitch { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; checked: player.hwdecEnabled; onToggled: function(v) { player.setHwdecEnabled(v); hub.setSetting("hwdecEnabled", v ? "1" : "0") } }
                        }

                        Item {
                            width: parent.width; height: Math.max(42, pb5Col.implicitHeight + 4)
                            Column {
                                id: pb5Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 68)
                                Text { text: "HDR 字幕防刺眼压暗"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "仅在播放真实 HDR 片源时柔化纯白字幕亮度，默认保留彩色 ASS 特效字幕"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            ToggleSwitch { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; checked: player.hdrSubtitleDim; onToggled: function(v) { player.setHdrSubtitleDim(v); hub.setSetting("hdrSubtitleDim", v ? "1" : "0") } }
                        }

                        Item {
                            width: parent.width; height: Math.max(42, pb6Col.implicitHeight + 4)
                            Column {
                                id: pb6Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 68)
                                Text { text: "播完自动连播队列下一集"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "从片库起播时自动建立连续播放队列"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            ToggleSwitch { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; checked: player.autoPlayNext; onToggled: function(v) { player.setAutoPlayNext(v); hub.setSetting("autoPlayNext", v ? "1" : "0") } }
                        }
                    }
                }

                // ========== 音频与 PipeWire ==========
                Rectangle {
                    visible: settingsView.showAudio
                    width: parent.width; height: auCol.implicitHeight + 32; radius: 14; color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                    Column {
                        id: auCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 14

                        Item {
                            width: parent.width; height: 32
                            Text { text: "PipeWire 音频输出设备 (v" + pipewire.runtimeVersion + ")"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.DemiBold; width: parent.width - 104; elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter }
                            IconButton { anchors.right: parent.right; iconName: "refresh"; label: "刷新设备"; compact: true; onClicked: pipewire.refreshSinks() }
                        }

                        Flow {
                            width: parent.width; spacing: 8
                            IconButton {
                                label: "自动默认输出"; compact: true; active: player.activeAudioDevice === "auto"
                                onClicked: { player.selectAudioDevice("auto"); hub.setSetting("audioDevice", "auto") }
                            }
                            Repeater {
                                model: pipewire.audioSinks
                                IconButton {
                                    required property var modelData
                                    label: modelData.description; compact: true; active: player.activeAudioDevice === modelData.name
                                    onClicked: { player.selectAudioDevice(modelData.name); hub.setSetting("audioDevice", modelData.name) }
                                }
                            }
                        }

                        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                        Item {
                            width: parent.width; height: Math.max(42, au1Col.implicitHeight + 4)
                            Column {
                                id: au1Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; width: Math.max(120, parent.width - 68)
                                Text { text: "耳机双耳交叉声场 (bs2b + 自动立体声下混)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                Text { text: "安全兼容 5.1/7.1 电影音轨，缓解长时间戴耳机听觉疲劳"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: pipewire.spatialProfile === "headphones-hrtf"
                                onToggled: function(v) {
                                    pipewire.spatialProfile = v ? "headphones-hrtf" : "stereo"
                                    hub.setSetting("spatialProfile", pipewire.spatialProfile)
                                }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(42, au2Col.implicitHeight + 4)
                            Column {
                                id: au2Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; width: Math.max(120, parent.width - 68)
                                Text { text: "HDMI 源码直通 (TrueHD Atmos / DTS:X / DoP)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                Text { text: "透传原始比特流至功放或回音壁"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: pipewire.passthroughEnabled
                                onToggled: function(v) { pipewire.passthroughEnabled = v; hub.setSetting("passthrough", v ? "1" : "0") }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(42, au3Col.implicitHeight + 4)
                            Column {
                                id: au3Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; width: Math.max(120, parent.width - 68)
                                Text { text: "深夜影院模式（动态压限 + 人声对白清晰度 +4dB）"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                Text { text: "小音量观影压低爆炸峰值、突出人物对白"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: pipewire.nightModeEnabled
                                onToggled: function(v) {
                                    pipewire.nightModeEnabled = v
                                    pipewire.dialogueBoostDb = v ? 4.0 : 0.0
                                    hub.setSetting("nightMode", v ? "1" : "0")
                                    hub.setSetting("dialogueBoostDb", pipewire.dialogueBoostDb.toFixed(1))
                                }
                            }
                        }
                    }
                }

                // ========== 硬件与显存 (Responsive Wrapping + On-Demand Vulkan Init) ==========
                Rectangle {
                    visible: settingsView.showHardware
                    width: parent.width; height: hwCol.implicitHeight + 32; radius: 14; color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                    Column {
                        id: hwCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 10
                        Item {
                            width: parent.width; height: Math.max(32, hwHeadTxt.implicitHeight)
                            Text {
                                id: hwHeadTxt
                                text: vulkan.vulkanApiVersion + " 显卡与显存遥测（按需探测，待机不唤醒独显）"
                                color: Theme.ink1; font.pixelSize: 14; font.weight: Font.DemiBold
                                width: Math.max(120, parent.width - 104); wrapMode: Text.Wrap
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            IconButton { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; iconName: "refresh"; label: "探测显存"; compact: true; onClicked: vulkan.refresh() }
                        }
                        Text { text: "主显卡: " + vulkan.primaryGpuName + (vulkan.driverInfo.length > 0 ? (" (" + vulkan.driverInfo + ")") : ""); color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                        Text { text: "显存占用: " + Math.round(vulkan.vramUsedMB) + " / " + Math.round(vulkan.vramBudgetMB) + " MB (总量 " + Math.round(vulkan.vramTotalMB) + " MB · 档位 " + vulkan.budgetTier + ")"; color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                        Text { text: "硬解分流: " + (vulkan.supportsVulkanVideo ? "Direct HDR 下 HEVC/AV1/VP9 走 Vulkan Video，H.264 走 NVDEC" : "NVDEC / VA-API"); color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                    }
                }

                // ========== AI 与安全 MCP ==========
                Rectangle {
                    visible: settingsView.showAi
                    width: parent.width; height: aiCol.implicitHeight + 32; radius: 14; color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                    Column {
                        id: aiCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 10
                        Text { text: "安全加固版 MCP (Model Context Protocol 2025-03-26)"; color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold; width: parent.width; wrapMode: Text.Wrap }
                        Text { text: "已开启恒定时间 Bearer Token 鉴权、严格回环 Host 防 DNS Rebinding、跨站 Origin 阻断与 chunked 解析；本地自检接口默认关闭，仅显式传 --enable-verify 时启用且强制沙箱目录隔离。"; color: Theme.ink2; font.pixelSize: 13; wrapMode: Text.Wrap; width: parent.width }
                        Text { text: "HTTP Endpoint: http://127.0.0.1:47800/mcp (Authorization: Bearer <mcp.token>)"; color: Theme.accent; font.family: Theme.fontMono; font.pixelSize: 12; wrapMode: Text.WrapAnywhere; width: parent.width }
                        Text { text: "Token Path:    ~/.local/share/lumacinema/mcp.token (0600 原子创建)"; color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                        Text { text: "Stdio Command: luma-hub --mcp-stdio"; color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                    }
                }

                // ========== 关于 ==========
                Rectangle {
                    visible: settingsView.showAbout
                    width: parent.width; height: abCol.implicitHeight + 32; radius: 14; color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                    Column {
                        id: abCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 8
                        Text { text: "LumaCinema v0.2.1"; color: Theme.ink1; font.pixelSize: 18; font.weight: Font.Bold }
                        Text { text: "Linux-First 家庭影院播放器与海报墙媒体库 · C++23 / Qt 6 Quick (延迟初始化 16-bit FBO + 预编译 RHI 着色器) / mpv 0.42 (gpu-next + libplacebo) / PipeWire / Rust Tokio (FTS5 + roxmltree VFS)"; color: Theme.ink2; font.pixelSize: 13; wrapMode: Text.Wrap; width: parent.width }
                    }
                }
            }
        }
    }
}
