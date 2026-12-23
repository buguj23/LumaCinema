import QtQuick
import "../components"

// Tabbed Subtitle / Dual-Sub / Audio / Picture / Chapters Drawer
// Uses fullWidth: true on every track/chapter button so long names elide cleanly without overflowing!
GlassIsland {
    id: drawer
    width: 360
    height: Math.min(500, Math.min(parent ? Math.max(220, parent.height - 28) : 500, trackCol.implicitHeight + 36))
    radius: 16
    liveBlur: player.islandGlassEnabled

    property string activeTab: "subtitle" // "subtitle" | "audio"
    signal tabSelected(string tab)
    signal loadExternalSubtitleRequested()

    Flickable {
        id: trackFlick
        anchors.fill: parent
        anchors.leftMargin: 18
        anchors.rightMargin: 22
        anchors.topMargin: 18
        anchors.bottomMargin: 18
        contentWidth: width
        contentHeight: trackCol.implicitHeight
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
                    { value: "subtitle", label: "字幕与双字幕" },
                    { value: "audio",    label: "音轨 · 画面 · 章节" }
                ]
                onSelected: function(v) { drawer.tabSelected(v) }
            }

            // =================================================================
            // TAB 1: SUBTITLES (Primary, Secondary Dual Sub, Delay, Scale, Pos)
            // =================================================================
            Column {
                visible: drawer.activeTab === "subtitle"
                width: parent.width
                spacing: 10

                Item {
                    width: parent.width; height: 28
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "主字幕轨道"; color: "#ffffff"; font.pixelSize: 14; font.weight: Font.DemiBold }
                    Row {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                        IconButton {
                            label: player.hdrSubtitleDim ? "防刺眼:开" : "防刺眼:关"
                            compact: true; onDarkSurface: true; active: player.hdrSubtitleDim
                            onClicked: { player.setHdrSubtitleDim(!player.hdrSubtitleDim); hub.setSetting("hdrSubtitleDim", player.hdrSubtitleDim ? "1" : "0") }
                        }
                        IconButton {
                            iconName: "folder"; label: "外挂"; compact: true; onDarkSurface: true
                            onClicked: drawer.loadExternalSubtitleRequested()
                        }
                    }
                }

                Column {
                    width: parent.width; spacing: 4
                    IconButton {
                        width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true
                        active: player.activeSubtitleTrack <= 0
                        label: "关闭字幕"
                        onClicked: player.selectSubtitleTrack(0)
                    }
                    Repeater {
                        model: player.subtitleTracks
                        IconButton {
                            required property var modelData
                            width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true
                            active: player.activeSubtitleTrack === modelData.id
                            label: "#" + modelData.id + "  " + (modelData.title || modelData.lang || modelData.codec || "字幕")
                            onClicked: player.selectSubtitleTrack(modelData.id)
                        }
                    }
                }

                // Dual Secondary Subtitle (only shown when >= 2 subtitle tracks exist)
                Column {
                    visible: player.subtitleTracks.length >= 2
                    width: parent.width; spacing: 4
                    Rectangle { width: parent.width; height: 1; color: "#22ffffff" }
                    Text { text: "第二字幕（双语顶部叠加）"; color: "#cfd5e0"; font.pixelSize: 12; font.weight: Font.Medium }
                    IconButton {
                        width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true
                        active: player.secondarySubtitleTrack <= 0
                        label: "关闭第二字幕"
                        onClicked: player.selectSecondarySubtitleTrack(0)
                    }
                    Repeater {
                        model: player.subtitleTracks
                        IconButton {
                            required property var modelData
                            visible: modelData.id !== player.activeSubtitleTrack
                            width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true
                            active: player.secondarySubtitleTrack === modelData.id
                            label: "#" + modelData.id + "  " + (modelData.title || modelData.lang || modelData.codec || "字幕")
                            onClicked: player.selectSecondarySubtitleTrack(modelData.id)
                        }
                    }
                }

                Rectangle { width: parent.width; height: 1; color: "#22ffffff" }

                // Subtitle Delay / Scale / Vertical Position
                Item {
                    width: parent.width; height: 30
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "字幕延迟"; color: "#cfd5e0"; font.pixelSize: 12 }
                    Row {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                        IconButton { label: "-0.2s"; compact: true; onDarkSurface: true; onClicked: player.adjustSubDelay(-0.2) }
                        Text { text: player.subDelay.toFixed(1) + "s"; color: "#ffffff"; font.family: Theme.fontMono; font.pixelSize: 12; width: 44; horizontalAlignment: Text.AlignHCenter; anchors.verticalCenter: parent.verticalCenter }
                        IconButton { label: "+0.2s"; compact: true; onDarkSurface: true; onClicked: player.adjustSubDelay(0.2) }
                        IconButton { label: "归零"; compact: true; onDarkSurface: true; onClicked: player.setSubDelay(0.0) }
                    }
                }

                Item {
                    width: parent.width; height: 30
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "字幕字号"; color: "#cfd5e0"; font.pixelSize: 12 }
                    Row {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                        IconButton { label: "A-"; compact: true; onDarkSurface: true; onClicked: { player.setSubScale(player.subScale - 0.1); hub.setSetting("subScale", player.subScale.toFixed(2)) } }
                        Text { text: Math.round(player.subScale * 100) + "%"; color: "#ffffff"; font.family: Theme.fontMono; font.pixelSize: 12; width: 44; horizontalAlignment: Text.AlignHCenter; anchors.verticalCenter: parent.verticalCenter }
                        IconButton { label: "A+"; compact: true; onDarkSurface: true; onClicked: { player.setSubScale(player.subScale + 0.1); hub.setSetting("subScale", player.subScale.toFixed(2)) } }
                        IconButton { label: "默认"; compact: true; onDarkSurface: true; onClicked: { player.setSubScale(1.0); hub.setSetting("subScale", "1.00") } }
                    }
                }

                Item {
                    width: parent.width; height: 30
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "垂直位置"; color: "#cfd5e0"; font.pixelSize: 12 }
                    Row {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                        IconButton { label: "上移"; compact: true; onDarkSurface: true; onClicked: { player.setSubPos(player.subPos - 4); hub.setSetting("subPos", String(player.subPos)) } }
                        Text { text: player.subPos + "%"; color: "#ffffff"; font.family: Theme.fontMono; font.pixelSize: 12; width: 44; horizontalAlignment: Text.AlignHCenter; anchors.verticalCenter: parent.verticalCenter }
                        IconButton { label: "下移"; compact: true; onDarkSurface: true; onClicked: { player.setSubPos(player.subPos + 4); hub.setSetting("subPos", String(player.subPos)) } }
                        IconButton { label: "默认"; compact: true; onDarkSurface: true; onClicked: { player.setSubPos(96); hub.setSetting("subPos", "96") } }
                    }
                }

                Rectangle { width: parent.width; height: 1; color: "#22ffffff" }

                // Full Subtitle Style Panel (ASS Preserve + Color + Border + Background Box + Dual-Sub Position)
                Text { text: "字幕样式与 ASS 保留"; color: "#ffffff"; font.pixelSize: 13; font.weight: Font.DemiBold }

                Item {
                    width: parent.width; height: 28
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "保留 ASS 彩色特效原样"; color: "#cfd5e0"; font.pixelSize: 12 }
                    ToggleSwitch {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true
                        checked: player.subAssPreserve
                        onToggled: function(v) { player.setSubAssPreserve(v); hub.setSetting("subAssPreserve", v ? "1" : "0") }
                    }
                }

                Item {
                    width: parent.width; height: 28
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "文字颜色"; color: "#cfd5e0"; font.pixelSize: 12 }
                    Row {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                        Repeater {
                            model: ["#FFFFFF", "#FDE047", "#93C5FD", "#D4D8E0"]
                            Rectangle {
                                required property string modelData
                                width: 20; height: 20; radius: 10; color: modelData
                                border.width: player.subColor.toUpperCase() === modelData ? 2.5 : 1
                                border.color: player.subColor.toUpperCase() === modelData ? "#3b82f6" : "#66ffffff"
                                MouseArea {
                                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                    onClicked: { player.setSubColor(modelData); hub.setSetting("subColor", modelData) }
                                }
                            }
                        }
                    }
                }

                Item {
                    width: parent.width; height: 28
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "描边粗细"; color: "#cfd5e0"; font.pixelSize: 12 }
                    Row {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                        IconButton { label: "-"; compact: true; onDarkSurface: true; onClicked: { player.setSubBorderSize(player.subBorderSize - 0.4); hub.setSetting("subBorderSize", player.subBorderSize.toFixed(1)) } }
                        Text { text: player.subBorderSize.toFixed(1) + "px"; color: "#ffffff"; font.family: Theme.fontMono; font.pixelSize: 11; width: 42; horizontalAlignment: Text.AlignHCenter; anchors.verticalCenter: parent.verticalCenter }
                        IconButton { label: "+"; compact: true; onDarkSurface: true; onClicked: { player.setSubBorderSize(player.subBorderSize + 0.4); hub.setSetting("subBorderSize", player.subBorderSize.toFixed(1)) } }
                    }
                }

                Item {
                    width: parent.width; height: 32
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "背景框透明度"; color: "#cfd5e0"; font.pixelSize: 12 }
                    SegmentedControl {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                        width: 170; onDarkSurface: true
                        currentValue: player.subBgOpacity < 0.1 ? 0.0 : (player.subBgOpacity < 0.5 ? 0.35 : 0.65)
                        options: [{ value: 0.0, label: "无" }, { value: 0.35, label: "半透" }, { value: 0.65, label: "深底" }]
                        onSelected: function(v) { player.setSubBgOpacity(v); hub.setSetting("subBgOpacity", v.toFixed(2)) }
                    }
                }

                Item {
                    width: parent.width; height: 32
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "第二字幕位置"; color: "#cfd5e0"; font.pixelSize: 12 }
                    SegmentedControl {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                        width: 170; onDarkSurface: true
                        currentValue: player.secondarySubPos
                        options: [{ value: "top", label: "画面顶部" }, { value: "above", label: "主字幕上方" }]
                        onSelected: function(v) { player.setSecondarySubPos(v); hub.setSetting("secondarySubPos", v) }
                    }
                }
            }

            // =================================================================
            // TAB 2: AUDIO TRACKS, AUDIO DELAY, PICTURE GEOMETRY, CHAPTERS
            // =================================================================
            Column {
                visible: drawer.activeTab === "audio"
                width: parent.width
                spacing: 10

                Text { text: "音轨选择"; color: "#ffffff"; font.pixelSize: 14; font.weight: Font.DemiBold }
                Column {
                    width: parent.width; spacing: 4
                    IconButton {
                        width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true
                        active: player.activeAudioTrack <= 0
                        label: "静音 / 关闭音轨"
                        onClicked: player.selectAudioTrack(0)
                    }
                    Repeater {
                        model: player.audioTracks
                        IconButton {
                            required property var modelData
                            width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true
                            active: player.activeAudioTrack === modelData.id
                            label: "#" + modelData.id + "  " + (modelData.title || modelData.lang || modelData.codec || "音轨")
                            onClicked: player.selectAudioTrack(modelData.id)
                        }
                    }
                }

                Item {
                    width: parent.width; height: 30
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "音频延迟"; color: "#cfd5e0"; font.pixelSize: 12 }
                    Row {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                        IconButton { label: "-50ms"; compact: true; onDarkSurface: true; onClicked: player.adjustAudioDelay(-0.05) }
                        Text { text: Math.round(player.audioDelay * 1000) + "ms"; color: "#ffffff"; font.family: Theme.fontMono; font.pixelSize: 11; width: 48; horizontalAlignment: Text.AlignHCenter; anchors.verticalCenter: parent.verticalCenter }
                        IconButton { label: "+50ms"; compact: true; onDarkSurface: true; onClicked: player.adjustAudioDelay(0.05) }
                        IconButton { label: "归零"; compact: true; onDarkSurface: true; onClicked: player.setAudioDelay(0.0) }
                    }
                }

                Rectangle { width: parent.width; height: 1; color: "#22ffffff" }

                Text { text: "画面比例 · 缩放 · 解码"; color: "#ffffff"; font.pixelSize: 14; font.weight: Font.DemiBold }
                SegmentedControl {
                    width: parent.width; onDarkSurface: true
                    currentValue: player.aspectMode
                    options: [
                        { value: "auto",    label: "适应" },
                        { value: "fill",    label: "填满" },
                        { value: "stretch", label: "拉伸" },
                        { value: "1:1",     label: "1:1" },
                        { value: "16:9",    label: "16:9" },
                        { value: "2.39:1",  label: "2.39" }
                    ]
                    onSelected: function(v) { player.setAspectMode(v) }
                }

                Row {
                    width: parent.width; spacing: 6
                    IconButton { iconName: "rotate"; label: "旋转 (" + player.videoRotate + "°)"; compact: true; onDarkSurface: true; onClicked: player.setVideoRotate(player.videoRotate + 90) }
                    IconButton { label: "缩小"; compact: true; onDarkSurface: true; onClicked: player.setVideoZoom(player.videoZoom - 0.1) }
                    IconButton { label: "复位"; compact: true; onDarkSurface: true; onClicked: { player.setVideoZoom(0.0); player.setVideoRotate(0); player.setAspectMode("auto") } }
                    IconButton { label: "放大"; compact: true; onDarkSurface: true; onClicked: player.setVideoZoom(player.videoZoom + 0.1) }
                }

                Item {
                    width: parent.width; height: 28
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "硬件解码 (" + (player.hwdecActive || "software") + ")"; color: "#cfd5e0"; font.pixelSize: 12 }
                    ToggleSwitch {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; onDarkSurface: true
                        checked: player.hwdecEnabled
                        onToggled: function(v) { player.setHwdecEnabled(v); hub.setSetting("hwdecEnabled", v ? "1" : "0") }
                    }
                }

                // Chapters (when present)
                Column {
                    visible: player.chapters.length > 0
                    width: parent.width; spacing: 6
                    Rectangle { width: parent.width; height: 1; color: "#22ffffff" }
                    Text { text: "章节列表 (" + player.chapters.length + ")"; color: "#ffffff"; font.pixelSize: 14; font.weight: Font.DemiBold }
                    Repeater {
                        model: player.chapters
                        IconButton {
                            required property int index
                            required property var modelData
                            width: trackCol.width; fullWidth: true; compact: true; onDarkSurface: true
                            active: player.chapterIndex === index
                            label: Theme.formatTime(modelData.time || 0) + "  " + (modelData.title || ("Chapter " + (index + 1)))
                            onClicked: player.selectChapter(index)
                        }
                    }
                }
            }
        }
    }

    Rectangle {
        visible: trackFlick.contentHeight > trackFlick.height + 2
        anchors.right: parent.right; anchors.rightMargin: 6
        anchors.top: parent.top; anchors.topMargin: 18
        anchors.bottom: parent.bottom; anchors.bottomMargin: 18
        width: 4; radius: 2; color: "#20ffffff"
        Rectangle {
            width: parent.width; radius: 2; color: "#88ffffff"
            height: Math.max(28, parent.height * (trackFlick.height / Math.max(1, trackFlick.contentHeight)))
            y: Math.max(0, Math.min(parent.height - height,
                (trackFlick.contentY / Math.max(1, trackFlick.contentHeight - trackFlick.height)) * (parent.height - height)))
        }
    }
}
