import QtQuick
import QtQuick.Layouts

// LumaCinema v0.7 — 1:1 Port of chthollyphile/folia-major (wall.css + Lattice.css + blockTemplates.ts)
// Dedicated strictly to Storyboard Frame Exhibition (分镜展示墙):
//   - Exact 12x8 block templates (TEMPLATES[0..3] + flipX/flipY reflections + mixBlockCoords hash)
//   - Strict 0px sharp square tile corners (Lattice.css border-radius: 0), 8px tile gap
//   - Subtle dual-radial theme backdrop + outer vignette + background poster tint lifting on hover/focus
//   - Sharp top-left tabular-nums index badge (01, 02, 03...) + bottom shade + title/timecode copy
//   - Click any storyboard frame -> opens folia-major's expanded focus card (2px accent inner stroke,
//     layered subtitle quote, jump-to-scene replay, set-as-ticket-cover, 2-4 panel subtitle stitcher, delete)
Item {
    id: foliaWall
    clip: true

    signal playFrameRequested(string mediaPath, double timestampSec, string title)
    signal setCoverRequested(var frame)

    property int focusedIdx: -1
    property var selectedStitchIds: []
    property real camX: 0.0
    property real camY: 0.0
    property string filterMediaPath: ""   // empty = ALL storyboards; non-empty = THIS ticket's film storyboards!
    property string filterTitle: ""
    property bool generatingFilmFrames: false

    // Seamless Infinite Random Orthogonal (正) & Diagonal (斜) Looping Drift!
    property bool wallActive: false
    property bool autoDrift: true
    property real driftTargetVx: 22.0
    property real driftTargetVy: 15.0
    property real driftVx: 22.0
    property real driftVy: 15.0
    property real driftCycleElapsed: 0.0
    property string driftLabel: "斜向漫游"
    property int lastDriftIdx: -1

    readonly property var driftModes: [
        { vx:  26.0, vy:   0.0, label: "横向漫游 →" },
        { vx: -26.0, vy:   0.0, label: "横向漫游 ←" },
        { vx:   0.0, vy:  24.0, label: "纵向漫游 ↓" },
        { vx:   0.0, vy: -24.0, label: "纵向漫游 ↑" },
        { vx:  22.0, vy:  15.5, label: "斜向漫游 ↘" },
        { vx: -22.0, vy:  15.5, label: "斜向漫游 ↙" },
        { vx:  22.0, vy: -15.5, label: "斜向漫游 ↗" },
        { vx: -22.0, vy: -15.5, label: "斜向漫游 ↖" }
    ]

    function pickRandomDrift(immediate) {
        var idx = Math.floor(Math.random() * driftModes.length)
        if (idx === lastDriftIdx) idx = (idx + 1 + Math.floor(Math.random() * 3)) % driftModes.length
        lastDriftIdx = idx
        var m = driftModes[idx]
        driftTargetVx = m.vx
        driftTargetVy = m.vy
        driftLabel = m.label
        driftCycleElapsed = 0.0
        if (immediate) {
            driftVx = m.vx
            driftVy = m.vy
        }
    }

    Component.onCompleted: pickRandomDrift(true)

    readonly property bool daylight: !Theme.darkMode
    readonly property color wallBg: daylight ? "#fafaf9" : "#070707"
    readonly property color posterBg: daylight ? "#efeeec" : "#151417"
    readonly property color posterInk: daylight ? "#1c1917" : "#f7f4ee"
    readonly property color accentCol: daylight ? "#c94a38" : "#fd5c47"
    readonly property color secondaryCol: "#6a48ff"

    readonly property var frames: {
        var all = hub.scrapbookFrames || []
        if (!filterMediaPath || filterMediaPath.length === 0) return all
        var out = []
        for (var i = 0; i < all.length; ++i) {
            if (all[i] && String(all[i].mediaPath || "") === filterMediaPath) out.push(all[i])
        }
        return out
    }
    readonly property bool hasFocus: focusedIdx >= 0 && focusedIdx < frames.length
    readonly property var focusedFrame: hasFocus ? frames[focusedIdx] : null

    onFilterMediaPathChanged: {
        focusedIdx = -1
        camX = 0
        camY = 0
    }

    Connections {
        target: hub
        function onForgeFramesReady(ok, list, durationSec) {
            if (!foliaWall.generatingFilmFrames) return
            var mp = foliaWall.filterMediaPath
            var title = foliaWall.filterTitle || "未命名影片"
            foliaWall.generatingFilmFrames = false
            if (ok && mp.length > 0 && list && list.length > 0) {
                for (var i = 0; i < list.length; ++i) {
                    var f = list[i]
                    if (f && f.timestampSec !== undefined) {
                        hub.captureScrapbookFrame(mp, title, Number(f.timestampSec || 0), "", "分镜 #" + (i + 1))
                    }
                }
                hub.refreshScrapbook()
            }
        }
    }

    // Exact getBravaisScale from folia-major/src/library/suites/bravais/bravaisConstants.ts
    readonly property real wallScale: width < 640 ? 0.52 : (width < 1100 ? 0.64 : 0.76)
    readonly property real cellPx: Math.round(128 * wallScale)
    readonly property real gapPx: Math.max(5, Math.round(8 * wallScale))
    readonly property real pitchPx: cellPx + gapPx
    readonly property real blockW: 12 * pitchPx
    readonly property real blockH: 8 * pitchPx

    // Exact 12x8 TEMPLATES[0..3] straight from folia-major/src/components/wall/blockTemplates.ts
    readonly property var rawTemplates: [
        // Variant 0
        [
            { x: 0, y: 0, cols: 3, rows: 2 },
            { x: 3, y: 0, cols: 6, rows: 4 },
            { x: 9, y: 0, cols: 3, rows: 2 },
            { x: 0, y: 2, cols: 3, rows: 2 },
            { x: 9, y: 2, cols: 3, rows: 4 },
            { x: 0, y: 4, cols: 4, rows: 4 },
            { x: 4, y: 4, cols: 2, rows: 2 },
            { x: 6, y: 4, cols: 3, rows: 2 },
            { x: 4, y: 6, cols: 2, rows: 2 },
            { x: 6, y: 6, cols: 2, rows: 2 },
            { x: 8, y: 6, cols: 2, rows: 2 },
            { x: 10, y: 6, cols: 2, rows: 2 }
        ],
        // Variant 1
        [
            { x: 0, y: 0, cols: 2, rows: 3 },
            { x: 2, y: 0, cols: 2, rows: 3 },
            { x: 4, y: 0, cols: 2, rows: 3 },
            { x: 6, y: 0, cols: 6, rows: 4 },
            { x: 0, y: 3, cols: 6, rows: 2 },
            { x: 6, y: 4, cols: 2, rows: 4 },
            { x: 8, y: 4, cols: 2, rows: 4 },
            { x: 10, y: 4, cols: 2, rows: 2 },
            { x: 0, y: 5, cols: 2, rows: 3 },
            { x: 2, y: 5, cols: 2, rows: 3 },
            { x: 4, y: 5, cols: 2, rows: 3 },
            { x: 10, y: 6, cols: 2, rows: 2 }
        ],
        // Variant 2
        [
            { x: 0, y: 0, cols: 6, rows: 4 },
            { x: 6, y: 0, cols: 6, rows: 3 },
            { x: 6, y: 3, cols: 4, rows: 3 },
            { x: 10, y: 3, cols: 2, rows: 2 },
            { x: 0, y: 4, cols: 4, rows: 2 },
            { x: 4, y: 4, cols: 2, rows: 2 },
            { x: 10, y: 5, cols: 2, rows: 3 },
            { x: 0, y: 6, cols: 2, rows: 2 },
            { x: 2, y: 6, cols: 2, rows: 2 },
            { x: 4, y: 6, cols: 2, rows: 2 },
            { x: 6, y: 6, cols: 2, rows: 2 },
            { x: 8, y: 6, cols: 2, rows: 2 }
        ],
        // Variant 3
        [
            { x: 0, y: 0, cols: 2, rows: 2 },
            { x: 2, y: 0, cols: 2, rows: 2 },
            { x: 4, y: 0, cols: 4, rows: 3 },
            { x: 8, y: 0, cols: 2, rows: 4 },
            { x: 10, y: 0, cols: 2, rows: 4 },
            { x: 0, y: 2, cols: 2, rows: 3 },
            { x: 2, y: 2, cols: 2, rows: 2 },
            { x: 4, y: 3, cols: 4, rows: 3 },
            { x: 2, y: 4, cols: 2, rows: 2 },
            { x: 8, y: 4, cols: 4, rows: 4 },
            { x: 0, y: 5, cols: 2, rows: 3 },
            { x: 2, y: 6, cols: 6, rows: 2 }
        ]
    ]

    function mixBlockCoords(bc, br) {
        var v = ((bc * 0x9e3779b1) ^ (br * 0x85ebca6b)) | 0
        v = ((v ^ (v >>> 15)) * 0x2c1b3c6d) | 0
        v = (v ^ (v >>> 12)) >>> 0
        return v
    }

    // Exact 2x2 Periodic Seamlessly-Tileable World (periodW = 2*blockW, periodH = 2*blockH)
    // Guarantees infinite zero-seam wrap-around in straight (正) AND diagonal (斜) motion!
    readonly property real periodW: Math.max(300, blockW * 2)
    readonly property real periodH: Math.max(240, blockH * 2)

    function orientedSlots(bc, br) {
        var pc = ((bc % 2) + 2) % 2
        var pr = ((br % 2) + 2) % 2
        var tIdx = (((pc + pr * 2) % 4) + 4) % 4
        var refl = mixBlockCoords(pc, pr) % 4
        var base = rawTemplates[tIdx]
        var out = []
        for (var i = 0; i < base.length; ++i) {
            var s = base[i]
            var rx = (refl === 1 || refl === 3) ? (12 - s.x - s.cols) : s.x
            var ry = (refl === 2 || refl === 3) ? (8 - s.y - s.rows) : s.y
            out.push({ x: rx, y: ry, cols: s.cols, rows: s.rows })
        }
        return out
    }

    readonly property int gridBlocksX: Math.max(2, Math.min(3, Math.ceil(width / Math.max(300, blockW)) + 1))
    readonly property int gridBlocksY: Math.max(2, Math.min(3, Math.ceil(height / Math.max(240, blockH)) + 1))

    readonly property var wallTiles: {
        var list = frames
        var n = list.length
        var tiles = []
        for (var br = 0; br < gridBlocksY; ++br) {
            for (var bc = 0; bc < gridBlocksX; ++bc) {
                var pc = bc % 2
                var pr = br % 2
                var blockSlotOffset = (pr * 2 + pc) * 12
                var slots = orientedSlots(bc, br)
                for (var si = 0; si < slots.length; ++si) {
                    var sl = slots[si]
                    var periodicSeq = blockSlotOffset + si
                    var frameIdx = n > 0 ? (periodicSeq % n) : -1
                    tiles.push({
                        seq: br * 1000 + bc * 24 + si,
                        frameIdx: frameIdx,
                        frame: frameIdx >= 0 ? list[frameIdx] : null,
                        x: Math.round(bc * blockW + sl.x * pitchPx),
                        y: Math.round(br * blockH + sl.y * pitchPx),
                        w: Math.round(sl.cols * pitchPx - gapPx),
                        h: Math.round(sl.rows * pitchPx - gapPx),
                        large: (sl.cols * sl.rows) >= 16
                    })
                }
            }
        }
        return tiles
    }

    function wrapMod(v, mod) {
        return ((v % mod) + mod) % mod
    }

    HoverHandler { id: wallHover }

    // Continuous Seamless Infinite Loop Driver (GPU Translate on single world container, clean 30Hz Timer instead of 240Hz FrameAnimation!)
    Timer {
        id: foliaDriftTimer
        interval: 33
        repeat: true
        running: foliaWall.wallActive && foliaWall.autoDrift && !foliaWall.hasFocus
                 && foliaWall.frames.length > 0 && !Theme.reducedMotion
                 && (foliaWall.Window.window ? foliaWall.Window.window.active : true)
        onTriggered: {
            var stepDt = 0.033
            foliaWall.driftCycleElapsed += stepDt
            if (foliaWall.driftCycleElapsed >= 16.0) {
                foliaWall.pickRandomDrift(false)
            }
            var speedScale = wallHover.hovered ? 0.28 : 1.0
            var blend = 1.0 - Math.exp(-2.2 * stepDt)
            foliaWall.driftVx += (foliaWall.driftTargetVx * speedScale - foliaWall.driftVx) * blend
            foliaWall.driftVy += (foliaWall.driftTargetVy * speedScale - foliaWall.driftVy) * blend
            foliaWall.camX = foliaWall.wrapMod(foliaWall.camX + foliaWall.driftVx * stepDt, foliaWall.periodW)
            foliaWall.camY = foliaWall.wrapMod(foliaWall.camY + foliaWall.driftVy * stepDt, foliaWall.periodH)
        }
    }

    function toggleStitch(fid) {
        var next = selectedStitchIds.slice(0)
        var pos = next.indexOf(fid)
        if (pos >= 0) next.splice(pos, 1)
        else {
            if (next.length >= 4) next.shift()
            next.push(fid)
        }
        selectedStitchIds = next
    }

    function stitchSelected() {
        var picked = []
        for (var i = 0; i < selectedStitchIds.length; ++i) {
            for (var j = 0; j < frames.length; ++j) {
                if (frames[j].id === selectedStitchIds[i]) {
                    picked.push(frames[j])
                    break
                }
            }
        }
        if (picked.length > 0) {
            hub.stitchScrapbookFrames(picked, picked[0].title || "")
        }
    }

    function closeExpanded() {
        focusedIdx = -1
    }

    // =========================================================================
    // EXACT wall.css BACKGROUND + DUAL RADIAL ACCENT WASHES
    // =========================================================================
    Rectangle { anchors.fill: parent; color: foliaWall.wallBg }

    // Top-left & bottom-right quiet radial washes (wall.css lines 24-27)
    Canvas {
        id: bgWashCanvas
        anchors.fill: parent
        onWidthChanged: requestPaint()
        onHeightChanged: requestPaint()
        Connections {
            target: Theme
            function onDarkModeChanged() { bgWashCanvas.requestPaint() }
        }
        onPaint: {
            var ctx = getContext("2d")
            ctx.clearRect(0, 0, width, height)
            var g1 = ctx.createRadialGradient(width * 0.14, height * 0.12, 0, width * 0.14, height * 0.12, Math.max(width, height) * 0.34)
            g1.addColorStop(0.0, foliaWall.daylight ? "rgba(201,74,56,0.08)" : "rgba(253,92,71,0.14)")
            g1.addColorStop(1.0, "rgba(0,0,0,0)")
            ctx.fillStyle = g1; ctx.fillRect(0, 0, width, height)

            var g2 = ctx.createRadialGradient(width * 0.86, height * 0.82, 0, width * 0.86, height * 0.82, Math.max(width, height) * 0.38)
            g2.addColorStop(0.0, foliaWall.daylight ? "rgba(106,72,255,0.08)" : "rgba(106,72,255,0.18)")
            g2.addColorStop(1.0, "rgba(0,0,0,0)")
            ctx.fillStyle = g2; ctx.fillRect(0, 0, width, height)
        }
    }

    // Smooth infinite wrap-around wheel pan on the tiled storyboard wall
    WheelHandler {
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad | PointerDevice.TouchScreen
        onWheel: function(ev) {
            var dx = (ev.pixelDelta && Math.abs(ev.pixelDelta.x) > 0) ? -ev.pixelDelta.x : -(ev.angleDelta ? ev.angleDelta.x : 0) * 0.72
            var dy = (ev.pixelDelta && Math.abs(ev.pixelDelta.y) > 0) ? -ev.pixelDelta.y : -(ev.angleDelta ? ev.angleDelta.y : 0) * 0.72
            foliaWall.camX = foliaWall.wrapMod(foliaWall.camX + dx, foliaWall.periodW)
            foliaWall.camY = foliaWall.wrapMod(foliaWall.camY + dy, foliaWall.periodH)
            ev.accepted = true
        }
    }

    // =========================================================================
    // WORLD CANVAS: INFINITE SEAMLESS 12x8 STORYBOARD WALL (.lattice-world)
    // =========================================================================
    Item {
        id: wallWorld
        x: 0
        y: 0
        transform: Translate {
            x: Math.round(-foliaWall.camX)
            y: Math.round(-foliaWall.camY)
        }
        width: foliaWall.blockW * foliaWall.gridBlocksX
        height: foliaWall.blockH * foliaWall.gridBlocksY

        Repeater {
            model: foliaWall.wallTiles
            Item {
                id: tileRoot
                required property var modelData
                readonly property var fr: modelData.frame
                readonly property bool isCurrent: fr !== null && foliaWall.focusedIdx === modelData.frameIdx
                readonly property int stitchPos: fr ? foliaWall.selectedStitchIds.indexOf(fr.id) : -1

                x: modelData.x
                y: modelData.y
                width: modelData.w
                height: modelData.h
                z: isCurrent ? 8 : (tileMa.containsMouse ? 4 : 1)

                // .lattice-poster (STRICT 0px border-radius! Lattice.css line 25!)
                Rectangle {
                    anchors.fill: parent
                    radius: 0
                    color: foliaWall.posterBg
                    clip: true

                    // Storyboard still artwork (discrete sourceSize buckets prevent duplicate HD decodes!)
                    Image {
                        anchors.fill: parent
                        visible: !!(tileRoot.fr && tileRoot.fr.imagePath && tileRoot.fr.imagePath.length > 0)
                        source: (tileRoot.fr && tileRoot.fr.imagePath) ? ("file://" + tileRoot.fr.imagePath) : ""
                        fillMode: Image.PreserveAspectCrop
                        asynchronous: true
                        cache: true
                        sourceSize.width: tileRoot.modelData.large ? 480 : 280
                        smooth: true
                    }

                    // .lattice-poster-shade (wall.css line 198)
                    Rectangle {
                        visible: tileRoot.fr !== null
                        anchors.fill: parent
                        gradient: Gradient {
                            GradientStop { position: 0.34; color: foliaWall.daylight ? "#0dffffff" : "#0d000000" }
                            GradientStop { position: 0.56; color: foliaWall.daylight ? "#3dffffff" : "#3d000000" }
                            GradientStop { position: 1.0;  color: foliaWall.daylight ? "#e8ffffff" : "#eb000000" }
                        }
                    }

                    // .lattice-poster-tint (quiets unselected cards, lifts cleanly on hover/focus! wall.css lines 202-227)
                    Rectangle {
                        anchors.fill: parent
                        color: foliaWall.daylight ? "#121c1917" : "#161419"
                        opacity: (tileRoot.isCurrent || tileMa.containsMouse || tileRoot.stitchPos >= 0) ? 0.0 : (foliaWall.daylight ? 0.24 : 0.42)
                        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220 } }
                    }

                    // Subtle top hover sheen (.lattice-poster::after)
                    Rectangle {
                        anchors.fill: parent
                        opacity: tileMa.containsMouse ? 1.0 : 0.0
                        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 180 } }
                        gradient: Gradient {
                            GradientStop { position: 0.0; color: "#1affffff" }
                            GradientStop { position: 0.6; color: "#00ffffff" }
                        }
                    }

                    // .lattice-poster-badge (top:12px left:12px, sharp 0px corners, 11px 800 tabular-nums)
                    Rectangle {
                        visible: tileRoot.fr !== null
                        anchors.top: parent.top; anchors.left: parent.left; anchors.margins: 12
                        height: 22; width: Math.max(24, idxTxt.implicitWidth + 14)
                        radius: 0
                        color: (tileRoot.isCurrent || tileRoot.stitchPos >= 0)
                               ? (foliaWall.daylight ? "#d8ffffff" : "#cc000000")
                               : (foliaWall.daylight ? "#a8ffffff" : "#9e000000")
                        Text {
                            id: idxTxt; anchors.centerIn: parent
                            text: tileRoot.stitchPos >= 0
                                  ? ("拼图 · " + (tileRoot.stitchPos + 1))
                                  : ("0" + (tileRoot.modelData.frameIdx + 1)).slice(-2)
                            color: (tileRoot.isCurrent || tileRoot.stitchPos >= 0) ? foliaWall.accentCol : foliaWall.posterInk
                            font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.ExtraBold; font.letterSpacing: 1.0
                        }
                    }

                    // 5-Color Oklab Micro-Palette Hairline along very bottom edge of storyboard frame
                    Row {
                        visible: !!(tileRoot.fr && tileRoot.fr.palette && tileRoot.fr.palette.length > 0)
                        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                        height: 3
                        Repeater {
                            model: (tileRoot.fr && tileRoot.fr.palette) ? tileRoot.fr.palette : []
                            Rectangle {
                                required property string modelData
                                width: parent.width / Math.max(1, (tileRoot.fr.palette || []).length)
                                height: 3; color: modelData
                            }
                        }
                    }

                    // .lattice-poster-copy (bottom-left crisp typography)
                    Column {
                        visible: tileRoot.fr !== null
                        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                        anchors.leftMargin: 14; anchors.rightMargin: 14; anchors.bottomMargin: 12
                        spacing: 3
                        Text {
                            width: parent.width
                            text: tileRoot.fr ? (tileRoot.fr.title || "未命名影片") : ""
                            color: foliaWall.posterInk
                            font.family: Theme.fontSans
                            font.pixelSize: tileRoot.modelData.large ? 20 : 13
                            font.weight: Font.Bold
                            elide: Text.ElideRight
                        }
                        Text {
                            width: parent.width
                            text: tileRoot.fr
                                  ? ("TC " + Theme.formatTime(tileRoot.fr.timestampSec || 0)
                                     + (tileRoot.fr.subtitleText ? (" · " + tileRoot.fr.subtitleText) : ""))
                                  : ""
                            color: foliaWall.daylight ? "#57534e" : "#b8b4ac"
                            font.family: Theme.fontMono; font.pixelSize: 10; elide: Text.ElideRight
                        }
                    }

                    // .lattice-poster.is-current::before (2px inward accent stroke)
                    Rectangle {
                        visible: tileRoot.isCurrent || tileRoot.stitchPos >= 0
                        anchors.fill: parent; radius: 0; color: "transparent"
                        border.width: 2; border.color: foliaWall.accentCol
                    }

                    MouseArea {
                        id: tileMa
                        anchors.fill: parent; hoverEnabled: true
                        cursorShape: tileRoot.fr ? Qt.PointingHandCursor : Qt.ArrowCursor
                        onClicked: {
                            if (tileRoot.fr) {
                                foliaWall.focusedIdx = tileRoot.modelData.frameIdx
                            }
                        }
                    }
                }
            }
        }
    }

    // Subtle edge vignette (wall.css lines 52-64)
    Rectangle {
        anchors.fill: parent; z: 6; enabled: false
        color: "transparent"
        border.width: 1; border.color: foliaWall.daylight ? "#14000000" : "#22000000"
    }

    // Quiet sharp Folia filter indicator (visible ONLY when viewing a single ticket's film storyboards)
    Rectangle {
        visible: foliaWall.filterMediaPath.length > 0
        z: 18
        anchors.top: parent.top; anchors.right: parent.right
        anchors.topMargin: 64; anchors.rightMargin: 20
        height: 28; width: scopeRow.implicitWidth + 20; radius: 0
        color: foliaWall.daylight ? "#e8fafaf9" : "#d80c0c0e"
        border.width: 1; border.color: foliaWall.accentCol

        Row {
            id: scopeRow; anchors.centerIn: parent; spacing: 10
            Text {
                text: (foliaWall.filterTitle || "当前影片") + " · " + foliaWall.frames.length + " 帧分镜"
                color: foliaWall.posterInk; font.family: Theme.fontSans; font.pixelSize: 11; font.weight: Font.Medium
                anchors.verticalCenter: parent.verticalCenter
            }
            Rectangle { width: 1; height: 11; color: foliaWall.posterInk; opacity: 0.25; anchors.verticalCenter: parent.verticalCenter }
            Text {
                text: "全部"
                color: scopeAllMa.containsMouse ? foliaWall.accentCol : foliaWall.posterInk
                opacity: scopeAllMa.containsMouse ? 1.0 : 0.72
                font.pixelSize: 11; font.weight: Font.DemiBold
                anchors.verticalCenter: parent.verticalCenter
                MouseArea {
                    id: scopeAllMa; anchors.fill: parent; anchors.margins: -4; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    onClicked: { foliaWall.filterMediaPath = ""; foliaWall.filterTitle = "" }
                }
            }
        }
    }

    // Empty Storyboard Wall Notice (clean .lattice-empty styling from Lattice.css)
    Column {
        visible: foliaWall.frames.length === 0
        z: 10
        anchors.centerIn: parent
        spacing: 10
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: foliaWall.filterMediaPath.length > 0
                  ? ("「" + (foliaWall.filterTitle || "该影片") + "」暂无分镜帧")
                  : "分镜墙暂无静帧"
            color: foliaWall.posterInk; font.family: Theme.fontSans; font.pixelSize: 17; font.weight: Font.Bold; font.letterSpacing: 1.4
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: foliaWall.filterMediaPath.length > 0
                  ? "可直接从该片自动抽取 10 帧分镜，或向右滑动返回莱茵档案阵列"
                  : "锻造票根时保存剩余抽卡，或观影时按 Shift+G 定格名场面，即自动陈列于此"
            color: foliaWall.posterInk; opacity: 0.55; font.pixelSize: 12
        }
        Row {
            visible: foliaWall.filterMediaPath.length > 0
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: 12
            Rectangle {
                height: 32; width: genLbl.implicitWidth + 24; radius: 0
                color: genMa.containsMouse ? foliaWall.accentCol : foliaWall.posterInk
                Text {
                    id: genLbl; anchors.centerIn: parent
                    text: foliaWall.generatingFilmFrames ? "正在抽取分镜…" : "从该片抽取 10 帧分镜"
                    color: foliaWall.wallBg; font.pixelSize: 12; font.weight: Font.DemiBold
                }
                MouseArea {
                    id: genMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    enabled: !foliaWall.generatingFilmFrames
                    onClicked: {
                        foliaWall.generatingFilmFrames = true
                        hub.extractForgeFrames(foliaWall.filterMediaPath, 10, false)
                    }
                }
            }
            Rectangle {
                height: 32; width: allLbl.implicitWidth + 20; radius: 0
                color: "transparent"; border.width: 1; border.color: foliaWall.posterInk; opacity: 0.72
                Text { id: allLbl; anchors.centerIn: parent; text: "查看全部分镜"; color: foliaWall.posterInk; font.pixelSize: 12 }
                MouseArea {
                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                    onClicked: { foliaWall.filterMediaPath = ""; foliaWall.filterTitle = "" }
                }
            }
        }
    }

    // Minimal folia-major bottom-right drift direction / pause control (0px sharp corner!)
    Row {
        visible: foliaWall.frames.length > 0 && !foliaWall.hasFocus
        z: 18
        anchors.right: parent.right; anchors.bottom: parent.bottom
        anchors.rightMargin: 18; anchors.bottomMargin: 18
        spacing: 6

        Rectangle {
            height: 28; width: driftDirLbl.implicitWidth + 18; radius: 0
            color: foliaWall.daylight ? "#e8fafaf9" : "#cc0c0c0e"
            border.width: 1; border.color: driftDirMa.containsMouse ? foliaWall.accentCol : (foliaWall.daylight ? "#221c1917" : "#28ffffff")
            Accessible.role: Accessible.Button; Accessible.name: "随机切换分镜墙流动方向"
            Text {
                id: driftDirLbl; anchors.centerIn: parent
                text: foliaWall.autoDrift ? foliaWall.driftLabel : "已暂停漫游"
                color: driftDirMa.containsMouse ? foliaWall.accentCol : foliaWall.posterInk
                font.family: Theme.fontMono; font.pixelSize: 10
            }
            MouseArea {
                id: driftDirMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                onClicked: {
                    foliaWall.autoDrift = true
                    foliaWall.pickRandomDrift(false)
                }
            }
        }

        Rectangle {
            width: 28; height: 28; radius: 0
            color: foliaWall.daylight ? "#e8fafaf9" : "#cc0c0c0e"
            border.width: 1; border.color: driftPauseMa.containsMouse ? foliaWall.accentCol : (foliaWall.daylight ? "#221c1917" : "#28ffffff")
            Accessible.role: Accessible.Button; Accessible.name: foliaWall.autoDrift ? "暂停分镜墙流动" : "继续分镜墙流动"
            VectorIcon {
                anchors.centerIn: parent
                name: foliaWall.autoDrift ? "pause" : "play"
                size: 11
                color: driftPauseMa.containsMouse ? foliaWall.accentCol : foliaWall.posterInk
            }
            MouseArea {
                id: driftPauseMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                onClicked: foliaWall.autoDrift = !foliaWall.autoDrift
            }
        }
    }

    // Floating Stitch Bar (appears ONLY when user has picked 1..4 frames for multi-panel stitch)
    Rectangle {
        visible: foliaWall.selectedStitchIds.length > 0
        z: 22
        anchors.bottom: parent.bottom; anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottomMargin: 20
        height: 36; width: stitchBarRow.implicitWidth + 24
        radius: 0
        color: foliaWall.daylight ? "#f4f2ed" : "#121215"
        border.width: 1; border.color: foliaWall.accentCol

        Row {
            id: stitchBarRow; anchors.centerIn: parent; spacing: 14
            Text {
                text: "已选 " + foliaWall.selectedStitchIds.length + " 帧分镜"
                color: foliaWall.posterInk; font.family: Theme.fontMono; font.pixelSize: 11
                anchors.verticalCenter: parent.verticalCenter
            }
            Text {
                text: "拼接长图"
                color: foliaWall.accentCol; font.pixelSize: 12; font.weight: Font.Bold
                anchors.verticalCenter: parent.verticalCenter
                MouseArea { anchors.fill: parent; anchors.margins: -4; cursorShape: Qt.PointingHandCursor; onClicked: foliaWall.stitchSelected() }
            }
            Text {
                text: "清空"
                color: foliaWall.posterInk; opacity: 0.65; font.pixelSize: 11
                anchors.verticalCenter: parent.verticalCenter
                MouseArea { anchors.fill: parent; anchors.margins: -4; cursorShape: Qt.PointingHandCursor; onClicked: foliaWall.selectedStitchIds = [] }
            }
        }
    }

    // =========================================================================
    // FOLIA-MAJOR EXPANDED 6x6 FOCUS CARD OVERLAY (.lattice-poster.is-expanded)
    // =========================================================================
    Item {
        id: expandedFocusOverlay
        anchors.fill: parent
        z: 30
        opacity: foliaWall.hasFocus ? 1.0 : 0.0
        visible: opacity > 0.01
        enabled: foliaWall.hasFocus
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 200; easing.type: Easing.OutCubic } }

        Rectangle {
            anchors.fill: parent
            color: foliaWall.daylight ? "#b8fafaf9" : "#c8070707"
            MouseArea { anchors.fill: parent; onClicked: foliaWall.closeExpanded() }
        }

        // Sharp-cornered 6x6 Expanded Storyboard Card (exact folia-major visual!)
        Rectangle {
            id: focusCard
            anchors.centerIn: parent
            width: Math.min(720, foliaWall.width - 72)
            height: Math.min(480, foliaWall.height - 128)
            radius: 0
            color: foliaWall.posterBg
            border.width: 2; border.color: foliaWall.accentCol
            clip: true
            scale: foliaWall.hasFocus ? 1.0 : 0.94
            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: 260; easing.type: Easing.OutExpo } }

            MouseArea { anchors.fill: parent }

            Image {
                anchors.fill: parent
                source: (foliaWall.focusedFrame && foliaWall.focusedFrame.imagePath) ? ("file://" + foliaWall.focusedFrame.imagePath) : ""
                fillMode: Image.PreserveAspectCrop; asynchronous: true; sourceSize.width: 1280
            }

            // Exact .lattice-poster.is-expanded .lattice-poster-shade (bottom band + left legibility wash)
            Rectangle {
                anchors.fill: parent
                gradient: Gradient {
                    GradientStop { position: 0.0;  color: "#52000000" }
                    GradientStop { position: 0.55; color: "#28000000" }
                    GradientStop { position: 1.0;  color: "#e6000000" }
                }
            }

            // Top-left sharp status badge ("分镜聚焦 · 03")
            Rectangle {
                anchors.top: parent.top; anchors.left: parent.left; anchors.margins: 18
                height: 24; width: focusBadgeTxt.implicitWidth + 16; radius: 0
                color: "#cc000000"
                Text {
                    id: focusBadgeTxt; anchors.centerIn: parent
                    text: "分镜聚焦 · " + ("0" + (foliaWall.focusedIdx + 1)).slice(-2) + " / " + ("0" + foliaWall.frames.length).slice(-2)
                    color: foliaWall.accentCol; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.ExtraBold; font.letterSpacing: 1.0
                }
            }

            // Top-right close X
            Rectangle {
                anchors.top: parent.top; anchors.right: parent.right; anchors.margins: 18
                width: 28; height: 28; radius: 0; color: "#a8000000"
                VectorIcon { anchors.centerIn: parent; name: "close"; size: 13; color: "#f7f4ee" }
                MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: foliaWall.closeExpanded() }
            }

            // Center-Left Subtitle Quote (if captured with Shift+G)
            Text {
                visible: !!(foliaWall.focusedFrame && foliaWall.focusedFrame.subtitleText && foliaWall.focusedFrame.subtitleText.length > 0)
                anchors.left: parent.left; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                anchors.leftMargin: 28; anchors.rightMargin: 28
                text: foliaWall.focusedFrame ? ("「" + foliaWall.focusedFrame.subtitleText + "」") : ""
                color: "#f7f4ee"; font.family: Theme.fontSans; font.pixelSize: 22; font.weight: Font.Bold; lineHeight: 1.35
                wrapMode: Text.Wrap
            }

            // Bottom Expanded Copy + Action Chrome (.lattice-poster-controls)
            Column {
                anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                anchors.margins: 24; spacing: 14

                Column {
                    width: parent.width; spacing: 4
                    Text {
                        width: parent.width
                        text: foliaWall.focusedFrame ? (foliaWall.focusedFrame.title || "未命名影片") : ""
                        color: "#f7f4ee"; font.family: Theme.fontSans; font.pixelSize: 26; font.weight: Font.Bold; elide: Text.ElideRight
                    }
                    Text {
                        width: parent.width
                        text: foliaWall.focusedFrame
                              ? ("TC " + Theme.formatTime(foliaWall.focusedFrame.timestampSec || 0)
                                 + (foliaWall.focusedFrame.note ? ("  ·  " + foliaWall.focusedFrame.note) : ""))
                              : ""
                        color: "#b8b4ac"; font.family: Theme.fontMono; font.pixelSize: 12; elide: Text.ElideRight
                    }
                }

                // 5-Color Oklab Palette Swatches
                Row {
                    visible: !!(foliaWall.focusedFrame && foliaWall.focusedFrame.palette && foliaWall.focusedFrame.palette.length > 0)
                    spacing: 4
                    Repeater {
                        model: (foliaWall.focusedFrame && foliaWall.focusedFrame.palette) ? foliaWall.focusedFrame.palette : []
                        Rectangle { required property string modelData; width: 28; height: 6; color: modelData }
                    }
                }

                // Action Row
                Row {
                    spacing: 10
                    Rectangle {
                        height: 34; width: fpPlayRow.implicitWidth + 24; radius: 0
                        color: fpPlayMa.containsMouse ? foliaWall.accentCol : "#f7f4ee"
                        Row {
                            id: fpPlayRow; anchors.centerIn: parent; spacing: 7
                            VectorIcon { name: "play"; size: 12; color: "#070707"; anchors.verticalCenter: parent.verticalCenter }
                            Text { text: "从此帧播放"; color: "#070707"; font.pixelSize: 12; font.weight: Font.Bold; anchors.verticalCenter: parent.verticalCenter }
                        }
                        MouseArea {
                            id: fpPlayMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                if (!foliaWall.focusedFrame) return
                                var fr = foliaWall.focusedFrame
                                foliaWall.closeExpanded()
                                foliaWall.playFrameRequested(fr.mediaPath || "", Number(fr.timestampSec || 0), fr.title || "")
                            }
                        }
                    }

                    Rectangle {
                        height: 34; width: fpCovLbl.implicitWidth + 20; radius: 0
                        color: fpCovMa.containsMouse ? "#30ffffff" : "#18ffffff"
                        border.width: 1; border.color: "#55ffffff"
                        Text { id: fpCovLbl; anchors.centerIn: parent; text: "设为票面主画"; color: "#f7f4ee"; font.pixelSize: 12 }
                        MouseArea {
                            id: fpCovMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                if (foliaWall.focusedFrame) foliaWall.setCoverRequested(foliaWall.focusedFrame)
                            }
                        }
                    }

                    Rectangle {
                        readonly property bool picked: foliaWall.focusedFrame && foliaWall.selectedStitchIds.indexOf(foliaWall.focusedFrame.id) >= 0
                        height: 34; width: fpStLbl.implicitWidth + 20; radius: 0
                        color: picked ? foliaWall.accentCol : (fpStMa.containsMouse ? "#30ffffff" : "#18ffffff")
                        border.width: 1; border.color: picked ? foliaWall.accentCol : "#55ffffff"
                        Text { id: fpStLbl; anchors.centerIn: parent; text: parent.picked ? "已选入拼图" : "加入拼图"; color: "#ffffff"; font.pixelSize: 12 }
                        MouseArea {
                            id: fpStMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                if (foliaWall.focusedFrame) foliaWall.toggleStitch(foliaWall.focusedFrame.id)
                            }
                        }
                    }

                    Rectangle {
                        height: 34; width: fpDelLbl.implicitWidth + 20; radius: 0
                        color: fpDelMa.containsMouse ? "#44dc2626" : "transparent"
                        border.width: 1; border.color: "#44ffffff"
                        Text { id: fpDelLbl; anchors.centerIn: parent; text: "删除"; color: "#fca5a5"; font.pixelSize: 12 }
                        MouseArea {
                            id: fpDelMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                if (!foliaWall.focusedFrame) return
                                var id = foliaWall.focusedFrame.id
                                foliaWall.closeExpanded()
                                hub.deleteScrapbookFrame(id)
                            }
                        }
                    }
                }
            }
        }
    }
}
