import QtQuick
import QtQuick.Window

// LumaCinema v0.4 — Floating Cinema Atelier Top Navigation Bar (52px)
// Replaces the 226px SaaS admin sidebar with a calm, full-bleed floating header:
// - Transparent dark scrim with crisp white ink while floating over the Full-Bleed Cinema Stage
// - Smoothly adapts to translucent Darkroom Charcoal / Ivory Paper when scrolled or on secondary routes
// - 960x600 safe spacing with zero overlaps
Item {
    id: bar
    height: 52

    property string currentRoute: "library"
    property string activeFilter: "all"
    property string searchText: ""
    property bool overDarkHero: false
    property var targetWindow: null
    property bool searchDropOpen: false
    property var recentQueries: []

    readonly property bool lightInk: bar.overDarkHero || Theme.darkMode
    readonly property color navInk1: bar.overDarkHero ? "#f5f4f0" : Theme.ink1
    readonly property color navInk2: bar.overDarkHero ? "#b8bcc4" : Theme.ink2
    readonly property color navInk3: bar.overDarkHero ? "#868b96" : Theme.ink3

    signal routeSelected(string route)
    signal searchSubmitted(string query)
    signal filterPicked(string filterId)
    signal openFileRequested()
    signal openUrlRequested()
    signal quickPlayMedia(var item)
    signal quickPlayChannel(var channel)
    signal quickJumpDialogue(var hit)
    signal commandTriggered(string cmdId)

    onCurrentRouteChanged: {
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

    // Full-window invisible dismiss backdrop while SearchDropdown is open
    Item {
        visible: bar.searchDropOpen
        z: 45
        x: 0; y: 0
        width: bar.width
        height: bar.parent ? bar.parent.height : 900
        MouseArea {
            anchors.fill: parent
            onClicked: {
                bar.searchDropOpen = false
                searchInput.focus = false
            }
        }
    }

    // Adaptive Header Backdrop: smooth crossfade between Hero scrim and scrolled darkroom/ivory bar
    Rectangle {
        anchors.fill: parent
        opacity: bar.overDarkHero ? 1.0 : 0.0
        visible: opacity > 0.01
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutQuint } }
        gradient: Gradient {
            GradientStop { position: 0.0; color: "#c807080a" }
            GradientStop { position: 0.65; color: "#6407080a" }
            GradientStop { position: 1.0; color: "#0007080a" }
        }
    }

    Rectangle {
        anchors.fill: parent
        opacity: bar.overDarkHero ? 0.0 : 1.0
        visible: opacity > 0.01
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutQuint } }
        color: Theme.darkMode ? "#eb090a0c" : "#f0f4f2ed"
        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
            height: 1
            color: Theme.borderSubtle
        }
    }

    // Drag & double-click maximize area on empty bar space
    MouseArea {
        anchors.fill: parent
        onPressed: if (bar.targetWindow) bar.targetWindow.startSystemMove()
        onDoubleClicked: {
            if (!bar.targetWindow) return
            if (bar.targetWindow.visibility === Window.Maximized) bar.targetWindow.showNormal()
            else bar.targetWindow.showMaximized()
        }
    }

    // Left Cluster: Minimalist Optical Aperture Brand + 4 Primary Routes
    Row {
        id: leftNavCluster
        anchors.left: parent.left
        anchors.leftMargin: 20
        anchors.verticalCenter: parent.verticalCenter
        spacing: 20

        // Flat optical brand mark (zero glow, zero gradient)
        Item {
            width: brandRow.implicitWidth
            height: 32
            anchors.verticalCenter: parent.verticalCenter

            Row {
                id: brandRow
                anchors.centerIn: parent
                spacing: 8
                VectorIcon {
                    name: "aperture"
                    size: 18
                    color: bar.navInk1
                    anchors.verticalCenter: parent.verticalCenter
                }
                Text {
                    visible: bar.width >= 1060
                    text: "LumaCinema"
                    color: bar.navInk1
                    font.family: Theme.fontSans
                    font.pixelSize: 14
                    font.weight: Font.DemiBold
                    font.letterSpacing: -0.2
                    anchors.verticalCenter: parent.verticalCenter
                }
            }

            MouseArea {
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                onClicked: bar.routeSelected("library")
            }
        }

        // Primary 4 Routes: 放映厅 · 票夹 · 直播 · 媒体源
        Row {
            anchors.verticalCenter: parent.verticalCenter
            spacing: 4

            Repeater {
                model: [
                    { id: "library", label: "放映厅" },
                    { id: "tickets", label: "票夹" },
                    { id: "iptv",    label: "直播" },
                    { id: "servers", label: "媒体源" }
                ]

                Item {
                    id: navTab
                    required property var modelData
                    readonly property bool sel: bar.currentRoute === modelData.id
                    width: tabLbl.implicitWidth + 20
                    height: 32
                    activeFocusOnTab: true
                    Accessible.role: Accessible.PageTab
                    Accessible.name: modelData.label
                    Keys.onReturnPressed: bar.routeSelected(modelData.id)
                    Keys.onSpacePressed: bar.routeSelected(modelData.id)

                    Rectangle {
                        anchors.fill: parent
                        radius: 6
                        color: navTab.sel
                               ? (bar.overDarkHero ? "#20ffffff" : Theme.bgControl)
                               : (tabMa.containsMouse ? (bar.overDarkHero ? "#14ffffff" : Theme.bgControl) : "transparent")
                        border.width: navTab.activeFocus ? 1.5 : 0
                        border.color: Theme.borderFocus
                        scale: (tabMa.pressed && !Theme.reducedMotion) ? 0.97 : 1.0
                        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                        Behavior on color { ColorAnimation { duration: Theme.durFast } }
                    }

                    Text {
                        id: tabLbl
                        anchors.centerIn: parent
                        text: navTab.modelData.label
                        color: navTab.sel ? bar.navInk1 : (tabMa.containsMouse ? bar.navInk1 : bar.navInk2)
                        font.family: Theme.fontSans
                        font.pixelSize: 13
                        font.weight: navTab.sel ? Font.DemiBold : Font.Normal
                        Behavior on color { ColorAnimation { duration: Theme.durFast } }
                    }

                    // Quiet optical bottom indicator on active route
                    Rectangle {
                        visible: navTab.sel
                        anchors.bottom: parent.bottom
                        anchors.horizontalCenter: parent.horizontalCenter
                        width: tabLbl.implicitWidth * 0.72
                        height: 1.5
                        radius: 1
                        color: bar.overDarkHero ? "#ffffff" : Theme.accent
                    }

                    MouseArea {
                        id: tabMa
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: bar.routeSelected(navTab.modelData.id)
                    }
                }
            }
        }
    }

    // Right Cluster: Broadcast Projector Tally Lamp + Search + Quick Routes + Actions + Theme + Settings + Window Controls
    Row {
        id: rightCluster
        anchors.right: parent.right
        anchors.rightMargin: 12
        anchors.verticalCenter: parent.verticalCenter
        spacing: 4
        z: 55

        // Broadcast Projector Tally Lamp (physical optical LED + monospace hardware engraving)
        Rectangle {
            id: tallyLamp
            visible: bar.width >= 1040
            height: 26
            width: tallyRow.implicitWidth + 16
            radius: 6
            anchors.verticalCenter: parent.verticalCenter
            color: bar.overDarkHero ? "#2807080a" : (Theme.darkMode ? "#cc101216" : Theme.bgRaised)
            border.width: 1
            border.color: tallyMa.containsMouse
                          ? (bar.overDarkHero ? "#55ffffff" : Theme.borderFocus)
                          : (bar.overDarkHero ? "#24ffffff" : Theme.borderSubtle)

            readonly property bool isScanning: !!(hub && hub.scanning)
            readonly property bool isPlayingBg: !!(player && player.hasMedia && !player.paused)
            readonly property bool isHdrSignal: !!(player && player.hasMedia && player.hdrFormatTag && player.hdrFormatTag !== "SDR" && player.hdrFormatTag.length > 0)
            readonly property color ledColor: {
                if (isScanning) return "#f5a524"
                if (isPlayingBg && player.isAudioOnly) return "#34d399"
                if (isPlayingBg) return isHdrSignal ? "#f59e0b" : "#ef4444"
                if (displayColor && displayColor.detectedGamut === "display-p3") return "#34d399"
                return "#6b7280"
            }
            readonly property string plaqueText: {
                if (isScanning) return "SCANNING"
                if (player && player.hasMedia) {
                    if (player.isAudioOnly) return "LOSSLESS · PW"
                    var parts = []
                    var hdr = String(player.hdrFormatTag || "SDR")
                    parts.push(hdr === "Dolby Vision" ? "DV" : hdr)
                    var prim = (player.effectiveTargetPrimaries || "").toLowerCase()
                    if (prim.indexOf("p3") >= 0) parts.push("DP3")
                    else if (prim.indexOf("2020") >= 0) parts.push("BT2020")
                    else if (prim.indexOf("adobe") >= 0) parts.push("ADOBE")
                    else parts.push("709")
                    var fpsVal = Number((player.mediaInfo && player.mediaInfo.fps) ? player.mediaInfo.fps : 0)
                    if (fpsVal > 1.0) parts.push(fpsVal.toFixed(fpsVal % 1 > 0.05 ? 3 : 0))
                    return parts.join(" · ")
                }
                if (displayColor && displayColor.summaryTag && displayColor.summaryTag.length > 0) {
                    return displayColor.summaryTag
                }
                return "ATELIER"
            }

            // Recessed subtle top highlight
            Rectangle {
                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                anchors.leftMargin: 5; anchors.rightMargin: 5; anchors.topMargin: 1
                height: 1; color: "#1cffffff"
            }

            Row {
                id: tallyRow
                anchors.centerIn: parent
                spacing: 6

                // Optical physical LED dot with subtle halo
                Item {
                    width: 8; height: 8
                    anchors.verticalCenter: parent.verticalCenter
                    Rectangle {
                        anchors.centerIn: parent
                        width: 10; height: 10; radius: 5
                        color: tallyLamp.ledColor
                        opacity: (tallyLamp.isScanning || tallyLamp.isPlayingBg) ? 0.34 : 0.16
                        SequentialAnimation on opacity {
                            running: (tallyLamp.isScanning || tallyLamp.isPlayingBg) && !Theme.reducedMotion
                            loops: Animation.Infinite
                            NumberAnimation { from: 0.18; to: 0.45; duration: 900; easing.type: Easing.InOutSine }
                            NumberAnimation { from: 0.45; to: 0.18; duration: 900; easing.type: Easing.InOutSine }
                        }
                    }
                    Rectangle {
                        anchors.centerIn: parent
                        width: 5; height: 5; radius: 2.5
                        color: tallyLamp.ledColor
                    }
                }

                Text {
                    text: tallyLamp.plaqueText
                    color: bar.overDarkHero ? "#e6e8ec" : Theme.ink2
                    font.family: Theme.fontMono
                    font.pixelSize: 10
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.6
                    anchors.verticalCenter: parent.verticalCenter
                }
            }

            MouseArea {
                id: tallyMa
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: {
                    if (player && player.hasMedia) bar.routeSelected("player")
                    else bar.routeSelected("settings")
                }
            }
        }

        // Quiet Search Input Capsule + 0ms SearchDropdown
        Item {
            id: searchAnchor
            width: bar.width >= 1140 ? 204 : 136
            height: 30
            anchors.verticalCenter: parent.verticalCenter

            Rectangle {
                anchors.fill: parent
                radius: 8
                color: bar.overDarkHero ? "#24090a0c" : Theme.bgRaised
                border.width: 1
                border.color: searchInput.activeFocus
                              ? (bar.overDarkHero ? "#88ffffff" : Theme.accent)
                              : (bar.overDarkHero ? "#2effffff" : Theme.borderSubtle)
                Behavior on border.color { ColorAnimation { duration: Theme.durFast } }

                Row {
                    anchors.fill: parent
                    anchors.leftMargin: 10
                    anchors.rightMargin: 8
                    spacing: 6

                    VectorIcon { name: "search"; size: 13; color: bar.navInk3; anchors.verticalCenter: parent.verticalCenter }

                    TextInput {
                        id: searchInput
                        width: parent.width - (shortcutChip.visible ? 64 : 20)
                        anchors.verticalCenter: parent.verticalCenter
                        color: bar.navInk1
                        font.family: Theme.fontSans
                        font.pixelSize: 12
                        clip: true
                        onActiveFocusChanged: {
                            if (activeFocus) bar.searchDropOpen = true
                        }
                        onTextChanged: {
                            bar.searchText = text
                            searchDropdown.resetSelection()
                            searchDebounce.restart()
                        }
                        onAccepted: {
                            searchDebounce.stop()
                            if (bar.searchDropOpen && searchDropdown.activateSelected()) return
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
                            text: bar.currentRoute === "iptv" ? "搜索频道" : "搜索影片"
                            color: bar.navInk3
                            font.family: Theme.fontSans
                            font.pixelSize: 12
                            anchors.verticalCenter: parent.verticalCenter
                            elide: Text.ElideRight
                            width: parent.width
                        }
                    }

                    Rectangle {
                        id: shortcutChip
                        visible: searchAnchor.width >= 180
                        height: 18; width: 38; radius: 4
                        color: bar.overDarkHero ? "#22ffffff" : Theme.bgSunken
                        border.width: 1; border.color: bar.overDarkHero ? "#28ffffff" : Theme.borderSubtle
                        anchors.verticalCenter: parent.verticalCenter
                        Text { anchors.centerIn: parent; text: "Ctrl K"; color: bar.navInk3; font.family: Theme.fontMono; font.pixelSize: 9 }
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
                anchors.right: parent.right
                width: Math.min(bar.width - 32, 420)
                height: Math.min(410, Math.max(220, (bar.parent ? bar.parent.height : 600) - 88))
                z: 65
                onClosed: { bar.searchDropOpen = false; searchInput.focus = false }
                onPlayMedia: function(item) { bar.recordSearchQuery(bar.searchText); bar.quickPlayMedia(item) }
                onPlayChannel: function(ch) { bar.recordSearchQuery(bar.searchText); bar.quickPlayChannel(ch) }
                onJumpDialogue: function(hit) { bar.recordSearchQuery(bar.searchText); bar.quickJumpDialogue(hit) }
                onFilterPicked: function(f) { bar.filterPicked(f) }
                onCommandTriggered: function(cmdId) { bar.commandTriggered(cmdId) }
                onQueryPicked: function(q) {
                    searchInput.text = q
                    bar.searchSubmitted(q)
                }
            }
        }

        Item { width: 4; height: 1 }

        IconButton {
            iconName: "heart"; compact: true; onDarkSurface: bar.lightInk
            active: bar.currentRoute === "favorites"
            tooltip: "我的收藏"; tooltipBelow: true
            onClicked: bar.routeSelected("favorites")
        }
        IconButton {
            iconName: "history"; compact: true; onDarkSurface: bar.lightInk
            active: bar.currentRoute === "history"
            tooltip: "播放记录"; tooltipBelow: true
            onClicked: bar.routeSelected("history")
        }
        IconButton {
            iconName: "folder"; compact: true; onDarkSurface: bar.lightInk
            tooltip: "打开本地影片"; shortcutHint: "Ctrl O"; tooltipBelow: true
            onClicked: bar.openFileRequested()
        }
        IconButton {
            iconName: "link"; compact: true; onDarkSurface: bar.lightInk
            tooltip: "打开网络流"; shortcutHint: "Ctrl U"; tooltipBelow: true
            onClicked: bar.openUrlRequested()
        }
        IconButton {
            iconName: Theme.darkMode ? "sun" : "moon"
            compact: true; onDarkSurface: bar.lightInk
            tooltip: Theme.darkMode ? "切换暖纸浅色" : "切换暗房深色"
            tooltipBelow: true
            onClicked: {
                var next = Theme.darkMode ? "light" : "dark"
                Theme.applyThemePreference(next, desktop.systemDark)
                hub.setSetting("themePreference", next)
                hub.setSetting("darkMode", Theme.darkMode ? "1" : "0")
            }
        }
        IconButton {
            iconName: "settings"; compact: true; onDarkSurface: bar.lightInk
            active: bar.currentRoute === "settings"
            tooltip: "偏好设置"; tooltipBelow: true
            onClicked: bar.routeSelected("settings")
        }

        Rectangle {
            width: 1; height: 14
            color: bar.overDarkHero ? "#2cffffff" : Theme.borderSubtle
            anchors.verticalCenter: parent.verticalCenter
        }

        IconButton { iconName: "minimize"; compact: true; onDarkSurface: bar.lightInk; tooltip: "最小化"; tooltipBelow: true; onClicked: if (bar.targetWindow) bar.targetWindow.showMinimized() }
        IconButton {
            iconName: "maximize"; compact: true; onDarkSurface: bar.lightInk
            tooltip: "最大化 / 还原"; tooltipBelow: true
            onClicked: {
                if (!bar.targetWindow) return
                if (bar.targetWindow.visibility === Window.Maximized) bar.targetWindow.showNormal()
                else bar.targetWindow.showMaximized()
            }
        }
        IconButton { iconName: "close"; compact: true; onDarkSurface: bar.lightInk; tooltip: "关闭窗口"; tooltipBelow: true; onClicked: if (bar.targetWindow) bar.targetWindow.close() }
    }
}
