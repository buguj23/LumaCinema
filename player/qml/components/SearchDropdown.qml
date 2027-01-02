pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Grouped Global Search Dropdown (Movies + IPTV Channels + Quick Commands & Filter Chips)
Item {
    id: drop
    property bool open: false
    property bool instantOpen: false
    property string query: ""
    property var recentQueries: []
    property int selectedIndex: -1

    signal closed()
    signal playMedia(var item)
    signal playChannel(var channel)
    signal jumpDialogue(var hit)
    signal filterPicked(string filterId)
    signal commandTriggered(string cmdId)
    signal queryPicked(string q)

    function runServerSearch(rawQ) {
        var q = String(rawQ || "").trim()
        if (!drop.open || q.length < 1) {
            Hub.clearSearchResults()
            Hub.clearDialogueHits()
            return
        }
        Hub.searchLibraryFts(q, 12)
        var isAscii = /^[\x00-\x7F]+$/.test(q)
        if ((!isAscii && q.length >= 2) || (isAscii && q.length >= 3)) {
            Hub.searchDialogue(q, 10)
        } else {
            Hub.clearDialogueHits()
        }
    }

    readonly property var matchedDialogue: {
        if (!open) return []
        var q = query.trim()
        var isAscii = /^[\x00-\x7F]+$/.test(q)
        var eligible = (!isAscii && q.length >= 2) || (isAscii && q.length >= 3)
        return (eligible && Hub && Hub.dialogueHits) ? Hub.dialogueHits : []
    }

    readonly property var matchedMedia: {
        if (!open) return []
        var q = query.trim()
        var qLow = q.toLowerCase()
        if (q.length > 0 && Hub && Hub.searchResultsQuery === q) {
            return (Hub.searchResults || []).slice(0, 8)
        }
        if (q.length > 0 && Hub && Hub.searchResults && Hub.searchResults.length > 0) {
            return Hub.searchResults.slice(0, 8)
        }
        var _libRev = Hub.libraryRevision
        if (q.length === 0) {
            var head = Hub.libraryModel ? Hub.libraryModel.displayItems(0, 4) : []
            return head.length > 0 ? head : (Hub.allLibraryItems ? Hub.allLibraryItems.slice(0, 4) : [])
        }
        var catalog = (Hub.libraryModel && Hub.libraryModel.count > 0)
                      ? Hub.libraryModel.displayItems(0, 40)
                      : (Hub.allLibraryItems || [])
        var out = []
        for (let i = 0; i < catalog.length && out.length < 6; ++i) {
            let it = catalog[i]
            let title = (it.title || "").toLowerCase()
            let se = (it.seasonEpisode || "").toLowerCase()
            let badges = it.badges ? it.badges.join(" ").toLowerCase() : ""
            if (title.indexOf(qLow) >= 0 || se.indexOf(qLow) >= 0 || badges.indexOf(qLow) >= 0) {
                out.push(it)
            }
        }
        return out
    }

    readonly property var matchedIptv: {
        if (!open) return []
        var q = query.trim().toLowerCase()
        if (q.length === 0) return []
        var out = []
        for (let i = 0; i < Hub.iptvChannels.length && out.length < 4; ++i) {
            let ch = Hub.iptvChannels[i]
            if ((ch.name || "").toLowerCase().indexOf(q) >= 0 || (ch.groupName || "").toLowerCase().indexOf(q) >= 0) {
                out.push(ch)
            }
        }
        return out
    }

    readonly property var matchedCommands: {
        if (!open) return []
        var all = [
            { id: "open_file",   icon: "folder",   label: "打开本地影片 / 音频文件", keys: "打开 文件 视频 open file 播放" },
            { id: "open_url",    icon: "link",     label: "打开网络视频或直播 URL", keys: "网络 链接 url m3u8 rtsp 流" },
            { id: "index_dialogues", icon: "subtitles", label: "索引片库台词字幕 (Dialogue Jump)", keys: "台词 字幕 索引 dialogue subtitle search" },
            { id: "theme_dark",  icon: "moon",     label: "切换为深色主题", keys: "深色 暗色 夜间 dark theme" },
            { id: "theme_light", icon: "sun",      label: "切换为浅色主题", keys: "浅色 亮色 日间 light theme" },
            { id: "route_settings_shortcuts", icon: "keyboard", label: "查看快捷键速查表", keys: "快捷键 shortcut 热键 键盘" },
            { id: "route_settings_hw",        icon: "cpu",      label: "查看 GPU 显存与解码遥测", keys: "显卡 显存 vulkan gpu vram 解码" },
            { id: "route_settings_ai",        icon: "bot",      label: "打开 AI MCP 安全控制台", keys: "ai mcp token 接口 助手" }
        ]
        var q = query.trim().toLowerCase()
        if (q.length === 0) return all.slice(0, 3)
        var out = []
        for (let i = 0; i < all.length; ++i) {
            if (all[i].label.toLowerCase().indexOf(q) >= 0 || all[i].keys.indexOf(q) >= 0) {
                out.push(all[i])
            }
        }
        return out
    }

    readonly property int totalNavigableCount: matchedMedia.length + matchedDialogue.length + matchedIptv.length + matchedCommands.length

    function resetSelection() {
        selectedIndex = query.trim().length > 0 && totalNavigableCount > 0 ? 0 : -1
    }

    function moveSelection(delta) {
        if (totalNavigableCount <= 0) { selectedIndex = -1; return }
        if (selectedIndex < 0) {
            selectedIndex = delta > 0 ? 0 : (totalNavigableCount - 1)
        } else {
            selectedIndex = (selectedIndex + delta + totalNavigableCount) % totalNavigableCount
        }
    }

    function activateSelected() {
        if (selectedIndex < 0 || selectedIndex >= totalNavigableCount) return false
        var idx = selectedIndex
        if (idx < matchedMedia.length) {
            closed()
            playMedia(matchedMedia[idx])
            return true
        }
        idx -= matchedMedia.length
        if (idx < matchedDialogue.length) {
            closed()
            jumpDialogue(matchedDialogue[idx])
            return true
        }
        idx -= matchedDialogue.length
        if (idx < matchedIptv.length) {
            closed()
            playChannel(matchedIptv[idx])
            return true
        }
        idx -= matchedIptv.length
        if (idx < matchedCommands.length) {
            closed()
            commandTriggered(matchedCommands[idx].id)
            return true
        }
        return false
    }

    Component.onCompleted: {
        if (open) {
            resetSelection()
            const q = query.trim()
            if (q.length >= 1 && Hub.searchResultsQuery !== q) {
                runServerSearch(q)
            }
        }
    }

    onOpenChanged: {
        if (open) {
            resetSelection()
            const q = query.trim()
            if (q.length >= 1 && Hub.searchResultsQuery !== q) {
                runServerSearch(q)
            }
        } else {
            instantOpen = false
            Hub.clearSearchResults()
            Hub.clearDialogueHits()
        }
    }

    opacity: open ? 1.0 : 0.0
    visible: opacity > 0.01
    enabled: open
    transformOrigin: Item.Top
    scale: open ? 1.0 : 0.97
    Behavior on opacity { enabled: !Theme.reducedMotion && !(drop.open && drop.instantOpen); NumberAnimation { duration: drop.open ? 140 : 100; easing.type: Easing.OutQuint } }
    Behavior on scale { enabled: !Theme.reducedMotion && !(drop.open && drop.instantOpen); NumberAnimation { duration: drop.open ? 140 : 100; easing.type: Easing.OutQuint } }

    Rectangle {
        anchors.fill: parent
        radius: 14
        color: Theme.bgRaised
        border.width: 1
        border.color: Theme.borderStrong

        MouseArea { anchors.fill: parent }

        Flickable {
            anchors.fill: parent
            anchors.margins: 12
            contentWidth: width
            contentHeight: dropCol.implicitHeight
            clip: true
            boundsBehavior: Flickable.StopAtBounds

            Column {
                id: dropCol
                width: parent.width
                spacing: 10

                // Quick filter pills
                Flow {
                    width: parent.width
                    spacing: 6
                    Repeater {
                        model: [
                            { id: "all",       label: "全部" },
                            { id: "4k",        label: "4K / HDR" },
                            { id: "series",    label: "剧集" },
                            { id: "favorites", label: "收藏" },
                            { id: "unwatched", label: "未看" }
                        ]
                        IconButton {
                            required property var modelData
                            label: modelData.label
                            compact: true
                            onClicked: { drop.closed(); drop.filterPicked(modelData.id) }
                        }
                    }
                }

                // Recent search pills
                Flow {
                    visible: drop.query.trim().length === 0 && drop.recentQueries.length > 0
                    width: parent.width; spacing: 6
                    Text { text: "最近搜索"; color: Theme.ink3; font.pixelSize: 11; height: 24; verticalAlignment: Text.AlignVCenter }
                    Repeater {
                        model: drop.recentQueries
                        Rectangle {
                            id: rectangleObj225
                            required property string modelData
                            height: 24
                            width: Math.min(parent.width, rqTxt.implicitWidth + 16)
                            radius: 12
                            color: rqMa.containsMouse ? Theme.bgControlHover : Theme.bgSunken
                            Text {
                                id: rqTxt
                                anchors.centerIn: parent
                                width: Math.min(implicitWidth, parent.width - 16)
                                elide: Text.ElideRight
                                text: rectangleObj225.modelData; color: Theme.ink2; font.pixelSize: 11
                            }
                            MouseArea { id: rqMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: drop.queryPicked(rectangleObj225.modelData) }
                        }
                    }
                }

                // Section 1: Library Movies & Series
                Column {
                    visible: drop.matchedMedia.length > 0
                    width: parent.width; spacing: 3
                    Text { text: drop.query.trim().length > 0 ? ("影片与剧集 (" + drop.matchedMedia.length + ")") : "片库推荐"; color: Theme.ink3; font.pixelSize: 11; leftPadding: 4 }
                    Repeater {
                        model: drop.matchedMedia
                        Rectangle {
                            id: rectangleObj250
                            required property var modelData
                            required property int index
                            readonly property bool kbSel: drop.selectedIndex === index
                            width: parent.width; height: 38; radius: 8
                            color: (kbSel || mmMa.containsMouse) ? Theme.bgControl : "transparent"
                            border.width: kbSel ? 1 : 0; border.color: Theme.accent
                            Row {
                                anchors.left: parent.left; anchors.leftMargin: 8; anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                                VectorIcon { name: "play"; size: 12; color: Theme.accent; anchors.verticalCenter: parent.verticalCenter }
                                Text {
                                    text: rectangleObj250.modelData.title + (rectangleObj250.modelData.seasonEpisode ? (" · " + rectangleObj250.modelData.seasonEpisode) : "")
                                    color: Theme.ink1; font.pixelSize: 13; font.weight: Font.Medium
                                    elide: Text.ElideRight; width: Math.max(80, parent.width - 128); anchors.verticalCenter: parent.verticalCenter
                                }
                                Text {
                                    text: (rectangleObj250.modelData.year ? String(rectangleObj250.modelData.year) : "") + (rectangleObj250.modelData.badges && rectangleObj250.modelData.badges.length > 0 ? (" " + rectangleObj250.modelData.badges[0]) : "")
                                    color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 10
                                    horizontalAlignment: Text.AlignRight; elide: Text.ElideRight
                                    width: 96; anchors.verticalCenter: parent.verticalCenter
                                }
                            }
                            MouseArea {
                                id: mmMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onEntered: drop.selectedIndex = rectangleObj250.index
                                onClicked: { drop.closed(); drop.playMedia(rectangleObj250.modelData) }
                            }
                        }
                    }
                }

                // Section 1.5: Dialogue Jump (台词瞬移搜索 — click to jump straight to exact second!)
                Column {
                    visible: drop.matchedDialogue.length > 0 || (drop.open && drop.query.trim().length >= 2 && Hub.dialogueSearching)
                    width: parent.width; spacing: 3
                    Row {
                        width: parent.width; leftPadding: 4; spacing: 6
                        Text {
                            text: Hub.dialogueSearching ? "台词瞬移检索中…" : ("台词瞬移 · Dialogue Jump (" + drop.matchedDialogue.length + ")")
                            color: Theme.badgeHdr; font.pixelSize: 11; font.weight: Font.Medium
                        }
                    }
                    Repeater {
                        model: drop.matchedDialogue
                        Rectangle {
                            id: rectangleObj299
                            required property var modelData
                            required property int index
                            readonly property int flatIdx: drop.matchedMedia.length + index
                            readonly property bool kbSel: drop.selectedIndex === flatIdx
                            width: parent.width; height: 48; radius: 8
                            color: (kbSel || dlgMa.containsMouse) ? Theme.bgControl : "transparent"
                            border.width: kbSel ? 1 : 0; border.color: Theme.accent
                            Column {
                                anchors.left: parent.left; anchors.leftMargin: 10
                                anchors.right: parent.right; anchors.rightMargin: 10
                                anchors.verticalCenter: parent.verticalCenter
                                spacing: 2
                                Text {
                                    width: parent.width
                                    text: "「" + (rectangleObj299.modelData.text || "") + "」"
                                    color: Theme.ink1; font.pixelSize: 12; font.weight: Font.Medium
                                    elide: Text.ElideRight
                                }
                                Row {
                                    width: parent.width; spacing: 8
                                    Text {
                                        text: rectangleObj299.modelData.title || "未命名影片"
                                        color: Theme.ink3; font.pixelSize: 10
                                        elide: Text.ElideRight; width: Math.max(60, parent.width - 76)
                                    }
                                    Text {
                                        text: "↦ " + Theme.formatTime(rectangleObj299.modelData.startSec || 0)
                                        color: Theme.badgeHdr; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.DemiBold
                                        width: 68; horizontalAlignment: Text.AlignRight
                                    }
                                }
                            }
                            MouseArea {
                                id: dlgMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onEntered: drop.selectedIndex = rectangleObj299.flatIdx
                                onClicked: { drop.closed(); drop.jumpDialogue(rectangleObj299.modelData) }
                            }
                        }
                    }
                }

                // Section 2: IPTV Channels
                Column {
                    visible: drop.matchedIptv.length > 0
                    width: parent.width; spacing: 3
                    Text { text: "电视直播频道 (" + drop.matchedIptv.length + ")"; color: Theme.ink3; font.pixelSize: 11; leftPadding: 4 }
                    Repeater {
                        model: drop.matchedIptv
                        Rectangle {
                            id: rectangleObj345
                            required property var modelData
                            required property int index
                            readonly property int flatIdx: drop.matchedMedia.length + drop.matchedDialogue.length + index
                            readonly property bool kbSel: drop.selectedIndex === flatIdx
                            width: parent.width; height: 34; radius: 8
                            color: (kbSel || chMa.containsMouse) ? Theme.bgControl : "transparent"
                            border.width: kbSel ? 1 : 0; border.color: Theme.accent
                            Row {
                                anchors.left: parent.left; anchors.leftMargin: 8; anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                                VectorIcon { name: "tv"; size: 13; color: Theme.badgeOk; anchors.verticalCenter: parent.verticalCenter }
                                Text { text: rectangleObj345.modelData.name; color: Theme.ink1; font.pixelSize: 13; elide: Text.ElideRight; width: parent.width - 96; anchors.verticalCenter: parent.verticalCenter }
                                Text { text: rectangleObj345.modelData.groupName || "直播"; color: Theme.ink3; font.pixelSize: 10; horizontalAlignment: Text.AlignRight; width: 68; elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter }
                            }
                            MouseArea {
                                id: chMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onEntered: drop.selectedIndex = rectangleObj345.flatIdx
                                onClicked: { drop.closed(); drop.playChannel(rectangleObj345.modelData) }
                            }
                        }
                    }
                }

                // Section 3: Settings & Quick Actions
                Column {
                    visible: drop.matchedCommands.length > 0
                    width: parent.width; spacing: 3
                    Text { text: "设置与快捷操作"; color: Theme.ink3; font.pixelSize: 11; leftPadding: 4 }
                    Repeater {
                        model: drop.matchedCommands
                        Rectangle {
                            id: rectangleObj375
                            required property var modelData
                            required property int index
                            readonly property int flatIdx: drop.matchedMedia.length + drop.matchedDialogue.length + drop.matchedIptv.length + index
                            readonly property bool kbSel: drop.selectedIndex === flatIdx
                            width: parent.width; height: 34; radius: 8
                            color: (kbSel || cmdMa.containsMouse) ? Theme.bgControl : "transparent"
                            border.width: kbSel ? 1 : 0; border.color: Theme.accent
                            Row {
                                anchors.left: parent.left; anchors.leftMargin: 8; anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                                VectorIcon { name: rectangleObj375.modelData.icon; size: 13; color: Theme.ink2; anchors.verticalCenter: parent.verticalCenter }
                                Text { text: rectangleObj375.modelData.label; color: Theme.ink1; font.pixelSize: 12; width: Math.max(60, parent.width - 28); elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter }
                            }
                            MouseArea {
                                id: cmdMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onEntered: drop.selectedIndex = rectangleObj375.flatIdx
                                onClicked: { drop.closed(); drop.commandTriggered(rectangleObj375.modelData.id) }
                            }
                        }
                    }
                }
            }
        }
    }
}
