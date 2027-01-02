pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema
import QtQuick.Layouts

// LumaCinema v0.7 — Museum Cotton-Rag Ticket Extraction & 4 Uniform-Size Poker Fan Cards
// Triggered when clicking a ticket slab in RhineLab (or ACCESS FILE / Enter):
//   - Top-center: full unclipped 6-material physical ticket rises cleanly into focus
//   - Bottom arc: 4 strictly UNIFORM-SIZE tactile cotton-rag collector cards fan out with real paper depth:
//       01 · STILL   — Gallery passe-partout print + 6 museum archival paper swatches + replay/export
//       02 · REVIEW  — Signed critic's ruled stationery card (keyboard 5-star rating + inline note + 96-slice DNA)
//       03 · VINYL   — Precision recessed turntable with dual-cone lacquer sheen, circular still label & brass tonearm
//       04 · ECHO    — Studio dB graduated acoustic monitor + 16-band real RMS needles + random 20s film sound
//   - Context-Aware Swipe: press-and-hold swipe LEFT while inspecting a ticket -> glides straight into
//     Folia Storyboard Wall filtered specifically to THIS ticket's film!
Item {
    id: fanOverlay
    anchors.fill: parent
    z: 80
    opacity: open ? 1.0 : 0.0
    visible: opacity > 0.01
    enabled: open
    Accessible.role: Accessible.Dialog
    Accessible.name: activeData.title ? ("票根详情：" + activeData.title) : "票根详情"

    Behavior on opacity {
        enabled: !Theme.reducedMotion
        NumberAnimation { duration: fanOverlay.open ? 220 : 170; easing.type: Easing.OutCubic }
    }

    property bool open: false
    property var ticketData: ({})
    property int serialIndex: 1
    property real fanProgress: 0.0
    property int activeCardIdx: -1
    property int hoveredCardIdx: -1
    property bool editingReview: false

    // Press-and-hold left swipe tracking (slides into THIS ticket's film storyboard wall!)
    property bool leftSwiping: false
    property real leftSwipeDx: 0.0
    property real swipeStartX: 0.0
    property real swipeLastX: 0.0
    property double swipeLastMs: 0
    property real swipeVelX: 0.0

    // Live editable ticket fields
    property string liveMaterial: "swiss"
    property string liveStillPath: ""
    property double liveStillTimestampSec: -1.0
    property string editTitle: ""
    property string editNote: ""
    property int editRating: 5
    property real pressWipeAmt: 0.0
    property bool exportingClean: false
    property string pendingExportAction: ""

    // Audio visual state (Card 03 Vinyl OST vs Card 04 Random Echo)
    property string lastAudioMode: "vinyl"
    property real vinylSpinDeg: 0.0
    property real vizPhase: 0.0

    signal playRequested(string path, double resumeSec, string title, int sourceId)
    signal deleteRequested(int id, string title)
    signal swipeToFilmStoryboards(string mediaPath, string title)
    signal dismissed()

    readonly property var activeData: ticketData || ({})
    readonly property int ticketId: Number(activeData.id || 0)
    readonly property var barcodeList: activeData.barcode || []
    readonly property string stillUrl: liveStillPath.length > 0 ? ("file://" + liveStillPath) : ""
    readonly property bool hasPlayablePath: !!(activeData.path && String(activeData.path).length > 0)
    readonly property bool isThisAudio: TicketAudio.hasClip && TicketAudio.sourceTicketId === ticketId
    readonly property bool vinylPlaying: isThisAudio && TicketAudio.playing && lastAudioMode === "vinyl"
    readonly property bool randomPlaying: isThisAudio && TicketAudio.playing && lastAudioMode === "random"

    // Tactile Museum Paper Palette — dynamically harmonized with the ticket's selected 6-material paper stock!
    readonly property bool isLightPaper: liveMaterial === "swiss" || liveMaterial === "hanken" || liveMaterial === "holo"
    readonly property real stockShaderMode: {
        if (liveMaterial === "swiss") return 1.0
        if (liveMaterial === "film") return 2.0
        if (liveMaterial === "hanken") return 3.0
        if (liveMaterial === "holo") return 4.0
        if (liveMaterial === "velvet") return 5.0
        return 0.0
    }
    readonly property var barcodeSamples: {
        var raw = barcodeList || []
        var len = raw.length
        if (len === 0) return []
        var target = Math.min(32, len)
        var out = []
        for (let i = 0; i < target; ++i) {
            let idx = (target === 1) ? 0 : Math.floor(i * (len - 1) / (target - 1))
            out.push(String(raw[idx]))
        }
        return out
    }
    readonly property color veilColor:      Theme.darkMode ? "#f3101518" : "#f3e8e5e1"
    readonly property color paperBg: {
        if (liveMaterial === "swiss")  return "#f6f2e8"
        if (liveMaterial === "hanken") return "#f0e9da"
        if (liveMaterial === "holo")   return "#eeece6"
        if (liveMaterial === "film")   return "#171614"
        if (liveMaterial === "velvet") return "#1d1e20"
        return "#141312"
    }
    readonly property color paperBgAlt:     isLightPaper ? "#e7e0d2" : "#100f0e"
    readonly property color paperEdge:      isLightPaper ? "#cfc7b7" : "#38342d"
    readonly property color paperInnerRule: isLightPaper ? "#dfd8c8" : "#26231e"
    readonly property color paperHiEdge:    isLightPaper ? "#8c652c" : "#c8a566"
    readonly property color ink1:           isLightPaper ? "#181714" : "#f2ede4"
    readonly property color ink2:           isLightPaper ? "#565147" : "#ada69a"
    readonly property color ink3:           isLightPaper ? "#827c70" : "#7c766b"
    readonly property color brass:          isLightPaper ? "#966d32" : "#c8a566"
    readonly property color sealRed:        isLightPaper ? "#9b2c2c" : "#c25048"
    readonly property color headerInk1:     Theme.darkMode ? "#f2ede4" : "#181714"
    readonly property color headerInk3:     Theme.darkMode ? "#8b857a" : "#78736a"
    readonly property color headerEdge:     Theme.darkMode ? "#38342d" : "#cfc7b7"
    readonly property color shadowColor:    Theme.darkMode ? "#88000000" : "#24181510"

    // STRICTLY UNIFORM, COLLISION-FREE DIMENSIONS FOR ALL 4 POKER COLLECTOR CARDS
    readonly property real cardW: Math.min(246, Math.max(186, Math.floor((fanOverlay.width - 160) / 4.28)))
    readonly property real cardH: Math.min(318, Math.max(248, Math.round(cardW * 1.30)))
    readonly property real spreadStep: Math.min(cardW + 22, (fanOverlay.width - cardW - 56) / 3.0)

    readonly property var materialCatalog: [
        { id: "swiss",   name: "棉纸压纹", swatch: "#f6f2e8", rim: "#8f2b2b" },
        { id: "classic", name: "黑卡哑金", swatch: "#141312", rim: "#c9a66b" },
        { id: "hanken",  name: "越前和纸", swatch: "#f0e9da", rim: "#9b2c2c" },
        { id: "holo",    name: "云母珠光", swatch: "#eeece6", rim: "#8c8a82" },
        { id: "film",    name: "银盐暗房", swatch: "#171614", rim: "#b5aea0" },
        { id: "velvet",  name: "精装亚麻", swatch: "#1d1e20", rim: "#9fa4ad" }
    ]

    function materialName(id) {
        for (let i = 0; i < materialCatalog.length; ++i) {
            if (materialCatalog[i].id === id) return materialCatalog[i].name
        }
        return "棉纸压纹"
    }

    function present(data, serial) {
        ticketData = data || ({})
        serialIndex = serial || 1
        var m = String(activeData.materialTheme || "swiss")
        liveMaterial = (m === "obsidian") ? "velvet" : m
        liveStillPath = String(activeData.stillPath || "")
        liveStillTimestampSec = (activeData.stillTimestampSec !== undefined && activeData.stillTimestampSec !== null)
                                ? Number(activeData.stillTimestampSec) : -1.0
        editTitle = String(activeData.title || "")
        editNote = String(activeData.note || "")
        editRating = Math.max(1, Math.min(5, Number(activeData.rating || 5)))
        activeCardIdx = -1
        hoveredCardIdx = -1
        editingReview = false
        pressWipeAmt = 0.0
        leftSwiping = false
        leftSwipeDx = 0.0
        open = true

        fanOpenAnim.stop()
        if (Theme.reducedMotion) {
            fanProgress = 1.0
        } else {
            fanProgress = 0.0
            fanOpenAnim.restart()
        }
    }

    function dismiss() {
        fanOpenAnim.stop()
        editingReview = false
        activeCardIdx = -1
        hoveredCardIdx = -1
        leftSwiping = false
        leftSwipeDx = 0.0
        open = false
        dismissed()
    }

    function persistEdits() {
        if (ticketId <= 0) return
        Hub.updateTicket(ticketId, {
            title: editTitle.trim() || String(activeData.title || ""),
            rating: editRating,
            note: editNote,
            materialTheme: liveMaterial,
            stillPath: liveStillPath,
            timestampSec: liveStillTimestampSec
        })
        Hub.refreshTickets()
    }

    function switchMaterial(matId) {
        if (liveMaterial === matId) return
        liveMaterial = matId
        Hub.setSetting("ticketTheme", matId)
        if (!Theme.reducedMotion) {
            pressWipeAnim.stop()
            pressWipeAnim.restart()
        }
        persistEdits()
    }

    function triggerAudio(mode) {
        if (!hasPlayablePath) return
        var wantRandom = (mode === "random")
        if (!wantRandom && isThisAudio && lastAudioMode === "vinyl") {
            TicketAudio.togglePlay()
            return
        }
        lastAudioMode = mode
        TicketAudio.setLoading(true)
        var ts = wantRandom ? -1.0 : (liveStillTimestampSec >= 0 ? liveStillTimestampSec : -1.0)
        Hub.extractTicketAudioClip(ticketId, String(activeData.path || ""), editTitle || String(activeData.title || ""), ts, wantRandom, 20.0)
    }

    function triggerCleanExport(action) {
        exportingClean = true
        pendingExportAction = action
        exportDelayTimer.restart()
        exportSafetyTimer.restart()
    }

    Timer {
        id: exportDelayTimer
        interval: 32; repeat: false
        onTriggered: {
            if (fanOverlay.pendingExportAction === "copy") Desktop.copyItemImage(poppedTicketCard)
            else if (fanOverlay.pendingExportAction === "png") Desktop.exportItemToPng(poppedTicketCard, fanOverlay.editTitle || "ticket", false)
            fanOverlay.pendingExportAction = ""
        }
    }

    Timer {
        id: exportSafetyTimer
        interval: 1400; repeat: false
        onTriggered: fanOverlay.exportingClean = false
    }

    Connections {
        target: Desktop
        function onItemGrabFinished() {
            if (fanOverlay.exportingClean) {
                exportSafetyTimer.stop()
                fanOverlay.exportingClean = false
            }
        }
    }

    Connections {
        target: Hub
        function onTicketAudioClipReady(ok, tid, title, audioPath, timestampSec, clipDurationSec, waveform, errorMsg) {
            if (!fanOverlay.open) return
            TicketAudio.setLoading(false)
            if (ok && audioPath && audioPath.length > 0) {
                TicketAudio.playClip(tid, title, audioPath, timestampSec, waveform || [])
            }
        }
    }

    // Smooth vinyl rotation ONLY while vinyl is playing (0% idle CPU, zero software Canvas repaints!)
    FrameAnimation {
        running: fanOverlay.open && fanOverlay.Window.active && !Theme.reducedMotion
                 && fanOverlay.vinylPlaying
        onTriggered: {
            fanOverlay.vinylSpinDeg = (fanOverlay.vinylSpinDeg + frameTime * 42.0) % 360.0
        }
    }

    NumberAnimation {
        id: fanOpenAnim
        target: fanOverlay
        property: "fanProgress"
        from: 0.0; to: 1.0
        duration: Theme.durSheet
        easing.type: Theme.easeOutEmphasized
    }

    SequentialAnimation {
        id: pressWipeAnim
        NumberAnimation { target: fanOverlay; property: "pressWipeAmt"; from: 0.01; to: 0.99; duration: 480; easing.type: Easing.InOutCubic }
        ScriptAction { script: fanOverlay.pressWipeAmt = 0.0 }
    }

    // Press-and-Hold Left Swipe while inspecting a ticket -> THIS film's Storyboard Wall!
    DragHandler {
        id: ticketToStoryboardSwipe
        enabled: fanOverlay.open && !fanOverlay.editingReview
        target: null
        xAxis.enabled: true
        yAxis.enabled: false
        acceptedButtons: Qt.LeftButton
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchScreen | PointerDevice.TouchPad
        dragThreshold: 14
        grabPermissions: PointerHandler.CanTakeOverFromItems | PointerHandler.CanTakeOverFromHandlersOfDifferentType

        onActiveChanged: {
            if (active) {
                fanOverlay.leftSwiping = true
                fanOverlay.swipeStartX = centroid.position.x
                fanOverlay.swipeLastX = centroid.position.x
                fanOverlay.swipeLastMs = Date.now()
                fanOverlay.swipeVelX = 0
                fanOverlay.leftSwipeDx = 0
            } else if (fanOverlay.leftSwiping) {
                let dx = centroid.position.x - fanOverlay.swipeStartX
                let commitDist = Math.max(96, Math.min(168, Math.round(fanOverlay.width * 0.16)))
                let shouldOpenFilmStoryboards = (-dx >= commitDist || (-dx >= 60 && fanOverlay.swipeVelX < -420))
                fanOverlay.leftSwiping = false
                fanOverlay.leftSwipeDx = 0
                if (shouldOpenFilmStoryboards) {
                    let mp = String(fanOverlay.activeData.path || "")
                    let tt = fanOverlay.editTitle || String(fanOverlay.activeData.title || "")
                    fanOverlay.dismiss()
                    fanOverlay.swipeToFilmStoryboards(mp, tt)
                }
            }
        }

        onCentroidChanged: {
            if (!active || !fanOverlay.leftSwiping) return
            var now = Date.now()
            var dt = Math.max(4, now - fanOverlay.swipeLastMs)
            fanOverlay.swipeVelX = ((centroid.position.x - fanOverlay.swipeLastX) / dt) * 1000.0
            fanOverlay.swipeLastX = centroid.position.x
            fanOverlay.swipeLastMs = now
            var dx = centroid.position.x - fanOverlay.swipeStartX
            fanOverlay.leftSwipeDx = dx < 0 ? Math.max(-fanOverlay.width * 0.55, dx) : (dx * 0.10)
        }
    }

    Behavior on leftSwipeDx {
        enabled: !fanOverlay.leftSwiping && !Theme.reducedMotion
        NumberAnimation { duration: Theme.durDrawerExit; easing.type: Theme.easeOutEmphasized }
    }

    // Backdrop veil (click outside dismisses)
    Rectangle {
        anchors.fill: parent
        color: fanOverlay.veilColor
        MouseArea {
            anchors.fill: parent
            onClicked: fanOverlay.dismiss()
        }
    }

    // Sliding content wrapper (tracks 1:1 with left swipe into film storyboards!)
    Item {
        id: contentCarrier
        anchors.fill: parent
        x: Math.round(fanOverlay.leftSwipeDx)

        // =====================================================================
        // TOP HEADER STRIP (Borderless RhineLab return control + file metadata)
        // =====================================================================
        Item {
            z: 25
            anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
            anchors.topMargin: 64; anchors.leftMargin: 36; anchors.rightMargin: 36
            height: 30

            Item {
                id: backBtnItem
                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                width: backBtnRow.implicitWidth; height: 28
                Accessible.role: Accessible.Button; Accessible.name: "返回票根阵列"
                activeFocusOnTab: true
                Keys.onReturnPressed: fanOverlay.dismiss()
                Keys.onSpacePressed: fanOverlay.dismiss()

                Row {
                    id: backBtnRow
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 12

                    Text {
                        text: "←"
                        color: backMa.containsMouse ? fanOverlay.brass : fanOverlay.headerInk1
                        font.pixelSize: 17; anchors.verticalCenter: parent.verticalCenter
                    }
                    Text {
                        text: "返回档案阵列"
                        color: backMa.containsMouse ? fanOverlay.brass : fanOverlay.headerInk1
                        font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.Medium; font.letterSpacing: 0.6
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Rectangle {
                        height: 19; width: 30; color: "transparent"
                        border.width: 1; border.color: fanOverlay.headerEdge
                        anchors.verticalCenter: parent.verticalCenter
                        Text { anchors.centerIn: parent; text: "ESC"; color: fanOverlay.headerInk3; font.family: Theme.fontMono; font.pixelSize: 9 }
                    }
                }
                MouseArea {
                    id: backMa; anchors.fill: parent; anchors.margins: -4; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    onClicked: fanOverlay.dismiss()
                }
            }

            Row {
                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                spacing: 20
                Text {
                    text: "FILE L-" + ("000" + fanOverlay.serialIndex).slice(-3) + "  ·  " + (fanOverlay.activeData.watchedAt || "")
                    color: fanOverlay.headerInk3; font.family: Theme.fontMono; font.pixelSize: 11
                    anchors.verticalCenter: parent.verticalCenter
                }
                Text {
                    text: "删除票根"
                    color: delLinkMa.containsMouse ? fanOverlay.sealRed : fanOverlay.headerInk3
                    font.pixelSize: 12
                    anchors.verticalCenter: parent.verticalCenter
                    MouseArea {
                        id: delLinkMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            var id = fanOverlay.ticketId
                            var ttl = fanOverlay.editTitle || fanOverlay.activeData.title || ""
                            fanOverlay.dismiss()
                            fanOverlay.deleteRequested(id, ttl)
                        }
                    }
                }
            }
        }

        // =====================================================================
        // POPPED-UP PHYSICAL TICKET SLAB (Full Unclipped 356x292 Scaled Cleanly)
        // =====================================================================
        Item {
            id: poppedTicketAnchor
            z: 20
            readonly property real ticketScale: fanOverlay.height < 680 ? 0.62 : (fanOverlay.height < 860 ? 0.72 : 0.78)
            anchors.horizontalCenter: parent.horizontalCenter
            y: Math.max(92, Math.round(fanOverlay.height * 0.105))
            width: Math.round(356 * ticketScale)
            height: Math.round(292 * ticketScale)

            scale: 0.88 + 0.12 * fanOverlay.fanProgress
            transform: Translate { y: (1.0 - fanOverlay.fanProgress) * 40 }

            // Layered physical gallery shadow beneath ticket
            Rectangle {
                anchors.fill: parent; anchors.topMargin: 12; anchors.leftMargin: 6; anchors.rightMargin: -6; anchors.bottomMargin: -12
                radius: 8; color: fanOverlay.shadowColor
            }

            TicketCard {
                id: poppedTicketCard
                anchors.centerIn: parent
                width: 356
                height: 292
                scale: poppedTicketAnchor.ticketScale
                interactive: false
                exportingClean: true
                pressWipe: fanOverlay.pressWipeAmt
                overrideThemeStyle: fanOverlay.liveMaterial
                serialIndex: fanOverlay.serialIndex
                ticketData: ({
                    id: fanOverlay.ticketId,
                    path: fanOverlay.activeData.path || "",
                    title: fanOverlay.editTitle || fanOverlay.activeData.title || "",
                    rating: fanOverlay.editRating,
                    note: fanOverlay.editNote,
                    watchedAt: fanOverlay.activeData.watchedAt || "",
                    specs: fanOverlay.activeData.specs || "",
                    barcode: fanOverlay.barcodeList,
                    stillPath: fanOverlay.liveStillPath,
                    materialTheme: fanOverlay.liveMaterial
                })
            }
        }

        // =====================================================================
        // 4 STRICTLY UNIFORM-SIZE MUSEUM COTTON-RAG POKER FAN CARDS
        // =====================================================================
        Item {
            id: pokerFanStage
            z: 30
            anchors.left: parent.left; anchors.right: parent.right
            y: Math.min(fanOverlay.height - fanOverlay.cardH - 28,
                        poppedTicketAnchor.y + poppedTicketAnchor.height + (fanOverlay.height < 700 ? 18 : 30))
            height: fanOverlay.cardH + 40

            readonly property real centerX: width * 0.5

            function cardOffsetX(idx) {
                var norm = idx - 1.5
                return norm * fanOverlay.spreadStep * fanOverlay.fanProgress
            }
            function cardArcY(idx) {
                var norm = idx - 1.5
                var arc = (norm * norm) * 7.0 * fanOverlay.fanProgress
                return arc + (1.0 - fanOverlay.fanProgress) * 40
            }
            function cardAngle(idx) {
                var lifted = (fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx)
                if (lifted) return 0.0
                var norm = idx - 1.5
                return norm * 2.8 * fanOverlay.fanProgress
            }
            function cardZ(idx) {
                if (fanOverlay.activeCardIdx === idx) return 45
                if (fanOverlay.hoveredCardIdx === idx) return 40
                return 10 + idx
            }

            // -----------------------------------------------------------------
            // CARD 01 (index 0): 剧照与印材卡 (Gallery Passe-Partout Print + 6 Paper Stocks)
            // -----------------------------------------------------------------
            Item {
                id: card0
                readonly property int idx: 0
                readonly property bool isLifted: fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx
                width: fanOverlay.cardW; height: fanOverlay.cardH
                x: pokerFanStage.centerX - width * 0.5 + pokerFanStage.cardOffsetX(idx)
                y: pokerFanStage.cardArcY(idx)
                z: pokerFanStage.cardZ(idx)
                rotation: pokerFanStage.cardAngle(idx)
                scale: isLifted ? 1.03 : (0.94 + 0.06 * fanOverlay.fanProgress)
                opacity: Math.min(1.0, fanOverlay.fanProgress * 1.55)

                transform: Translate {
                    y: card0.isLifted ? -18 : 0
                    Behavior on y { enabled: !Theme.reducedMotion && !fanOpenAnim.running; NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized } }
                }
                Behavior on rotation { enabled: !Theme.reducedMotion && !fanOpenAnim.running; NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized } }
                Behavior on scale { enabled: !Theme.reducedMotion && !fanOpenAnim.running; NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeOutEmphasized } }

                // Soft layered paper cast shadow
                Rectangle {
                    anchors.fill: parent; anchors.topMargin: 10; anchors.leftMargin: 5; anchors.rightMargin: -5; anchors.bottomMargin: -10
                    radius: 5; color: fanOverlay.shadowColor
                }

                Rectangle {
                    anchors.fill: parent; radius: 5; clip: true
                    color: fanOverlay.paperBg
                    border.width: 1
                    border.color: card0.isLifted ? fanOverlay.paperHiEdge : fanOverlay.paperEdge
                    Behavior on color { ColorAnimation { duration: Theme.durBase } }

                    // Stock-Synced Fine Archival Paper Shader Surface (active only on visible lifted card)
                    ShaderEffect {
                        anchors.fill: parent
                        visible: !Theme.reducedMotion && fanOverlay.open && fanOverlay.visible
                                 && card0.isLifted && card0.opacity > 0.01
                                 && card0.width > 0 && card0.height > 0
                                 && (card0.x + card0.width) > 0 && card0.x < pokerFanStage.width
                        z: 0
                        property real materialMode: fanOverlay.stockShaderMode
                        property real tiltX: card0.isLifted ? 0.25 : -0.2
                        property real tiltY: card0.isLifted ? -0.15 : 0.1
                        property real hoverAmt: card0.isLifted ? 0.72 : 0.32
                        property real pressWipe: 0.0
                        property real photoFlash: 0.0
                        property vector2d cardSize: Qt.vector2d(width, height)
                        property color accentColor: fanOverlay.brass
                        fragmentShader: "qrc:/luma/ticket_material.frag.qsb"
                    }

                    // Blind-debossed inner museum hairline frame
                    Rectangle {
                        anchors.fill: parent; anchors.margins: 6; radius: 2; z: 1
                        color: "transparent"; border.width: 1; border.color: fanOverlay.paperInnerRule
                    }

                    MouseArea {
                        anchors.fill: parent; hoverEnabled: true; z: 1
                        onEntered: fanOverlay.hoveredCardIdx = 0
                        onExited: if (fanOverlay.hoveredCardIdx === 0) fanOverlay.hoveredCardIdx = -1
                        onClicked: fanOverlay.activeCardIdx = 0
                    }

                    ColumnLayout {
                        anchors.fill: parent; anchors.margins: 16; spacing: 10; z: 3

                        // Folio Header
                        Column {
                            Layout.fillWidth: true; spacing: 6
                            Item {
                                width: parent.width; height: 14
                                Text { anchors.left: parent.left; text: "NO. 01 · 剧照印材"; color: fanOverlay.ink2; font.family: Theme.fontSans; font.pixelSize: 10; font.weight: Font.Medium; font.letterSpacing: 0.8 }
                                Text {
                                    anchors.right: parent.right
                                    text: fanOverlay.liveStillTimestampSec >= 0 ? Theme.formatTime(fanOverlay.liveStillTimestampSec) : "STILL"
                                    color: fanOverlay.brass; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.DemiBold
                                }
                            }
                            Rectangle { width: parent.width; height: 1; color: fanOverlay.paperInnerRule }
                        }

                        // Gallery Passe-Partout Matted Film Print
                        Rectangle {
                            Layout.fillWidth: true
                            Layout.preferredHeight: Math.round(fanOverlay.cardH * 0.38)
                            color: fanOverlay.paperBgAlt
                            border.width: 1; border.color: fanOverlay.paperEdge
                            Rectangle {
                                anchors.fill: parent; anchors.margins: 4; clip: true
                                color: Theme.darkMode ? "#0e0d0c" : "#e5dfd3"
                                Image {
                                    anchors.fill: parent; source: fanOverlay.stillUrl
                                    fillMode: Image.PreserveAspectCrop; asynchronous: true; sourceSize.width: 480
                                }
                                VectorIcon { visible: fanOverlay.stillUrl.length === 0; anchors.centerIn: parent; name: "ticket"; size: 20; color: fanOverlay.ink3 }
                            }
                        }

                        // 6 Tactile Archival Paper Stock Swatches
                        Column {
                            Layout.fillWidth: true; spacing: 6
                            Item {
                                width: parent.width; height: 14
                                Text { anchors.left: parent.left; text: "票面纸材"; color: fanOverlay.ink3; font.pixelSize: 10 }
                                Text { anchors.right: parent.right; text: fanOverlay.materialName(fanOverlay.liveMaterial); color: fanOverlay.ink1; font.pixelSize: 10; font.weight: Font.DemiBold }
                            }
                            Row {
                                width: parent.width; spacing: 5
                                Repeater {
                                    model: fanOverlay.materialCatalog
                                    Item {
                                        id: swChip
                                        required property var modelData
                                        readonly property bool sel: fanOverlay.liveMaterial === modelData.id
                                        width: Math.floor((parent.width - 25) / 6); height: 26
                                        Accessible.role: Accessible.RadioButton
                                        Accessible.name: "切换纸材：" + modelData.name
                                        activeFocusOnTab: true
                                        Keys.onReturnPressed: fanOverlay.switchMaterial(modelData.id)
                                        Keys.onSpacePressed: fanOverlay.switchMaterial(modelData.id)

                                        Rectangle {
                                            anchors.fill: parent; radius: 2
                                            color: swChip.modelData.swatch
                                            border.width: swChip.sel ? 1.8 : 1
                                            border.color: swChip.sel ? fanOverlay.brass : fanOverlay.paperEdge
                                            // Subtle inner letterpress mark
                                            Rectangle {
                                                anchors.fill: parent; anchors.margins: 3; radius: 1
                                                color: "transparent"; border.width: 0.8; border.color: swChip.modelData.rim; opacity: 0.45
                                            }
                                        }
                                        MouseArea {
                                            anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                            onClicked: {
                                                fanOverlay.activeCardIdx = 0
                                                fanOverlay.switchMaterial(swChip.modelData.id)
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        Item { Layout.fillHeight: true }

                        // Minimalist Editorial Action Strip (NO clunky white HTML block buttons!)
                        Column {
                            Layout.fillWidth: true; spacing: 7
                            Rectangle { width: parent.width; height: 1; color: fanOverlay.paperInnerRule }
                            RowLayout {
                                Layout.fillWidth: true; width: parent.width; spacing: 6

                                Rectangle {
                                    Layout.fillWidth: true; Layout.preferredHeight: 30; radius: 2
                                    color: replayMa.containsMouse ? fanOverlay.brass : "transparent"
                                    border.width: 1; border.color: replayMa.containsMouse ? fanOverlay.brass : fanOverlay.ink1
                                    Accessible.role: Accessible.Button; Accessible.name: "重温影片"
                                    Row {
                                        anchors.centerIn: parent; spacing: 5
                                        VectorIcon {
                                            name: "play"; size: 10
                                            color: replayMa.containsMouse ? (fanOverlay.isLightPaper ? "#faf8f3" : "#141312") : fanOverlay.ink1
                                            anchors.verticalCenter: parent.verticalCenter
                                        }
                                        Text {
                                            text: fanOverlay.liveStillTimestampSec >= 0 ? "从此帧重温" : "重温影片"
                                            color: replayMa.containsMouse ? (fanOverlay.isLightPaper ? "#faf8f3" : "#141312") : fanOverlay.ink1
                                            font.pixelSize: 11; font.weight: Font.Medium
                                            anchors.verticalCenter: parent.verticalCenter
                                        }
                                    }
                                    MouseArea {
                                        id: replayMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                        enabled: fanOverlay.hasPlayablePath
                                        onClicked: {
                                            var p = String(fanOverlay.activeData.path || "")
                                            var t = fanOverlay.editTitle || String(fanOverlay.activeData.title || "")
                                            var ts = fanOverlay.liveStillTimestampSec >= 0 ? fanOverlay.liveStillTimestampSec : 0
                                            fanOverlay.dismiss()
                                            fanOverlay.playRequested(p, ts, t, 0)
                                        }
                                    }
                                }

                                Rectangle {
                                    Layout.preferredWidth: 30; Layout.preferredHeight: 30; radius: 2
                                    color: dlMa.containsMouse ? fanOverlay.paperBgAlt : "transparent"
                                    border.width: 1; border.color: fanOverlay.paperEdge
                                    Accessible.role: Accessible.Button; Accessible.name: "下载高清票根"
                                    VectorIcon { anchors.centerIn: parent; name: "download"; size: 12; color: dlMa.containsMouse ? fanOverlay.brass : fanOverlay.ink2 }
                                    MouseArea { id: dlMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: fanOverlay.triggerCleanExport("png") }
                                }

                                Rectangle {
                                    Layout.preferredWidth: 30; Layout.preferredHeight: 30; radius: 2
                                    color: cpMa.containsMouse ? fanOverlay.paperBgAlt : "transparent"
                                    border.width: 1; border.color: fanOverlay.paperEdge
                                    Accessible.role: Accessible.Button; Accessible.name: "复制票根图片"
                                    VectorIcon { anchors.centerIn: parent; name: "copy"; size: 12; color: cpMa.containsMouse ? fanOverlay.brass : fanOverlay.ink2 }
                                    MouseArea { id: cpMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: fanOverlay.triggerCleanExport("copy") }
                                }
                            }
                        }
                    }
                }
            }

            // -----------------------------------------------------------------
            // CARD 02 (index 1): 评分与影评手记卡 (Signed Critic's Ruled Stationery)
            // -----------------------------------------------------------------
            Item {
                id: card1
                readonly property int idx: 1
                readonly property bool isLifted: fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx
                width: fanOverlay.cardW; height: fanOverlay.cardH
                x: pokerFanStage.centerX - width * 0.5 + pokerFanStage.cardOffsetX(idx)
                y: pokerFanStage.cardArcY(idx)
                z: pokerFanStage.cardZ(idx)
                rotation: pokerFanStage.cardAngle(idx)
                scale: isLifted ? 1.03 : (0.94 + 0.06 * fanOverlay.fanProgress)
                opacity: Math.min(1.0, fanOverlay.fanProgress * 1.48)

                transform: Translate {
                    y: card1.isLifted ? -18 : 0
                    Behavior on y { enabled: !Theme.reducedMotion && !fanOpenAnim.running; NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized } }
                }
                Behavior on rotation { enabled: !Theme.reducedMotion && !fanOpenAnim.running; NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized } }
                Behavior on scale { enabled: !Theme.reducedMotion && !fanOpenAnim.running; NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeOutEmphasized } }

                Rectangle {
                    anchors.fill: parent; anchors.topMargin: 10; anchors.leftMargin: 5; anchors.rightMargin: -5; anchors.bottomMargin: -10
                    radius: 5; color: fanOverlay.shadowColor
                }

                Rectangle {
                    anchors.fill: parent; radius: 5; clip: true
                    color: fanOverlay.paperBg
                    border.width: 1
                    border.color: card1.isLifted ? fanOverlay.paperHiEdge : fanOverlay.paperEdge
                    Behavior on color { ColorAnimation { duration: Theme.durBase } }

                    ShaderEffect {
                        anchors.fill: parent
                        visible: !Theme.reducedMotion && fanOverlay.open && fanOverlay.visible
                                 && card1.isLifted && card1.opacity > 0.01
                                 && card1.width > 0 && card1.height > 0
                                 && (card1.x + card1.width) > 0 && card1.x < pokerFanStage.width
                        z: 0
                        property real materialMode: fanOverlay.stockShaderMode
                        property real tiltX: card1.isLifted ? 0.15 : -0.08
                        property real tiltY: card1.isLifted ? -0.1 : 0.08
                        property real hoverAmt: card1.isLifted ? 0.72 : 0.32
                        property real pressWipe: 0.0
                        property real photoFlash: 0.0
                        property vector2d cardSize: Qt.vector2d(width, height)
                        property color accentColor: fanOverlay.brass
                        fragmentShader: "qrc:/luma/ticket_material.frag.qsb"
                    }

                    Rectangle {
                        anchors.fill: parent; anchors.margins: 6; radius: 2; z: 1
                        color: "transparent"; border.width: 1; border.color: fanOverlay.paperInnerRule
                    }

                    MouseArea {
                        anchors.fill: parent; hoverEnabled: true; z: 1
                        onEntered: fanOverlay.hoveredCardIdx = 1
                        onExited: if (fanOverlay.hoveredCardIdx === 1) fanOverlay.hoveredCardIdx = -1
                        onClicked: fanOverlay.activeCardIdx = 1
                    }

                    ColumnLayout {
                        anchors.fill: parent; anchors.margins: 16; spacing: 10; z: 3

                        // Folio Header
                        Column {
                            Layout.fillWidth: true; spacing: 6
                            Item {
                                width: parent.width; height: 14
                                Text { anchors.left: parent.left; text: "NO. 02 · 影评手记"; color: fanOverlay.ink2; font.family: Theme.fontSans; font.pixelSize: 10; font.weight: Font.Medium; font.letterSpacing: 0.8 }
                                Text {
                                    anchors.right: parent.right
                                    text: fanOverlay.editingReview ? "完成" : "编辑"
                                    color: editToggleMa.containsMouse ? fanOverlay.ink1 : fanOverlay.brass
                                    font.pixelSize: 10; font.weight: Font.DemiBold
                                    MouseArea {
                                        id: editToggleMa; anchors.fill: parent; anchors.margins: -4; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                        onClicked: {
                                            fanOverlay.activeCardIdx = 1
                                            if (fanOverlay.editingReview) {
                                                fanOverlay.editingReview = false
                                                fanOverlay.persistEdits()
                                            } else {
                                                fanOverlay.editingReview = true
                                                reviewNoteEdit.forceActiveFocus()
                                            }
                                        }
                                    }
                                }
                            }
                            Rectangle { width: parent.width; height: 1; color: fanOverlay.paperInnerRule }
                        }

                        // Film Title & Quiet Specs
                        Column {
                            Layout.fillWidth: true; spacing: 3
                            Text {
                                width: parent.width
                                text: fanOverlay.editTitle || fanOverlay.activeData.title || "未命名影片"
                                color: fanOverlay.ink1; font.family: Theme.fontSans; font.pixelSize: 15; font.weight: Font.Bold
                                elide: Text.ElideRight
                            }
                            Text {
                                width: parent.width
                                text: fanOverlay.activeData.specs || "LumaCinema Archive"
                                color: fanOverlay.ink3; font.family: Theme.fontMono; font.pixelSize: 9; elide: Text.ElideRight
                            }
                        }

                        // Sculpted 5-Star Rating Strip + Cleanly Center-Aligned Editorial Score
                        RowLayout {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 28
                            Layout.topMargin: 2
                            spacing: 6
                            activeFocusOnTab: true
                            Accessible.role: Accessible.Slider
                            Accessible.name: "观影评分：" + fanOverlay.editRating + " 星"
                            Keys.onLeftPressed: { fanOverlay.editRating = Math.max(1, fanOverlay.editRating - 1); fanOverlay.persistEdits() }
                            Keys.onRightPressed: { fanOverlay.editRating = Math.min(5, fanOverlay.editRating + 1); fanOverlay.persistEdits() }

                            Row {
                                Layout.alignment: Qt.AlignVCenter
                                spacing: 4
                                Repeater {
                                    model: 5
                                    Text {
                                        id: textObj850
                                        required property int index
                                        text: "★"
                                        font.pixelSize: 16
                                        color: (index + 1) <= fanOverlay.editRating ? fanOverlay.brass : fanOverlay.paperEdge
                                        MouseArea {
                                            anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                            onClicked: {
                                                fanOverlay.activeCardIdx = 1
                                                fanOverlay.editRating = textObj850.index + 1
                                                fanOverlay.persistEdits()
                                            }
                                        }
                                    }
                                }
                            }

                            Item { Layout.fillWidth: true }

                            Row {
                                Layout.alignment: Qt.AlignVCenter
                                spacing: 3
                                Text {
                                    text: fanOverlay.editRating + ".0"
                                    color: fanOverlay.ink1; font.family: Theme.fontSans; font.pixelSize: 16; font.weight: Font.Medium
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                                Text {
                                    text: "/ 5"
                                    color: fanOverlay.ink3; font.family: Theme.fontMono; font.pixelSize: 10
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                            }
                        }

                        // Ruled Cotton Stationery Writing Field (lines precisely synced to 24px fixed lineHeight!)
                        Item {
                            Layout.fillWidth: true; Layout.fillHeight: true

                            Repeater {
                                model: 4
                                Rectangle {
                                    required property int index
                                    x: 0; y: (index + 1) * 24 - 1
                                    width: parent.width; height: 1
                                    visible: y < parent.height - 2
                                    color: fanOverlay.paperInnerRule
                                }
                            }

                            Text {
                                visible: !fanOverlay.editingReview
                                anchors.fill: parent
                                text: (fanOverlay.editNote && fanOverlay.editNote.trim().length > 0)
                                      ? ("「" + fanOverlay.editNote.trim() + "」")
                                      : "点击右上角「编辑」，写下这一场放映的手记。"
                                color: (fanOverlay.editNote && fanOverlay.editNote.trim().length > 0) ? fanOverlay.ink1 : fanOverlay.ink3
                                font.family: Theme.fontSans; font.pixelSize: 12
                                lineHeightMode: Text.FixedHeight; lineHeight: 24
                                wrapMode: Text.Wrap; elide: Text.ElideRight; maximumLineCount: 4
                            }

                            Rectangle {
                                visible: fanOverlay.editingReview
                                anchors.fill: parent; radius: 2
                                color: fanOverlay.paperBgAlt; border.width: 1; border.color: fanOverlay.brass
                                TextEdit {
                                    id: reviewNoteEdit
                                    anchors.fill: parent; anchors.margins: 7
                                    text: fanOverlay.editNote; color: fanOverlay.ink1; font.pixelSize: 12
                                    wrapMode: TextEdit.Wrap; clip: true
                                    Accessible.role: Accessible.EditableText; Accessible.name: "观影短评"
                                    activeFocusOnTab: true
                                    onTextChanged: fanOverlay.editNote = text
                                }
                            }
                        }

                        // Crisp GPU-Native 32-Slice Film Color DNA Footer (zero Canvas smear or rotated aliasing!)
                        Rectangle {
                            Layout.fillWidth: true; Layout.preferredHeight: 16; radius: 2
                            color: fanOverlay.paperBgAlt; border.width: 1; border.color: fanOverlay.paperEdge
                            clip: true
                            Item {
                                id: reviewBarcodeTrack
                                anchors.fill: parent; anchors.margins: 2
                                Repeater {
                                    model: fanOverlay.barcodeSamples
                                    Rectangle {
                                        required property int index
                                        required property string modelData
                                        readonly property int total: Math.max(1, fanOverlay.barcodeSamples.length)
                                        readonly property real x0: Math.round(index * reviewBarcodeTrack.width / total)
                                        readonly property real x1: Math.round((index + 1) * reviewBarcodeTrack.width / total)
                                        x: x0
                                        y: 0
                                        width: Math.max(1, x1 - x0)
                                        height: reviewBarcodeTrack.height
                                        color: modelData
                                        antialiasing: false
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // -----------------------------------------------------------------
            // CARD 03 (index 2): 黑胶原声卡 (Precision Turntable + Circular Still Label)
            // -----------------------------------------------------------------
            Item {
                id: card2
                readonly property int idx: 2
                readonly property bool isLifted: fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx
                width: fanOverlay.cardW; height: fanOverlay.cardH
                x: pokerFanStage.centerX - width * 0.5 + pokerFanStage.cardOffsetX(idx)
                y: pokerFanStage.cardArcY(idx)
                z: pokerFanStage.cardZ(idx)
                rotation: pokerFanStage.cardAngle(idx)
                scale: isLifted ? 1.03 : (0.94 + 0.06 * fanOverlay.fanProgress)
                opacity: Math.min(1.0, fanOverlay.fanProgress * 1.42)

                transform: Translate {
                    y: card2.isLifted ? -18 : 0
                    Behavior on y { enabled: !Theme.reducedMotion && !fanOpenAnim.running; NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized } }
                }
                Behavior on rotation { enabled: !Theme.reducedMotion && !fanOpenAnim.running; NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized } }
                Behavior on scale { enabled: !Theme.reducedMotion && !fanOpenAnim.running; NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeOutEmphasized } }

                Rectangle {
                    anchors.fill: parent; anchors.topMargin: 10; anchors.leftMargin: 5; anchors.rightMargin: -5; anchors.bottomMargin: -10
                    radius: 5; color: fanOverlay.shadowColor
                }

                Rectangle {
                    anchors.fill: parent; radius: 5; clip: true
                    color: fanOverlay.paperBg
                    border.width: 1
                    border.color: (fanOverlay.vinylPlaying || card2.isLifted) ? fanOverlay.paperHiEdge : fanOverlay.paperEdge
                    Behavior on color { ColorAnimation { duration: Theme.durBase } }

                    ShaderEffect {
                        anchors.fill: parent
                        visible: !Theme.reducedMotion && fanOverlay.open && fanOverlay.visible
                                 && card2.isLifted && card2.opacity > 0.01
                                 && card2.width > 0 && card2.height > 0
                                 && (card2.x + card2.width) > 0 && card2.x < pokerFanStage.width
                        z: 0
                        property real materialMode: fanOverlay.stockShaderMode
                        property real tiltX: card2.isLifted ? -0.15 : 0.08
                        property real tiltY: card2.isLifted ? -0.1 : 0.08
                        property real hoverAmt: card2.isLifted ? 0.72 : 0.32
                        property real pressWipe: 0.0
                        property real photoFlash: 0.0
                        property vector2d cardSize: Qt.vector2d(width, height)
                        property color accentColor: fanOverlay.brass
                        fragmentShader: "qrc:/luma/ticket_material.frag.qsb"
                    }

                    Rectangle {
                        anchors.fill: parent; anchors.margins: 6; radius: 2; z: 1
                        color: "transparent"; border.width: 1; border.color: fanOverlay.paperInnerRule
                    }

                    MouseArea {
                        anchors.fill: parent; hoverEnabled: true; z: 1
                        onEntered: fanOverlay.hoveredCardIdx = 2
                        onExited: if (fanOverlay.hoveredCardIdx === 2) fanOverlay.hoveredCardIdx = -1
                        onClicked: fanOverlay.activeCardIdx = 2
                    }

                    ColumnLayout {
                        anchors.fill: parent; anchors.margins: 16; spacing: 9; z: 3

                        // Folio Header
                        Column {
                            Layout.fillWidth: true; spacing: 6
                            Item {
                                width: parent.width; height: 14
                                Text { anchors.left: parent.left; text: "NO. 03 · 黑胶原声"; color: fanOverlay.ink2; font.family: Theme.fontSans; font.pixelSize: 10; font.weight: Font.Medium; font.letterSpacing: 0.8 }
                                Row {
                                    anchors.right: parent.right; spacing: 5
                                    Rectangle {
                                        width: 5; height: 5; radius: 2.5; anchors.verticalCenter: parent.verticalCenter
                                        color: fanOverlay.vinylPlaying ? fanOverlay.brass : fanOverlay.paperEdge
                                    }
                                    Text {
                                        text: (Hub.extractingTicketAudio && fanOverlay.lastAudioMode === "vinyl")
                                              ? "采音中" : (fanOverlay.vinylPlaying ? "33 RPM" : "OST")
                                        color: fanOverlay.vinylPlaying ? fanOverlay.brass : fanOverlay.ink3
                                        font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.DemiBold
                                    }
                                }
                            }
                            Rectangle { width: parent.width; height: 1; color: fanOverlay.paperInnerRule }
                        }

                        // Precision Recessed Platter + Real Specular-Cone Vinyl + Brass Tonearm
                        Item {
                            id: vinylStage
                            Layout.fillWidth: true; Layout.fillHeight: true
                            readonly property real discSize: Math.min(width - 14, height - 10)

                            // Recessed platter well & live RMS breathing aura ring (native Qt Quick primitives)
                            Item {
                                id: vinylRing
                                anchors.centerIn: parent
                                width: vinylStage.discSize + 14; height: width
                                readonly property real energy: fanOverlay.vinylPlaying ? TicketAudio.energyLevel : 0.0

                                Rectangle {
                                    anchors.centerIn: parent
                                    width: Math.max(0, vinylStage.discSize + 11)
                                    height: width
                                    radius: width * 0.5
                                    color: fanOverlay.isLightPaper
                                           ? Qt.rgba(24 / 255, 23 / 255, 20 / 255, 0.06)
                                           : Qt.rgba(8 / 255, 8 / 255, 7 / 255, 0.55)
                                }

                                Rectangle {
                                    anchors.centerIn: parent
                                    readonly property real ringStroke: 1.0 + vinylRing.energy * 1.6
                                    width: Math.max(0, vinylStage.discSize + 7 + ringStroke)
                                    height: width
                                    radius: width * 0.5
                                    color: "transparent"
                                    border.width: ringStroke
                                    border.color: fanOverlay.vinylPlaying
                                                  ? Qt.rgba(200 / 255, 165 / 255, 102 / 255, 0.40 + vinylRing.energy * 0.55)
                                                  : (fanOverlay.isLightPaper
                                                     ? Qt.rgba(150 / 255, 109 / 255, 50 / 255, 0.28)
                                                     : Qt.rgba(200 / 255, 165 / 255, 102 / 255, 0.22))
                                }
                            }

                            // Rotating Pressed Black Vinyl Disc
                            Item {
                                id: vinylDisc
                                anchors.centerIn: parent
                                width: vinylStage.discSize; height: width
                                rotation: fanOverlay.vinylSpinDeg

                                Canvas {
                                    anchors.fill: parent
                                    onWidthChanged: requestPaint()
                                    onPaint: {
                                        var ctx = getContext("2d")
                                        ctx.clearRect(0, 0, width, height)
                                        var cx = width * 0.5, cy = height * 0.5, r = width * 0.5 - 1

                                        // Deep obsidian lacquer disc
                                        ctx.beginPath(); ctx.arc(cx, cy, r, 0, Math.PI * 2)
                                        ctx.fillStyle = "#101010"; ctx.fill()

                                        // Realistic dual opposite studio light specular reflection cones across vinyl!
                                        ctx.save()
                                        ctx.beginPath(); ctx.arc(cx, cy, r, 0, Math.PI * 2); ctx.clip()
                                        for (let k = 0; k < 2; ++k) {
                                            let a0 = (k === 0 ? -0.95 : 2.19)
                                            ctx.beginPath()
                                            ctx.moveTo(cx, cy)
                                            ctx.arc(cx, cy, r, a0 - 0.34, a0 + 0.34)
                                            ctx.closePath()
                                            let cg = ctx.createRadialGradient(cx, cy, r * 0.25, cx, cy, r)
                                            cg.addColorStop(0.0, "rgba(255,248,232,0.02)")
                                            cg.addColorStop(0.55, "rgba(255,248,232,0.14)")
                                            cg.addColorStop(1.0, "rgba(255,248,232,0.04)")
                                            ctx.fillStyle = cg; ctx.fill()
                                        }
                                        ctx.restore()

                                        // Fine micro-grooves + lead-out band
                                        for (let gr = r * 0.43; gr < r * 0.95; gr += 3.6) {
                                            ctx.beginPath(); ctx.arc(cx, cy, gr, 0, Math.PI * 2)
                                            ctx.strokeStyle = (Math.abs(gr - r * 0.68) < 2.2) ? "rgba(255,255,255,0.13)" : "rgba(255,255,255,0.065)"
                                            ctx.lineWidth = 0.65; ctx.stroke()
                                        }
                                        ctx.beginPath(); ctx.arc(cx, cy, r, 0, Math.PI * 2)
                                        ctx.strokeStyle = "rgba(200,165,102,0.34)"; ctx.lineWidth = 1.0; ctx.stroke()
                                    }
                                }

                                // True Circular Film-Still Center Record Label
                                RoundedImage {
                                    anchors.centerIn: parent
                                    width: Math.round(parent.width * 0.40); height: width
                                    radius: width * 0.5
                                    source: fanOverlay.stillUrl
                                    maxDecodeWidth: 160
                                }
                                Rectangle {
                                    anchors.centerIn: parent
                                    width: Math.round(parent.width * 0.40); height: width; radius: width * 0.5
                                    color: "transparent"; border.width: 1.5; border.color: "#d4b57c"
                                }
                                // Brushed brass spindle hub
                                Rectangle {
                                    anchors.centerIn: parent
                                    width: 8; height: 8; radius: 4
                                    color: "#c8a566"; border.width: 1.5; border.color: "#141312"
                                }
                            }

                            // Sculpted Brass Precision Tonearm
                            Item {
                                anchors.top: parent.top; anchors.right: parent.right
                                anchors.topMargin: 2; anchors.rightMargin: 6
                                width: 16; height: Math.round(vinylStage.discSize * 0.60)
                                transformOrigin: Item.Top
                                rotation: fanOverlay.vinylPlaying ? 26 : 5
                                Behavior on rotation { enabled: !Theme.reducedMotion; NumberAnimation { duration: 360; easing.type: Easing.OutCubic } }

                                Rectangle { anchors.horizontalCenter: parent.horizontalCenter; y: 0; width: 14; height: 14; radius: 7; color: fanOverlay.paperBgAlt; border.width: 1.5; border.color: fanOverlay.brass }
                                Rectangle { anchors.horizontalCenter: parent.horizontalCenter; y: 4; width: 6; height: 6; radius: 3; color: fanOverlay.brass }
                                Rectangle { anchors.horizontalCenter: parent.horizontalCenter; y: 12; width: 1.8; height: parent.height - 20; color: fanOverlay.brass }
                                Rectangle { anchors.horizontalCenter: parent.horizontalCenter; y: parent.height - 10; width: 7; height: 10; radius: 1; color: fanOverlay.ink1 }
                            }

                            MouseArea {
                                anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                enabled: fanOverlay.hasPlayablePath && !Hub.extractingTicketAudio
                                onClicked: {
                                    fanOverlay.activeCardIdx = 2
                                    fanOverlay.triggerAudio("vinyl")
                                }
                            }
                        }

                        // Minimalist Scrub Rule + Tactile Ink Trigger
                        Column {
                            Layout.fillWidth: true; spacing: 7
                            Rectangle {
                                width: parent.width; height: 1.5; color: fanOverlay.paperInnerRule
                                Rectangle {
                                    height: parent.height; color: fanOverlay.brass
                                    width: parent.width * ((fanOverlay.isThisAudio && fanOverlay.lastAudioMode === "vinyl" && TicketAudio.durationSec > 0)
                                                           ? Math.max(0.0, Math.min(1.0, TicketAudio.positionSec / TicketAudio.durationSec)) : 0.0)
                                }
                            }
                            Rectangle {
                                width: parent.width; height: 30; radius: 2
                                color: (vBtnMa.containsMouse || fanOverlay.vinylPlaying) ? fanOverlay.brass : "transparent"
                                border.width: 1; border.color: (vBtnMa.containsMouse || fanOverlay.vinylPlaying) ? fanOverlay.brass : fanOverlay.paperEdge
                                Accessible.role: Accessible.Button; Accessible.name: "播放或暂停影片原声音乐"
                                Row {
                                    anchors.centerIn: parent; spacing: 6
                                    VectorIcon {
                                        name: fanOverlay.vinylPlaying ? "pause" : "play"; size: 10
                                        color: (vBtnMa.containsMouse || fanOverlay.vinylPlaying) ? (fanOverlay.isLightPaper ? "#faf8f3" : "#141312") : fanOverlay.ink1
                                        anchors.verticalCenter: parent.verticalCenter
                                    }
                                    Text {
                                        text: fanOverlay.vinylPlaying
                                              ? ("暂停原声 · " + Theme.formatTime(TicketAudio.positionSec))
                                              : "点击唱片播放原声"
                                        color: (vBtnMa.containsMouse || fanOverlay.vinylPlaying) ? (fanOverlay.isLightPaper ? "#faf8f3" : "#141312") : fanOverlay.ink1
                                        font.pixelSize: 11; font.weight: Font.Medium
                                        anchors.verticalCenter: parent.verticalCenter
                                    }
                                }
                                MouseArea {
                                    id: vBtnMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    enabled: fanOverlay.hasPlayablePath && !Hub.extractingTicketAudio
                                    onClicked: {
                                        fanOverlay.activeCardIdx = 2
                                        fanOverlay.triggerAudio("vinyl")
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // -----------------------------------------------------------------
            // CARD 04 (index 3): 随机影声卡 (Studio Graduated dB Acoustic Monitor)
            // -----------------------------------------------------------------
            Item {
                id: card3
                readonly property int idx: 3
                readonly property bool isLifted: fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx
                width: fanOverlay.cardW; height: fanOverlay.cardH
                x: pokerFanStage.centerX - width * 0.5 + pokerFanStage.cardOffsetX(idx)
                y: pokerFanStage.cardArcY(idx)
                z: pokerFanStage.cardZ(idx)
                rotation: pokerFanStage.cardAngle(idx)
                scale: isLifted ? 1.03 : (0.94 + 0.06 * fanOverlay.fanProgress)
                opacity: Math.min(1.0, fanOverlay.fanProgress * 1.36)

                transform: Translate {
                    y: card3.isLifted ? -18 : 0
                    Behavior on y { enabled: !Theme.reducedMotion && !fanOpenAnim.running; NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized } }
                }
                Behavior on rotation { enabled: !Theme.reducedMotion && !fanOpenAnim.running; NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized } }
                Behavior on scale { enabled: !Theme.reducedMotion && !fanOpenAnim.running; NumberAnimation { duration: Theme.durBase; easing.type: Theme.easeOutEmphasized } }

                Rectangle {
                    anchors.fill: parent; anchors.topMargin: 10; anchors.leftMargin: 5; anchors.rightMargin: -5; anchors.bottomMargin: -10
                    radius: 5; color: fanOverlay.shadowColor
                }

                Rectangle {
                    anchors.fill: parent; radius: 5; clip: true
                    color: fanOverlay.paperBg
                    border.width: 1
                    border.color: (fanOverlay.randomPlaying || card3.isLifted) ? fanOverlay.paperHiEdge : fanOverlay.paperEdge
                    Behavior on color { ColorAnimation { duration: Theme.durBase } }

                    ShaderEffect {
                        anchors.fill: parent
                        visible: !Theme.reducedMotion && fanOverlay.open && fanOverlay.visible
                                 && card3.isLifted && card3.opacity > 0.01
                                 && card3.width > 0 && card3.height > 0
                                 && (card3.x + card3.width) > 0 && card3.x < pokerFanStage.width
                        z: 0
                        property real materialMode: fanOverlay.stockShaderMode
                        property real tiltX: card3.isLifted ? -0.25 : 0.2
                        property real tiltY: card3.isLifted ? -0.15 : 0.1
                        property real hoverAmt: card3.isLifted ? 0.72 : 0.32
                        property real pressWipe: 0.0
                        property real photoFlash: 0.0
                        property vector2d cardSize: Qt.vector2d(width, height)
                        property color accentColor: fanOverlay.brass
                        fragmentShader: "qrc:/luma/ticket_material.frag.qsb"
                    }

                    Rectangle {
                        anchors.fill: parent; anchors.margins: 6; radius: 2; z: 1
                        color: "transparent"; border.width: 1; border.color: fanOverlay.paperInnerRule
                    }

                    MouseArea {
                        anchors.fill: parent; hoverEnabled: true; z: 1
                        onEntered: fanOverlay.hoveredCardIdx = 3
                        onExited: if (fanOverlay.hoveredCardIdx === 3) fanOverlay.hoveredCardIdx = -1
                        onClicked: fanOverlay.activeCardIdx = 3
                    }

                    ColumnLayout {
                        anchors.fill: parent; anchors.margins: 16; spacing: 9; z: 3

                        // Folio Header
                        Column {
                            Layout.fillWidth: true; spacing: 6
                            Item {
                                width: parent.width; height: 14
                                Text { anchors.left: parent.left; text: "NO. 04 · 随机影声"; color: fanOverlay.ink2; font.family: Theme.fontSans; font.pixelSize: 10; font.weight: Font.Medium; font.letterSpacing: 0.8 }
                                Text {
                                    anchors.right: parent.right
                                    text: (fanOverlay.isThisAudio && fanOverlay.lastAudioMode === "random")
                                          ? ("TC " + Theme.formatTime(TicketAudio.clipTimestampSec))
                                          : "20s CLIP"
                                    color: fanOverlay.randomPlaying ? fanOverlay.brass : fanOverlay.ink3
                                    font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.DemiBold
                                }
                            }
                            Rectangle { width: parent.width; height: 1; color: fanOverlay.paperInnerRule }
                        }

                        // Graduated Studio Acoustic Oscilloscope Bay
                        Rectangle {
                            Layout.fillWidth: true; Layout.fillHeight: true; radius: 2
                            color: fanOverlay.paperBgAlt
                            border.width: 1; border.color: fanOverlay.paperEdge
                            clip: true

                            // Native GPU-batched 16-Band Studio Level Needles + Peak Caps (zero Canvas repaints)
                            Item {
                                id: randomEchoMeter
                                anchors.fill: parent; anchors.margins: 10; anchors.bottomMargin: 24
                                readonly property bool dark: !fanOverlay.isLightPaper
                                readonly property var activeBands: (fanOverlay.randomPlaying && TicketAudio.spectrumBands && TicketAudio.spectrumBands.length >= 16)
                                                                   ? TicketAudio.spectrumBands : []
                                readonly property color capColor: dark
                                                                  ? Qt.rgba(200 / 255, 165 / 255, 102 / 255, 0.85)
                                                                  : Qt.rgba(150 / 255, 109 / 255, 50 / 255, 0.85)

                                // Precision dB horizontal calibration grid (-6 / 0 / -6)
                                Rectangle {
                                    x: 0; y: Math.round(parent.height * 0.25)
                                    width: parent.width; height: 1
                                    color: randomEchoMeter.dark
                                           ? Qt.rgba(242 / 255, 237 / 255, 228 / 255, 0.08)
                                           : Qt.rgba(24 / 255, 23 / 255, 20 / 255, 0.08)
                                }
                                Rectangle {
                                    x: 0; y: Math.round(parent.height * 0.75)
                                    width: parent.width; height: 1
                                    color: randomEchoMeter.dark
                                           ? Qt.rgba(242 / 255, 237 / 255, 228 / 255, 0.08)
                                           : Qt.rgba(24 / 255, 23 / 255, 20 / 255, 0.08)
                                }
                                Rectangle {
                                    x: 0; y: Math.round(parent.height * 0.5)
                                    width: parent.width; height: 1
                                    color: randomEchoMeter.dark
                                           ? Qt.rgba(200 / 255, 165 / 255, 102 / 255, 0.28)
                                           : Qt.rgba(150 / 255, 109 / 255, 50 / 255, 0.28)
                                }

                                // 16-Band Symmetric Studio Level Needles + Peak Caps
                                Repeater {
                                    model: 16
                                    Item {
                                        id: bandCol
                                        required property int index
                                        readonly property real step: randomEchoMeter.width / 16.0
                                        readonly property real idleLevel: 0.16 + 0.22 * Math.abs(Math.sin(index * 0.58 + 0.5)) * (1.0 - Math.abs(index - 7.5) / 10.5)
                                        readonly property real level: (randomEchoMeter.activeBands.length > index)
                                                                      ? Number(randomEchoMeter.activeBands[index])
                                                                      : idleLevel
                                        readonly property real barH: Math.max(6, level * (randomEchoMeter.height * 0.82))
                                        readonly property bool isBrass: (index % 3 === 1) || (level > 0.65)
                                        readonly property real barTop: (randomEchoMeter.height - barH) * 0.5

                                        x: Math.round(index * step + step * 0.30)
                                        y: 0
                                        width: Math.max(2, Math.round(step * 0.38))
                                        height: randomEchoMeter.height

                                        Rectangle {
                                            x: 0
                                            y: bandCol.barTop
                                            width: bandCol.width
                                            height: bandCol.barH
                                            color: fanOverlay.randomPlaying
                                                   ? (bandCol.isBrass ? "#c8a566" : (randomEchoMeter.dark ? "#e8e2d6" : "#262420"))
                                                   : (bandCol.isBrass
                                                      ? (randomEchoMeter.dark ? Qt.rgba(200 / 255, 165 / 255, 102 / 255, 0.62) : Qt.rgba(150 / 255, 109 / 255, 50 / 255, 0.58))
                                                      : (randomEchoMeter.dark ? Qt.rgba(242 / 255, 237 / 255, 228 / 255, 0.28) : Qt.rgba(24 / 255, 23 / 255, 20 / 255, 0.22)))
                                        }

                                        // Delicate peak cap dots at top & bottom of each needle
                                        Rectangle {
                                            x: 0
                                            y: bandCol.barTop - 3
                                            width: bandCol.width
                                            height: 1.5
                                            color: randomEchoMeter.capColor
                                        }
                                        Rectangle {
                                            x: 0
                                            y: bandCol.barTop + bandCol.barH + 1.5
                                            width: bandCol.width
                                            height: 1.5
                                            color: randomEchoMeter.capColor
                                        }
                                    }
                                }
                            }

                            // Micro dB scale label top-left
                            Text {
                                anchors.top: parent.top; anchors.left: parent.left; anchors.margins: 6
                                text: "0 dB"
                                color: fanOverlay.ink3; font.family: Theme.fontMono; font.pixelSize: 8
                            }

                            // Bottom Acoustic Timecode Caption
                            Text {
                                anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                                anchors.margins: 7; horizontalAlignment: Text.AlignHCenter
                                text: (Hub.extractingTicketAudio && fanOverlay.lastAudioMode === "random")
                                      ? "正在定位随机音轨…"
                                      : (fanOverlay.randomPlaying
                                         ? (Theme.formatTime(TicketAudio.clipTimestampSec) + " · " + Theme.formatTime(TicketAudio.positionSec) + " / " + Theme.formatTime(TicketAudio.durationSec))
                                         : "点击随机抽取影片 20 秒原声")
                                color: fanOverlay.ink2; font.family: Theme.fontMono; font.pixelSize: 9; elide: Text.ElideRight
                            }

                            MouseArea {
                                anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                enabled: fanOverlay.hasPlayablePath && !Hub.extractingTicketAudio
                                onClicked: {
                                    fanOverlay.activeCardIdx = 3
                                    fanOverlay.triggerAudio("random")
                                }
                            }
                        }

                        // Minimalist Tactile Trigger Row
                        Column {
                            Layout.fillWidth: true; spacing: 7
                            Rectangle { width: parent.width; height: 1; color: fanOverlay.paperInnerRule }
                            RowLayout {
                                Layout.fillWidth: true; width: parent.width; spacing: 6
                                Rectangle {
                                    Layout.fillWidth: true; Layout.preferredHeight: 30; radius: 2
                                    color: rBtnMa.containsMouse ? fanOverlay.brass : "transparent"
                                    border.width: 1; border.color: rBtnMa.containsMouse ? fanOverlay.brass : fanOverlay.ink1
                                    Accessible.role: Accessible.Button; Accessible.name: "随机抽取影片声音片段"
                                    Row {
                                        anchors.centerIn: parent; spacing: 6
                                        VectorIcon {
                                            name: "shuffle"; size: 11
                                            color: rBtnMa.containsMouse ? (fanOverlay.isLightPaper ? "#faf8f3" : "#141312") : fanOverlay.ink1
                                            anchors.verticalCenter: parent.verticalCenter
                                        }
                                        Text {
                                            text: fanOverlay.randomPlaying ? "换一段声景" : "随机播放声音"
                                            color: rBtnMa.containsMouse ? (fanOverlay.isLightPaper ? "#faf8f3" : "#141312") : fanOverlay.ink1
                                            font.pixelSize: 11; font.weight: Font.Medium
                                            anchors.verticalCenter: parent.verticalCenter
                                        }
                                    }
                                    MouseArea {
                                        id: rBtnMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                        enabled: fanOverlay.hasPlayablePath && !Hub.extractingTicketAudio
                                        onClicked: {
                                            fanOverlay.activeCardIdx = 3
                                            fanOverlay.triggerAudio("random")
                                        }
                                    }
                                }
                                Rectangle {
                                    visible: fanOverlay.isThisAudio && fanOverlay.lastAudioMode === "random"
                                    Layout.preferredWidth: 30; Layout.preferredHeight: 30; radius: 2
                                    color: "transparent"; border.width: 1; border.color: fanOverlay.paperEdge
                                    Accessible.role: Accessible.Button; Accessible.name: TicketAudio.playing ? "暂停随机声音" : "继续随机声音"
                                    VectorIcon { anchors.centerIn: parent; name: TicketAudio.playing ? "pause" : "play"; size: 11; color: fanOverlay.ink1 }
                                    MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: TicketAudio.togglePlay() }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Subtle bottom hairline progress visible ONLY while left-swiping from popped ticket into its film's storyboards
    Item {
        z: 60
        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
        height: 2
        readonly property real commitDist: Math.max(96, Math.min(168, Math.round(fanOverlay.width * 0.16)))
        readonly property real ratio: Math.max(0.0, Math.min(1.0, (-fanOverlay.leftSwipeDx) / commitDist))
        visible: fanOverlay.leftSwiping && ratio > 0.05
        Rectangle { anchors.fill: parent; color: Theme.darkMode ? "#26ffffff" : "#18080a08" }
        Rectangle {
            anchors.top: parent.top; anchors.bottom: parent.bottom; anchors.right: parent.right
            width: Math.round(parent.width * parent.ratio)
            color: parent.ratio >= 0.99 ? fanOverlay.brass : fanOverlay.ink1
        }
    }
}
