pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema
import QtQuick.Dialogs

// LumaCinema v0.7 Settings View — Responsive Layout + Live Search + Display Color Management + On-Demand Hardware Telemetry
Item {
    id: settingsView
    property string activeSection: "appearance"
    property string filterText: ""
    property bool nativeWindowFrame: true
    signal sectionSelected(string section)
    signal confirmResetSettings()
    signal nativeWindowFrameChangeRequested(bool enabled)

    FileDialog {
        id: iccFileDialog
        title: "选择显示器 ICC 色彩配置文件"
        nameFilters: ["ICC Profile (*.icc *.icm)", "All Files (*)"]
        onAccepted: {
            Player.setCustomIccPath(selectedFile.toString())
            Hub.setSetting("customIccPath", Player.customIccPath)
            if (Player.displayColorMode !== "icc") {
                Player.setDisplayColorMode("icc")
                Hub.setSetting("displayColorMode", "icc")
            }
        }
    }

    onActiveSectionChanged: {
        if (activeSection === "library") {
            Vulkan.ensureInitialized()
            Hub.refreshCacheStats()
        }
        if (activeSection === "ai") Hub.refreshMcpInfo()
    }
    onShowHardwareChanged: {
        if (showHardware) {
            Vulkan.ensureInitialized()
            Hub.refreshCacheStats()
        }
    }
    onShowAiChanged: {
        if (showAi) Hub.refreshMcpInfo()
    }

    readonly property bool searching: filterText.trim().length > 0
    function matches(keywords) {
        if (!searching) return true
        return keywords.toLowerCase().indexOf(filterText.trim().toLowerCase()) >= 0
    }

    readonly property bool showAppearanceTheme: (activeSection === "appearance" || searching) && matches("外观 主题 浅色 深色 跟随系统 首页样式 欢迎页 片库 媒体中心 原生 圆角 窗口 边框 theme dark light system home native rounded window frame corners")
    readonly property bool showAppearanceAccent: (activeSection === "appearance" || searching) && matches("强调色 颜色 hex accent color")
    readonly property bool showAppearanceMotion: (activeSection === "appearance" || searching) && matches("一致性 动效 模糊 毛玻璃 blur motion")
    readonly property bool showPlayback: (activeSection === "playback" || searching) && matches("播放 hdr 色调映射 色域 dp3 display p3 srgb adobe bt2020 icc 显示器 色彩管理 校色 观感 标准 层次 明亮 动态 快进 步长 字幕 编码 音轨 语言 缓存 缓冲 超分 着色器 补帧 硬解 软解 自动连播 播完 截图 格式 png webp jxl 全屏 隐藏 gamut color profile")
    readonly property bool showShortcuts: (activeSection === "shortcuts" || searching) && matches("快捷键 热键 键盘 空格 方向键 倍速 全屏 截图 示波器 shortcut key")
    readonly property bool showAudio: (activeSection === "audio" || searching) && matches("音频 pipewire 直通 深夜 对白 耳机 空间 声道 响度 均衡 重采样 soxr loudnorm sofa hrtf bs2b passthrough night")
    readonly property bool showHardware: (activeSection === "library" || searching) && matches("硬件 vulkan 显卡 显存 vram gpu 解码 wayland 片库 目录 缓存 清理 符号链接 symlink cache")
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
            subtitle: (DisplayColor ? ("当前显示：" + DisplayColor.summaryTag + " · ") : "")
                      + "外观、色彩管理、PipeWire 音频、硬件维护与 MCP 接口"
            accentTint: "#3a4152"
            sidePadding: 28
        }

    Row {
        width: parent.width
        height: Math.max(200, parent.height - settingsHeader.height)

        // Left Category Nav with dedicated Settings filter box (avoids stacking two search pills under TopBar!)
        Item {
            width: 212; height: parent.height
            Column {
                anchors.fill: parent; anchors.leftMargin: 20; anchors.rightMargin: 12; anchors.topMargin: 16
                spacing: 12

                // Compact Left-Sidebar Settings Search Input
                Rectangle {
                    width: parent.width; height: 32; radius: 8
                    color: Theme.fieldBg
                    border.width: 1
                    border.color: setSearch.activeFocus ? Theme.accent : Theme.borderSubtle
                    Row {
                        anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 8; spacing: 7
                        VectorIcon { name: "search"; size: 12; color: Theme.ink3; anchors.verticalCenter: parent.verticalCenter }
                        TextInput {
                            id: setSearch
                            width: parent.width - (setSearch.text.length > 0 ? 36 : 20)
                            anchors.verticalCenter: parent.verticalCenter
                            color: Theme.ink1; font.pixelSize: 12; clip: true
                            activeFocusOnTab: true
                            Accessible.role: Accessible.EditableText
                            Accessible.name: "筛选设置项"
                            onTextChanged: settingsView.filterText = text
                            Text { visible: setSearch.text.length === 0; text: "筛选设置项"; color: Theme.ink3; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                        }
                        VectorIcon {
                            visible: setSearch.text.length > 0
                            name: "close"; size: 11; color: Theme.ink3
                            anchors.verticalCenter: parent.verticalCenter
                            MouseArea { anchors.fill: parent; anchors.margins: -4; cursorShape: Qt.PointingHandCursor; onClicked: setSearch.text = "" }
                        }
                    }
                }

                Item {
                    width: parent.width
                    height: Math.max(200, parent.height - 44)

                    readonly property int activeCatIdx: {
                        if (settingsView.searching) return -1
                        var ids = ["appearance", "playback", "shortcuts", "audio", "library", "ai", "about"]
                        return ids.indexOf(settingsView.activeSection)
                    }

                    // Critically damped 180ms OutQuint active category pill (zero bounce/jitter)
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
                        Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 180; easing.type: Easing.OutQuint } }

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
                                { id: "library",    icon: "cpu",        label: "硬件与片库维护" },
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
                                    VectorIcon { name: catBtn.modelData.icon; size: 15; color: catBtn.sel ? Theme.ink1 : Theme.ink2; anchors.verticalCenter: parent.verticalCenter }
                                    Text { text: catBtn.modelData.label; color: catBtn.sel ? Theme.ink1 : Theme.ink2; font.pixelSize: 13; font.weight: catBtn.sel ? Font.DemiBold : Font.Normal; anchors.verticalCenter: parent.verticalCenter }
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
        }

        // Right Content with smooth section settle transition
        Flickable {
            width: parent.width - 212; height: parent.height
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
                                        Theme.applyThemePreference(v, Desktop.systemDark)
                                        Hub.setSetting("themePreference", v)
                                        Hub.setSetting("darkMode", Theme.darkMode ? "1" : "0")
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
                                        Text { text: Theme.homeShell === "legacy" ? "在片库海报墙、分时段问候欢迎页与媒体中心三种布局间切换" : "当前为新首页（照片墙 × Fladder 片库 × Folia 分镜）；切回经典版后可选用这三种旧版布局"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                    }
                                }
                                SegmentedControl {
                                    anchors.right: parent.right; anchors.rightMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: 204; onDarkSurface: false
                                    enabled: Theme.homeShell === "legacy"
                                    opacity: Theme.homeShell === "legacy" ? 1.0 : 0.45
                                    currentValue: Theme.homeStyle
                                    options: [{ value: "library", label: "片库墙" }, { value: "welcome", label: "欢迎页" }, { value: "hub", label: "媒体中心" }]
                                    onSelected: function(v) { Theme.homeStyle = v; Hub.setSetting("homeStyle", v) }
                                }
                            }
                            Rectangle { width: parent.width - 32; height: 1; anchors.horizontalCenter: parent.horizontalCenter; color: Theme.borderSubtle }
                            Item {
                                width: parent.width; height: Math.max(64, shellRowCol.implicitHeight + 26)
                                Row {
                                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 246); spacing: 12
                                    Rectangle { width: 34; height: 34; radius: 17; color: Theme.bgSunken; anchors.verticalCenter: parent.verticalCenter; VectorIcon { anchors.centerIn: parent; name: "sparkles"; size: 16; color: Theme.ink2 } }
                                    Column {
                                        id: shellRowCol
                                        width: parent.width - 46; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                                        Text { text: "首页版本切换"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                        Text { text: "新首页（照片墙）与经典版一键切换，随时回退"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                    }
                                }
                                SegmentedControl {
                                    anchors.right: parent.right; anchors.rightMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: 196; onDarkSurface: false
                                    currentValue: Theme.homeShell
                                    options: [{ value: "figma", label: "档案馆版" }, { value: "legacy", label: "经典版" }]
                                    onSelected: function(v) { Theme.homeShell = v; Hub.setSetting("homeShell", v) }
                                }
                            }
                            Rectangle { width: parent.width - 32; height: 1; anchors.horizontalCenter: parent.horizontalCenter; color: Theme.borderSubtle }
                            Item {
                                width: parent.width; height: Math.max(64, nativeFrameCol.implicitHeight + 26)
                                Row {
                                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 120); spacing: 12
                                    Rectangle { width: 34; height: 34; radius: 17; color: Theme.bgSunken; anchors.verticalCenter: parent.verticalCenter; VectorIcon { anchors.centerIn: parent; name: "maximize"; size: 16; color: Theme.ink2 } }
                                    Column {
                                        id: nativeFrameCol
                                        width: parent.width - 46; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                                        Text { text: "系统原生窗口边框与圆角"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                        Text { text: "由桌面合成器 / 窗口管理器绘制原生圆角、阴影与标题栏（适配各发行版与桌面）；关闭后使用无边框沉浸窗口"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                    }
                                }
                                ToggleSwitch {
                                    anchors.right: parent.right; anchors.rightMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    checked: settingsView.nativeWindowFrame
                                    onToggled: function(v) { settingsView.nativeWindowFrameChangeRequested(v) }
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
                                        id: rectangleObj334
                                        required property var modelData
                                        readonly property bool sel: Theme.accentName === modelData.id
                                        readonly property color swatchColor: Theme.darkMode ? modelData.darkHex : modelData.hex
                                        readonly property bool isLightSwatch: (0.2126 * swatchColor.r + 0.7152 * swatchColor.g + 0.0722 * swatchColor.b) > 0.56
                                        width: 34; height: 34; radius: 17
                                        color: swatchColor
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
                                            onClicked: { Theme.accentName = rectangleObj334.modelData.id; Hub.setSetting("accentName", rectangleObj334.modelData.id) }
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
                                                    Hub.setSetting("accentName", "custom")
                                                    Hub.setSetting("customAccentHex", Theme.customAccentHex)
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
                                    onSelected: function(v) { Theme.reducedMotion = (v === "reduced"); Hub.setSetting("reducedMotion", Theme.reducedMotion ? "1" : "0") }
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
                                    onToggled: function(v) { Theme.blurDisabled = v; Hub.setSetting("blurDisabled", v ? "1" : "0") }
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
                                            color: DisplayColor.detectedGamut === "display-p3" || DisplayColor.detectedGamut === "bt.2020"
                                                   ? Theme.badgeOk : Theme.accent
                                        }
                                        Text {
                                            text: "当前屏幕探测：" + DisplayColor.detailLine
                                            color: Theme.ink1; font.pixelSize: 12; font.weight: Font.Medium
                                            elide: Text.ElideRight; width: parent.width - 82
                                            anchors.verticalCenter: parent.verticalCenter
                                        }
                                        IconButton {
                                            label: "重新探测"; compact: true; buttonHeight: 24; outlined: true
                                            onClicked: DisplayColor.refresh()
                                        }
                                    }
                                    Text {
                                        text: "实测覆盖：sRGB " + Math.round(DisplayColor.srgbCoveragePct) + "% · Display P3 "
                                              + Math.round(DisplayColor.p3CoveragePct) + "% · Adobe RGB "
                                              + Math.round(DisplayColor.adobeCoveragePct) + "% · 链路：" + Player.colorPipelineSummary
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
                                    currentValue: Player.displayColorMode
                                    options: [
                                        { value: "auto",   label: "自动(推荐)" },
                                        { value: "icc",    label: "ICC 3D LUT" },
                                        { value: "manual", label: "手动原色" }
                                    ]
                                    onSelected: function(v) { Player.setDisplayColorMode(v); Hub.setSetting("displayColorMode", v) }
                                }
                            }

                            Item {
                                visible: Player.displayColorMode === "manual"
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
                                    currentValue: Player.displayPrimaries
                                    options: [
                                        { value: "auto",       label: "自动" },
                                        { value: "bt.709",     label: "sRGB" },
                                        { value: "display-p3", label: "DP3" },
                                        { value: "adobe",      label: "Adobe" },
                                        { value: "bt.2020",    label: "BT.2020" }
                                    ]
                                    onSelected: function(v) { Player.setDisplayPrimaries(v); Hub.setSetting("displayPrimaries", v) }
                                }
                            }

                            Item {
                                visible: Player.displayColorMode === "manual"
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
                                    currentValue: Player.displayTrc
                                    options: [
                                        { value: "auto",     label: "自动" },
                                        { value: "bt.1886",  label: "BT.1886" },
                                        { value: "srgb",     label: "sRGB" },
                                        { value: "gamma2.2", label: "2.2" },
                                        { value: "pq",       label: "PQ" }
                                    ]
                                    onSelected: function(v) { Player.setDisplayTrc(v); Hub.setSetting("displayTrc", v) }
                                }
                            }

                            Item {
                                visible: Player.displayColorMode === "icc"
                                width: parent.width; height: Math.max(44, cmIccCol.implicitHeight + 4)
                                Column {
                                    id: cmIccCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 196)
                                    Text { text: "校色 ICC 配置文件"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text {
                                        text: Player.customIccPath.length > 0
                                              ? Player.customIccPath
                                              : (DisplayColor.iccPath.length > 0 ? ("跟随系统：" + DisplayColor.iccPath) : "未检测到系统 ICC，可手动选择 .icc")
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
                                        visible: Player.customIccPath.length > 0
                                        label: "跟随系统"; compact: true; buttonHeight: 30; outlined: true
                                        onClicked: { Player.setCustomIccPath(""); Hub.setSetting("customIccPath", "") }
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
                                    currentValue: Player.filmGamutMode
                                    options: [
                                        { value: "reference", label: "标准参考" },
                                        { value: "cinema_p3", label: "影院 DP3" },
                                        { value: "native",    label: "原生直通" }
                                    ]
                                    onSelected: function(v) { Player.setFilmGamutMode(v); Hub.setSetting("filmGamutMode", v) }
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
                                currentValue: Player.toneMode
                                options: [{ value: "standard", label: "标准" }, { value: "detail", label: "层次" }, { value: "bright", label: "明亮" }, { value: "dynamic", label: "动态" }]
                                onSelected: function(v) { Player.setToneMode(v); Hub.setSetting("toneMode", v) }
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
                                currentValue: Player.toneMapping
                                options: [{ value: "bt.2390", label: "BT.2390" }, { value: "bt.2446a", label: "BT.2446a" }, { value: "spline", label: "Spline" }, { value: "st2094-40", label: "ST2094" }]
                                onSelected: function(v) { Player.setToneMapping(v); Hub.setSetting("toneMapping", v) }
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
                                currentValue: Player.seekStepSec
                                options: [{ value: 5, label: "5 秒" }, { value: 10, label: "10 秒" }, { value: 15, label: "15 秒" }, { value: 30, label: "30 秒" }]
                                onSelected: function(v) { Player.setSeekStepSec(v); Hub.setSetting("seekStepSec", "" + v) }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(42, pb4Col.implicitHeight + 4)
                            Column {
                                id: pb4Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 68)
                                Text {
                                    text: Vulkan.isNvidiaPrimary
                                          ? "硬件视频解码 (NVDEC / Vulkan Video)"
                                          : "硬件视频解码 (VA-API / Vulkan Video)"
                                    color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap
                                }
                                Text {
                                    text: {
                                        var base = Player.hwdecEnabled
                                            ? (Player.hwdecReason && Player.hwdecReason.length > 0
                                                   ? ("当前策略：" + Player.hwdecReason)
                                                   : "关闭后切至 CPU 软解，可用于排查异常片源")
                                            : "已手动关闭硬解，当前使用 CPU 软解"
                                        if (Vulkan.vaapiDriverHint && Vulkan.vaapiDriverHint.length > 0) {
                                            base += " · " + Vulkan.vaapiDriverHint
                                        }
                                        return base
                                    }
                                    color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap
                                }
                            }
                            ToggleSwitch { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; checked: Player.hwdecEnabled; onToggled: function(v) { Player.setHwdecEnabled(v); Hub.setSetting("hwdecEnabled", v ? "1" : "0") } }
                        }

                        Item {
                            width: parent.width; height: Math.max(42, pb5Col.implicitHeight + 4)
                            Column {
                                id: pb5Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 68)
                                Text { text: "HDR 字幕防刺眼压暗"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "仅在播放真实 HDR 片源时柔化纯白字幕亮度，默认保留彩色 ASS 特效字幕"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            ToggleSwitch { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; checked: Player.hdrSubtitleDim; onToggled: function(v) { Player.setHdrSubtitleDim(v); Hub.setSetting("hdrSubtitleDim", v ? "1" : "0") } }
                        }

                        Item {
                            width: parent.width; height: Math.max(42, pb6Col.implicitHeight + 4)
                            Column {
                                id: pb6Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 68)
                                Text { text: "播完自动连播队列下一集"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "从片库或分集列表起播时自动建立连续播放队列"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            ToggleSwitch { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; checked: Player.autoPlayNext; onToggled: function(v) { Player.setAutoPlayNext(v); Hub.setSetting("autoPlayNext", v ? "1" : "0") } }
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
                                currentValue: Player.endAction
                                options: [{ value: "pause", label: "暂停" }, { value: "loop", label: "循环" }, { value: "close", label: "返回片库" }]
                                onSelected: function(v) { Player.setEndAction(v); Hub.setSetting("endAction", v) }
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
                                onSelected: function(v) { Theme.hudHideDelayMs = v; Hub.setSetting("hudHideDelayMs", String(v)) }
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
                                currentValue: Player.screenshotMode
                                options: [{ value: "save", label: "存文件" }, { value: "clipboard", label: "剪贴板" }, { value: "save_and_copy", label: "存并复制" }]
                                onSelected: function(v) { Player.setScreenshotMode(v); Hub.setSetting("screenshotMode", v) }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(44, pbFmtCol.implicitHeight + 4)
                            Column {
                                id: pbFmtCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 236)
                                Text { text: "截图导出格式"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "PNG 无损兼容、WebP 轻量、JPEG XL (JXL) 兼顾广色域与体积"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 222; onDarkSurface: false
                                currentValue: Player.screenshotFormat
                                options: [{ value: "png", label: "PNG" }, { value: "webp", label: "WebP" }, { value: "jxl", label: "JXL" }]
                                onSelected: function(v) { Player.setScreenshotFormat(v); Hub.setSetting("screenshotFormat", v) }
                            }
                        }

                        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                        Item {
                            width: parent.width; height: Math.max(44, pbShCol.implicitHeight + 4)
                            Column {
                                id: pbShCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 310)
                                Text { text: "默认神经超分着色器"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "新片起播时自动挂载的 GLSL 超分与色度栈"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 296; onDarkSurface: false
                                currentValue: Player.shaderPreset
                                options: [
                                    { value: "none", label: "原画" },
                                    { value: "artcnn", label: "ArtCNN" },
                                    { value: "cunny", label: "CuNNy" },
                                    { value: "fsrcnnx", label: "FSRCNNX" },
                                    { value: "cfl", label: "CfL" }
                                ]
                                onSelected: function(v) { Player.setShaderPreset(v); Hub.setSetting("shaderPreset", v) }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(44, pbIntCol.implicitHeight + 4)
                            Column {
                                id: pbIntCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 270)
                                Text { text: "默认运动补帧模式"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "防抖动消除 24p 3:2 顿挫；NVOF 走 RTX 硬件光流引擎，RIFE 需切 Vulkan HDR 直出"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 320; onDarkSurface: false
                                currentValue: Player.interpolationMode
                                options: [
                                    { value: "off", label: "关" },
                                    { value: "oversample", label: "防抖动" },
                                    { value: "nvof", label: "NVOF" },
                                    { value: "mvtools", label: "MVTools" },
                                    { value: "rife", label: "RIFE" }
                                ]
                                onSelected: function(v) { Player.setInterpolationMode(v); Hub.setSetting("interpolationMode", v) }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(44, pbAlangCol.implicitHeight + 4)
                            Column {
                                id: pbAlangCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 270)
                                Text { text: "首选音轨语言"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "多音轨封装自动选轨优先级"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 256; onDarkSurface: false
                                currentValue: Player.preferredAudioLang
                                options: [
                                    { value: "jpn,ja,zho,chi,zh,eng,en", label: "日/中/英" },
                                    { value: "zho,chi,zh,cmn,eng,en,jpn,ja", label: "中/英/日" },
                                    { value: "eng,en,zho,chi,zh,jpn,ja", label: "英/中/日" },
                                    { value: "", label: "封装默认" }
                                ]
                                onSelected: function(v) { Player.setPreferredAudioLang(v); Hub.setSetting("preferredAudioLang", v) }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(44, pbSlangCol.implicitHeight + 4)
                            Column {
                                id: pbSlangCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 270)
                                Text { text: "首选字幕语言"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "内封与外挂字幕自动选轨优先级"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 256; onDarkSurface: false
                                currentValue: Player.preferredSubLang
                                options: [
                                    { value: "chs,sc,zh-hans,zho,chi,zh,cht,tc", label: "简体优先" },
                                    { value: "cht,tc,zh-hant,zho,chi,zh,chs,sc", label: "繁体优先" },
                                    { value: "eng,en,zho,chi,zh", label: "英文优先" },
                                    { value: "jpn,ja,zho,chi,zh", label: "日文优先" }
                                ]
                                onSelected: function(v) { Player.setPreferredSubLang(v); Hub.setSetting("preferredSubLang", v) }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(44, pbEncCol.implicitHeight + 4)
                            Column {
                                id: pbEncCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 294)
                                Text { text: "外挂字幕字符编码"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "解决老番 / 港台片源 GBK、Big5、Shift-JIS 字幕乱码"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 280; onDarkSurface: false
                                currentValue: Player.subCodepage
                                options: [
                                    { value: "auto", label: "自动" },
                                    { value: "utf8", label: "UTF-8" },
                                    { value: "gb18030", label: "GBK" },
                                    { value: "big5", label: "Big5" },
                                    { value: "cp932", label: "SJIS" }
                                ]
                                onSelected: function(v) { Player.setSubCodepage(v); Hub.setSetting("subCodepage", v) }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(44, pbBufCol.implicitHeight + 4)
                            Column {
                                id: pbBufCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 254)
                                Text { text: "远程流媒体缓存上限"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "WebDAV / NAS / Jellyfin 高码率 4K Remux 预读内存上限"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 240; onDarkSurface: false
                                currentValue: Player.remoteCacheMB
                                options: [
                                    { value: 64, label: "64 MB" },
                                    { value: 128, label: "128 MB" },
                                    { value: 256, label: "256 MB" },
                                    { value: 512, label: "512 MB" }
                                ]
                                onSelected: function(v) { Player.setRemoteCacheMB(v); Hub.setSetting("remoteCacheMB", String(v)) }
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
                                id: itemObj944
                                required property var modelData
                                width: scCol.width; height: 28
                                Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: itemObj944.modelData.desc; color: Theme.ink2; font.pixelSize: 12; width: parent.width - 134; elide: Text.ElideRight }
                                Rectangle {
                                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                    height: 22; width: kLbl.implicitWidth + 14; radius: 5
                                    color: Theme.bgSunken; border.width: 1; border.color: Theme.borderSubtle
                                    Text { id: kLbl; anchors.centerIn: parent; text: itemObj944.modelData.key; color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.DemiBold }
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
                                text: "PipeWire 音频输出设备" + (PipeWire.runtimeVersion && PipeWire.runtimeVersion.length > 0 ? (" (v" + PipeWire.runtimeVersion + ")") : "")
                                color: Theme.ink1; font.pixelSize: 14; font.weight: Font.DemiBold
                                width: parent.width - 104; elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter
                            }
                            IconButton { anchors.right: parent.right; iconName: "refresh"; label: "刷新设备"; compact: true; onClicked: PipeWire.refreshSinks() }
                        }

                        Flow {
                            width: parent.width; spacing: 8
                            IconButton {
                                label: "自动默认输出"; compact: true; active: Player.activeAudioDevice === "auto"
                                onClicked: { Player.selectAudioDevice("auto"); Hub.setSetting("audioDevice", "auto") }
                            }
                            Repeater {
                                model: PipeWire.audioSinks
                                IconButton {
                                    required property var modelData
                                    label: modelData.description; compact: true; active: Player.activeAudioDevice === modelData.name
                                    onClicked: { Player.selectAudioDevice(modelData.name); Hub.setSetting("audioDevice", modelData.name) }
                                }
                            }
                        }

                        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                        Item {
                            width: parent.width; height: Math.max(44, au1Col.implicitHeight + 4)
                            Column {
                                id: au1Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; width: Math.max(120, parent.width - 240)
                                Text { text: "耳机双耳空间听感 (bs2b / SOFA HRTF)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                Text { text: "自动检测本机 SOFA HRTF 球谐文件进行双耳卷积，未安装时回退 J. Meier bs2b 交叉馈送"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 226; onDarkSurface: false
                                currentValue: PipeWire.spatialProfile
                                options: [
                                    { value: "stereo", label: "原生立体声" },
                                    { value: "headphones-hrtf", label: "bs2b" },
                                    { value: "headphones-sofa", label: "SOFA" }
                                ]
                                onSelected: function(v) {
                                    PipeWire.spatialProfile = v
                                    Hub.setSetting("spatialProfile", v)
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
                                checked: PipeWire.passthroughEnabled
                                onToggled: function(v) { PipeWire.passthroughEnabled = v; Hub.setSetting("passthrough", v ? "1" : "0") }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(42, au3Col.implicitHeight + 4)
                            Column {
                                id: au3Col; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; width: Math.max(120, parent.width - 68)
                                Text { text: "深夜影院模式（单级压缩限幅，不篡改对白增益）"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                Text { text: "小音量观影平滑压低爆炸峰值，与对白清晰度滑块单级融合避免双峰削波"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: PipeWire.nightModeEnabled
                                onToggled: function(v) {
                                    PipeWire.nightModeEnabled = v
                                    Hub.setSetting("nightMode", v ? "1" : "0")
                                }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(42, auLnCol.implicitHeight + 4)
                            Column {
                                id: auLnCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; width: Math.max(120, parent.width - 68)
                                Text { text: "EBU R128 智能响度均衡 (loudnorm -16 LUFS)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                Text { text: "统一不同片源与 IPTV 频道响度差异，避免切集忽大忽小"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: PipeWire.loudnormEnabled
                                onToggled: function(v) { PipeWire.loudnormEnabled = v; Hub.setSetting("loudnorm", v ? "1" : "0") }
                            }
                        }

                        Item {
                            width: parent.width; height: Math.max(42, auSoxrCol.implicitHeight + 4)
                            Column {
                                id: auSoxrCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; width: Math.max(120, parent.width - 68)
                                Text { text: "SoXR 28-bit 高精度重采样"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                Text { text: "使用 libsoxr 极高线性精度进行 44.1 / 48 / 96 / 192 kHz 采样率转换"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: PipeWire.soxrEnabled
                                onToggled: function(v) { PipeWire.soxrEnabled = v; Hub.setSetting("soxr", v ? "1" : "0") }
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
                                text: (Vulkan.vulkanApiVersion && Vulkan.vulkanApiVersion.length > 0 ? (Vulkan.vulkanApiVersion + " ") : "")
                                      + "显卡、显存与 Wayland 协议遥测（按需探测，待机不唤醒独显）"
                                color: Theme.ink1; font.pixelSize: 14; font.weight: Font.DemiBold
                                width: Math.max(120, parent.width - 104); wrapMode: Text.Wrap
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            IconButton { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; iconName: "refresh"; label: "探测显存"; compact: true; onClicked: Vulkan.refresh() }
                        }
                        Text { text: "主显卡: " + (Vulkan.primaryGpuName || "检测中") + (Vulkan.driverInfo.length > 0 ? (" (" + Vulkan.driverInfo + ")") : ""); color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                        Text { text: "显存占用: " + (Vulkan.vramTotalMB > 0 ? (Math.round(Vulkan.vramUsedMB) + " / " + Math.round(Vulkan.vramTotalMB) + " MB · 可用 " + Math.round(Vulkan.vramAvailableMB) + " MB · 档位 " + Vulkan.budgetTier) : "未检测到独立显存 / 共享内存"); color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                        Text {
                            text: "硬解分流: " + (Vulkan.supportsVulkanVideo
                                ? ("Direct HDR 下 HEVC/AV1" + (Vulkan.supportsVkVp9 ? "/VP9" : "")
                                   + " 走 Vulkan Video，H.264 走 " + (Vulkan.isNvidiaPrimary ? "NVDEC" : "VA-API"))
                                : (Vulkan.isNvidiaPrimary ? "NVDEC / CUDA" : "VA-API"))
                                + (Vulkan.vaapiDriverHint && Vulkan.vaapiDriverHint.length > 0 ? (" · " + Vulkan.vaapiDriverHint) : "")
                            color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap
                        }
                        Text { text: "计算特性: DP4a " + (Vulkan.dp4aSupported ? "就绪" : "不可用") + " · Optical Flow " + (Vulkan.supportsNvOpticalFlow ? "就绪" : "无") + " · PresentTiming " + (Vulkan.supportsPresentTiming ? "就绪" : "无") + " · RIFE " + (Player.rifeAvailable ? "就绪" : "未装") + " · MVTools " + (Player.mvtoolsAvailable ? "就绪" : "未装") + " · NVOF " + (Player.nvofAvailable ? "就绪" : "未装"); color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                        Text {
                            visible: !!WaylandBridge
                            text: "Wayland 协议: 休眠抑制 " + (WaylandBridge && WaylandBridge.idleInhibitAvailable ? "就绪" : "回退 DBus")
                                  + " · 视频内容标记 " + (WaylandBridge && WaylandBridge.contentTypeAvailable ? "就绪" : "无")
                                  + " · 合成器背景模糊 " + (WaylandBridge && WaylandBridge.nativeBlurActive
                                                        ? "已启用"
                                                        : (WaylandBridge && WaylandBridge.nativeBlurAvailable ? "协议支持（应用未启用）" : "无"))
                            color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap
                        }
                    }
                }

                // ========== 片库扫描与缓存维护 ==========
                Rectangle {
                    visible: settingsView.showHardware
                    width: parent.width; height: maintCol.implicitHeight + 32; radius: 14; color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                    Column {
                        id: maintCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 12

                        Item {
                            width: parent.width; height: 28
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "片库目录与磁盘缓存维护"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.DemiBold }
                            IconButton { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; iconName: "refresh"; label: "刷新占用"; compact: true; onClicked: Hub.refreshCacheStats() }
                        }

                        Item {
                            width: parent.width; height: Math.max(42, symCol.implicitHeight + 4)
                            Column {
                                id: symCol; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; width: Math.max(120, parent.width - 68)
                                Text { text: "扫描时跟随符号链接 (Symlink)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                Text { text: "开启后自动索引软链目录与外挂盘（内置 inode 防循环保护）"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: !Hub.settings || String(Hub.settings.scanFollowSymlinks || "1") !== "0"
                                onToggled: function(v) { Hub.setSetting("scanFollowSymlinks", v ? "1" : "0") }
                            }
                        }

                        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                        Text {
                            readonly property var cs: Hub.cacheStats || ({})
                            text: "可清理缓存总计: " + Theme.formatSize(cs.totalBytes || 0)
                                  + "（缩略图 " + Theme.formatSize(cs.thumbsBytes || 0)
                                  + " · 进度条预览 " + Theme.formatSize(cs.scrubBytes || 0)
                                  + " · 票根音频片段 " + Theme.formatSize(cs.audioBytes || 0) + "）"
                            color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap
                        }
                        Text {
                            text: "清理缓存不会删除你收藏的观影票根高清剧照与分镜本原图。"
                            color: Theme.ink3; font.pixelSize: 11; width: parent.width; wrapMode: Text.Wrap
                        }

                        Flow {
                            width: parent.width; spacing: 8
                            IconButton { iconName: "trash"; label: "清理进度预览缓存"; compact: true; outlined: true; onClicked: Hub.clearCache("scrub") }
                            IconButton { iconName: "trash"; label: "清理票根音频缓存"; compact: true; outlined: true; onClicked: Hub.clearCache("audio") }
                            IconButton { iconName: "trash"; label: "清理全部可再生缓存"; compact: true; outlined: true; onClicked: Hub.clearCache("all") }
                        }

                        Rectangle { visible: Hub.folderBookmarks.length > 0; width: parent.width; height: 1; color: Theme.borderSubtle }

                        Column {
                            visible: Hub.folderBookmarks.length > 0
                            width: parent.width; spacing: 6
                            Text { text: "已索引本地目录 (" + Hub.folderBookmarks.length + ")"; color: Theme.ink2; font.pixelSize: 12; font.weight: Font.Medium }
                            Repeater {
                                model: Hub.folderBookmarks
                                Item {
                                    id: itemObj1173
                                    required property var modelData
                                    width: parent.width; height: 32
                                    Text {
                                        anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                        width: Math.max(120, parent.width - 146)
                                        text: itemObj1173.modelData.path || itemObj1173.modelData.name || ""
                                        color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 11; elide: Text.ElideMiddle
                                    }
                                    Row {
                                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                                        IconButton { iconName: "refresh"; label: "重扫"; compact: true; buttonHeight: 26; outlined: true; onClicked: Hub.scanFolder(itemObj1173.modelData.path) }
                                        IconButton { iconName: "trash"; compact: true; buttonHeight: 26; outlined: true; tooltip: "从片库移除该目录"; onClicked: Hub.removeFolderBookmark(itemObj1173.modelData.path, true) }
                                    }
                                }
                            }
                        }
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
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "AI MCP 接入控制台 (2025-11-25)"; color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold }
                            Rectangle {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                height: 22; width: stLbl.implicitWidth + 14; radius: 11
                                color: Hub.connected ? "#2222c55e" : "#22ef4444"
                                Text { id: stLbl; anchors.centerIn: parent; text: Hub.connected ? "● MCP 运行中" : "● Hub 离线"; color: Hub.connected ? Theme.badgeOk : Theme.badgeWarn; font.pixelSize: 11; font.weight: Font.DemiBold }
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
                                checked: !!(Hub.mcpInfo && Hub.mcpInfo.readOnly)
                                onToggled: function(v) { Hub.setSetting("mcp_read_only", v ? "1" : "0") }
                            }
                        }

                        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                        Text { text: "HTTP Endpoint: " + ((Hub.mcpInfo && Hub.mcpInfo.endpoint) || "http://127.0.0.1:47800/mcp"); color: Theme.accent; font.family: Theme.fontMono; font.pixelSize: 11; wrapMode: Text.WrapAnywhere; width: parent.width }
                        Text { text: "Token Path:    " + ((Hub.mcpInfo && Hub.mcpInfo.tokenPath) || "~/.local/share/lumacinema/mcp.token"); color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 11; wrapMode: Text.WrapAnywhere; width: parent.width }
                        Text { text: "Stdio Command: luma-hub --mcp-stdio"; color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 11; width: parent.width }

                        Flow {
                            width: parent.width; spacing: 8
                            IconButton {
                                iconName: "copy"; label: "复制 Bearer Token"; compact: true
                                onClicked: {
                                    if (Hub.mcpInfo && Hub.mcpInfo.token) {
                                        Desktop.copyText(Hub.mcpInfo.token, "MCP Bearer Token 已复制到剪贴板")
                                    }
                                }
                            }
                            IconButton {
                                iconName: "copy"; label: "复制 curl 测试命令"; compact: true
                                onClicked: {
                                    var ep = (Hub.mcpInfo && Hub.mcpInfo.endpoint) || "http://127.0.0.1:47800/mcp"
                                    var tok = (Hub.mcpInfo && Hub.mcpInfo.token) || "<TOKEN>"
                                    Desktop.copyText("curl -s -X POST " + ep + " -H 'Content-Type: application/json' -H 'Authorization: Bearer " + tok + "' -d '{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}'", "curl 测试命令已复制到剪贴板")
                                }
                            }
                            IconButton {
                                iconName: "copy"; label: "复制 MCP 客户端 JSON"; compact: true; accentFilled: true
                                onClicked: {
                                    Desktop.copyText("{\"mcpServers\":{\"lumacinema\":{\"command\":\"luma-hub\",\"args\":[\"--mcp-stdio\"]}}}", "MCP 客户端配置 JSON 已复制到剪贴板")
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
                        Text { text: "面向 Linux 的 HDR 影院播放器与本地媒体库。基于 C++23 / Qt 6 Quick、libmpv (gpu-next / libplacebo)、PipeWire (ITU-R BS.1770-4) 与 Rust Tokio (SQLite WAL / FTS5 / MCP 2025-11-25) 构建。"; color: Theme.ink2; font.pixelSize: 13; wrapMode: Text.Wrap; width: parent.width; lineHeight: 1.5 }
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
