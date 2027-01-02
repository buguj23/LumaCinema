import QtQuick
import QtTest

Item {
    id: root
    width: 320
    height: 240

    Item { id: host; anchors.fill: parent }

    Component {
        id: mockPlayerComp
        QtObject {
            id: player
            property bool hasMedia: false
            property bool paused: true
            property bool eofReached: false
            property bool isLiveStream: false
            property bool isAudioOnly: false
            property bool externalDirectWindowActive: false
            property bool hasNextInQueue: false
            property bool autoPlayNext: false
            property string currentPath: ""
            property real position: 0.0
            property real duration: 0.0

            signal mediaStateChanged()
            signal playbackStateChanged()
            signal playbackFinished(string path, real pos, real dur, int sourceId)
        }
    }

    // Mirrors PlayerView.qml's lazy wall-clock watch-time tracking without any repeating Timer
    Component {
        id: lazyWatchHarnessComp
        Item {
            id: view
            property var player
            property real watchedSeconds: 0.0
            property string watchedPath: ""
            property double watchSegmentStartMs: -1
            property string ticketCueShownForPath: ""
            property string autoForgedForPath: ""
            property bool ticketCueVisible: false
            property int ticketModalCalls: 0
            property double mockNowMs: 1000000

            function flushWatchSegment(nowMs) {
                if (view.watchSegmentStartMs >= 0) {
                    var t = (nowMs !== undefined) ? nowMs : view.mockNowMs
                    view.watchedSeconds += Math.max(0.0, (t - view.watchSegmentStartMs) / 1000.0)
                    view.watchSegmentStartMs = -1
                }
            }

            function syncWatchTracking(nowMs) {
                if (view.player.currentPath !== view.watchedPath) {
                    view.watchSegmentStartMs = -1
                    view.watchedPath = view.player.currentPath
                    view.watchedSeconds = 0.0
                }
                var active = view.player.hasMedia && !view.player.paused && !view.player.eofReached
                             && !view.player.isLiveStream && view.player.currentPath.length > 0
                if (active) {
                    if (view.watchSegmentStartMs < 0) {
                        view.watchSegmentStartMs = (nowMs !== undefined) ? nowMs : view.mockNowMs
                    }
                } else {
                    view.flushWatchSegment(nowMs)
                }
            }

            function currentWatchedSeconds(nowMs) {
                if (view.player.currentPath !== view.watchedPath) {
                    return 0.0
                }
                var total = view.watchedSeconds
                if (view.watchSegmentStartMs >= 0 && view.player.hasMedia && !view.player.paused
                    && !view.player.eofReached && !view.player.isLiveStream) {
                    var t = (nowMs !== undefined) ? nowMs : view.mockNowMs
                    total += Math.max(0.0, (t - view.watchSegmentStartMs) / 1000.0)
                }
                return total
            }

            Connections {
                target: view.player
                function onMediaStateChanged() {
                    view.syncWatchTracking()
                    if (view.player.currentPath !== view.ticketCueShownForPath) {
                        view.ticketCueVisible = false
                    }
                }
                function onPlaybackStateChanged() {
                    view.syncWatchTracking()
                }
                function onPositionChanged() {
                    var minWatch = Math.min(30.0, view.player.duration * 0.5)
                    if (!view.player.isLiveStream && !view.player.isAudioOnly && view.player.duration >= 15.0 &&
                        view.currentWatchedSeconds() >= minWatch &&
                        view.player.position >= view.player.duration * 0.90 &&
                        view.player.currentPath.length > 0 &&
                        view.player.currentPath !== view.ticketCueShownForPath) {
                        view.ticketCueShownForPath = view.player.currentPath
                        view.ticketCueVisible = true
                    }
                }
                function onPlaybackFinished(path, pos, dur, sourceId) {
                    if (path === view.watchedPath) {
                        view.flushWatchSegment()
                    }
                    var minWatch = (dur > 0) ? Math.min(30.0, dur * 0.5) : 30.0
                    if (!view.player.isLiveStream && !view.player.isAudioOnly && !view.player.externalDirectWindowActive &&
                        view.watchedSeconds >= minWatch &&
                        path && path.length > 0 &&
                        path !== view.autoForgedForPath) {
                        view.autoForgedForPath = path
                        view.ticketCueVisible = false
                        view.ticketModalCalls += 1
                    }
                }
            }
        }
    }

    TestCase {
        name: "LazyWatchTimeTracking"
        when: windowShown

        function test_seek_to_end_cannot_spoof_watch_time() {
            var player = createTemporaryObject(mockPlayerComp, host)
            var view = createTemporaryObject(lazyWatchHarnessComp, host, { player: player, mockNowMs: 10000 })

            player.currentPath = "/movies/film_a.mkv"
            player.duration = 7200.0
            player.hasMedia = true
            player.paused = false
            player.mediaStateChanged()
            player.playbackStateChanged()

            // Only 2 seconds elapsed, user scrubs to 95% and hits EOF
            view.mockNowMs = 12000
            player.position = 6840.0
            player.positionChanged()
            compare(view.ticketCueVisible, false, "Scrubbing to 95% after 2s must not trigger ticket cue")

            view.mockNowMs = 12500
            player.eofReached = true
            player.playbackStateChanged()
            player.playbackFinished("/movies/film_a.mkv", 7200.0, 7200.0, 0)
            compare(view.watchedSeconds, 2.5, "Flushed watch time equals genuine 2.5s elapsed")
            compare(view.ticketModalCalls, 0, "Scrubbing to EOF after 2.5s must not forge ticket")
        }

        function test_pause_resume_and_media_switch_accuracy() {
            var player = createTemporaryObject(mockPlayerComp, host)
            var view = createTemporaryObject(lazyWatchHarnessComp, host, { player: player, mockNowMs: 100000 })

            // Start film A
            player.currentPath = "/movies/film_a.mkv"
            player.duration = 120.0
            player.hasMedia = true
            player.paused = false
            player.mediaStateChanged()

            // Play 18s then pause for 120s
            view.mockNowMs = 118000
            player.paused = true
            player.playbackStateChanged()
            compare(view.watchedSeconds, 18.0, "Pausing flushes 18s active segment")

            // Time passes while paused (must NOT count)
            view.mockNowMs = 238000
            compare(view.currentWatchedSeconds(), 18.0, "Paused time does not accumulate")

            // Resume for 15s (total 33s >= 30s minWatch) and reach 92%
            player.paused = false
            player.playbackStateChanged()
            view.mockNowMs = 253000
            player.position = 111.0
            player.positionChanged()
            compare(view.currentWatchedSeconds(), 33.0, "On-demand total reflects 18s + 15s = 33s")
            compare(view.ticketCueVisible, true, "Ticket cue triggers once genuine watch time >= minWatch at >= 90%")

            // Finish film A
            view.mockNowMs = 258000
            player.playbackFinished("/movies/film_a.mkv", 120.0, 120.0, 0)
            compare(view.watchedSeconds, 38.0, "EOF flushes final 5s segment into watchedSeconds")
            compare(view.ticketModalCalls, 1, "Ticket Forging Ceremony opens on genuine completion")

            // Switch to film B -> resets watchedSeconds and starts fresh segment
            view.mockNowMs = 300000
            player.eofReached = false
            player.currentPath = "/movies/film_b.mkv"
            player.position = 0.0
            player.mediaStateChanged()
            compare(view.watchedPath, "/movies/film_b.mkv")
            compare(view.watchedSeconds, 0.0, "Media switch resets watchedSeconds to 0")

            // Backward clock jump (NTP) must clamp to 0
            view.mockNowMs = 290000
            compare(view.currentWatchedSeconds(), 0.0, "Backward clock jump never yields negative watch time")
        }
    }
}
