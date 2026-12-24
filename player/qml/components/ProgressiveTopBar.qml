import QtQuick

Item {
    id: bar
    height: 56

    property string currentRoute: "library"
    property string activeFilter: "all"
    property string searchText: ""
    property var targetWindow: null
    property bool styleMenuOpen: false
    property bool searchDropOpen: false
    property var recentQueries: []

    signal searchSubmitted(string query)
    signal filterPicked(string filterId)
    signal openFileRequested()
    signal openUrlRequested()
    signal quickPlayMedia(var item)
    signal quickPlayChannel(var channel)
    signal commandTriggered(string cmdId)

    onCurrentRouteChanged: {
        styleMenuOpen = false
        searchDropOpen = false
    }

    function focusSearchInput() {
        searchInput.forceActiveFocus()
        searchDropOpen = true
    }

    function recordSearchQuery(q) {
        var t = (q || "").trim()
        if (t.length < 2) return
        var list = recentQueries.slice(0)
        var idx = list.indexOf(t)
        if (idx >= 0) list.splice(idx, 1)
        list.unshift(t)
        if (list.length > 6) list = list.slice(0, 6)
        recentQueries = list
    }

    Timer {
        id: searchDebounce
        interval: 160
        onTriggered: bar.searchSubmitted(searchInput.text)
    }

    // Full-area invisible backdrop dismiss overlay when either menu or search dropdown is open
    Item {
        visible: bar.styleMenuOpen || bar.searchDropOpen
        z: 45
        x: 0; y: 0
        width: bar.width
        height: bar.parent ? bar.parent.height : 900
        MouseArea {
            anchors.fill: parent
            onClicked: {
                bar.styleMenuOpen = false
                bar.searchDropOpen = false
                searchInput.focus = false
            }
        }
    }

    // Progressive multi-stop translucent header backdrop
    Rectangle {
        anchors.fill: parent
        radius: Theme.radiusCanvas
        gradient: Gradient {
            GradientStop { position: 0.0;  color: Theme.darkMode ? "#fa18191c" : "#faf8f8f9" }
            GradientStop { position: 0.62; color: Theme.darkMode ? "#e418191c" : "#e4f8f8f9" }
            GradientStop { position: 0.88; color: Theme.darkMode ? "#8818191c" : "#88f8f8f9" }
            GradientStop { position: 1.0;  color: "#00000000" }
        }
    }

    MouseArea {
        anchors.fill: parent
        onPressed: if (bar.targetWindow) bar.targetWindow.startSystemMove()
        onDoubleClicked: {
            if (!bar.targetWindow) return
            if (bar.targetWindow.visibility === Window.Maximized) bar.targetWindow.showNormal()
            else bar.targetWindow.showMaximized()
        }
    }

    // Left: Route Title + working Library Filter & Home-Style Dropdown
    Item {
        id: leftTitleWrap
        anchors.left: parent.left; anchors.leftMargin: 22; anchors.verticalCenter: parent.verticalCenter
        width: titleRow.implicitWidth; height: 30

        Row {
            id: titleRow
            anchors.centerIn: parent
            spacing: 6
            Text {
                text: {
                    switch (bar.currentRoute) {
                    case "library":   return Theme.homeStyle === "welcome" ? "欢迎" : (Theme.homeStyle === "hub" ? "媒体中心" : "片库")
                    case "servers":   return "媒体服务器与文件"
                    case "history":   return "播放记录"
                    case "favorites": return "收藏"
                    case "tickets":   return "观影票夹"
                    case "iptv":      return "电视直播"
                    case "settings":  return "设置"
                    default:          return "LumaCinema"
                    }
                }
                color: Theme.ink1
                font.family: Theme.fontSans
                font.pixelSize: 16
                font.weight: Font.DemiBold
                anchors.verticalCenter: parent.verticalCenter
            }
            VectorIcon {
                visible: bar.currentRoute === "library"
                name: "chevron-down"
                size: 13
                color: Theme.ink3
                anchors.verticalCenter: parent.verticalCenter
            }
        }

        MouseArea {
            enabled: bar.currentRoute === "library"
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: {
                bar.searchDropOpen = false
                bar.styleMenuOpen = !bar.styleMenuOpen
            }
        }

        Rectangle {
            visible: bar.styleMenuOpen && bar.currentRoute === "library"
            z: 60
            anchors.top: parent.bottom; anchors.topMargin: 6; anchors.left: parent.left
            width: 168; height: menuCol.implicitHeight + 12; radius: 10
            color: Theme.bgRaised; border.width: 1; border.color: Theme.borderStrong

            Column {
                id: menuCol
                anchors.fill: parent; anchors.margins: 6; spacing: 2
                Text { text: "片库筛选"; color: Theme.ink3; font.pixelSize: 10; leftPadding: 10; topPadding: 2 }
                Repeater {
                    model: [
                        { id: "all",       label: "全部影片" },
                        { id: "4k",        label: "4K / HDR / DV" },
                        { id: "series",    label: "剧集 (SxxExx)" },
                        { id: "extras",    label: "仅看特典" },
                        { id: "favorites", label: "仅看收藏" },
                        { id: "unwatched", label: "仅看未看" }
                    ]
                    IconButton {
                        required property var modelData
                        width: parent.width; fullWidth: true; compact: true
                        active: bar.activeFilter === modelData.id
                        label: modelData.label
                        onClicked: {
                            bar.styleMenuOpen = false
                            bar.filterPicked(modelData.id)
                        }
                    }
                }
                Rectangle { width: parent.width - 12; height: 1; anchors.horizontalCenter: parent.horizontalCenter; color: Theme.borderSubtle }
                Text { text: "首页视图样式"; color: Theme.ink3; font.pixelSize: 10; leftPadding: 10; topPadding: 2 }
                Repeater {
                    model: [
                        { id: "library", label: "片库海报墙" },
                        { id: "welcome", label: "欢迎页" },
                        { id: "hub",     label: "媒体中心" }
                    ]
                    IconButton {
                        required property var modelData
                        width: parent.width; fullWidth: true; compact: true
                        active: Theme.homeStyle === modelData.id
                        label: modelData.label
                        onClicked: {
                            bar.styleMenuOpen = false
                            Theme.homeStyle = modelData.id
                            hub.setSetting("homeStyle", modelData.id)
                        }
                    }
                }
            }
        }
    }

    // Center: Global Search Capsule dynamically anchored between left title & right controls (ZERO 960x600 overlap!)
    Item {
        id: searchZone
        anchors.left: leftTitleWrap.right
        anchors.leftMargin: 12
        anchors.right: rightCluster.left
        anchors.rightMargin: 12
        anchors.verticalCenter: parent.verticalCenter
        height: 32
        z: 55

        Item {
            id: searchAnchor
            anchors.centerIn: parent
            width: Math.min(360, Math.max(140, parent.width))
            height: 32

            Rectangle {
                anchors.fill: parent
                radius: Theme.radiusPill
                color: Theme.bgRaised
                border.width: 1
                border.color: searchInput.activeFocus ? Theme.accent : Theme.borderSubtle

                Row {
                    anchors.fill: parent
                    anchors.leftMargin: 12
                    anchors.rightMargin: 10
                    spacing: 8

                    VectorIcon { name: "search"; size: 13; color: Theme.ink3; anchors.verticalCenter: parent.verticalCenter }

                    TextInput {
                        id: searchInput
                        width: parent.width - (shortcutChip.visible ? 74 : 26)
                        anchors.verticalCenter: parent.verticalCenter
                        color: Theme.ink1
                        font.family: Theme.fontSans
                        font.pixelSize: 12
                        clip: true
                        onActiveFocusChanged: {
                            if (activeFocus) {
                                bar.styleMenuOpen = false
                                bar.searchDropOpen = true
                            }
                        }
                        onTextChanged: {
                            bar.searchText = text
                            searchDropdown.resetSelection()
                            searchDebounce.restart()
                        }
                        onAccepted: {
                            searchDebounce.stop()
                            if (bar.searchDropOpen && searchDropdown.activateSelected()) {
                                return
                            }
                            bar.recordSearchQuery(text)
                            bar.searchSubmitted(text)
                            bar.searchDropOpen = false
                        }
                        Keys.onDownPressed: function(ev) {
                            ev.accepted = true
                            if (!bar.searchDropOpen) bar.searchDropOpen = true
                            searchDropdown.moveSelection(1)
                        }
                        Keys.onUpPressed: function(ev) {
                            ev.accepted = true
                            if (!bar.searchDropOpen) bar.searchDropOpen = true
                            searchDropdown.moveSelection(-1)
                        }
                        Keys.onEscapePressed: {
                            bar.searchDropOpen = false
                            searchInput.focus = false
                        }

                        Text {
                            visible: searchInput.text.length === 0
                            text: bar.currentRoute === "iptv" ? "搜索电视直播频道或分组" : "搜索影片、频道、设置或快捷操作"
                            color: Theme.ink3
                            font.family: Theme.fontSans
                            font.pixelSize: 12
                            anchors.verticalCenter: parent.verticalCenter
                            elide: Text.ElideRight
                            width: parent.width
                        }
                    }

                    Rectangle {
                        id: shortcutChip
                        visible: searchAnchor.width >= 210
                        height: 20; width: 42; radius: 5
                        color: Theme.bgSunken
                        border.width: 1; border.color: Theme.borderSubtle
                        anchors.verticalCenter: parent.verticalCenter
                        Text { anchors.centerIn: parent; text: "Ctrl K"; color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 10 }
                    }
                }
            }

            SearchDropdown {
                id: searchDropdown
                open: bar.searchDropOpen
                query: bar.searchText
                recentQueries: bar.recentQueries
                anchors.top: parent.bottom
                anchors.topMargin: 8
                anchors.horizontalCenter: parent.horizontalCenter
                width: Math.min(bar.width - 32, Math.max(parent.width + 64, 380))
                height: Math.min(410, 380)
                z: 65
                onClosed: { bar.searchDropOpen = false; searchInput.focus = false }
                onPlayMedia: function(item) { bar.recordSearchQuery(bar.searchText); bar.quickPlayMedia(item) }
                onPlayChannel: function(ch) { bar.recordSearchQuery(bar.searchText); bar.quickPlayChannel(ch) }
                onFilterPicked: function(f) { bar.filterPicked(f) }
                onCommandTriggered: function(cmdId) { bar.commandTriggered(cmdId) }
                onQueryPicked: function(q) {
                    searchInput.text = q
                    bar.searchSubmitted(q)
                }
            }
        }
    }

    // Right: Open File + Open URL + Theme Cycle + Accent Cycle + Window Controls
    Row {
        id: rightCluster
        anchors.right: parent.right
        anchors.rightMargin: 12
        anchors.verticalCenter: parent.verticalCenter
        spacing: 4

        IconButton { iconName: "folder"; compact: true; tooltip: "打开本地影片"; shortcutHint: "Ctrl O"; tooltipBelow: true; onClicked: bar.openFileRequested() }
        IconButton { iconName: "link"; compact: true; tooltip: "打开网络视频 / 直播流"; shortcutHint: "Ctrl U"; tooltipBelow: true; onClicked: bar.openUrlRequested() }
        IconButton {
            iconName: Theme.darkMode ? "sun" : "moon"
            compact: true
            tooltip: Theme.themePreference === "system" ? "主题：跟随系统（点击切换）"
                   : (Theme.darkMode ? "切换浅色模式" : "切换深色模式")
            tooltipBelow: true
            onClicked: {
                var next = Theme.darkMode ? "light" : "dark"
                Theme.applyThemePreference(next, desktop.systemDark)
                hub.setSetting("themePreference", next)
                hub.setSetting("darkMode", Theme.darkMode ? "1" : "0")
            }
        }
        IconButton {
            iconName: "palette"
            compact: true
            tooltip: "快速切换强调色 (" + Theme.accentLabel + ")"
            tooltipBelow: true
            onClicked: {
                var list = Theme.accentSwatches
                var idx = 0
                for (var i = 0; i < list.length; ++i) {
                    if (list[i].id === Theme.accentName) { idx = i; break }
                }
                var next = list[(idx + 1) % list.length].id
                Theme.accentName = next
                hub.setSetting("accentName", next)
            }
        }

        Rectangle { width: 1; height: 14; color: Theme.borderSubtle; anchors.verticalCenter: parent.verticalCenter }

        IconButton { iconName: "minimize"; compact: true; tooltip: "最小化"; tooltipBelow: true; onClicked: if (bar.targetWindow) bar.targetWindow.showMinimized() }
        IconButton {
            iconName: "maximize"
            compact: true
            tooltip: "最大化 / 还原"
            tooltipBelow: true
            onClicked: {
                if (!bar.targetWindow) return
                if (bar.targetWindow.visibility === Window.Maximized) bar.targetWindow.showNormal()
                else bar.targetWindow.showMaximized()
            }
        }
        IconButton { iconName: "close"; compact: true; tooltip: "关闭窗口"; tooltipBelow: true; onClicked: if (bar.targetWindow) bar.targetWindow.close() }
    }
}
