import QtQuick
import QtTest
import LumaCinema

Item {
    id: root
    width: 1280
    height: 800

    Item { id: host; anchors.fill: parent; visible: true }

    // New architecture: virtualized GridView backed by C++ HomeLibraryFilterModel
    Component {
        id: virtualizedHomeHarnessComp
        Item {
            id: harness
            width: 1280
            height: 800
            property alias sourceModel: libModel
            property alias proxyModel: filterProxy
            property alias grid: homeGrid
            property alias scrollCtrl: ctrl
            property string activeFilter: "all"
            property string searchQuery: ""
            property string folderFilter: ""
            readonly property real heroHeight: 800
            readonly property real currentScrollY: Math.max(0, homeGrid.contentY - homeGrid.originY)
            readonly property bool heroDominant: currentScrollY < heroHeight * 0.45

            property var stats: ({ created: 0, destroyed: 0, live: 0, maxLive: 0 })
            property var delegateByIndex: ({})

            LibraryTestModel {
                id: libModel
            }

            HomeLibraryFilterModel {
                id: filterProxy
                sourceModel: libModel
                activeFilter: harness.activeFilter
                searchQuery: harness.searchQuery
                folderFilter: harness.folderFilter
            }

            HomeScrollController {
                id: ctrl
                flickable: homeGrid
                bodySnapY: harness.heroHeight
                reducedMotion: true
            }

            GridView {
                id: homeGrid
                anchors.fill: parent
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                cacheBuffer: 960
                readonly property int cols: harness.width < 1060 ? 4 : (harness.width < 1360 ? 5 : 6)
                readonly property real cardWidth: Math.max(1, Math.floor((homeGrid.width - 68 - (homeGrid.cols - 1) * 20) / homeGrid.cols))
                readonly property real cardHeight: Math.round(homeGrid.cardWidth * 1.44) + 44
                cellWidth: Math.max(1, (homeGrid.width - 0.5) / homeGrid.cols)
                cellHeight: homeGrid.cardHeight + 22
                model: filterProxy

                header: Item {
                    width: homeGrid.width
                    height: harness.heroHeight + 110
                }

                footer: Item {
                    width: homeGrid.width
                    height: 120
                }

                delegate: Item {
                    id: cw
                    required property var itemData
                    required property int index
                    width: homeGrid.cellWidth
                    height: homeGrid.cellHeight
                    readonly property int colIdx: cw.index % homeGrid.cols
                    readonly property alias card: pc

                    ArchiveUncover {
                        x: Math.round(34 + cw.colIdx * (homeGrid.cardWidth + 20) - cw.colIdx * homeGrid.cellWidth)
                        width: homeGrid.cardWidth
                        height: pc.height
                        playOnStart: false

                        PosterCard {
                            id: pc
                            width: homeGrid.cardWidth
                            landscapeMode: false
                            itemData: cw.itemData
                        }
                    }

                    Component.onCompleted: {
                        harness.stats.created++
                        harness.stats.live++
                        if (harness.stats.live > harness.stats.maxLive) harness.stats.maxLive = harness.stats.live
                        harness.delegateByIndex[cw.index] = cw
                    }
                    Component.onDestruction: {
                        harness.stats.destroyed++
                        harness.stats.live--
                        if (harness.delegateByIndex[cw.index] === cw) delete harness.delegateByIndex[cw.index]
                    }
                }
            }
        }
    }

    // Legacy architecture for before-and-after benchmark comparison:
    // displayItems(0, 800) JS copy + JS filter + non-virtualized Grid + Repeater
    Component {
        id: legacyHomeHarnessComp
        Item {
            id: legacy
            width: 1280
            height: 800
            property alias sourceModel: libModel
            property string activeFilter: "all"
            property string searchQuery: ""
            property int displayLimit: 72
            property int _libraryRevision: 0
            property var stats: ({ created: 0, destroyed: 0, live: 0 })

            LibraryTestModel {
                id: libModel
            }

            function bumpRevision() { _libraryRevision++ }

            readonly property var rawItems: {
                var _rev = legacy._libraryRevision
                return libModel.trackedDisplayItems(0, 800)
            }

            readonly property var filteredItems: {
                var src = rawItems
                var out = []
                var q = searchQuery.trim().toLowerCase()
                for (let i = 0; i < src.length; ++i) {
                    let it = src[i]
                    if (!it || it.isExtra) continue
                    if (q.length > 0 && String(it.title || "").toLowerCase().indexOf(q) < 0) continue
                    if (activeFilter === "4k") {
                        var b = it.badges || []
                        var ok = false
                        for (let j = 0; j < b.length; ++j) {
                            let u = String(b[j]).toUpperCase()
                            if (u.indexOf("4K") >= 0 || u.indexOf("HDR") >= 0 || u.indexOf("DV") >= 0 || u.indexOf("2160") >= 0) {
                                ok = true
                                break
                            }
                        }
                        if (!ok) continue
                    } else if (activeFilter === "favorites" && !it.isFavorite) {
                        continue
                    } else if (activeFilter === "unwatched" && (it.isWatched || Number(it.resumeSec || 0) >= 2)) {
                        continue
                    }
                    out.push(it)
                }
                return out
            }

            readonly property var shownItems: filteredItems.slice(0, displayLimit)

            Grid {
                width: parent.width - 68
                columns: 5
                columnSpacing: 20
                rowSpacing: 22
                Repeater {
                    model: legacy.shownItems
                    delegate: Item {
                        required property var modelData
                        width: 226
                        height: pc.height
                        PosterCard {
                            id: pc
                            width: 226
                            landscapeMode: false
                            itemData: parent.modelData
                        }
                        Component.onCompleted: {
                            legacy.stats.created++
                            legacy.stats.live++
                        }
                        Component.onDestruction: {
                            legacy.stats.destroyed++
                            legacy.stats.live--
                        }
                    }
                }
            }
        }
    }

    TestCase {
        name: "HomeGridVirtualization"
        when: windowShown

        function settleGridCache(harness) {
            var stableTicks = 0
            var lastCreated = harness.stats.created
            for (let t = 0; t < 40 && stableTicks < 3; ++t) {
                wait(15)
                if (harness.stats.created === lastCreated) {
                    stableTicks++
                } else {
                    lastCreated = harness.stats.created
                    stableTicks = 0
                }
            }
        }

        function test_targeted_updates_zero_delegate_teardown_and_bounded_virtualization() {
            var h = createTemporaryObject(virtualizedHomeHarnessComp, host)
            verify(h !== null)
            h.sourceModel.loadFixture(1000)
            wait(50)

            compare(h.proxyModel.count, 1000, "Proxy model exposes all 1000 items without displayLimit truncation")
            compare(h.sourceModel.displayItemsCallCount, 0, "Zero displayItems(0, 800) copy-out calls")

            // Scroll to library body so first rows of PosterCards are visible and cacheBuffer is settled
            h.scrollCtrl.scrollToLibrary()
            settleGridCache(h)

            verify(h.stats.live > 0 && h.stats.live < 60,
                   "Live PosterCard delegates bounded to visible viewport + cacheBuffer (actual: " + h.stats.live + ")")

            // Capture baseline created/destroyed counters before single-item mutations
            var createdBefore = h.stats.created
            var destroyedBefore = h.stats.destroyed
            var targetPath = h.proxyModel.itemAt(0).path
            var initialFav = !!h.proxyModel.itemAt(0).isFavorite

            // Single-item favorite toggle -> zero delegate teardown/recreation!
            h.sourceModel.patchFavoritePath(targetPath, !initialFav)
            wait(20)
            compare(h.stats.created, createdBefore, "patchFavorite creates zero new PosterCard delegates")
            compare(h.stats.destroyed, destroyedBefore, "patchFavorite destroys zero PosterCard delegates")
            verify(h.delegateByIndex[0] !== undefined, "Delegate 0 stays alive in place")
            compare(!!h.delegateByIndex[0].card.itemData.isFavorite, !initialFav,
                    "Delegate 0 PosterCard reflects updated favorite state in place")

            // Single-item watched toggle -> zero delegate teardown/recreation!
            h.sourceModel.patchWatchedPath(targetPath, true)
            wait(20)
            compare(h.stats.created, createdBefore, "patchWatched creates zero new PosterCard delegates")
            compare(h.stats.destroyed, destroyedBefore, "patchWatched destroys zero PosterCard delegates")
            compare(!!h.delegateByIndex[0].card.itemData.isWatched, true,
                    "Delegate 0 PosterCard reflects updated watched state in place")

            // Single-item progress update -> zero delegate teardown/recreation!
            h.sourceModel.patchProgressPath(targetPath, 3600, 7200, false)
            wait(20)
            compare(h.stats.created, createdBefore, "patchProgress creates zero new PosterCard delegates")
            compare(h.stats.destroyed, destroyedBefore, "patchProgress destroys zero PosterCard delegates")
            verify(Math.abs(h.delegateByIndex[0].card.itemData.progress - 0.5) < 0.01,
                   "Delegate 0 PosterCard reflects updated progress in place")

            // Scroll deep through the 1,000-item library and verify live delegates remain bounded
            var scrollSpan = Math.max(0, h.grid.contentHeight - h.grid.height)
            var fractions = [0.25, 0.50, 0.75, 0.95]
            for (let i = 0; i < fractions.length; ++i) {
                h.grid.contentY = h.grid.originY + scrollSpan * fractions[i]
                wait(25)
                verify(h.stats.live < 65,
                       "Live PosterCard count stays bounded at scroll " + fractions[i] + " (actual: " + h.stats.live + ")")
            }

            // Filter and search transitions complete in C++ without calling displayItems(0, 800)
            h.activeFilter = "4k"
            wait(20)
            compare(h.proxyModel.count, 250, "4K filter matches 250 of 1000 items")
            h.activeFilter = "favorites"
            wait(20)
            h.searchQuery = "Film 50"
            wait(20)
            verify(h.proxyModel.count > 0 && h.proxyModel.count < 20, "Search narrows results in C++")
            compare(h.sourceModel.displayItemsCallCount, 0, "Zero displayItems(0, 800) calls across all filter/search switches")
        }

        function test_gridview_home_scroll_controller_with_negative_origin_y() {
            var h = createTemporaryObject(virtualizedHomeHarnessComp, host)
            verify(h !== null)
            h.sourceModel.loadFixture(120)
            wait(50)

            verify(h.grid.originY < -800, "GridView with Hero + Body header has negative originY")
            h.grid.contentY = h.grid.originY
            compare(h.currentScrollY, 0, "Logical scrollY is 0 at Hero top")
            compare(h.heroDominant, true, "heroDominant is true at Hero top")

            // Wheel notch down on Hero snaps cleanly to bodySnapY
            compare(h.scrollCtrl.handleWheel(0, 0, 0, -120, Qt.NoScrollPhase, 1000), true)
            compare(Math.round(h.currentScrollY), 800, "Wheel down snaps to bodySnapY (800) from negative originY")
            compare(h.heroDominant, false, "heroDominant is false at library body")

            // scrollToHeroTop snaps cleanly back to originY (logical 0)
            h.scrollCtrl.scrollToHeroTop()
            compare(Math.round(h.currentScrollY), 0, "scrollToHeroTop snaps back to logical 0")
            compare(h.heroDominant, true, "heroDominant is true after scrollToHeroTop")

            // scrollToLibrary snaps cleanly to bodySnapY
            h.scrollCtrl.scrollToLibrary()
            compare(Math.round(h.currentScrollY), 800, "scrollToLibrary snaps to logical bodySnapY")
            compare(h.heroDominant, false, "heroDominant is false after scrollToLibrary")
        }

        function test_benchmark_1000_items_before_vs_after() {
            // --- BEFORE (legacy displayItems(0, 800) + JS filter + Grid/Repeater) ---
            var legacy = createTemporaryObject(legacyHomeHarnessComp, host)
            verify(legacy !== null)
            legacy.sourceModel.loadFixture(1000)
            legacy.bumpRevision()
            wait(50)

            var legCreated0 = legacy.stats.created
            var legDestroyed0 = legacy.stats.destroyed
            var legFavStart = Date.now()
            for (let i = 0; i < 20; ++i) {
                var p = "/movies/film_" + String(i).padStart(4, "0") + ".mkv"
                legacy.sourceModel.patchFavoritePath(p, (i % 2) === 0)
                legacy.bumpRevision()
            }
            wait(20)
            var legFavMs = Date.now() - legFavStart
            var legFavDestroyed = legacy.stats.destroyed - legDestroyed0
            var legFavCreated = legacy.stats.created - legCreated0

            var filters = ["4k", "favorites", "unwatched", "all"]
            var legFilterStart = Date.now()
            for (let f = 0; f < 20; ++f) {
                legacy.activeFilter = filters[f % filters.length]
            }
            wait(20)
            var legFilterMs = Date.now() - legFilterStart
            var legLive = legacy.stats.live
            var legDisplayCalls = legacy.sourceModel.displayItemsCallCount

            // --- AFTER (C++ HomeLibraryFilterModel + virtualized GridView) ---
            var virt = createTemporaryObject(virtualizedHomeHarnessComp, host)
            verify(virt !== null)
            virt.sourceModel.loadFixture(1000)
            virt.scrollCtrl.scrollToLibrary()
            settleGridCache(virt)

            var virtCreated0 = virt.stats.created
            var virtDestroyed0 = virt.stats.destroyed
            var virtFavStart = Date.now()
            for (let i = 0; i < 20; ++i) {
                var p2 = "/movies/film_" + String(i).padStart(4, "0") + ".mkv"
                virt.sourceModel.patchFavoritePath(p2, (i % 2) === 0)
            }
            wait(20)
            var virtFavMs = Date.now() - virtFavStart
            var virtFavDestroyed = virt.stats.destroyed - virtDestroyed0
            var virtFavCreated = virt.stats.created - virtCreated0

            var virtFilterStart = Date.now()
            for (let f = 0; f < 20; ++f) {
                virt.activeFilter = filters[f % filters.length]
            }
            wait(20)
            var virtFilterMs = Date.now() - virtFilterStart
            var virtLive = virt.stats.live
            var virtMaxLive = virt.stats.maxLive
            var virtDisplayCalls = virt.sourceModel.displayItemsCallCount

            console.log("[BENCHMARK 1000-item fixture]")
            console.log("  BEFORE (JS displayItems(0,800) + Grid/Repeater limit=72): " +
                        "20x favToggle=" + legFavMs + "ms (created=" + legFavCreated + ", destroyed=" + legFavDestroyed + "), " +
                        "20x filterSwitch=" + legFilterMs + "ms, liveDelegates=" + legLive +
                        ", displayItemsCalls=" + legDisplayCalls)
            console.log("  AFTER  (C++ HomeLibraryFilterModel + virtualized GridView all 1000): " +
                        "20x favToggle=" + virtFavMs + "ms (created=" + virtFavCreated + ", destroyed=" + virtFavDestroyed + "), " +
                        "20x filterSwitch=" + virtFilterMs + "ms, liveDelegates=" + virtLive +
                        " (maxLive=" + virtMaxLive + "), displayItemsCalls=" + virtDisplayCalls)

            verify(legFavDestroyed > 0, "Baseline legacy path tears down delegates on favorite toggle")
            compare(virtFavDestroyed, 0, "Virtualized GridView destroys zero delegates on 20 favorite toggles")
            compare(virtFavCreated, 0, "Virtualized GridView recreates zero delegates on 20 favorite toggles")
            compare(virtDisplayCalls, 0, "Virtualized GridView makes zero displayItems(0, 800) calls")
            verify(virtMaxLive < 65, "Virtualized GridView keeps live delegates bounded (<65 out of 1000)")
        }
    }
}
