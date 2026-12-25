import QtQuick
import QtQuick.Dialogs
import "../components"

// LumaCinema v0.7 Settings View — Responsive Layout + Live Search + Display Color Management + On-Demand Hardware Telemetry
Item {
    id: settingsView
    property string activeSection: "appearance"
    property string filterText: ""
    signal sectionSelected(string section)
    signal confirmResetSettings()

    FileDialog {
        id: iccFileDialog
        title: "选择显示器 ICC 色彩配置文件"
        nameFilters: ["ICC Profile (*.icc *.icm)", "All Files (*)"]
        onAccepted: {
            player.setCustomIccPath(selectedFile.toString())
            hub.setSetting("customIccPath", player.customIccPath)
            if (player.displayColorMode !== "icc") {
                player.setDisplayColorMode("icc")
                hub.setSetting("displayColorMode", "icc")
            }
        }
    }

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

    readonly property bool showAppearanceTheme: (activeSection === "appearance" || searching) && matches("外观 主题 浅色 深色 跟随系统 首页样式 欢迎页 片库 媒体中心 theme dark light system home")
    readonly property bool showAppearanceAccent: (activeSection === "appearance" || searching) && matches("强调色 颜色 hex accent color")
    readonly property bool showAppearanceMotion: (activeSection === "appearance" || searching) && matches("一致性 动效 模糊 毛玻璃 blur motion")
    readonly property bool showPlayback: (activeSection === "playback" || searching) && matches("播放 hdr 色调映射 色域 dp3 display p3 srgb adobe bt2020 icc 显示器 色彩管理 校色 观感 标准 层次 明亮 动态 快进 步长 字幕 硬解 软解 自动连播 播完 截图 全屏 隐藏 gamut color profile")
    readonly property bool showShortcuts: (activeSection === "shortcuts" || searching) && matches("快捷键 热键 键盘 空格 方向键 倍速 全屏 截图 示波器 shortcut key")
    readonly property bool showAudio: (activeSection === "audio" || searching) && matches("音频 pipewire 直通 深夜 对白 耳机 空间 声道 passthrough night")
    readonly property bool showHardware: (activeSection === "library" || searching) && matches("硬件 vulkan 显卡 显存 vram gpu 解码")
    readonly property bool showAi: (activeSection === "ai" || searching) && matches("ai mcp token 接口 助手 只读 curl")
    readonly property bool showAbout: (activeSection === "about" || searching) && matches("关于 版本 重置 恢复默认 about version reset")

    readonly property bool hasAnyMatch: showAppearanceTheme || showAppearanceAccent || showAppearanceMotion
                                     || showPlayback || showShortcuts || showAudio || showHardware || showAi || showAbout

    Column {
        anchors.fill: parent
        spacing: 0

        AtelierPageHeader {
            id: settingsHeader
            width: parent.width
            eyebrow: ""
            title: "影院设置"
            subtitle: (displayColor ? ("当前显示：" + displayColor.summaryTag + " · ") : "")
                      + "外观、色彩管理、PipeWire 音频与本机 MCP 接口"
            accentTint: "#3a4152"
            sidePadding: 28

            Rectangle {
                width: Math.min(240, settingsView.width * 0.28); height: 32; radius: 16
                color: Theme.darkMode ? "#22ffffff" : "#ffffff"; border.width: 1
                border.color: setSearch.activeFocus
                              ? (Theme.darkMode ? "#90ffffff" : Theme.accent)
                              : (Theme.darkMode ? "#26ffffff" : Theme.borderSubtle)
                Row {
                    anchors.fill: parent; anchors.leftMargin: 12; anchors.rightMargin: 12; spacing: 8
                    VectorIcon { name: "search"; size: 13; color: Theme.darkMode ? "#cfd4de" : Theme.ink3; anchors.verticalCenter: parent.verticalCenter }
                    TextInput {
                        id: setSearch
                        width: parent.width - 24; anchors.verticalCenter: parent.verticalCenter
                        color: Theme.darkMode ? "#f5f4f0" : Theme.ink1; font.pixelSize: 12; clip: true
                        activeFocusOnTab: true
                        Accessible.role: Accessible.EditableText
                        Accessible.name: "搜索设置项"
                        onTextChanged: settingsView.filterText = text
                        Text { visible: setSearch.text.length === 0; text: "搜索设置"; color: Theme.darkMode ? "#9ba3b2" : Theme.ink3; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                    }
                }
            }
        }

    Row {
        width: parent.width
        height: Math.max(200, parent.height - settingsHeader.height)

        // Left Category Nav with fluid Spring-Gliding Active Pill
        Item {
            width: 204; height: parent.height
            Item {
                anchors.fill: parent; anchors.leftMargin: 20; anchors.rightMargin: 12; anchors.topMargin: 16

                readonly property int activeCatIdx: {
                    if (settingsView.searching) return -1
                    var ids = ["appearance", "playback", "shortcuts", "audio", "library", "ai", "about"]
                    return ids.indexOf(settingsView.activeSection)
                }

                // Spring-gliding category highlight capsule
                Rectangle {
                    visible: parent.activeCatIdx >= 0
                    x: 0
                    y: Math.max(0, parent.activeCatIdx) * 40
                    width: parent.width
                    height: 36
                    radius: 10
                    color: Theme.darkMode ? "#1c202a" : Theme.bgRaised
                    border.width: 1
                    border.color: Theme.darkMode ? "#38ffffff" : Theme.borderSubtle
                    Behavior on y { enabled: !Theme.reducedMotion; SpringAnimation { spring: 5.0; damping: 0.38; epsilon: 0.25 } }

                    // Left warm gold optical accent bar
                    Rectangle {
                        anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                        anchors.leftMargin: 3
                        width: 2.5; height: 16; radius: 1.25
                        color: Theme.darkMode ? "#e8b44c" : Theme.accent
                    }
                }

                Column {
                    width: parent.width; spacing: 4
                    Repeater {
                        model: [
                            { id: "appearance", icon: "palette",    label: "外观与首页" },
                            { id: "playback",   icon: "play",       label: "播放与 HDR" },
                            { id: "shortcuts",  icon: "keyboard",   label: "快捷键速查" },
                            { id: "audio",      icon: "headphones", label: "音频与 PipeWire" },
                            { id: "library",    icon: "cpu",        label: "硬件与显存" },
                            { id: "ai",         icon: "bot",        label: "AI MCP 控制台" },
                            { id: "about",      icon: "info",       label: "关于与重置" }
                        ]
                        Item {
                            id: catBtn
                            required property var modelData
                            readonly property bool sel: !settingsView.searching && settingsView.activeSection === modelData.id
                            width: parent.width; height: 36
                            activeFocusOnTab: true
                            Accessible.role: Accessible.PageTab
                            Accessible.name: modelData.label
                            function activateSection() {
                                setSearch.text = ""
                                settingsView.activeSection = modelData.id
                                settingsView.sectionSelected(modelData.id)
                                if (!Theme.reducedMotion) settingsSwapAnim.restart()
                            }
                            Keys.onReturnPressed: activateSection()
                            Keys.onEnterPressed: activateSection()
                            Keys.onSpacePressed: activateSection()

                            Rectangle {
                                anchors.fill: parent; radius: 10
                                color: (!catBtn.sel && sMa.containsMouse) ? Theme.bgControl : "transparent"
                                border.width: catBtn.activeFocus ? 1.5 : 0
                                border.color: Theme.accent
                                scale: (sMa.pressed && !Theme.reducedMotion) ? 0.97 : 1.0
                                Behavior on color { ColorAnimation { duration: Theme.durFast } }
                                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                            }

                            Row {
                                anchors.left: parent.left; anchors.leftMargin: 12; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                                VectorIcon { name: modelData.icon; size: 15; color: catBtn.sel ? Theme.ink1 : Theme.ink2; anchors.verticalCenter: parent.verticalCenter }
                                Text { text: modelData.label; color: catBtn.sel ? Theme.ink1 : Theme.ink2; font.pixelSize: 13; font.weight: catBtn.sel ? Font.DemiBold : Font.Normal; anchors.verticalCenter: parent.verticalCenter }
                            }
                            MouseArea {
                                id: sMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: catBtn.activateSection()
                            }
                        }
                    }
                }
            }
        }

        // Right Content with smooth section settle transition
        Flickable {
            width: parent.width - 204; height: parent.height
            contentWidth: width; contentHeight: rightCol.implicitHeight + 48
            boundsBehavior: Flickable.StopAtBounds
            clip: true

            ParallelAnimation {
                id: settingsSwapAnim
                NumberAnimation { target: rightCol; property: "opacity"; from: 0.0; to: 1.0; duration: 220; easing.type: Easing.OutCubic }
                NumberAnimation { target: settingsColTx; property: "y"; from: 10; to: 0; duration: 300; easing.type: Easing.OutExpo }
            }

            Column {
                id: rightCol
                transform: Translate { id: settingsColTx; y: 0 }
                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                anchors.leftMargin: 12; anchors.rightMargin: 28; anchors.topMargin: 16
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
                    Text { text: "主题与首页样式"; color: Theme.ink2; font.pixelSize: 12 }
                    Rectangle {
                        width: parent.width; height: themeOuterCol.implicitHeight; radius: 14
                        color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                        Column {
                            id: themeOuterCol
                            width: parent.width
                            Item {
                                width: parent.width; height: Math.max(64, themeRowCol.implicitHeight + 26)
                                Row {
                                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 238); spacing: 12
                                    Rectangle { width: 34; height: 34; radius: 17; color: Theme.bgSunken; anchors.verticalCenter: parent.verticalCenter; VectorIcon { anchors.centerIn: parent; name: Theme.darkMode ? "moon" : "sun"; size: 16; color: Theme.ink2 } }
                                    Column {
                                        id: themeRowCol
                                        width: parent.width - 46; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                                        Text { text: "外观模式"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                        Text { text: "浅色 / 深色 / 跟随系统深浅色；影院播控栏始终保持纯黑高对比度"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                    }
                                }
                                SegmentedControl {
                                    anchors.right: parent.right; anchors.rightMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: 196; onDarkSurface: false
                                    currentValue: Theme.themePreference
                                    options: [{ value: "light", label: "浅色" }, { value: "dark", label: "深色" }, { value: "system", label: "跟随系统" }]
                                    onSelected: function(v) {
                                        Theme.applyThemePreference(v, desktop.systemDark)
                                        hub.setSetting("themePreference", v)
                                        hub.setSetting("darkMode", Theme.darkMode ? "1" : "0")
                                    }
                                }
                            }
                            Rectangle { width: parent.width - 32; height: 1; anchors.horizontalCenter: parent.horizontalCenter; color: Theme.borderSubtle }
                            Item {
                                width: parent.width; height: Math.max(64, homeRowCol.implicitHeight + 26)
                                Row {
                                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 246); spacing: 12
                                    Rectangle { width: 34; height: 34; radius: 17; color: Theme.bgSunken; anchors.verticalCenter: parent.verticalCenter; VectorIcon { anchors.centerIn: parent; name: "home"; size: 16; color: Theme.ink2 } }
                                    Column {
                                        id: homeRowCol
                                        width: parent.width - 46; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                                        Text { text: "首页视图样式"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                        Text { text: "在片库海报墙、分时段问候欢迎页与媒体中心三种布局间切换"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                    }
                                }
                                SegmentedControl {
                                    anchors.right: parent.right; anchors.rightMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: 204; onDarkSurface: false
                                    currentValue: Theme.homeStyle
                                    options: [{ value: "library", label: "片库墙" }, { value: "welcome", label: "欢迎页" }, { value: "hub", label: "媒体中心" }]
                                    onSelected: function(v) { Theme.homeStyle = v; hub.setSetting("homeStyle", v) }
                                }
                            }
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
                            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 12
                            Text { text: "用于按钮、选中状态与高亮元素；浅色自定义值自动切换深色前景色以保证对比度。"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            Flow {
                                width: parent.width; spacing: 10
                                Repeater {
                                    model: Theme.accentSwatches
                                    Rectangle {
                                        required property var modelData
                                        readonly property bool sel: Theme.accentName === modelData.id
                                        readonly property color swatchCol: Theme.darkMode ? modelData.darkHex : modelData.hex
                                        readonly property bool isLightSwatch: (0.2126 * swatchCol.r + 0.7152 * swatchCol.g + 0.0722 * swatchCol.b) > 0.56
                                        width: 34; height: 34; radius: 17
                                        color: swatchCol
                                        border.width: sel ? 2 : 1; border.color: sel ? Theme.ink1 : Theme.borderSubtle
                                        scale: (swMa.pressed && !Theme.reducedMotion) ? 0.92 : 1.0
                                        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                                        VectorIcon {
                                            visible: parent.sel
                                            anchors.centerIn: parent
                                            name: "check"; size: 15
                                            color: parent.isLightSwatch ? "#0e1014" : "#ffffff"
                                        }
                                        MouseArea {
                                            id: swMa
                                            anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                            onClicked: { Theme.accentName = modelData.id; hub.setSetting("accentName", modelData.id) }
                                        }
                                    }
                                }
                            }
                            Flow {
                                width: parent.width; spacing: 10
                                Rectangle {
                                    width: 142; height: 32; radius: 8; color: Theme.fieldBg
                                    border.width: 1; border.color: hexIn.activeFocus ? Theme.accent : Theme.borderSubtle
                                    Row {
                                        anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 8; spacing: 6
                                        Text { text: "HEX"; color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11; anchors.verticalCenter: parent.verticalCenter }
                                        TextInput {
                                            id: hexIn
                                            width: 86; anchors.verticalCenter: parent.verticalCenter
                                            color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 12
                                            activeFocusOnTab: true
                                            Accessible.role: Accessible.EditableText
                                            Accessible.name: "自定义强调色 HEX 值"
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
                                            Connections {
                                                target: Theme
                                                function onActiveAccentHexChanged() {
                                                    if (!hexIn.activeFocus) hexIn.text = Theme.activeAccentHex
                                                }
                                            }
                                        }
                                    }
                                }
                                IconButton {
                                    label: "应用"
                                    compact: true; buttonHeight: 32; outlined: true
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
                                        Text { text: "播放浮层纯实色高对比"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                        Text { text: "将半透明暗房播控与抽屉浮层切换为纯实色背景，增强高亮场景可读性"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                    }
                                }
                                ToggleSwitch {
                                    anchors.right: parent.right; anchors.rightMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    checked: Theme.blurDisabled
                                    onToggled: function(v) { Theme.blurDisabled = v; hub.setSetting("blurDisabled", v ? "1" : "0") }
                                }
                            }
                        }
                    }
                }

                // ========== 显示器色域与色彩管理 (Distribution-Ready Multi-Monitor) ==========
                Column {
                    visible: settingsView.showPlayback
                    width: parent.width; spacing: 8
                    Text { text: "显示器色域与色彩管理"; color: Theme.ink2; font.pixelSize: 12 }
                    Rectangle {
                        width: parent.width; height: cmCol.implicitHeight + 32; radius: 14
                        color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                        Column {
                            id: cmCol
                            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                            anchors.margins: 16; spacing: 12

                            // Live Detected Display Gamut Banner
                            Rectangle {
                                width: parent.width; height: detCol.implicitHeight + 18; radius: 10
                                color: Theme.bgSunken; border.width: 1; border.color: Theme.borderSubtle
                                Column {
                                    id: detCol
                                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                                    anchors.margins: 10; spacing: 4
                                    Row {
                                        width: parent.width; spacing: 8
                                        Rectangle {
                                            width: 7; height: 7; radius: 3.5; anchors.verticalCenter: parent.verticalCenter
                                            color: displayColor.detectedGamut === "display-p3" || displayColor.detectedGamut === "bt.2020"
                                                   ? Theme.badgeOk : Theme.accent
                                        }
                                        Text {
                                            text: "当前屏幕探测：" + displayColor.detailLine
                                            color: Theme.ink1; font.pixelSize: 12; font.weight: Font.Medium
                                            elide: Text.ElideRight; width: parent.width - 82
                                            anchors.verticalCenter: parent.verticalCenter
                                        }
                                        IconButton {
                                            label: "重新探测"; compact: true; buttonHeight: 24; outlined: true
                                            onClicked: displayColor.refresh()
                                        }
                                    }
                                    Text {
                                        text: "实测覆盖：sRGB " + Math.round(displayColor.srgbCoveragePct) + "% · Display P3 "
                                              + Math.round(displayColor.p3CoveragePct) + "% · Adobe RGB "
                                              + Math.round(displayColor.adobeCoveragePct) + "% · 链路：" + player.colorPipelineSummary
                                        color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                                        width: parent.width; wrapMode: Text.Wrap
                                    }
                                }
                            }

                            Item {
                                width: parent.width; height: Math.max(44, cm1Col.implicitHeight + 4)
                                Column {
                                    id: cm1Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 266)
                                    Text { text: "显示器色管策略"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "自动遵循 Wayland 合成器 / 硬件 EDID，避免双重 ICC；可切 ICC 3D LUT 或手动原色"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                                SegmentedControl {
                                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                    width: 252; onDarkSurface: false
                                    currentValue: player.displayColorMode
                                    options: [
                                        { value: "auto",   label: "自动(推荐)" },
                                        { value: "icc",    label: "ICC 3D LUT" },
                                        { value: "manual", label: "手动原色" }
                                    ]
                                    onSelected: function(v) { player.setDisplayColorMode(v); hub.setSetting("displayColorMode", v) }
                                }
                            }

                            Item {
                                visible: player.displayColorMode === "manual"
                                width: parent.width; height: Math.max(44, cm2Col.implicitHeight + 4)
                                Column {
                                    id: cm2Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 336)
                                    Text { text: "目标显示器物理色域"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "手动指定面板原生原色空间（用于无色管环境或专业外接屏）"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                                SegmentedControl {
                                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                    width: 324; onDarkSurface: false
                                    currentValue: player.displayPrimaries
                                    options: [
                                        { value: "auto",       label: "自动" },
                                        { value: "bt.709",     label: "sRGB" },
                                        { value: "display-p3", label: "DP3" },
                                        { value: "adobe",      label: "Adobe" },
                                        { value: "bt.2020",    label: "BT.2020" }
                                    ]
                                    onSelected: function(v) { player.setDisplayPrimaries(v); hub.setSetting("displayPrimaries", v) }
                                }
                            }

                            Item {
                                visible: player.displayColorMode === "manual"
                                width: parent.width; height: Math.max(44, cmTrcCol.implicitHeight + 4)
                                Column {
                                    id: cmTrcCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 336)
                                    Text { text: "目标传递函数 (Gamma / EOTF)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "暗房观影推荐 BT.1886 (2.4)，桌面常规选 sRGB / 2.2"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                                SegmentedControl {
                                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                    width: 324; onDarkSurface: false
                                    currentValue: player.displayTrc
                                    options: [
                                        { value: "auto",     label: "自动" },
                                        { value: "bt.1886",  label: "BT.1886" },
                                        { value: "srgb",     label: "sRGB" },
                                        { value: "gamma2.2", label: "2.2" },
                                        { value: "pq",       label: "PQ" }
                                    ]
                                    onSelected: function(v) { player.setDisplayTrc(v); hub.setSetting("displayTrc", v) }
                                }
                            }

                            Item {
                                visible: player.displayColorMode === "icc"
                                width: parent.width; height: Math.max(44, cmIccCol.implicitHeight + 4)
                                Column {
                                    id: cmIccCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 196)
                                    Text { text: "校色 ICC 配置文件"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text {
                                        text: player.customIccPath.length > 0
                                              ? player.customIccPath
                                              : (displayColor.iccPath.length > 0 ? ("跟随系统：" + displayColor.iccPath) : "未检测到系统 ICC，可手动选择 .icc")
                                        color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                                        width: parent.width; elide: Text.ElideMiddle
                                    }
                                }
                                Row {
                                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                                    IconButton {
                                        label: "选择 ICC"; compact: true; buttonHeight: 30; outlined: true
                                        onClicked: iccFileDialog.open()
                                    }
                                    IconButton {
                                        visible: player.customIccPath.length > 0
                                        label: "跟随系统"; compact: true; buttonHeight: 30; outlined: true
                                        onClicked: { player.setCustomIccPath(""); hub.setSetting("customIccPath", "") }
                                    }
                                }
                            }

                            Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                            Item {
                                width: parent.width; height: Math.max(44, cmFilmCol.implicitHeight + 4)
                                Column {
                                    id: cmFilmCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 266)
                                    Text { text: "默认影片显示色域"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "标准参考按片源标记映射至 Rec.709 / P3 / BT.2020；影院 DP3 优先使用广色域呈现"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                                SegmentedControl {
                                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                    width: 252; onDarkSurface: false
                                    currentValue: player.filmGamutMode
                                    options: [
                                        { value: "reference", label: "标准参考" },
                                        { value: "cinema_p3", label: "影院 DP3" },
                                        { value: "native",    label: "原生直通" }
                                    ]
                                    onSelected: function(v) { player.setFilmGamutMode(v); hub.setSetting("filmGamutMode", v) }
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
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 12

                        Item {
                            width: parent.width; height: Math.max(44, pb1Col.implicitHeight + 4)
                            Column {
                                id: pb1Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 234)
                                Text { text: "HDR 观感模式"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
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
                                Text { text: "从片库或分集列表起播时自动建立连续播放队列"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            ToggleSwitch { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; checked: player.autoPlayNext; onToggled: function(v) { player.setAutoPlayNext(v); hub.setSetting("autoPlayNext", v ? "1" : "0") } }
                        }

                        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                        Item {
                            width: parent.width; height: Math.max(44, pb7Col.implicitHeight + 4)
                            Column {
                                id: pb7Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 216)
                                Text { text: "影片播完动作"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "无下一集队列时的播放结束行为"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 202; onDarkSurface: false
                                currentValue: player.endAction
                                options: [{ value: "pause", label: "暂停" }, { value: "loop", label: "循环" }, { value: "close", label: "返回片库" }]
                                onSelected: function(v) { player.setEndAction(v); hub.setSetting("endAction", v) }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(44, pb8Col.implicitHeight + 4)
                            Column {
                                id: pb8Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 216)
                                Text { text: "全屏自动隐藏控制栏"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "全屏观影时鼠标静止后隐藏顶栏与控制栏的延迟"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 202; onDarkSurface: false
                                currentValue: Theme.hudHideDelayMs
                                options: [{ value: 0, label: "永不" }, { value: 3000, label: "3 秒" }, { value: 5000, label: "5 秒" }]
                                onSelected: function(v) { Theme.hudHideDelayMs = v; hub.setSetting("hudHideDelayMs", String(v)) }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(44, pb9Col.implicitHeight + 4)
                            Column {
                                id: pb9Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 236)
                                Text { text: "截图方式 (S)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "异步写入截图文件，避免阻塞播放线程"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 222; onDarkSurface: false
                                currentValue: player.screenshotMode
                                options: [{ value: "save", label: "存文件" }, { value: "clipboard", label: "剪贴板" }, { value: "save_and_copy", label: "存并复制" }]
                                onSelected: function(v) { player.setScreenshotMode(v); hub.setSetting("screenshotMode", v) }
                            }
                        }
                    }
                }

                // ========== 快捷键速查 ==========
                Rectangle {
                    visible: settingsView.showShortcuts
                    width: parent.width; height: scCol.implicitHeight + 32; radius: 14; color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                    Column {
                        id: scCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 8
                        Text { text: "全局与影院播放快捷键"; color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold; width: parent.width; wrapMode: Text.Wrap }
                        Repeater {
                            model: [
                                { key: "Space / K",       desc: "播放 / 暂停（播完按 Space 重播）" },
                                { key: "← / →  或  J / L", desc: "快退 / 快进（单次步长）" },
                                { key: "Shift + ← / →",   desc: "3 倍步长快速跳转" },
                                { key: "0 – 9",           desc: "快速跳转到影片 0% – 90% 位置" },
                                { key: "Home / End",      desc: "回到开头 / 跳至片尾" },
                                { key: "[  /  ]  /  ⌫",   desc: "倍速 -0.1× / +0.1× / 归零 1.0×" },
                                { key: "↑ / ↓  /  M",     desc: "音量 ±5%（最高 150%）/ 静音" },
                                { key: ", / .",           desc: "逐帧后退 / 逐帧前进" },
                                { key: "F / 双击画面",    desc: "进入 / 退出全屏播放" },
                                { key: "H / B / G",       desc: "HDR 画质面板 / A/B 分屏对比 / 切换示波器与斑马纹" },
                                { key: "I / Shift + I",   desc: "媒体规格信息 / 实时统计与摄影机取景器参考层" },
                                { key: "Shift + G",       desc: "定格名场面静帧 + 5 色 Oklab 色卡 + 当前字幕收入分镜本" },
                                { key: "Shift + N",       desc: "切换深夜独映模式（对白增强压缩 + 暗房微光）" },
                                { key: "P",               desc: "打开 / 关闭当前播放队列与剧集切换抽屉" },
                                { key: "Shift+L / Alt+L", desc: "A-B 片段循环设点（A → B → 清除）/ 立即清除循环" },
                                { key: "Alt + T",         desc: "切换窗口置顶迷你画中画模式" },
                                { key: "S",               desc: "异步高清截图（带字幕）" },
                                { key: "PageUp / PageDn", desc: "直播上一台 / 下一台（或章节切换）" },
                                { key: "Ctrl+K / O / U",  desc: "全局搜索 & 台词瞬移 / 打开本地文件 / 打开网络流 URL" }
                            ]
                            Item {
                                required property var modelData
                                width: scCol.width; height: 28
                                Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: modelData.desc; color: Theme.ink2; font.pixelSize: 12; width: parent.width - 134; elide: Text.ElideRight }
                                Rectangle {
                                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                    height: 22; width: kLbl.implicitWidth + 14; radius: 5
                                    color: Theme.bgSunken; border.width: 1; border.color: Theme.borderSubtle
                                    Text { id: kLbl; anchors.centerIn: parent; text: modelData.key; color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.DemiBold }
                                }
                            }
                        }
                    }
                }

                // ========== 音频与 PipeWire ==========
                Rectangle {
                    visible: settingsView.showAudio
                    width: parent.width; height: auCol.implicitHeight + 32; radius: 14; color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                    Column {
                        id: auCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 12

                        Item {
                            width: parent.width; height: 32
                            Text {
                                text: "PipeWire 音频输出设备" + (pipewire.runtimeVersion && pipewire.runtimeVersion.length > 0 ? (" (v" + pipewire.runtimeVersion + ")") : "")
                                color: Theme.ink1; font.pixelSize: 14; font.weight: Font.DemiBold
                                width: parent.width - 104; elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter
                            }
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
                                Text { text: "耳机自然听感 (Bauer 交叉馈送 · bs2b)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                Text { text: "通过 J. Meier 双耳声学模型柔化耳机头中效应，安全兼容 5.1/7.1 电影音轨"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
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
                                text: (vulkan.vulkanApiVersion && vulkan.vulkanApiVersion.length > 0 ? (vulkan.vulkanApiVersion + " ") : "")
                                      + "显卡与显存遥测（按需探测，待机不唤醒独显）"
                                color: Theme.ink1; font.pixelSize: 14; font.weight: Font.DemiBold
                                width: Math.max(120, parent.width - 104); wrapMode: Text.Wrap
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            IconButton { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; iconName: "refresh"; label: "探测显存"; compact: true; onClicked: vulkan.refresh() }
                        }
                        Text { text: "主显卡: " + (vulkan.primaryGpuName || "检测中") + (vulkan.driverInfo.length > 0 ? (" (" + vulkan.driverInfo + ")") : ""); color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                        Text { text: "显存占用: " + (vulkan.vramTotalMB > 0 ? (Math.round(vulkan.vramUsedMB) + " / " + Math.round(vulkan.vramBudgetMB) + " MB (总量 " + Math.round(vulkan.vramTotalMB) + " MB · 档位 " + vulkan.budgetTier + ")") : "未检测到独立显存 / 共享内存"); color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                        Text { text: "硬解分流: " + (vulkan.supportsVulkanVideo ? "Direct HDR 下 HEVC/AV1 走 Vulkan Video，H.264/VP9 走 NVDEC" : "NVDEC / VA-API"); color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                        Text { text: "计算特性: Vulkan DP4a 8-bit 加速 " + (vulkan.dp4aSupported ? "已就绪" : "不可用") + " · Practical-RIFE 4.26/4.25 " + (player.rifeAvailable ? "已就绪" : "未安装") + " · 16-bit MVTools " + (player.mvtoolsAvailable ? "已就绪" : "未安装"); color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                    }
                }

                // ========== AI MCP 可视化控制台 ==========
                Rectangle {
                    visible: settingsView.showAi
                    width: parent.width; height: aiCol.implicitHeight + 32; radius: 14; color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                    Column {
                        id: aiCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 12

                        Item {
                            width: parent.width; height: 26
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "AI MCP 接入控制台 (2025-06-18)"; color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold }
                            Rectangle {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                height: 22; width: stLbl.implicitWidth + 14; radius: 11
                                color: hub.connected ? "#2222c55e" : "#22ef4444"
                                Text { id: stLbl; anchors.centerIn: parent; text: hub.connected ? "● MCP 运行中" : "● Hub 离线"; color: hub.connected ? Theme.badgeOk : Theme.badgeWarn; font.pixelSize: 11; font.weight: Font.DemiBold }
                            }
                        }

                        Text {
                            text: "已开启恒定时间 Bearer Token 鉴权、严格回环 Host 防 DNS Rebinding 与跨站 Origin 阻断。开启只读模式后，外部 AI 助手仅可搜索片库与查询管线遥测，禁止执行播放控制或目录扫描。"
                            color: Theme.ink2; font.pixelSize: 12; wrapMode: Text.Wrap; width: parent.width
                        }

                        Item {
                            width: parent.width; height: 32
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "只读保护模式（禁止 AI 修改播放与扫描）"; color: Theme.ink1; font.pixelSize: 13; font.weight: Font.Medium }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: !!(hub.mcpInfo && hub.mcpInfo.readOnly)
                                onToggled: function(v) { hub.setSetting("mcp_read_only", v ? "1" : "0") }
                            }
                        }

                        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                        Text { text: "HTTP Endpoint: " + ((hub.mcpInfo && hub.mcpInfo.endpoint) || "http://127.0.0.1:47800/mcp"); color: Theme.accent; font.family: Theme.fontMono; font.pixelSize: 11; wrapMode: Text.WrapAnywhere; width: parent.width }
                        Text { text: "Token Path:    " + ((hub.mcpInfo && hub.mcpInfo.tokenPath) || "~/.local/share/lumacinema/mcp.token"); color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 11; wrapMode: Text.WrapAnywhere; width: parent.width }
                        Text { text: "Stdio Command: luma-hub --mcp-stdio"; color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 11; width: parent.width }

                        Flow {
                            width: parent.width; spacing: 8
                            IconButton {
                                iconName: "copy"; label: "复制 Bearer Token"; compact: true
                                onClicked: {
                                    if (hub.mcpInfo && hub.mcpInfo.token) {
                                        desktop.copyText(hub.mcpInfo.token, "MCP Bearer Token 已复制到剪贴板")
                                    }
                                }
                            }
                            IconButton {
                                iconName: "copy"; label: "复制 curl 测试命令"; compact: true
                                onClicked: {
                                    var ep = (hub.mcpInfo && hub.mcpInfo.endpoint) || "http://127.0.0.1:47800/mcp"
                                    var tok = (hub.mcpInfo && hub.mcpInfo.token) || "<TOKEN>"
                                    desktop.copyText("curl -s -X POST " + ep + " -H 'Content-Type: application/json' -H 'Authorization: Bearer " + tok + "' -d '{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}'", "curl 测试命令已复制到剪贴板")
                                }
                            }
                            IconButton {
                                iconName: "copy"; label: "复制 MCP 客户端 JSON"; compact: true; accentFilled: true
                                onClicked: {
                                    desktop.copyText("{\"mcpServers\":{\"lumacinema\":{\"command\":\"luma-hub\",\"args\":[\"--mcp-stdio\"]}}}", "MCP 客户端配置 JSON 已复制到剪贴板")
                                }
                            }
                        }
                    }
                }

                // ========== 关于与恢复默认 ==========
                Rectangle {
                    visible: settingsView.showAbout
                    width: parent.width; height: abCol.implicitHeight + 32; radius: 14; color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                    Column {
                        id: abCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 12
                        Text { text: "LumaCinema v" + (Qt.application.version || "0.7.0"); color: Theme.ink1; font.pixelSize: 18; font.weight: Font.Bold }
                        Text { text: "面向 Linux 的 HDR 影院播放器与本地媒体库。基于 C++23 / Qt 6 Quick、libmpv (gpu-next / libplacebo)、PipeWire 与 Rust Tokio (SQLite WAL / FTS5 / MCP 2025-06-18) 构建。"; color: Theme.ink2; font.pixelSize: 13; wrapMode: Text.Wrap; width: parent.width; lineHeight: 1.5 }
                        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }
                        Row {
                            spacing: 10
                            IconButton {
                                iconName: "refresh"
                                label: "恢复所有默认设置"
                                compact: true
                                onClicked: settingsView.confirmResetSettings()
                            }
                            Text {
                                text: "仅重置外观、画质与播放偏好，不会删除片库、收藏、服务器或观影票根。"
                                color: Theme.ink3; font.pixelSize: 11; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, abCol.width - 160); wrapMode: Text.Wrap
                            }
                        }
                    }
                }
            }
        }
    }
    } // end outer Settings Column
}
