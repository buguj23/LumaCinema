import QtQuick
import QtTest
import LumaCinema

Item {
    id: root
    width: 640
    height: 480

    Item { id: host; anchors.fill: parent; visible: true }

    // Mock Player supporting both unthrottled (legacy) and 20Hz/1Hz tiered (optimized) playback ticks
    Component {
        id: mockPlayerComp
        QtObject {
            id: mp
            property bool hasMedia: true
            property bool isLiveStream: false
            property bool isAudioOnly: false
            property bool paused: false
            property bool externalDirectWindowActive: false
            property bool hasNextInQueue: false
            property bool autoPlayNext: true
            property real duration: 1800.0
            property real speed: 1.0
            property string currentPath: "/movies/demo.mkv"
            property string mediaTitle: "Demo Film"
            property int queueIndex: 0
            property int queueCount: 1
            property var chapters: [
                { title: "OP - Opening Theme", time: 0.0 },
                { title: "Episode 1", time: 90.0 },
                { title: "ED - Credits", time: 1710.0 }
            ]
            property int chapterIndex: 0
            property string chapterTitle: "OP - Opening Theme"
            property var liveStats: ({ estimatedFps: 60.0 })
            property var mediaInfo: ({ fps: 60.0 })

            property real position: 0.0
            property int positionSeconds: 0
            property real _lastEmittedPos: -1.0

            function reset(pos) {
                mp._lastEmittedPos = pos
                mp.position = pos
                mp.positionSeconds = Math.max(0, Math.floor(pos))
            }

            // Legacy unthrottled tick: updates position on every single frame
            function tickUnthrottled(nextPos) {
                mp.position = nextPos
            }

            // Optimized tiered tick: 50ms delta gate for position (<=20Hz), floor() gate for positionSeconds (1Hz)
            function tickThrottled(nextPos) {
                if (mp._lastEmittedPos < 0 || Math.abs(nextPos - mp._lastEmittedPos) >= 0.05) {
                    mp._lastEmittedPos = nextPos
                    mp.position = nextPos
                }
                var sec = Math.max(0, Math.floor(Math.max(0, nextPos)))
                if (sec !== mp.positionSeconds) {
                    mp.positionSeconds = sec
                }
            }
        }
    }

    // Mirrors optimized SkipButton.qml bindings with non-notifying JS evaluation counters
    Component {
        id: optimizedSkipHarnessComp
        Item {
            id: skipH
            property var player
            property var stats: ({ regexEvals: 0, kindEvals: 0, actionObjAllocs: 0 })

            readonly property string chapterSkipKind: {
                skipH.stats.regexEvals++
                if (!player || !player.chapters || player.chapters.length <= 1
                    || player.chapterIndex < 0 || player.chapterIndex >= player.chapters.length) {
                    return ""
                }
                let title = (player.chapterTitle || "").trim().toLowerCase()
                if (!title) return ""
                let isIntro = /(^|[\s\-_:\[\(])(op|op\d+|opening|intro|recap)($|[\s\-_:\]\)])/.test(title)
                           || /(片头曲?|片頭曲?|前情提要|前情回顾|前情回顧|オープニング)/.test(title)
                if (isIntro) return "intro"
                let isOutro = /(^|[\s\-_:\[\(])(ed|ed\d+|ending|outro|credits|preview)($|[\s\-_:\]\)])/.test(title)
                           || /(片尾曲?|片尾|下集预告|下集預告|エンディング)/.test(title)
                if (isOutro) return "outro"
                return ""
            }
            readonly property bool isIntroChapter: chapterSkipKind === "intro"
            readonly property bool isOutroChapter: chapterSkipKind === "outro"
            readonly property real nextChapterStartSec: (isIntroChapter
                                                         && player && player.chapters
                                                         && player.chapterIndex >= 0
                                                         && player.chapterIndex + 1 < player.chapters.length)
                                                        ? (player.chapters[player.chapterIndex + 1].time || 0)
                                                        : -1

            readonly property string skipActionKind: {
                skipH.stats.kindEvals++
                if (!player || !player.hasMedia || player.isLiveStream || player.isAudioOnly || player.duration < 30) return ""
                if (isIntroChapter && nextChapterStartSec > player.positionSeconds + 2) {
                    return "intro"
                }
                if (isOutroChapter && player.queueIndex >= 0 && player.queueIndex + 1 < player.queueCount) {
                    return "outro"
                }
                if (player.queueIndex >= 0 && player.queueIndex + 1 < player.queueCount
                    && player.duration > 60
                    && (player.duration - player.positionSeconds) <= 20
                    && (player.duration - player.positionSeconds) > 1) {
                    return "ending"
                }
                return ""
            }

            readonly property var skipAction: {
                if (skipActionKind === "intro") {
                    skipH.stats.actionObjAllocs++
                    return { label: "跳过片头", targetSec: nextChapterStartSec, nextEp: false }
                }
                if (skipActionKind === "outro") {
                    skipH.stats.actionObjAllocs++
                    return { label: "跳过片尾 · 下一集", targetSec: -1, nextEp: true }
                }
                if (skipActionKind === "ending") {
                    skipH.stats.actionObjAllocs++
                    return { label: "即将播完 · 下一集", targetSec: -1, nextEp: true }
                }
                return null
            }
        }
    }

    // Mirrors optimized hidden-overlay bindings across PlayerView, StatsOverlay, Main, and PlayerControlBar
    Component {
        id: optimizedOverlayHarnessComp
        Item {
            id: ov
            property var player
            property bool plaqueShown: false
            property bool plaqueVisible: false
            property bool statsVisible: false
            property bool statsViewfinderMode: false
            property bool miniVisible: false
            property bool controlBarVisible: false
            property bool controlBarScrubbing: false
            property bool controlBarShowTotalTime: false
            property real controlBarScrubRatio: 0.0
            property bool nextEpCardVisible: false
            property int pausedClockTick: 0

            property var stats: ({
                endingAtEvals: 0,
                smpteEvals: 0,
                miniWidthEvals: 0,
                miniTextEvals: 0,
                barProgressEvals: 0,
                barCurTimeEvals: 0,
                barRemTimeEvals: 0,
                nextEpActiveEvals: 0,
                nextEpTextEvals: 0,
                ticketCueChecks: 0
            })

            function computeEndingAtLabel(tick) {
                ov.stats.endingAtEvals++
                if (!player || !player.hasMedia || player.duration <= 30 || player.isLiveStream) return ""
                var remSec = Math.max(0, (player.duration - player.positionSeconds) / Math.max(0.25, player.speed))
                var remMin = Math.max(1, Math.round(remSec / 60))
                var finish = new Date(Date.now() + remSec * 1000)
                var hh = String(finish.getHours()).padStart(2, "0")
                var mm = String(finish.getMinutes()).padStart(2, "0")
                return "将在 " + hh + ":" + mm + " 散场 · 剩余 " + remMin + " 分钟"
            }

            function formatSmpte(sec, fpsVal) {
                ov.stats.smpteEvals++
                var f = (fpsVal && fpsVal > 1.0) ? fpsVal : 24.0
                var nominalFps = Math.max(1, Math.round(f))
                var s = Math.max(0.0, Number(sec || 0))
                var whole = Math.floor(s)
                var hh = Math.floor(whole / 3600)
                var mm = Math.floor((whole % 3600) / 60)
                var ss = whole % 60
                var ff = Math.min(nominalFps - 1, Math.floor((s - whole) * nominalFps))
                return String(hh).padStart(2, "0") + ":" + String(mm).padStart(2, "0") + ":"
                     + String(ss).padStart(2, "0") + ":" + String(Math.max(0, ff)).padStart(2, "0")
            }

            readonly property string endingAtText: {
                if (!ov.plaqueShown && !ov.plaqueVisible) return ""
                return ov.computeEndingAtLabel(ov.pausedClockTick)
            }

            readonly property string smpteText: (ov.statsVisible && ov.statsViewfinderMode && player)
                ? ov.formatSmpte(player.position, player.liveStats.estimatedFps || player.mediaInfo.fps || 24.0)
                : ""

            readonly property real miniWidth: {
                if (!ov.miniVisible || !player) return 0
                ov.stats.miniWidthEvals++
                return 252 * (player.duration > 0 ? Math.min(1.0, Math.max(0.0, player.position / player.duration)) : 0)
            }

            readonly property string miniText: {
                if (!ov.miniVisible || !player) return ""
                ov.stats.miniTextEvals++
                return (player.paused ? "暂停中 · " : "播放中 · ")
                     + Theme.formatTime(player.positionSeconds)
                     + (player.duration > 0 ? (" / " + Theme.formatTime(player.duration)) : "")
            }

            readonly property real barProgressRatio: {
                if (!ov.controlBarVisible || !player) return 0.0
                ov.stats.barProgressEvals++
                return ov.controlBarScrubbing
                    ? ov.controlBarScrubRatio
                    : (player.duration > 0 ? Math.min(1.0, Math.max(0.0, player.position / player.duration)) : 0)
            }

            readonly property string barCurTimeText: {
                if (!ov.controlBarVisible || !player) return ""
                ov.stats.barCurTimeEvals++
                return Theme.formatTime(ov.controlBarScrubbing ? (ov.controlBarScrubRatio * player.duration) : player.positionSeconds)
            }

            readonly property string barRemTimeText: {
                if (!ov.controlBarVisible || !player) return ""
                ov.stats.barRemTimeEvals++
                return ov.controlBarShowTotalTime
                    ? Theme.formatTime(player.duration)
                    : Theme.formatRemaining(ov.controlBarScrubbing ? (ov.controlBarScrubRatio * player.duration) : player.positionSeconds, player.duration)
            }

            readonly property bool nextEpCountdownActive: {
                ov.stats.nextEpActiveEvals++
                return player && player.hasMedia
                    && !player.isAudioOnly
                    && !player.isLiveStream
                    && !player.externalDirectWindowActive
                    && player.hasNextInQueue
                    && player.autoPlayNext
                    && player.duration > 40
                    && (player.duration - player.positionSeconds) <= 15.0
                    && (player.duration - player.positionSeconds) > 0.4
            }

            readonly property string nextEpText: {
                if (!ov.nextEpCardVisible || !player) return ""
                ov.stats.nextEpTextEvals++
                return "即将自动播放下一集 · " + Math.max(1, Math.ceil(player.duration - player.positionSeconds)) + "s"
            }

            Connections {
                target: ov.player
                function onPositionSecondsChanged() {
                    ov.stats.ticketCueChecks++
                }
            }
        }
    }

    // Mirrors legacy (before) unthrottled + ungated bindings for side-by-side benchmark comparison
    Component {
        id: legacyUngatedHarnessComp
        Item {
            id: leg
            property var player
            property int pausedClockTick: 0
            property var stats: ({ totalEvals: 0, jsAllocs: 0 })

            readonly property var skipAction: {
                leg.stats.totalEvals++
                if (!player || !player.hasMedia || player.duration < 30) return null
                if (player.chapters && player.chapters.length > 1 && player.chapterIndex >= 0 && player.chapterIndex < player.chapters.length) {
                    let title = (player.chapterTitle || "").trim().toLowerCase()
                    let isIntro = /(^|[\s\-_:\[\(])(op|op\d+|opening|intro|recap)($|[\s\-_:\]\)])/.test(title)
                               || /(片头曲?|片頭曲?|前情提要|前情回顾|前情回顧|オープニング)/.test(title)
                    let isOutro = /(^|[\s\-_:\[\(])(ed|ed\d+|ending|outro|credits|preview)($|[\s\-_:\]\)])/.test(title)
                               || /(片尾曲?|片尾|下集预告|下集預告|エンディング)/.test(title)
                    if (isIntro && player.chapterIndex + 1 < player.chapters.length) {
                        let nextStart = player.chapters[player.chapterIndex + 1].time || 0
                        if (nextStart > player.position + 2) {
                            leg.stats.jsAllocs++
                            return { label: "跳过片头", targetSec: nextStart, nextEp: false }
                        }
                    }
                    if (isOutro && player.queueIndex >= 0 && player.queueIndex + 1 < player.queueCount) {
                        leg.stats.jsAllocs++
                        return { label: "跳过片尾 · 下一集", targetSec: -1, nextEp: true }
                    }
                }
                if (player.queueIndex >= 0 && player.queueIndex + 1 < player.queueCount &&
                    player.duration > 60 && (player.duration - player.position) <= 20 && (player.duration - player.position) > 1) {
                    leg.stats.jsAllocs++
                    return { label: "即将播完 · 下一集", targetSec: -1, nextEp: true }
                }
                return null
            }

            readonly property string endingAtText: {
                leg.stats.totalEvals++
                leg.stats.jsAllocs++
                var remSec = Math.max(0, (player.duration - player.position) / Math.max(0.25, player.speed))
                var finish = new Date(Date.now() + remSec * 1000)
                return String(finish.getHours()).padStart(2, "0") + ":" + String(finish.getMinutes()).padStart(2, "0")
            }

            readonly property string smpteText: {
                leg.stats.totalEvals++
                var s = Math.max(0.0, Number(player.position || 0))
                var whole = Math.floor(s)
                return String(Math.floor(whole / 3600)).padStart(2, "0") + ":" + String(whole % 60).padStart(2, "0")
            }

            readonly property real miniWidth: {
                leg.stats.totalEvals++
                return 252 * (player.duration > 0 ? Math.min(1.0, Math.max(0.0, player.position / player.duration)) : 0)
            }

            readonly property string miniText: {
                leg.stats.totalEvals++
                return "播放中 · " + Theme.formatTime(player.position)
            }

            readonly property real barProgressRatio: {
                leg.stats.totalEvals++
                return player.duration > 0 ? Math.min(1.0, Math.max(0.0, player.position / player.duration)) : 0
            }

            readonly property string barCurTimeText: {
                leg.stats.totalEvals++
                return Theme.formatTime(player.position)
            }

            readonly property string barRemTimeText: {
                leg.stats.totalEvals++
                return Theme.formatRemaining(player.position, player.duration)
            }

            readonly property bool nextEpActive: {
                leg.stats.totalEvals++
                return player.duration > 40 && (player.duration - player.position) <= 15.0 && (player.duration - player.position) > 0.4
            }

            readonly property string nextEpText: {
                leg.stats.totalEvals++
                return "即将自动播放下一集 · " + Math.max(1, Math.ceil(player.duration - player.position)) + "s"
            }

            Connections {
                target: leg.player
                function onPositionChanged() {
                    leg.stats.totalEvals++
                }
            }
        }
    }

    TestCase {
        name: "PositionThrottlingAndHiddenOverlayGating"
        when: windowShown

        function test_skip_button_hoists_chapter_regex_and_uses_position_seconds() {
            var player = createTemporaryObject(mockPlayerComp, host)
            player.queueIndex = 0
            player.queueCount = 2
            player.reset(5.0)

            var skip = createTemporaryObject(optimizedSkipHarnessComp, host, { player: player })
            verify(skip !== null)
            compare(skip.isIntroChapter, true)
            compare(skip.isOutroChapter, false)
            compare(skip.skipAction.label, "跳过片头")
            compare(skip.skipAction.targetSec, 90.0)

            var initialRegexEvals = skip.stats.regexEvals
            var initialObjAllocs = skip.stats.actionObjAllocs
            var initialKindEvals = skip.stats.kindEvals

            // Simulate 600 frames (10s at 60fps) within the same OP chapter
            for (var i = 1; i <= 600; ++i) {
                player.tickThrottled(5.0 + i / 60.0)
            }

            // Regex classification must NEVER re-run on playback position ticks
            compare(skip.stats.regexEvals - initialRegexEvals, 0)
            // skipAction JS object must NOT be re-allocated while skipActionKind stays "intro"
            compare(skip.stats.actionObjAllocs - initialObjAllocs, 0)
            // skipActionKind evaluates only at 1 Hz (10 times over 10s), NOT 600 times
            compare(skip.stats.kindEvals - initialKindEvals, 10)

            // Transition to Episode 1 (non-intro/outro) -> regex runs on chapter metadata update, skipAction clears
            var beforeEp1 = skip.stats.regexEvals
            player.chapterIndex = 1
            player.chapterTitle = "Episode 1"
            verify(skip.stats.regexEvals > beforeEp1)
            compare(skip.isIntroChapter, false)
            compare(skip.skipAction, null)

            // Transition to ED - Credits -> regex runs on chapter metadata update, skipAction becomes outro
            var beforeEd = skip.stats.regexEvals
            player.chapterIndex = 2
            player.chapterTitle = "ED - Credits"
            verify(skip.stats.regexEvals > beforeEd)
            compare(skip.isOutroChapter, true)
            compare(skip.skipAction.label, "跳过片尾 · 下一集")
            compare(skip.skipAction.nextEp, true)
        }

        function test_hidden_overlays_zero_evaluations_and_visible_updates() {
            var player = createTemporaryObject(mockPlayerComp, host)
            player.hasNextInQueue = false
            player.reset(10.0)

            var ov = createTemporaryObject(optimizedOverlayHarnessComp, host, {
                player: player,
                plaqueShown: false,
                plaqueVisible: false,
                statsVisible: false,
                statsViewfinderMode: false,
                miniVisible: false,
                controlBarVisible: false,
                nextEpCardVisible: false
            })
            verify(ov !== null)

            // Reset counters in-place (avoiding statsChanged binding re-evaluation)
            function resetObj(o) { for (var k in o) o[k] = 0 }
            resetObj(ov.stats)

            // Simulate 600 frames (10s at 60fps) with all overlays hidden
            for (var i = 1; i <= 600; ++i) {
                player.tickThrottled(10.0 + i / 60.0)
            }

            compare(ov.stats.endingAtEvals, 0)
            compare(ov.stats.smpteEvals, 0)
            compare(ov.stats.miniWidthEvals, 0)
            compare(ov.stats.miniTextEvals, 0)
            compare(ov.stats.barProgressEvals, 0)
            compare(ov.stats.barCurTimeEvals, 0)
            compare(ov.stats.barRemTimeEvals, 0)
            compare(ov.stats.nextEpTextEvals, 0)
            compare(ov.stats.ticketCueChecks, 10)

            // Show endingAtPlaque -> immediately computes label
            ov.plaqueShown = true
            ov.plaqueVisible = true
            verify(ov.endingAtText.indexOf("散场") >= 0)
            compare(ov.stats.endingAtEvals, 1)

            // Show StatsOverlay in viewfinder mode -> immediately formats SMPTE
            ov.statsVisible = true
            ov.statsViewfinderMode = true
            verify(ov.smpteText.length === 11)
            compare(ov.stats.smpteEvals, 1)

            // Show miniPlayerPill -> immediately computes width & timestamp
            ov.miniVisible = true
            verify(ov.miniWidth > 0)
            verify(ov.miniText.indexOf("00:20") >= 0)
            compare(ov.stats.miniWidthEvals, 1)
            compare(ov.stats.miniTextEvals, 1)

            // Show PlayerControlBar -> curTime/remTime update at 1Hz, progressRatio updates at <=20Hz
            ov.controlBarVisible = true
            var curBefore = ov.stats.barCurTimeEvals
            var remBefore = ov.stats.barRemTimeEvals
            var progBefore = ov.stats.barProgressEvals
            for (var j = 1; j <= 600; ++j) {
                player.tickThrottled(20.0 + j / 60.0)
            }
            compare(ov.stats.barCurTimeEvals - curBefore, 10)
            compare(ov.stats.barRemTimeEvals - remBefore, 10)
            verify((ov.stats.barProgressEvals - progBefore) <= 200)
            verify((ov.stats.barProgressEvals - progBefore) >= 150)
        }

        function test_benchmark_600_frames_60fps_and_1200_frames_120fps() {
            function resetObj(o) { for (var k in o) o[k] = 0 }

            // --- 60fps (600 frames = 10s) ---
            var legacyPlayer60 = createTemporaryObject(mockPlayerComp, host)
            legacyPlayer60.reset(10.0)
            var legacy60 = createTemporaryObject(legacyUngatedHarnessComp, host, { player: legacyPlayer60 })
            resetObj(legacy60.stats)

            var t0 = Date.now()
            for (var i = 1; i <= 600; ++i) {
                legacyPlayer60.tickUnthrottled(10.0 + i / 60.0)
            }
            var legacyMs60 = Date.now() - t0
            var beforeEvals60 = legacy60.stats.totalEvals
            var beforeAllocs60 = legacy60.stats.jsAllocs

            var optPlayer60 = createTemporaryObject(mockPlayerComp, host)
            optPlayer60.reset(10.0)
            var optSkip60 = createTemporaryObject(optimizedSkipHarnessComp, host, { player: optPlayer60 })
            var optOv60 = createTemporaryObject(optimizedOverlayHarnessComp, host, {
                player: optPlayer60,
                plaqueShown: false,
                plaqueVisible: false,
                statsVisible: false,
                statsViewfinderMode: false,
                miniVisible: false,
                controlBarVisible: false,
                nextEpCardVisible: false
            })
            resetObj(optSkip60.stats)
            resetObj(optOv60.stats)

            var t1 = Date.now()
            for (var k = 1; k <= 600; ++k) {
                optPlayer60.tickThrottled(10.0 + k / 60.0)
            }
            var optMs60 = Date.now() - t1
            var afterEvals60 = optSkip60.stats.regexEvals + optSkip60.stats.kindEvals + optSkip60.stats.actionObjAllocs
                + optOv60.stats.endingAtEvals + optOv60.stats.smpteEvals + optOv60.stats.miniWidthEvals
                + optOv60.stats.miniTextEvals + optOv60.stats.barProgressEvals + optOv60.stats.barCurTimeEvals
                + optOv60.stats.barRemTimeEvals + optOv60.stats.nextEpActiveEvals + optOv60.stats.nextEpTextEvals
                + optOv60.stats.ticketCueChecks
            var afterAllocs60 = optSkip60.stats.actionObjAllocs + optOv60.stats.endingAtEvals

            // --- 120fps (1200 frames = 10s) ---
            var legacyPlayer120 = createTemporaryObject(mockPlayerComp, host)
            legacyPlayer120.reset(10.0)
            var legacy120 = createTemporaryObject(legacyUngatedHarnessComp, host, { player: legacyPlayer120 })
            resetObj(legacy120.stats)
            var t2 = Date.now()
            for (var m = 1; m <= 1200; ++m) {
                legacyPlayer120.tickUnthrottled(10.0 + m / 120.0)
            }
            var legacyMs120 = Date.now() - t2
            var beforeEvals120 = legacy120.stats.totalEvals

            var optPlayer120 = createTemporaryObject(mockPlayerComp, host)
            optPlayer120.reset(10.0)
            var optSkip120 = createTemporaryObject(optimizedSkipHarnessComp, host, { player: optPlayer120 })
            var optOv120 = createTemporaryObject(optimizedOverlayHarnessComp, host, {
                player: optPlayer120,
                plaqueShown: false,
                plaqueVisible: false,
                statsVisible: false,
                statsViewfinderMode: false,
                miniVisible: false,
                controlBarVisible: false,
                nextEpCardVisible: false
            })
            resetObj(optSkip120.stats)
            resetObj(optOv120.stats)
            var t3 = Date.now()
            for (var n = 1; n <= 1200; ++n) {
                optPlayer120.tickThrottled(10.0 + n / 120.0)
            }
            var optMs120 = Date.now() - t3
            var afterEvals120 = optSkip120.stats.regexEvals + optSkip120.stats.kindEvals + optSkip120.stats.actionObjAllocs
                + optOv120.stats.endingAtEvals + optOv120.stats.smpteEvals + optOv120.stats.miniWidthEvals
                + optOv120.stats.miniTextEvals + optOv120.stats.barProgressEvals + optOv120.stats.barCurTimeEvals
                + optOv120.stats.barRemTimeEvals + optOv120.stats.nextEpActiveEvals + optOv120.stats.nextEpTextEvals
                + optOv120.stats.ticketCueChecks

            console.info("[BENCH 60fps 600f] before=" + beforeEvals60 + " evals (" + beforeAllocs60 + " allocs, " + legacyMs60 + " ms)"
                         + " -> after=" + afterEvals60 + " evals (" + afterAllocs60 + " allocs, " + optMs60 + " ms)"
                         + " reduction=" + (100.0 * (beforeEvals60 - afterEvals60) / beforeEvals60).toFixed(2) + "%")
            console.info("[BENCH 120fps 1200f] before=" + beforeEvals120 + " evals (" + legacyMs120 + " ms)"
                         + " -> after=" + afterEvals120 + " evals (" + optMs120 + " ms)"
                         + " reduction=" + (100.0 * (beforeEvals120 - afterEvals120) / beforeEvals120).toFixed(2) + "%")

            verify(beforeEvals60 >= 6000)
            verify(afterEvals60 < 200)
            compare(afterAllocs60, 0)
            verify(beforeEvals120 >= 12000)
            verify(afterEvals120 < 200)
        }
    }
}
