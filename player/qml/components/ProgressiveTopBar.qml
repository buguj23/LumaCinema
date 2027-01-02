pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema
import QtQuick.Window

// LumaCinema v0.4 — Floating Cinema Atelier Top Navigation Bar (52px)
// Replaces the 226px SaaS admin sidebar with a calm, full-bleed floating header:
// - Transparent dark scrim with crisp white ink while floating over the Full-Bleed Cinema Stage
// - Smoothly adapts to matte Darkroom Charcoal / Ivory Paper when scrolled or on secondary routes
// - 960x600 safe spacing with zero overlaps
Item {
    id: bar
    height: 52

    property string currentRoute: "library"
    property string activeFilter: "all"
    property string searchText: ""
    property bool overDarkHero: false
    property var targetWindow: null
    // When true, the compositor / WM draws native window decorations (rounded corners, shadow,
    // min/max/close), so we suppress duplicate custom window controls and drag overlay.
    property bool nativeWindowFrame: false
    property bool searchDropOpen: false
    property bool searchDropInstantOpen: false
    readonly property var searchDropdownItem: searchDropdownLoader.item
    property bool customBackdropEnabled: false
    property color customBackdropColor: "#11181b"
    property bool showThemeToggle: true
    property var recentQueries: []
    property real ticketTabPulse: 0.0

    function walletTabCenterX() {
        var tab = (navRepeater.count > 1) ? navRepeater.itemAt(1) : null
        if (!tab) return 218
        var pt = tab.mapToItem(bar, tab.width * 0.5, tab.height * 0.5)
        return pt.x
    }

    function flashTicketTab() {
        if (!Theme.reducedMotion) ticketPulseAnim.restart()
    }

    SequentialAnimation {
        id: ticketPulseAnim
        NumberAnimation { target: bar; property: "ticketTabPulse"; from: 0.0; to: 1.0; duration: 180; easing.type: Easing.OutCubic }
        NumberAnimation { target: bar; property: "ticketTabPulse"; from: 1.0; to: 0.0; duration: 480; easing.type: Easing.OutQuint }
    }

    readonly property bool lightInk: bar.overDarkHero || Theme.darkMode
    readonly property color navInk1: bar.overDarkHero ? "#f5f4f0" : Theme.onSurface
    readonly property color navInk2: bar.overDarkHero ? "#b8bcc4" : Theme.onSurfaceVariant
    readonly property color navInk3: bar.overDarkHero ? "#868b96" : Theme.onSurfaceVariant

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

    onSearchDropOpenChanged: {
        if (!searchDropOpen) {
            searchDropInstantOpen = false
            Hub.clearSearchResults()
            Hub.clearDialogueHits()
        }
    }

    function focusSearchInput() {
        searchDropInstantOpen = true
        searchInput.forceActiveFocus()
        searchDropOpen = true
    }

    function closeSearch() {
        searchDebounce.stop()
        searchDropOpen = false
        searchInput.focus = false
    }

    function clearSearch() {
        searchDebounce.stop()
        if (searchInput.text.length > 0) {
            searchInput.text = ""
        } else {
            bar.searchText = ""
            Hub.clearSearchResults()
            Hub.clearDialogueHits()
            bar.searchSubmitted("")
        }
        searchDropOpen = false
        searchInput.focus = false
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
        interval: 280
        onTriggered: {
            var q = searchInput.text
            if (bar.searchDropOpen && bar.searchDropdownItem) {
                bar.searchDropdownItem.runServerSearch(q)
            }
            if (bar.currentRoute === "library" || bar.currentRoute === "iptv") {
                bar.searchSubmitted(q)
            }
        }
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

    // Hero-mode top-down fading scrim for WCAG AA legibility over full-bleed poster
    // (Strictly matte gradient — zero ShaderEffectSource, MultiEffect, or full-width hairline bar)
    Rectangle {
        anchors.fill: parent
        opacity: bar.overDarkHero ? 1.0 : 0.0
        visible: opacity > 0.01
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutQuint } }
        gradient: Gradient {
            GradientStop { position: 0.0; color: "#a807080a" }
            GradientStop { position: 0.65; color: "#5807080a" }
            GradientStop { position: 1.0; color: "#0007080a" }
        }
    }

    readonly property color capsuleSurface: bar.overDarkHero
                                            ? (Theme.blurDisabled ? Theme.theaterGlassSolid : "#d80c0e13")
                                            : (bar.customBackdropEnabled
                                               ? bar.customBackdropColor
                                               : Theme.surfaceContainerHigh)
    readonly property color capsuleBorder: bar.overDarkHero
                                           ? "#2effffff"
                                           : Qt.rgba(Theme.outlineVariant.r, Theme.outlineVariant.g, Theme.outlineVariant.b, Theme.darkMode ? 0.42 : 0.48)

    // Drag & double-click maximize area on empty bar space (frameless mode only)
    MouseArea {
        anchors.fill: parent
        enabled: !bar.nativeWindowFrame
        onPressed: if (bar.targetWindow) bar.targetWindow.startSystemMove()
        onDoubleClicked: {
            if (!bar.targetWindow) return
            if (bar.targetWindow.visibility === Window.Maximized) bar.targetWindow.showNormal()
            else bar.targetWindow.showMaximized()
        }
    }

    // Left Floating Navigation Capsule: Optical Aperture Brand + 4 Primary Routes
    Rectangle {
        id: leftNavCapsule
        objectName: "topBarLeftCapsule"
        anchors.left: parent.left
        anchors.leftMargin: 14
        anchors.verticalCenter: parent.verticalCenter
        height: 38
        width: leftNavCluster.implicitWidth + 20
        radius: Theme.radiusCapsule
        color: bar.capsuleSurface
        border.width: 1
        border.color: bar.capsuleBorder
        Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
        Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }

        Row {
            id: leftNavCluster
            anchors.centerIn: parent
            spacing: bar.width >= 1060 ? 14 : 10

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

        // Primary 4 Routes: 放映厅 · 票夹 · 直播 · 媒体源 (with fluid spring-gliding capsule & optical bar)
        Item {
            id: navTabRail
            anchors.verticalCenter: parent.verticalCenter
            width: navTabRow.implicitWidth
            height: 32

            readonly property int activeTabIdx: {
                if (bar.currentRoute === "library") return 0
                if (bar.currentRoute === "tickets") return 1
                if (bar.currentRoute === "iptv") return 2
                if (bar.currentRoute === "servers") return 3
                return -1
            }
            readonly property Item activeTabItem: (activeTabIdx >= 0 && activeTabIdx < navRepeater.count)
                                                  ? navRepeater.itemAt(activeTabIdx) : null

            // Spring-gliding translucent pill behind active route (GPU-composited Translate + Scale)
            Rectangle {
                id: navGlidePill
                readonly property real baseWidth: 64
                readonly property real targetX: navTabRail.activeTabItem ? navTabRail.activeTabItem.x : 0
                readonly property real targetWidth: navTabRail.activeTabItem ? Math.max(16, navTabRail.activeTabItem.width) : baseWidth
                visible: navTabRail.activeTabItem !== null
                x: 0
                y: 2
                width: baseWidth
                height: 28
                radius: Theme.radiusCapsule
                color: bar.overDarkHero ? "#24ffffff" : Theme.primaryContainer
                border.width: 1
                border.color: bar.overDarkHero ? "#22ffffff" : Qt.rgba(Theme.outlineVariant.r, Theme.outlineVariant.g, Theme.outlineVariant.b, 0.45)
                Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }

                transform: [
                    Scale {
                        origin.x: 0
                        origin.y: 14
                        xScale: Math.max(0.25, navGlidePill.targetWidth / navGlidePill.baseWidth)
                        Behavior on xScale {
                            enabled: !Theme.reducedMotion
                            SpringAnimation { spring: Theme.springStiffness; damping: Theme.springDamping; epsilon: 0.002 }
                        }
                    },
                    Translate {
                        x: navGlidePill.targetX
                        Behavior on x {
                            enabled: !Theme.reducedMotion
                            SpringAnimation { spring: Theme.springStiffness; damping: Theme.springDamping; epsilon: Theme.springEpsilon }
                        }
                    }
                ]
            }

            Row {
                id: navTabRow
                anchors.fill: parent
                spacing: 2

                Repeater {
                    id: navRepeater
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
                        width: tabLbl.implicitWidth + 18
                        height: 32
                        activeFocusOnTab: true
                        Accessible.role: Accessible.PageTab
                        Accessible.name: modelData.label
                        Keys.onReturnPressed: bar.routeSelected(modelData.id)
                        Keys.onSpacePressed: bar.routeSelected(modelData.id)

                        Rectangle {
                            anchors.fill: parent
                            anchors.topMargin: 2
                            anchors.bottomMargin: 2
                            radius: Theme.radiusCapsule
                            color: (!navTab.sel && tabMa.containsMouse)
                                   ? (bar.overDarkHero ? "#14ffffff" : Theme.bgControl) : "transparent"
                            border.width: navTab.activeFocus ? 1.5 : (navTab.modelData.id === "tickets" && bar.ticketTabPulse > 0.02 ? 1.5 : 0)
                            border.color: (navTab.modelData.id === "tickets" && bar.ticketTabPulse > 0.02)
                                          ? Qt.rgba(0.95, 0.82, 0.52, bar.ticketTabPulse)
                                          : Theme.uiAccent
                            scale: (tabMa.pressed && !Theme.reducedMotion)
                                   ? 0.96
                                   : ((navTab.modelData.id === "tickets" && bar.ticketTabPulse > 0.02) ? (1.0 + bar.ticketTabPulse * 0.06) : 1.0)
                            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                            Behavior on color { ColorAnimation { duration: Theme.durFast } }
                        }

                        Text {
                            id: tabLbl
                            anchors.centerIn: parent
                            text: navTab.modelData.label
                            color: navTab.sel
                                   ? (bar.overDarkHero ? bar.navInk1 : Theme.onPrimaryContainer)
                                   : (tabMa.containsMouse ? bar.navInk1 : bar.navInk2)
                            font.family: Theme.fontSans
                            font.pixelSize: 13
                            font.weight: navTab.sel ? Font.DemiBold : Font.Normal
                            Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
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
        }
    }

    // Right Floating Utility Capsule: Search + Quick Actions + Theme + Settings + Window Controls
    Rectangle {
        id: rightUtilityCapsule
        objectName: "topBarRightCapsule"
        anchors.right: parent.right
        anchors.rightMargin: 14
        anchors.verticalCenter: parent.verticalCenter
        height: 38
        width: rightCluster.implicitWidth + 14
        radius: Theme.radiusCapsule
        color: bar.capsuleSurface
        border.width: 1
        border.color: bar.capsuleBorder
        z: 55
        Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
        Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }

        Row {
            id: rightCluster
            anchors.centerIn: parent
            spacing: 2

            // Quiet Search Input Capsule + 0ms SearchDropdown
            Item {
                id: searchAnchor
                width: bar.width >= 1140 ? 196 : 124
                height: 28
                anchors.verticalCenter: parent.verticalCenter

                Rectangle {
                    anchors.fill: parent
                    radius: Theme.radiusCapsule
                    color: bar.overDarkHero ? "#24ffffff" : Theme.surfaceContainerLow
                    border.width: 1
                    border.color: searchInput.activeFocus
                                  ? (bar.overDarkHero ? "#88ffffff" : Theme.accent)
                                  : (bar.overDarkHero ? "#24ffffff" : Qt.rgba(Theme.outlineVariant.r, Theme.outlineVariant.g, Theme.outlineVariant.b, 0.50))
                    Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }

                Row {
                    anchors.fill: parent
                    anchors.leftMargin: 10
                    anchors.rightMargin: 8
                    spacing: 6

                    VectorIcon { name: "search"; size: 13; color: bar.navInk3; anchors.verticalCenter: parent.verticalCenter }

                    TextInput {
                        id: searchInput
                        width: parent.width - (clearSearchBtn.visible ? 42 : (shortcutChip.visible ? 64 : 20))
                        anchors.verticalCenter: parent.verticalCenter
                        color: bar.navInk1
                        font.family: Theme.fontSans
                        font.pixelSize: 12
                        clip: true
                        activeFocusOnTab: true
                        Accessible.role: Accessible.EditableText
                        Accessible.name: bar.currentRoute === "iptv" ? "搜索频道" : "全局搜索"
                        onActiveFocusChanged: {
                            if (activeFocus) bar.searchDropOpen = true
                        }
                        onTextChanged: {
                            bar.searchText = text
                            if (bar.searchDropdownItem) bar.searchDropdownItem.resetSelection()
                            if (text.trim().length === 0) {
                                searchDebounce.stop()
                                Hub.clearSearchResults()
                                Hub.clearDialogueHits()
                                if (bar.currentRoute === "library" || bar.currentRoute === "iptv") {
                                    bar.searchSubmitted("")
                                }
                            } else {
                                searchDebounce.restart()
                            }
                        }
                        onAccepted: {
                            searchDebounce.stop()
                            if (bar.searchDropOpen && bar.searchDropdownItem && bar.searchDropdownItem.activateSelected()) return
                            bar.recordSearchQuery(text)
                            bar.searchSubmitted(text)
                            bar.searchDropOpen = false
                        }
                        Keys.onDownPressed: function(ev) {
                            ev.accepted = true
                            if (!bar.searchDropOpen) {
                                bar.searchDropInstantOpen = true
                                bar.searchDropOpen = true
                            }
                            if (bar.searchDropdownItem) bar.searchDropdownItem.moveSelection(1)
                        }
                        Keys.onUpPressed: function(ev) {
                            ev.accepted = true
                            if (!bar.searchDropOpen) {
                                bar.searchDropInstantOpen = true
                                bar.searchDropOpen = true
                            }
                            if (bar.searchDropdownItem) bar.searchDropdownItem.moveSelection(-1)
                        }
                        Keys.onEscapePressed: function(ev) {
                            ev.accepted = true
                            if (bar.searchDropOpen) {
                                bar.searchDropOpen = false
                                searchInput.focus = false
                            } else if (searchInput.text.length > 0) {
                                bar.clearSearch()
                            } else {
                                searchInput.focus = false
                            }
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

                    Item {
                        id: clearSearchBtn
                        visible: searchInput.text.length > 0
                        width: 18; height: 18
                        anchors.verticalCenter: parent.verticalCenter
                        Rectangle {
                            anchors.fill: parent
                            radius: 9
                            color: clearSearchMa.containsMouse
                                   ? (bar.overDarkHero ? "#38ffffff" : Theme.bgControlHover)
                                   : "transparent"
                        }
                        VectorIcon { anchors.centerIn: parent; name: "close"; size: 10; color: bar.navInk2 }
                        MouseArea {
                            id: clearSearchMa
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: bar.clearSearch()
                        }
                    }

                    Rectangle {
                        id: shortcutChip
                        visible: !clearSearchBtn.visible && searchAnchor.width >= 180
                        height: 18; width: 38; radius: 4
                        color: bar.overDarkHero ? "#22ffffff" : Theme.surfaceContainerHighest
                        border.width: 1; border.color: bar.overDarkHero ? "#28ffffff" : Qt.rgba(Theme.outlineVariant.r, Theme.outlineVariant.g, Theme.outlineVariant.b, 0.45)
                        anchors.verticalCenter: parent.verticalCenter
                        Text { anchors.centerIn: parent; text: "Ctrl K"; color: bar.navInk3; font.family: Theme.fontMono; font.pixelSize: 9 }
                    }
                }
            }

            Loader {
                id: searchDropdownLoader
                active: bar.searchDropOpen
                anchors.top: parent.bottom
                anchors.topMargin: 8
                anchors.right: parent.right
                width: Math.min(bar.width - 32, 420)
                height: Math.min(410, Math.max(220, (bar.parent ? bar.parent.height : 600) - 88))
                z: 65
                sourceComponent: SearchDropdown {
                    open: bar.searchDropOpen
                    instantOpen: bar.searchDropInstantOpen
                    query: bar.searchText
                    recentQueries: bar.recentQueries
                    onClosed: { bar.searchDropOpen = false; searchInput.focus = false }
                    onPlayMedia: function(item) { bar.recordSearchQuery(bar.searchText); bar.quickPlayMedia(item) }
                    onPlayChannel: function(ch) { bar.recordSearchQuery(bar.searchText); bar.quickPlayChannel(ch) }
                    onJumpDialogue: function(hit) { bar.recordSearchQuery(bar.searchText); bar.quickJumpDialogue(hit) }
                    onFilterPicked: function(f) { bar.filterPicked(f) }
                    onCommandTriggered: function(cmdId) { bar.commandTriggered(cmdId) }
                    onQueryPicked: function(q) {
                        searchDebounce.stop()
                        searchInput.text = q
                        bar.recordSearchQuery(q)
                        bar.searchSubmitted(q)
                        bar.searchDropOpen = false
                        searchInput.focus = false
                    }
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
            id: themeToggleBtn
            visible: bar.showThemeToggle
            iconName: Theme.darkMode ? "sun" : "moon"
            compact: true; onDarkSurface: bar.lightInk
            tooltip: Theme.darkMode ? "切换暖纸浅色" : "切换暗房深色"
            tooltipBelow: true
            onClicked: {
                var next = Theme.darkMode ? "light" : "dark"
                Theme.applyThemePreference(next, Desktop.systemDark)
                Hub.setSetting("themePreference", next)
                Hub.setSetting("darkMode", Theme.darkMode ? "1" : "0")
            }
        }
        IconButton {
            iconName: "settings"; compact: true; onDarkSurface: bar.lightInk
            active: bar.currentRoute === "settings"
            tooltip: "偏好设置"; tooltipBelow: true
            onClicked: bar.routeSelected("settings")
        }

        Rectangle {
            visible: !bar.nativeWindowFrame
            width: 1; height: 14
            color: bar.overDarkHero ? "#2cffffff" : Qt.rgba(Theme.outlineVariant.r, Theme.outlineVariant.g, Theme.outlineVariant.b, 0.45)
            anchors.verticalCenter: parent.verticalCenter
        }

        IconButton { visible: !bar.nativeWindowFrame; iconName: "minimize"; compact: true; onDarkSurface: bar.lightInk; tooltip: "最小化"; tooltipBelow: true; onClicked: if (bar.targetWindow) bar.targetWindow.showMinimized() }
        IconButton {
            visible: !bar.nativeWindowFrame
            iconName: "maximize"; compact: true; onDarkSurface: bar.lightInk
            tooltip: "最大化 / 还原"; tooltipBelow: true
            onClicked: {
                if (!bar.targetWindow) return
                if (bar.targetWindow.visibility === Window.Maximized) bar.targetWindow.showNormal()
                else bar.targetWindow.showMaximized()
            }
        }
        IconButton { visible: !bar.nativeWindowFrame; iconName: "close"; compact: true; onDarkSurface: bar.lightInk; tooltip: "关闭窗口"; tooltipBelow: true; onClicked: if (bar.targetWindow) bar.targetWindow.close() }
        }
    }
}
