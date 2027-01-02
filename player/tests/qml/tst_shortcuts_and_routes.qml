import QtQuick
import QtTest
import LumaCinema

Item {
    id: root
    width: 480
    height: 360

    Item { id: host; anchors.fill: parent; visible: true }

    // Behavioral harness mirroring Main.qml's P1-05, P1-08, and P2-04 shortcut & route-cache contracts
    Component {
        id: shellHarnessComp
        Item {
            id: shell
            width: 480; height: 360
            property string currentRoute: "player"
            property bool playing: true
            property bool playerSearchOpen: false
            property string activeDrawer: ""
            property int togglePauseCalls: 0
            property int seekForwardCalls: 0
            property int btnClicks: 0
            property string segValue: "all"
            property var warmSecondaryRoutes: []
            property var evictedRoutes: []
            property int historyCacheCount: 0
            property int historySyncCalls: 0
            property double lastHistoryRefreshMs: 0
            property string savedHistoryStatus: "all"
            property string savedHistorySearch: ""
            property alias actionBtn: actBtn
            property alias segCtrl: segCtrlItem
            property alias searchInput: overlayInput

            readonly property bool focusOnInteractive: {
                var f = Window.activeFocusItem
                if (!f) return false
                return !!(f.isInteractiveButton || f.isInteractiveControl)
            }
            readonly property bool playerOverlayOpen: currentRoute === "player" && activeDrawer !== ""
            readonly property bool anyModalOpen: playerSearchOpen

            function touchWarmRoute(route) {
                if (route !== "history" && route !== "favorites" && route !== "tickets"
                        && route !== "servers" && route !== "iptv" && route !== "settings") {
                    return
                }
                var prev = warmSecondaryRoutes
                var next = [route]
                for (var i = 0; i < prev.length; ++i) {
                    if (prev[i] !== route && next.length < 2) {
                        next.push(prev[i])
                    }
                }
                var newlyEvicted = []
                for (var j = 0; j < prev.length; ++j) {
                    if (next.indexOf(prev[j]) < 0) {
                        newlyEvicted.push(prev[j])
                        if (prev[j] === "history") {
                            lastHistoryRefreshMs = 0
                            historyCacheCount = 0
                        }
                    }
                }
                if (newlyEvicted.length > 0) {
                    evictedRoutes = evictedRoutes.concat(newlyEvicted)
                }
                warmSecondaryRoutes = next
            }
            function isRouteWarm(route) {
                return currentRoute === route || warmSecondaryRoutes.indexOf(route) >= 0
            }
            function switchRoute(route) {
                currentRoute = route
                touchWarmRoute(route)
                if (route === "history") {
                    var nowMs = Date.now()
                    if (!(lastHistoryRefreshMs > 0 && historyCacheCount > 0 && (nowMs - lastHistoryRefreshMs) < 5000)) {
                        lastHistoryRefreshMs = nowMs
                        historyCacheCount = 3
                        historySyncCalls++
                    }
                }
            }

            // Global Ctrl+K (P1-05): opens playerSearchOverlay in-place WITHOUT switching route or pausing!
            function handleCtrlK() {
                if (currentRoute === "player") {
                    playerSearchOpen = true
                    overlayInput.forceActiveFocus()
                }
            }

            function handleEscape() {
                if (playerSearchOpen) {
                    playerSearchOpen = false
                    shell.forceActiveFocus()
                    return true
                }
                if (activeDrawer !== "") {
                    activeDrawer = ""
                    shell.forceActiveFocus()
                    return true
                }
                return false
            }

            function handleGlobalSpace() {
                if (anyModalOpen || playerOverlayOpen || focusOnInteractive) return
                togglePauseCalls++
                playing = !playing
            }

            function handleGlobalRight() {
                if (anyModalOpen || playerOverlayOpen || focusOnInteractive) return
                seekForwardCalls++
            }

            Keys.onPressed: function(event) {
                if ((event.modifiers & Qt.ControlModifier) && event.key === Qt.Key_K) {
                    handleCtrlK()
                    event.accepted = true
                } else if (event.key === Qt.Key_Escape) {
                    event.accepted = handleEscape()
                } else if (event.key === Qt.Key_Space) {
                    handleGlobalSpace()
                    event.accepted = true
                } else if (event.key === Qt.Key_Right) {
                    handleGlobalRight()
                    event.accepted = true
                }
            }

            IconButton {
                id: actBtn
                x: 12; y: 12
                label: "画质"
                onClicked: shell.btnClicks++
            }

            SegmentedControl {
                id: segCtrlItem
                x: 12; y: 56
                width: 240; height: 32
                currentValue: shell.segValue
                options: [
                    { value: "all", label: "全部" },
                    { value: "watching", label: "未看完" },
                    { value: "finished", label: "已看完" }
                ]
                onSelected: function(v) { shell.segValue = v }
            }

            TextInput {
                id: overlayInput
                x: 12; y: 110; width: 200; height: 24
                visible: shell.playerSearchOpen
            }
        }
    }

    TestCase {
        name: "ShortcutsAndRoutes"
        when: windowShown

        function test_ctrl_k_on_player_opens_overlay_without_pausing_or_route_switch() {
            const s = createTemporaryObject(shellHarnessComp, host)
            verify(s !== null)
            s.forceActiveFocus()
            keyClick(Qt.Key_K, Qt.ControlModifier)
            compare(s.currentRoute, "player")
            compare(s.playing, true)
            compare(s.playerSearchOpen, true)
            compare(s.togglePauseCalls, 0)
        }

        function test_escape_closes_search_overlay_and_restores_focus() {
            const s = createTemporaryObject(shellHarnessComp, host)
            s.forceActiveFocus()
            keyClick(Qt.Key_K, Qt.ControlModifier)
            compare(s.playerSearchOpen, true)
            keyClick(Qt.Key_Escape)
            compare(s.playerSearchOpen, false)
            verify(s.activeFocus)
        }

        function test_space_on_focused_button_triggers_only_button_not_pause() {
            const s = createTemporaryObject(shellHarnessComp, host)
            s.actionBtn.forceActiveFocus()
            verify(s.actionBtn.activeFocus)
            keyClick(Qt.Key_Space)
            compare(s.btnClicks, 1)
            compare(s.togglePauseCalls, 0)
            compare(s.playing, true)
        }

        function test_drawer_open_suppresses_global_player_shortcuts_until_escape() {
            const s = createTemporaryObject(shellHarnessComp, host)
            s.forceActiveFocus()
            s.activeDrawer = "tracks"
            keyClick(Qt.Key_Space)
            keyClick(Qt.Key_Right)
            compare(s.togglePauseCalls, 0)
            compare(s.seekForwardCalls, 0)

            keyClick(Qt.Key_Escape)
            compare(s.activeDrawer, "")
            keyClick(Qt.Key_Space)
            compare(s.togglePauseCalls, 1)
        }

        function test_segmented_control_keyboard_left_right_and_space_isolation() {
            const s = createTemporaryObject(shellHarnessComp, host)
            s.segCtrl.forceActiveFocus()
            verify(s.segCtrl.activeFocus)
            keyClick(Qt.Key_Right)
            compare(s.segValue, "watching")
            compare(s.seekForwardCalls, 0)
            keyClick(Qt.Key_Right)
            compare(s.segValue, "finished")
            keyClick(Qt.Key_Left)
            compare(s.segValue, "watching")
            keyClick(Qt.Key_Space)
            compare(s.togglePauseCalls, 0)
        }

        function test_p2_04_route_lru_warm_cache_bounded_at_two_and_skips_redundant_history_sync() {
            const s = createTemporaryObject(shellHarnessComp, host)
            s.switchRoute("history")
            compare(s.historySyncCalls, 1)
            compare(s.isRouteWarm("history"), true)

            // Switch to library (must NOT evict history or re-fetch history)
            s.switchRoute("library")
            compare(s.isRouteWarm("history"), true)
            compare(s.historySyncCalls, 1)

            // Return to history within 5s freshness window -> 0 extra history.list RPCs!
            s.switchRoute("history")
            compare(s.historySyncCalls, 1)

            // Visit 2 other secondary routes -> LRU caps warmSecondaryRoutes at 2 (history evicted cleanly)
            s.switchRoute("favorites")
            s.switchRoute("tickets")
            compare(s.warmSecondaryRoutes.length, 2)
            compare(s.isRouteWarm("tickets"), true)
            compare(s.isRouteWarm("favorites"), true)
            compare(s.isRouteWarm("history"), false)
        }

        function test_route_cache_eviction_and_history_refetch_on_revisit() {
            const s = createTemporaryObject(shellHarnessComp, host)
            s.switchRoute("history")
            compare(s.historySyncCalls, 1)
            compare(s.historyCacheCount, 3)

            // Evict history by visiting two other secondary routes
            s.switchRoute("favorites")
            s.switchRoute("tickets")
            compare(s.evictedRoutes, ["history"])
            compare(s.lastHistoryRefreshMs, 0)
            compare(s.historyCacheCount, 0)

            // Immediately revisiting history within the 5s window must re-fetch because its cache was evicted
            s.switchRoute("history")
            compare(s.historySyncCalls, 2)
            compare(s.historyCacheCount, 3)
            compare(s.evictedRoutes, ["history", "favorites"])
        }
    }
}
