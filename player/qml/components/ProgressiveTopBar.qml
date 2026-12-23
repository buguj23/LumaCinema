import QtQuick

Item {
    id: bar
    height: 56

    property string currentRoute: "library"
    property string activeFilter: "all"
    property string searchText: ""
    property var targetWindow: null
    property bool styleMenuOpen: false

    signal searchSubmitted(string query)
    signal filterPicked(string filterId)
    signal openFileRequested()

    onCurrentRouteChanged: styleMenuOpen = false

    function focusSearchInput() {
        searchInput.forceActiveFocus()
    }

    Timer {
        id: searchDebounce
        interval: 180
        onTriggered: bar.searchSubmitted(searchInput.text)
    }

    // Full-area invisible backdrop dismiss overlay when dropdown is open (Audit #10 fix!)
    Item {
        visible: bar.styleMenuOpen
        z: 45
        x: 0; y: 0
        width: bar.width
        height: bar.parent ? bar.parent.height : 900
        MouseArea {
            anchors.fill: parent
            onClicked: bar.styleMenuOpen = false
        }
    }

    Rectangle {
        anchors.fill: parent
        radius: Theme.radiusCanvas
        gradient: Gradient {
            GradientStop { position: 0.0; color: Theme.darkMode ? "#f518191c" : "#f5f8f8f9" }
            GradientStop { position: 0.72; color: Theme.darkMode ? "#cc18191c" : "#ccf8f8f9" }
            GradientStop { position: 1.0; color: "#00000000" }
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

    // Left: Route Title + working Library Filter Dropdown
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
                    case "library":   return "片库"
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
            onClicked: bar.styleMenuOpen = !bar.styleMenuOpen
        }

        Rectangle {
            visible: bar.styleMenuOpen && bar.currentRoute === "library"
            z: 60
            anchors.top: parent.bottom; anchors.topMargin: 6; anchors.left: parent.left
            width: 156; height: menuCol.implicitHeight + 12; radius: 10
            color: Theme.bgRaised; border.width: 1; border.color: Theme.borderStrong

            Column {
                id: menuCol
                anchors.fill: parent; anchors.margins: 6; spacing: 2
                Repeater {
                    model: [
                        { id: "all",       label: "全部影片" },
                        { id: "4k",        label: "4K / HDR / DV" },
                        { id: "series",    label: "剧集 (SxxExx)" },
                        { id: "favorites", label: "仅看收藏" }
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
            }
        }
    }

    // Center: Debounced Search Capsule (searches library OR IPTV when on IPTV route!)
    Rectangle {
        anchors.centerIn: parent
        width: Math.min(350, Math.max(200, parent.width - 470))
        height: 32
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
                width: parent.width - 74
                anchors.verticalCenter: parent.verticalCenter
                color: Theme.ink1
                font.family: Theme.fontSans
                font.pixelSize: 12
                clip: true
                onTextChanged: {
                    bar.searchText = text
                    searchDebounce.restart()
                }
                onAccepted: {
                    searchDebounce.stop()
                    bar.searchSubmitted(text)
                }

                Text {
                    visible: searchInput.text.length === 0
                    text: bar.currentRoute === "iptv" ? "搜索电视直播频道或分组" : "搜索片名、路径、4K/HDR 标签或剧集"
                    color: Theme.ink3
                    font.family: Theme.fontSans
                    font.pixelSize: 12
                    anchors.verticalCenter: parent.verticalCenter
                    elide: Text.ElideRight
                    width: parent.width
                }
            }

            Rectangle {
                height: 20; width: 42; radius: 5
                color: Theme.bgSunken
                border.width: 1; border.color: Theme.borderSubtle
                anchors.verticalCenter: parent.verticalCenter
                Text { anchors.centerIn: parent; text: "Ctrl K"; color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 10 }
            }
        }
    }

    // Right: Open File + Theme Toggle + Accent Cycle + Window Controls
    Row {
        anchors.right: parent.right
        anchors.rightMargin: 12
        anchors.verticalCenter: parent.verticalCenter
        spacing: 4

        IconButton { iconName: "folder"; compact: true; tooltip: "打开本地影片"; tooltipBelow: true; onClicked: bar.openFileRequested() }
        IconButton {
            iconName: Theme.darkMode ? "sun" : "moon"
            compact: true
            tooltip: Theme.darkMode ? "切换浅色模式" : "切换深色模式"
            tooltipBelow: true
            onClicked: {
                Theme.darkMode = !Theme.darkMode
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
