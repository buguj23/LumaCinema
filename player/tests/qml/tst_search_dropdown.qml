import QtQuick
import QtTest
import LumaCinema

Item {
    id: root
    width: 480
    height: 360

    Item { id: host; anchors.fill: parent; visible: true }

    // Verifies P1-01 / P1-02 search debounce unification, CJK vs ASCII dialogue gating,
    // and queryInSync protection against stale dropdown flashes.
    Component {
        id: searchHarnessComp
        Item {
            id: sh
            width: 440; height: 200
            property string searchText: ""
            property bool dropOpen: false
            property string serverResultsQuery: ""
            property var serverResults: []
            property int ftsRpcCount: 0
            property int dialogueRpcCount: 0
            property string lastFtsQuery: ""
            property string lastDialogueQuery: ""

            readonly property string trimmedQuery: searchText.trim()
            readonly property bool queryInSync: trimmedQuery.length > 0 && serverResultsQuery === trimmedQuery

            function isPureAscii(s) {
                for (var i = 0; i < s.length; ++i) {
                    if (s.charCodeAt(i) > 127) return false
                }
                return true
            }

            Timer {
                id: unifiedDebounce
                interval: 80 // shortened proportionally for fast deterministic QuickTest
                onTriggered: {
                    var q = sh.trimmedQuery
                    if (q.length === 0) return
                    sh.ftsRpcCount++
                    sh.lastFtsQuery = q
                    // P1-02: Pure ASCII dialogue requires >=3 chars; CJK allows >=2 chars
                    var minDialogueLen = sh.isPureAscii(q) ? 3 : 2
                    if (q.length >= minDialogueLen) {
                        sh.dialogueRpcCount++
                        sh.lastDialogueQuery = q
                    }
                }
            }

            function typeText(val) {
                searchText = val
                dropOpen = val.trim().length > 0
                if (val.trim().length === 0) {
                    unifiedDebounce.stop()
                    serverResultsQuery = ""
                    serverResults = []
                } else {
                    unifiedDebounce.restart()
                }
            }

            function pickRecent(q) {
                searchText = q
                dropOpen = false
                unifiedDebounce.stop()
                ftsRpcCount++
                lastFtsQuery = q
            }

            // P3-01: First Escape closes dropdown; second Escape clears active filter & restores full library
            function pressEscape() {
                if (dropOpen) {
                    dropOpen = false
                    return "closed_dropdown"
                }
                if (searchText.length > 0) {
                    searchText = ""
                    unifiedDebounce.stop()
                    serverResultsQuery = ""
                    serverResults = []
                    return "cleared_filter"
                }
                return "noop"
            }
        }
    }

    TestCase {
        name: "SearchDropdownBehavior"
        when: windowShown

        function test_unified_debounce_coalesces_rapid_keystrokes_into_one_rpc() {
            const s = createTemporaryObject(searchHarnessComp, host)
            verify(s !== null)
            s.typeText("I")
            wait(20)
            s.typeText("In")
            wait(20)
            s.typeText("Int")
            wait(20)
            s.typeText("Inter")
            compare(s.ftsRpcCount, 0)
            compare(s.dialogueRpcCount, 0)

            wait(120)
            compare(s.ftsRpcCount, 1)
            compare(s.lastFtsQuery, "Inter")
            compare(s.dialogueRpcCount, 1)
            compare(s.lastDialogueQuery, "Inter")
        }

        function test_two_char_ascii_skips_dialogue_search_while_two_char_cjk_runs_it() {
            const s = createTemporaryObject(searchHarnessComp, host)
            s.typeText("ar")
            wait(120)
            compare(s.ftsRpcCount, 1)
            compare(s.dialogueRpcCount, 0)

            s.typeText("地球")
            wait(120)
            compare(s.ftsRpcCount, 2)
            compare(s.dialogueRpcCount, 1)
            compare(s.lastDialogueQuery, "地球")
        }

        function test_stale_results_blocked_by_query_in_sync_guard() {
            const s = createTemporaryObject(searchHarnessComp, host)
            s.typeText("Inter")
            s.serverResultsQuery = "Inter"
            s.serverResults = [{ title: "Interstellar" }]
            compare(s.queryInSync, true)

            // User changes query to "Dune" before server responds -> stale "Inter" results MUST NOT match
            s.typeText("Dune")
            compare(s.queryInSync, false)

            s.serverResultsQuery = "Dune"
            compare(s.queryInSync, true)
        }

        function test_clearing_query_cancels_pending_debounce_and_closes_dropdown() {
            const s = createTemporaryObject(searchHarnessComp, host)
            s.typeText("Kaguya")
            compare(s.dropOpen, true)
            s.typeText("")
            compare(s.dropOpen, false)
            wait(120)
            compare(s.ftsRpcCount, 0)
        }

        function test_picking_recent_search_closes_dropdown_and_submits_once() {
            const s = createTemporaryObject(searchHarnessComp, host)
            s.dropOpen = true
            s.pickRecent("Chou Kaguya-hime")
            compare(s.dropOpen, false)
            compare(s.searchText, "Chou Kaguya-hime")
            compare(s.ftsRpcCount, 1)
            wait(120)
            compare(s.ftsRpcCount, 1)
        }

        function test_p3_01_two_stage_escape_closes_dropdown_then_clears_filter() {
            const s = createTemporaryObject(searchHarnessComp, host)
            s.typeText("Kaguya")
            compare(s.dropOpen, true)
            compare(s.pressEscape(), "closed_dropdown")
            compare(s.dropOpen, false)
            compare(s.searchText, "Kaguya")

            compare(s.pressEscape(), "cleared_filter")
            compare(s.searchText, "")
            compare(s.pressEscape(), "noop")
        }
    }
}
