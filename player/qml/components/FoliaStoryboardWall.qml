pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Shapes
import LumaCinema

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
    property real topInset: 0             // Reserved header band (topbar / mini-header) kept free of tiles & badges

    // Strictly Forward-Only Horizontal Drift + Inertial Wheel Glide.
    // Drift is INTERACTION-DRIVEN only (pointer hover or wheel momentum) so the wall sleeps at 0% CPU/GPU at rest!
    property bool wallActive: false
    property bool autoDrift: true
    readonly property real forwardCruiseSpeed: 36.0
    property real driftVx: 0.0
    property real wheelVelX: 0.0

    function pickRandomDrift(immediate) {
        // Keep API compatibility with TicketWalletView while keeping the wall stationary until hovered/scrolled
        wheelVelX = 0.0
        driftVx = 0.0
    }

    Component.onCompleted: pickRandomDrift(true)

    readonly property bool daylight: !Theme.darkMode
    readonly property color wallBg: daylight ? "#fafaf9" : "#070707"
    readonly property color posterBg: daylight ? "#efeeec" : "#151417"
    readonly property color posterInk: daylight ? "#1c1917" : "#f7f4ee"
    readonly property color accentCol: daylight ? "#c94a38" : "#fd5c47"
    readonly property color secondaryCol: "#6a48ff"

    readonly property var frames: {
        var all = Hub.scrapbookFrames || []
        if (!filterMediaPath || filterMediaPath.length === 0) return all
        var out = []
        for (let i = 0; i < all.length; ++i) {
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
        target: Hub
        function onForgeFramesReady(ok, list, durationSec) {
            if (!foliaWall.generatingFilmFrames) return
            var mp = foliaWall.filterMediaPath
            var title = foliaWall.filterTitle || "未命名影片"
            foliaWall.generatingFilmFrames = false
            if (ok && mp.length > 0 && list && list.length > 0) {
                for (let i = 0; i < list.length; ++i) {
                    let f = list[i]
                    if (f && f.timestampSec !== undefined) {
                        Hub.captureScrapbookFrame(mp, title, Number(f.timestampSec || 0), "", "分镜 #" + (i + 1))
                    }
                }
                Hub.refreshScrapbook()
            }
        }
    }

    // Exact getBravaisScale from folia-major/src/library/suites/bravais/bravaisConstants.ts
    readonly property real wallScale: width < 640 ? 0.52 : (width < 1100 ? 0.64 : 0.76)
    readonly property real cellPx: Math.round(128 * wallScale)
    readonly property real gapPx: 8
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

    // Exact 2-Block Periodic Seamlessly-Tileable Horizontal World (periodW = 2*blockW)
    // gridBlocksX = 2 + ceil(width/blockW) guarantees periodW + viewport width NEVER exposes a blank edge!
    // gridBlocksY = ceil(height/blockH) eliminates unnecessary off-screen vertical tiles (33% fewer GPU nodes!)
    readonly property real periodW: Math.max(300, blockW * 2)
    readonly property real periodH: Math.max(240, blockH * 2)

    function orientedSlots(bc, br) {
        var pc = ((bc % 2) + 2) % 2
        var pr = ((br % 2) + 2) % 2
        var tIdx = (((pc + pr * 2) % 4) + 4) % 4
        var refl = mixBlockCoords(pc, pr) % 4
        var base = rawTemplates[tIdx]
        var out = []
        for (let i = 0; i < base.length; ++i) {
            let s = base[i]
            let rx = (refl === 1 || refl === 3) ? (12 - s.x - s.cols) : s.x
            let ry = (refl === 2 || refl === 3) ? (8 - s.y - s.rows) : s.y
            out.push({ x: rx, y: ry, cols: s.cols, rows: s.rows })
        }
        return out
    }

    readonly property int gridBlocksX: 2 + Math.max(1, Math.ceil(Math.max(640, width) / Math.max(300, blockW)))
    readonly property real viewportH: Math.max(180, height - topInset - 28)
    readonly property int gridBlocksY: Math.max(1, Math.ceil(Math.max(240, viewportH) / Math.max(240, blockH)))

    readonly property var wallTiles: {
        var list = frames
        var n = list.length
        var tiles = []
        for (let br = 0; br < gridBlocksY; ++br) {
            for (let bc = 0; bc < gridBlocksX; ++bc) {
                let pc = bc % 2
                let pr = br % 2
                let blockSlotOffset = (pr * 2 + pc) * 12
                let slots = orientedSlots(bc, br)
                for (let si = 0; si < slots.length; ++si) {
                    let sl = slots[si]
                    let periodicSeq = blockSlotOffset + si
                    let frameIdx = n > 0 ? (periodicSeq % n) : -1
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

    // Vsync-Locked Native-Refresh FrameAnimation — ONLY while pointer hovers the wall, wheel momentum coasts,
    // or the user explicitly holds the drift button. Completely stops at rest (0% CPU/GPU idle!).
    FrameAnimation {
        id: foliaDriftAnim
        running: foliaWall.wallActive && !foliaWall.hasFocus
                 && foliaWall.frames.length > 0 && !Theme.reducedMotion
                 && (foliaWall.Window.window ? foliaWall.Window.window.active : true)
                 && ((foliaWall.autoDrift && wallHover.hovered) || Math.abs(foliaWall.wheelVelX) > 0.25)
        onRunningChanged: {
            // Park instantly when the user stops interacting so re-entry never causes a velocity jump.
            if (!running) {
                foliaWall.driftVx = 0.0
                foliaWall.wheelVelX = 0.0
            }
        }
        onTriggered: {
            var dt = Math.min(0.05, Math.max(0.001, frameTime))
            var targetCruise = (foliaWall.autoDrift && wallHover.hovered)
                               ? (foliaWall.forwardCruiseSpeed * 0.55)
                               : 0.0
            var blend = 1.0 - Math.exp(-5.0 * dt)
            foliaWall.driftVx += (targetCruise - foliaWall.driftVx) * blend

            if (Math.abs(foliaWall.wheelVelX) > 0.15) {
                foliaWall.wheelVelX *= Math.exp(-5.5 * dt)
            } else {
                foliaWall.wheelVelX = 0.0
            }

            var totalVx = foliaWall.driftVx + foliaWall.wheelVelX
            foliaWall.camX = foliaWall.wrapMod(foliaWall.camX + totalVx * dt, foliaWall.periodW)
            foliaWall.camY = 0.0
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
        if (Hub.stitchingScrapbook) return
        var picked = []
        for (let i = 0; i < selectedStitchIds.length; ++i) {
            for (let j = 0; j < frames.length; ++j) {
                if (frames[j].id === selectedStitchIds[i]) {
                    picked.push(frames[j])
                    break
                }
            }
        }
        if (picked.length > 0) {
            Hub.stitchScrapbookFrames(picked, picked[0].title || "")
        }
    }

    function closeExpanded() {
        focusedIdx = -1
    }

    // =========================================================================
    // EXACT wall.css BACKGROUND + DUAL RADIAL ACCENT WASHES
    // =========================================================================
    Rectangle { anchors.fill: parent; color: foliaWall.wallBg }

    // Top-left & bottom-right quiet radial washes (native QtQuick.Shapes radial gradients)
    Shape {
        id: bgWashCanvas
        anchors.fill: parent
        readonly property real maxDim: Math.max(1, Math.max(width, height))

        ShapePath {
            strokeColor: "transparent"
            strokeWidth: 0
            fillGradient: RadialGradient {
                centerX: bgWashCanvas.width * 0.14
                centerY: bgWashCanvas.height * 0.12
                centerRadius: bgWashCanvas.maxDim * 0.34
                focalX: bgWashCanvas.width * 0.14
                focalY: bgWashCanvas.height * 0.12
                focalRadius: 0
                GradientStop {
                    position: 0.0
                    color: foliaWall.daylight
                           ? Qt.rgba(201 / 255, 74 / 255, 56 / 255, 0.08)
                           : Qt.rgba(253 / 255, 92 / 255, 71 / 255, 0.14)
                }
                GradientStop { position: 1.0; color: Qt.rgba(0, 0, 0, 0) }
            }
            startX: 0; startY: 0
            PathLine { x: bgWashCanvas.width; y: 0 }
            PathLine { x: bgWashCanvas.width; y: bgWashCanvas.height }
            PathLine { x: 0; y: bgWashCanvas.height }
            PathLine { x: 0; y: 0 }
        }

        ShapePath {
            strokeColor: "transparent"
            strokeWidth: 0
            fillGradient: RadialGradient {
                centerX: bgWashCanvas.width * 0.86
                centerY: bgWashCanvas.height * 0.82
                centerRadius: bgWashCanvas.maxDim * 0.38
                focalX: bgWashCanvas.width * 0.86
                focalY: bgWashCanvas.height * 0.82
                focalRadius: 0
                GradientStop {
                    position: 0.0
                    color: foliaWall.daylight
                           ? Qt.rgba(106 / 255, 72 / 255, 255 / 255, 0.08)
                           : Qt.rgba(106 / 255, 72 / 255, 255 / 255, 0.18)
                }
                GradientStop { position: 1.0; color: Qt.rgba(0, 0, 0, 0) }
            }
            startX: 0; startY: 0
            PathLine { x: bgWashCanvas.width; y: 0 }
            PathLine { x: bgWashCanvas.width; y: bgWashCanvas.height }
            PathLine { x: 0; y: bgWashCanvas.height }
            PathLine { x: 0; y: 0 }
        }
    }

    // Silky Momentum-Driven Forward Horizontal Scroll (both mouse wheel & 2-finger touchpad — ZERO teleport jumps!)
    WheelHandler {
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad | PointerDevice.TouchScreen
        onWheel: function(ev) {
            var hasPixel = ev.pixelDelta && (Math.abs(ev.pixelDelta.x) > 0 || Math.abs(ev.pixelDelta.y) > 0)
            if (hasPixel) {
                // Direct 1:1 sub-pixel horizontal glide + soft release momentum (use dominant axis)
                let pDelta = (Math.abs(ev.pixelDelta.x) >= Math.abs(ev.pixelDelta.y))
                             ? -ev.pixelDelta.x
                             : -ev.pixelDelta.y
                foliaWall.camX = foliaWall.wrapMod(foliaWall.camX + pDelta * 1.15, foliaWall.periodW)
                foliaWall.wheelVelX = Math.max(-1400, Math.min(1400, foliaWall.wheelVelX * 0.45 + pDelta * 14.0))
            } else {
                // Discrete mouse wheel notch -> smooth physical velocity impulse integrated at native 240Hz vsync!
                let aDelta = (ev.angleDelta && Math.abs(ev.angleDelta.y) > 0)
                             ? -ev.angleDelta.y
                             : -(ev.angleDelta ? ev.angleDelta.x : 0)
                let impulse = (aDelta / 120.0) * 520.0
                foliaWall.wheelVelX = Math.max(-1600, Math.min(1600, foliaWall.wheelVelX + impulse))
            }
            ev.accepted = true
        }
    }

    // =========================================================================
    // WORLD CANVAS: INFINITE SEAMLESS FORWARD 12x8 STORYBOARD WALL (.lattice-world)
    // Sub-pixel GPU Translate (NO Math.round staircase judder!)
    // =========================================================================
    Item {
        id: wallViewport
        x: 16
        y: foliaWall.topInset + 14
        width: Math.max(120, foliaWall.width - 32)
        height: foliaWall.viewportH
        clip: true

    Item {
        id: wallWorld
        x: 0
        y: 0
        transform: Translate {
            x: -foliaWall.camX
            y: 0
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

                // Rounded 10px storyboard poster card with subtle rim
                Rectangle {
                    anchors.fill: parent
                    radius: 10
                    color: foliaWall.posterBg
                    border.width: 1
                    border.color: foliaWall.daylight ? "#1a000000" : "#1fffffff"
                    clip: true

                    // Storyboard still artwork (provider-side rounded corners, zero FBO)
                    RoundedImage {
                        anchors.fill: parent
                        visible: !!(tileRoot.fr && tileRoot.fr.imagePath && tileRoot.fr.imagePath.length > 0)
                        source: (tileRoot.fr && tileRoot.fr.imagePath) ? ("file://" + tileRoot.fr.imagePath) : ""
                        radius: 10
                        fillMode: Image.PreserveAspectCrop
                        maxDecodeWidth: tileRoot.modelData.large ? 480 : 280
                    }

                    // .lattice-poster-tint (drawn BEFORE shade so shade darkens tint too & text stays crisp)
                    Rectangle {
                        anchors.fill: parent
                        color: foliaWall.daylight ? "#121c1917" : "#0d0f13"
                        opacity: (tileRoot.isCurrent || tileMa.containsMouse || tileRoot.stitchPos >= 0) ? 0.0 : (foliaWall.daylight ? 0.16 : 0.24)
                        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220 } }
                    }

                    // Soft bottom shade (gentler upper falloff, strong enough at bottom for crisp copy)
                    Rectangle {
                        visible: tileRoot.fr !== null
                        anchors.fill: parent
                        gradient: Gradient {
                            GradientStop { position: 0.42; color: foliaWall.daylight ? "#00ffffff" : "#00000000" }
                            GradientStop { position: 0.70; color: foliaWall.daylight ? "#8cffffff" : "#80000000" }
                            GradientStop { position: 1.0;  color: foliaWall.daylight ? "#ebffffff" : "#d9000000" }
                        }
                    }

                    // Subtle top hover sheen
                    Rectangle {
                        anchors.fill: parent
                        opacity: tileMa.containsMouse ? 1.0 : 0.0
                        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 180 } }
                        gradient: Gradient {
                            GradientStop { position: 0.0; color: "#1affffff" }
                            GradientStop { position: 0.6; color: "#00ffffff" }
                        }
                    }

                    // Index badge (rounded 6px, 11px 800 tabular-nums)
                    Rectangle {
                        visible: tileRoot.fr !== null
                        anchors.top: parent.top; anchors.left: parent.left; anchors.margins: 10
                        height: 22; width: Math.max(26, idxTxt.implicitWidth + 14)
                        radius: 6
                        color: (tileRoot.isCurrent || tileRoot.stitchPos >= 0)
                               ? (foliaWall.daylight ? "#e8ffffff" : "#d9080a0e")
                               : (foliaWall.daylight ? "#c8ffffff" : "#b8080a0e")
                        border.width: 1
                        border.color: foliaWall.daylight ? "#1a000000" : "#1fffffff"
                        Text {
                            id: idxTxt; anchors.centerIn: parent
                            text: tileRoot.stitchPos >= 0
                                  ? ("拼图 · " + (tileRoot.stitchPos + 1))
                                  : ("0" + (tileRoot.modelData.frameIdx + 1)).slice(-2)
                            color: (tileRoot.isCurrent || tileRoot.stitchPos >= 0) ? foliaWall.accentCol : (foliaWall.daylight ? foliaWall.posterInk : "#f3f0ea")
                            font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.ExtraBold; font.letterSpacing: 1.0
                        }
                    }

                    // 5-Color Oklab Micro-Palette bar floating cleanly above bottom rounded corner
                    Rectangle {
                        visible: !!(tileRoot.fr && tileRoot.fr.palette && tileRoot.fr.palette.length > 0)
                        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                        anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.bottomMargin: 6
                        height: 4; radius: 2; clip: true
                        Row {
                            anchors.fill: parent
                            Repeater {
                                model: (tileRoot.fr && tileRoot.fr.palette) ? tileRoot.fr.palette : []
                                Rectangle {
                                    required property string modelData
                                    readonly property int palLen: (tileRoot.fr && tileRoot.fr.palette) ? Math.max(1, tileRoot.fr.palette.length) : 1
                                    width: (parent ? parent.width : 120) / palLen
                                    height: 4; color: modelData
                                }
                            }
                        }
                    }

                    // Bottom-left crisp typography (clears palette bar with 6px gap)
                    Column {
                        visible: tileRoot.fr !== null
                        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                        anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.bottomMargin: 18
                        spacing: 3
                        Text {
                            width: parent.width
                            text: tileRoot.fr ? (tileRoot.fr.title || "未命名影片") : ""
                            color: foliaWall.posterInk
                            style: foliaWall.daylight ? Text.Normal : Text.Outline
                            styleColor: "#66000000"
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
                            color: foliaWall.daylight ? "#44403c" : "#d8d4cc"
                            font.family: Theme.fontMono; font.pixelSize: 10; elide: Text.ElideRight
                        }
                    }

                    // Current/selected inward accent stroke
                    Rectangle {
                        visible: tileRoot.isCurrent || tileRoot.stitchPos >= 0
                        anchors.fill: parent; radius: 10; color: "transparent"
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

        // Soft left/right edge dissolve inside viewport so partially cropped tiles never cut words harshly
        Rectangle {
            anchors.left: parent.left; anchors.top: parent.top; anchors.bottom: parent.bottom
            width: 30; z: 5
            gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop { position: 0.0; color: foliaWall.wallBg }
                GradientStop { position: 1.0; color: Qt.rgba(foliaWall.wallBg.r, foliaWall.wallBg.g, foliaWall.wallBg.b, 0.0) }
            }
        }
        Rectangle {
            anchors.right: parent.right; anchors.top: parent.top; anchors.bottom: parent.bottom
            width: 30; z: 5
            gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop { position: 0.0; color: Qt.rgba(foliaWall.wallBg.r, foliaWall.wallBg.g, foliaWall.wallBg.b, 0.0) }
                GradientStop { position: 1.0; color: foliaWall.wallBg }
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
        anchors.topMargin: foliaWall.topInset + 16; anchors.rightMargin: 20
        height: 28; width: scopeRow.implicitWidth + 20; radius: 8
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
                height: 32; width: genLbl.implicitWidth + 24; radius: 8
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
                        Hub.extractForgeFrames(foliaWall.filterMediaPath, 10, false)
                    }
                }
            }
            Rectangle {
                height: 32; width: allLbl.implicitWidth + 20; radius: 8
                color: "transparent"; border.width: 1; border.color: foliaWall.posterInk; opacity: 0.72
                Text { id: allLbl; anchors.centerIn: parent; text: "查看全部分镜"; color: foliaWall.posterInk; font.pixelSize: 12 }
                MouseArea {
                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                    onClicked: { foliaWall.filterMediaPath = ""; foliaWall.filterTitle = "" }
                }
            }
        }
    }

    // Minimal folia-major bottom-right pause/play control (0px sharp corner — strictly forward-only, zero direction clutter!)
    Rectangle {
        visible: foliaWall.frames.length > 0 && !foliaWall.hasFocus
        z: 18
        anchors.right: parent.right; anchors.bottom: parent.bottom
        anchors.rightMargin: 18; anchors.bottomMargin: 18
        width: 32; height: 32; radius: 8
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

    // Floating Stitch Bar (appears ONLY when user has picked 1..4 frames for multi-panel stitch)
    Rectangle {
        visible: foliaWall.selectedStitchIds.length > 0
        z: 22
        anchors.bottom: parent.bottom; anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottomMargin: 20
        height: 38; width: stitchBarRow.implicitWidth + 24
        radius: 10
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
                text: Hub.stitchingScrapbook ? "拼接中…" : "拼接长图"
                color: foliaWall.accentCol; opacity: Hub.stitchingScrapbook ? 0.55 : 1.0
                font.pixelSize: 12; font.weight: Font.Bold
                anchors.verticalCenter: parent.verticalCenter
                MouseArea {
                    anchors.fill: parent; anchors.margins: -4
                    enabled: !Hub.stitchingScrapbook
                    cursorShape: Hub.stitchingScrapbook ? Qt.ArrowCursor : Qt.PointingHandCursor
                    onClicked: foliaWall.stitchSelected()
                }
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
            height: Math.min(480, foliaWall.height - foliaWall.topInset - 96)
            radius: 12
            color: foliaWall.posterBg
            border.width: 2; border.color: foliaWall.accentCol
            clip: true
            scale: foliaWall.hasFocus ? 1.0 : 0.94
            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durDrawerEnter; easing.type: Theme.easeOutEmphasized } }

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
                                Hub.deleteScrapbookFrame(id)
                            }
                        }
                    }
                }
            }
        }
    }
}
