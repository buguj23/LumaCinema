import QtQuick
import QtQuick.Layouts
import LumaCinema
import "../components"

// LumaCinema v0.7 — 1:1 Animated & Interactive Dual-Stage Collector Ticket Vault
//   Stage 0 ("archive"): 1:1 faithful port of LBEILC/RhineLabUI
//     - GPU-batched 3D telephoto-perspective frosted architectural cassette matrix (RhineArchiveItem)
//       * ZERO software Canvas redraw loop (single QSGGeometryNode draw call!)
//       * Exact entrance archiveWave, baselineSelectionWave cosine ripples, quiet idleWave breathing
//       * Exact ThemeWave Manhattan color sweep on Dark ↔ Light toggle
//       * Exact pointer parallax (±0.12) & per-slab +0.28 hover lift
//       * Exact ArchiveDrag 2x2 inverse-projection free-plane drag + ArchivePlaneMomentum coast/snap
//       * Exact DecryptionController diagonal scanline + corner L-brackets + top-to-bottom frost reveal
//       * GPU-transformed homography ticket letterpress strictly clipped inside the lifted slab
//       * Direction-aware 460ms RhineRollingText for counters, file code, title, category & live clock
//     - Clicking any slab / ACCESS FILE / Enter lifts, decrypts & spreads TicketPokerFanOverlay
//   Stage 1 ("folia"):   1:1 faithful port of chthollyphile/folia-major (FoliaStoryboardWall)
//     - Dedicated strictly to Storyboard Frame Exhibition (12x8 templates, 0px sharp square corners)
//   Gesture Disambiguation:
//     - Drag UP / DOWN / RIGHT / diagonal (or middle-button drag) -> free 3D plane drag with inertia
//     - Press-and-hold strictly LEFT swipe (or 2-finger horizontal touchpad swipe) -> 1:1 Folia peel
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
    property bool annualPosterOpen: false
    property int rollDir: 1   // +1 stepping down/next, -1 stepping up/prev

    // Choreographed entrance reveal state (callout-rule draw + staggered summary/CTA)
    property real calloutReveal: 0.0

    // Live footer rolling clock string (updated at 1Hz only while visible & active)
    property string clockStr: formatClockNow()

    function formatClockNow() {
        var d = new Date()
        var hh = ("0" + d.getHours()).slice(-2)
        var mm = ("0" + d.getMinutes()).slice(-2)
        var ss = ("0" + d.getSeconds()).slice(-2)
        return hh + ":" + mm + ":" + ss
    }

    // Horizontal stage swipe state (1:1 tracking while dragging, zero damping)
    property bool swipeDragging: false
    property real swipeOffsetX: pageIndex === 1 ? -width : 0
    property real wheelSwipeAccumX: 0

    // Unified pointer gesture state in Stage 0:
    //   "none" | "pending" | "plane" | "folia_swipe"
    property string pointerMode: "none"
    property real pDownX: 0
    property real pDownY: 0
    property real pLastX: 0
    property real pLastY: 0
    property double pLastMs: 0
    property real pVelX: 0
    property bool pMoved: false
    property int pendingExtractIdx: -1

    readonly property bool isLightCanvas: !Theme.darkMode
    readonly property bool showcaseOpen: pokerOverlay.open || annualPosterOpen || foliaWall.hasFocus
    readonly property int hoveredSlabIdx: rhineArchive.hoveredIndex

    // Synced ThemeWave background interpolation helper (0.0 = Light, 1.0 = Dark)
    function mixColor(lightHex, darkHex, t) {
        var a = Qt.color(lightHex)
        var b = Qt.color(darkHex)
        var c = Math.max(0.0, Math.min(1.0, t))
        return Qt.rgba(a.r + (b.r - a.r) * c, a.g + (b.g - a.g) * c, a.b + (b.b - a.b) * c, 1.0)
    }
    readonly property real tb: rhineArchive.themeBlend
    // Steep S-step curve for ink/rule so HUD text stays razor-readable during mid-wave ThemeWave sweep
    readonly property real tbInk: tb < 0.44 ? 0.0 : (tb > 0.56 ? 1.0 : (tb - 0.44) / 0.12)

    // Exact LBEILC/RhineLabUI Light & Dark design tokens synced with ThemeWave
    readonly property color rlPaper:       mixColor("#e8e5e1", "#11181b", tb)
    readonly property color rlPanel:       Theme.darkMode ? "#172024" : "#f2efe9"
    readonly property color rlInk:         mixColor("#080a08", "#e0e3dc", tbInk)
    readonly property color rlMuted:       mixColor("#68655e", "#a6b0b1", tbInk)
    readonly property color rlSubtle:      mixColor("#78736a", "#8a9799", tbInk)
    readonly property color rlRule:        mixColor("#504b41", "#536166", tbInk)
    readonly property color rlTickMuted:   mixColor("#aaa59a", "#536166", tbInk)
    readonly property color rlTickActive:  mixColor("#24261f", "#e0e3dc", tbInk)
    readonly property color rlAccent:      mixColor("#a67d48", "#c5a16b", tbInk)
    readonly property color rlBtnHover:    mixColor("#e4d5c1", "#1d272b", tbInk)
    readonly property color rlStatusDot:   mixColor("#777b60", "#e0e3dc", tbInk)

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
        rhineArchive.cancelExtraction()
        foliaWall.closeExpanded()
        annualPosterOpen = false
    }

    // Programmatic helper for verifyServer inspection (never exposed as a UI button)
    function setWalletMode(m) {
        pokerOverlay.dismiss()
        rhineArchive.cancelExtraction()
        foliaWall.closeExpanded()
        annualPosterOpen = false
        var nextIdx = (m === "folia" || m === "mosaic") ? 1 : 0
        if (nextIdx === 1) {
            foliaWall.filterMediaPath = ""
            foliaWall.filterTitle = ""
            foliaWall.pickRandomDrift(true)
        } else {
            rhineArchive.triggerEntranceWave()
            runCalloutEntrance()
        }
        pageIndex = nextIdx
        swipeOffsetX = (nextIdx === 1) ? -walletView.width : 0
        hub.setSetting("ticketWalletMode", nextIdx === 1 ? "folia" : "archive")
    }

    function activeSlotScreenPos() {
        return rhineArchive.activeSlotScreenPos()
    }

    function receiveIncomingTicket() {
        columnGroupIdx = 0
        focusedIndex = 0
        pageIndex = 0
        swipeOffsetX = 0
        rhineArchive.receiveIncomingTicket()
    }

    function openActiveTicketShowcase() {
        if (!activeTicket) return
        if (Theme.reducedMotion) {
            pokerOverlay.present(activeTicket, activeSerialNumber)
        } else {
            pendingExtractIdx = focusedIndex
            rhineArchive.startExtraction(focusedIndex)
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

    // Per-ticket signature color: extracts dominant hue from the ticket's ACTUAL cover still photo first,
    // falling back to chroma-weighted barcode analysis when no still is attached!
    function extractSignatureColor(tk) {
        if (!tk) return "#c8a566"
        var sp = String(tk.stillPath || "")
        if (sp.length > 0) {
            var fromStill = rhineArchive.sampleStillColor(sp)
            if (fromStill && fromStill.length >= 7) return fromStill
        }
        var bc = tk.barcode || []
        var bestHex = ""
        var bestScore = -1.0
        for (var i = 0; i < bc.length; ++i) {
            var s = String(bc[i] || "")
            if (s.length < 7 || s[0] !== "#") continue
            var c = Qt.color(s)
            var r = c.r, g = c.g, b = c.b
            var mx = Math.max(r, g, b), mn = Math.min(r, g, b)
            var d = mx - mn
            var l = (mx + mn) * 0.5
            var sat = (d < 0.001) ? 0.0 : (d / (1.0 - Math.abs(2.0 * l - 1.0)))
            var lWeight = Math.max(0.05, 1.0 - Math.abs(l - 0.46) * 1.9)
            var score = sat * lWeight
            if (score > bestScore) {
                bestScore = score
                bestHex = s
            }
        }
        return bestHex.length > 0 ? bestHex : "#c8a566"
    }

    readonly property var ticketSignatureColors: {
        var list = filteredTickets
        var out = []
        for (var i = 0; i < list.length; ++i) {
            out.push(extractSignatureColor(list[i]))
        }
        return out
    }
    readonly property color activeSignatureColor: {
        var idx = Math.max(0, Math.min(focusedIndex, ticketSignatureColors.length - 1))
        return (ticketSignatureColors.length > idx) ? ticketSignatureColors[idx] : "#c8a566"
    }
    readonly property int activeSerialNumber: filteredTickets.length > 0
                                              ? Math.max(1, filteredTickets.length - Math.max(0, Math.min(focusedIndex, filteredTickets.length - 1)))
                                              : 0
    readonly property real avgRating: {
        if (!hub.tickets || hub.tickets.length === 0) return 0.0
        var sum = 0
        for (var i = 0; i < hub.tickets.length; ++i) sum += (hub.tickets[i].rating || 5)
        return sum / hub.tickets.length
    }

    function runCalloutEntrance() {
        calloutEntranceAnim.stop()
        if (Theme.reducedMotion) {
            calloutReveal = 1.0
        } else {
            calloutReveal = 0.0
            calloutEntranceAnim.restart()
        }
    }

    function stepSelection(delta) {
        var n = filteredTickets.length
        if (n === 0) return
        rhineArchive.cancelExtraction()
        rhineArchive.cancelMomentum()
        rollDir = delta >= 0 ? 1 : -1
        var nextIdx = (focusedIndex + delta + n) % n
        if (nextIdx !== focusedIndex) {
            focusedIndex = nextIdx
            rhineArchive.emitSelectionRipple(nextIdx, columnGroupIdx)
        }
    }

    // Non-pingpong directional scroll step: scrolling down NEVER reverses backwards to ticket 0!
    function stepSelectionClamped(delta) {
        var n = filteredTickets.length
        if (n === 0) return
        rhineArchive.cancelExtraction()
        rhineArchive.cancelMomentum()
        rollDir = delta >= 0 ? 1 : -1
        var nextIdx = Math.max(0, Math.min(n - 1, focusedIndex + delta))
        if (nextIdx !== focusedIndex) {
            focusedIndex = nextIdx
        }
    }

    function stepColumnGroup(delta) {
        rhineArchive.cancelExtraction()
        rhineArchive.cancelMomentum()
        rollDir = delta >= 0 ? 1 : -1
        var n = columnGroups.length
        columnGroupIdx = (columnGroupIdx + delta + n) % n
        focusedIndex = 0
        rhineArchive.emitSelectionRipple(0, columnGroupIdx)
    }

    function selectSlabIndex(idx) {
        if (idx < 0 || idx >= filteredTickets.length) return
        rollDir = idx >= focusedIndex ? 1 : -1
        if (idx !== focusedIndex) {
            focusedIndex = idx
            rhineArchive.emitSelectionRipple(idx, columnGroupIdx)
        }
        pendingExtractIdx = idx
        if (Theme.reducedMotion) {
            var target = filteredTickets[idx]
            var ser = Math.max(1, filteredTickets.length - idx)
            if (target) pokerOverlay.present(target, ser)
        } else {
            rhineArchive.startExtraction(idx)
        }
    }

    function enterFilmStoryboards(mediaPath, title) {
        pokerOverlay.dismiss()
        rhineArchive.cancelExtraction()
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

    onVisibleChanged: {
        if (visible && pageIndex === 0) {
            clockStr = formatClockNow()
            runCalloutEntrance()
            rhineArchive.triggerEntranceWave()
        } else if (!visible) {
            rhineArchive.cancelExtraction()
        }
    }

    Component.onCompleted: {
        hub.refreshTickets()
        hub.refreshScrapbook()
        rhineArchive.forceSnap(focusedIndex, columnGroupIdx)
        swipeOffsetX = (pageIndex === 1) ? -width : 0
        if (pageIndex === 0) {
            runCalloutEntrance()
            rhineArchive.triggerEntranceWave()
        }
    }

    Connections {
        target: hub
        function onTicketsChanged() {
            if (walletView.focusedIndex >= walletView.filteredTickets.length) {
                walletView.focusedIndex = Math.max(0, walletView.filteredTickets.length - 1)
                rhineArchive.forceSnap(walletView.focusedIndex, walletView.columnGroupIdx)
            }
        }
    }

    // Callout choreographed rule draw & staggered reveal (LBEILC/RhineLabUI src/style.css)
    NumberAnimation {
        id: calloutEntranceAnim
        target: walletView
        property: "calloutReveal"
        from: 0.0; to: 1.0
        duration: 1150
        easing.type: Easing.OutCubic
    }

    // 1Hz rolling clock — strictly paused when hidden/unfocused/Folia/modal open
    Timer {
        interval: 1000
        repeat: true
        running: walletView.visible && walletView.pageIndex === 0 && !walletView.showcaseOpen && walletView.Window.active
        onTriggered: walletView.clockStr = walletView.formatClockNow()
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
    // HORIZONTAL STAGE SWIPE COMMIT (1:1 tracking while dragging, zero damping)
    // =========================================================================
    readonly property real swipeCommitDist: Math.max(96, Math.min(180, Math.round(walletView.width * 0.18)))

    function commitSwipeRelease(dx, velX) {
        var commitDist = walletView.swipeCommitDist
        var flickDist = 64
        if (walletView.pageIndex === 0) {
            if (-dx >= commitDist || (-dx >= flickDist && velX < -420)) {
                // Swiping left WITHOUT clicking a ticket -> ALL storyboards with fresh random drift!
                rhineArchive.cancelExtraction()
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
                walletView.runCalloutEntrance()
                rhineArchive.triggerEntranceWave()
            }
        }
        walletView.swipeDragging = false
        walletView.swipeOffsetX = (walletView.pageIndex === 1) ? -walletView.width : 0
    }

    // In Folia Stage (pageIndex === 1), press-and-hold right swipe returns 1:1 to RhineLab
    DragHandler {
        id: foliaBackSwipeDrag
        enabled: !walletView.showcaseOpen && walletView.pageIndex === 1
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
                walletView.pDownX = centroid.position.x
                walletView.pLastX = centroid.position.x
                walletView.pLastMs = Date.now()
                walletView.pVelX = 0
            } else if (walletView.swipeDragging) {
                walletView.commitSwipeRelease(centroid.position.x - walletView.pDownX, walletView.pVelX)
            }
        }
        onCentroidChanged: {
            if (!active || !walletView.swipeDragging) return
            var now = Date.now()
            var dt = Math.max(4, now - walletView.pLastMs)
            walletView.pVelX = ((centroid.position.x - walletView.pLastX) / dt) * 1000.0
            walletView.pLastX = centroid.position.x
            walletView.pLastMs = now
            var dx = centroid.position.x - walletView.pDownX
            var w = Math.max(1, walletView.width)
            walletView.swipeOffsetX = (dx >= 0) ? Math.min(0, -w + dx) : (-w + dx * 0.12)
        }
    }

    // Two-finger horizontal touchpad swipe support (1:1 pixelDelta.x tracking + auto settle)
    Timer {
        id: wheelSwipeSettleTimer
        interval: 160
        repeat: false
        onTriggered: {
            if (walletView.swipeDragging && walletView.pointerMode !== "folia_swipe" && !foliaBackSwipeDrag.active) {
                var dx = walletView.wheelSwipeAccumX
                walletView.wheelSwipeAccumX = 0
                walletView.commitSwipeRelease(dx, 0)
            }
        }
    }

    // Unified Wheel & Two-Finger Touchpad Scroll Handler
    //   - Vertical (mouse wheel / middle wheel / 2-finger Y): staggered alternating ~1s glides + multi-segment waves
    //   - Horizontal (2-finger X): 1:1 peel straight into Folia Storyboard Wall!
    property real wheelRowAccum: 0.0
    property real wheelWaveAccum: 0.0
    property int wheelLastDir: 0
    property double wheelLastWaveMs: 0

    WheelHandler {
        id: unifiedWheelHandler
        enabled: !walletView.showcaseOpen
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
        onWheel: function(ev) {
            var hasPixel = ev.pixelDelta && (Math.abs(ev.pixelDelta.x) > 0 || Math.abs(ev.pixelDelta.y) > 0)
            var dx = hasPixel ? ev.pixelDelta.x : ((ev.angleDelta && ev.angleDelta.x) ? ev.angleDelta.x : 0)
            var dy = hasPixel ? ev.pixelDelta.y : ((ev.angleDelta && ev.angleDelta.y) ? ev.angleDelta.y : 0)

            // Horizontal 2-finger touchpad peel between RhineLab <-> Folia
            if (Math.abs(dx) > Math.abs(dy) * 1.5 && Math.abs(dx) >= 1 && ev.device.type === PointerDevice.TouchPad) {
                if (walletView.pageIndex === 1 && foliaWall.camX > 4 && dx > 0) {
                    ev.accepted = false
                    return
                }
                walletView.swipeDragging = true
                walletView.wheelSwipeAccumX += dx * 1.45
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
                return
            }

            // Vertical mouse wheel / middle-button / 2-finger touchpad scroll in RhineLab Archive!
            if (walletView.pageIndex === 0 && Math.abs(dy) > 0) {
                var norm = hasPixel ? (-dy / 48.0) : (-dy / 120.0)
                var dir = norm >= 0 ? 1 : -1

                if (hasPixel) {
                    var nowMs = Date.now()
                    if (dir !== walletView.wheelLastDir || (nowMs - walletView.wheelLastWaveMs) > 220) {
                        // Instant 0ms response on first pixel of a 2-finger touchpad swipe (or direction reversal)
                        walletView.wheelWaveAccum = 0.0
                        walletView.wheelLastDir = dir
                        walletView.wheelLastWaveMs = nowMs
                        rhineArchive.impulseScrollWave(dir * 1.0, dir)
                    } else {
                        walletView.wheelWaveAccum += norm
                        if (Math.abs(walletView.wheelWaveAccum) >= 0.60) {
                            walletView.wheelWaveAccum = 0.0
                            walletView.wheelLastWaveMs = nowMs
                            rhineArchive.impulseScrollWave(dir * 0.9, dir)
                        }
                    }
                    walletView.wheelRowAccum += norm
                    if (Math.abs(walletView.wheelRowAccum) >= 0.72) {
                        var step = walletView.wheelRowAccum > 0 ? 1 : -1
                        walletView.wheelRowAccum = 0.0
                        walletView.stepSelectionClamped(step)
                    }
                } else {
                    rhineArchive.impulseScrollWave(norm, dir)
                    walletView.stepSelectionClamped(dir)
                }
                ev.accepted = true
            } else {
                ev.accepted = false
            }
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
        // STAGE 0: 1:1 GPU-BATCHED LBEILC/RhineLabUI 3D ARCHITECTURAL ARCHIVE
        // ---------------------------------------------------------------------
        Item {
            id: rhineArchiveStage
            x: 0; y: 0
            width: walletView.width
            height: walletView.height
            visible: walletView.swipeOffsetX > -walletView.width + 1
            clip: true

            // Exact RhineLab paper background synced with ThemeWave
            Rectangle {
                anchors.fill: parent
                color: walletView.rlPaper
            }

            // Single-draw-call GPU 3D Frosted Polymer Cassette Matrix
            RhineArchiveItem {
                id: rhineArchive
                anchors.fill: parent
                darkTheme: Theme.darkMode
                ticketCount: walletView.filteredTickets.length
                selectedIndex: walletView.focusedIndex
                columnGroup: walletView.columnGroupIdx
                activeBarcode: (walletView.activeTicket && walletView.activeTicket.barcode) ? walletView.activeTicket.barcode : []
                ticketColors: walletView.ticketSignatureColors
                reducedMotion: Theme.reducedMotion
                animEnabled: walletView.visible
                             && walletView.pageIndex === 0
                             && !walletView.showcaseOpen
                             && walletView.Window.active

                onDraggedSelectionStep: function(newIdx, newCol) {
                    if (newCol !== walletView.columnGroupIdx && newCol >= 0 && newCol < walletView.columnGroups.length) {
                        walletView.rollDir = newCol >= walletView.columnGroupIdx ? 1 : -1
                        walletView.columnGroupIdx = newCol
                    }
                    if (newIdx !== walletView.focusedIndex && newIdx >= 0 && newIdx < walletView.filteredTickets.length) {
                        walletView.rollDir = newIdx >= walletView.focusedIndex ? 1 : -1
                        walletView.focusedIndex = newIdx
                    }
                }

                onExtractionCompleted: function(tIdx) {
                    if (!walletView.visible || walletView.pageIndex !== 0 || pokerOverlay.open) return
                    var list = walletView.filteredTickets
                    var useIdx = Math.max(0, Math.min(tIdx, list.length - 1))
                    if (useIdx >= 0 && useIdx < list.length && list[useIdx]) {
                        var ser = Math.max(1, list.length - useIdx)
                        pokerOverlay.present(list[useIdx], ser)
                    }
                }
            }

            // GPU-Transformed Ticket Letterpress + Decryption Scanline Overlay
            // Strictly mapped onto the elevated selected slab's front face via exact 4x4 homography!
            // (Perforation, notches, twin optical rings & barcode are rendered inside RhineArchiveItem
            //  with TRUE 3D Z-occlusion behind foreground slabs!)
            Item {
                id: slabFaceOverlay
                x: 0; y: 0
                width: rhineArchive.overlayWidth
                height: Math.max(0, Math.min(rhineArchive.overlayHeight, rhineArchive.selectedOverlayClipHeight))
                clip: true
                z: 4
                opacity: rhineArchive.selectedOverlayOpacity
                visible: opacity > 0.02 && height > 4
                transform: Matrix4x4 { matrix: rhineArchive.selectedTransform }

                readonly property bool dark: rhineArchive.themeBlend > 0.5
                readonly property var tk: walletView.activeTicket

                // Crisp Swiss Cinema Ticket Letterpress (upper exposed face — zero foreground bleed!)
                Column {
                    x: 20; y: 20; width: parent.width - 42; spacing: 4
                    Row {
                        spacing: 7
                        Text {
                            text: "ADMIT ONE  //  LUMA ARCHIVE"
                            color: slabFaceOverlay.dark ? "#b8e0e3dc" : "#b0262622"
                            font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold; font.letterSpacing: 0.7
                        }
                        Rectangle {
                            width: 18; height: 4; anchors.verticalCenter: parent.verticalCenter
                            color: walletView.activeSignatureColor
                        }
                    }
                    Text {
                        text: "TICKET NO. L-" + ("000" + walletView.activeSerialNumber).slice(-3)
                              + ((slabFaceOverlay.tk && slabFaceOverlay.tk.watchedAt)
                                 ? ("  ·  " + String(slabFaceOverlay.tk.watchedAt).slice(0, 10)) : "")
                        color: slabFaceOverlay.dark ? "#96a6b0b1" : "#a868625a"
                        font.family: Theme.fontMono; font.pixelSize: 8
                    }
                    Item { width: 1; height: 10 }
                    Text {
                        width: parent.width
                        text: slabFaceOverlay.tk ? String(slabFaceOverlay.tk.title || "未命名影片") : ""
                        color: slabFaceOverlay.dark ? "#e8f2ede4" : "#d8181814"
                        font.family: Theme.fontSans; font.pixelSize: 15; font.weight: Font.Bold
                        elide: Text.ElideRight
                    }
                    Text {
                        text: slabFaceOverlay.tk ? "★".repeat(Math.max(1, Math.min(5, Number(slabFaceOverlay.tk.rating || 5)))) : ""
                        color: slabFaceOverlay.dark ? "#d4c8a566" : "#c8966d32"
                        font.pixelSize: 10
                    }
                }

                // RhineLab Top-to-Bottom Frost Veil (clears downward during extraction: glassRevealAtHeight!)
                Rectangle {
                    id: frostVeil
                    anchors.left: parent.left; anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    height: parent.height * Math.max(0.0, 1.0 - rhineArchive.decryptClarity)
                    visible: rhineArchive.extracting && rhineArchive.decryptClarity < 0.99
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: "transparent" }
                        GradientStop { position: 0.16; color: slabFaceOverlay.dark ? "#96465560" : "#96f2ece2" }
                        GradientStop { position: 1.0; color: slabFaceOverlay.dark ? "#6628333a" : "#66eae1d4" }
                    }
                }

                // RhineLab Diagonal Decryption Scanline + 4 Corner L-Brackets + Center Anchor Point
                Item {
                    id: decryptHud
                    anchors.fill: parent
                    visible: rhineArchive.extracting || rhineArchive.decryptMarkers > 0.01 || rhineArchive.decryptPoint > 0.01

                    // 4 crisp corner L-brackets (SCAN_CORNERS)
                    Item {
                        anchors.fill: parent
                        anchors.margins: 12
                        opacity: rhineArchive.decryptMarkers
                        readonly property color mCol: slabFaceOverlay.dark ? "#d8e0e3dc" : "#d824221f"
                        Rectangle { x: 0; y: 0; width: 12; height: 1.4; color: parent.mCol }
                        Rectangle { x: 0; y: 0; width: 1.4; height: 12; color: parent.mCol }
                        Rectangle { anchors.right: parent.right; y: 0; width: 12; height: 1.4; color: parent.mCol }
                        Rectangle { anchors.right: parent.right; y: 0; width: 1.4; height: 12; color: parent.mCol }
                        Rectangle { x: 0; anchors.bottom: parent.bottom; width: 12; height: 1.4; color: parent.mCol }
                        Rectangle { x: 0; anchors.bottom: parent.bottom; width: 1.4; height: 12; color: parent.mCol }
                        Rectangle { anchors.right: parent.right; anchors.bottom: parent.bottom; width: 12; height: 1.4; color: parent.mCol }
                        Rectangle { anchors.right: parent.right; anchors.bottom: parent.bottom; width: 1.4; height: 12; color: parent.mCol }
                    }

                    // Diagonal scan track (bottom-left -> top-right inside card)
                    Item {
                        x: 24; y: parent.height - 26
                        width: 298; height: 2
                        transform: Rotation { angle: -34.2; origin.x: 0; origin.y: 1 }

                        Rectangle {
                            x: parent.width * rhineArchive.decryptLineA0
                            width: Math.max(0, parent.width * (rhineArchive.decryptLineA1 - rhineArchive.decryptLineA0))
                            height: 1.8
                            visible: rhineArchive.decryptLineA1 > rhineArchive.decryptLineA0 + 0.002
                            color: slabFaceOverlay.dark ? "#e8e0e3dc" : "#e824221f"
                        }
                        Rectangle {
                            x: parent.width * rhineArchive.decryptLineB0
                            width: Math.max(0, parent.width * (rhineArchive.decryptLineB1 - rhineArchive.decryptLineB0))
                            height: 1.8
                            visible: rhineArchive.decryptLineB1 > rhineArchive.decryptLineB0 + 0.002
                            color: slabFaceOverlay.dark ? "#e8e0e3dc" : "#e824221f"
                        }
                    }

                    // Glowing center anchor diamond point when line finishes retracting
                    Rectangle {
                        anchors.centerIn: parent
                        width: 7; height: 7; rotation: 45
                        color: walletView.rlAccent
                        opacity: rhineArchive.decryptPoint
                        scale: 0.7 + 0.55 * rhineArchive.decryptPoint
                    }
                }
            }

            // Unified Pointer Picking + Parallax + Smart Drag (Plane Drag vs Folia Left-Swipe)
            MouseArea {
                anchors.fill: parent
                z: 6
                hoverEnabled: true
                acceptedButtons: Qt.LeftButton | Qt.MiddleButton
                cursorShape: walletView.pointerMode === "plane"
                             ? Qt.ClosedHandCursor
                             : (walletView.hoveredSlabIdx >= 0 ? Qt.PointingHandCursor : Qt.OpenHandCursor)

                onPressed: function(mouse) {
                    if (walletView.showcaseOpen) return
                    rhineArchive.cancelMomentum()
                    walletView.pDownX = mouse.x
                    walletView.pDownY = mouse.y
                    walletView.pLastX = mouse.x
                    walletView.pLastY = mouse.y
                    walletView.pLastMs = Date.now()
                    walletView.pVelX = 0
                    walletView.pMoved = false
                    if (mouse.button === Qt.MiddleButton) {
                        walletView.pointerMode = "plane"
                        rhineArchive.beginPlaneDrag(mouse.x, mouse.y, walletView.pLastMs)
                    } else {
                        walletView.pointerMode = "pending"
                    }
                }

                onPositionChanged: function(mouse) {
                    var now = Date.now()
                    if (walletView.pointerMode === "none") {
                        if (width > 0 && height > 0) {
                            rhineArchive.setPointerNormalized(mouse.x / width - 0.5, mouse.y / height - 0.5)
                        }
                        return
                    }

                    var dx = mouse.x - walletView.pDownX
                    var dy = mouse.y - walletView.pDownY
                    var dist = Math.hypot(dx, dy)
                    if (dist > 7) walletView.pMoved = true

                    if (walletView.pointerMode === "pending" && dist >= 10) {
                        // Strict predominantly-left drag -> peel 1:1 into Folia Storyboard Wall (preserves Msg #24/#25!)
                        if (dx < -8 && Math.abs(dx) > Math.abs(dy) * 1.35) {
                            walletView.pointerMode = "folia_swipe"
                            walletView.swipeDragging = true
                            walletView.pLastX = mouse.x
                            walletView.pLastMs = now
                            walletView.pVelX = 0
                        } else {
                            // Up / down / right / diagonal -> genuine RhineLab 3D free-plane drag + inertia!
                            walletView.pointerMode = "plane"
                            rhineArchive.cancelExtraction()
                            rhineArchive.beginPlaneDrag(walletView.pDownX, walletView.pDownY, walletView.pLastMs)
                        }
                    }

                    if (walletView.pointerMode === "folia_swipe") {
                        var dt = Math.max(4, now - walletView.pLastMs)
                        walletView.pVelX = ((mouse.x - walletView.pLastX) / dt) * 1000.0
                        walletView.pLastX = mouse.x
                        walletView.pLastMs = now
                        var w = Math.max(1, walletView.width)
                        walletView.swipeOffsetX = (dx <= 0) ? Math.max(-w, dx) : (dx * 0.12)
                    } else if (walletView.pointerMode === "plane") {
                        rhineArchive.updatePlaneDrag(mouse.x, mouse.y, now)
                    }
                }

                onReleased: function(mouse) {
                    var now = Date.now()
                    var mode = walletView.pointerMode
                    walletView.pointerMode = "none"

                    if (mode === "folia_swipe") {
                        walletView.commitSwipeRelease(mouse.x - walletView.pDownX, walletView.pVelX)
                    } else if (mode === "plane") {
                        rhineArchive.endPlaneDrag(now, true)
                    } else if (!walletView.pMoved) {
                        var idx = rhineArchive.hitTestTicket(mouse.x, mouse.y)
                        if (idx >= 0) {
                            walletView.selectSlabIndex(idx)
                        }
                    }
                }

                onCanceled: {
                    if (walletView.pointerMode === "folia_swipe") {
                        walletView.swipeDragging = false
                        walletView.swipeOffsetX = (walletView.pageIndex === 1) ? -walletView.width : 0
                    } else if (walletView.pointerMode === "plane") {
                        rhineArchive.endPlaneDrag(Date.now(), false)
                    }
                    walletView.pointerMode = "none"
                }

                onExited: {
                    if (walletView.pointerMode === "none") {
                        rhineArchive.setPointerNormalized(-99, -99)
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

            // Pure sculptural RhineLab 3D cassette matrix: 5 HUD overlay blocks removed per user request.
            // Controls: hover wave, wheel/2-finger scroll wave, click slab to inspect, N to forge, left-swipe for Folia.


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

            // Minimal clean footer: live clock only (all 5 requested HUD blocks removed!)
            Row {
                z: 12
                anchors.right: parent.right; anchors.bottom: parent.bottom
                anchors.rightMargin: Math.round(44 * walletView.hudScale)
                anchors.bottomMargin: 24
                spacing: 10
                RhineRollingText {
                    width: 68
                    text: walletView.clockStr
                    color: walletView.rlSubtle
                    fontFamily: Theme.fontMono; fontPixelSize: 9; letterSpacing: 0.9
                    elideMode: Text.ElideNone
                    durationMs: 360
                    anchors.verticalCenter: parent.verticalCenter
                }
            }
        }

        // ---------------------------------------------------------------------
        // STAGE 1: 1:1 chthollyphile/folia-major STORYBOARD EXHIBITION WALL
        // (Dedicated strictly to Storyboard Frames — entered by left swipe!)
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
        onDismissed: {
            rhineArchive.cancelExtraction()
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
                            Row {
                                width: Math.max(120, parent.width - 210); height: 14
                                anchors.verticalCenter: parent.verticalCenter
                                property var slices: modelData.barcode || []
                                Repeater {
                                    model: parent.slices.length
                                    Rectangle {
                                        required property int index
                                        width: parent.width / Math.max(1, parent.slices.length)
                                        height: 14
                                        color: String(parent.slices[index])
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
                                id: closeAnnualMa; anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                onClicked: walletView.annualPosterOpen = false
                            }
                        }
                    }
                }
            }
        }
    }
}
