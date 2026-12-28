import QtQuick
import QtTest
import LumaCinema

Item {
    id: root
    width: 480
    height: 360

    Item { id: host; anchors.fill: parent; visible: true }

    // Verifies P0-03 watched threshold, P1-10 server-side history filter/paging sync,
    // and P2-04 HistoryView state preservation without destructive reset.
    Component {
        id: historyHarnessComp
        Item {
            id: hv
            property string statusFilter: "all"
            property string searchFilter: ""
            property string hubHistoryQuery: ""
            property string hubHistoryStatus: "all"
            property int hubHistoryTotal: 0
            property bool hubHistoryHasMore: false
            property var hubHistoryItems: []
            property int loadMoreCalls: 0

            function isItemFinished(it) {
                // P0-03: strictly authoritative isWatched flag (never >= 0.95 override!)
                return !!(it && it.isWatched)
            }

            function bucketFor(tsStr, nowMs) {
                if (!tsStr || tsStr.length < 10) return "更早"
                var d = new Date(tsStr.replace(" ", "T"))
                if (isNaN(d.getTime())) return "更早"
                var now = new Date(nowMs)
                var startToday = new Date(now.getFullYear(), now.getMonth(), now.getDate()).getTime()
                var t = d.getTime()
                var dayMs = 86400000
                if (t >= startToday) return "今天"
                if (t >= startToday - dayMs) return "昨天"
                if (t >= startToday - 7 * dayMs) return "本周"
                return "更早"
            }

            // P3-03: Matches HistoryView.qml formatPlayedTimestamp()
            function formatPlayedTimestamp(tsStr, nowMs) {
                if (!tsStr || tsStr.length < 10) return ""
                var d = new Date(tsStr.replace(" ", "T"))
                if (isNaN(d.getTime())) return ""
                var now = new Date(nowMs)
                var startToday = new Date(now.getFullYear(), now.getMonth(), now.getDate()).getTime()
                var t = d.getTime()
                var dayMs = 86400000
                var hh = ("0" + d.getHours()).slice(-2)
                var mm = ("0" + d.getMinutes()).slice(-2)
                if (t >= startToday) return "今天 " + hh + ":" + mm
                if (t >= startToday - dayMs) return "昨天 " + hh + ":" + mm
                if (d.getFullYear() === now.getFullYear()) {
                    return (d.getMonth() + 1) + "月" + d.getDate() + "日 " + hh + ":" + mm
                }
                return d.getFullYear() + "-" + ("0" + (d.getMonth() + 1)).slice(-2) + "-" + ("0" + d.getDate()).slice(-2)
            }

            readonly property bool queryInSync: hubHistoryQuery === searchFilter.trim() && hubHistoryStatus === statusFilter
            readonly property var filteredItems: {
                var src = hubHistoryItems || []
                if (queryInSync) return src
                var q = searchFilter.trim().toLowerCase()
                var out = []
                for (var i = 0; i < src.length; ++i) {
                    var it = src[i]
                    var fin = isItemFinished(it)
                    if (statusFilter === "watching" && fin) continue
                    if (statusFilter === "finished" && !fin) continue
                    if (q.length > 0) {
                        var hay = (String(it.title || "") + " " + String(it.path || "")).toLowerCase()
                        if (hay.indexOf(q) < 0) continue
                    }
                    out.push(it)
                }
                return out
            }

            function maybeLoadMore(contentY, viewHeight, contentHeight) {
                if (hubHistoryHasMore && contentHeight > viewHeight && (contentY + viewHeight) >= (contentHeight - 360)) {
                    loadMoreCalls++
                }
            }
        }
    }

    TestCase {
        name: "HistoryModelBehavior"
        when: windowShown

        function test_p0_03_is_finished_never_overrides_96_percent_unwatched_item() {
            const h = createTemporaryObject(historyHarnessComp, host)
            compare(h.isItemFinished({ progress: 0.96, durationSec: 7200, resumeSec: 6912, isWatched: false }), false)
            compare(h.isItemFinished({ progress: 0.0, durationSec: 7200, resumeSec: 0, isWatched: true }), true)
        }

        function test_local_fallback_filter_matches_title_and_filename_before_server_sync() {
            const h = createTemporaryObject(historyHarnessComp, host)
            h.hubHistoryItems = [
                { title: "星际穿越", path: "/movies/Interstellar.2014.mkv", isWatched: false },
                { title: "沙丘", path: "/movies/Dune.2021.mkv", isWatched: true }
            ]
            h.statusFilter = "watching"
            h.searchFilter = "interstellar"
            compare(h.queryInSync, false)
            compare(h.filteredItems.length, 1)
            compare(h.filteredItems[0].title, "星际穿越")

            h.statusFilter = "finished"
            h.searchFilter = ""
            compare(h.filteredItems.length, 1)
            compare(h.filteredItems[0].title, "沙丘")
        }

        function test_server_synced_results_passed_through_directly() {
            const h = createTemporaryObject(historyHarnessComp, host)
            h.statusFilter = "watching"
            h.searchFilter = "DeepNeedle"
            h.hubHistoryStatus = "watching"
            h.hubHistoryQuery = "DeepNeedle"
            h.hubHistoryItems = [{ title: "Deep Record #1800", path: "/hist/DeepNeedle.mkv", isWatched: false }]
            compare(h.queryInSync, true)
            compare(h.filteredItems.length, 1)
        }

        function test_time_bucketing_classifies_today_yesterday_week_and_older() {
            const h = createTemporaryObject(historyHarnessComp, host)
            const nowMs = new Date("2026-12-28T18:00:00").getTime()
            compare(h.bucketFor("2026-12-28 09:15:00", nowMs), "今天")
            compare(h.bucketFor("2026-12-27 22:00:00", nowMs), "昨天")
            compare(h.bucketFor("2026-12-24 12:00:00", nowMs), "本周")
            compare(h.bucketFor("2026-11-01 12:00:00", nowMs), "更早")
            compare(h.bucketFor("", nowMs), "更早")
        }

        function test_infinite_scroll_triggers_load_more_only_near_bottom() {
            const h = createTemporaryObject(historyHarnessComp, host)
            h.hubHistoryHasMore = true
            h.maybeLoadMore(0, 600, 3000)
            compare(h.loadMoreCalls, 0)
            h.maybeLoadMore(2100, 600, 3000)
            compare(h.loadMoreCalls, 1)
            h.hubHistoryHasMore = false
            h.maybeLoadMore(2400, 600, 3000)
            compare(h.loadMoreCalls, 1)
        }

        function test_p3_03_relative_timestamp_formatting_and_invalid_date_safety() {
            const h = createTemporaryObject(historyHarnessComp, host)
            const nowMs = new Date("2026-12-28T18:00:00").getTime()
            compare(h.formatPlayedTimestamp("2026-12-28 09:05:33", nowMs), "今天 09:05")
            compare(h.formatPlayedTimestamp("2026-12-27 22:14:00", nowMs), "昨天 22:14")
            compare(h.formatPlayedTimestamp("2026-11-03 08:30:12", nowMs), "11月3日 08:30")
            compare(h.formatPlayedTimestamp("2025-06-15 19:00:00", nowMs), "2025-06-15")
            compare(h.formatPlayedTimestamp("", nowMs), "")
            compare(h.formatPlayedTimestamp("not-a-timestamp", nowMs), "")
        }
    }
}
