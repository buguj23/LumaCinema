pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Shapes
import LumaCinema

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
//       * Animated counters, file code, title, category & live clock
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
    property int pageIndex: (Hub.settings && Hub.settings.ticketWalletMode === "folia") ? 1 : 0
    readonly property string viewMode: pageIndex === 1 ? "folia" : "archive"
    property int columnGroupIdx: 0
    property int focusedIndex: 0
    // Compact list mode: keyboard/search/time-sorted alternative to the 3D showcase.
    property bool compactListOpen: false
    property string searchText: ""
    property string sortMode: "recent" // recent | oldest | title | rating
    property int rollDir: 1   // +1 stepping down/next, -1 stepping up/prev

    // Choreographed entrance reveal state (callout-rule draw + staggered summary/CTA)
    property real calloutReveal: 0.0
    property bool walletEntrancePlayed: false

    // Quiet footer clock string (minute-precision HH:MM so stationary archive stays at 0.0% CPU/GPU!)
    property string clockStr: formatClockNow()

    function formatClockNow() {
        var d = new Date()
        var hh = ("0" + d.getHours()).slice(-2)
        var mm = ("0" + d.getMinutes()).slice(-2)
        return hh + ":" + mm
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
    // Lazy on-demand poker fan overlay (created only when a ticket is actually opened, destroyed after dismiss)
    property bool pokerMounted: false
    property var pendingPokerTicket: null
    property int pendingPokerSerial: 1
    readonly property var pokerItem: pokerLoader.item
    readonly property bool pokerOpen: pokerItem ? pokerItem.open === true : false
    readonly property bool showcaseOpen: pokerOpen || foliaWall.hasFocus

    function openPoker(ticket, serial) {
        if (!ticket) return
        var ser = serial || 1
        if (pokerItem) {
            pokerMounted = true
            pokerItem.present(ticket, ser)
            return
        }
        pendingPokerTicket = ticket
        pendingPokerSerial = ser
        pokerMounted = true
    }

    function dismissPoker() {
        if (pokerItem) pokerItem.dismiss()
    }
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
        dismissPoker()
        rhineArchive.cancelExtraction()
        foliaWall.closeExpanded()
    }

    // Programmatic helper for verifyServer inspection (never exposed as a UI button)
    function setWalletMode(m) {
        dismissPoker()
        rhineArchive.cancelExtraction()
        foliaWall.closeExpanded()
        var nextIdx = (m === "folia" || m === "mosaic") ? 1 : 0
        if (nextIdx === 1) {
            foliaWall.filterMediaPath = ""
            foliaWall.filterTitle = ""
            foliaWall.pickRandomDrift(true)
        } else {
            playWalletEntrance(true)
        }
        pageIndex = nextIdx
        swipeOffsetX = (nextIdx === 1) ? -walletView.width : 0
        Hub.setSetting("ticketWalletMode", nextIdx === 1 ? "folia" : "archive")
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
            openPoker(activeTicket, activeSerialNumber)
        } else {
            pendingExtractIdx = focusedIndex
            rhineArchive.startExtraction(focusedIndex)
        }
    }

    function storyboardCountForPath(mp) {
        if (!mp || mp.length === 0) return 0
        var list = Hub.scrapbookFrames || []
        var c = 0
        for (let i = 0; i < list.length; ++i) {
            if (list[i] && String(list[i].mediaPath || "") === mp) c++
        }
        return c
    }

    readonly property var filteredTickets: {
        var all = Hub.tickets || []
        var q = searchText.trim().toLowerCase()
        var out = []
        for (let i = 0; i < all.length; ++i) {
            let t = all[i]
            if (!t) continue
            if (columnGroupIdx === 1 && (t.rating || 5) < 5) continue
            if (columnGroupIdx === 2 && storyboardCountForPath(String(t.path || "")) <= 0) continue
            if (columnGroupIdx === 3) {
                let m = String(t.materialTheme || "classic")
                if (!(m === "classic" || m === "holo" || m === "velvet" || m === "obsidian")) continue
            }
            if (q.length > 0) {
                let hay = (String(t.title || "") + " " + String(t.note || "") + " "
                           + String(t.watchedAt || "") + " " + String(t.materialTheme || "")).toLowerCase()
                if (hay.indexOf(q) < 0) continue
            }
            out.push(t)
        }
        if (sortMode === "oldest") {
            out.sort(function(a, b) { return String(a.watchedAt || "").localeCompare(String(b.watchedAt || "")) })
        } else if (sortMode === "title") {
            out.sort(function(a, b) { return String(a.title || "").localeCompare(String(b.title || "")) })
        } else if (sortMode === "rating") {
            out.sort(function(a, b) { return Number(b.rating || 0) - Number(a.rating || 0) })
        }
        return out
    }

    function cycleSortMode() {
        sortMode = sortMode === "recent" ? "oldest"
                   : (sortMode === "oldest" ? "title"
                   : (sortMode === "title" ? "rating" : "recent"))
    }

    function sortLabel(mode) {
        if (mode === "oldest") return "最早"
        if (mode === "title") return "片名"
        if (mode === "rating") return "评分"
        return "最近"
    }

    readonly property var activeTicket: (filteredTickets.length > 0)
                                        ? filteredTickets[Math.max(0, Math.min(focusedIndex, filteredTickets.length - 1))]
                                        : null

    // Per-ticket signature color: DB-precomputed accentColor (ZERO GUI-thread JPEG decode!),
    // falling back to barcode palette analysis only for legacy tickets (Rust backfills accent on list).
    function extractSignatureColor(tk) {
        if (!tk) return "#c8a566"
        var pre = String(tk.accentColor || "").trim()
        if (pre.length >= 7 && pre[0] === "#") return pre
        var bc = tk.barcode || []
        var bestHex = ""
        var bestScore = -1.0
        for (let i = 0; i < bc.length; ++i) {
            let s = String(bc[i] || "")
            if (s.length < 7 || s[0] !== "#") continue
            let c = Qt.color(s)
            let r = c.r, g = c.g, b = c.b
            let mx = Math.max(r, g, b), mn = Math.min(r, g, b)
            let d = mx - mn
            let l = (mx + mn) * 0.5
            let sat = (d < 0.001) ? 0.0 : (d / (1.0 - Math.abs(2.0 * l - 1.0)))
            let lWeight = Math.max(0.05, 1.0 - Math.abs(l - 0.46) * 1.9)
            let score = sat * lWeight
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
        for (let i = 0; i < list.length; ++i) {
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
        if (!Hub.tickets || Hub.tickets.length === 0) return 0.0
        var sum = 0
        for (let i = 0; i < Hub.tickets.length; ++i) sum += (Hub.tickets[i].rating || 5)
        return sum / Hub.tickets.length
    }

    function runCalloutEntrance() {
        calloutEntranceAnim.stop()
        if (Theme.reducedMotion) {
            calloutReveal = 1.0
            walletEntrancePlayed = true
            return
        }
        calloutEntranceAnim.duration = walletEntrancePlayed ? 220 : 1150
        walletEntrancePlayed = true
        calloutReveal = 0.0
        calloutEntranceAnim.restart()
    }

    function playWalletEntrance(withWave) {
        if (withWave && !walletEntrancePlayed && !Theme.reducedMotion) {
            rhineArchive.triggerEntranceWave()
        }
        runCalloutEntrance()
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
            rhineArchive.forceSnap(nextIdx, columnGroupIdx)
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
        rhineArchive.forceSnap(0, columnGroupIdx)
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
            let target = filteredTickets[idx]
            let ser = Math.max(1, filteredTickets.length - idx)
            if (target) openPoker(target, ser)
        } else {
            rhineArchive.startExtraction(idx)
        }
    }

    function enterFilmStoryboards(mediaPath, title) {
        dismissPoker()
        rhineArchive.cancelExtraction()
        foliaWall.closeExpanded()
        foliaWall.filterMediaPath = mediaPath || ""
        foliaWall.filterTitle = title || ""
        foliaWall.pickRandomDrift(true)
        pageIndex = 1
        swipeDragging = false
        swipeOffsetX = -walletView.width
        Hub.setSetting("ticketWalletMode", "folia")
    }

    onWidthChanged: {
        if (!swipeDragging) {
            swipeOffsetX = (pageIndex === 1) ? -width : 0
        }
    }

    onVisibleChanged: {
        if (visible && pageIndex === 0) {
            clockStr = formatClockNow()
            playWalletEntrance(true)
        } else if (!visible) {
            rhineArchive.cancelExtraction()
        }
    }

    Component.onCompleted: {
        Hub.refreshTickets()
        Hub.refreshScrapbook()
        rhineArchive.forceSnap(focusedIndex, columnGroupIdx)
        swipeOffsetX = (pageIndex === 1) ? -width : 0
        if (pageIndex === 0) {
            playWalletEntrance(true)
        }
    }

    Connections {
        target: Hub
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

    // Minute-precision quiet clock check (15s interval -> 0 GPU redraws/sec when idle!)
    Timer {
        interval: 15000
        repeat: true
        running: walletView.visible && walletView.pageIndex === 0 && !walletView.showcaseOpen && walletView.Window.active
        onTriggered: {
            var next = walletView.formatClockNow()
            if (next !== walletView.clockStr) walletView.clockStr = next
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
                Hub.setSetting("ticketWalletMode", "folia")
            }
        } else {
            if (dx >= commitDist || (dx >= flickDist && velX > 420)) {
                walletView.pageIndex = 0
                Hub.setSetting("ticketWalletMode", "archive")
                walletView.playWalletEntrance(false)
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
                let dx = walletView.wheelSwipeAccumX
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
                let w = Math.max(1, walletView.width)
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
            // ALL 8 lanes — including lane 0 with stored colored tickets — glide and loop cyclically together!
            if (walletView.pageIndex === 0 && Math.abs(dy) > 0) {
                let norm = hasPixel ? (-dy / 48.0) : (-dy / 120.0)
                let dir = norm >= 0 ? 1 : -1
                rhineArchive.cancelExtraction()
                rhineArchive.cancelMomentum()

                if (hasPixel) {
                    let nowMs = Date.now()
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
                } else {
                    rhineArchive.impulseScrollWave(norm, dir)
                }
                ev.accepted = true
            } else {
                ev.accepted = false
            }
        }
    }

    Behavior on swipeOffsetX {
        enabled: !walletView.swipeDragging && !Theme.reducedMotion
        NumberAnimation { duration: Theme.durRoute; easing.type: Theme.easeOutEmphasized }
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
                             && !walletView.compactListOpen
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
                    if (!walletView.visible || walletView.pageIndex !== 0 || walletView.pokerOpen) return
                    var list = walletView.filteredTickets
                    var useIdx = Math.max(0, Math.min(tIdx, list.length - 1))
                    if (useIdx >= 0 && useIdx < list.length && list[useIdx]) {
                        let ser = Math.max(1, list.length - useIdx)
                        walletView.openPoker(list[useIdx], ser)
                    }
                }
            }

            // Soft optical lens vignette around the 3D stage (native QtQuick.Shapes radial gradient)
            Shape {
                id: stageVignette
                anchors.fill: parent
                readonly property real cx: width * 0.5
                readonly property real cy: height * 0.52
                readonly property real rOuter: Math.max(1, Math.sqrt(cx * cx + cy * cy))

                ShapePath {
                    strokeColor: "transparent"
                    strokeWidth: 0
                    fillGradient: RadialGradient {
                        centerX: stageVignette.cx
                        centerY: stageVignette.cy
                        centerRadius: stageVignette.rOuter
                        focalX: stageVignette.cx
                        focalY: stageVignette.cy
                        focalRadius: stageVignette.rOuter * 0.36
                        GradientStop {
                            position: 0.0
                            color: Theme.darkMode ? Qt.rgba(0, 0, 0, 0) : Qt.rgba(110 / 255, 95 / 255, 78 / 255, 0)
                        }
                        GradientStop {
                            position: 0.65
                            color: Theme.darkMode ? Qt.rgba(0, 0, 0, 0.10) : Qt.rgba(110 / 255, 95 / 255, 78 / 255, 0.035)
                        }
                        GradientStop {
                            position: 1.0
                            color: Theme.darkMode ? Qt.rgba(0, 0, 0, 0.34) : Qt.rgba(110 / 255, 95 / 255, 78 / 255, 0.12)
                        }
                    }
                    startX: 0; startY: 0
                    PathLine { x: stageVignette.width; y: 0 }
                    PathLine { x: stageVignette.width; y: stageVignette.height }
                    PathLine { x: 0; y: stageVignette.height }
                    PathLine { x: 0; y: 0 }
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
                            text: "观影存根  ·  典藏档案"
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
                        let dt = Math.max(4, now - walletView.pLastMs)
                        walletView.pVelX = ((mouse.x - walletView.pLastX) / dt) * 1000.0
                        walletView.pLastX = mouse.x
                        walletView.pLastMs = now
                        let w = Math.max(1, walletView.width)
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
                        let idx = rhineArchive.hitTestTicket(mouse.x, mouse.y)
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
            // TOP-LEFT ARCHIVE HEADER (Refined Cinema Atelier Typography)
            // -----------------------------------------------------------------
            Column {
                id: walletHeaderCol
                z: 10
                anchors.top: parent.top; anchors.left: parent.left
                anchors.topMargin: Math.round(64 + 14 * walletView.hudScale)
                anchors.leftMargin: Math.round(44 * walletView.hudScale)
                spacing: 3

                Text {
                    text: "观影票夹"
                    color: walletView.rlInk
                    font.family: Theme.fontSans
                    font.pixelSize: Math.round(28 * walletView.hudScale)
                    font.weight: Font.Bold
                    font.letterSpacing: 0.4
                }
                Text {
                    text: walletView.filteredTickets.length > 0
                          ? ("观影票根典藏 · " + walletView.filteredTickets.length + " 枚  ·  按住左滑进入分镜墙")
                          : "观影票根典藏 · 暂无已锻造票根"
                    color: walletView.rlMuted
                    font.family: Theme.fontSans
                    font.pixelSize: Math.round(12.5 * walletView.hudScale)
                }
            }

            // Unobtrusive top-right quick actions (keeps 3D cassette array clean while ensuring discoverability)
            Row {
                z: 12
                anchors.top: parent.top; anchors.right: parent.right
                anchors.topMargin: Math.round(64 + 16 * walletView.hudScale)
                anchors.rightMargin: Math.round(36 * walletView.hudScale)
                spacing: 8

                IconButton {
                    iconName: walletView.compactListOpen ? "gallery" : "list"
                    label: walletView.compactListOpen ? "展陈" : "列表"
                    compact: true; outlined: true
                    active: walletView.compactListOpen
                    onDarkSurface: Theme.darkMode
                    tooltip: walletView.compactListOpen ? "返回 3D 票根展陈" : "打开紧凑列表、搜索与时间排序"
                    onClicked: {
                        walletView.compactListOpen = !walletView.compactListOpen
                        if (walletView.compactListOpen) listSearch.forceActiveFocus()
                    }
                }
                IconButton {
                    iconName: "gallery"
                    label: "分镜墙"
                    compact: true; outlined: true
                    onDarkSurface: Theme.darkMode
                    tooltip: "切换到分镜墙（也可按住向左滑动）"
                    onClicked: walletView.setWalletMode("folia")
                }
                IconButton {
                    iconName: "plus"
                    label: "锻造票根"
                    compact: true; accentFilled: true
                    tooltip: "手动为影片锻造一枚观影票根 (快捷键 N)"
                    onClicked: walletView.openNewTicketModal()
                }
            }

            // Clean Empty-State Guide (shown ONLY when 0 tickets exist)
            Rectangle {
                z: 15
                visible: walletView.filteredTickets.length === 0 && !walletView.showcaseOpen
                anchors.centerIn: parent
                width: Math.min(400, parent.width - 48)
                height: emptyCol.implicitHeight + 40
                radius: 12
                color: Theme.darkMode ? "#d811181b" : "#e8f2efe9"
                border.width: 1; border.color: walletView.rlRule

                Column {
                    id: emptyCol
                    anchors.left: parent.left; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                    anchors.leftMargin: 24; anchors.rightMargin: 24
                    spacing: 10
                    Text {
                        width: parent.width; horizontalAlignment: Text.AlignHCenter
                        text: "票夹尚无观影记忆"
                        color: walletView.rlInk; font.pixelSize: 16; font.weight: Font.DemiBold
                    }
                    Text {
                        width: parent.width; horizontalAlignment: Text.AlignHCenter; wrapMode: Text.Wrap
                        text: "看完一部影片或点击下方按钮，挑选定格剧照与手作纸材，将它压入专属票根档案。"
                        color: walletView.rlMuted; font.pixelSize: 12; lineHeight: 1.45
                    }
                    Item {
                        width: parent.width; height: 36
                        IconButton {
                            anchors.centerIn: parent
                            iconName: "ticket"; label: "锻造首张观影票根"; accentFilled: true
                            onClicked: walletView.openNewTicketModal()
                        }
                    }
                }
            }

            // Compact searchable list alternative to the 3D showcase (adaptive height, mini still thumbnails)
            BentoMotion {
                id: compactListPanel
                z: 11
                active: walletView.compactListOpen
                manageVisible: true
                enterOffsetY: 10
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.topMargin: Math.max(120, walletHeaderCol.anchors.topMargin + walletHeaderCol.implicitHeight + 14)
                anchors.leftMargin: Math.round(44 * walletView.hudScale)
                anchors.rightMargin: Math.round(36 * walletView.hudScale)
                readonly property real availH: Math.max(170, parent.height - anchors.topMargin - 28)
                readonly property real listMaxH: Math.max(64, availH - 104)
                height: Math.min(availH, compactTicketList.y + compactTicketList.height + 14)

                Rectangle {
                    anchors.fill: parent
                    radius: 14
                    color: Theme.darkMode ? "#ee11161a" : "#f5f2ede6"
                    border.width: 1; border.color: walletView.rlRule

                MouseArea {
                    anchors.fill: parent
                    acceptedButtons: Qt.AllButtons
                    onWheel: function(w) { w.accepted = true }
                }

                Item {
                    id: compactListHeader
                    x: 16; y: 14
                    width: parent.width - 32
                    height: 64

                    Row {
                        width: parent.width
                        spacing: 8
                        Rectangle {
                            width: Math.max(140, parent.width - sortBtn.width - filterRow.width - 16)
                            height: 34; radius: 8
                            color: Theme.darkMode ? "#16ffffff" : "#12000000"
                            border.width: 1; border.color: listSearch.activeFocus ? Theme.uiAccent : walletView.rlRule
                            TextInput {
                                id: listSearch
                                anchors.fill: parent
                                anchors.leftMargin: 12; anchors.rightMargin: 12
                                verticalAlignment: TextInput.AlignVCenter
                                color: walletView.rlInk
                                selectionColor: walletView.rlAccent
                                selectedTextColor: "#ffffff"
                                font.family: Theme.fontSans; font.pixelSize: 13
                                text: walletView.searchText
                                onTextChanged: walletView.searchText = text
                                Accessible.name: "搜索票根"
                                Keys.onEscapePressed: {
                                    if (walletView.searchText.length > 0) walletView.searchText = ""
                                    else walletView.compactListOpen = false
                                }
                                Text {
                                    anchors.verticalCenter: parent.verticalCenter
                                    visible: listSearch.text.length === 0
                                    text: "搜索片名、备注、日期或工艺…"
                                    color: walletView.rlSubtle
                                    font.family: Theme.fontSans; font.pixelSize: 13
                                }
                            }
                        }
                        IconButton {
                            id: sortBtn
                            iconName: "list"
                            label: "排序：" + walletView.sortLabel(walletView.sortMode)
                            compact: true; outlined: true
                            onDarkSurface: Theme.darkMode
                            tooltip: "切换排序：最近 / 最早 / 片名 / 评分"
                            onClicked: walletView.cycleSortMode()
                        }
                        Row {
                            id: filterRow
                            spacing: 6
                            anchors.verticalCenter: parent.verticalCenter
                            Repeater {
                                model: walletView.columnGroups
                                IconButton {
                                    required property var modelData
                                    required property int index
                                    label: modelData.label
                                    compact: true; outlined: true
                                    active: walletView.columnGroupIdx === index
                                    onDarkSurface: Theme.darkMode
                                    onClicked: walletView.columnGroupIdx = index
                                }
                            }
                        }
                    }

                    Text {
                        anchors.top: parent.top; anchors.topMargin: 43
                        text: walletView.filteredTickets.length > 0
                              ? ("共 " + walletView.filteredTickets.length + " 枚 · 点击任意行查看完整票根")
                              : "没有匹配的票根"
                        color: walletView.rlMuted
                        font.family: Theme.fontSans; font.pixelSize: 11
                    }
                }

                ListView {
                    id: compactTicketList
                    x: 12
                    y: 84
                    width: parent.width - 24
                    height: Math.min(compactListPanel.listMaxH, Math.max(36, contentHeight))
                    clip: true
                    spacing: 4
                    model: walletView.filteredTickets
                    boundsBehavior: Flickable.StopAtBounds

                    delegate: BentoMotion {
                        id: ticketRowMotion
                        required property var modelData
                        required property int index
                        width: compactTicketList.width - 8
                        height: 62
                        staggerIndex: Math.min(index, 8)
                        enterOffsetY: 8
                        enterDuration: Theme.durFeedbackSlow
                        hovered: rowMa.containsMouse
                        pressed: rowMa.pressed
                        hoverScale: 1.0
                        pressScale: 0.988
                        Accessible.role: Accessible.Button
                        Accessible.name: "票根：" + String(modelData.title || "未命名影片")
                        Keys.onReturnPressed: {
                            walletView.focusedIndex = index
                            walletView.openPoker(modelData, walletView.filteredTickets.length - index)
                        }
                        Keys.onEnterPressed: {
                            walletView.focusedIndex = index
                            walletView.openPoker(modelData, walletView.filteredTickets.length - index)
                        }

                        Rectangle {
                            anchors.fill: parent
                            radius: 10
                            color: rowMa.containsMouse ? (Theme.darkMode ? "#1effffff" : "#12000000")
                                                       : (ticketRowMotion.index % 2 === 1 ? (Theme.darkMode ? "#08ffffff" : "#06000000") : "transparent")
                            border.width: rowMa.containsMouse ? 1 : 0
                            border.color: Qt.rgba(Theme.uiAccent.r, Theme.uiAccent.g, Theme.uiAccent.b, 0.32)
                            Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
                            Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
                            Row {
                                anchors.fill: parent
                                anchors.leftMargin: 10; anchors.rightMargin: 12
                                spacing: 12

                                Rectangle {
                                    width: 72; height: 40; radius: 6
                                    anchors.verticalCenter: parent.verticalCenter
                                    color: walletView.extractSignatureColor(ticketRowMotion.modelData)
                                    clip: true
                                    RoundedImage {
                                        id: rowThumb
                                        anchors.fill: parent
                                        radius: 6
                                        maxDecodeWidth: 200
                                        readonly property string rawStill: ticketRowMotion.modelData && ticketRowMotion.modelData.stillPath ? String(ticketRowMotion.modelData.stillPath) : ""
                                        source: rawStill.length > 0 ? (rawStill.indexOf("file://") === 0 || rawStill.indexOf("://") > 0 ? rawStill : ("file://" + rawStill)) : ""
                                    }
                                    Rectangle {
                                        visible: !rowThumb.ready
                                        anchors.left: parent.left; anchors.top: parent.top; anchors.bottom: parent.bottom
                                        width: 4
                                        color: walletView.rlAccent
                                    }
                                }

                                Column {
                                    width: Math.max(80, parent.width - 72 - 64 - 18 - 36)
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 3
                                    Text {
                                        width: parent.width
                                        text: String(ticketRowMotion.modelData.title || "未命名影片")
                                        color: walletView.rlInk
                                        font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.DemiBold
                                        elide: Text.ElideRight
                                    }
                                    Text {
                                        width: parent.width
                                        text: (String(ticketRowMotion.modelData.watchedAt || "").slice(0, 10) || "无日期")
                                              + "  ·  " + String(ticketRowMotion.modelData.materialTheme || "classic")
                                              + (String(ticketRowMotion.modelData.note || "").length > 0 ? ("  ·  " + String(ticketRowMotion.modelData.note)) : "")
                                        color: walletView.rlMuted
                                        font.family: Theme.fontMono; font.pixelSize: 10
                                        elide: Text.ElideRight
                                    }
                                }

                                Text {
                                    width: 64
                                    horizontalAlignment: Text.AlignRight
                                    anchors.verticalCenter: parent.verticalCenter
                                    text: "★".repeat(Math.max(1, Math.min(5, Number(ticketRowMotion.modelData.rating || 5))))
                                    color: walletView.rlAccent
                                    font.pixelSize: 11
                                }

                                VectorIcon {
                                    name: "chevron-right"; size: 14
                                    color: walletView.rlMuted
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                            }
                            MouseArea {
                                id: rowMa
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    walletView.focusedIndex = ticketRowMotion.index
                                    walletView.openPoker(ticketRowMotion.modelData, walletView.filteredTickets.length - ticketRowMotion.index)
                                }
                            }
                        }
                    }
                }
                }
            }

            // Minimal clean footer: quiet minute clock (zero continuous 240Hz animation wakeups!)
            Row {
                z: 12
                anchors.right: parent.right; anchors.bottom: parent.bottom
                anchors.rightMargin: Math.round(44 * walletView.hudScale)
                anchors.bottomMargin: 24
                spacing: 10
                Text {
                    text: walletView.clockStr
                    color: walletView.rlSubtle
                    font.family: Theme.fontMono; font.pixelSize: 10; font.letterSpacing: 0.9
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
            topInset: 54
            visible: walletView.swipeOffsetX < -1
            wallActive: walletView.visible && walletView.pageIndex === 1 && !walletView.swipeDragging && !walletView.showcaseOpen

            onPlayFrameRequested: function(mp, ts, title) {
                walletView.playMedia(mp, ts, false, title, 0)
            }
            onSetCoverRequested: function(fr) {
                if (!fr || !fr.imagePath) return
                var list = Hub.tickets || []
                for (let i = 0; i < list.length; ++i) {
                    if (String(list[i].path || "") === String(fr.mediaPath || "")) {
                        let t = list[i]
                        Hub.updateTicket(Number(t.id), {
                            title: String(t.title || ""),
                            rating: Number(t.rating || 5),
                            note: String(t.note || ""),
                            materialTheme: String(t.materialTheme || "classic"),
                            stillPath: String(fr.imagePath),
                            timestampSec: Number(fr.timestampSec || -1)
                        })
                        Hub.refreshTickets()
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
    // POP-UP TICKET + 4 UNIFORM-SIZE MUSEUM COTTON-RAG POKER FAN OVERLAY (LAZY LOADER)
    // =========================================================================
    Loader {
        id: pokerLoader
        anchors.fill: parent
        z: 80
        active: walletView.pokerMounted
        sourceComponent: pokerComp
        onLoaded: {
            if (walletView.pendingPokerTicket) {
                let t = walletView.pendingPokerTicket
                let s = walletView.pendingPokerSerial
                walletView.pendingPokerTicket = null
                if (walletView.pokerItem) walletView.pokerItem.present(t, s)
            }
        }
    }

    Component {
        id: pokerComp
        TicketPokerFanOverlay {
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
                walletView.pendingPokerTicket = null
                Qt.callLater(function() {
                    if (walletView.pokerItem && walletView.pokerItem.open) return
                    walletView.pokerMounted = false
                })
            }
        }
    }
}
