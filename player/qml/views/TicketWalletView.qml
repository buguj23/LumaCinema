import QtQuick
import QtQuick.Layouts
import "../components"

// LumaCinema v0.7 — 1:1 Dual-Stage Collector Ticket Vault
//   Stage 0 ("archive"): 1:1 faithful port of LBEILC/RhineLabUI
//     - Pure 3D telephoto-perspective frosted architectural cassette matrix (ZERO movie photos on slabs!)
//     - Exact RhineLab Light (#e8e5e1 / #080a08 / #77756d / #504b41 / #c5a16b) &
//       Dark (#11181b / #e0e3dc / #a6b0b1 / #536166 / #c5a16b / #626b70 frosted polymer) palettes
//     - Exact borderless Swiss HUD (zero rounded pills, zero callout backdrop box, hairline tick ruler)
//     - Clicking any slab / ACCESS FILE / Enter pops out the physical ticket + 4 uniform-size poker cards
//       (TicketPokerFanOverlay: Still+Controls, Rating+Review, Spinning Vinyl Music, Random Sound Echo)
//   Stage 1 ("folia"):   1:1 faithful port of chthollyphile/folia-major (FoliaStoryboardWall)
//     - Dedicated strictly to Storyboard Frame Exhibition (12x8 templates, 0px sharp square corners)
//   Transition: ZERO toggle buttons — press-and-hold left/right drag (mouse or touchscreen)
//     tracking 1:1 with zero damping to glide smoothly between RhineLab Archive and Folia Storyboard Wall.
Item {
    id: walletView
    focus: true
    clip: true

    signal openNewTicketModal()
    signal openTicketFromScrapbook(string path, string title, double timestampSec, string quote)
    signal confirmDeleteTicket(int id, string title)
    signal playMedia(string path, double resumeSec, bool directHdr, string title, int sourceId)

    // 0 = RhineLab 3D Ticket Archive, 1 = Folia Storyboard Wall
    property int pageIndex: (hub.settings && hub.settings.ticketWalletMode === "folia") ? 1 : 0
    readonly property string viewMode: pageIndex === 1 ? "folia" : "archive"
    property int columnGroupIdx: 0
    property int focusedIndex: 0
    property int hoveredSlabIdx: -1
    property bool annualPosterOpen: false

    // Horizontal 2/3-window swipe state (1:1 tracking while dragging, zero damping)
    property bool swipeDragging: false
    property real swipeOffsetX: pageIndex === 1 ? -width : 0
    property real dragStartX: 0
    property real dragLastX: 0
    property double dragLastMs: 0
    property real dragVelX: 0
    property real wheelSwipeAccumX: 0

    readonly property bool isLightCanvas: !Theme.darkMode
    readonly property bool showcaseOpen: pokerOverlay.open || annualPosterOpen || foliaWall.hasFocus

    // 3D RhineLab motion state (smooth spring + traveling wave ripple; 0% CPU at rest!)
    property real animRowFocus: 0.0
    property real animLaneFocus: 0.0
    property real animSelectedLift: 2.15
    property real animHoverLift: 0.0
    property real waveClock: 0.0
    property var activeWaves: []   // [{ row, lane, startTime }]

    // Exact LBEILC/RhineLabUI Light & Dark design tokens (src/style.css + src/theme.css)
    readonly property color rlPaper:       Theme.darkMode ? "#11181b" : "#e8e5e1"
    readonly property color rlPanel:       Theme.darkMode ? "#172024" : "#f2efe9"
    readonly property color rlInk:         Theme.darkMode ? "#e0e3dc" : "#080a08"
    readonly property color rlMuted:       Theme.darkMode ? "#a6b0b1" : "#77756d"
    readonly property color rlSubtle:      Theme.darkMode ? "#7b888a" : "#858077"
    readonly property color rlRule:        Theme.darkMode ? "#536166" : "#504b41"
    readonly property color rlTickMuted:   Theme.darkMode ? "#536166" : "#aaa59a"
    readonly property color rlTickActive:  Theme.darkMode ? "#e0e3dc" : "#24261f"
    readonly property color rlAccent:      Theme.darkMode ? "#c5a16b" : "#a67d48"
    readonly property color rlBtnHover:    Theme.darkMode ? "#1d272b" : "#e4d5c1"
    readonly property color rlStatusDot:   Theme.darkMode ? "#e0e3dc" : "#777b60"

    // Responsive scale relative to RhineLabUI's 1920x1080 reference stage
    readonly property real hudScale: Math.max(0.68, Math.min(1.0, Math.min(width / 1600, height / 900)))

    readonly property var columnGroups: [
        { id: "all",      label: "全部典藏" },
        { id: "five",     label: "五星评价" },
        { id: "board",    label: "含分镜帧" },
        { id: "metallic", label: "金属工艺" }
    ]

    function closeShowcase() {
        pokerOverlay.dismiss()
        foliaWall.closeExpanded()
        annualPosterOpen = false
    }

    // Programmatic helper for verifyServer inspection (never exposed as a UI button)
    function setWalletMode(m) {
        pokerOverlay.dismiss()
        foliaWall.closeExpanded()
        annualPosterOpen = false
        var nextIdx = (m === "folia" || m === "mosaic") ? 1 : 0
        if (nextIdx === 1) {
            foliaWall.filterMediaPath = ""
            foliaWall.filterTitle = ""
            foliaWall.pickRandomDrift(true)
        }
        pageIndex = nextIdx
        swipeOffsetX = (nextIdx === 1) ? -walletView.width : 0
        hub.setSetting("ticketWalletMode", nextIdx === 1 ? "folia" : "archive")
    }

    function openActiveTicketShowcase() {
        if (activeTicket) {
            pokerOverlay.present(activeTicket, activeSerialNumber)
        }
    }

    function storyboardCountForPath(mp) {
        if (!mp || mp.length === 0) return 0
        var list = hub.scrapbookFrames || []
        var c = 0
        for (var i = 0; i < list.length; ++i) {
            if (list[i] && String(list[i].mediaPath || "") === mp) c++
        }
        return c
    }

    readonly property var filteredTickets: {
        var all = hub.tickets || []
        if (columnGroupIdx === 0) return all
        var out = []
        for (var i = 0; i < all.length; ++i) {
            var t = all[i]
            if (!t) continue
            if (columnGroupIdx === 1 && (t.rating || 5) >= 5) out.push(t)
            else if (columnGroupIdx === 2 && storyboardCountForPath(String(t.path || "")) > 0) out.push(t)
            else if (columnGroupIdx === 3) {
                var m = String(t.materialTheme || "classic")
                if (m === "classic" || m === "holo" || m === "velvet" || m === "obsidian") out.push(t)
            }
        }
        return out
    }

    readonly property var activeTicket: (filteredTickets.length > 0)
                                        ? filteredTickets[Math.max(0, Math.min(focusedIndex, filteredTickets.length - 1))]
                                        : null
    readonly property int activeSerialNumber: filteredTickets.length > 0
                                              ? Math.max(1, filteredTickets.length - Math.max(0, Math.min(focusedIndex, filteredTickets.length - 1)))
                                              : 0
    readonly property real avgRating: {
        if (!hub.tickets || hub.tickets.length === 0) return 0.0
        var sum = 0
        for (var i = 0; i < hub.tickets.length; ++i) sum += (hub.tickets[i].rating || 5)
        return sum / hub.tickets.length
    }

    function emitSelectionWave(targetRow, targetLane) {
        if (Theme.reducedMotion) {
            animRowFocus = targetRow
            animLaneFocus = targetLane
            animSelectedLift = 2.15
            rhine3dCanvas.requestPaint()
            return
        }
        var next = activeWaves.slice(-2)
        next.push({ row: targetRow, lane: targetLane, startTime: waveClock })
        activeWaves = next
        animSelectedLift = 0.55
        rhineMotionAnim.running = true
    }

    function stepSelection(delta) {
        var n = filteredTickets.length
        if (n === 0) return
        var nextIdx = (focusedIndex + delta + n) % n
        if (nextIdx !== focusedIndex) {
            focusedIndex = nextIdx
            emitSelectionWave(nextIdx, columnGroupIdx)
        }
    }

    function stepColumnGroup(delta) {
        var n = columnGroups.length
        columnGroupIdx = (columnGroupIdx + delta + n) % n
        focusedIndex = 0
        hoveredSlabIdx = -1
        emitSelectionWave(0, columnGroupIdx)
    }

    function selectSlabIndex(idx) {
        if (idx < 0 || idx >= filteredTickets.length) return
        if (idx !== focusedIndex) {
            focusedIndex = idx
            emitSelectionWave(idx, columnGroupIdx)
        }
        var target = filteredTickets[idx]
        var ser = Math.max(1, filteredTickets.length - idx)
        if (target) pokerOverlay.present(target, ser)
    }

    function enterFilmStoryboards(mediaPath, title) {
        pokerOverlay.dismiss()
        foliaWall.closeExpanded()
        annualPosterOpen = false
        foliaWall.filterMediaPath = mediaPath || ""
        foliaWall.filterTitle = title || ""
        foliaWall.pickRandomDrift(true)
        pageIndex = 1
        swipeDragging = false
        swipeOffsetX = -walletView.width
        hub.setSetting("ticketWalletMode", "folia")
    }

    onWidthChanged: {
        if (!swipeDragging) {
            swipeOffsetX = (pageIndex === 1) ? -width : 0
        }
    }

    onHoveredSlabIdxChanged: {
        if (!Theme.reducedMotion) {
            rhineMotionAnim.running = true
        } else {
            animHoverLift = (hoveredSlabIdx >= 0) ? 0.34 : 0.0
            rhine3dCanvas.requestPaint()
        }
    }

    Component.onCompleted: {
        hub.refreshTickets()
        hub.refreshScrapbook()
        animRowFocus = focusedIndex
        animLaneFocus = columnGroupIdx
        swipeOffsetX = (pageIndex === 1) ? -width : 0
        rhine3dCanvas.requestPaint()
    }

    Connections {
        target: hub
        function onTicketsChanged() {
            if (walletView.focusedIndex >= walletView.filteredTickets.length) {
                walletView.focusedIndex = Math.max(0, walletView.filteredTickets.length - 1)
                walletView.animRowFocus = walletView.focusedIndex
            }
            rhine3dCanvas.requestPaint()
        }
    }

    Connections {
        target: Theme
        function onDarkModeChanged() { rhine3dCanvas.requestPaint() }
    }

    // Smooth RhineLab motion driver: 60fps during spring lift/waves, ~30fps gentle 8s/13s idle breathing
    property real idlePhase: 0.0
    property real idlePaintAccum: 0.0
    FrameAnimation {
        id: rhineMotionAnim
        running: walletView.visible && walletView.pageIndex === 0 && !walletView.showcaseOpen && !Theme.reducedMotion
        onTriggered: {
            var dt = Math.min(0.05, Math.max(0.004, frameTime))
            walletView.waveClock += dt
            walletView.idlePhase += dt
            var k = 1.0 - Math.exp(-8.5 * dt)
            walletView.animRowFocus += (walletView.focusedIndex - walletView.animRowFocus) * k
            walletView.animLaneFocus += (walletView.columnGroupIdx - walletView.animLaneFocus) * k
            walletView.animSelectedLift += (2.25 - walletView.animSelectedLift) * (1.0 - Math.exp(-7.2 * dt))
            var targetHov = (walletView.hoveredSlabIdx >= 0 && walletView.hoveredSlabIdx !== walletView.focusedIndex) ? 0.34 : 0.0
            walletView.animHoverLift += (targetHov - walletView.animHoverLift) * (1.0 - Math.exp(-12.0 * dt))

            var kept = []
            for (var i = 0; i < walletView.activeWaves.length; ++i) {
                if ((walletView.waveClock - walletView.activeWaves[i].startTime) < 2.2) {
                    kept.push(walletView.activeWaves[i])
                }
            }
            walletView.activeWaves = kept

            var busy = kept.length > 0
                       || Math.abs(walletView.focusedIndex - walletView.animRowFocus) > 0.002
                       || Math.abs(walletView.columnGroupIdx - walletView.animLaneFocus) > 0.002
                       || Math.abs(2.25 - walletView.animSelectedLift) > 0.004
                       || Math.abs(targetHov - walletView.animHoverLift) > 0.004
            walletView.idlePaintAccum += dt
            if (busy || walletView.idlePaintAccum >= 0.032) {
                walletView.idlePaintAccum = 0.0
                rhine3dCanvas.requestPaint()
            }
        }
    }

    // RhineLab Keyboard Controls (↑/↓ select slab, ←/→ switch column group, Enter access file, N forge)
    Keys.onUpPressed: function(ev) {
        if (!showcaseOpen && pageIndex === 0) { stepSelection(-1); ev.accepted = true }
    }
    Keys.onDownPressed: function(ev) {
        if (!showcaseOpen && pageIndex === 0) { stepSelection(1); ev.accepted = true }
    }
    Keys.onLeftPressed: function(ev) {
        if (!showcaseOpen && pageIndex === 0) { stepColumnGroup(-1); ev.accepted = true }
    }
    Keys.onRightPressed: function(ev) {
        if (!showcaseOpen && pageIndex === 0) { stepColumnGroup(1); ev.accepted = true }
    }
    Keys.onReturnPressed: function(ev) {
        if (!showcaseOpen && pageIndex === 0 && activeTicket) { openActiveTicketShowcase(); ev.accepted = true }
    }
    Keys.onEnterPressed: function(ev) {
        if (!showcaseOpen && pageIndex === 0 && activeTicket) { openActiveTicketShowcase(); ev.accepted = true }
    }
    Keys.onPressed: function(ev) {
        if (!showcaseOpen && ev.key === Qt.Key_N && ev.modifiers === Qt.NoModifier) {
            walletView.openNewTicketModal()
            ev.accepted = true
        }
    }

    // =========================================================================
    // PRESS-AND-HOLD HORIZONTAL SWIPE GESTURE (NO TOGGLE BUTTONS!)
    // Click-and-hold left/right drag (mouse or touch) tracks 1:1 with zero damping
    // =========================================================================
    readonly property real swipeCommitDist: Math.max(96, Math.min(180, Math.round(walletView.width * 0.18)))

    function commitSwipeRelease(dx, velX) {
        var commitDist = walletView.swipeCommitDist
        var flickDist = 64
        if (walletView.pageIndex === 0) {
            if (-dx >= commitDist || (-dx >= flickDist && velX < -420)) {
                // Swiping left WITHOUT clicking a ticket -> show ALL storyboards with fresh random drift!
                foliaWall.filterMediaPath = ""
                foliaWall.filterTitle = ""
                foliaWall.pickRandomDrift(true)
                walletView.pageIndex = 1
                hub.setSetting("ticketWalletMode", "folia")
            }
        } else {
            if (dx >= commitDist || (dx >= flickDist && velX > 420)) {
                walletView.pageIndex = 0
                hub.setSetting("ticketWalletMode", "archive")
            }
        }
        walletView.swipeDragging = false
        walletView.swipeOffsetX = (walletView.pageIndex === 1) ? -walletView.width : 0
    }

    DragHandler {
        id: stageSwipeDrag
        enabled: !walletView.showcaseOpen
        target: null
        xAxis.enabled: true
        yAxis.enabled: false
        acceptedButtons: Qt.LeftButton
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchScreen | PointerDevice.TouchPad
        dragThreshold: 12
        grabPermissions: PointerHandler.CanTakeOverFromItems | PointerHandler.CanTakeOverFromHandlersOfDifferentType

        onActiveChanged: {
            if (active) {
                walletView.swipeDragging = true
                walletView.dragStartX = centroid.position.x
                walletView.dragLastX = centroid.position.x
                walletView.dragLastMs = Date.now()
                walletView.dragVelX = 0
            } else if (walletView.swipeDragging) {
                var totalDx = centroid.position.x - walletView.dragStartX
                walletView.commitSwipeRelease(totalDx, walletView.dragVelX)
            }
        }

        onCentroidChanged: {
            if (!active || !walletView.swipeDragging) return
            var now = Date.now()
            var dt = Math.max(4, now - walletView.dragLastMs)
            walletView.dragVelX = ((centroid.position.x - walletView.dragLastX) / dt) * 1000.0
            walletView.dragLastX = centroid.position.x
            walletView.dragLastMs = now

            var dx = centroid.position.x - walletView.dragStartX
            var w = Math.max(1, walletView.width)
            if (walletView.pageIndex === 0) {
                // Dragging LEFT reveals Folia Storyboard Wall 1:1; right drag rubber-bands subtly
                walletView.swipeOffsetX = (dx <= 0) ? Math.max(-w, dx) : (dx * 0.12)
            } else {
                // Dragging RIGHT reveals RhineLab Archive 1:1; left drag rubber-bands subtly
                walletView.swipeOffsetX = (dx >= 0) ? Math.min(0, -w + dx) : (-w + dx * 0.12)
            }
        }
    }

    // Two-finger horizontal touchpad swipe support (1:1 pixelDelta.x tracking + auto settle)
    Timer {
        id: wheelSwipeSettleTimer
        interval: 160
        repeat: false
        onTriggered: {
            if (walletView.swipeDragging && !stageSwipeDrag.active) {
                var dx = walletView.wheelSwipeAccumX
                walletView.wheelSwipeAccumX = 0
                walletView.commitSwipeRelease(dx, 0)
            }
        }
    }

    WheelHandler {
        id: horizontalSwipeWheel
        enabled: !walletView.showcaseOpen
        acceptedDevices: PointerDevice.TouchPad
        onWheel: function(ev) {
            var px = (ev.pixelDelta && Math.abs(ev.pixelDelta.x) > 0) ? ev.pixelDelta.x : 0
            var py = (ev.pixelDelta && Math.abs(ev.pixelDelta.y) > 0) ? ev.pixelDelta.y : 0
            if (Math.abs(px) <= Math.abs(py) * 1.6 || Math.abs(px) < 1) {
                ev.accepted = false
                return
            }
            // In Folia, only peel back to RhineLab when user is at left edge of storyboard wall
            if (walletView.pageIndex === 1 && foliaWall.camX > 4 && px > 0) {
                ev.accepted = false
                return
            }
            walletView.swipeDragging = true
            walletView.wheelSwipeAccumX += px * 1.45
            var w = Math.max(1, walletView.width)
            if (walletView.pageIndex === 0) {
                walletView.swipeOffsetX = (walletView.wheelSwipeAccumX <= 0)
                                          ? Math.max(-w, walletView.wheelSwipeAccumX)
                                          : (walletView.wheelSwipeAccumX * 0.10)
            } else {
                walletView.swipeOffsetX = (walletView.wheelSwipeAccumX >= 0)
                                          ? Math.min(0, -w + walletView.wheelSwipeAccumX)
                                          : (-w + walletView.wheelSwipeAccumX * 0.10)
            }
            wheelSwipeSettleTimer.restart()
            ev.accepted = true
        }
    }

    Behavior on swipeOffsetX {
        enabled: !walletView.swipeDragging && !Theme.reducedMotion
        NumberAnimation { duration: 300; easing.type: Easing.OutExpo }
    }

    // =========================================================================
    // HORIZONTAL TWO-STAGE TRACK (Stage 0: RhineLab Archive | Stage 1: Folia Storyboard)
    // =========================================================================
    Item {
        id: stageTrack
        x: Math.round(walletView.swipeOffsetX)
        y: 0
        width: walletView.width * 2
        height: walletView.height

        // ---------------------------------------------------------------------
        // STAGE 0: 1:1 LBEILC/RhineLabUI 3D ARCHITECTURAL ARCHIVE ARRAY
        // ---------------------------------------------------------------------
        Item {
            id: rhineArchiveStage
            x: 0; y: 0
            width: walletView.width
            height: walletView.height
            visible: walletView.swipeOffsetX > -walletView.width + 1
            clip: true

            // Exact RhineLab paper background (#e8e5e1 light / #11181b dark)
            Rectangle {
                anchors.fill: parent
                color: walletView.rlPaper
                Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: 320 } }
            }

            // 1:1 3D Telephoto Perspective Frosted Architectural Cassette Matrix
            // Camera: (-62.26, 35.98, 43.28) -> (-0.5, 1.1, 0.4), fov=6.8 deg,
            // Card: w=5.0, h=3.7, thickness=0.31, rowSpacing=0.62, colSpacing=5.2
            // ZERO movie photos on any slab — strictly pure frosted polymer architectural cassettes!
            Canvas {
                id: rhine3dCanvas
                anchors.fill: parent
                property var hitPolygons: []   // screen-space polygons for interactive slabs in active lane

                onWidthChanged: requestPaint()
                onHeightChanged: requestPaint()

                function pointInPoly(px, py, pts) {
                    var inside = false
                    for (var i = 0, j = pts.length - 1; i < pts.length; j = i++) {
                        var xi = pts[i].x, yi = pts[i].y
                        var xj = pts[j].x, yj = pts[j].y
                        var intersect = ((yi > py) !== (yj > py))
                                        && (px < (xj - xi) * (py - yi) / ((yj - yi) || 1e-6) + xi)
                        if (intersect) inside = !inside
                    }
                    return inside
                }

                function hitTestTicketIndex(mx, my) {
                    // Check front-to-back (reverse painter's order)
                    for (var i = hitPolygons.length - 1; i >= 0; --i) {
                        if (pointInPoly(mx, my, hitPolygons[i].poly)) {
                            return hitPolygons[i].ticketIdx
                        }
                    }
                    return -1
                }

                onPaint: {
                    var ctx = getContext("2d")
                    ctx.clearRect(0, 0, width, height)
                    if (width <= 10 || height <= 10) return

                    var dark = Theme.darkMode
                    var W = width
                    var H = height

                    // Exact RhineLabUI telephoto camera geometry (src/scene.ts)
                    var camX = -62.26, camY = 35.98, camZ = 43.28
                    var tgtX = 1.6,    tgtY = 1.35,  tgtZ = 0.8

                    // Camera orthonormal basis (F, R, U)
                    var fx = tgtX - camX, fy = tgtY - camY, fz = tgtZ - camZ
                    var flen = Math.sqrt(fx * fx + fy * fy + fz * fz)
                    fx /= flen; fy /= flen; fz /= flen

                    // R = normalize(F x (0, 1, 0)) = normalize(-fz, 0, fx)
                    var rx = -fz, ry = 0, rz = fx
                    var rlen = Math.sqrt(rx * rx + rz * rz)
                    rx /= rlen; rz /= rlen

                    // U = R x F
                    var ux = ry * fz - rz * fy
                    var uy = rz * fx - rx * fz
                    var uz = rx * fy - ry * fx

                    var fovRad = 7.4 * Math.PI / 180.0
                    var focalY = (H * 0.5) / Math.tan(fovRad * 0.5)
                    var cxScreen = W * 0.44
                    var cyScreen = H * 0.53

                    function proj(wx, wy, wz) {
                        var dx = wx - camX, dy = wy - camY, dz = wz - camZ
                        var depth = dx * fx + dy * fy + dz * fz
                        var sx = dx * rx + dy * ry + dz * rz
                        var sy = dx * ux + dy * uy + dz * uz
                        var inv = focalY / Math.max(5.0, depth)
                        return { x: cxScreen + sx * inv, y: cyScreen - sy * inv, d: depth }
                    }

                    // Color interpolation helper for atmospheric fog blending
                    function lerpRgb(a, b, t) {
                        var c = Math.max(0, Math.min(1, t))
                        return "rgb("
                               + Math.round(a[0] + (b[0] - a[0]) * c) + ","
                               + Math.round(a[1] + (b[1] - a[1]) * c) + ","
                               + Math.round(a[2] + (b[2] - a[2]) * c) + ")"
                    }

                    // Calibrated RhineLabUI photographic translucent frosted-polymer palettes (src/scene.ts + src/theme-material.ts)
                    var fogRgb     = dark ? [17, 24, 27]     : [232, 229, 225]
                    var topLight   = dark ? [104, 114, 119]  : [252, 249, 244]
                    var topGroove  = dark ? [74, 83, 88]     : [236, 228, 217]
                    var topSel     = dark ? [136, 148, 152]  : [255, 254, 250]
                    var frontTop   = dark ? [84, 93, 98]     : [246, 241, 233]
                    var frontMid   = dark ? [46, 55, 60]     : [226, 216, 203]
                    var frontBot   = dark ? [22, 30, 34]     : [189, 174, 156]
                    var frontSelT  = dark ? [118, 129, 134]  : [253, 251, 246]
                    var frontSelB  = dark ? [44, 56, 61]     : [219, 209, 195]
                    var leftCapT   = dark ? [72, 81, 86]     : [239, 232, 222]
                    var leftCapB   = dark ? [30, 38, 42]     : [204, 191, 174]
                    var leftSel    = dark ? [98, 109, 114]   : [248, 244, 237]
                    var aoShadow   = dark ? [11, 16, 19]     : [176, 161, 142]
                    var rimRgb     = dark ? [122, 133, 138]  : [255, 253, 249]
                    var inlayRgb   = dark ? [138, 118, 86]   : [216, 203, 186]
                    var inlaySel   = dark ? [208, 172, 112]  : [176, 134, 78]

                    var colSpacing = 5.2
                    var rowSpacing = 0.62
                    var halfW = 2.5
                    var slabH = 3.7
                    var halfT = 0.155

                    var tickets = walletView.filteredTickets
                    var ticketCount = tickets.length
                    var selRowF = walletView.animRowFocus
                    var selIdx = walletView.focusedIndex
                    var hovIdx = walletView.hoveredSlabIdx
                    var waves = walletView.activeWaves
                    var nowClock = walletView.waveClock
                    var idleT = walletView.idlePhase

                    // Build visible slab instances covering full viewport edge-to-edge (8 columns x 39 rows)
                    var slabs = []
                    for (var laneRel = -3; laneRel <= 4; ++laneRel) {
                        for (var rowRel = -14; rowRel <= 24; ++rowRel) {
                            var absRow = Math.round(selRowF) + rowRel
                            var wx = laneRel * colSpacing
                            var wz = (absRow - selRowF) * rowSpacing

                            var isActiveLane = (laneRel === 0)
                            var hasTicket = isActiveLane && ticketCount > 0 && absRow >= 0 && absRow < ticketCount
                            var isSel = isActiveLane && ((ticketCount > 0 && absRow === selIdx) || (ticketCount === 0 && absRow === 0))
                            var isHov = hasTicket && absRow === hovIdx && !isSel

                            // RhineLab continuous shoulder + subtle 8s/13s sculptural breathing field (from DESIGN.md!)
                            var dr = absRow - selRowF
                            var laneAttn = isActiveLane ? 1.0 : (Math.abs(laneRel) === 1 ? 0.34 : 0.14)
                            var shoulder = 0.48 * laneAttn * Math.exp(-(dr * dr) / 9.5)
                            var breathe = Theme.reducedMotion ? 0.0
                                          : (0.065 * Math.sin(idleT * 0.785 + absRow * 0.36 + laneRel * 0.85)
                                             + 0.042 * Math.sin(idleT * 0.483 - absRow * 0.22 + laneRel * 0.55))
                            var lift = shoulder + breathe
                            if (isSel) {
                                lift = walletView.animSelectedLift + breathe * 0.35
                            } else if (isHov) {
                                lift += walletView.animHoverLift
                            }

                            // Add traveling cosine selection ripples
                            for (var wi = 0; wi < waves.length; ++wi) {
                                var wv = waves[wi]
                                var age = nowClock - wv.startTime
                                if (age > 0 && age < 2.2) {
                                    var dist = Math.sqrt((absRow - wv.row) * (absRow - wv.row) * 0.45 + laneRel * laneRel * 2.2)
                                    var front = age * 9.5
                                    var band = dist - front
                                    var env = Math.exp(-(band * band) / 5.5) * Math.exp(-age * 1.45)
                                    if (!isSel) {
                                        lift += 0.38 * env * Math.cos(band * 1.35)
                                    }
                                }
                            }

                            var depth = (wx - camX) * fx + (lift - camY) * fy + (wz - camZ) * fz
                            slabs.push({
                                wx: wx, wy: lift, wz: wz, depth: depth,
                                isSel: isSel, isHov: isHov, isActiveLane: isActiveLane,
                                ticketIdx: hasTicket ? absRow : -1
                            })
                        }
                    }

                    // Strict back-to-front painter's sort
                    slabs.sort(function(a, b) { return b.depth - a.depth })

                    var nextHits = []
                    var fogNear = dark ? 73.0 : 77.5
                    var fogFar  = dark ? 95.0 : 100.5

                    for (var si = 0; si < slabs.length; ++si) {
                        var sl = slabs[si]
                        var x0 = sl.wx - halfW, x1 = sl.wx + halfW
                        var y0 = sl.wy,         y1 = sl.wy + slabH
                        var z0 = sl.wz - halfT, z1 = sl.wz + halfT

                        // Project the 7 visible box corners
                        var pTopFL = proj(x0, y1, z1)
                        var pTopFR = proj(x1, y1, z1)
                        var pTopBR = proj(x1, y1, z0)
                        var pTopBL = proj(x0, y1, z0)
                        var pBotFL = proj(x0, y0, z1)
                        var pBotFR = proj(x1, y0, z1)
                        var pBotBL = proj(x0, y0, z0)

                        var minX = Math.min(pTopBL.x, pBotFL.x), maxX = Math.max(pTopFR.x, pTopBR.x)
                        var minY = Math.min(pTopBR.y, pTopBL.y), maxY = Math.max(pBotFL.y, pBotFR.y)
                        if (maxX < -40 || minX > W + 40 || maxY < -40 || minY > H + 40) continue

                        var fogAmt = Math.max(0.0, Math.min(0.94, (sl.depth - fogNear) / (fogFar - fogNear)))
                        if (sl.isSel) fogAmt *= 0.18

                        // 1. Soft photographic inter-slab ambient occlusion shadow cast into slot behind/below!
                        var pAoL = proj(x0 - 0.04, y0, z1 + 0.16)
                        var pAoR = proj(x1 + 0.04, y0, z1 + 0.16)
                        var aoG = ctx.createLinearGradient(pTopFL.x, pTopFL.y, pAoL.x, pAoL.y)
                        aoG.addColorStop(0.0, dark ? "rgba(10,15,18,0.0)" : "rgba(160,142,120,0.0)")
                        aoG.addColorStop(0.65, dark ? ("rgba(10,15,18," + ((1.0 - fogAmt) * 0.42).toFixed(2) + ")")
                                                    : ("rgba(168,150,128," + ((1.0 - fogAmt) * 0.32).toFixed(2) + ")"))
                        aoG.addColorStop(1.0, dark ? ("rgba(10,15,18," + ((1.0 - fogAmt) * 0.58).toFixed(2) + ")")
                                                   : ("rgba(155,137,114," + ((1.0 - fogAmt) * 0.40).toFixed(2) + ")"))
                        ctx.fillStyle = aoG
                        ctx.beginPath()
                        ctx.moveTo(pTopFL.x, pTopFL.y); ctx.lineTo(pTopFR.x, pTopFR.y)
                        ctx.lineTo(pAoR.x, pAoR.y);     ctx.lineTo(pAoL.x, pAoL.y)
                        ctx.closePath(); ctx.fill()

                        // 2. Front broad frosted-polymer face (+Z) with 3-stop subsurface warm translucency!
                        var fg = ctx.createLinearGradient(pTopFL.x, pTopFL.y, pBotFL.x, pBotFL.y)
                        fg.addColorStop(0.0, lerpRgb(sl.isSel ? frontSelT : frontTop, fogRgb, fogAmt))
                        fg.addColorStop(0.42, lerpRgb(sl.isSel ? frontSelT : frontMid, fogRgb, fogAmt * 0.94))
                        fg.addColorStop(1.0, lerpRgb(sl.isSel ? frontSelB : frontBot, fogRgb, fogAmt * 0.88))
                        ctx.fillStyle = fg
                        ctx.beginPath()
                        ctx.moveTo(pTopFL.x, pTopFL.y); ctx.lineTo(pTopFR.x, pTopFR.y)
                        ctx.lineTo(pBotFR.x, pBotFR.y); ctx.lineTo(pBotFL.x, pBotFL.y)
                        ctx.closePath(); ctx.fill()

                        // Subtle translucent inner frosted optical cavity (double-shell glass feel on every visible slab!)
                        if (fogAmt < 0.72) {
                            var ic0 = proj(x0 + 0.14, y1 - 0.12, z1)
                            var ic1 = proj(x1 - 0.14, y1 - 0.12, z1)
                            var ic2 = proj(x1 - 0.14, y0 + 0.18, z1)
                            var ic3 = proj(x0 + 0.14, y0 + 0.18, z1)
                            ctx.strokeStyle = dark
                                              ? ("rgba(180,192,196," + ((1.0 - fogAmt) * (sl.isSel ? 0.18 : 0.08)).toFixed(2) + ")")
                                              : ("rgba(255,253,248," + ((1.0 - fogAmt) * (sl.isSel ? 0.65 : 0.35)).toFixed(2) + ")")
                            ctx.lineWidth = sl.isSel ? 1.1 : 0.7
                            ctx.beginPath()
                            ctx.moveTo(ic0.x, ic0.y); ctx.lineTo(ic1.x, ic1.y)
                            ctx.lineTo(ic2.x, ic2.y); ctx.lineTo(ic3.x, ic3.y)
                            ctx.closePath(); ctx.stroke()
                        }

                        // 3. Left end-cap vertical spine (-X face) with soft height AO gradient
                        var lg = ctx.createLinearGradient(pTopBL.x, pTopBL.y, pBotBL.x, pBotBL.y)
                        lg.addColorStop(0.0, lerpRgb(sl.isSel ? leftSel : leftCapT, fogRgb, fogAmt))
                        lg.addColorStop(1.0, lerpRgb(leftCapB, fogRgb, fogAmt * 0.90))
                        ctx.fillStyle = lg
                        ctx.beginPath()
                        ctx.moveTo(pTopBL.x, pTopBL.y); ctx.lineTo(pTopFL.x, pTopFL.y)
                        ctx.lineTo(pBotFL.x, pBotFL.y); ctx.lineTo(pBotBL.x, pBotBL.y)
                        ctx.closePath(); ctx.fill()

                        // 4. Luminous frosted top chamfer face (+Y face) + subtle recessed double-track groove!
                        ctx.fillStyle = lerpRgb(sl.isSel ? topSel : topLight, fogRgb, fogAmt)
                        ctx.beginPath()
                        ctx.moveTo(pTopBL.x, pTopBL.y); ctx.lineTo(pTopBR.x, pTopBR.y)
                        ctx.lineTo(pTopFR.x, pTopFR.y); ctx.lineTo(pTopFL.x, pTopFL.y)
                        ctx.closePath(); ctx.fill()

                        // Subtle recessed center groove running along top ridge of cassette (authentic RhineLab shell detail!)
                        var g0 = proj(x0 + 0.18, y1, z0 + 0.10)
                        var g1 = proj(x1 - 0.36, y1, z0 + 0.10)
                        var g2 = proj(x1 - 0.36, y1, z1 - 0.10)
                        var g3 = proj(x0 + 0.18, y1, z1 - 0.10)
                        ctx.fillStyle = lerpRgb(topGroove, fogRgb, fogAmt * 0.85 + 0.25)
                        ctx.beginPath()
                        ctx.moveTo(g0.x, g0.y); ctx.lineTo(g1.x, g1.y)
                        ctx.lineTo(g2.x, g2.y); ctx.lineTo(g3.x, g3.y)
                        ctx.closePath(); ctx.fill()

                        // Soft luminous specular top front lip (NO harsh dark wireframe stroke!)
                        ctx.strokeStyle = lerpRgb(rimRgb, fogRgb, fogAmt * 0.88)
                        ctx.lineWidth = sl.isSel ? 1.2 : 0.75
                        ctx.beginPath()
                        ctx.moveTo(pTopBL.x, pTopBL.y)
                        ctx.lineTo(pTopFL.x, pTopFL.y)
                        ctx.lineTo(pTopFR.x, pTopFR.y)
                        ctx.stroke()

                        // Petite flush RhineLab Index_Inlay notch (subtle champagne on array, warm amber on selected/hovered!)
                        var pIn0 = proj(x1 - 0.22, y1, z0 + 0.05)
                        var pIn1 = proj(x1 - 0.05, y1, z0 + 0.05)
                        var pIn2 = proj(x1 - 0.05, y1, z1 - 0.03)
                        var pIn3 = proj(x1 - 0.22, y1, z1 - 0.03)
                        ctx.fillStyle = lerpRgb((sl.isSel || sl.isHov) ? inlaySel : inlayRgb, fogRgb, fogAmt * 0.75)
                        ctx.beginPath()
                        ctx.moveTo(pIn0.x, pIn0.y); ctx.lineTo(pIn1.x, pIn1.y)
                        ctx.lineTo(pIn2.x, pIn2.y); ctx.lineTo(pIn3.x, pIn3.y)
                        ctx.closePath(); ctx.fill()

                        // Micro Titanium Fastener dot next to Index_Inlay
                        var pPin = proj(x1 - 0.19, y1 - 0.22, z1)
                        ctx.fillStyle = lerpRgb(dark ? [166, 176, 178] : [142, 136, 128], fogRgb, fogAmt * 0.82)
                        ctx.beginPath()
                        ctx.arc(pPin.x, pPin.y, sl.isSel ? 1.8 : 1.25, 0, Math.PI * 2)
                        ctx.fill()

                        // Real Cinema Ticket Architecture strictly clipped INSIDE the elevated frosted RhineLab slab!
                        if (sl.isSel) {
                            ctx.save()
                            // Clip strictly inside the front face quad so ZERO text or barcode EVER overflows outside!
                            ctx.beginPath()
                            ctx.moveTo(pTopFL.x, pTopFL.y); ctx.lineTo(pTopFR.x, pTopFR.y)
                            ctx.lineTo(pBotFR.x, pBotFR.y); ctx.lineTo(pBotFL.x, pBotFL.y)
                            ctx.closePath()
                            ctx.clip()

                            // Translucent frosted internal twin optical rings behind glass cover
                            var ringC = proj(sl.wx + 0.72, y0 + 2.05, z1)
                            var ringR = Math.abs(proj(sl.wx + 1.62, y0 + 2.05, z1).x - ringC.x)
                            ctx.strokeStyle = dark ? "rgba(187,195,188,0.14)" : "rgba(155,142,126,0.18)"
                            ctx.lineWidth = Math.max(1.2, ringR * 0.075)
                            ctx.beginPath(); ctx.ellipse(ringC.x, ringC.y, ringR, ringR * 1.18, -0.35, 0, Math.PI * 2); ctx.stroke()
                            ctx.strokeStyle = dark ? "rgba(200,165,102,0.20)" : "rgba(180,144,98,0.20)"
                            ctx.lineWidth = 0.9
                            ctx.beginPath(); ctx.ellipse(ringC.x, ringC.y, ringR * 0.60, ringR * 0.70, -0.35, 0, Math.PI * 2); ctx.stroke()

                            var tk = walletView.activeTicket
                            var pLbl = proj(x0 + 0.32, y1 - 0.48, z1)
                            var pLblR = proj(x1 - 0.40, y1 - 0.48, z1)
                            var ang = Math.atan2(pLblR.y - pLbl.y, pLblR.x - pLbl.x)
                            var spanW = Math.hypot(pLblR.x - pLbl.x, pLblR.y - pLbl.y)
                            var pPerfL = proj(x0 + 0.10, y0 + 1.15, z1)
                            var pPerfR = proj(x1 - 0.10, y0 + 1.15, z1)

                            // Perforated ticket stub tear seam
                            ctx.strokeStyle = dark ? "rgba(224,227,220,0.24)" : "rgba(48,46,40,0.20)"
                            ctx.lineWidth = 0.9
                            ctx.setLineDash([4, 4])
                            ctx.beginPath(); ctx.moveTo(pPerfL.x, pPerfL.y); ctx.lineTo(pPerfR.x, pPerfR.y); ctx.stroke()
                            ctx.setLineDash([])

                            // Twin side boarding-pass semicircular notches
                            var notchL = proj(x0, y0 + 1.15, z1)
                            var notchR = proj(x1, y0 + 1.15, z1)
                            ctx.fillStyle = lerpRgb(aoShadow, fogRgb, 0.35)
                            ctx.beginPath(); ctx.arc(notchL.x, notchL.y, 4.2, 0, Math.PI * 2); ctx.fill()
                            ctx.beginPath(); ctx.arc(notchR.x, notchR.y, 4.2, 0, Math.PI * 2); ctx.fill()

                            // Perspective-aligned restrained Swiss Cinema Ticket Letterpress
                            ctx.save()
                            ctx.translate(pLbl.x, pLbl.y)
                            ctx.rotate(ang)
                            var headFs = Math.max(7, Math.round(spanW * 0.040))
                            ctx.fillStyle = dark ? "rgba(224,227,220,0.72)" : "rgba(38,38,34,0.68)"
                            ctx.font = "700 " + headFs + "px sans-serif"
                            ctx.fillText("ADMIT ONE  //  LUMA ARCHIVE", 0, 0)
                            var tw = ctx.measureText("ADMIT ONE  //  LUMA ARCHIVE").width
                            ctx.fillStyle = dark ? "rgba(200,165,102,0.82)" : "rgba(150,109,50,0.76)"
                            ctx.fillRect(tw + 6, -Math.max(2.5, headFs * 0.42), Math.max(12, spanW * 0.065), Math.max(2, headFs * 0.22))

                            ctx.fillStyle = dark ? "rgba(166,176,177,0.58)" : "rgba(104,98,90,0.65)"
                            ctx.font = "500 " + Math.max(6, Math.round(spanW * 0.032)) + "px monospace"
                            ctx.fillText("TICKET NO. L-" + ("000" + walletView.activeSerialNumber).slice(-3)
                                         + (tk && tk.watchedAt ? ("  ·  " + String(tk.watchedAt).slice(0, 10)) : ""), 0, Math.max(10, headFs * 1.45))

                            // Measure-clamped film title so it NEVER exceeds the right inner margin!
                            if (tk && tk.title) {
                                var titleFs = Math.max(9, Math.round(spanW * 0.056))
                                ctx.fillStyle = dark ? "rgba(242,237,228,0.86)" : "rgba(24,24,20,0.82)"
                                ctx.font = "700 " + titleFs + "px sans-serif"
                                var maxTitleW = spanW * 0.88
                                var rawTitle = String(tk.title)
                                while (rawTitle.length > 3 && ctx.measureText(rawTitle).width > maxTitleW) {
                                    rawTitle = rawTitle.slice(0, -2) + "…"
                                }
                                ctx.fillText(rawTitle, 0, Math.max(25, headFs * 3.6))

                                var stars = "★".repeat(Math.max(1, Math.min(5, Number(tk.rating || 5))))
                                ctx.fillStyle = dark ? "rgba(200,165,102,0.82)" : "rgba(150,109,50,0.78)"
                                ctx.font = "600 " + Math.max(7, Math.round(spanW * 0.038)) + "px sans-serif"
                                ctx.fillText(stars, 0, Math.max(38, headFs * 5.25))
                            }
                            ctx.restore()

                            // Subtle Chromatic Ticket Stub Barcode Band below perforation (zero photos!)
                            if (tk && tk.barcode && tk.barcode.length > 0) {
                                var bList = tk.barcode
                                var slices = Math.min(24, bList.length)
                                ctx.globalAlpha = dark ? 0.38 : 0.44
                                for (var bi = 0; bi < slices; ++bi) {
                                    var t0 = bi / slices
                                    var t1 = (bi + 1) / slices
                                    var bx0 = x0 + 0.34 + (x1 - x0 - 0.68) * t0
                                    var bx1 = x0 + 0.34 + (x1 - x0 - 0.68) * t1
                                    var bp0 = proj(bx0, y0 + 0.86, z1)
                                    var bp1 = proj(bx1, y0 + 0.86, z1)
                                    var bp2 = proj(bx1, y0 + 0.56, z1)
                                    var bp3 = proj(bx0, y0 + 0.56, z1)
                                    ctx.fillStyle = String(bList[Math.floor((bi * bList.length) / slices)])
                                    ctx.beginPath()
                                    ctx.moveTo(bp0.x, bp0.y); ctx.lineTo(bp1.x, bp1.y)
                                    ctx.lineTo(bp2.x, bp2.y); ctx.lineTo(bp3.x, bp3.y)
                                    ctx.closePath(); ctx.fill()
                                }
                                ctx.globalAlpha = 1.0
                            }
                            ctx.restore()
                        }

                        // Record front-surface + top-surface silhouette for exact click/hover picking
                        if (sl.ticketIdx >= 0) {
                            nextHits.push({
                                ticketIdx: sl.ticketIdx,
                                poly: [pTopBL, pTopBR, pTopFR, pBotFR, pBotFL, pBotBL]
                            })
                        }
                    }

                    hitPolygons = nextHits

                    // Photographic RhineLabUI .archive-atmosphere studio mist veil (clears brand & perimeter softly!)
                    var topMist = ctx.createLinearGradient(0, 0, 0, H * 0.42)
                    topMist.addColorStop(0.0, dark ? "rgba(17,24,27,0.88)" : "rgba(232,229,225,0.74)")
                    topMist.addColorStop(0.55, dark ? "rgba(17,24,27,0.32)" : "rgba(232,229,225,0.22)")
                    topMist.addColorStop(1.0, dark ? "rgba(17,24,27,0.0)"  : "rgba(232,229,225,0.0)")
                    ctx.fillStyle = topMist
                    ctx.fillRect(0, 0, W, H * 0.42)

                    var brandMist = ctx.createRadialGradient(W * 0.14, H * 0.16, 10, W * 0.14, H * 0.16, W * 0.28)
                    brandMist.addColorStop(0.0, dark ? "rgba(17,24,27,0.72)" : "rgba(232,229,225,0.68)")
                    brandMist.addColorStop(1.0, dark ? "rgba(17,24,27,0.0)"  : "rgba(232,229,225,0.0)")
                    ctx.fillStyle = brandMist
                    ctx.fillRect(0, 0, W * 0.45, H * 0.45)

                    var botMist = ctx.createLinearGradient(0, H * 0.72, 0, H)
                    botMist.addColorStop(0.0, dark ? "rgba(17,24,27,0.0)"  : "rgba(232,229,225,0.0)")
                    botMist.addColorStop(0.55, dark ? "rgba(17,24,27,0.45)" : "rgba(232,229,225,0.34)")
                    botMist.addColorStop(1.0, dark ? "rgba(17,24,27,0.92)" : "rgba(232,229,225,0.80)")
                    ctx.fillStyle = botMist
                    ctx.fillRect(0, H * 0.72, W, H * 0.28)
                }
            }

            // Interactive Picking + Vertical Wheel Stepping on the 3D Slab Matrix
            MouseArea {
                anchors.fill: parent
                hoverEnabled: true
                acceptedButtons: Qt.LeftButton
                cursorShape: walletView.hoveredSlabIdx >= 0 ? Qt.PointingHandCursor : Qt.ArrowCursor
                onPositionChanged: function(mouse) {
                    if (walletView.swipeDragging) return
                    walletView.hoveredSlabIdx = rhine3dCanvas.hitTestTicketIndex(mouse.x, mouse.y)
                }
                onExited: walletView.hoveredSlabIdx = -1
                onClicked: function(mouse) {
                    var idx = rhine3dCanvas.hitTestTicketIndex(mouse.x, mouse.y)
                    if (idx >= 0) {
                        walletView.selectSlabIndex(idx)
                    }
                }
                onWheel: function(w) {
                    if (Math.abs(w.angleDelta.y) >= Math.abs(w.angleDelta.x)) {
                        if (w.angleDelta.y > 0) walletView.stepSelection(-1)
                        else if (w.angleDelta.y < 0) walletView.stepSelection(1)
                        w.accepted = true
                    } else {
                        w.accepted = false
                    }
                }
            }

            // -----------------------------------------------------------------
            // TOP-LEFT .brand (exact LBEILC/RhineLabUI src/style.css lines 105-146)
            // -----------------------------------------------------------------
            Column {
                z: 10
                anchors.top: parent.top; anchors.left: parent.left
                anchors.topMargin: Math.round(64 + 14 * walletView.hudScale)
                anchors.leftMargin: Math.round(44 * walletView.hudScale)
                spacing: 2

                Text {
                    text: "LUMA CINEMA"
                    color: walletView.rlInk
                    font.family: Theme.fontSans
                    font.pixelSize: Math.round(34 * walletView.hudScale)
                    font.weight: Font.Black
                    font.letterSpacing: 1.8
                }
                Text {
                    text: "SYNTHESIZE SCREENING MEMORY"
                    color: walletView.rlInk
                    font.family: Theme.fontSans
                    font.pixelSize: Math.round(13.5 * walletView.hudScale)
                    font.weight: Font.DemiBold
                    font.letterSpacing: 0.65
                }
                Row {
                    spacing: Math.round(14 * walletView.hudScale)
                    Text {
                        text: "ARCHIVE"
                        color: walletView.rlInk
                        font.family: Theme.fontSans
                        font.pixelSize: Math.round(26 * walletView.hudScale)
                        font.weight: Font.Light
                        font.letterSpacing: 1.8
                    }
                    Text {
                        text: "OS"
                        color: walletView.rlInk
                        font.family: Theme.fontSans
                        font.pixelSize: Math.round(26 * walletView.hudScale)
                        font.weight: Font.Black
                        font.letterSpacing: 2.2
                    }
                }
            }

            // -----------------------------------------------------------------
            // TOP-RIGHT .system-nav (pure borderless text links — ZERO pills, ZERO mode toggle!)
            // -----------------------------------------------------------------
            Row {
                z: 10
                anchors.top: parent.top; anchors.right: parent.right
                anchors.topMargin: Math.round(70 + 12 * walletView.hudScale)
                anchors.rightMargin: Math.round(44 * walletView.hudScale)
                spacing: Math.round(32 * walletView.hudScale)

                // Forge New Ticket (matches RhineLab's "ARCHIVE INDEX [/]")
                Item {
                    width: forgeNavRow.implicitWidth; height: 28
                    Accessible.role: Accessible.Button
                    Accessible.name: "锻造新票根"
                    activeFocusOnTab: true
                    Keys.onReturnPressed: walletView.openNewTicketModal()
                    Keys.onSpacePressed: walletView.openNewTicketModal()

                    Row {
                        id: forgeNavRow; anchors.verticalCenter: parent.verticalCenter; spacing: 9
                        VectorIcon {
                            name: "sparkles"; size: 14
                            color: forgeNavMa.containsMouse ? walletView.rlAccent : walletView.rlInk
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Text {
                            text: "锻造票根"
                            color: forgeNavMa.containsMouse ? walletView.rlAccent : walletView.rlInk
                            font.family: Theme.fontSans; font.pixelSize: 13; font.letterSpacing: 0.7
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Rectangle {
                            width: 19; height: 20; radius: 0
                            color: "transparent"
                            border.width: 1; border.color: walletView.rlTickMuted
                            opacity: 0.72
                            anchors.verticalCenter: parent.verticalCenter
                            Text {
                                anchors.centerIn: parent; text: "N"
                                color: walletView.rlInk; font.family: Theme.fontMono; font.pixelSize: 10
                            }
                        }
                    }
                    MouseArea {
                        id: forgeNavMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: walletView.openNewTicketModal()
                    }
                }

                // Annual Spectrum (matches RhineLab's "+ SAVED 00")
                Item {
                    width: specNavRow.implicitWidth; height: 28
                    Accessible.role: Accessible.Button
                    Accessible.name: "查看年度观影光谱"
                    activeFocusOnTab: true
                    Keys.onReturnPressed: walletView.annualPosterOpen = true
                    Keys.onSpacePressed: walletView.annualPosterOpen = true

                    Row {
                        id: specNavRow; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                        Text {
                            text: "+"
                            color: specNavMa.containsMouse ? walletView.rlAccent : walletView.rlInk
                            font.family: Theme.fontMono; font.pixelSize: 14
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Text {
                            text: "年度光谱"
                            color: specNavMa.containsMouse ? walletView.rlAccent : walletView.rlInk
                            font.family: Theme.fontSans; font.pixelSize: 13; font.letterSpacing: 0.7
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Text {
                            text: ("0" + (hub.tickets ? hub.tickets.length : 0)).slice(-2)
                            color: walletView.rlMuted
                            font.family: Theme.fontMono; font.pixelSize: 12
                            anchors.verticalCenter: parent.verticalCenter
                        }
                    }
                    MouseArea {
                        id: specNavMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: walletView.annualPosterOpen = true
                    }
                }
            }

            // -----------------------------------------------------------------
            // RIGHT .archive-callout (1:1 RhineLabUI: ZERO box, ZERO rounded pills!)
            // -----------------------------------------------------------------
            Item {
                id: archiveCallout
                visible: walletView.activeTicket !== null
                z: 12
                x: Math.round(rhineArchiveStage.width * 0.505)
                y: Math.round(rhineArchiveStage.height * 0.43)
                width: Math.max(260, rhineArchiveStage.width - x)
                height: 240

                // .eyebrow: INTERNAL DATABASE / 影院档案
                Row {
                    id: eyebrowRow
                    x: 0; y: 0; spacing: 14
                    Text {
                        text: "INTERNAL DATABASE"
                        color: walletView.rlMuted
                        font.family: Theme.fontMono; font.pixelSize: 11; font.letterSpacing: 1.3
                    }
                    Text {
                        text: "/"
                        color: walletView.rlMuted
                        font.family: Theme.fontMono; font.pixelSize: 11
                    }
                    Text {
                        text: "影院档案"
                        color: walletView.rlMuted
                        font.family: Theme.fontSans; font.pixelSize: 11; font.letterSpacing: 1.0
                    }
                }

                // .file-title: FILE NUMBER: L-001 (clickable, no border, no box)
                Item {
                    id: fileTitleItem
                    x: 0; y: 28
                    width: Math.min(parent.width - 28, fileTitleRow.implicitWidth + 32)
                    height: 36

                    Row {
                        id: fileTitleRow; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                        Text {
                            text: "FILE NUMBER: L-" + ("000" + walletView.activeSerialNumber).slice(-3)
                            color: titleHoverMa.containsMouse ? walletView.rlAccent : walletView.rlInk
                            font.family: Theme.fontSans
                            font.pixelSize: Math.round(25 * walletView.hudScale)
                            font.weight: Font.Black
                            font.letterSpacing: 0.2
                            Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: 150 } }
                        }
                        Text {
                            text: "↗"
                            color: walletView.rlInk
                            font.pixelSize: 20
                            opacity: titleHoverMa.containsMouse ? 1.0 : 0.0
                            transform: Translate {
                                x: titleHoverMa.containsMouse ? 3 : 0
                                y: titleHoverMa.containsMouse ? -3 : 0
                                Behavior on x { enabled: !Theme.reducedMotion; NumberAnimation { duration: 180 } }
                                Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 180 } }
                            }
                            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 180 } }
                        }
                    }

                    MouseArea {
                        id: titleHoverMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: walletView.openActiveTicketShowcase()
                    }
                }

                // .callout-rule: 6x6 solid square anchor + full-right 1px razor hairline
                Item {
                    id: calloutRule
                    x: 0; y: 92
                    width: parent.width
                    height: 8

                    Rectangle {
                        x: 0; y: 1
                        width: 6; height: 6
                        radius: 0
                        color: walletView.rlInk
                    }
                    Rectangle {
                        x: Math.round(52 * walletView.hudScale)
                        y: 3
                        width: Math.max(80, parent.width - x)
                        height: 1
                        color: walletView.rlRule
                    }
                }

                // .file-summary: film title on left + REFERENCE AREA on right
                Item {
                    id: fileSummary
                    x: Math.round(52 * walletView.hudScale)
                    y: 112
                    width: Math.min(Math.round(540 * walletView.hudScale), parent.width - x - Math.round(40 * walletView.hudScale))
                    height: 24

                    Text {
                        anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                        width: Math.max(100, parent.width - 122)
                        text: walletView.activeTicket ? (walletView.activeTicket.title || "未命名影片") : ""
                        color: walletView.rlInk
                        font.family: Theme.fontSans; font.pixelSize: 15; font.weight: Font.Normal
                        elide: Text.ElideRight
                    }
                    Text {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                        text: "REFERENCE AREA"
                        color: walletView.rlMuted
                        font.family: Theme.fontMono; font.pixelSize: 10; font.letterSpacing: 1.0
                    }
                }

                // .read-file: 100% BORDERLESS "ACCESS FILE        →" (exact RhineLabUI!)
                Item {
                    id: accessFileTrigger
                    x: Math.round(52 * walletView.hudScale)
                    y: 164
                    width: accessFileRow.implicitWidth + 16
                    height: 32
                    Accessible.role: Accessible.Button
                    Accessible.name: "打开当前票根档案"
                    activeFocusOnTab: true
                    Keys.onReturnPressed: walletView.openActiveTicketShowcase()
                    Keys.onSpacePressed: walletView.openActiveTicketShowcase()

                    Row {
                        id: accessFileRow
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Math.round(54 * walletView.hudScale)
                        Text {
                            text: "ACCESS FILE"
                            color: accessFileMa.containsMouse ? walletView.rlAccent : walletView.rlInk
                            font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.Medium; font.letterSpacing: 1.0
                            anchors.verticalCenter: parent.verticalCenter
                            Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: 150 } }
                        }
                        Text {
                            text: "→"
                            color: accessFileMa.containsMouse ? walletView.rlAccent : walletView.rlInk
                            font.pixelSize: 21; font.weight: Font.Light
                            anchors.verticalCenter: parent.verticalCenter
                            transform: Translate {
                                x: accessFileMa.containsMouse ? 9 : 0
                                Behavior on x { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutCubic } }
                            }
                            Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: 150 } }
                        }
                    }

                    MouseArea {
                        id: accessFileMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: walletView.openActiveTicketShowcase()
                    }
                }
            }

            // Hover Slab Micro-Label (.hover-label from RhineLabUI style.css — sits cleanly above ARCHIVE / SELECT)
            Text {
                visible: walletView.hoveredSlabIdx >= 0 && walletView.hoveredSlabIdx < walletView.filteredTickets.length
                z: 12
                anchors.left: parent.left; anchors.bottom: parent.bottom
                anchors.leftMargin: Math.round(44 * walletView.hudScale)
                anchors.bottomMargin: Math.round(218 * walletView.hudScale)
                text: (walletView.hoveredSlabIdx >= 0 && walletView.hoveredSlabIdx < walletView.filteredTickets.length)
                      ? ("L-" + ("000" + Math.max(1, walletView.filteredTickets.length - walletView.hoveredSlabIdx)).slice(-3)
                         + "  ·  " + String(walletView.filteredTickets[walletView.hoveredSlabIdx].title || ""))
                      : ""
                color: walletView.rlMuted
                font.family: Theme.fontMono; font.pixelSize: 12; font.letterSpacing: 0.9
            }

            // Minimal Sharp Empty Archive Prompt (only when 0 tickets in group)
            Column {
                visible: walletView.filteredTickets.length === 0
                z: 14
                x: Math.round(rhineArchiveStage.width * 0.505)
                y: Math.round(rhineArchiveStage.height * 0.43)
                width: Math.min(420, rhineArchiveStage.width - x - 40)
                spacing: 12

                Text {
                    text: "INTERNAL DATABASE   /   影院档案"
                    color: walletView.rlMuted; font.family: Theme.fontMono; font.pixelSize: 11; font.letterSpacing: 1.3
                }
                Text {
                    text: hub.tickets.length === 0 ? "尚无观影票根档案" : "当前分组暂无档案"
                    color: walletView.rlInk; font.family: Theme.fontSans; font.pixelSize: 22; font.weight: Font.Bold
                }
                Rectangle { width: parent.width; height: 1; color: walletView.rlRule }
                Text {
                    width: parent.width; wrapMode: Text.Wrap
                    text: "影片播毕将自动开启票根锻造，也可随时按 N 或点击右上角「锻造票根」制作。"
                    color: walletView.rlMuted; font.pixelSize: 13; lineHeight: 1.5
                }
                Item {
                    width: emptyForgeTxt.implicitWidth + 42; height: 32
                    Row {
                        anchors.verticalCenter: parent.verticalCenter; spacing: 24
                        Text {
                            id: emptyForgeTxt; text: "CREATE RECORD"
                            color: emptyForgeMa.containsMouse ? walletView.rlAccent : walletView.rlInk
                            font.family: Theme.fontMono; font.pixelSize: 12; font.weight: Font.Bold; font.letterSpacing: 1.1
                        }
                        Text {
                            text: "→"
                            color: emptyForgeMa.containsMouse ? walletView.rlAccent : walletView.rlInk
                            font.pixelSize: 18
                        }
                    }
                    MouseArea {
                        id: emptyForgeMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: walletView.openNewTicketModal()
                    }
                }
            }

            // -----------------------------------------------------------------
            // BOTTOM HUD (exact LBEILC/RhineLabUI src/style.css lines 450-615)
            // -----------------------------------------------------------------

            // Bottom-Left: .archive-counter (ARCHIVE / SELECT + 01 / 08)
            Column {
                z: 12
                anchors.left: parent.left; anchors.bottom: parent.bottom
                anchors.leftMargin: Math.round(44 * walletView.hudScale)
                anchors.bottomMargin: Math.round(72 * walletView.hudScale)
                spacing: Math.round(14 * walletView.hudScale)

                Text {
                    text: "ARCHIVE / SELECT"
                    color: walletView.rlInk
                    font.family: Theme.fontMono; font.pixelSize: 10; font.letterSpacing: 1.7
                }
                Row {
                    spacing: 14
                    Text {
                        id: selNumTxt
                        text: walletView.filteredTickets.length > 0
                              ? ("0" + (walletView.focusedIndex + 1)).slice(-2) : "00"
                        color: walletView.rlInk
                        font.family: Theme.fontSans
                        font.pixelSize: Math.round(48 * walletView.hudScale)
                        font.weight: Font.Light
                    }
                    Text {
                        text: "/"
                        color: walletView.rlMuted
                        font.family: Theme.fontSans
                        font.pixelSize: Math.round(26 * walletView.hudScale)
                        font.weight: Font.ExtraLight
                        anchors.baseline: selNumTxt.baseline
                    }
                    Text {
                        id: totalCountTxt
                        text: ("0" + walletView.filteredTickets.length).slice(-2)
                        color: walletView.rlMuted
                        font.family: Theme.fontSans
                        font.pixelSize: Math.round(19 * walletView.hudScale)
                        anchors.baseline: selNumTxt.baseline
                    }
                }
            }

            // Bottom-Center: .archive-navigation (↑ | vertical 2px hairline ticks | ↓)
            Row {
                id: archiveNavBar
                z: 12
                x: Math.round(rhineArchiveStage.width * 0.262)
                anchors.bottom: parent.bottom
                anchors.bottomMargin: Math.round(86 * walletView.hudScale)
                spacing: Math.round(22 * walletView.hudScale)

                // Borderless ↑
                Rectangle {
                    width: 40; height: 40; radius: 0
                    color: upBtnMa.containsMouse ? walletView.rlBtnHover : "transparent"
                    Accessible.role: Accessible.Button; Accessible.name: "上一份票根档案"
                    activeFocusOnTab: true
                    Keys.onReturnPressed: walletView.stepSelection(-1)
                    Keys.onSpacePressed: walletView.stepSelection(-1)
                    Text { anchors.centerIn: parent; text: "↑"; color: walletView.rlInk; font.pixelSize: 22; font.weight: Font.Light }
                    MouseArea { id: upBtnMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: walletView.stepSelection(-1) }
                }

                // .file-ticks: exact 2px hairline vertical bars (12px -> 33px active, 24px amber hover)
                Row {
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 10
                    Repeater {
                        model: Math.max(1, Math.min(12, walletView.filteredTickets.length))
                        Item {
                            required property int index
                            readonly property int mappedIdx: walletView.filteredTickets.length <= 12
                                ? index
                                : Math.round(index * (walletView.filteredTickets.length - 1) / 11)
                            readonly property bool isSel: walletView.filteredTickets.length > 0 && walletView.focusedIndex === mappedIdx
                            width: 14; height: 40
                            Accessible.role: Accessible.Button
                            Accessible.name: "选择第 " + (mappedIdx + 1) + " 份票根"

                            Rectangle {
                                anchors.horizontalCenter: parent.horizontalCenter
                                anchors.verticalCenter: parent.verticalCenter
                                width: 2
                                height: isSel ? 33 : (tickMa.containsMouse ? 24 : 12)
                                color: isSel ? walletView.rlTickActive : (tickMa.containsMouse ? walletView.rlAccent : walletView.rlTickMuted)
                                Behavior on height { enabled: !Theme.reducedMotion; NumberAnimation { duration: 280; easing.type: Easing.OutCubic } }
                                Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: 220 } }
                            }
                            MouseArea {
                                id: tickMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    if (walletView.filteredTickets.length > 0) {
                                        walletView.focusedIndex = parent.mappedIdx
                                        walletView.emitSelectionWave(parent.mappedIdx, walletView.columnGroupIdx)
                                    }
                                }
                            }
                        }
                    }
                }

                // Borderless ↓
                Rectangle {
                    width: 40; height: 40; radius: 0
                    color: dnBtnMa.containsMouse ? walletView.rlBtnHover : "transparent"
                    Accessible.role: Accessible.Button; Accessible.name: "下一份票根档案"
                    activeFocusOnTab: true
                    Keys.onReturnPressed: walletView.stepSelection(1)
                    Keys.onSpacePressed: walletView.stepSelection(1)
                    Text { anchors.centerIn: parent; text: "↓"; color: walletView.rlInk; font.pixelSize: 22; font.weight: Font.Light }
                    MouseArea { id: dnBtnMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: walletView.stepSelection(1) }
                }
            }

            // Bottom Right-Center: .column-navigation (← COLUMN 01 / 04 · 全部典藏 →)
            Row {
                z: 12
                x: Math.round(rhineArchiveStage.width * 0.54)
                anchors.bottom: parent.bottom
                anchors.bottomMargin: Math.round(86 * walletView.hudScale)
                spacing: 16

                Rectangle {
                    width: 40; height: 40; radius: 0
                    color: prevColMa.containsMouse ? walletView.rlBtnHover : "transparent"
                    Accessible.role: Accessible.Button; Accessible.name: "上一档案分组"
                    activeFocusOnTab: true
                    Keys.onReturnPressed: walletView.stepColumnGroup(-1)
                    Text { anchors.centerIn: parent; text: "←"; color: walletView.rlInk; font.pixelSize: 20; font.weight: Font.Light }
                    MouseArea { id: prevColMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: walletView.stepColumnGroup(-1) }
                }

                Column {
                    anchors.verticalCenter: parent.verticalCenter
                    width: 112; spacing: 4
                    Text {
                        text: "COLUMN 0" + (walletView.columnGroupIdx + 1) + " / 0" + walletView.columnGroups.length
                        color: walletView.rlMuted
                        font.family: Theme.fontMono; font.pixelSize: 9; font.letterSpacing: 1.2
                    }
                    Text {
                        text: walletView.columnGroups[walletView.columnGroupIdx].label
                        color: walletView.rlInk
                        font.family: Theme.fontSans; font.pixelSize: 14; font.weight: Font.Normal
                    }
                }

                Rectangle {
                    width: 40; height: 40; radius: 0
                    color: nextColMa.containsMouse ? walletView.rlBtnHover : "transparent"
                    Accessible.role: Accessible.Button; Accessible.name: "下一档案分组"
                    activeFocusOnTab: true
                    Keys.onReturnPressed: walletView.stepColumnGroup(1)
                    Text { anchors.centerIn: parent; text: "→"; color: walletView.rlInk; font.pixelSize: 20; font.weight: Font.Light }
                    MouseArea { id: nextColMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: walletView.stepColumnGroup(1) }
                }
            }

            // Bottom-Right: .powered (POWERED BY LUMACINEMA ▬)
            Row {
                z: 12
                anchors.right: parent.right; anchors.bottom: parent.bottom
                anchors.rightMargin: Math.round(44 * walletView.hudScale)
                anchors.bottomMargin: Math.round(80 * walletView.hudScale)
                spacing: 5

                Text {
                    text: "POWERED BY"
                    color: walletView.rlInk
                    font.family: Theme.fontSans; font.pixelSize: Math.round(14 * walletView.hudScale)
                    anchors.verticalCenter: parent.verticalCenter
                }
                Text {
                    text: "LUMACINEMA"
                    color: walletView.rlInk
                    font.family: Theme.fontSans; font.pixelSize: Math.round(14 * walletView.hudScale); font.weight: Font.Black
                    anchors.verticalCenter: parent.verticalCenter
                }
                Rectangle {
                    width: 24; height: 5; radius: 0
                    color: walletView.rlInk
                    anchors.verticalCenter: parent.verticalCenter
                }
            }

            // Quiet .archive-hint & .system-footer hairline bar
            Item {
                z: 12
                anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                anchors.leftMargin: Math.round(44 * walletView.hudScale)
                anchors.rightMargin: Math.round(44 * walletView.hudScale)
                anchors.bottomMargin: 24
                height: 16

                Row {
                    anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                    Rectangle { width: 5; height: 5; radius: 0; color: walletView.rlStatusDot; anchors.verticalCenter: parent.verticalCenter }
                    Text {
                        text: "SESSION AUTHORIZED"
                        color: walletView.rlSubtle; font.family: Theme.fontMono; font.pixelSize: 9; font.letterSpacing: 1.0
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }

                Text {
                    visible: rhineArchiveStage.width >= 960
                    x: Math.round(rhineArchiveStage.width * 0.262 - Math.round(44 * walletView.hudScale))
                    anchors.verticalCenter: parent.verticalCenter
                    text: "← → 切换分组   /   ↑ ↓ 切换档案   /   ENTER 读取"
                    color: walletView.rlSubtle; font.family: Theme.fontMono; font.pixelSize: 9; font.letterSpacing: 0.9
                }

                Text {
                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                    text: "ARCHIVE VAULT   /   " + (hub.tickets ? hub.tickets.length : 0) + " RECORDS"
                    color: walletView.rlSubtle; font.family: Theme.fontMono; font.pixelSize: 9; font.letterSpacing: 0.9
                }
            }
        }

        // ---------------------------------------------------------------------
        // STAGE 1: 1:1 chthollyphile/folia-major STORYBOARD EXHIBITION WALL
        // (Dedicated strictly to Storyboard Frames — entered by 2/3 left swipe!)
        // ---------------------------------------------------------------------
        FoliaStoryboardWall {
            id: foliaWall
            x: walletView.width; y: 0
            width: walletView.width
            height: walletView.height
            visible: walletView.swipeOffsetX < -1
            wallActive: walletView.visible && walletView.pageIndex === 1 && !walletView.swipeDragging && !walletView.showcaseOpen

            onPlayFrameRequested: function(mp, ts, title) {
                walletView.playMedia(mp, ts, false, title, 0)
            }
            onSetCoverRequested: function(fr) {
                if (!fr || !fr.imagePath) return
                var list = hub.tickets || []
                for (var i = 0; i < list.length; ++i) {
                    if (String(list[i].path || "") === String(fr.mediaPath || "")) {
                        var t = list[i]
                        hub.updateTicket(Number(t.id), String(t.title || ""), Number(t.rating || 5),
                                         String(t.note || ""), String(t.materialTheme || "classic"),
                                         String(fr.imagePath), Number(fr.timestampSec || -1))
                        hub.refreshTickets()
                        return
                    }
                }
                walletView.openTicketFromScrapbook(String(fr.mediaPath || ""), String(fr.title || ""),
                                                   Number(fr.timestampSec || 0), String(fr.subtitleText || ""))
            }
        }
    }

    // Ultra-minimal 2px bottom progress hairline visible ONLY while actively dragging
    Item {
        id: swipeProgressIndicator
        z: 35
        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
        height: 2
        readonly property real travelRatio: {
            var w = Math.max(1, walletView.width)
            var d = Math.max(1, walletView.swipeCommitDist)
            if (walletView.pageIndex === 0) return Math.max(0.0, Math.min(1.0, (-walletView.swipeOffsetX) / d))
            return Math.max(0.0, Math.min(1.0, (walletView.swipeOffsetX + w) / d))
        }
        visible: walletView.swipeDragging && travelRatio > 0.05

        Rectangle {
            anchors.fill: parent
            color: Theme.darkMode ? "#26ffffff" : "#18080a08"
        }
        Rectangle {
            anchors.top: parent.top; anchors.bottom: parent.bottom
            anchors.left: walletView.pageIndex === 1 ? parent.left : undefined
            anchors.right: walletView.pageIndex === 0 ? parent.right : undefined
            width: Math.round(parent.width * swipeProgressIndicator.travelRatio)
            color: swipeProgressIndicator.travelRatio >= 0.99 ? walletView.rlAccent : walletView.rlInk
        }
    }

    // =========================================================================
    // POP-UP TICKET + 4 UNIFORM-SIZE MUSEUM COTTON-RAG POKER FAN OVERLAY
    // =========================================================================
    TicketPokerFanOverlay {
        id: pokerOverlay
        onPlayRequested: function(path, resumeSec, title, sourceId) {
            walletView.playMedia(path, resumeSec, false, title, sourceId)
        }
        onDeleteRequested: function(id, title) {
            walletView.confirmDeleteTicket(id, title)
        }
        onSwipeToFilmStoryboards: function(mediaPath, title) {
            walletView.enterFilmStoryboards(mediaPath, title)
        }
    }

    // =========================================================================
    // ANNUAL SPECTRUM POSTER MODAL (Strict RhineLab Sharp-Edge Styling)
    // =========================================================================
    Item {
        id: annualOverlay
        anchors.fill: parent
        z: 90
        opacity: walletView.annualPosterOpen ? 1.0 : 0.0
        visible: opacity > 0.01
        enabled: walletView.annualPosterOpen
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 190 } }

        Rectangle {
            anchors.fill: parent
            color: Theme.darkMode ? "#d811181b" : "#dce8e5e1"
            MouseArea { anchors.fill: parent; onClicked: walletView.annualPosterOpen = false }
        }

        Rectangle {
            id: annualCard
            anchors.centerIn: parent
            width: Math.min(700, parent.width - 64)
            height: annualCol.implicitHeight + 48
            radius: 0
            color: walletView.rlPanel
            border.width: 1; border.color: walletView.rlRule

            MouseArea { anchors.fill: parent }

            Column {
                id: annualCol
                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                anchors.margins: 24; spacing: 14

                Item {
                    width: parent.width; height: 24
                    Text {
                        anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                        text: "年度色彩光谱  ·  " + (new Date().getFullYear())
                        color: walletView.rlInk; font.family: Theme.fontSans; font.pixelSize: 16; font.weight: Font.Bold
                    }
                    Text {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                        text: (hub.tickets ? hub.tickets.length : 0) + " 部影片  ·  均分 " + walletView.avgRating.toFixed(1)
                        color: walletView.rlMuted; font.family: Theme.fontMono; font.pixelSize: 11
                    }
                }

                Rectangle { width: parent.width; height: 1; color: walletView.rlRule }

                Column {
                    width: parent.width; spacing: 8
                    Repeater {
                        model: (hub.tickets || []).slice(0, 12)
                        Row {
                            required property var modelData
                            width: parent.width; spacing: 12; height: 20
                            Text {
                                width: 150; text: modelData.title || ""
                                color: walletView.rlInk; font.pixelSize: 11; elide: Text.ElideRight
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            Canvas {
                                width: Math.max(120, parent.width - 210); height: 14
                                anchors.verticalCenter: parent.verticalCenter
                                property var slices: modelData.barcode || []
                                onWidthChanged: requestPaint()
                                onPaint: {
                                    var ctx = getContext("2d")
                                    ctx.clearRect(0, 0, width, height)
                                    if (!slices || slices.length === 0) return
                                    var step = width / slices.length
                                    for (var i = 0; i < slices.length; ++i) {
                                        ctx.fillStyle = String(slices[i])
                                        ctx.fillRect(Math.floor(i * step), 0, Math.ceil(step) + 1, height)
                                    }
                                }
                            }
                            Text {
                                width: 38; horizontalAlignment: Text.AlignRight
                                text: "★ " + (modelData.rating || 5)
                                color: walletView.rlAccent; font.family: Theme.fontMono; font.pixelSize: 10
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }
                    }
                }

                Item {
                    width: parent.width; height: 32
                    Row {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 14
                        Rectangle {
                            height: 30; width: saveAnnualLbl.implicitWidth + 24; radius: 0
                            color: saveAnnualMa.containsMouse ? walletView.rlAccent : walletView.rlInk
                            Text {
                                id: saveAnnualLbl; anchors.centerIn: parent; text: "保存光谱图"
                                color: walletView.rlPaper; font.pixelSize: 11; font.weight: Font.Bold
                            }
                            MouseArea {
                                id: saveAnnualMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    annualCard.grabToImage(function(res) {
                                        var path = desktopBridge.picturesDir() + "/LumaCinema_Annual_" + (new Date().getFullYear()) + ".png"
                                        if (res.saveToFile(path)) desktopBridge.revealInFileManager(path)
                                    }, Qt.size(annualCard.width * 2, annualCard.height * 2))
                                }
                            }
                        }
                        Rectangle {
                            height: 30; width: closeAnnualLbl.implicitWidth + 24; radius: 0
                            color: "transparent"; border.width: 1; border.color: walletView.rlRule
                            Text {
                                id: closeAnnualLbl; anchors.centerIn: parent; text: "关闭"
                                color: walletView.rlInk; font.pixelSize: 11
                            }
                            MouseArea {
                                anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                onClicked: walletView.annualPosterOpen = false
                            }
                        }
                    }
                }
            }
        }
    }
}
