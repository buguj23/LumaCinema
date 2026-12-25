import QtQuick
import QtQuick.Layouts
import "../components"

// LumaCinema v0.7 — Dual-Mode Collector Ticket Vault
//   Mode A ("archive"): RhineLab OS 3D Isometric Archive Array (light ivory #F1F0E7 / dark obsidian #0C0E12)
//                       Multi-rack diagonal depth slabs, spring-elevated active ticket slab, Swiss leader callout,
//                       precision tick ruler, wheel/keyboard navigation, & instant soundtrack playback.
//   Mode B ("mosaic"):  Editorial Bento Mosaic Wall (tight full-bleed asymmetric 1x1 / 1x2 / 2x1 tiles +
//                       glowing 2x2 Active Featured Tile with frosted veil, kinetic floating quotes/lyrics,
//                       real-time beat-reactive acoustic bars, play/random audio, & expand button).
//   Integrated Storyboard & Film Audio live inside each ticket's Collector Showcase Modal!
Item {
    id: walletView
    focus: true

    signal openNewTicketModal()
    signal openTicketFromScrapbook(string path, string title, double timestampSec, string quote)
    signal confirmDeleteTicket(int id, string title)
    signal playMedia(string path, double resumeSec, bool directHdr, string title, int sourceId)

    // "archive" (RhineLab 3D Isometric Array) | "mosaic" (Editorial Bento Mosaic Wall)
    property string viewMode: (hub.settings && hub.settings.ticketWalletMode === "mosaic") ? "mosaic" : "archive"
    property int columnGroupIdx: 0 // 0=全部典藏, 1=五星神作, 2=含分镜本, 3=金属工艺
    property int focusedIndex: 0
    property bool annualPosterOpen: false
    property real mosaicPulsePhase: 0.0

    // Signal to Main.qml ProgressiveTopBar whether top bar floats over a LIGHT ivory canvas!
    readonly property bool isLightCanvas: viewMode === "archive" && !Theme.darkMode
    readonly property bool showcaseOpen: showcaseModal.open || annualPosterOpen

    function closeShowcase() {
        showcaseModal.dismiss()
        annualPosterOpen = false
    }

    function setWalletMode(m) {
        if (m === "archive" || m === "mosaic") {
            viewMode = m
            hub.setSetting("ticketWalletMode", m)
        }
    }

    function openActiveTicketShowcase(tabName) {
        if (activeTicket) {
            showcaseModal.present(activeTicket, activeSerialNumber, tabName || "inspect")
        }
    }

    // RhineLab OS calibrated design tokens (Light Ivory vs Dark Obsidian)
    readonly property color rlCanvas:     Theme.darkMode ? "#0c0e12" : "#f1f0e7"
    readonly property color rlPanel:      Theme.darkMode ? "#161a22" : "#f8f7ee"
    readonly property color rlPanelEdge:  Theme.darkMode ? "#262d3a" : "#dfdccf"
    readonly property color rlInk1:       Theme.darkMode ? "#f1f0e7" : "#222a25"
    readonly property color rlInk2:       Theme.darkMode ? "#9ba49e" : "#626b60"
    readonly property color rlInk3:       Theme.darkMode ? "#656e6a" : "#8c9187"
    readonly property color rlAccent:     Theme.darkMode ? "#e6c27a" : "#d5a348"
    readonly property color rlAccentText: Theme.darkMode ? "#f3d285" : "#805600"
    readonly property color rlRule:       Theme.darkMode ? "#40e6c27a" : "#88222a25"

    readonly property var columnGroups: [
        { id: "all",      label: "全部典藏", code: "ALL ARCHIVES" },
        { id: "five",     label: "五星神作", code: "FIVE-STAR" },
        { id: "board",    label: "含分镜本", code: "WITH STORYBOARD" },
        { id: "metallic", label: "金属工艺", code: "FOIL / HOLO / AG" }
    ]

    function storyboardCountForPath(mp) {
        if (!mp || mp.length === 0) return 0
        var list = hub.scrapbookFrames || []
        var c = 0
        for (var i = 0; i < list.length; ++i) {
            if (list[i] && String(list[i].mediaPath || "") === mp) c++
        }
        return c
    }

    function materialDisplayName(m) {
        if (m === "swiss") return "棉纸压纹"
        if (m === "film") return "35mm 胶片"
        if (m === "hanken") return "映画半券"
        if (m === "holo") return "全息镭射"
        if (m === "velvet" || m === "obsidian") return "暗银丝绒"
        return "IMAX 箔金"
    }

    function materialAccentColor(m) {
        if (m === "swiss") return "#be123c"
        if (m === "film") return "#f59e0b"
        if (m === "hanken") return "#b91c1c"
        if (m === "holo") return "#38bdf8"
        if (m === "velvet" || m === "obsidian") return "#cbd5e1"
        return "#d5a348"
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
    readonly property int activeTicketId: activeTicket ? Number(activeTicket.id || 0) : 0
    readonly property int activeSerialNumber: filteredTickets.length > 0
                                              ? Math.max(1, filteredTickets.length - Math.max(0, Math.min(focusedIndex, filteredTickets.length - 1)))
                                              : 0
    readonly property bool activeAudioPlaying: activeTicket !== null
                                               && ticketAudio.hasClip
                                               && ticketAudio.sourceTicketId === activeTicketId
                                               && ticketAudio.playing
    readonly property bool activeAudioLoaded: activeTicket !== null
                                              && ticketAudio.hasClip
                                              && ticketAudio.sourceTicketId === activeTicketId

    // Kinetic quote lines for Bento 2x2 Active Featured Tile (real subtitle cues / scrapbook quotes / collector note!)
    readonly property var activeQuoteLines: {
        var lines = []
        var cues = hub.activeDialogueCues || []
        for (var i = 0; i < cues.length && lines.length < 18; ++i) {
            var txt = String(cues[i].text || "").trim()
            if (txt.length >= 2) lines.push(txt)
        }
        if (lines.length < 3 && activeTicket) {
            var mp = String(activeTicket.path || "")
            var sb = hub.scrapbookFrames || []
            for (var j = 0; j < sb.length; ++j) {
                if (sb[j] && String(sb[j].mediaPath || "") === mp) {
                    var st = String(sb[j].subtitleText || "").trim()
                    if (st.length >= 2) lines.push(st)
                }
            }
        }
        if (lines.length === 0 && activeTicket) {
            if (activeTicket.note && String(activeTicket.note).trim().length > 0) {
                lines.push("「" + String(activeTicket.note).trim() + "」")
            }
            lines.push(String(activeTicket.title || "LumaCinema Archive"))
            lines.push((activeTicket.specs && String(activeTicket.specs).length > 0)
                       ? String(activeTicket.specs)
                       : (materialDisplayName(activeTicket.materialTheme) + " · 典藏档案"))
        }
        return lines
    }

    readonly property int activeQuoteCursor: {
        var n = activeQuoteLines.length
        if (n <= 1) return 0
        if (activeAudioPlaying && ticketAudio.durationSec > 0) {
            return Math.floor((ticketAudio.positionSec / 3.5)) % n
        }
        return 0
    }

    readonly property real avgRating: {
        if (!hub.tickets || hub.tickets.length === 0) return 0.0
        var sum = 0
        for (var i = 0; i < hub.tickets.length; ++i) sum += (hub.tickets[i].rating || 5)
        return sum / hub.tickets.length
    }

    function stepSelection(delta) {
        if (filteredTickets.length === 0) return
        focusedIndex = Math.max(0, Math.min(filteredTickets.length - 1, focusedIndex + delta))
    }

    function stepColumnGroup(delta) {
        var n = columnGroups.length
        columnGroupIdx = (columnGroupIdx + delta + n) % n
        focusedIndex = 0
    }

    function playActiveTicketAudio(randomMode) {
        if (!activeTicket || !activeTicket.path) return
        if (!randomMode && activeAudioLoaded) {
            ticketAudio.togglePlay()
            return
        }
        ticketAudio.setLoading(true)
        var ts = randomMode ? -1.0 : ((activeTicket.stillTimestampSec !== undefined && activeTicket.stillTimestampSec >= 0) ? Number(activeTicket.stillTimestampSec) : -1.0)
        hub.extractTicketAudioClip(activeTicketId, String(activeTicket.path), String(activeTicket.title || ""), ts, !!randomMode, 20.0)
    }

    onActiveTicketChanged: {
        if (activeTicket && activeTicket.path) {
            hub.fetchDialogueCues(String(activeTicket.path), 40)
        }
    }

    Component.onCompleted: {
        hub.refreshTickets()
        hub.refreshScrapbook()
        if (activeTicket && activeTicket.path) {
            hub.fetchDialogueCues(String(activeTicket.path), 40)
        }
    }

    Connections {
        target: hub
        function onTicketsChanged() {
            if (walletView.focusedIndex >= walletView.filteredTickets.length) {
                walletView.focusedIndex = Math.max(0, walletView.filteredTickets.length - 1)
            }
            if (walletView.viewMode === "archive") rhineRackCanvas.requestPaint()
        }
        function onTicketAudioClipReady(ok, tid, title, audioPath, timestampSec, clipDurationSec, waveform, errorMsg) {
            // Only handle here when Showcase Modal is closed (Showcase handles its own when open)
            if (showcaseModal.open) return
            ticketAudio.setLoading(false)
            if (ok && audioPath && audioPath.length > 0) {
                ticketAudio.playClip(tid, title, audioPath, timestampSec, waveform || [])
            }
        }
    }

    // RhineLab Keyboard Controls (↑/↓ select slab, ←/→ switch column group, Enter access file, Space toggle audio)
    Keys.onUpPressed: function(ev) { if (!showcaseOpen) { stepSelection(-1); ev.accepted = true } }
    Keys.onDownPressed: function(ev) { if (!showcaseOpen) { stepSelection(1); ev.accepted = true } }
    Keys.onLeftPressed: function(ev) { if (!showcaseOpen && viewMode === "archive") { stepColumnGroup(-1); ev.accepted = true } }
    Keys.onRightPressed: function(ev) { if (!showcaseOpen && viewMode === "archive") { stepColumnGroup(1); ev.accepted = true } }
    Keys.onReturnPressed: function(ev) { if (!showcaseOpen && activeTicket) { openActiveTicketShowcase("inspect"); ev.accepted = true } }
    Keys.onEnterPressed: function(ev) { if (!showcaseOpen && activeTicket) { openActiveTicketShowcase("inspect"); ev.accepted = true } }

    // =========================================================================
    // MODE A: RHINELAB OS 3D ISOMETRIC ARCHIVE ARRAY (matches Reference Image #2!)
    // =========================================================================
    Item {
        id: rhineArchiveStage
        anchors.fill: parent
        visible: walletView.viewMode === "archive"
        clip: true

        // Warm Ivory (#F1F0E7) / Obsidian (#0C0E12) Architectural Gallery Surface
        Rectangle {
            anchors.fill: parent
            color: walletView.rlCanvas
            Behavior on color { ColorAnimation { duration: 240 } }
        }

        // Soft upper studio radial sheen matching Rhine Lab OS gallery lighting
        Rectangle {
            anchors.fill: parent
            gradient: Gradient {
                GradientStop { position: 0.0; color: Theme.darkMode ? "#16e6c27a" : "#66ffffff" }
                GradientStop { position: 0.55; color: "#00000000" }
                GradientStop { position: 1.0; color: Theme.darkMode ? "#38050608" : "#18222a25" }
            }
        }

        // Mouse wheel anywhere on stage smoothly steps forward/backward through the 3D archive slabs!
        MouseArea {
            anchors.fill: parent
            onWheel: function(w) {
                if (w.angleDelta.y > 0) walletView.stepSelection(-1)
                else if (w.angleDelta.y < 0) walletView.stepSelection(1)
            }
        }

        // BACKGROUND MULTI-COLUMN 3D ISOMETRIC ARCHITECTURAL SLAB ARRAY (Canvas: 0% idle CPU, crisp retina depth!)
        Canvas {
            id: rhineRackCanvas
            anchors.fill: parent
            onWidthChanged: requestPaint()
            onHeightChanged: requestPaint()
            Connections {
                target: Theme
                function onDarkModeChanged() { rhineRackCanvas.requestPaint() }
            }
            onPaint: {
                var ctx = getContext("2d")
                ctx.clearRect(0, 0, width, height)
                var dark = Theme.darkMode

                // Helper: draw one isometric physical archive slab at (x, y) receding along (-26° angle)
                function drawIsoSlab(cx, cy, slabLen, slabThick, slabHeight, alpha, accentHex) {
                    var dx = slabLen * 0.88
                    var dy = -slabLen * 0.44
                    var tx = slabThick * 0.88
                    var ty = slabThick * 0.44

                    ctx.save()
                    ctx.globalAlpha = alpha

                    // Soft ground contact shadow
                    ctx.fillStyle = dark ? "rgba(0,0,0,0.42)" : "rgba(34,42,37,0.085)"
                    ctx.beginPath()
                    ctx.moveTo(cx - 8, cy + slabHeight + 6)
                    ctx.lineTo(cx + dx + 6, cy + dy + slabHeight + 8)
                    ctx.lineTo(cx + dx + tx + 10, cy + dy + ty + slabHeight + 10)
                    ctx.lineTo(cx + tx, cy + ty + slabHeight + 10)
                    ctx.closePath()
                    ctx.fill()

                    // Front long face (facing viewer-left)
                    ctx.fillStyle = dark ? "#141821" : "#f4f2e8"
                    ctx.beginPath()
                    ctx.moveTo(cx, cy)
                    ctx.lineTo(cx + dx, cy + dy)
                    ctx.lineTo(cx + dx, cy + dy + slabHeight)
                    ctx.lineTo(cx, cy + slabHeight)
                    ctx.closePath()
                    ctx.fill()

                    // Right thickness bevel face (extruded edge)
                    ctx.fillStyle = dark ? "#0e1118" : "#e3dfd0"
                    ctx.beginPath()
                    ctx.moveTo(cx + dx, cy + dy)
                    ctx.lineTo(cx + dx + tx, cy + dy + ty)
                    ctx.lineTo(cx + dx + tx, cy + dy + ty + slabHeight)
                    ctx.lineTo(cx + dx, cy + dy + slabHeight)
                    ctx.closePath()
                    ctx.fill()

                    // Left spine cap (facing viewer-front)
                    ctx.fillStyle = dark ? "#1a202c" : "#edeae0"
                    ctx.beginPath()
                    ctx.moveTo(cx, cy)
                    ctx.lineTo(cx + tx, cy + ty)
                    ctx.lineTo(cx + tx, cy + ty + slabHeight)
                    ctx.lineTo(cx, cy + slabHeight)
                    ctx.closePath()
                    ctx.fill()

                    // Top luminous bevel face
                    ctx.fillStyle = dark ? "#222938" : "#fcfbf5"
                    ctx.beginPath()
                    ctx.moveTo(cx, cy)
                    ctx.lineTo(cx + dx, cy + dy)
                    ctx.lineTo(cx + dx + tx, cy + dy + ty)
                    ctx.lineTo(cx + tx, cy + ty)
                    ctx.closePath()
                    ctx.fill()

                    // Crisp 1px architectural hairline edge
                    ctx.strokeStyle = dark ? "rgba(255,255,255,0.08)" : "rgba(34,42,37,0.10)"
                    ctx.lineWidth = 0.8
                    ctx.stroke()

                    // Signature RhineLab circular index grommet pin on top corner
                    ctx.fillStyle = accentHex ? accentHex : (dark ? "rgba(230,194,122,0.45)" : "rgba(98,107,96,0.45)")
                    ctx.beginPath()
                    ctx.arc(cx + dx * 0.90 + tx * 0.45, cy + dy * 0.90 + ty * 0.45, 2.2, 0, Math.PI * 2)
                    ctx.fill()

                    ctx.restore()
                }

                // Draw 4 architectural isometric columns filling the background canvas (back-to-front painter's order)
                var w = width
                var h = height
                var colDefs = [
                    { baseX: -w * 0.08, baseY: h * 0.36, count: 11, alpha: 0.46 },  // Far back-left rack
                    { baseX:  w * 0.56, baseY: h * 0.24, count: 12, alpha: 0.52 },  // Far back-right rack
                    { baseX: -w * 0.14, baseY: h * 0.72, count: 9,  alpha: 0.72 },  // Front-left foreground rack
                    { baseX:  w * 0.46, baseY: h * 0.66, count: 10, alpha: 0.66 }   // Front-right foreground rack
                ]
                var slabLen = Math.min(270, w * 0.22)
                var slabThick = 22
                var slabH = 92
                var stepX = 30
                var stepY = 17

                for (var c = 0; c < colDefs.length; ++c) {
                    var cd = colDefs[c]
                    for (var i = 0; i < cd.count; ++i) {
                        var sx = cd.baseX + i * stepX
                        var sy = cd.baseY + i * stepY
                        drawIsoSlab(sx, sy, slabLen, slabThick, slabH, cd.alpha, null)
                    }
                }
            }
        }

        // ACTIVE INTERACTIVE HERO COLUMN OF REAL CINEMA TICKET SLABS!
        Item {
            id: heroSlabColumn
            anchors.fill: parent
            z: 8

            readonly property int total: walletView.filteredTickets.length
            readonly property real anchorX: Math.max(88, rhineArchiveStage.width * 0.14)
            readonly property real anchorY: rhineArchiveStage.height * 0.43

            Repeater {
                model: walletView.filteredTickets
                Item {
                    id: ticketSlab
                    required property int index
                    required property var modelData

                    readonly property int rel: index - walletView.focusedIndex
                    readonly property int absRel: Math.abs(rel)
                    readonly property bool isSel: rel === 0
                    readonly property color matColor: walletView.materialAccentColor(modelData.materialTheme)
                    readonly property string serialTag: "L-" + ("000" + Math.max(1, walletView.filteredTickets.length - index)).slice(-3)

                    visible: absRel <= 5
                    width: Math.min(280, Math.max(210, rhineArchiveStage.width * 0.22))
                    height: 154
                    z: isSel ? 40 : (24 - absRel)

                    // Diagonal isometric slot arrangement on the left half + signature RhineLab vertical elevation!
                    x: heroSlabColumn.anchorX + rel * 18 - (isSel ? 8 : 0)
                    y: heroSlabColumn.anchorY + rel * 26 - (isSel ? 56 : 0)
                    opacity: isSel ? 1.0 : Math.max(0.35, 0.92 - absRel * 0.15)
                    scale: isSel ? 1.04 : Math.max(0.86, 1.0 - absRel * 0.035)

                    Behavior on x { enabled: !Theme.reducedMotion; NumberAnimation { duration: 360; easing.type: Easing.OutExpo } }
                    Behavior on y { enabled: !Theme.reducedMotion; SpringAnimation { spring: 4.2; damping: 0.34; epsilon: 0.4 } }
                    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 240 } }
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: 300; easing.type: Easing.OutExpo } }

                    // Subtle isometric tilt matching the architectural background racks
                    transform: [
                        Rotation {
                            origin.x: ticketSlab.width * 0.5; origin.y: ticketSlab.height * 0.5
                            axis { x: 0; y: 1; z: 0 }
                            angle: ticketSlab.isSel ? -14 : -24
                            Behavior on angle { enabled: !Theme.reducedMotion; NumberAnimation { duration: 340; easing.type: Easing.OutExpo } }
                        },
                        Rotation {
                            origin.x: ticketSlab.width * 0.5; origin.y: ticketSlab.height * 0.5
                            axis { x: 0; y: 0; z: 1 }
                            angle: ticketSlab.isSel ? -4 : -9
                            Behavior on angle { enabled: !Theme.reducedMotion; NumberAnimation { duration: 340; easing.type: Easing.OutExpo } }
                        }
                    ]

                    // Extruded physical slab shadow
                    Rectangle {
                        x: 10; y: 14
                        width: parent.width; height: parent.height; radius: 8
                        color: Theme.darkMode ? "#66000000" : "#22222a25"
                    }

                    // Extruded 3D thickness spine along bottom-right edge
                    Rectangle {
                        x: 6; y: 6
                        width: parent.width; height: parent.height; radius: 8
                        color: Theme.darkMode ? "#0e1219" : "#dfdace"
                        border.width: 1; border.color: walletView.rlPanelEdge
                    }

                    // Main Physical Archival Slab Face
                    Rectangle {
                        anchors.fill: parent
                        radius: 8
                        color: walletView.rlPanel
                        border.width: ticketSlab.isSel ? 1.8 : 1
                        border.color: ticketSlab.isSel ? ticketSlab.matColor : walletView.rlPanelEdge
                        clip: true

                        // Real film still displayed crisply inside the elevated slab!
                        Image {
                            anchors.fill: parent
                            source: (ticketSlab.modelData.stillPath && ticketSlab.modelData.stillPath.length > 0)
                                    ? ("file://" + ticketSlab.modelData.stillPath) : ""
                            fillMode: Image.PreserveAspectCrop
                            asynchronous: true; sourceSize.width: 560
                            opacity: ticketSlab.isSel ? 0.90 : 0.42
                            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 280 } }
                        }

                        // Archival paper / obsidian frost overlay for non-selected depth readability
                        Rectangle {
                            anchors.fill: parent
                            gradient: Gradient {
                                GradientStop { position: 0.0; color: ticketSlab.isSel ? "#660a0c10" : (Theme.darkMode ? "#bb12161f" : "#ccf4f2e8") }
                                GradientStop { position: 0.55; color: ticketSlab.isSel ? "#220a0c10" : (Theme.darkMode ? "#9912161f" : "#aaf4f2e8") }
                                GradientStop { position: 1.0; color: ticketSlab.isSel ? "#dd0a0c10" : (Theme.darkMode ? "#d812161f" : "#ddf4f2e8") }
                            }
                        }

                        // Top luminous material spine bar (color-coded to each ticket's physical stock!)
                        Rectangle {
                            anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
                            height: ticketSlab.isSel ? 4 : 3
                            color: ticketSlab.matColor
                        }

                        // Top corner RhineLab archival ID + grommet dot
                        Row {
                            anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
                            anchors.topMargin: 10; anchors.leftMargin: 12; anchors.rightMargin: 12
                            spacing: 6
                            Text {
                                text: "LUMA ARCHIVE // " + ticketSlab.serialTag
                                color: ticketSlab.isSel ? "#f5f4f0" : walletView.rlInk2
                                font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold; font.letterSpacing: 0.8
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            Item { width: Math.max(1, parent.width - 135); height: 1 }
                            Rectangle {
                                width: 6; height: 6; radius: 3
                                color: ticketSlab.matColor
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }

                        // Bottom title & 96-slice mini barcode edge
                        Column {
                            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                            anchors.margins: 12; spacing: 5
                            Text {
                                width: parent.width
                                text: ticketSlab.modelData.title || "Cinema Ticket"
                                color: ticketSlab.isSel ? "#ffffff" : walletView.rlInk1
                                font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.Bold
                                elide: Text.ElideRight
                            }
                            Row {
                                width: parent.width; height: 4; spacing: 0
                                Repeater {
                                    model: (ticketSlab.modelData.barcode && ticketSlab.modelData.barcode.length > 0)
                                           ? ticketSlab.modelData.barcode.slice(0, 12) : []
                                    Rectangle {
                                        required property string modelData
                                        width: parent.width / 12; height: 4; color: modelData
                                    }
                                }
                            }
                        }

                        MouseArea {
                            anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                if (ticketSlab.isSel) {
                                    walletView.openActiveTicketShowcase("inspect")
                                } else {
                                    walletView.focusedIndex = ticketSlab.index
                                }
                            }
                        }
                    }
                }
            }
        }

        // SWISS ARCHIVAL CALLOUT RIGHT OF THE ACTIVE ELEVATED SLAB (ZERO overlap with left slab column!)
        Item {
            id: swissCallout
            visible: walletView.activeTicket !== null
            z: 20
            x: Math.max(468, rhineArchiveStage.width * 0.48)
            y: rhineArchiveStage.height * 0.34
            width: Math.max(320, rhineArchiveStage.width - x - 30)
            height: 244

            // Subtle architectural atmospheric mist behind callout text for effortless readability
            Rectangle {
                anchors.fill: parent
                anchors.margins: -18
                radius: 12
                gradient: Gradient {
                    orientation: Gradient.Horizontal
                    GradientStop { position: 0.0; color: Theme.darkMode ? "#cc0c0e12" : "#ccf1f0e7" }
                    GradientStop { position: 0.72; color: Theme.darkMode ? "#aa0c0e12" : "#aaf1f0e7" }
                    GradientStop { position: 1.0; color: "#00000000" }
                }
            }

            Column {
                width: parent.width
                spacing: 8

                Text {
                    text: "INTERNAL DATABASE    /    影院典藏档案"
                    color: walletView.rlInk3
                    font.family: Theme.fontMono; font.pixelSize: 10; font.letterSpacing: 1.0
                }

                Text {
                    text: "FILE NUMBER: L-" + ("000" + walletView.activeSerialNumber).slice(-3)
                    color: walletView.rlInk1
                    font.family: Theme.fontSans; font.pixelSize: 22; font.weight: Font.Black; font.letterSpacing: 0.4
                }

                // Signature RhineLab square anchor + razor-thin horizontal leader rule + REFERENCE AREA!
                Item {
                    width: parent.width
                    height: 16
                    Rectangle {
                        anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                        width: 4; height: 4; color: walletView.rlInk1
                    }
                    Rectangle {
                        anchors.left: parent.left; anchors.leftMargin: 12
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        height: 1
                        color: walletView.rlRule
                    }
                }

                // Title + Material + Reference Tag Row
                Item {
                    width: parent.width; height: 22
                    Text {
                        anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                        width: Math.max(120, parent.width - 120)
                        text: walletView.activeTicket ? (walletView.activeTicket.title || "Cinema Ticket") : ""
                        color: walletView.rlInk1
                        font.family: Theme.fontSans; font.pixelSize: 15; font.weight: Font.DemiBold
                        elide: Text.ElideRight
                    }
                    Text {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                        text: "REFERENCE AREA"
                        color: walletView.rlInk3
                        font.family: Theme.fontMono; font.pixelSize: 9; font.letterSpacing: 1.1
                    }
                }

                // Specs + Material + Storyboard Badge Line
                Row {
                    spacing: 10
                    Text {
                        text: walletView.activeTicket ? walletView.materialDisplayName(walletView.activeTicket.materialTheme) : ""
                        color: walletView.rlAccentText
                        font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold
                    }
                    Text {
                        text: walletView.activeTicket
                              ? ("★".repeat(Math.max(1, Math.min(5, walletView.activeTicket.rating || 5)))
                                 + "  ·  分镜 " + walletView.storyboardCountForPath(String(walletView.activeTicket.path || "")) + " 帧")
                              : ""
                        color: walletView.rlInk2
                        font.family: Theme.fontMono; font.pixelSize: 10
                    }
                }

                Item { width: 1; height: 6 }

                // Primary RhineLab "ACCESS FILE ->" + Direct Audio Preview Links!
                Row {
                    spacing: 14

                    // Signature "ACCESS FILE ->" minimalist trigger
                    Rectangle {
                        height: 32; width: accessRow.implicitWidth + 24; radius: 6
                        color: accessMa.containsMouse ? walletView.rlInk1 : "transparent"
                        border.width: 1; border.color: walletView.rlInk1
                        Behavior on color { ColorAnimation { duration: 140 } }
                        Row {
                            id: accessRow; anchors.centerIn: parent; spacing: 10
                            Text {
                                text: "ACCESS FILE"
                                color: accessMa.containsMouse ? walletView.rlCanvas : walletView.rlInk1
                                font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.Bold; font.letterSpacing: 1.2
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            VectorIcon {
                                name: "arrow-right"; size: 13
                                color: accessMa.containsMouse ? walletView.rlCanvas : walletView.rlInk1
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }
                        MouseArea {
                            id: accessMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: walletView.openActiveTicketShowcase("inspect")
                        }
                    }

                    // Instant Film Soundtrack Play/Pause button
                    Rectangle {
                        visible: !!(walletView.activeTicket && walletView.activeTicket.path)
                        height: 32; width: audQuickRow.implicitWidth + 20; radius: 6
                        color: walletView.activeAudioPlaying ? walletView.rlAccent : (audQuickMa.containsMouse ? (Theme.darkMode ? "#24ffffff" : "#18222a25") : "transparent")
                        border.width: 1; border.color: walletView.activeAudioPlaying ? walletView.rlAccent : walletView.rlInk3
                        Row {
                            id: audQuickRow; anchors.centerIn: parent; spacing: 6
                            VectorIcon {
                                name: walletView.activeAudioPlaying ? "pause" : "music"
                                size: 12
                                color: walletView.activeAudioPlaying ? "#111318" : walletView.rlInk1
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            Text {
                                text: hub.extractingTicketAudio ? "采音中…" : (walletView.activeAudioPlaying ? "暂停原声" : "原声试听")
                                color: walletView.activeAudioPlaying ? "#111318" : walletView.rlInk1
                                font.pixelSize: 11; font.weight: Font.Medium
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }
                        MouseArea {
                            id: audQuickMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: walletView.playActiveTicketAudio(false)
                        }
                    }

                    // Instant Random Sound Dice button
                    Rectangle {
                        visible: !!(walletView.activeTicket && walletView.activeTicket.path)
                        height: 32; width: randQuickRow.implicitWidth + 18; radius: 6
                        color: randQuickMa.containsMouse ? (Theme.darkMode ? "#24ffffff" : "#18222a25") : "transparent"
                        border.width: 1; border.color: walletView.rlInk3
                        Row {
                            id: randQuickRow; anchors.centerIn: parent; spacing: 6
                            VectorIcon { name: "shuffle"; size: 12; color: walletView.rlInk1; anchors.verticalCenter: parent.verticalCenter }
                            Text { text: "随机声音"; color: walletView.rlInk1; font.pixelSize: 11; anchors.verticalCenter: parent.verticalCenter }
                        }
                        MouseArea {
                            id: randQuickMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: walletView.playActiveTicketAudio(true)
                        }
                    }
                }
            }
        }

        // Empty State when no tickets exist in current group
        Rectangle {
            visible: walletView.filteredTickets.length === 0
            z: 22
            anchors.centerIn: parent
            width: Math.min(480, parent.width - 64)
            height: 158; radius: 10
            color: walletView.rlPanel
            border.width: 1; border.color: walletView.rlPanelEdge

            Column {
                anchors.centerIn: parent; width: parent.width - 48; spacing: 10
                Text {
                    width: parent.width; horizontalAlignment: Text.AlignHCenter
                    text: hub.tickets.length === 0 ? "影院典藏档案库为空" : "当前筛选分组暂无匹配票根"
                    color: walletView.rlInk1; font.pixelSize: 15; font.weight: Font.Bold
                }
                Text {
                    width: parent.width; horizontalAlignment: Text.AlignHCenter; wrapMode: Text.Wrap
                    text: "看完任意影片后票根将自动螺旋登场并开启 10 帧抽卡与材质热烫仪式，也可随时点击右上角「锻造票根」手动制作。"
                    color: walletView.rlInk2; font.pixelSize: 12; lineHeight: 1.45
                }
                Row {
                    anchors.horizontalCenter: parent.horizontalCenter; spacing: 8
                    IconButton {
                        iconName: "sparkles"; label: "立即锻造新票根"; accentFilled: true; compact: true
                        onClicked: walletView.openNewTicketModal()
                    }
                }
            }
        }

        // TOP-LEFT RHINELAB ARCHITECTURAL BRANDING BLOCK (below 52px ProgressiveTopBar)
        Column {
            z: 25
            anchors.top: parent.top; anchors.left: parent.left
            anchors.topMargin: 66; anchors.leftMargin: 30
            spacing: 2

            Text {
                text: "LUMA ARCHIVE"
                color: walletView.rlInk1
                font.family: Theme.fontSans; font.pixelSize: 22; font.weight: Font.Black; font.letterSpacing: 1.5
            }
            Text {
                text: "SYNTHESIZE CINEMA MEMORY"
                color: walletView.rlInk2
                font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.DemiBold; font.letterSpacing: 1.2
            }
            Row {
                spacing: 6
                Text {
                    text: "ARCHIVE"
                    color: walletView.rlInk1
                    font.family: Theme.fontSans; font.pixelSize: 17; font.weight: Font.Light; font.letterSpacing: 1.6
                }
                Text {
                    text: "OS"
                    color: walletView.rlInk1
                    font.family: Theme.fontSans; font.pixelSize: 17; font.weight: Font.Black; font.letterSpacing: 1.0
                }
            }
        }

        // BOTTOM RHINELAB PRECISION HUD (Select Index + Tick Ruler + Column Switcher + Powered By + Live Audio Pulse!)
        Item {
            id: rhineBottomHud
            z: 25
            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
            anchors.leftMargin: 30; anchors.rightMargin: 30; anchors.bottomMargin: 18
            height: 76

            // Left: ARCHIVE / SELECT 01 / 08 + SESSION AUTHORIZED
            Column {
                anchors.left: parent.left; anchors.bottom: parent.bottom; spacing: 3
                Text {
                    text: "ARCHIVE / SELECT"
                    color: walletView.rlInk3
                    font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold; font.letterSpacing: 1.2
                }
                Row {
                    spacing: 6
                    Text {
                        text: walletView.filteredTickets.length > 0
                              ? ("0" + (walletView.focusedIndex + 1)).slice(-2)
                              : "00"
                        color: walletView.rlInk1
                        font.family: Theme.fontSans; font.pixelSize: 32; font.weight: Font.Light
                    }
                    Text {
                        text: "/  " + ("0" + walletView.filteredTickets.length).slice(-2)
                        color: walletView.rlInk3
                        font.family: Theme.fontMono; font.pixelSize: 13
                        anchors.baseline: parent.children[0].baseline
                    }
                }
                Row {
                    spacing: 6
                    Rectangle { width: 4; height: 4; color: walletView.rlAccent; anchors.verticalCenter: parent.verticalCenter }
                    Text {
                        text: "SESSION AUTHORIZED  ·  AVG ★ " + walletView.avgRating.toFixed(1)
                        color: walletView.rlInk3; font.family: Theme.fontMono; font.pixelSize: 8; font.letterSpacing: 0.9
                    }
                }
            }

            // Center-Left: Precision Interactive Tick Ruler (↑ | | | | | ↓)
            Column {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.horizontalCenterOffset: -72
                anchors.bottom: parent.bottom; anchors.bottomMargin: 4
                spacing: 8

                Row {
                    anchors.horizontalCenter: parent.horizontalCenter
                    spacing: 12

                    Text {
                        text: "↑"
                        color: walletView.focusedIndex > 0 ? walletView.rlInk1 : walletView.rlInk3
                        font.pixelSize: 16; font.weight: Font.Medium
                        anchors.verticalCenter: parent.verticalCenter
                        MouseArea { anchors.fill: parent; anchors.margins: -6; cursorShape: Qt.PointingHandCursor; onClicked: walletView.stepSelection(-1) }
                    }

                    Row {
                        spacing: 7
                        anchors.verticalCenter: parent.verticalCenter
                        Repeater {
                            model: Math.max(1, Math.min(12, walletView.filteredTickets.length))
                            Item {
                                required property int index
                                readonly property bool activeTick: index === (walletView.focusedIndex % Math.max(1, Math.min(12, walletView.filteredTickets.length)))
                                width: 6; height: 22
                                Rectangle {
                                    anchors.centerIn: parent
                                    width: activeTick ? 2 : 1
                                    height: activeTick ? 20 : 8
                                    color: activeTick ? walletView.rlAccent : walletView.rlInk3
                                    Behavior on height { enabled: !Theme.reducedMotion; NumberAnimation { duration: 150; easing.type: Easing.OutQuint } }
                                }
                                MouseArea {
                                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                    onClicked: if (index < walletView.filteredTickets.length) walletView.focusedIndex = index
                                }
                            }
                        }
                    }

                    Text {
                        text: "↓"
                        color: walletView.focusedIndex < walletView.filteredTickets.length - 1 ? walletView.rlInk1 : walletView.rlInk3
                        font.pixelSize: 16; font.weight: Font.Medium
                        anchors.verticalCenter: parent.verticalCenter
                        MouseArea { anchors.fill: parent; anchors.margins: -6; cursorShape: Qt.PointingHandCursor; onClicked: walletView.stepSelection(1) }
                    }
                }

                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: "← → 切换分组   /   ↑ ↓ 前后检视   /   ENTER 读取"
                    color: walletView.rlInk3; font.family: Theme.fontMono; font.pixelSize: 9
                }
            }

            // Center-Right: Column Filter Switcher (<- COLUMN 01 / 04 · 全部典藏 ->)
            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.horizontalCenterOffset: 166
                anchors.bottom: parent.bottom; anchors.bottomMargin: 14
                spacing: 14
                visible: rhineArchiveStage.width >= 1020

                Text {
                    text: "←"; color: walletView.rlInk1; font.pixelSize: 14
                    anchors.verticalCenter: parent.verticalCenter
                    MouseArea { anchors.fill: parent; anchors.margins: -6; cursorShape: Qt.PointingHandCursor; onClicked: walletView.stepColumnGroup(-1) }
                }
                Column {
                    spacing: 2
                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        text: "COLUMN 0" + (walletView.columnGroupIdx + 1) + " / 0" + walletView.columnGroups.length
                        color: walletView.rlInk3; font.family: Theme.fontMono; font.pixelSize: 8; font.letterSpacing: 1.0
                    }
                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        text: walletView.columnGroups[walletView.columnGroupIdx].label
                        color: walletView.rlInk1; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.DemiBold
                    }
                }
                Text {
                    text: "→"; color: walletView.rlInk1; font.pixelSize: 14
                    anchors.verticalCenter: parent.verticalCenter
                    MouseArea { anchors.fill: parent; anchors.margins: -6; cursorShape: Qt.PointingHandCursor; onClicked: walletView.stepColumnGroup(1) }
                }
            }

            // Far Right: POWERED BY LUMACINEMA + Live Acoustic Pulse Indicator
            Column {
                anchors.right: parent.right; anchors.bottom: parent.bottom; spacing: 5

                // Live mini acoustic spectrum when soundtrack clip is playing!
                Row {
                    visible: ticketAudio.playing
                    anchors.right: parent.right
                    spacing: 3
                    Text {
                        text: "ECHO · " + Theme.formatTime(ticketAudio.positionSec)
                        color: walletView.rlAccentText; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Repeater {
                        model: 8
                        Rectangle {
                            required property int index
                            readonly property real bv: (ticketAudio.spectrumBands && ticketAudio.spectrumBands.length > index * 2)
                                                       ? Number(ticketAudio.spectrumBands[index * 2]) : 0.2
                            width: 2; radius: 1
                            height: Math.max(4, Math.round(bv * 18))
                            color: walletView.rlAccent
                            anchors.bottom: parent.bottom
                        }
                    }
                }

                Row {
                    anchors.right: parent.right; spacing: 6
                    Text {
                        text: "POWERED BY"
                        color: walletView.rlInk3; font.family: Theme.fontSans; font.pixelSize: 11; font.weight: Font.Normal
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Text {
                        text: "LUMACINEMA"
                        color: walletView.rlInk1; font.family: Theme.fontSans; font.pixelSize: 11; font.weight: Font.Black; font.letterSpacing: 0.8
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Rectangle { width: 12; height: 2.5; color: walletView.rlInk1; anchors.verticalCenter: parent.verticalCenter }
                }
            }
        }
    }

    // =========================================================================
    // MODE B: EDITORIAL BENTO MOSAIC WALL (matches Reference Image #1!)
    // Edge-to-edge tight asymmetric mosaic tiles + glowing 2x2 Active Featured Tile
    // =========================================================================
    Item {
        id: bentoMosaicStage
        anchors.fill: parent
        visible: walletView.viewMode === "mosaic"
        clip: true

        Rectangle { anchors.fill: parent; color: "#07080b" }

        // Build full-bleed companion tile stream (other tickets + storyboard frames + library stills)
        // so the mosaic wall ALWAYS fills every cell richly like Reference Image #1!
        readonly property var mosaicPool: {
            var out = []
            var tickets = walletView.filteredTickets || []
            for (var i = 0; i < tickets.length; ++i) {
                if (i === walletView.focusedIndex) continue
                out.push({
                    kind: "ticket",
                    ticketIdx: i,
                    serial: Math.max(1, tickets.length - i),
                    title: tickets[i].title || "Cinema Ticket",
                    subtitle: walletView.materialDisplayName(tickets[i].materialTheme) + " · " + (tickets[i].watchedAt || ""),
                    imagePath: tickets[i].stillPath || "",
                    accent: walletView.materialAccentColor(tickets[i].materialTheme),
                    raw: tickets[i]
                })
            }
            var sb = hub.scrapbookFrames || []
            for (var j = 0; j < sb.length && out.length < 18; ++j) {
                out.push({
                    kind: "storyboard",
                    ticketIdx: -1,
                    serial: out.length + 2,
                    title: sb[j].title || "分镜典藏",
                    subtitle: "TC " + Theme.formatTime(sb[j].timestampSec || 0) + (sb[j].subtitleText ? (" · " + sb[j].subtitleText) : ""),
                    imagePath: sb[j].imagePath || "",
                    accent: (sb[j].palette && sb[j].palette.length > 0) ? String(sb[j].palette[0]) : "#d4b375",
                    raw: sb[j]
                })
            }
            var lib = hub.allLibraryItems.length > 0 ? hub.allLibraryItems : hub.libraryItems
            for (var k = 0; k < lib.length && out.length < 18; ++k) {
                var img = lib[k].backdropPath || lib[k].posterPath || ""
                if (img.length === 0) continue
                out.push({
                    kind: "library",
                    ticketIdx: -1,
                    serial: out.length + 2,
                    title: lib[k].title || "片库剧照",
                    subtitle: "点击锻造票根",
                    imagePath: img,
                    accent: "#64748b",
                    raw: lib[k]
                })
            }
            return out
        }

        // 6-column × 4-row tight asymmetric editorial layout (exact visual rhythm of Reference Image #1!)
        readonly property int gap: 5
        readonly property real gridTop: 100
        readonly property real gridW: width - 16
        readonly property real gridH: Math.max(360, height - gridTop - 10)
        readonly property real cw: (gridW - gap * 5) / 6.0
        readonly property real rh: (gridH - gap * 3) / 4.0

        // Hand-tuned asymmetric companion tile slots surrounding the 2x2 Featured Hero Tile at (col=1..2, row=0..2)!
        readonly property var companionSlots: [
            { col: 0, row: 0, cs: 1, rs: 2 },  // Left tall portrait
            { col: 0, row: 2, cs: 1, rs: 1 },  // Mid-left square
            { col: 0, row: 3, cs: 1, rs: 1 },  // Bottom-left square
            { col: 3, row: 0, cs: 1, rs: 1 },  // Right of hero top
            { col: 3, row: 1, cs: 1, rs: 1 },  // Right of hero mid
            { col: 4, row: 0, cs: 1, rs: 2 },  // Tall anime/film column
            { col: 5, row: 0, cs: 1, rs: 2 },  // Far-right tall portrait
            { col: 1, row: 3, cs: 1, rs: 1 },  // Under hero left
            { col: 2, row: 3, cs: 1, rs: 1 },  // Under hero right
            { col: 3, row: 2, cs: 2, rs: 2 },  // Large bottom-right wide feature (2x2 like "4H" in Ref Image #1!)
            { col: 5, row: 2, cs: 1, rs: 1 },  // Far-right mid
            { col: 5, row: 3, cs: 1, rs: 1 }   // Far-right bottom
        ]

        // Companion Mosaic Tiles
        Item {
            x: 8; y: bentoMosaicStage.gridTop
            width: bentoMosaicStage.gridW
            height: bentoMosaicStage.gridH

            Repeater {
                model: bentoMosaicStage.companionSlots
                Item {
                    id: mTile
                    required property int index
                    required property var modelData
                    readonly property var entry: (index < bentoMosaicStage.mosaicPool.length) ? bentoMosaicStage.mosaicPool[index] : null

                    x: Math.round(modelData.col * (bentoMosaicStage.cw + bentoMosaicStage.gap))
                    y: Math.round(modelData.row * (bentoMosaicStage.rh + bentoMosaicStage.gap))
                    width: Math.round(modelData.cs * bentoMosaicStage.cw + (modelData.cs - 1) * bentoMosaicStage.gap)
                    height: Math.round(modelData.rs * bentoMosaicStage.rh + (modelData.rs - 1) * bentoMosaicStage.gap)

                    Rectangle {
                        anchors.fill: parent
                        radius: 4; clip: true
                        color: "#11131a"
                        border.width: 1
                        border.color: mTileMa.containsMouse && mTile.entry ? "#66e6c27a" : "#18ffffff"
                        Behavior on border.color { ColorAnimation { duration: 130 } }

                        Image {
                            anchors.fill: parent
                            visible: !!(mTile.entry && mTile.entry.imagePath && mTile.entry.imagePath.length > 0)
                            source: (mTile.entry && mTile.entry.imagePath) ? ("file://" + mTile.entry.imagePath) : ""
                            fillMode: Image.PreserveAspectCrop
                            asynchronous: true; sourceSize.width: 520
                            opacity: mTile.entry ? (mTile.entry.kind === "ticket" ? (mTileMa.containsMouse ? 0.96 : 0.78) : (mTileMa.containsMouse ? 0.78 : 0.48)) : 0.0
                            scale: (mTileMa.containsMouse && !Theme.reducedMotion) ? 1.04 : 1.0
                            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: 280; easing.type: Easing.OutQuint } }
                            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 180 } }
                        }

                        // Subtle darkroom archival tile grid lines when empty slot
                        Text {
                            visible: !mTile.entry
                            anchors.centerIn: parent
                            text: "SLOT · " + ("0" + (mTile.index + 2)).slice(-2)
                            color: "#22ffffff"; font.family: Theme.fontMono; font.pixelSize: 9; font.letterSpacing: 1.2
                        }

                        // Quiet bottom editorial vignette
                        Rectangle {
                            visible: !!mTile.entry
                            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                            height: Math.min(72, parent.height * 0.58)
                            gradient: Gradient {
                                GradientStop { position: 0.0; color: "#0006070a" }
                                GradientStop { position: 1.0; color: "#e806070a" }
                            }
                        }

                        // Top-left serial index badge (exact Reference Image #1 micro-tag!)
                        Rectangle {
                            visible: !!mTile.entry
                            anchors.top: parent.top; anchors.left: parent.left; anchors.margins: 7
                            height: 16; width: mtSer.implicitWidth + 8; radius: 3
                            color: mTile.entry && mTile.entry.kind === "ticket" ? "#b80d1018" : "#80080a0f"
                            border.width: 1; border.color: mTile.entry && mTile.entry.kind === "ticket" ? "#55e6c27a" : "#22ffffff"
                            Text {
                                id: mtSer; anchors.centerIn: parent
                                text: mTile.entry ? ("0" + mTile.entry.serial).slice(-2) : ""
                                color: mTile.entry && mTile.entry.kind === "ticket" ? "#f3d285" : "#9aa2b1"
                                font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                            }
                        }

                        // Bottom-left title + subtitle
                        Column {
                            visible: !!mTile.entry
                            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                            anchors.margins: 9; spacing: 2
                            Text {
                                width: parent.width
                                text: mTile.entry ? mTile.entry.title : ""
                                color: "#f3f2ef"; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.DemiBold
                                elide: Text.ElideRight
                            }
                            Text {
                                width: parent.width
                                text: mTile.entry ? mTile.entry.subtitle : ""
                                color: "#8c93a3"; font.family: Theme.fontSans; font.pixelSize: 9
                                elide: Text.ElideRight
                            }
                        }

                        MouseArea {
                            id: mTileMa; anchors.fill: parent; hoverEnabled: true
                            cursorShape: mTile.entry ? Qt.PointingHandCursor : Qt.ArrowCursor
                            onClicked: {
                                if (!mTile.entry) return
                                if (mTile.entry.kind === "ticket") {
                                    walletView.focusedIndex = mTile.entry.ticketIdx
                                } else if (mTile.entry.kind === "storyboard") {
                                    var sf = mTile.entry.raw
                                    walletView.playMedia(sf.mediaPath, Number(sf.timestampSec || 0), false, sf.title || "", 0)
                                } else if (mTile.entry.kind === "library") {
                                    walletView.openNewTicketModal()
                                }
                            }
                            onDoubleClicked: {
                                if (mTile.entry && mTile.entry.kind === "ticket") {
                                    walletView.focusedIndex = mTile.entry.ticketIdx
                                    walletView.openActiveTicketShowcase("inspect")
                                }
                            }
                        }
                    }
                }
            }

            // =================================================================
            // THE GLOWING 2×3 ACTIVE FEATURED TILE ("正在播放 · 01" — Ref Image #1!)
            // Occupies columns 1..2, rows 0..2 with frosted veil, kinetic floating quotes,
            // beat-reactive acoustic bars, play/random sound, & expand (↗)!
            // =================================================================
            Item {
                id: featuredHeroTile
                x: Math.round(1 * (bentoMosaicStage.cw + bentoMosaicStage.gap))
                y: 0
                width: Math.round(2 * bentoMosaicStage.cw + bentoMosaicStage.gap)
                height: Math.round(3 * bentoMosaicStage.rh + 2 * bentoMosaicStage.gap)
                z: 10

                readonly property color heroAccent: walletView.activeTicket
                                                    ? walletView.materialAccentColor(walletView.activeTicket.materialTheme)
                                                    : "#e6c27a"

                // Soft outer luminous halo matching Reference Image #1's glowing active square
                Rectangle {
                    anchors.fill: parent; anchors.margins: -3; radius: 8
                    color: "transparent"
                    border.width: 2.5
                    border.color: Qt.rgba(featuredHeroTile.heroAccent.r, featuredHeroTile.heroAccent.g, featuredHeroTile.heroAccent.b, 0.32)
                }

                Rectangle {
                    anchors.fill: parent
                    radius: 6; clip: true
                    color: "#0e1017"
                    border.width: 1.5
                    border.color: Qt.rgba(featuredHeroTile.heroAccent.r, featuredHeroTile.heroAccent.g, featuredHeroTile.heroAccent.b, 0.78)

                    // Full-bleed film still background
                    Image {
                        anchors.fill: parent
                        source: (walletView.activeTicket && walletView.activeTicket.stillPath)
                                ? ("file://" + walletView.activeTicket.stillPath) : ""
                        fillMode: Image.PreserveAspectCrop
                        asynchronous: true; sourceSize.width: 960
                        scale: walletView.activeAudioPlaying ? 1.05 : 1.01
                        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: 1200; easing.type: Easing.OutCubic } }
                    }

                    // Translucent atmospheric dark frosted veil (keeps kinetic quotes effortlessly legible!)
                    Rectangle {
                        anchors.fill: parent
                        gradient: Gradient {
                            GradientStop { position: 0.0; color: "#c20b0d14" }
                            GradientStop { position: 0.45; color: "#9c0b0d14" }
                            GradientStop { position: 1.0; color: "#e608090e" }
                        }
                    }

                    // Empty state prompt if 0 tickets exist
                    Column {
                        visible: walletView.activeTicket === null
                        anchors.centerIn: parent; spacing: 10
                        VectorIcon { anchors.horizontalCenter: parent.horizontalCenter; name: "ticket"; size: 32; color: "#66e6c27a" }
                        Text { anchors.horizontalCenter: parent.horizontalCenter; text: "尚无典藏票根"; color: "#f5f4f0"; font.pixelSize: 15; font.weight: Font.Bold }
                        IconButton {
                            anchors.horizontalCenter: parent.horizontalCenter
                            iconName: "sparkles"; label: "锻造第一张票根"; accentFilled: true; compact: true
                            onClicked: walletView.openNewTicketModal()
                        }
                    }

                    // Top-Left Active Status Pill ("正在播放 · 01" / "档案聚焦 · 01") + Film Title
                    Column {
                        visible: walletView.activeTicket !== null
                        anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
                        anchors.margins: 16; spacing: 8

                        Row {
                            spacing: 8
                            Rectangle {
                                height: 22; width: npLblRow.implicitWidth + 14; radius: 4
                                color: "#cc10131c"; border.width: 1; border.color: "#44ffffff"
                                Row {
                                    id: npLblRow; anchors.centerIn: parent; spacing: 6
                                    Rectangle {
                                        width: 6; height: 6; radius: 3
                                        color: walletView.activeAudioPlaying ? "#4ade80" : featuredHeroTile.heroAccent
                                        anchors.verticalCenter: parent.verticalCenter
                                    }
                                    Text {
                                        text: (walletView.activeAudioPlaying ? "正在播放 · " : "档案聚焦 · ")
                                              + ("0" + walletView.activeSerialNumber).slice(-2)
                                        color: "#f5f4f0"; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.DemiBold
                                        anchors.verticalCenter: parent.verticalCenter
                                    }
                                }
                            }
                            Rectangle {
                                height: 22; width: matBentoLbl.implicitWidth + 12; radius: 4
                                color: "#880b0d14"; border.width: 1; border.color: "#33e6c27a"
                                Text {
                                    id: matBentoLbl; anchors.centerIn: parent
                                    text: walletView.activeTicket ? walletView.materialDisplayName(walletView.activeTicket.materialTheme) : ""
                                    color: featuredHeroTile.heroAccent; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                                }
                            }
                        }

                        Column {
                            width: parent.width; spacing: 2
                            Text {
                                width: parent.width
                                text: walletView.activeTicket ? (walletView.activeTicket.title || "Cinema Ticket") : ""
                                color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 16; font.weight: Font.Bold
                                elide: Text.ElideRight
                            }
                            Text {
                                width: parent.width
                                text: walletView.activeTicket
                                      ? ((walletView.activeTicket.specs || "LumaCinema")
                                         + "  ·  分镜 " + walletView.storyboardCountForPath(String(walletView.activeTicket.path || "")) + " 帧")
                                      : ""
                                color: "#a9afb9"; font.family: Theme.fontMono; font.pixelSize: 10; elide: Text.ElideRight
                            }
                        }
                    }

                    // CENTER: KINETIC FLOATING QUOTES / LYRICS (Reference Image #1 signature 3-line translucent typography!)
                    Column {
                        visible: walletView.activeTicket !== null
                        anchors.left: parent.left; anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.verticalCenterOffset: 10
                        anchors.leftMargin: 22; anchors.rightMargin: 22
                        spacing: 12

                        // Previous / Upper Dimmed Line
                        Text {
                            readonly property var list: walletView.activeQuoteLines
                            readonly property int idx: (walletView.activeQuoteCursor - 1 + list.length) % Math.max(1, list.length)
                            width: parent.width
                            text: list.length >= 2 ? list[idx] : ""
                            visible: text.length > 0
                            color: "#66e2e6ef"
                            font.family: Theme.fontSans; font.pixelSize: 16; font.weight: Font.Medium
                            elide: Text.ElideRight; maximumLineCount: 2; wrapMode: Text.Wrap
                        }

                        // Primary Glowing Center Quote / Lyric Line
                        Text {
                            readonly property var list: walletView.activeQuoteLines
                            width: parent.width
                            text: list.length > 0 ? list[walletView.activeQuoteCursor % list.length] : ""
                            color: "#faf9f5"
                            font.family: Theme.fontSans; font.pixelSize: 23; font.weight: Font.Bold
                            lineHeight: 1.28; elide: Text.ElideRight; maximumLineCount: 2; wrapMode: Text.Wrap
                        }

                        // Next / Lower Dimmed Line
                        Text {
                            readonly property var list: walletView.activeQuoteLines
                            readonly property int idx: (walletView.activeQuoteCursor + 1) % Math.max(1, list.length)
                            width: parent.width
                            text: list.length >= 3 ? list[idx] : ""
                            visible: text.length > 0
                            color: "#52cbd5e1"
                            font.family: Theme.fontSans; font.pixelSize: 15; font.weight: Font.Normal
                            elide: Text.ElideRight; maximumLineCount: 2; wrapMode: Text.Wrap
                        }
                    }

                    // BOTTOM CONTROLS INSIDE THE 2x2 FEATURED TILE (Play/Pause + Random Sound + Real Spectrum Bars + Progress Hairline + Expand ↗!)
                    Column {
                        visible: walletView.activeTicket !== null
                        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                        anchors.margins: 16; spacing: 10

                        Item {
                            width: parent.width; height: 28

                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 10

                                // Play / Pause Film Soundtrack
                                Rectangle {
                                    width: 28; height: 28; radius: 14
                                    color: bPlayMa.containsMouse ? "#ffffff" : "#e2e6ef"
                                    VectorIcon {
                                        anchors.centerIn: parent
                                        name: walletView.activeAudioPlaying ? "pause" : "play"
                                        size: 11; color: "#0b0d12"
                                    }
                                    MouseArea {
                                        id: bPlayMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                        onClicked: walletView.playActiveTicketAudio(false)
                                    }
                                }

                                // Random Movie Sound Button
                                Rectangle {
                                    width: 28; height: 28; radius: 14
                                    color: bRandMa.containsMouse ? "#38ffffff" : "#1cffffff"
                                    border.width: 1; border.color: "#33ffffff"
                                    VectorIcon { anchors.centerIn: parent; name: "shuffle"; size: 12; color: "#f5f4f0" }
                                    MouseArea {
                                        id: bRandMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                        onClicked: walletView.playActiveTicketAudio(true)
                                    }
                                }

                                // Real-time Beat-Reactive Micro Spectrum Bars
                                Row {
                                    visible: walletView.activeAudioPlaying
                                    spacing: 2.5
                                    anchors.verticalCenter: parent.verticalCenter
                                    Repeater {
                                        model: 12
                                        Rectangle {
                                            required property int index
                                            readonly property real bv: (ticketAudio.spectrumBands && ticketAudio.spectrumBands.length > index)
                                                                       ? Number(ticketAudio.spectrumBands[index]) : 0.2
                                            width: 2.5; radius: 1
                                            height: Math.max(4, Math.round(bv * 20))
                                            color: featuredHeroTile.heroAccent
                                            anchors.bottom: parent.bottom
                                        }
                                    }
                                }

                                Text {
                                    visible: !walletView.activeAudioPlaying
                                    text: hub.extractingTicketAudio ? "正在截取影片原声…" : "点击播放原声或随机片段"
                                    color: "#9aa2b1"; font.pixelSize: 11
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                            }

                            // Bottom-Right Expand ↗ Button (exact Reference Image #1 icon!) -> Integrated Collector Showcase!
                            Rectangle {
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                width: 28; height: 28; radius: 7
                                color: bExpMa.containsMouse ? "#38ffffff" : "#18ffffff"
                                border.width: 1; border.color: "#33ffffff"
                                VectorIcon { anchors.centerIn: parent; name: "arrow-up-right"; size: 14; color: "#f5f4f0" }
                                MouseArea {
                                    id: bExpMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onClicked: walletView.openActiveTicketShowcase("inspect")
                                }
                            }
                        }

                        // Ultra-crisp Audio Progress Hairline (scrubbable!)
                        Item {
                            width: parent.width; height: 8
                            Rectangle {
                                anchors.left: parent.left; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                height: 2; radius: 1; color: "#33ffffff"
                                Rectangle {
                                    height: parent.height; radius: 1; color: "#ffffff"
                                    width: parent.width * ((walletView.activeAudioLoaded && ticketAudio.durationSec > 0)
                                                           ? Math.max(0.0, Math.min(1.0, ticketAudio.positionSec / ticketAudio.durationSec))
                                                           : 0.14)
                                }
                            }
                            MouseArea {
                                anchors.fill: parent
                                enabled: walletView.activeAudioLoaded && ticketAudio.durationSec > 0
                                cursorShape: Qt.PointingHandCursor
                                onClicked: function(m) { ticketAudio.seekRatio(m.x / Math.max(1, width)) }
                            }
                        }
                    }
                }
            }
        }
    }

    // =========================================================================
    // FLOATING TOP-RIGHT MODE SWITCHER + ANNUAL SPECTRUM + FORGE TICKET BUTTON
    // (Shared across both RhineLab 3D Archive and Bento Mosaic modes!)
    // =========================================================================
    Row {
        z: 35
        anchors.top: parent.top
        anchors.right: parent.right
        anchors.topMargin: walletView.viewMode === "archive" ? 66 : 60
        anchors.rightMargin: 24
        spacing: 8

        // Dual Aesthetics Switcher: RhineLab 3D 档案阵列 <-> Bento 拼贴画廊
        SegmentedControl {
            width: 188; height: 30
            onDarkSurface: !walletView.isLightCanvas
            currentValue: walletView.viewMode
            options: [
                { value: "archive", label: "档案阵列" },
                { value: "mosaic",  label: "拼贴画廊" }
            ]
            onSelected: function(v) { walletView.setWalletMode(v) }
        }

        IconButton {
            visible: hub.tickets.length > 0
            iconName: "palette"; label: "年度光谱"; compact: true
            onDarkSurface: !walletView.isLightCanvas; outlined: true
            onClicked: {
                walletView.annualPosterOpen = true
                annualCanvas.requestPaint()
            }
        }

        IconButton {
            iconName: "sparkles"; label: "锻造票根"; compact: true
            accentFilled: true
            onClicked: walletView.openNewTicketModal()
        }
    }

    // =========================================================================
    // "YEAR IN FILM" MUSEUM SPECTRUM POSTER MODAL + 2x PNG EXPORT
    // =========================================================================
    Item {
        id: annualModal
        anchors.fill: parent
        z: 74
        opacity: walletView.annualPosterOpen ? 1.0 : 0.0
        visible: opacity > 0.01
        enabled: walletView.annualPosterOpen
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutQuint } }

        Rectangle {
            anchors.fill: parent
            color: Theme.darkMode ? "#dc050609" : "#b00a0c12"
            MouseArea { anchors.fill: parent; onClicked: walletView.annualPosterOpen = false }
        }

        Column {
            anchors.centerIn: parent
            spacing: 14

            Rectangle {
                id: annualPosterSurface
                width: Math.min(540, walletView.width - 72)
                height: Math.min(620, walletView.height - 140)
                radius: 10
                color: "#0b0c10"
                border.width: 1; border.color: "#38d4b375"
                clip: true

                MouseArea { anchors.fill: parent }

                Column {
                    anchors.fill: parent; anchors.margins: 28; spacing: 14

                    Item {
                        width: parent.width; height: 46
                        Column {
                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 3
                            Text { text: "YEAR IN FILM · " + new Date().getFullYear(); color: "#e6c27a"; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold; font.letterSpacing: 2.2 }
                            Text { text: "年度私人观影色彩光谱志"; color: "#f7f6f2"; font.family: Theme.fontSans; font.pixelSize: 20; font.weight: Font.Bold }
                        }
                        Column {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                            Text { anchors.right: parent.right; text: hub.tickets.length + " FILMS"; color: "#f5f4f0"; font.family: Theme.fontMono; font.pixelSize: 13; font.weight: Font.Bold }
                            Text { anchors.right: parent.right; text: "AVG ★ " + walletView.avgRating.toFixed(1); color: "#9aa2b1"; font.family: Theme.fontMono; font.pixelSize: 10 }
                        }
                    }

                    Rectangle { width: parent.width; height: 1; color: "#28d4b375" }

                    Rectangle {
                        width: parent.width; height: parent.height - 118; radius: 6
                        color: "#06070a"; border.width: 1; border.color: "#22ffffff"; clip: true
                        Canvas {
                            id: annualCanvas
                            anchors.fill: parent; anchors.margins: 10
                            onWidthChanged: if (walletView.annualPosterOpen) requestPaint()
                            onHeightChanged: if (walletView.annualPosterOpen) requestPaint()
                            onPaint: {
                                var ctx = getContext("2d")
                                ctx.clearRect(0, 0, width, height)
                                var list = hub.tickets || []
                                if (list.length === 0 || width <= 0 || height <= 0) return
                                var count = Math.min(list.length, 32)
                                var gap = count > 16 ? 3 : 6
                                var rowH = Math.max(6, (height - gap * (count - 1)) / count)
                                for (var r = 0; r < count; ++r) {
                                    var bc = list[r].barcode || []
                                    var y = r * (rowH + gap)
                                    if (bc.length === 0) {
                                        ctx.fillStyle = "#1e293b"
                                        ctx.fillRect(0, y, width, rowH)
                                    } else {
                                        var step = width / bc.length
                                        for (var c = 0; c < bc.length; ++c) {
                                            ctx.fillStyle = String(bc[c])
                                            ctx.fillRect(Math.floor(c * step), y, Math.ceil(step) + 1, rowH)
                                        }
                                    }
                                    if (rowH >= 15) {
                                        ctx.fillStyle = "rgba(6,7,10,0.52)"
                                        ctx.fillRect(0, y, Math.min(width * 0.45, 180), rowH)
                                        ctx.fillStyle = "#f5f4f0"
                                        ctx.font = "500 10px sans-serif"
                                        ctx.fillText(String(list[r].title || "").slice(0, 22), 6, y + rowH * 0.68)
                                    }
                                }
                            }
                        }
                    }

                    Item {
                        width: parent.width; height: 24
                        Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "LUMACINEMA ATELIER · ARCHIVAL COLOR SPECTRUM"; color: "#7c8494"; font.family: Theme.fontMono; font.pixelSize: 9; font.letterSpacing: 1.0 }
                        Text { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: (displayColor && displayColor.summaryTag) ? displayColor.summaryTag : "DP3 · OKLAB"; color: "#b89f68"; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold }
                    }
                }
            }

            Row {
                anchors.horizontalCenter: parent.horizontalCenter; spacing: 10
                IconButton { iconName: "copy"; label: "复制年度海报"; onDarkSurface: true; outlined: true; onClicked: desktop.copyItemImage(annualPosterSurface) }
                IconButton { iconName: "download"; label: "保存 2× 高清 PNG"; accentFilled: true; onClicked: desktop.exportItemToPng(annualPosterSurface, "LumaCinema-YearInFilm-" + new Date().getFullYear(), false) }
                IconButton { iconName: "close"; label: "关闭"; onDarkSurface: true; outlined: true; onClicked: walletView.annualPosterOpen = false }
            }
        }
    }

    // =========================================================================
    // INTEGRATED COLLECTOR SHOWCASE MODAL (Replay / Download / Storyboard / Audio!)
    // =========================================================================
    TicketShowcaseModal {
        id: showcaseModal
        onPlayRequested: function(path, resumeSec, title, sourceId) {
            walletView.playMedia(path, resumeSec, false, title, sourceId || 0)
        }
        onDeleteRequested: function(id, title) {
            walletView.confirmDeleteTicket(id, title)
        }
    }
}
