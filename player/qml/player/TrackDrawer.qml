pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Tabbed Subtitle / Dual-Sub / Audio / Picture / Chapters Drawer
// Tactile pill steppers, honest SDR/ASS hints, and keyboard-accessible style pickers.
GlassIsland {
    id: drawer
    width: 368
    height: Math.min(548, Math.min(parent ? Math.max(240, parent.height - 178) : 548, trackCol.implicitHeight + 36))
    radius: 16

    property string activeTab: "subtitle" // "subtitle" | "audio"
    signal tabSelected(string tab)
    signal loadExternalSubtitleRequested()

    function formatTrackLabel(m, fallback) {
        if (!m) return fallback
        var parts = []
        if (m.title && String(m.title).trim().length > 0) parts.push(String(m.title).trim())
        if (m.lang && String(m.lang).trim().length > 0) {
            let langStr = String(m.lang).trim().toUpperCase()
            if (parts.length === 0 || parts[0].toUpperCase().indexOf(langStr) < 0) parts.push(langStr)
        }
        if (m.codec && String(m.codec).trim().length > 0) parts.push(String(m.codec).trim().toUpperCase())
        if (m["demux-channel-count"] && Number(m["demux-channel-count"]) > 0) {
            let ch = Number(m["demux-channel-count"])
            parts.push(ch === 2 ? "2.0" : (ch === 6 ? "5.1" : (ch === 8 ? "7.1" : (ch + "ch"))))
        }
        if (m.forced) parts.push("强制")
        else if (m["default"]) parts.push("默认")
        if (m.external) parts.push("外挂")
        return "#" + m.id + "  " + (parts.length > 0 ? parts.join(" · ") : fallback)
    }

    // Reusable tactile stepper row (crisp outlined pill buttons + tabular mono readout)
    component StepperRow: Item {
        id: sr
        property string label: ""
        property string valueText: ""
        property string minusLabel: "-"
        property string plusLabel: "+"
        property string resetLabel: "默认"
        property bool showReset: true
        signal minusClicked()
        signal plusClicked()
        signal resetClicked()
        width: parent.width
        height: 32

        Text {
            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
            text: sr.label
            color: "#cfd5e0"; font.pixelSize: 12
        }

        Row {
            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
            spacing: 4

            Rectangle {
                height: 26; width: stepGrp.implicitWidth + 4; radius: 8
                color: "#16ffffff"; border.width: 1; border.color: "#22ffffff"
                Row {
                    id: stepGrp
                    anchors.centerIn: parent; spacing: 2
                    IconButton { label: sr.minusLabel; compact: true; buttonHeight: 22; onDarkSurface: true; onClicked: sr.minusClicked() }
                    Text {
                        text: sr.valueText
                        color: "#ffffff"; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.Medium
                        width: Math.max(58, implicitWidth); horizontalAlignment: Text.AlignHCenter
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    IconButton { label: sr.plusLabel; compact: true; buttonHeight: 22; onDarkSurface: true; onClicked: sr.plusClicked() }
                }
            }

            IconButton {
                visible: sr.showReset
                label: sr.resetLabel; compact: true; buttonHeight: 26; onDarkSurface: true; outlined: true
                onClicked: sr.resetClicked()
            }
        }
    }

    Flickable {
        id: trackFlick
        anchors.fill: parent
        anchors.leftMargin: 16
        anchors.rightMargin: 20
        anchors.topMargin: 16
        anchors.bottomMargin: 16
        contentWidth: width
        contentHeight: trackCol.implicitHeight + 8
        boundsBehavior: Flickable.StopAtBounds
        clip: true

        Column {
            id: trackCol
            width: parent.width
            spacing: 12

            SegmentedControl {
                width: parent.width; onDarkSurface: true
                currentValue: drawer.activeTab
                options: [
                    { value: "subtitle", label: "字幕与样式" },
                    { value: "audio",    label: "音轨 · 画面 · 章节" }
                ]
                onSelected: function(v) { drawer.tabSelected(v); trackFlick.contentY = 0 }
            }

            // =================================================================
            // TAB 1: SUBTITLES (Primary, Secondary Dual Sub, Tactile Steppers)
            // =================================================================
            Column {
                visible: drawer.activeTab === "subtitle"
                width: parent.width
                spacing: 8

                Item {
                    width: parent.width; height: 28
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "字幕轨道"; color: "#ffffff"; font.pixelSize: 13; font.weight: Font.DemiBold }
                    Row {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                        IconButton {
                            label: Player.mediaInfo.isHdr
                                   ? (Player.hdrSubtitleDim ? "HDR防刺眼:开" : "HDR防刺眼:关")
                                   : (Player.hdrSubtitleDim ? "防刺眼:已预约" : "防刺眼:关")
                            compact: true; buttonHeight: 26; onDarkSurface: true; outlined: true
                            active: Player.hdrSubtitleDim
                            tooltip: Player.mediaInfo.isHdr ? "降低 HDR 下纯白字幕亮度以保护眼睛" : "当前为 SDR 片源，已保存偏好，播放 HDR 时自动生效"
                            onClicked: { Player.setHdrSubtitleDim(!Player.hdrSubtitleDim); Hub.setSetting("hdrSubtitleDim", Player.hdrSubtitleDim ? "1" : "0") }
                        }
                        IconButton {
                            iconName: "folder-open"; label: "外挂"; compact: true; buttonHeight: 26; onDarkSurface: true; outlined: true
                            onClicked: drawer.loadExternalSubtitleRequested()
                        }
                    }
                }

                Column {
                    width: parent.width; spacing: 4
                    IconButton {
                        width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true; outlined: true
                        active: Player.activeSubtitleTrack <= 0
                        label: "关闭字幕"
                        onClicked: Player.selectSubtitleTrack(0)
                    }
                    Repeater {
                        model: Player.subtitleTracks
                        IconButton {
                            required property var modelData
                            width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true; outlined: true
                            active: Player.activeSubtitleTrack === modelData.id
                            label: drawer.formatTrackLabel(modelData, "字幕")
                            onClicked: Player.selectSubtitleTrack(modelData.id)
                        }
                    }

                    // Helpful empty-state cue when file has no embedded subtitles (e.g. raw BDRip!)
                    Rectangle {
                        visible: Player.subtitleTracks.length === 0
                        width: parent.width; height: 34; radius: 8
                        color: "#14ffffff"; border.width: 1; border.color: "#1affffff"
                        Text {
                            anchors.centerIn: parent
                            text: "当前无内嵌字幕 · 点击「外挂」或将 .ass / .srt 拖入窗口"
                            color: "#9aa2b1"; font.pixelSize: 11
                        }
                    }
                }

                // Dual Secondary Subtitle (when >= 2 tracks exist)
                Column {
                    visible: Player.subtitleTracks.length >= 2
                    width: parent.width; spacing: 4
                    Rectangle { width: parent.width; height: 1; color: "#20ffffff" }
                    Text { text: "第二字幕（双语叠加）"; color: "#cfd5e0"; font.pixelSize: 11; font.weight: Font.Medium }
                    IconButton {
                        width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true; outlined: true
                        active: Player.secondarySubtitleTrack <= 0
                        label: "关闭第二字幕"
                        onClicked: Player.selectSecondarySubtitleTrack(0)
                    }
                    Repeater {
                        model: Player.subtitleTracks
                        IconButton {
                            required property var modelData
                            visible: modelData.id !== Player.activeSubtitleTrack
                            width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true; outlined: true
                            active: Player.secondarySubtitleTrack === modelData.id
                            label: drawer.formatTrackLabel(modelData, "字幕")
                            onClicked: Player.selectSecondarySubtitleTrack(modelData.id)
                        }
                    }
                }

                Rectangle { width: parent.width; height: 1; color: "#20ffffff" }

                StepperRow {
                    label: "字幕延迟"
                    minusLabel: "-0.2s"; plusLabel: "+0.2s"; resetLabel: "归零"
                    valueText: Player.subDelay.toFixed(1) + "s"
                    onMinusClicked: Player.adjustSubDelay(-0.2)
                    onPlusClicked: Player.adjustSubDelay(0.2)
                    onResetClicked: Player.setSubDelay(0.0)
                }

                StepperRow {
                    label: "字幕字号"
                    minusLabel: "A-"; plusLabel: "A+"; resetLabel: "默认"
                    valueText: Math.round(Player.subScale * 100) + "%"
                    onMinusClicked: { Player.setSubScale(Player.subScale - 0.1); Hub.setSetting("subScale", Player.subScale.toFixed(2)) }
                    onPlusClicked: { Player.setSubScale(Player.subScale + 0.1); Hub.setSetting("subScale", Player.subScale.toFixed(2)) }
                    onResetClicked: { Player.setSubScale(1.0); Hub.setSetting("subScale", "1.00") }
                }

                StepperRow {
                    label: "垂直位置"
                    minusLabel: "上移"; plusLabel: "下移"; resetLabel: "默认"
                    valueText: Player.subPos + "%"
                    onMinusClicked: { Player.setSubPos(Player.subPos - 4); Hub.setSetting("subPos", String(Player.subPos)) }
                    onPlusClicked: { Player.setSubPos(Player.subPos + 4); Hub.setSetting("subPos", String(Player.subPos)) }
                    onResetClicked: { Player.setSubPos(96); Hub.setSetting("subPos", "96") }
                }

                Rectangle { width: parent.width; height: 1; color: "#20ffffff" }

                // Subtitle Style & ASS Preserve
                Item {
                    width: parent.width; height: 26
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "保留 ASS 特效原样"; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.Medium }
                    ToggleSwitch {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true
                        checked: Player.subAssPreserve
                        onToggled: function(v) { Player.setSubAssPreserve(v); Hub.setSetting("subAssPreserve", v ? "1" : "0") }
                    }
                }

                Text {
                    visible: Player.subAssPreserve
                    text: "开启时保留 ASS 彩色特效，以下样式仅对 SRT / 纯文本字幕生效"
                    color: "#8e96a6"; font.pixelSize: 10; width: parent.width; wrapMode: Text.Wrap
                }

                Column {
                    width: parent.width; spacing: 8
                    opacity: Player.subAssPreserve ? 0.72 : 1.0

                    Item {
                        width: parent.width; height: 28
                        Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "字幕字体"; color: "#cfd5e0"; font.pixelSize: 12 }
                        Row {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 4
                            Repeater {
                                model: [
                                    { id: "Noto Sans CJK SC",  label: "思源黑" },
                                    { id: "Noto Serif CJK SC", label: "思源宋" },
                                    { id: "sans-serif",        label: "系统" }
                                ]
                                Rectangle {
                                    id: sfBtn
                                    required property var modelData
                                    readonly property bool sel: Player.subFont === modelData.id
                                    height: 28; width: sfLbl.implicitWidth + 16; radius: 8
                                    color: sel ? "#f5f4f0" : (sfMa.containsMouse ? "#24ffffff" : "#14ffffff")
                                    border.width: activeFocus ? 1.5 : 0
                                    border.color: "#93c5fd"
                                    activeFocusOnTab: true
                                    Accessible.role: Accessible.RadioButton
                                    Accessible.name: "字幕字体：" + modelData.label
                                    Accessible.checked: sel
                                    function activate() {
                                        Player.setSubFont(modelData.id)
                                        Hub.setSetting("subFont", modelData.id)
                                    }
                                    Keys.onReturnPressed: activate()
                                    Keys.onEnterPressed: activate()
                                    Keys.onSpacePressed: activate()
                                    Text {
                                        id: sfLbl; anchors.centerIn: parent
                                        text: sfBtn.modelData.label
                                        color: sfBtn.sel ? "#090a0c" : "#cfd5e0"
                                        font.pixelSize: 11; font.weight: sfBtn.sel ? Font.DemiBold : Font.Normal
                                    }
                                    MouseArea {
                                        id: sfMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                        onClicked: sfBtn.activate()
                                    }
                                }
                            }
                        }
                    }

                    Item {
                        width: parent.width; height: 28
                        Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "文字颜色"; color: "#cfd5e0"; font.pixelSize: 12 }
                        Row {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                            Repeater {
                                model: [
                                    { hex: "#FFFFFF", name: "纯白" },
                                    { hex: "#FDE047", name: "暖金" },
                                    { hex: "#93C5FD", name: "浅蓝" },
                                    { hex: "#D4D8E0", name: "柔灰" }
                                ]
                                Rectangle {
                                    id: scBtn
                                    required property var modelData
                                    readonly property bool sel: Player.subColor.toUpperCase() === modelData.hex
                                    width: 24; height: 24; radius: 12; color: modelData.hex
                                    border.width: activeFocus ? 2.5 : (sel ? 2.5 : 1)
                                    border.color: activeFocus ? "#93c5fd" : (sel ? "#3b82f6" : "#66ffffff")
                                    activeFocusOnTab: true
                                    Accessible.role: Accessible.RadioButton
                                    Accessible.name: "字幕颜色：" + modelData.name
                                    Accessible.checked: sel
                                    function activate() {
                                        Player.setSubColor(modelData.hex)
                                        Hub.setSetting("subColor", modelData.hex)
                                    }
                                    Keys.onReturnPressed: activate()
                                    Keys.onEnterPressed: activate()
                                    Keys.onSpacePressed: activate()
                                    scale: (scMa.pressed && !Theme.reducedMotion) ? 0.92 : 1.0
                                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress } }
                                    VectorIcon { visible: scBtn.sel; anchors.centerIn: parent; name: "check"; size: 11; color: "#0c0d10" }
                                    MouseArea {
                                        id: scMa; anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                        onClicked: scBtn.activate()
                                    }
                                }
                            }
                        }
                    }

                    StepperRow {
                        label: "描边粗细"
                        minusLabel: "-"; plusLabel: "+"; showReset: false
                        valueText: Player.subBorderSize.toFixed(1) + "px"
                        onMinusClicked: { Player.setSubBorderSize(Player.subBorderSize - 0.4); Hub.setSetting("subBorderSize", Player.subBorderSize.toFixed(1)) }
                        onPlusClicked: { Player.setSubBorderSize(Player.subBorderSize + 0.4); Hub.setSetting("subBorderSize", Player.subBorderSize.toFixed(1)) }
                    }

                    Item {
                        width: parent.width; height: 32
                        Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "背景框透明度"; color: "#cfd5e0"; font.pixelSize: 12 }
                        SegmentedControl {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                            width: 174; onDarkSurface: true
                            currentValue: Player.subBgOpacity < 0.1 ? 0.0 : (Player.subBgOpacity < 0.5 ? 0.35 : 0.65)
                            options: [{ value: 0.0, label: "无" }, { value: 0.35, label: "半透" }, { value: 0.65, label: "深底" }]
                            onSelected: function(v) { Player.setSubBgOpacity(v); Hub.setSetting("subBgOpacity", v.toFixed(2)) }
                        }
                    }

                    Item {
                        visible: Player.subtitleTracks.length >= 2
                        width: parent.width; height: 32
                        Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "第二字幕位置"; color: "#cfd5e0"; font.pixelSize: 12 }
                        SegmentedControl {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                            width: 174; onDarkSurface: true
                            currentValue: Player.secondarySubPos
                            options: [{ value: "top", label: "画面顶部" }, { value: "above", label: "主字幕上方" }]
                            onSelected: function(v) { Player.setSecondarySubPos(v); Hub.setSetting("secondarySubPos", v) }
                        }
                    }

                    // Subtitle character encoding selector (prevents GBK / Big5 / Shift-JIS mojibake!)
                    Column {
                        width: parent.width; spacing: 5
                        Text { text: "外挂字幕字符编码"; color: "#cfd5e0"; font.pixelSize: 11 }
                        SegmentedControl {
                            width: parent.width; onDarkSurface: true
                            currentValue: Player.subCodepage
                            options: [
                                { value: "auto",      label: "自动" },
                                { value: "utf-8",     label: "UTF-8" },
                                { value: "gb18030",   label: "GB18030" },
                                { value: "big5",      label: "Big5" },
                                { value: "shift-jis", label: "Shift-JIS" }
                            ]
                            onSelected: function(v) { Player.setSubCodepage(v); Hub.setSetting("subCodepage", v) }
                        }
                    }
                }
            }

            // =================================================================
            // TAB 2: AUDIO TRACKS, AUDIO DELAY, PICTURE GEOMETRY, CHAPTERS
            // =================================================================
            Column {
                visible: drawer.activeTab === "audio"
                width: parent.width
                spacing: 12

                Text { text: "音轨选择"; color: "#ffffff"; font.pixelSize: 13; font.weight: Font.DemiBold }
                Column {
                    width: parent.width; spacing: 4
                    IconButton {
                        width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true; outlined: true
                        active: Player.activeAudioTrack <= 0
                        label: "静音 / 关闭音轨"
                        onClicked: Player.selectAudioTrack(0)
                    }
                    Repeater {
                        model: Player.audioTracks
                        IconButton {
                            required property var modelData
                            width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true; outlined: true
                            active: Player.activeAudioTrack === modelData.id
                            label: drawer.formatTrackLabel(modelData, "音轨")
                            onClicked: Player.selectAudioTrack(modelData.id)
                        }
                    }
                }

                StepperRow {
                    label: "音频延迟"
                    minusLabel: "-50ms"; plusLabel: "+50ms"; resetLabel: "归零"
                    valueText: Math.round(Player.audioDelay * 1000) + "ms"
                    onMinusClicked: Player.adjustAudioDelay(-0.05)
                    onPlusClicked: Player.adjustAudioDelay(0.05)
                    onResetClicked: Player.setAudioDelay(0.0)
                }

                Item {
                    width: parent.width; height: 32
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "ReplayGain 均衡"; color: "#cfd5e0"; font.pixelSize: 12 }
                    SegmentedControl {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                        width: 164; onDarkSurface: true
                        currentValue: Player.replayGainMode
                        options: [
                            { value: "no",    label: "关" },
                            { value: "track", label: "单曲" },
                            { value: "album", label: "专辑" }
                        ]
                        onSelected: function(v) { Player.setReplayGainMode(v); Hub.setSetting("replayGainMode", v) }
                    }
                }

                Rectangle { width: parent.width; height: 1; color: "#20ffffff" }

                Text { text: "画面比例 · 缩放 · 去交错 · 逐帧"; color: "#ffffff"; font.pixelSize: 13; font.weight: Font.DemiBold }
                Item {
                    width: parent.width; height: 28
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "实时去交错 (Deinterlace)"; color: "#cfd5e0"; font.pixelSize: 12 }
                    ToggleSwitch {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true
                        checked: Player.deinterlace
                        onToggled: function(v) { Player.setDeinterlace(v) }
                    }
                }
                Row {
                    width: parent.width; spacing: 8
                    IconButton {
                        width: (parent.width - 8) / 2; fullWidth: true; compact: true; onDarkSurface: true; outlined: true
                        label: "‹ 上一帧 (,)"
                        onClicked: Player.frameStepBackward()
                    }
                    IconButton {
                        width: (parent.width - 8) / 2; fullWidth: true; compact: true; onDarkSurface: true; outlined: true
                        label: "下一帧 (.) ›"
                        onClicked: Player.frameStepForward()
                    }
                }
                SegmentedControl {
                    width: parent.width; onDarkSurface: true
                    currentValue: Player.aspectMode
                    options: [
                        { value: "auto",    label: "适应" },
                        { value: "fill",    label: "填满" },
                        { value: "stretch", label: "拉伸" },
                        { value: "1:1",     label: "1:1" },
                        { value: "16:9",    label: "16:9" },
                        { value: "2.39:1",  label: "2.39" }
                    ]
                    onSelected: function(v) { Player.setAspectMode(v) }
                }

                Row {
                    width: parent.width; spacing: 6
                    IconButton { iconName: "rotate"; label: "旋转 " + Player.videoRotate + "°"; compact: true; onDarkSurface: true; outlined: true; onClicked: Player.setVideoRotate(Player.videoRotate + 90) }
                    IconButton { label: "缩小"; compact: true; onDarkSurface: true; outlined: true; onClicked: Player.setVideoZoom(Player.videoZoom - 0.1) }
                    IconButton { label: "复位"; compact: true; onDarkSurface: true; outlined: true; onClicked: { Player.setVideoZoom(0.0); Player.setVideoRotate(0); Player.setAspectMode("auto") } }
                    IconButton { label: "放大"; compact: true; onDarkSurface: true; outlined: true; onClicked: Player.setVideoZoom(Player.videoZoom + 0.1) }
                }

                Item {
                    width: parent.width; height: 28
                    Text {
                        anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                        text: Player.hwdecUsingHardware
                              ? ("硬件解码 (" + Player.hwdecDisplayLabel + ")")
                              : "解码方式（软件解码）"
                        color: "#cfd5e0"; font.pixelSize: 12
                    }
                    ToggleSwitch {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true
                        checked: Player.hwdecEnabled
                        onToggled: function(v) { Player.setHwdecEnabled(v); Hub.setSetting("hwdecEnabled", v ? "1" : "0") }
                    }
                }

                Column {
                    visible: Player.chapters.length > 0
                    width: parent.width; spacing: 6
                    Rectangle { width: parent.width; height: 1; color: "#20ffffff" }
                    Text { text: "章节列表 (" + Player.chapters.length + ")"; color: "#ffffff"; font.pixelSize: 13; font.weight: Font.DemiBold }
                    Repeater {
                        model: Player.chapters
                        IconButton {
                            required property int index
                            required property var modelData
                            width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true; outlined: true
                            active: Player.chapterIndex === index
                            label: Theme.formatTime(modelData.time || 0) + "  " + (modelData.title || ("Chapter " + (index + 1)))
                            onClicked: Player.selectChapter(index)
                        }
                    }
                }
            }
        }
    }

    Rectangle {
        visible: trackFlick.contentHeight > trackFlick.height + 2
        anchors.right: parent.right; anchors.rightMargin: 6
        anchors.top: parent.top; anchors.topMargin: 16
        anchors.bottom: parent.bottom; anchors.bottomMargin: 16
        width: 3; radius: 1.5; color: "#1cffffff"
        Rectangle {
            width: parent.width; radius: 1.5; color: "#78ffffff"
            height: Math.max(28, parent.height * (trackFlick.height / Math.max(1, trackFlick.contentHeight)))
            y: Math.max(0, Math.min(parent.height - height,
                (trackFlick.contentY / Math.max(1, trackFlick.contentHeight - trackFlick.height)) * (parent.height - height)))
        }
    }
}
