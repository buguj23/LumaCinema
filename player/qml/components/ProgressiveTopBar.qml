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

    function focusSearchInput() {
        searchInput.forceActiveFocus()
    }

    // 180ms search debounce timer (eliminates per-keystroke RPC spam!)
    Timer {
        id: searchDebounce
        interval: 180
        onTriggered: bar.searchSubmitted(searchInput.text)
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

    // Left: Section Title (clickable "片库 ⌄" dropdown menu!)
    Rectangle {
        id: titleTrigger
        anchors.left: parent.left; anchors.leftMargin: 16; anchors.verticalCenter: parent.verticalCenter
        height: 34; width: titleRow.implicitWidth + 16; radius: 17
        color: (bar.currentRoute === "library" && (tMa.containsMouse || bar.styleMenuOpen)) ? Theme.bgControl : "transparent"

        Row {
            id: titleRow
            anchors.centerIn: parent
            spacing: 6
            Text {
                text: bar.currentRoute === "library"
                      ? (bar.activeFilter === "4k" ? "4K / HDR" : (bar.activeFilter === "series" ? "剧集" : "片库"))
                      : bar.currentRoute === "servers" ? "媒体服务器与文件浏览"
                      : bar.currentRoute === "history" ? "播放记录"
                      : bar.currentRoute === "favorites" ? "我的收藏"
                      : bar.currentRoute === "tickets" ? "观影票夹"
                      : bar.currentRoute === "iptv" ? "电视直播"
                      : "设置"
                color: Theme.ink1; font.pixelSize: 18; font.weight: Font.DemiBold
                anchors.verticalCenter: parent.verticalCenter
            }
            VectorIcon {
                visible: bar.currentRoute === "library"
                name: "chevron-down"; size: 14; color: Theme.ink3
                anchors.verticalCenter: parent.verticalCenter
            }
        }

        MouseArea {
            id: tMa
            anchors.fill: parent
            enabled: bar.currentRoute === "library"
            hoverEnabled: true
            cursorShape: enabled ? Qt.PointingHandCursor : Qt.ArrowCursor
            onClicked: bar.styleMenuOpen = !bar.styleMenuOpen
        }
    }

    // Working Library Filter Popover
    Rectangle {
        visible: bar.styleMenuOpen && bar.currentRoute === "library"
        z: 60
        x: 16; y: 52
        width: 180; height: popCol.implicitHeight + 12; radius: 12
        color: Theme.bgRaised; border.width: 1; border.color: Theme.borderStrong

        Column {
            id: popCol
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.margins: 6; spacing: 2

            Repeater {
                model: [
                    { id: "all", label: "全部片库" },
                    { id: "4k", label: "仅看 4K / HDR / DV" },
                    { id: "series", label: "仅看剧集 (SxxExx)" }
                ]
                IconButton {
                    required property var modelData
                    width: popCol.width; compact: true; fullWidth: true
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

    // Center: Pill Search Bar (honest placeholder matching actual FTS5/IPTV search scope!)
    Rectangle {
        anchors.centerIn: parent
        width: Math.min(360, Math.max(220, bar.width * 0.34))
        height: 34; radius: Theme.radiusPill
        color: Theme.bgRaised; border.width: 1
        border.color: searchInput.activeFocus ? Theme.accent : Theme.borderSubtle

        Row {
            anchors.fill: parent; anchors.leftMargin: 14; anchors.rightMargin: 10; spacing: 8
            VectorIcon { name: "search"; size: 14; color: Theme.ink3; anchors.verticalCenter: parent.verticalCenter }
            TextInput {
                id: searchInput
                width: parent.width - 70; anchors.verticalCenter: parent.verticalCenter
                color: Theme.ink1; font.pixelSize: 12; clip: true
                text: bar.searchText
                onTextChanged: searchDebounce.restart()
                Text {
                    visible: searchInput.text.length === 0
                    text: "搜索片名、路径、4K/HDR 标签或频道"
                    color: Theme.ink3; font.pixelSize: 12
                    anchors.verticalCenter: parent.verticalCenter
                }
            }
            Rectangle {
                height: 20; width: 42; radius: 5; color: Theme.bgControl; anchors.verticalCenter: parent.verticalCenter
                Text { anchors.centerIn: parent; text: "Ctrl K"; color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 10 }
            }
        }
    }

    // Right: Soft disc actions + Vector window controls
    Row {
        anchors.right: parent.right; anchors.rightMargin: 14; anchors.verticalCenter: parent.verticalCenter; spacing: 8

        Repeater {
            model: [
                { id: "open",   icon: "folder" },
                { id: "theme",  icon: Theme.darkMode ? "sun" : "moon" },
                { id: "accent", icon: "palette" }
            ]
            Rectangle {
                required property var modelData
                width: 30; height: 30; radius: 15
                color: discMa.containsMouse ? Theme.bgControlHover : Theme.bgControl
                anchors.verticalCenter: parent.verticalCenter
                VectorIcon { anchors.centerIn: parent; name: modelData.icon; size: 15; color: modelData.id === "accent" ? Theme.accent : Theme.ink2 }
                MouseArea {
                    id: discMa
                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        if (modelData.id === "open") bar.openFileRequested()
                        else if (modelData.id === "theme") {
                            Theme.darkMode = !Theme.darkMode
                            hub.setSetting("darkMode", Theme.darkMode ? "1" : "0")
                        } else if (modelData.id === "accent") {
                            var list = Theme.accentSwatches
                            var idx = 0
                            for (var i = 0; i < list.length; ++i) { if (list[i].id === Theme.accentName) { idx = i; break } }
                            var nextId = list[(idx + 1) % list.length].id
                            Theme.accentName = nextId
                            hub.setSetting("accentName", nextId)
                        }
                    }
                }
            }
        }

        Item { width: 4; height: 1 }

        Repeater {
            model: [{ id: "min", icon: "minimize" }, { id: "max", icon: "maximize" }, { id: "cls", icon: "close" }]
            Rectangle {
                required property var modelData
                width: 28; height: 28; radius: 7
                color: wcMa.containsMouse ? (modelData.id === "cls" ? "#dc2626" : Theme.bgControlHover) : "transparent"
                anchors.verticalCenter: parent.verticalCenter
                VectorIcon { anchors.centerIn: parent; name: modelData.icon; size: 13; color: (modelData.id === "cls" && wcMa.containsMouse) ? "#ffffff" : Theme.ink2 }
                MouseArea {
                    id: wcMa
                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        if (!bar.targetWindow) return
                        if (modelData.id === "min") bar.targetWindow.showMinimized()
                        else if (modelData.id === "max") {
                            if (bar.targetWindow.visibility === Window.Maximized) bar.targetWindow.showNormal()
                            else bar.targetWindow.showMaximized()
                        } else if (modelData.id === "cls") bar.targetWindow.close()
                    }
                }
            }
        }
    }
}
