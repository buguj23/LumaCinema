import QtQuick
import QtQuick.Layouts

Item {
    id: sidebar
    width: collapsed ? 64 : 224
    Behavior on width { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutCubic } }

    property bool collapsed: false
    property string currentRoute: "library"
    property string activeFolderFilter: ""
    property var targetWindow: null

    signal routeSelected(string route)
    signal folderSelected(string folderPath)
    signal removeFolderRequested(string folderPath, string folderName)

    MouseArea {
        anchors.fill: parent
        onPressed: if (sidebar.targetWindow) sidebar.targetWindow.startSystemMove()
    }

    ColumnLayout {
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top; anchors.bottom: bottomPinned.top
        anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.topMargin: 16; anchors.bottomMargin: 8
        spacing: 12

        // Brand Header — P0 FIX (#3): clicking brand icon while collapsed EXPANDS sidebar cleanly!
        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: 36

            Row {
                anchors.left: parent.left; anchors.leftMargin: 4; anchors.verticalCenter: parent.verticalCenter
                spacing: 10

                Rectangle {
                    width: 28; height: 28; radius: 8
                    color: (sidebar.collapsed && brandMa.containsMouse) ? Theme.bgControlHover : Theme.bgRaised
                    border.width: 1; border.color: Theme.borderStrong
                    anchors.verticalCenter: parent.verticalCenter

                    VectorIcon {
                        anchors.centerIn: parent
                        name: sidebar.collapsed ? "sidebar" : "play"
                        size: sidebar.collapsed ? 14 : 12
                        color: Theme.ink1
                    }

                    MouseArea {
                        id: brandMa
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: if (sidebar.collapsed) sidebar.collapsed = false
                    }
                }

                Text {
                    visible: !sidebar.collapsed
                    text: "LumaCinema"
                    color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold
                    anchors.verticalCenter: parent.verticalCenter
                }
            }

            Rectangle {
                visible: !sidebar.collapsed
                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                width: 28; height: 28; radius: 7
                color: colMa.containsMouse ? Theme.bgControlHover : "transparent"
                VectorIcon { anchors.centerIn: parent; name: "sidebar"; size: 15; color: Theme.ink3 }
                MouseArea {
                    id: colMa
                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    onClicked: sidebar.collapsed = true
                }
            }
        }

        // Primary Navigation
        Column {
            Layout.fillWidth: true
            spacing: 2

            Repeater {
                model: [
                    { id: "library",   icon: "home",    label: "首页",       count: "" },
                    { id: "servers",   icon: "server",  label: "媒体服务器", count: hub.sources.length > 0 ? ("" + hub.sources.length) : "" },
                    { id: "history",   icon: "history", label: "播放记录",   count: hub.historyItems.length > 0 ? ("" + hub.historyItems.length) : "" },
                    { id: "favorites", icon: "heart",   label: "收藏",       count: hub.favoriteItems.length > 0 ? ("" + hub.favoriteItems.length) : "" },
                    { id: "tickets",   icon: "ticket",  label: "观影票夹",   count: hub.tickets.length > 0 ? ("" + hub.tickets.length) : "" },
                    { id: "iptv",      icon: "tv",      label: "电视直播",   count: hub.iptvTotal > 0 ? ("" + hub.iptvTotal) : "" }
                ]

                Rectangle {
                    id: navItem
                    required property var modelData
                    readonly property bool isActive: sidebar.currentRoute === modelData.id && sidebar.activeFolderFilter === ""
                    width: parent.width; height: 36; radius: Theme.radiusNav
                    color: navItem.isActive ? Theme.bgRaised : (navMa.containsMouse ? Theme.bgControl : "transparent")
                    border.width: navItem.activeFocus ? 1.5 : (navItem.isActive ? 1 : 0)
                    border.color: navItem.activeFocus ? Theme.accent : Theme.borderSubtle
                    activeFocusOnTab: true
                    Accessible.role: Accessible.Button
                    Accessible.name: modelData.label
                    Keys.onReturnPressed: { sidebar.folderSelected(""); sidebar.routeSelected(modelData.id) }
                    Keys.onSpacePressed: { sidebar.folderSelected(""); sidebar.routeSelected(modelData.id) }
                    scale: (navMa.pressed && !Theme.reducedMotion) ? 0.985 : 1.0
                    Behavior on color { ColorAnimation { duration: Theme.durFast } }
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }

                    Row {
                        anchors.left: parent.left; anchors.leftMargin: 12; anchors.verticalCenter: parent.verticalCenter
                        spacing: 10
                        VectorIcon { name: modelData.icon; size: 15; color: navItem.isActive ? Theme.ink1 : Theme.ink2; anchors.verticalCenter: parent.verticalCenter }
                        Text {
                            visible: !sidebar.collapsed
                            text: modelData.label
                            color: navItem.isActive ? Theme.ink1 : Theme.ink2
                            font.pixelSize: 13; font.weight: navItem.isActive ? Font.DemiBold : Font.Normal
                            anchors.verticalCenter: parent.verticalCenter
                        }
                    }

                    Text {
                        visible: !sidebar.collapsed && modelData.count.length > 0
                        anchors.right: parent.right; anchors.rightMargin: 12; anchors.verticalCenter: parent.verticalCenter
                        text: modelData.count; color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                    }

                    MouseArea {
                        id: navMa
                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            sidebar.folderSelected("")
                            sidebar.routeSelected(modelData.id)
                        }
                    }
                }
            }
        }

        // Now Playing pill with Play/Pause toggle button
        Rectangle {
            visible: player.hasMedia
            Layout.fillWidth: true; Layout.preferredHeight: 38; radius: Theme.radiusNav
            color: Theme.accentSoft
            border.width: 1; border.color: Theme.accent

            MouseArea {
                anchors.fill: parent; z: 0; cursorShape: Qt.PointingHandCursor
                onClicked: sidebar.routeSelected("player")
            }

            Row {
                anchors.left: parent.left; anchors.leftMargin: 10
                anchors.right: parent.right; anchors.rightMargin: 6
                anchors.verticalCenter: parent.verticalCenter
                spacing: 8
                z: 1

                VectorIcon { name: "play"; size: 12; color: Theme.accent; anchors.verticalCenter: parent.verticalCenter }
                Text {
                    visible: !sidebar.collapsed
                    text: player.mediaTitle || "回到播放器"
                    color: Theme.ink1; font.pixelSize: 12; font.weight: Font.Medium
                    elide: Text.ElideRight; width: parent.width - 48
                    anchors.verticalCenter: parent.verticalCenter
                }
                Rectangle {
                    visible: !sidebar.collapsed
                    z: 5
                    width: 24; height: 24; radius: 12
                    color: miniMa.containsMouse ? Theme.bgControlHover : "transparent"
                    anchors.verticalCenter: parent.verticalCenter
                    VectorIcon { anchors.centerIn: parent; name: player.paused ? "play" : "pause"; size: 11; color: Theme.ink1 }
                    MouseArea {
                        id: miniMa
                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: function(m) { m.accepted = true; player.togglePause() }
                    }
                }
            }
        }

        // Scrollable real Remote Sources & Folder Bookmarks (ColumnLayout fillHeight -> ZERO 600px overlap!)
        Flickable {
            visible: !sidebar.collapsed
            Layout.fillWidth: true
            Layout.fillHeight: true
            contentWidth: width
            contentHeight: secCol.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            clip: true

            Column {
                id: secCol
                width: parent.width
                spacing: 14

                // 网络共享 (real status dot — green ONLY when actually reachable!)
                Column {
                    width: parent.width; spacing: 3

                    Item {
                        width: parent.width; height: 22
                        Text { anchors.left: parent.left; anchors.leftMargin: 12; anchors.verticalCenter: parent.verticalCenter; text: "网络共享"; color: Theme.ink3; font.pixelSize: 11 }
                        Text {
                            anchors.right: parent.right; anchors.rightMargin: 10; anchors.verticalCenter: parent.verticalCenter
                            text: "+ 管理"; color: Theme.ink3; font.pixelSize: 11
                            MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: sidebar.routeSelected("servers") }
                        }
                    }

                    Text {
                        visible: hub.sources.length === 0
                        text: "暂无共享源，点此添加"
                        color: Theme.ink3; font.pixelSize: 12; leftPadding: 12; topPadding: 4
                        MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: sidebar.routeSelected("servers") }
                    }

                    Repeater {
                        model: hub.sources
                        Rectangle {
                            required property var modelData
                            width: parent.width; height: 32; radius: Theme.radiusNav
                            color: rsMa.containsMouse ? Theme.bgControl : "transparent"

                            Row {
                                anchors.left: parent.left; anchors.leftMargin: 12
                                anchors.right: parent.right; anchors.rightMargin: 26
                                anchors.verticalCenter: parent.verticalCenter; spacing: 8
                                Rectangle {
                                    width: 16; height: 16; radius: 4
                                    color: modelData.protocol === "jellyfin" ? "#307c3aed"
                                         : modelData.protocol === "emby" ? "#3016a34a"
                                         : "#300ea5e9"
                                    anchors.verticalCenter: parent.verticalCenter
                                    Text { anchors.centerIn: parent; text: (modelData.protocol || "W").slice(0, 1).toUpperCase(); color: Theme.ink1; font.pixelSize: 9; font.weight: Font.Bold }
                                }
                                Text { text: modelData.name; color: Theme.ink2; font.pixelSize: 13; width: Math.max(40, parent.width - 24); elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter }
                            }
                            Rectangle {
                                anchors.right: parent.right; anchors.rightMargin: 12; anchors.verticalCenter: parent.verticalCenter
                                width: 6; height: 6; radius: 3
                                color: modelData.online ? Theme.badgeOk : Theme.badgeWarn
                            }
                            MouseArea {
                                id: rsMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    sidebar.routeSelected("servers")
                                    hub.browseRemoteSource(modelData.id, "")
                                }
                            }
                        }
                    }
                }

                // 文件夹收藏 (with real delete button on hover!)
                Column {
                    width: parent.width; spacing: 3

                    Text { text: "文件夹收藏"; color: Theme.ink3; font.pixelSize: 11; leftPadding: 12; bottomPadding: 2 }

                    Text {
                        visible: hub.folderBookmarks.length === 0
                        text: "扫描任意文件夹后自动收藏"
                        color: Theme.ink3; font.pixelSize: 12; leftPadding: 12; topPadding: 4
                    }

                    Repeater {
                        model: hub.folderBookmarks
                        Rectangle {
                            id: fbRow
                            required property var modelData
                            readonly property bool sel: sidebar.currentRoute === "library" && sidebar.activeFolderFilter === modelData.path
                            width: parent.width; height: 32; radius: Theme.radiusNav
                            color: fbRow.sel ? Theme.bgRaised : (fbMa.containsMouse || delFbMa.containsMouse ? Theme.bgControl : "transparent")
                            border.width: fbRow.sel ? 1 : 0; border.color: Theme.borderSubtle

                            MouseArea {
                                id: fbMa
                                anchors.fill: parent; z: 0; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    sidebar.routeSelected("library")
                                    sidebar.folderSelected(modelData.path)
                                }
                            }

                            Row {
                                anchors.left: parent.left; anchors.leftMargin: 12
                                anchors.right: parent.right; anchors.rightMargin: 34
                                anchors.verticalCenter: parent.verticalCenter; spacing: 8; z: 1
                                VectorIcon { name: "folder"; size: 14; color: fbRow.sel ? Theme.ink1 : Theme.ink3; anchors.verticalCenter: parent.verticalCenter }
                                Text { text: modelData.name; color: fbRow.sel ? Theme.ink1 : Theme.ink2; font.pixelSize: 13; width: Math.max(40, parent.width - 22); elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter }
                            }

                            Text {
                                visible: !(fbMa.containsMouse || delFbMa.containsMouse)
                                anchors.right: parent.right; anchors.rightMargin: 12; anchors.verticalCenter: parent.verticalCenter; z: 1
                                text: "" + (modelData.itemCount || 0); color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                            }

                            Rectangle {
                                visible: fbMa.containsMouse || delFbMa.containsMouse
                                z: 5
                                anchors.right: parent.right; anchors.rightMargin: 6; anchors.verticalCenter: parent.verticalCenter
                                width: 22; height: 22; radius: 6
                                color: delFbMa.containsMouse ? "#30dc2626" : "transparent"
                                VectorIcon { anchors.centerIn: parent; name: "trash"; size: 12; color: delFbMa.containsMouse ? "#ef4444" : Theme.ink3 }
                                MouseArea {
                                    id: delFbMa
                                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onClicked: function(m) {
                                        m.accepted = true
                                        sidebar.removeFolderRequested(modelData.path, modelData.name)
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        Item {
            visible: sidebar.collapsed
            Layout.fillHeight: true
        }
    }

    // Bottom Pinned Settings + Hardware Badge
    Column {
        id: bottomPinned
        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
        anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.bottomMargin: 12
        spacing: 8

        Rectangle {
            id: settingsBtn
            readonly property bool isSettings: sidebar.currentRoute === "settings"
            width: parent.width; height: 36; radius: Theme.radiusNav
            color: settingsBtn.isSettings ? Theme.bgRaised : (setMa.containsMouse ? Theme.bgControl : "transparent")
            border.width: settingsBtn.activeFocus ? 1.5 : (settingsBtn.isSettings ? 1 : 0)
            border.color: settingsBtn.activeFocus ? Theme.accent : Theme.borderSubtle
            activeFocusOnTab: true
            Accessible.role: Accessible.Button
            Accessible.name: "设置"
            Keys.onReturnPressed: sidebar.routeSelected("settings")
            Keys.onSpacePressed: sidebar.routeSelected("settings")
            scale: (setMa.pressed && !Theme.reducedMotion) ? 0.985 : 1.0
            Behavior on color { ColorAnimation { duration: Theme.durFast } }
            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }

            Row {
                anchors.left: parent.left; anchors.leftMargin: 12; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                VectorIcon { name: "settings"; size: 15; color: settingsBtn.isSettings ? Theme.ink1 : Theme.ink2; anchors.verticalCenter: parent.verticalCenter }
                Text {
                    visible: !sidebar.collapsed
                    text: "设置"
                    color: settingsBtn.isSettings ? Theme.ink1 : Theme.ink2
                    font.pixelSize: 13; font.weight: settingsBtn.isSettings ? Font.DemiBold : Font.Normal
                    anchors.verticalCenter: parent.verticalCenter
                }
            }
            MouseArea {
                id: setMa
                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                onClicked: sidebar.routeSelected("settings")
            }
        }

        Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

        Item {
            width: parent.width; height: 36
            Row {
                anchors.left: parent.left; anchors.leftMargin: 6; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                Rectangle {
                    width: 28; height: 28; radius: 14; color: Theme.accent; anchors.verticalCenter: parent.verticalCenter
                    Text { anchors.centerIn: parent; text: "L"; color: Theme.accentFg; font.pixelSize: 12; font.weight: Font.Bold }
                }
                Column {
                    visible: !sidebar.collapsed
                    anchors.verticalCenter: parent.verticalCenter; spacing: 1
                    Text { text: "Luma Theater"; color: Theme.ink1; font.pixelSize: 12; font.weight: Font.DemiBold }
                    Text {
                        text: {
                            var gpu = vulkan.primaryGpuName || ""
                            if (gpu.length === 0 || gpu.indexOf("按需探测") >= 0 || gpu.indexOf("待机") >= 0) {
                                return (desktop.isWayland ? "Wayland HDR" : desktop.displayServer) + " · PipeWire"
                            }
                            return gpu.replace("NVIDIA GeForce ", "")
                        }
                        color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 10; width: 144; elide: Text.ElideRight
                    }
                }
            }
        }
    }
}
