import QtQuick
import QtTest
import LumaCinema

Item {
    id: root
    width: 640
    height: 480

    Item { id: host; anchors.fill: parent; visible: true }

    // Mock Hub matching HubClient's decoupled C++ signal contract:
    // Backing data lives in plain JS storage (_store) so Q_INVOKABLE-equivalent
    // displayItems(0, 800) does not register QML property-notifier subscriptions,
    // matching C++ MediaLibraryModel::displayItems().
    Component {
        id: mockHubComp
        QtObject {
            id: hub
            property var _store: ({ lib: [], hist: [], total: 0, query: "", status: "all", displayCalls: 0 })

            signal libraryChanged()
            signal historyChanged()
            signal progressPatched(string path, real resumeSec, real durationSec, bool completed)
            signal modelCountChanged()
            signal modelSortChanged()

            function setInitialData(lib, hist) {
                hub._store.lib = lib
                hub._store.hist = hist
                hub._store.total = hist.length
            }

            function historyItemsSnapshot() {
                return hub._store.hist.slice()
            }

            function displayItems(offset, limit) {
                hub._store.displayCalls++
                var src = hub._store.lib || []
                var end = limit >= 0 ? Math.min(src.length, offset + limit) : src.length
                return src.slice(offset, end)
            }

            function tickProgress(path, resumeSec, durationSec, completed) {
                var lib = hub._store.lib
                for (let i = 0; i < lib.length; ++i) {
                    if (lib[i].path === path) {
                        var copy = Object.assign({}, lib[i])
                        copy.resumeSec = completed ? 0 : resumeSec
                        copy.durationSec = durationSec
                        copy.progress = completed ? 0 : (durationSec > 1 ? Math.min(1, resumeSec / durationSec) : 0)
                        if (completed) copy.isWatched = true
                        lib[i] = copy
                        break
                    }
                }

                var hist = hub._store.hist
                for (let j = 0; j < hist.length; ++j) {
                    if (hist[j].path === path) {
                        var hCopy = Object.assign({}, hist[j])
                        hCopy.resumeSec = completed ? 0 : resumeSec
                        hCopy.durationSec = durationSec
                        hCopy.progress = completed ? 0 : (durationSec > 1 ? Math.min(1, resumeSec / durationSec) : 0)
                        if (completed) hCopy.isWatched = true
                        hCopy.lastPlayedAt = "2026-12-31 22:00:00"
                        hist.splice(j, 1)
                        hist.unshift(hCopy)
                        break
                    }
                }
                hub.progressPatched(path, resumeSec, durationSec, completed)
            }
        }
    }

    // Mirrors LibraryHomeView.qml's routeActive-gated dirty-flag & revision pattern
    Component {
        id: gatedLibraryHarnessComp
        Item {
            id: libView
            property var hub
            property bool routeActive: true
            property string activeFilter: "all"
            property string searchQuery: ""
            property int displayLimit: 36

            property bool _libraryDirty: false
            property bool _historyDirty: false
            property int _libraryRevision: 0
            property var _historySnapshot: []

            // Plain JS counters (non-notifying) so reading/incrementing inside bindings never triggers binding loops
            property var stats: ({ rawEval: 0, filteredEval: 0, continueEval: 0, posterDelegates: 0, resumeDelegates: 0 })

            function markLibraryDirtyOrRefresh() {
                if (libView.routeActive) {
                    libView._libraryDirty = false
                    libView._libraryRevision++
                } else {
                    libView._libraryDirty = true
                }
            }

            function markHistoryDirtyOrRefresh() {
                if (libView.routeActive) {
                    libView._historyDirty = false
                    libView._historySnapshot = libView.hub ? libView.hub.historyItemsSnapshot() : []
                } else {
                    libView._historyDirty = true
                }
            }

            onRouteActiveChanged: {
                if (libView.routeActive) {
                    if (libView._libraryDirty) {
                        libView._libraryDirty = false
                        libView._libraryRevision++
                    }
                    if (libView._historyDirty) {
                        libView._historyDirty = false
                        libView._historySnapshot = libView.hub ? libView.hub.historyItemsSnapshot() : []
                    }
                }
            }

            Component.onCompleted: {
                if (libView.routeActive) {
                    libView._historySnapshot = libView.hub ? libView.hub.historyItemsSnapshot() : []
                } else {
                    libView._historyDirty = true
                }
            }

            Connections {
                target: libView.hub
                function onLibraryChanged() { libView.markLibraryDirtyOrRefresh() }
                function onHistoryChanged() { libView.markHistoryDirtyOrRefresh() }
                function onProgressPatched(path, resumeSec, durationSec, completed) {
                    libView.markLibraryDirtyOrRefresh()
                    libView.markHistoryDirtyOrRefresh()
                }
                function onModelCountChanged() { libView.markLibraryDirtyOrRefresh() }
                function onModelSortChanged() { libView.markLibraryDirtyOrRefresh() }
            }

            readonly property var rawItems: {
                var _rev = libView._libraryRevision
                libView.stats.rawEval++
                return libView.hub ? libView.hub.displayItems(0, 800) : []
            }

            readonly property var filteredItems: {
                var src = libView.rawItems
                var q = libView.searchQuery.trim().toLowerCase()
                var out = []
                libView.stats.filteredEval++
                for (let i = 0; i < src.length; ++i) {
                    let it = src[i]
                    if (q.length > 0 && String(it.title || "").toLowerCase().indexOf(q) < 0) continue
                    if (libView.activeFilter === "unwatched" && (it.isWatched || Number(it.resumeSec || 0) >= 2)) continue
                    if (libView.activeFilter === "favorites" && !it.isFavorite) continue
                    out.push(it)
                }
                return out
            }

            readonly property var shownItems: libView.filteredItems.slice(0, libView.displayLimit)

            readonly property var continueWatchingItems: {
                var src = libView._historySnapshot || []
                var out = []
                libView.stats.continueEval++
                for (let i = 0; i < src.length && out.length < 8; ++i) {
                    let it = src[i]
                    if (it && !it.isWatched && Number(it.resumeSec || 0) > 2) out.push(it)
                }
                return out
            }

            Repeater {
                model: libView.shownItems
                delegate: Item {
                    required property var modelData
                    Component.onCompleted: libView.stats.posterDelegates++
                }
            }

            Repeater {
                model: libView.continueWatchingItems.slice(0, 4)
                delegate: Item {
                    required property var modelData
                    Component.onCompleted: libView.stats.resumeDelegates++
                }
            }
        }
    }

    // Mirrors HistoryView.qml's routeActive-gated dirty-flag & atomic snapshot pattern
    Component {
        id: gatedHistoryHarnessComp
        Item {
            id: histView
            width: 480
            height: 360
            property var hub
            property bool routeActive: true
            property string statusFilter: "all"
            property string searchFilter: ""
            property bool _historyDirty: false
            property var _historyState: ({ items: [], total: 0, query: "", status: "all", rev: 0 })

            property var stats: ({ filteredEval: 0, flatModelEval: 0, bucketCalls: 0, backdropEval: 0, listDelegates: 0 })

            function syncHistorySnapshot() {
                histView._historyDirty = false
                histView._historyState = {
                    items: histView.hub ? histView.hub.historyItemsSnapshot() : [],
                    total: histView.hub ? histView.hub._store.total : 0,
                    query: histView.hub ? histView.hub._store.query : "",
                    status: histView.hub ? histView.hub._store.status : "all",
                    rev: (histView._historyState ? histView._historyState.rev : 0) + 1
                }
            }

            function markHistoryDirtyOrRefresh() {
                if (histView.routeActive) {
                    histView.syncHistorySnapshot()
                } else {
                    histView._historyDirty = true
                }
            }

            onRouteActiveChanged: {
                if (histView.routeActive && histView._historyDirty) {
                    histView.syncHistorySnapshot()
                }
            }

            Component.onCompleted: {
                if (histView.routeActive) {
                    histView.syncHistorySnapshot()
                } else {
                    histView._historyDirty = true
                }
            }

            Connections {
                target: histView.hub
                function onHistoryChanged() { histView.markHistoryDirtyOrRefresh() }
                function onProgressPatched(path, resumeSec, durationSec, completed) { histView.markHistoryDirtyOrRefresh() }
            }

            function bucketFor(tsStr) {
                histView.stats.bucketCalls++
                if (!tsStr || tsStr.length < 10) return "更早"
                var d = new Date(tsStr.replace(" ", "T"))
                if (isNaN(d.getTime())) return "更早"
                var now = new Date()
                var startToday = new Date(now.getFullYear(), now.getMonth(), now.getDate()).getTime()
                var t = d.getTime()
                var dayMs = 86400000
                if (t >= startToday) return "今天"
                if (t >= startToday - dayMs) return "昨天"
                if (t >= startToday - 7 * dayMs) return "本周"
                return "更早"
            }

            readonly property var filteredItems: {
                histView.stats.filteredEval++
                var st = histView._historyState
                var src = st.items || []
                var trimmed = histView.searchFilter.trim()
                if (st.query === trimmed && st.status === histView.statusFilter) return src
                var q = trimmed.toLowerCase()
                var out = []
                for (let i = 0; i < src.length; ++i) {
                    let it = src[i]
                    let fin = !!(it && it.isWatched)
                    if (histView.statusFilter === "watching" && fin) continue
                    if (histView.statusFilter === "finished" && !fin) continue
                    if (q.length > 0) {
                        let hay = (String(it.title || "") + " " + String(it.path || "")).toLowerCase()
                        if (hay.indexOf(q) < 0) continue
                    }
                    out.push(it)
                }
                return out
            }

            readonly property var flatModel: {
                histView.stats.flatModelEval++
                var out = []
                var lastBucket = ""
                for (let i = 0; i < histView.filteredItems.length; ++i) {
                    let it = histView.filteredItems[i]
                    let b = histView.bucketFor(it.lastPlayedAt)
                    if (b !== lastBucket) {
                        out.push({ isHeader: true, headerTitle: b })
                        lastBucket = b
                    }
                    out.push({ isHeader: false, item: it })
                }
                return out
            }

            readonly property string latestHistBackdrop: {
                histView.stats.backdropEval++
                var src = histView._historyState.items || []
                for (let i = 0; i < src.length; ++i) {
                    if (src[i].backdropPath && src[i].backdropPath.length > 0) return "file://" + src[i].backdropPath
                }
                return ""
            }

            ListView {
                id: histList
                anchors.fill: parent
                model: histView.flatModel
                delegate: Item {
                    required property var modelData
                    width: histList.width
                    height: 32
                    Component.onCompleted: histView.stats.listDelegates++
                }
            }
        }
    }

    TestCase {
        name: "HiddenViewRouteActiveGating"
        when: windowShown

        function makeLargeDatasets() {
            var lib = []
            for (let i = 0; i < 800; ++i) {
                lib.push({
                    path: "/movies/film_" + i + ".mkv",
                    title: "Film " + i,
                    resumeSec: i === 0 ? 30 : (i === 1 ? 120 : 0),
                    durationSec: 7200,
                    progress: i === 0 ? 30 / 7200 : (i === 1 ? 120 / 7200 : 0),
                    isWatched: false,
                    isFavorite: i % 5 === 0
                })
            }
            var hist = []
            for (let j = 0; j < 200; ++j) {
                hist.push({
                    path: "/movies/film_" + j + ".mkv",
                    title: "Film " + j,
                    resumeSec: j === 0 ? 30 : (j === 1 ? 120 : 60),
                    durationSec: 7200,
                    progress: 60 / 7200,
                    isWatched: j >= 4,
                    backdropPath: j === 0 ? "/art/film_0.jpg" : "",
                    lastPlayedAt: "2026-12-30 18:00:00"
                })
            }
            return { lib: lib, hist: hist }
        }

        function test_hidden_library_home_view_skips_recompute_during_playback_and_flushes_on_return() {
            var hub = createTemporaryObject(mockHubComp, host)
            var data = makeLargeDatasets()
            hub.setInitialData(data.lib, data.hist)

            var view = createTemporaryObject(gatedLibraryHarnessComp, host, { hub: hub, routeActive: true })
            wait(20)

            // Leave library route -> enter player route
            view.routeActive = false
            var baseDisplayCalls = hub._store.displayCalls
            var baseRawEvals = view.stats.rawEval
            var baseFilteredEvals = view.stats.filteredEval
            var baseContinueEvals = view.stats.continueEval
            var basePosterDelegates = view.stats.posterDelegates
            var baseResumeDelegates = view.stats.resumeDelegates

            // Simulate 60 seconds of active playback (12 x 5-second progress ticks on film_1)
            for (let t = 1; t <= 12; ++t) {
                hub.tickProgress("/movies/film_1.mkv", 120 + t * 5, 7200, false)
            }
            // Also verify coarse libraryChanged / historyChanged while hidden do not recompute
            hub.libraryChanged()
            hub.historyChanged()
            wait(20)

            compare(hub._store.displayCalls, baseDisplayCalls, "Zero displayItems(0, 800) calls while LibraryHomeView is hidden")
            compare(view.stats.rawEval, baseRawEvals, "Zero rawItems rebuilds while LibraryHomeView is hidden")
            compare(view.stats.filteredEval, baseFilteredEvals, "Zero filteredItems rebuilds while LibraryHomeView is hidden")
            compare(view.stats.continueEval, baseContinueEvals, "Zero continueWatchingItems rebuilds while LibraryHomeView is hidden")
            compare(view.stats.posterDelegates, basePosterDelegates, "Zero PosterCard delegates recreated while hidden")
            compare(view.stats.resumeDelegates, baseResumeDelegates, "Zero ArchiveResumeCard delegates recreated while hidden")
            compare(view._libraryDirty, true)
            compare(view._historyDirty, true)

            // Return to library route -> single dirty-flag flush updates immediately
            view.routeActive = true
            wait(20)

            compare(view._libraryDirty, false)
            compare(view._historyDirty, false)
            compare(hub._store.displayCalls, baseDisplayCalls + 1, "Exactly one displayItems(0, 800) refresh on route return")
            compare(view.stats.rawEval, baseRawEvals + 1, "Exactly one rawItems rebuild on route return")
            compare(view.stats.continueEval, baseContinueEvals + 1, "Exactly one continueWatchingItems rebuild on route return")
            compare(view.continueWatchingItems[0].path, "/movies/film_1.mkv", "Updated Continue Watching order appears immediately")
            compare(view.continueWatchingItems[0].resumeSec, 180, "Latest resumeSec appears immediately on Continue Watching")
            compare(view.rawItems[1].resumeSec, 180, "Latest resumeSec appears immediately on library poster grid")

            // While visible (routeActive === true), mutations and filter changes update immediately
            var visRawBefore = view.stats.rawEval
            hub.tickProgress("/movies/film_1.mkv", 7200, 7200, true)
            compare(view.stats.rawEval, visRawBefore + 1, "Visible LibraryHomeView updates immediately on progressPatched")
            compare(view.rawItems[1].isWatched, true, "Visible LibraryHomeView reflects watched state immediately")

            var filterBefore = view.stats.filteredEval
            view.activeFilter = "favorites"
            compare(view.stats.filteredEval, filterBefore + 1, "Visible LibraryHomeView updates immediately on filter change")
        }

        function test_hidden_history_view_skips_recompute_during_playback_and_flushes_on_return() {
            var hub = createTemporaryObject(mockHubComp, host)
            var data = makeLargeDatasets()
            hub.setInitialData(data.lib, data.hist)

            var view = createTemporaryObject(gatedHistoryHarnessComp, host, { hub: hub, routeActive: true })
            wait(30)

            // Leave history route -> enter player route while history stays warm
            view.routeActive = false
            var baseFilteredEvals = view.stats.filteredEval
            var baseFlatEvals = view.stats.flatModelEval
            var baseBucketCalls = view.stats.bucketCalls
            var baseBackdropEvals = view.stats.backdropEval
            var baseListDelegates = view.stats.listDelegates

            // Simulate 60 seconds of active playback (12 x 5-second progress ticks on film_1)
            for (let t = 1; t <= 12; ++t) {
                hub.tickProgress("/movies/film_1.mkv", 120 + t * 5, 7200, false)
            }
            hub.historyChanged()
            wait(30)

            compare(view.stats.filteredEval, baseFilteredEvals, "Zero filteredItems rebuilds while HistoryView is hidden")
            compare(view.stats.flatModelEval, baseFlatEvals, "Zero flatModel rebuilds while HistoryView is hidden")
            compare(view.stats.bucketCalls, baseBucketCalls, "Zero bucketFor calls while HistoryView is hidden")
            compare(view.stats.backdropEval, baseBackdropEvals, "Zero latestHistBackdrop rebuilds while HistoryView is hidden")
            compare(view.stats.listDelegates, baseListDelegates, "Zero ListView delegates recreated while hidden")
            compare(view._historyDirty, true)

            // Return to history route -> single atomic snapshot flush
            view.routeActive = true
            wait(30)

            compare(view._historyDirty, false)
            compare(view.stats.filteredEval, baseFilteredEvals + 1, "Exactly one filteredItems refresh on route return")
            compare(view.stats.flatModelEval, baseFlatEvals + 1, "Exactly one flatModel refresh on route return")
            compare(view.filteredItems[0].path, "/movies/film_1.mkv", "Top history entry reordered to film_1 immediately")
            compare(view.filteredItems[0].resumeSec, 180, "Latest resume position appears immediately on route return")

            // While visible (routeActive === true), filter changes and mutations update immediately
            var visFlatBefore = view.stats.flatModelEval
            view.statusFilter = "watching"
            compare(view.stats.flatModelEval, visFlatBefore + 1, "Visible HistoryView updates immediately on statusFilter change")
            hub.tickProgress("/movies/film_1.mkv", 7200, 7200, true)
            compare(view.stats.flatModelEval, visFlatBefore + 2, "Visible HistoryView updates immediately on progressPatched")
        }
    }
}
