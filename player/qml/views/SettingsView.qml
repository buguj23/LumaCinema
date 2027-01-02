pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema
import QtQuick.Dialogs

// LumaCinema v0.7 Settings View — Responsive Layout + Live Search + Display Color Management + On-Demand Hardware Telemetry
Item {
    id: settingsView
    objectName: "settingsView"
    property string activeSection: "appearance"
    property string filterText: ""
    property bool nativeWindowFrame: false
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

    Component.onCompleted: {
        if (activeSection === "audio" || showAudio) {
            PipeWire.ensureAudioSubsystemInitialized()
        }
        if (activeSection === "playback" || showPlayback || activeSection === "library" || showHardware) {
            Player.ensureVapourSynthProbed()
        }
    }

    onActiveSectionChanged: {
        if (activeSection === "playback") {
            Player.ensureVapourSynthProbed()
        }
        if (activeSection === "library") {
            Vulkan.ensureInitialized()
            Player.ensureVapourSynthProbed()
            Hub.refreshCacheStats()
        }
        if (activeSection === "audio") PipeWire.ensureAudioSubsystemInitialized()
        if (activeSection === "ai") Hub.refreshMcpInfo()
    }
    onShowPlaybackChanged: {
        if (showPlayback) Player.ensureVapourSynthProbed()
    }
    onShowAudioChanged: {
        if (showAudio) PipeWire.ensureAudioSubsystemInitialized()
    }
    onShowHardwareChanged: {
        if (showHardware) {
            Vulkan.ensureInitialized()
            Player.ensureVapourSynthProbed()
            Hub.refreshCacheStats()
        }
    }
    onShowAiChanged: {
        if (showAi) Hub.refreshMcpInfo()
    }

    readonly property bool searching: filterText.trim().length > 0
    function shortcutTokens(keyStr) {
        var s = String(keyStr || "").replace(/或/g, "/").replace(/\s+/g, " ").trim()
        var raw = s.split(/(\+|\/)/)
        var out = []
        for (var i = 0; i < raw.length; ++i) {
            var p = raw[i].trim()
            if (!p) continue
            out.push({ sep: (p === "+" || p === "/"), t: p })
        }
        return out
    }

    function matches(keywords) {
        if (!searching) return true
        return keywords.toLowerCase().indexOf(filterText.trim().toLowerCase()) >= 0
    }

    readonly property bool showAppearanceTheme: (activeSection === "appearance" || searching) && matches("外观 主题 浅色 深色 跟随系统 首页样式 欢迎页 片库 媒体中心 原生 圆角 窗口 边框 theme dark light system home native rounded window frame corners")
    readonly property bool showAppearanceAccent: (activeSection === "appearance" || searching) && matches("强调色 颜色 hex accent color")
    readonly property bool showAppearanceMotion: (activeSection === "appearance" || searching) && matches("一致性 动效 模糊 毛玻璃 blur motion")
    readonly property bool showPlayback: (activeSection === "playback" || searching) && matches("播放 hdr 色调映射 色域 dp3 display p3 srgb adobe bt2020 icc 显示器 色彩管理 校色 观感 标准 层次 明亮 动态 快进 步长 字幕 编码 音轨 语言 缓存 缓冲 超分 着色器 补帧 硬解 软解 自动连播 播完 截图 格式 png webp jxl 全屏 隐藏 gamut color profile native libplacebo ffmpeg 实验引擎诊断")
    readonly property bool showShortcuts: (activeSection === "shortcuts" || searching) && matches("快捷键 热键 键盘 空格 方向键 倍速 全屏 截图 示波器 shortcut key")
    readonly property bool showAudio: (activeSection === "audio" || searching) && matches("音频 pipewire 直通 深夜 对白 耳机 空间 声道 响度 均衡 重采样 soxr loudnorm sofa hrtf bs2b passthrough night camilla camilladsp dsp 分频 crossover linkwitz butterworth 抖动 噪声整形 dither lipshitz shibata")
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
                    width: parent.width; height: 32; radius: Theme.radiusControl
                    color: Theme.fieldBg
                    border.width: 1
                    border.color: setSearch.activeFocus ? Theme.uiAccent : Theme.borderSubtle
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

                    // Critically damped OutQuint active category pill (GPU-composited Translate, zero bounce/jitter)
                    Rectangle {
                        id: activeCatPill
                        visible: parent.activeCatIdx >= 0
                        x: 0
                        y: 0
                        width: parent.width
                        height: 36
                        radius: Theme.radiusControlLg
                        color: Theme.darkMode ? "#1c202a" : Theme.bgRaised
                        border.width: 1
                        border.color: Theme.darkMode ? "#38ffffff" : Theme.borderSubtle
                        readonly property real targetY: Math.max(0, parent.activeCatIdx) * 40
                        transform: Translate {
                            y: activeCatPill.targetY
                            Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFeedback; easing.type: Theme.easeOutEmphasized } }
                        }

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
                                objectName: "settingsSection_" + modelData.id
                                readonly property bool sel: !settingsView.searching && settingsView.activeSection === modelData.id
                                width: parent.width; height: 36
                                activeFocusOnTab: true
                                Accessible.role: Accessible.PageTab
                                Accessible.name: modelData.label
                                function activateSection(instant) {
                                    setSearch.text = ""
                                    settingsView.sectionSelected(modelData.id)
                                    if (instant || Theme.reducedMotion) {
                                        settingsSwapAnim.stop()
                                        rightCol.opacity = 1.0
                                        settingsColTx.y = 0
                                    } else {
                                        settingsSwapAnim.restart()
                                    }
                                }
                                Keys.onReturnPressed: activateSection(true)
                                Keys.onEnterPressed: activateSection(true)
                                Keys.onSpacePressed: activateSection(true)

                                Rectangle {
                                    anchors.fill: parent; radius: Theme.radiusControlLg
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
                NumberAnimation { target: rightCol; property: "opacity"; from: 0.0; to: 1.0; duration: Theme.durFeedbackSlow; easing.type: Theme.easeOut }
                NumberAnimation { target: settingsColTx; property: "y"; from: 10; to: 0; duration: Theme.durDrawerEnter; easing.type: Theme.easeOutEmphasized }
            }

            Column {
                id: rightCol
                transform: Translate { id: settingsColTx; y: 0 }
                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                anchors.leftMargin: 12; anchors.rightMargin: 28; anchors.topMargin: 16
                spacing: 16

                // Empty search state
                BentoTile {
                    visible: settingsView.searching && !settingsView.hasAnyMatch
                    width: parent.width; height: 120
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
                    BentoTile {
                        width: parent.width; height: themeOuterCol.implicitHeight
                        Column {
                            id: themeOuterCol
                            width: parent.width
                            Item {
                                width: parent.width; height: Math.max(64, themeRowCol.implicitHeight + 26)
                                Row {
                                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 238); spacing: 12
                                    Rectangle { width: 34; height: 34; radius: Theme.radiusCapsule; color: Theme.bgSunken; anchors.verticalCenter: parent.verticalCenter; VectorIcon { anchors.centerIn: parent; name: Theme.darkMode ? "moon" : "sun"; size: 16; color: Theme.ink2 } }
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
                                                            width: parent.width; height: Math.max(64, shellRowCol.implicitHeight + 26)
                                                            Row {
                                                                anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                                                width: Math.max(120, parent.width - 246); spacing: 12
                                                                Rectangle { width: 34; height: 34; radius: Theme.radiusCapsule; color: Theme.bgSunken; anchors.verticalCenter: parent.verticalCenter; VectorIcon { anchors.centerIn: parent; name: "sparkles"; size: 16; color: Theme.ink2 } }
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
                            Item {
                                id: homeStyleCollapse
                                width: parent.width
                                clip: true
                                readonly property bool expanded: Theme.homeShell === "legacy"
                                height: expanded ? (homeStyleInner.height + 1) : 0
                                opacity: expanded ? 1.0 : 0.0
                                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFeedback; easing.type: Theme.easeOut } }
                                Rectangle {
                                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                                    anchors.leftMargin: 16; anchors.rightMargin: 16
                                    height: 1; color: Theme.borderSubtle
                                }
                                Item {
                                    id: homeStyleInner
                                    y: 1
                                    transform: Translate {
                                        y: homeStyleCollapse.expanded ? 0 : -8
                                        Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFeedback; easing.type: Theme.easeOutEmphasized } }
                                    }
Item {
                                                                width: parent.width; height: Math.max(64, homeRowCol.implicitHeight + 26)
                                                                Row {
                                                                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                                                    width: Math.max(120, parent.width - 246); spacing: 12
                                                                    Rectangle { width: 34; height: 34; radius: Theme.radiusCapsule; color: Theme.bgSunken; anchors.verticalCenter: parent.verticalCenter; VectorIcon { anchors.centerIn: parent; name: "home"; size: 16; color: Theme.ink2 } }
                                                                    Column {
                                                                        id: homeRowCol
                                                                        width: parent.width - 46; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                                                                        Text { text: "首页视图样式"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                                                        Text { text: Theme.homeShell === "legacy" ? "在片库海报墙、分时段问候欢迎页与媒体中心三种布局间切换" : "当前为新首页（照片墙 × Fladder 片库 × Folia 分镜）；切回经典版后可选用这三种旧版布局"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                                                    }
                                                                }
                                                                SegmentedControl {
                                                                    anchors.right: parent.right; anchors.rightMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                                                    width: 216; onDarkSurface: false
                                                                    enabled: Theme.homeShell === "legacy"
                                                                    opacity: Theme.homeShell === "legacy" ? 1.0 : 0.45
                                                                    currentValue: Theme.homeStyle
                                                                    options: [{ value: "library", label: "片库墙" }, { value: "welcome", label: "欢迎页" }, { value: "hub", label: "媒体中心" }]
                                                                    onSelected: function(v) { Theme.homeStyle = v; Hub.setSetting("homeStyle", v) }
                                                                }
                                                            }
                                }
                            }
                            Item {
                                width: parent.width; height: Math.max(64, nativeFrameCol.implicitHeight + 26)
                                Row {
                                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 120); spacing: 12
                                    Rectangle { width: 34; height: 34; radius: Theme.radiusCapsule; color: Theme.bgSunken; anchors.verticalCenter: parent.verticalCenter; VectorIcon { anchors.centerIn: parent; name: "maximize"; size: 16; color: Theme.ink2 } }
                                    Column {
                                        id: nativeFrameCol
                                        width: parent.width - 46; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                                        Text { text: "系统原生窗口边框（标题栏）"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                        Text { text: "默认关闭：无边框 + 自绘顶栏 + 12px 圆角。开启后交由桌面合成器绘制系统标题栏与边框"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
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
                    BentoTile {
                        width: parent.width; height: swatchCol.implicitHeight + 32
                        Column {
                            id: swatchCol
                            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 12
                            Text { text: "用于按钮、选中状态与高亮元素；浅色自定义值自动切换深色前景色以保证对比度。"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                            Flow {
                                width: parent.width; spacing: 10
                                Repeater {
                                    model: Theme.accentSwatches
                                    Item {
                                        id: rectangleObj334
                                        required property var modelData
                                        readonly property bool sel: Theme.accentName === modelData.id
                                        readonly property color swatchColor: Theme.darkMode ? modelData.darkHex : modelData.hex
                                        readonly property bool isLightSwatch: (0.2126 * swatchColor.r + 0.7152 * swatchColor.g + 0.0722 * swatchColor.b) > 0.56
                                        width: 40; height: 40
                                        Rectangle {
                                            anchors.centerIn: parent
                                            width: 40; height: 40; radius: 20
                                            color: "transparent"
                                            border.width: 2
                                            border.color: rectangleObj334.swatchColor
                                            opacity: rectangleObj334.sel || swMa.containsMouse ? 1.0 : 0.0
                                            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }
                                        }
                                        Rectangle {
                                            anchors.centerIn: parent
                                            width: 32; height: 32; radius: 16
                                            color: rectangleObj334.swatchColor
                                            border.width: rectangleObj334.sel ? 0 : 1
                                            border.color: Theme.borderSubtle
                                            scale: (swMa.pressed && !Theme.reducedMotion) ? 0.92 : 1.0
                                            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                                            VectorIcon {
                                                visible: rectangleObj334.sel
                                                anchors.centerIn: parent
                                                name: "check"; size: 15
                                                color: rectangleObj334.isLightSwatch ? "#0e1014" : "#ffffff"
                                            }
                                        }
                                        MouseArea {
                                            id: swMa
                                            anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                            onClicked: { Theme.accentName = rectangleObj334.modelData.id; Hub.setSetting("accentName", rectangleObj334.modelData.id) }
                                        }
                                    }
                                }
                            }
                            Flow {
                                width: parent.width; spacing: 10
                                Rectangle {
                                    width: 142; height: 32; radius: 8; color: Theme.fieldBg
                                    border.width: 1; border.color: hexIn.activeFocus ? Theme.uiAccent : Theme.borderSubtle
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
                    BentoTile {
                        width: parent.width; height: motionCardCol.implicitHeight
                        Column {
                            id: motionCardCol
                            width: parent.width
                            Item {
                                width: parent.width; height: Math.max(64, motTxtCol.implicitHeight + 24)
                                Row {
                                    anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(120, parent.width - 176); spacing: 12
                                    Rectangle { width: 34; height: 34; radius: Theme.radiusCapsule; color: Theme.bgSunken; anchors.verticalCenter: parent.verticalCenter; VectorIcon { anchors.centerIn: parent; name: "sparkles"; size: 15; color: Theme.ink2 } }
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
                                    Rectangle { width: 34; height: 34; radius: Theme.radiusCapsule; color: Theme.bgSunken; anchors.verticalCenter: parent.verticalCenter; VectorIcon { anchors.centerIn: parent; name: "sliders"; size: 15; color: Theme.ink2 } }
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
                    BentoTile {
                        width: parent.width; height: cmCol.implicitHeight + 32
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
                                    Flow {
                                        width: parent.width; spacing: 8
                                        Repeater {
                                            model: [
                                                { label: "sRGB", pct: Math.round(DisplayColor.srgbCoveragePct) },
                                                { label: "Display P3", pct: Math.round(DisplayColor.p3CoveragePct) },
                                                { label: "Adobe RGB", pct: Math.round(DisplayColor.adobeCoveragePct) }
                                            ]
                                            Rectangle {
                                                id: gamutBadge
                                                required property var modelData
                                                height: 24; radius: 12
                                                width: gBadgeRow.implicitWidth + 16
                                                color: Theme.uiAccentSoft
                                                border.width: 1
                                                border.color: Qt.rgba(Theme.uiAccent.r, Theme.uiAccent.g, Theme.uiAccent.b, 0.25)
                                                Row {
                                                    id: gBadgeRow
                                                    anchors.centerIn: parent; spacing: 5
                                                    Rectangle { width: 6; height: 6; radius: 3; color: Theme.uiAccent; anchors.verticalCenter: parent.verticalCenter }
                                                    Text {
                                                        text: gamutBadge.modelData.label + " " + gamutBadge.modelData.pct + "%"
                                                        color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Medium
                                                        anchors.verticalCenter: parent.verticalCenter
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    Text {
                                        text: "色彩链路：" + Player.colorPipelineSummary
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
                BentoTile {
                    visible: settingsView.showPlayback
                    width: parent.width; height: pbCol.implicitHeight + 32
                    Column {
                        id: pbCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 12

                        Item {
                            width: parent.width
                            height: Math.max(64, nativeEngineText.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 92); spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken; border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "cpu"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: nativeEngineText
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 3
                                    Text {
                                        text: Player.nativeVideoEngineDiagnostics.compiled === false
                                            ? "实验性 FFmpeg + libplacebo 引擎（已冻结）"
                                            : "实验性 FFmpeg + libplacebo 引擎"
                                        color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width
                                    }
                                    Text { text: Player.nativeVideoEngineReason; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                    Text {
                                        readonly property var diagnostics: Player.nativeVideoEngineDiagnostics
                                        visible: diagnostics.selected === true
                                        text: {
                                            if (!diagnostics.active)
                                                return "等待原生引擎呈现画面"

                                            const media = Player.mediaInfo
                                            const playback = diagnostics.playback || {}
                                            let source = "未知"
                                            if (media.nativeCpuDecode === true) {
                                                if (media.gamma === "pq")
                                                    source = "HDR (PQ)"
                                                else if (media.gamma === "hlg")
                                                    source = "HDR (HLG)"
                                                else if (media.isHdr === false)
                                                    source = "SDR"
                                            }
                                            const output = playback.outputColorSpace === "rec709_bt1886_100nits_sdr"
                                                ? "SDR (Rec.709 / BT.1886 / 100 nits)"
                                                : String(playback.outputColorSpace || "未知")
                                            return "片源 " + source + " · 输出 " + output
                                        }
                                        color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 10; width: parent.width; wrapMode: Text.Wrap
                                    }
                                }
                            }
                            ToggleSwitch {
                                objectName: "nativeEngineToggle"
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: Player.nativeVideoEngineEnabled
                                onToggled: function(v) {
                                    Player.setNativeVideoEngineEnabled(v)
                                    Hub.setSetting("nativeVideoEngine", v ? "1" : "0")
                                }
                            }
                        }

                        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                                                Item {
                            width: parent.width
                            height: Math.max(64, pb1Col.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 276)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "sparkles"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pb1Col
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "HDR 观感模式"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "标准 / 层次(BT.2390+对比恢复) / 明亮(1.35×) / 动态(1.58×)"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 252; onDarkSurface: false
                                    currentValue: Player.toneMode
                                    options: [{ value: "standard", label: "标准" }, { value: "detail", label: "层次" }, { value: "bright", label: "明亮" }, { value: "dynamic", label: "动态" }]
                                    onSelected: function(v) { Player.setToneMode(v); Hub.setSetting("toneMode", v) }
                            }
                        }

                                                Item {
                            width: parent.width
                            height: Math.max(64, pb2Col.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 296)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "palette"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pb2Col
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "HDR 色调映射曲线"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "libplacebo 动态峰值映射曲线"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 272; onDarkSurface: false
                                    currentValue: Player.toneMapping
                                    options: [{ value: "bt.2390", label: "BT.2390" }, { value: "bt.2446a", label: "BT.2446a" }, { value: "spline", label: "Spline" }, { value: "st2094-40", label: "ST2094" }]
                                    onSelected: function(v) { Player.setToneMapping(v); Hub.setSetting("toneMapping", v) }
                            }
                        }

                                                Item {
                            width: parent.width
                            height: Math.max(64, pb3Col.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 264)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "fwd10"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pb3Col
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "快进 / 快退步长"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "左右方向键及工具栏快进退单次跳转秒数"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 240; onDarkSurface: false
                                    currentValue: Player.seekStepSec
                                    options: [{ value: 5, label: "5 秒" }, { value: 10, label: "10 秒" }, { value: 15, label: "15 秒" }, { value: 30, label: "30 秒" }]
                                    onSelected: function(v) { Player.setSeekStepSec(v); Hub.setSetting("seekStepSec", "" + v) }
                            }
                        }

                                                Item {
                            width: parent.width
                            height: Math.max(64, pb4Col.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 76)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "cpu"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pb4Col
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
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
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: Player.hwdecEnabled
                                onToggled: function(v) { Player.setHwdecEnabled(v); Hub.setSetting("hwdecEnabled", v ? "1" : "0") }
                            }
                        }

                                                Item {
                            width: parent.width
                            height: Math.max(64, pb5Col.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 76)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "subtitles"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pb5Col
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "HDR 字幕防刺眼压暗"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "仅在播放真实 HDR 片源时柔化纯白字幕亮度，默认保留彩色 ASS 特效字幕"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: Player.hdrSubtitleDim
                                onToggled: function(v) { Player.setHdrSubtitleDim(v); Hub.setSetting("hdrSubtitleDim", v ? "1" : "0") }
                            }
                        }

                                                Item {
                            width: parent.width
                            height: Math.max(64, pb6Col.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 76)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "next"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pb6Col
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "播完自动连播队列下一集"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "从片库或分集列表起播时自动建立连续播放队列"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: Player.autoPlayNext
                                onToggled: function(v) { Player.setAutoPlayNext(v); Hub.setSetting("autoPlayNext", v ? "1" : "0") }
                            }
                        }

                        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                                                Item {
                            width: parent.width
                            height: Math.max(64, pb7Col.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 254)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "play"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pb7Col
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "影片播完动作"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "无下一集队列时的播放结束行为"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 230; onDarkSurface: false
                                    currentValue: Player.endAction
                                    options: [{ value: "pause", label: "暂停" }, { value: "loop", label: "循环" }, { value: "close", label: "返回片库" }]
                                    onSelected: function(v) { Player.setEndAction(v); Hub.setSetting("endAction", v) }
                            }
                        }

                                                Item {
                            width: parent.width
                            height: Math.max(64, pb8Col.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 256)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "fullscreen"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pb8Col
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "全屏自动隐藏控制栏"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "全屏观影时鼠标静止后隐藏顶栏与控制栏的延迟"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 232; onDarkSurface: false
                                    currentValue: Theme.hudHideDelayMs
                                    options: [{ value: 0, label: "永不" }, { value: 3000, label: "3 秒" }, { value: 5000, label: "5 秒" }]
                                    onSelected: function(v) { Theme.hudHideDelayMs = v; Hub.setSetting("hudHideDelayMs", String(v)) }
                            }
                        }

                                                Item {
                            width: parent.width
                            height: Math.max(64, pb9Col.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 276)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "camera"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pb9Col
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "截图方式 (S)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "异步写入截图文件，避免阻塞播放线程"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 252; onDarkSurface: false
                                    currentValue: Player.screenshotMode
                                    options: [{ value: "save", label: "存文件" }, { value: "clipboard", label: "剪贴板" }, { value: "save_and_copy", label: "存并复制" }]
                                    onSelected: function(v) { Player.setScreenshotMode(v); Hub.setSetting("screenshotMode", v) }
                            }
                        }

                                                Item {
                            width: parent.width
                            height: Math.max(64, pbFmtCol.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 276)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "film"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pbFmtCol
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "截图导出格式"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "PNG 无损兼容、WebP 轻量、JPEG XL (JXL) 兼顾广色域与体积"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 252; onDarkSurface: false
                                    currentValue: Player.screenshotFormat
                                    options: [{ value: "png", label: "PNG" }, { value: "webp", label: "WebP" }, { value: "jxl", label: "JXL" }]
                                    onSelected: function(v) { Player.setScreenshotFormat(v); Hub.setSetting("screenshotFormat", v) }
                            }
                        }

                        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                        Column {
                            width: parent.width
                            spacing: 10
                            Text { text: "应用播放配置"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium }
                            Text {
                                width: parent.width
                                text: "原子保存画质与缓存配置：省电关闭增强与补帧；画质启用轻量 ArtCNN。硬解与输出仍按实际能力降级。"
                                wrapMode: Text.Wrap
                                color: Theme.ink3
                                font.pixelSize: 12
                            }
                            SegmentedControl {
                                width: Math.min(300, parent.width)
                                onDarkSurface: false
                                currentValue: ""
                                options: [{ value: "balanced", label: "均衡" }, { value: "battery", label: "省电" }, { value: "quality", label: "画质" }]
                                onSelected: function(value) { Hub.applyPlaybackProfile(value) }
                            }
                        }

                        Item {
                            width: parent.width
                            height: Math.max(64, pbShCol.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 356)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "layers"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pbShCol
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "默认神经超分着色器"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "新片起播时自动挂载的 GLSL 超分与色度栈"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 332; onDarkSurface: false
                                    currentValue: Player.shaderPreset
                                    options: [
                                    { value: "none", label: "原画" },
                                    { value: "artcnn", label: "ArtCNN" },
                                    { value: "cunny", label: "CuNNy" },
                                    { value: "fsrcnnx", label: "FSRCNNX" },
                                    { value: "chroma", label: "CfL" }
                                    ]
                                    onSelected: function(v) { Player.setShaderPreset(v); Hub.setSetting("shaderPreset", v) }
                            }
                        }

                                                Item {
                            width: parent.width
                            height: Math.max(64, pbIntCol.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 376)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "sliders"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pbIntCol
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "默认运动补帧模式"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "防抖动消除 24p 3:2 顿挫；NVOF 走 RTX 硬件光流引擎，RIFE 需切 Vulkan HDR 直出"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 352; onDarkSurface: false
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
                            width: parent.width
                            height: Math.max(64, pbAlangCol.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 308)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "audio"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pbAlangCol
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "首选音轨语言"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "多音轨封装自动选轨优先级"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 284; onDarkSurface: false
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
                            width: parent.width
                            height: Math.max(64, pbSlangCol.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 308)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "subtitles"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pbSlangCol
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "首选字幕语言"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "内封与外挂字幕自动选轨优先级"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 284; onDarkSurface: false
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
                            width: parent.width
                            height: Math.max(64, pbEncCol.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 336)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "info"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pbEncCol
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "外挂字幕字符编码"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "解决老番 / 港台片源 GBK、Big5、Shift-JIS 字幕乱码"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 312; onDarkSurface: false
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
                            width: parent.width
                            height: Math.max(64, pbBufCol.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 296)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "download"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: pbBufCol
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "远程流媒体缓存上限"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width }
                                    Text { text: "WebDAV / NAS / Jellyfin 高码率 4K Remux 预读内存上限"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 272; onDarkSurface: false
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

                // ========== 快捷键速查（3 组卡片 + 独立微键帽） ==========
                Column {
                    visible: settingsView.showShortcuts
                    width: parent.width; spacing: 12

                    Repeater {
                        model: [
                            {
                                title: "基础播控",
                                subtitle: "播放暂停、跳转步长、倍速与音量",
                                items: [
                                    { key: "Space / K",       desc: "播放 / 暂停（播完按 Space 重播）" },
                                    { key: "← / →  或  J / L", desc: "快退 / 快进（单次步长）" },
                                    { key: "Shift + ← / →",   desc: "3 倍步长快速跳转" },
                                    { key: "0 – 9",           desc: "快速跳转到影片 0% – 90% 位置" },
                                    { key: "Home / End",      desc: "回到开头 / 跳至片尾" },
                                    { key: "[  /  ]  /  ⌫",   desc: "倍速 -0.1× / +0.1× / 归零 1.0×" },
                                    { key: "↑ / ↓  /  M",     desc: "音量 ±5%（最高 150%）/ 静音" },
                                    { key: ", / .",           desc: "逐帧后退 / 逐帧前进" },
                                    { key: "Shift+L / Alt+L", desc: "A-B 片段循环设点（A → B → 清除）/ 立即清除循环" },
                                    { key: "P",               desc: "打开 / 关闭当前播放队列与剧集切换抽屉" }
                                ]
                            },
                            {
                                title: "画质与校色",
                                subtitle: "HDR 观感面板、A/B 分屏、示波器与截图",
                                items: [
                                    { key: "H / B / G",       desc: "HDR 画质面板 / A/B 分屏对比 / 切换示波器与斑马纹" },
                                    { key: "I / Shift + I",   desc: "媒体规格信息 / 实时统计与摄影机取景器参考层" },
                                    { key: "Shift + N",       desc: "切换深夜独映模式（对白增强压缩 + 暗房微光）" },
                                    { key: "S",               desc: "异步高清截图（带字幕）" }
                                ]
                            },
                            {
                                title: "分镜与窗口",
                                subtitle: "全屏、名场面定格分镜、直播换台与画中画",
                                items: [
                                    { key: "F / 双击画面",     desc: "进入 / 退出全屏播放" },
                                    { key: "Shift + G",       desc: "定格名场面静帧 + 5 色 Oklab 色卡 + 当前字幕收入分镜本" },
                                    { key: "PageUp / PageDn", desc: "直播上一台 / 下一台（或章节切换）" },
                                    { key: "Alt + T",         desc: "切换窗口置顶迷你画中画模式" },
                                    { key: "Ctrl+K / O / U",  desc: "全局搜索 & 台词瞬移 / 打开本地文件 / 打开网络流 URL" }
                                ]
                            }
                        ]
                        BentoTile {
                            id: scGroupCard
                            required property var modelData
                            width: parent.width; height: scGroupCol.implicitHeight + 32
                            borderColor: Theme.cardRim

                            Column {
                                id: scGroupCol
                                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                                anchors.margins: 16; spacing: 6

                                Row {
                                    spacing: 8
                                    Text { text: scGroupCard.modelData.title; color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold; anchors.verticalCenter: parent.verticalCenter }
                                    Text { text: scGroupCard.modelData.subtitle; color: Theme.ink3; font.pixelSize: 11; anchors.verticalCenter: parent.verticalCenter }
                                }
                                Item { width: 1; height: 2 }

                                Repeater {
                                    model: scGroupCard.modelData.items
                                    Item {
                                        id: scRow
                                        required property var modelData
                                        width: scGroupCol.width
                                        height: Math.max(34, scKeysRow.height)

                                        Text {
                                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                            anchors.right: scKeysRow.left; anchors.rightMargin: 18
                                            text: scRow.modelData.desc
                                            color: Theme.ink2; font.pixelSize: 12
                                            elide: Text.ElideRight
                                        }
                                        Row {
                                            id: scKeysRow
                                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                            spacing: 4
                                            Repeater {
                                                model: settingsView.shortcutTokens(scRow.modelData.key)
                                                Item {
                                                    id: tokItem
                                                    required property var modelData
                                                    readonly property bool isSep: modelData.sep
                                                    width: isSep ? sepTxt.implicitWidth : capBox.width
                                                    height: isSep ? 20 : 24
                                                    anchors.verticalCenter: parent.verticalCenter

                                                    Text {
                                                        id: sepTxt
                                                        visible: tokItem.isSep
                                                        anchors.centerIn: parent
                                                        text: tokItem.modelData.t
                                                        color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                                                    }

                                                    Item {
                                                        id: capBox
                                                        visible: !tokItem.isSep
                                                        width: capLbl.implicitWidth + 14; height: 23
                                                        anchors.verticalCenter: parent.verticalCenter
                                                        Rectangle {
                                                            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                                                            anchors.topMargin: 3
                                                            height: 20; radius: 4
                                                            color: Theme.darkMode ? "#5c000000" : "#26000000"
                                                        }
                                                        Rectangle {
                                                            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                                                            height: 20; radius: 4
                                                            color: Theme.darkMode ? "#262a33" : "#f5f3ee"
                                                            border.width: 1
                                                            border.color: Theme.darkMode ? "#44ffffff" : "#d2ccc0"
                                                            Text {
                                                                id: capLbl
                                                                anchors.centerIn: parent
                                                                text: tokItem.modelData.t
                                                                color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.DemiBold
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                // ========== 音频与 PipeWire ==========
                BentoTile {
                    visible: settingsView.showAudio
                    width: parent.width; height: auCol.implicitHeight + 32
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
                            Repeater {
                                model: {
                                    var out = [{ name: "auto", description: "自动默认输出" }]
                                    var sinks = PipeWire.audioSinks || []
                                    for (var i = 0; i < sinks.length; ++i) {
                                        out.push({ name: String(sinks[i].name || ""), description: String(sinks[i].description || sinks[i].name || "设备") })
                                    }
                                    return out
                                }
                                Rectangle {
                                    id: devPill
                                    required property var modelData
                                    readonly property bool sel: Player.activeAudioDevice === modelData.name
                                    height: 34; radius: Theme.radiusCapsule
                                    width: Math.min(devRow.implicitWidth + 26, 320)
                                    color: sel ? (Theme.darkMode ? "#2c2823" : "#24211d") : (devMa.containsMouse ? Theme.bgControl : Theme.bgRaised)
                                    border.width: sel ? 2 : 1
                                    border.color: sel ? (Theme.darkMode ? "#8c96a6" : "#343841") : Theme.cardRim
                                    Behavior on color { ColorAnimation { duration: Theme.durFast } }
                                    Row {
                                        id: devRow
                                        anchors.centerIn: parent
                                        spacing: 7
                                        Rectangle {
                                            visible: devPill.sel
                                            width: 6; height: 6; radius: 3
                                            color: Theme.emeraldDot
                                            anchors.verticalCenter: parent.verticalCenter
                                        }
                                        Text {
                                            text: devPill.modelData.description
                                            color: devPill.sel ? "#f7f5ef" : Theme.ink2
                                            font.family: Theme.fontSans; font.pixelSize: 12
                                            font.weight: devPill.sel ? Font.DemiBold : Font.Normal
                                            elide: Text.ElideRight
                                            width: Math.min(implicitWidth, 264)
                                            anchors.verticalCenter: parent.verticalCenter
                                        }
                                    }
                                    Accessible.role: Accessible.Button
                                    Accessible.name: modelData.description
                                    MouseArea {
                                        id: devMa
                                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                        onClicked: { Player.selectAudioDevice(devPill.modelData.name); Hub.setSetting("audioDevice", devPill.modelData.name) }
                                    }
                                }
                            }
                        }

                        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                                                Item {
                            width: parent.width
                            height: Math.max(64, au1Col.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 282)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "headphones"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: au1Col
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "耳机双耳空间听感 (bs2b / SOFA HRTF)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                    Text { text: "自动检测本机 SOFA HRTF 球谐文件进行双耳卷积，未安装时回退 J. Meier bs2b 交叉馈送"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            SegmentedControl {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 258; onDarkSurface: false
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
                            width: parent.width
                            height: Math.max(64, au2Col.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 76)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "audio"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: au2Col
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "HDMI 源码直通 (TrueHD Atmos / DTS:X / DoP)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                    Text { text: "透传原始比特流至功放或回音壁"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: PipeWire.passthroughEnabled
                                onToggled: function(v) { PipeWire.passthroughEnabled = v; Hub.setSetting("passthrough", v ? "1" : "0") }
                            }
                        }

                                                Item {
                            width: parent.width
                            height: Math.max(64, au3Col.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 76)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "moon"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: au3Col
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "深夜影院模式（单级压缩限幅，不篡改对白增益）"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                    Text { text: "小音量观影平滑压低爆炸峰值，与对白清晰度滑块单级融合避免双峰削波"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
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
                            width: parent.width
                            height: Math.max(64, auLnCol.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 76)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "volume"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: auLnCol
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "EBU R128 智能响度均衡 (loudnorm -16 LUFS)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                    Text { text: "统一不同片源与 IPTV 频道响度差异，避免切集忽大忽小"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: PipeWire.loudnormEnabled
                                onToggled: function(v) { PipeWire.loudnormEnabled = v; Hub.setSetting("loudnorm", v ? "1" : "0") }
                            }
                        }

                                                Item {
                            width: parent.width
                            height: Math.max(64, auSoxrCol.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 76)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: Theme.radiusCapsule
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "music"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: auSoxrCol
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "SoXR 28-bit 高精度重采样"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                    Text { text: "使用 libsoxr 极高线性精度进行 44.1 / 48 / 96 / 192 kHz 采样率转换"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: PipeWire.soxrEnabled
                                onToggled: function(v) { PipeWire.soxrEnabled = v; Hub.setSetting("soxr", v ? "1" : "0") }
                            }
                        }

                        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                        // CamillaDSP Managed Sidecar + Active Crossover + Noise-Shaping Dither
                        Item {
                            width: parent.width
                            height: Math.max(64, auCamillaCol.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 76)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: 17
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "cpu"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: auCamillaCol
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text {
                                        text: "CamillaDSP 托管音频引擎" + (PipeWire.camillaDspVersion && PipeWire.camillaDspVersion.length > 0 ? (" (" + PipeWire.camillaDspVersion + ")") : "")
                                        color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap
                                    }
                                    Text {
                                        text: PipeWire.camillaDspAvailable
                                              ? (PipeWire.camillaDspActive
                                                 ? ("已激活 · 组延迟约 " + Math.round(PipeWire.camillaDspLatencyMs) + " ms（位完美 / 直通模式下自动旁路）")
                                                 : "已检测到 CamillaDSP；启用后由外部托管进程处理主动分频与噪声整形抖动")
                                              : "未检测到 camilladsp 可执行文件；当前保持内置 lavfi DSP 回退"
                                        color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap
                                    }
                                }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                enabled: PipeWire.camillaDspAvailable || PipeWire.camillaDspEnabled
                                opacity: enabled ? 1.0 : 0.45
                                checked: PipeWire.camillaDspEnabled
                                onToggled: function(v) {
                                    PipeWire.camillaDspEnabled = v
                                    Hub.setSetting("camillaDspEnabled", v ? "1" : "0")
                                }
                            }
                        }

                        Item {
                            width: parent.width
                            height: Math.max(64, auXoverCol.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 76)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: 17
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "sliders"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: auXoverCol
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "CamillaDSP 主动分频 (Active Crossover)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                    Text { text: "将立体声拆分至 2-way 低/高音多通道输出（需配合多声道 DAC 路由）"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: PipeWire.camillaCrossoverEnabled
                                onToggled: function(v) {
                                    PipeWire.camillaCrossoverEnabled = v
                                    Hub.setSetting("camillaCrossoverEnabled", v ? "1" : "0")
                                }
                            }
                        }

                        Column {
                            visible: PipeWire.camillaCrossoverEnabled
                            width: parent.width
                            spacing: 10
                            Row {
                                width: parent.width
                                spacing: 12
                                Text { text: "分频拓扑"; color: Theme.ink2; font.pixelSize: 12; width: 72; anchors.verticalCenter: parent.verticalCenter }
                                SegmentedControl {
                                    width: Math.min(260, Math.max(160, parent.width - 84))
                                    onDarkSurface: false
                                    currentValue: PipeWire.camillaCrossoverFamily
                                    options: [
                                        { value: "linkwitz-riley", label: "Linkwitz-Riley" },
                                        { value: "butterworth", label: "Butterworth" }
                                    ]
                                    onSelected: function(v) {
                                        PipeWire.camillaCrossoverFamily = String(v)
                                        Hub.setSetting("camillaCrossoverFamily", String(v))
                                    }
                                }
                            }
                            Row {
                                width: parent.width
                                spacing: 12
                                Text { text: "滤波器阶数"; color: Theme.ink2; font.pixelSize: 12; width: 72; anchors.verticalCenter: parent.verticalCenter }
                                SegmentedControl {
                                    width: Math.min(260, Math.max(160, parent.width - 84))
                                    onDarkSurface: false
                                    currentValue: PipeWire.camillaCrossoverOrder
                                    options: [
                                        { value: 2, label: "2阶" },
                                        { value: 4, label: "4阶" },
                                        { value: 6, label: "6阶" },
                                        { value: 8, label: "8阶" }
                                    ]
                                    onSelected: function(v) {
                                        var orderVal = Number(v)
                                        PipeWire.camillaCrossoverOrder = orderVal
                                        Hub.setSetting("camillaCrossoverOrder", String(orderVal))
                                    }
                                }
                            }
                            Row {
                                width: parent.width
                                spacing: 12
                                Text { text: "分频点"; color: Theme.ink2; font.pixelSize: 12; width: 72; anchors.verticalCenter: parent.verticalCenter }
                                SegmentedControl {
                                    width: Math.min(280, Math.max(180, parent.width - 84))
                                    onDarkSurface: false
                                    currentValue: Math.round(PipeWire.camillaCrossoverFreqHz)
                                    options: [
                                        { value: 60, label: "60 Hz" },
                                        { value: 80, label: "80 Hz" },
                                        { value: 100, label: "100 Hz" },
                                        { value: 120, label: "120 Hz" }
                                    ]
                                    onSelected: function(v) {
                                        var freqVal = Number(v)
                                        PipeWire.camillaCrossoverFreqHz = freqVal
                                        Hub.setSetting("camillaCrossoverFreqHz", String(freqVal))
                                    }
                                }
                            }
                        }

                        Item {
                            width: parent.width
                            height: Math.max(64, auDitherCol.implicitHeight + 24)
                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(120, parent.width - 76)
                                spacing: 12
                                Rectangle {
                                    width: 34; height: 34; radius: 17
                                    color: Theme.bgSunken
                                    border.width: 1; border.color: Theme.cardRim
                                    anchors.verticalCenter: parent.verticalCenter
                                    VectorIcon { anchors.centerIn: parent; name: "sparkles"; size: 16; color: Theme.ink2 }
                                }
                                Column {
                                    id: auDitherCol
                                    width: parent.width - 46
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Text { text: "CamillaDSP 噪声整形抖动 (Noise-Shaping Dither)"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.Medium; width: parent.width; wrapMode: Text.Wrap }
                                    Text { text: "在输出量化前施加心理声学噪声整形抖动，降低 16/24-bit 截断失真"; color: Theme.ink3; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap }
                                }
                            }
                            ToggleSwitch {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                checked: PipeWire.camillaDitherEnabled
                                onToggled: function(v) {
                                    PipeWire.camillaDitherEnabled = v
                                    Hub.setSetting("camillaDitherEnabled", v ? "1" : "0")
                                }
                            }
                        }

                        Column {
                            visible: PipeWire.camillaDitherEnabled
                            width: parent.width
                            spacing: 10
                            Row {
                                width: parent.width
                                spacing: 12
                                Text { text: "整形算法"; color: Theme.ink2; font.pixelSize: 12; width: 72; anchors.verticalCenter: parent.verticalCenter }
                                SegmentedControl {
                                    width: Math.min(340, Math.max(200, parent.width - 84))
                                    onDarkSurface: false
                                    currentValue: PipeWire.camillaDitherType
                                    options: [
                                        { value: "lipshitz", label: "Lipshitz" },
                                        { value: "shibata", label: "Shibata" },
                                        { value: "highpass", label: "Highpass" },
                                        { value: "flat", label: "Flat" }
                                    ]
                                    onSelected: function(v) {
                                        PipeWire.camillaDitherType = String(v)
                                        Hub.setSetting("camillaDitherType", String(v))
                                    }
                                }
                            }
                            Row {
                                width: parent.width
                                spacing: 12
                                Text { text: "目标位深"; color: Theme.ink2; font.pixelSize: 12; width: 72; anchors.verticalCenter: parent.verticalCenter }
                                SegmentedControl {
                                    width: Math.min(200, Math.max(140, parent.width - 84))
                                    onDarkSurface: false
                                    currentValue: PipeWire.camillaDitherBits
                                    options: [
                                        { value: 16, label: "16-bit" },
                                        { value: 24, label: "24-bit" }
                                    ]
                                    onSelected: function(v) {
                                        var bitsVal = Number(v)
                                        PipeWire.camillaDitherBits = bitsVal
                                        Hub.setSetting("camillaDitherBits", String(bitsVal))
                                    }
                                }
                            }
                        }
                    }
                }

                // ========== 硬件与显存 (Responsive Wrapping + On-Demand Vulkan Init) ==========
                BentoTile {
                    visible: settingsView.showHardware
                    width: parent.width; height: hwCol.implicitHeight + 32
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
                        Item {
                            width: parent.width; height: 26
                            Text {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                text: "显存占用"; color: Theme.ink2; font.pixelSize: 12
                            }
                            Rectangle {
                                visible: Vulkan.vramTotalMB > 0
                                anchors.left: parent.left; anchors.leftMargin: 62
                                anchors.right: vramRightRow.left; anchors.rightMargin: 12
                                anchors.verticalCenter: parent.verticalCenter
                                height: 6; radius: 3; color: Theme.bgSunken
                                border.width: 1; border.color: Theme.cardRim
                                Rectangle {
                                    id: vramBarFill
                                    width: parent.width
                                    height: parent.height; radius: 3
                                    visible: Vulkan.vramUsedMB > 0
                                    color: (Vulkan.vramTotalMB > 0 && Vulkan.vramUsedMB / Vulkan.vramTotalMB > 0.85) ? Theme.badgeWarn : Theme.uiAccent
                                    readonly property real fillRatio: Math.max(0.01, Math.min(1.0, Vulkan.vramTotalMB > 0 ? (Vulkan.vramUsedMB / Vulkan.vramTotalMB) : 0.01))
                                    transform: Scale {
                                        origin.x: 0
                                        xScale: vramBarFill.fillRatio
                                        Behavior on xScale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeOut } }
                                    }
                                }
                            }
                            Row {
                                id: vramRightRow
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                spacing: 8
                                Text {
                                    text: Vulkan.vramTotalMB > 0
                                          ? (Math.round(Vulkan.vramUsedMB) + " / " + Math.round(Vulkan.vramTotalMB) + " MB · 可用 " + Math.round(Vulkan.vramAvailableMB) + " MB")
                                          : "未检测到独立显存 / 共享内存"
                                    color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 11
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                                Rectangle {
                                    visible: Vulkan.budgetTier && Vulkan.budgetTier.length > 0
                                    height: 22; radius: 11; width: tierLbl.implicitWidth + 14
                                    color: Theme.uiAccentSoft
                                    anchors.verticalCenter: parent.verticalCenter
                                    Text { id: tierLbl; anchors.centerIn: parent; text: Vulkan.budgetTier || ""; color: Theme.uiAccent; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.DemiBold }
                                }
                            }
                        }
                        Text {
                            text: "硬解分流: " + (Vulkan.supportsVulkanVideo
                                ? ("Direct HDR 下 HEVC/AV1" + (Vulkan.supportsVkVp9 ? "/VP9" : "")
                                   + " 走 Vulkan Video，H.264 走 " + (Vulkan.isNvidiaPrimary ? "NVDEC" : "VA-API"))
                                : (Vulkan.isNvidiaPrimary ? "NVDEC / CUDA" : "VA-API"))
                                + (Vulkan.vaapiDriverHint && Vulkan.vaapiDriverHint.length > 0 ? (" · " + Vulkan.vaapiDriverHint) : "")
                            color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 12; width: parent.width; wrapMode: Text.Wrap
                        }
                        Text { text: "计算与补帧特性"; color: Theme.ink3; font.pixelSize: 11; width: parent.width }
                        Flow {
                            width: parent.width; spacing: 8
                            Repeater {
                                model: [
                                    { label: "DP4a", ok: Vulkan.dp4aSupported },
                                    { label: "Optical Flow", ok: Vulkan.supportsNvOpticalFlow },
                                    { label: "PresentTiming", ok: Vulkan.supportsPresentTiming },
                                    { label: "RIFE", ok: Player.rifeAvailable },
                                    { label: "MVTools", ok: Player.mvtoolsAvailable },
                                    { label: "NVOF", ok: Player.nvofAvailable }
                                ]
                                Rectangle {
                                    id: featPill
                                    required property var modelData
                                    height: 26; radius: 13
                                    width: featPillRow.implicitWidth + 18
                                    color: featPill.modelData.ok ? Theme.uiAccentSoft : Theme.bgSunken
                                    border.width: 1
                                    border.color: featPill.modelData.ok
                                                  ? Qt.rgba(Theme.uiAccent.r, Theme.uiAccent.g, Theme.uiAccent.b, 0.28)
                                                  : Theme.cardRim
                                    Row {
                                        id: featPillRow
                                        anchors.centerIn: parent; spacing: 6
                                        Rectangle {
                                            width: 6; height: 6; radius: 3
                                            color: featPill.modelData.ok ? Theme.emeraldDot : (Theme.darkMode ? "#5f6672" : "#9aa1ac")
                                            anchors.verticalCenter: parent.verticalCenter
                                        }
                                        Text {
                                            text: featPill.modelData.label
                                            color: featPill.modelData.ok ? Theme.ink1 : Theme.ink3
                                            font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.Medium
                                            anchors.verticalCenter: parent.verticalCenter
                                        }
                                    }
                                }
                            }
                        }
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
                BentoTile {
                    visible: settingsView.showHardware
                    width: parent.width; height: maintCol.implicitHeight + 32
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
                BentoTile {
                    visible: settingsView.showAi
                    width: parent.width; height: aiCol.implicitHeight + 32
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
                BentoTile {
                    visible: settingsView.showAbout
                    width: parent.width; height: abCol.implicitHeight + 32
                    Column {
                        id: abCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 16; spacing: 12
                        Row {
                            width: parent.width; spacing: 16
                            Rectangle {
                                width: 76; height: 76; radius: 20
                                color: Theme.uiAccentSoft
                                border.width: 1; border.color: Qt.rgba(Theme.uiAccent.r, Theme.uiAccent.g, Theme.uiAccent.b, 0.25)
                                anchors.verticalCenter: parent.verticalCenter
                                VectorIcon { anchors.centerIn: parent; name: "aperture"; size: 56; color: Theme.uiAccent }
                            }
                            Column {
                                anchors.verticalCenter: parent.verticalCenter
                                width: parent.width - 92
                                spacing: 4
                                Text { text: "LumaCinema v" + (Qt.application.version || "0.7.0"); color: Theme.ink1; font.pixelSize: 20; font.weight: Font.Bold; width: parent.width }
                                Text { text: "面向 Linux 的 HDR 影院播放器与本地媒体库"; color: Theme.ink2; font.pixelSize: 13; width: parent.width }
                            }
                        }
                        Flow {
                            width: parent.width; spacing: 8
                            Repeater {
                                model: ["C++23 / Qt 6 Quick", "libmpv (gpu-next)", "PipeWire", "Rust Tokio · SQLite FTS5"]
                                Rectangle {
                                    required property string modelData
                                    height: 26; radius: 13
                                    width: techLbl.implicitWidth + 20
                                    color: Theme.bgSunken; border.width: 1; border.color: Theme.cardRim
                                    Text { id: techLbl; anchors.centerIn: parent; text: parent.modelData; color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.Medium }
                                }
                            }
                        }
                        Text { text: "基于 C++23 / Qt 6 Quick、libmpv (gpu-next / libplacebo)、PipeWire (ITU-R BS.1770-4) 与 Rust Tokio (SQLite WAL / FTS5 / MCP 2025-11-25) 构建。"; color: Theme.ink3; font.pixelSize: 12; wrapMode: Text.Wrap; width: parent.width; lineHeight: 1.5 }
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
