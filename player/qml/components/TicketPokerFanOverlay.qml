import QtQuick
import QtQuick.Layouts

// LumaCinema v0.7 — Ticket Extraction + Uniform-Size Poker-Card Fan Overlay
// Triggered when clicking a RhineLab 3D archive slab (or ACCESS FILE / Enter):
//   1. The forged 6-material physical ticket pops out cleanly at top-center (revealing the movie still)
//   2. Four strictly UNIFORM-SIZE collector cards fan out below in a curved poker-hand arc:
//      - Card 01: Movie Still + Replay / Jump-to-Frame / Download 2x PNG / Live 6-Material Switch
//      - Card 02: Rating (keyboard-accessible 1..5 stars) + Inline Editable Review Note + 96-Slice Barcode
//      - Card 03: Rotating Vinyl Record Player (film still label + brass tonearm + real RMS soundtrack playback)
//      - Card 04: Random Film Sound Echo (real 16-band RMS acoustic matrix + click to draw random film audio)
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
    property real fanProgress: 0.0      // 0 = stacked behind ticket, 1 = full poker fan spread
    property int activeCardIdx: -1      // -1 = natural fan, 0..3 = lifted/focused card
    property int hoveredCardIdx: -1
    property bool editingReview: false

    // Live editable ticket fields
    property string liveMaterial: "classic"
    property string liveStillPath: ""
    property double liveStillTimestampSec: -1.0
    property string editTitle: ""
    property string editNote: ""
    property int editRating: 5
    property real pressWipeAmt: 0.0
    property bool exportingClean: false
    property string pendingExportAction: ""

    // Audio visual state (distinguishes Card 03 Vinyl OST vs Card 04 Random Echo!)
    property string lastAudioMode: "vinyl" // "vinyl" | "random"
    property real vinylSpinDeg: 0.0
    property real vizPhase: 0.0
    property var currentWaveform: []

    signal playRequested(string path, double resumeSec, string title, int sourceId)
    signal deleteRequested(int id, string title)
    signal dismissed()

    readonly property var activeData: ticketData || ({})
    readonly property int ticketId: Number(activeData.id || 0)
    readonly property var barcodeList: activeData.barcode || []
    readonly property string stillUrl: liveStillPath.length > 0 ? ("file://" + liveStillPath) : ""
    readonly property bool hasPlayablePath: !!(activeData.path && String(activeData.path).length > 0)
    readonly property bool isThisAudio: ticketAudio.hasClip && ticketAudio.sourceTicketId === ticketId
    readonly property bool vinylPlaying: isThisAudio && ticketAudio.playing && lastAudioMode === "vinyl"
    readonly property bool randomPlaying: isThisAudio && ticketAudio.playing && lastAudioMode === "random"

    // Strict RhineLab Light/Dark surface tokens (matching LBEILC/RhineLabUI theme.css)
    readonly property color veilColor:     Theme.darkMode ? "#f211181b" : "#f2e8e5e1"
    readonly property color cardBg:        Theme.darkMode ? "#161f24" : "#f4f2ed"
    readonly property color cardBgRaised:  Theme.darkMode ? "#1b262c" : "#faf9f5"
    readonly property color cardBorder:    Theme.darkMode ? "#536166" : "#bdb8ad"
    readonly property color cardBorderHi:  Theme.darkMode ? "#c5a16b" : "#080a08"
    readonly property color ink1:          Theme.darkMode ? "#e0e3dc" : "#080a08"
    readonly property color ink2:          Theme.darkMode ? "#a6b0b1" : "#626059"
    readonly property color ink3:          Theme.darkMode ? "#6d787b" : "#888379"
    readonly property color accentInk:     Theme.darkMode ? "#c5a16b" : "#8f6734"

    // STRICT UNIFORM DIMENSIONS FOR ALL 4 POKER CARDS (clear spacing so zero controls get covered!)
    readonly property real cardW: Math.min(242, Math.max(192, Math.floor((fanOverlay.width - 120) / 4.35)))
    readonly property real cardH: Math.min(324, Math.max(252, Math.round(cardW * 1.34)))
    readonly property real spreadStep: Math.min(cardW * 1.05, (fanOverlay.width - cardW - 56) / 3.0)

    readonly property var materialCatalog: [
        { id: "classic", name: "IMAX 箔金",  swatch: "#11131a", rim: "#d5a348" },
        { id: "swiss",   name: "棉纸压纹",   swatch: "#f6f3eb", rim: "#be123c" },
        { id: "film",    name: "35mm 胶片",  swatch: "#0b0f19", rim: "#f59e0b" },
        { id: "hanken",  name: "映画半券",   swatch: "#f4efe2", rim: "#b91c1c" },
        { id: "holo",    name: "全息镭射",   swatch: "#0e1426", rim: "#38bdf8" },
        { id: "velvet",  name: "暗银丝绒",   swatch: "#13151b", rim: "#cbd5e1" }
    ]

    function present(data, serial) {
        ticketData = data || ({})
        serialIndex = serial || 1
        var m = String(activeData.materialTheme || "classic")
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
        open = false
        dismissed()
    }

    function applyMaterial(matId) {
        if (liveMaterial === matId) return
        liveMaterial = matId
        if (!Theme.reducedMotion) reEmbossAnim.restart()
        if (ticketId > 0) hub.updateTicket(ticketId, { materialTheme: matId })
    }

    function saveReviewEdits() {
        editingReview = false
        if (ticketId <= 0) return
        hub.updateTicket(ticketId, {
            title: editTitle.trim() || activeData.title || "观影票根",
            note: editNote.trim(),
            rating: editRating
        })
    }

    function triggerAudio(mode) {
        if (!hasPlayablePath) return
        if (mode === "vinyl" && isThisAudio && lastAudioMode === "vinyl") {
            ticketAudio.togglePlay()
            return
        }
        lastAudioMode = mode
        ticketAudio.setLoading(true)
        var isRandom = (mode === "random")
        var ts = isRandom ? -1.0 : (liveStillTimestampSec >= 0 ? liveStillTimestampSec : -1.0)
        hub.extractTicketAudioClip(ticketId, String(activeData.path), editTitle || String(activeData.title || ""), ts, isRandom, 20.0)
    }

    function triggerTicketExport(action) {
        exportingClean = true
        pendingExportAction = action
        exportDelay.restart()
        exportSafety.restart()
    }

    NumberAnimation {
        id: fanOpenAnim
        target: fanOverlay
        property: "fanProgress"
        from: 0.0; to: 1.0
        duration: 460
        easing.type: Easing.OutExpo
    }

    SequentialAnimation {
        id: reEmbossAnim
        NumberAnimation { target: fanOverlay; property: "pressWipeAmt"; from: 0.02; to: 0.98; duration: 460; easing.type: Easing.OutCubic }
        ScriptAction { script: fanOverlay.pressWipeAmt = 0.0 }
    }

    Timer {
        id: exportDelay
        interval: 36; repeat: false
        onTriggered: {
            if (fanOverlay.pendingExportAction === "copy") desktop.copyItemImage(poppedTicketCard)
            else if (fanOverlay.pendingExportAction === "png") desktop.exportItemToPng(poppedTicketCard, fanOverlay.editTitle || "ticket", false)
            fanOverlay.pendingExportAction = ""
        }
    }
    Timer { id: exportSafety; interval: 1500; repeat: false; onTriggered: fanOverlay.exportingClean = false }

    Connections {
        target: desktop
        function onItemGrabFinished() {
            if (fanOverlay.exportingClean) {
                exportSafety.stop()
                fanOverlay.exportingClean = false
            }
        }
    }

    Connections {
        target: hub
        function onTicketAudioClipReady(ok, tid, title, audioPath, timestampSec, clipDurationSec, waveform, errorMsg) {
            if (!fanOverlay.open || tid !== fanOverlay.ticketId) return
            ticketAudio.setLoading(false)
            if (ok && audioPath && audioPath.length > 0) {
                fanOverlay.currentWaveform = waveform || []
                ticketAudio.playClip(tid, title, audioPath, timestampSec, fanOverlay.currentWaveform)
            }
        }
    }

    // 30fps visualizer & vinyl platter spin ONLY when playing audio inside this overlay!
    Timer {
        id: audioAnimTimer
        interval: 33
        running: fanOverlay.open && fanOverlay.isThisAudio && ticketAudio.playing && !Theme.reducedMotion
        repeat: true
        onTriggered: {
            if (fanOverlay.vinylPlaying) fanOverlay.vinylSpinDeg = (fanOverlay.vinylSpinDeg + 1.65) % 360.0
            fanOverlay.vizPhase += 0.06 + ticketAudio.energyLevel * 0.07
            vinylRingCanvas.requestPaint()
            randomEchoCanvas.requestPaint()
        }
    }

    // =========================================================================
    // RHINELAB ATMOSPHERIC VEIL (click outside returns cleanly to 3D archive)
    // =========================================================================
    Rectangle {
        anchors.fill: parent
        color: fanOverlay.veilColor
        MouseArea {
            anchors.fill: parent
            onClicked: {
                if (fanOverlay.editingReview) fanOverlay.saveReviewEdits()
                else fanOverlay.dismiss()
            }
        }
    }

    // Top Header Bar (exact RhineLab flat borderless back-button + delete action)
    Item {
        z: 50
        anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
        anchors.topMargin: 60; anchors.leftMargin: 32; anchors.rightMargin: 32
        height: 36

        // Exact RhineLab .back-button
        Row {
            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
            spacing: 14
            Text {
                text: "←"
                color: backMa.containsMouse ? fanOverlay.accentInk : fanOverlay.ink1
                font.pixelSize: 18
                anchors.verticalCenter: parent.verticalCenter
            }
            Text {
                text: "返回档案阵列"
                color: backMa.containsMouse ? fanOverlay.accentInk : fanOverlay.ink1
                font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.Medium; font.letterSpacing: 0.8
                anchors.verticalCenter: parent.verticalCenter
            }
            Rectangle {
                height: 20; width: 32; color: "transparent"
                border.width: 1; border.color: fanOverlay.cardBorder
                anchors.verticalCenter: parent.verticalCenter
                Text { anchors.centerIn: parent; text: "ESC"; color: fanOverlay.ink3; font.family: Theme.fontMono; font.pixelSize: 9 }
            }
            MouseArea {
                id: backMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                onClicked: fanOverlay.dismiss()
            }
        }

        Row {
            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
            spacing: 20
            Text {
                text: "FILE L-" + ("000" + fanOverlay.serialIndex).slice(-3) + "  ·  " + (fanOverlay.activeData.watchedAt || "")
                color: fanOverlay.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                anchors.verticalCenter: parent.verticalCenter
            }
            Text {
                text: "删除票根"
                color: delLinkMa.containsMouse ? "#dc2626" : fanOverlay.ink3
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

    // =========================================================================
    // POPPED-UP PHYSICAL TICKET SLAB (Top-Center — full unclipped 356x292 ticket scaled cleanly!)
    // =========================================================================
    Item {
        id: poppedTicketAnchor
        z: 20
        readonly property real ticketScale: fanOverlay.height < 660 ? 0.68 : 0.80
        anchors.horizontalCenter: parent.horizontalCenter
        y: Math.max(92, Math.round(fanOverlay.height * 0.115))
        width: Math.round(356 * ticketScale)
        height: Math.round(292 * ticketScale)

        scale: 0.88 + 0.12 * fanOverlay.fanProgress
        transform: Translate { y: (1.0 - fanOverlay.fanProgress) * 44 }

        // Physical contact shadow beneath popped-up ticket
        Rectangle {
            anchors.fill: parent; anchors.topMargin: 10; anchors.leftMargin: 6; anchors.rightMargin: -6; anchors.bottomMargin: -10
            radius: 12; color: Theme.darkMode ? "#66000000" : "#22080a08"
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

    // =========================================================================
    // 4 UNIFORM-SIZE POKER-HAND FAN CARDS (Curved Arc Spread from Behind Ticket!)
    // =========================================================================
    Item {
        id: pokerFanStage
        z: 30
        anchors.left: parent.left; anchors.right: parent.right
        y: poppedTicketAnchor.y + poppedTicketAnchor.height + (fanOverlay.height < 660 ? 14 : 26)
        height: fanOverlay.cardH + 44

        readonly property real centerX: width * 0.5

        // Helper for shared uniform poker-card geometry + arc lift physics
        function cardOffsetX(idx) {
            var norm = idx - 1.5 // -1.5, -0.5, +0.5, +1.5
            return norm * fanOverlay.spreadStep * fanOverlay.fanProgress
        }
        function cardArcY(idx) {
            var norm = idx - 1.5
            var arc = (norm * norm) * 11.0 * fanOverlay.fanProgress
            var lifted = (fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx)
            return arc + (1.0 - fanOverlay.fanProgress) * -90 - (lifted ? 22 : 0)
        }
        function cardAngle(idx) {
            var lifted = (fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx)
            if (lifted) return 0.0
            var norm = idx - 1.5
            return norm * 6.4 * fanOverlay.fanProgress
        }
        function cardZ(idx) {
            if (fanOverlay.activeCardIdx === idx) return 45
            if (fanOverlay.hoveredCardIdx === idx) return 40
            return 10 + idx
        }

        // ---------------------------------------------------------------------
        // CARD 01 (index 0): 剧照与操控卡 (Still + Replay + Download + 6 Materials)
        // ---------------------------------------------------------------------
        Rectangle {
            id: card0
            readonly property int idx: 0
            width: fanOverlay.cardW
            height: fanOverlay.cardH
            x: pokerFanStage.centerX - width * 0.5 + pokerFanStage.cardOffsetX(idx)
            y: pokerFanStage.cardArcY(idx)
            z: pokerFanStage.cardZ(idx)
            rotation: pokerFanStage.cardAngle(idx)
            scale: (fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx) ? 1.035 : (0.92 + 0.08 * fanOverlay.fanProgress)
            opacity: Math.min(1.0, fanOverlay.fanProgress * 1.6)
            color: fanOverlay.cardBgRaised
            border.width: (fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx) ? 1.5 : 1
            border.color: (fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx) ? fanOverlay.cardBorderHi : fanOverlay.cardBorder
            clip: true

            Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutExpo } }
            Behavior on rotation { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutExpo } }
            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: 190; easing.type: Easing.OutExpo } }

            MouseArea {
                anchors.fill: parent; hoverEnabled: true; z: 0
                onEntered: fanOverlay.hoveredCardIdx = 0
                onExited: if (fanOverlay.hoveredCardIdx === 0) fanOverlay.hoveredCardIdx = -1
                onClicked: fanOverlay.activeCardIdx = (fanOverlay.activeCardIdx === 0 ? -1 : 0)
            }

            ColumnLayout {
                anchors.fill: parent; anchors.margins: 14; spacing: 10; z: 2

                // Card Index Header
                Item {
                    Layout.fillWidth: true; Layout.preferredHeight: 16
                    Text { anchors.left: parent.left; text: "01 / STILL"; color: fanOverlay.ink3; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold; font.letterSpacing: 1.0 }
                    Text {
                        anchors.right: parent.right
                        text: fanOverlay.liveStillTimestampSec >= 0 ? Theme.formatTime(fanOverlay.liveStillTimestampSec) : "FULL"
                        color: fanOverlay.accentInk; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                    }
                }

                // Crisp 16:9 Movie Still Artwork (hidden on RhineLab rack, unveiled here!)
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: Math.round((fanOverlay.cardW - 28) * 9 / 16)
                    color: "#0b0d12"; border.width: 1; border.color: fanOverlay.cardBorder; clip: true
                    Image {
                        anchors.fill: parent
                        source: fanOverlay.stillUrl
                        fillMode: Image.PreserveAspectCrop; asynchronous: true; sourceSize.width: 640
                    }
                    VectorIcon {
                        visible: fanOverlay.stillUrl.length === 0
                        anchors.centerIn: parent; name: "film"; size: 22; color: fanOverlay.ink3
                    }
                }

                // 6-Material Tactile Stock Strip (click any swatch to re-emboss live!)
                Column {
                    Layout.fillWidth: true; spacing: 5
                    Text { text: "票面材质"; color: fanOverlay.ink3; font.pixelSize: 10 }
                    Row {
                        width: parent.width; spacing: 6
                        Repeater {
                            model: fanOverlay.materialCatalog
                            Rectangle {
                                required property var modelData
                                readonly property bool sel: fanOverlay.liveMaterial === modelData.id
                                width: Math.floor((card0.width - 28 - 30) / 6)
                                height: 20
                                color: modelData.swatch
                                border.width: sel ? 2 : 1
                                border.color: sel ? modelData.rim : fanOverlay.cardBorder
                                Accessible.role: Accessible.RadioButton
                                Accessible.name: "材质：" + modelData.name
                                activeFocusOnTab: true
                                Keys.onReturnPressed: fanOverlay.applyMaterial(modelData.id)
                                Keys.onSpacePressed: fanOverlay.applyMaterial(modelData.id)
                                MouseArea {
                                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                    onClicked: fanOverlay.applyMaterial(modelData.id)
                                }
                            }
                        }
                    }
                }

                Item { Layout.fillHeight: true }

                // Flat RhineLab-style Action Hairlines (Replay / Jump / Download / Copy)
                Rectangle { Layout.fillWidth: true; Layout.preferredHeight: 1; color: fanOverlay.cardBorder; opacity: 0.6 }

                RowLayout {
                    Layout.fillWidth: true; spacing: 6
                    Rectangle {
                        visible: fanOverlay.hasPlayablePath
                        Layout.fillWidth: true; Layout.preferredHeight: 30
                        color: repMa.containsMouse ? fanOverlay.accentInk : fanOverlay.ink1
                        Behavior on color { ColorAnimation { duration: 120 } }
                        Text {
                            anchors.centerIn: parent
                            text: fanOverlay.liveStillTimestampSec >= 2.0 ? "从此帧重温" : "重温影片"
                            color: Theme.darkMode ? "#11181b" : "#f4f2ed"
                            font.pixelSize: 11; font.weight: Font.DemiBold
                        }
                        MouseArea {
                            id: repMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                var d = fanOverlay.activeData
                                var ts = fanOverlay.liveStillTimestampSec >= 2.0 ? fanOverlay.liveStillTimestampSec : 0
                                ticketAudio.stop()
                                fanOverlay.dismiss()
                                fanOverlay.playRequested(d.path, ts, fanOverlay.editTitle || d.title || "", d.sourceId || 0)
                            }
                        }
                    }
                    Rectangle {
                        Layout.preferredWidth: 32; Layout.preferredHeight: 30
                        color: dlMa.containsMouse ? (Theme.darkMode ? "#26ffffff" : "#16080a08") : "transparent"
                        border.width: 1; border.color: fanOverlay.cardBorder
                        Accessible.role: Accessible.Button; Accessible.name: "保存 2 倍高清票根图"
                        VectorIcon { anchors.centerIn: parent; name: "download"; size: 13; color: fanOverlay.ink1 }
                        MouseArea { id: dlMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: fanOverlay.triggerTicketExport("png") }
                    }
                    Rectangle {
                        Layout.preferredWidth: 32; Layout.preferredHeight: 30
                        color: cpMa.containsMouse ? (Theme.darkMode ? "#26ffffff" : "#16080a08") : "transparent"
                        border.width: 1; border.color: fanOverlay.cardBorder
                        Accessible.role: Accessible.Button; Accessible.name: "复制票根图像"
                        VectorIcon { anchors.centerIn: parent; name: "copy"; size: 13; color: fanOverlay.ink1 }
                        MouseArea { id: cpMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: fanOverlay.triggerTicketExport("copy") }
                    }
                }
            }
        }

        // ---------------------------------------------------------------------
        // CARD 02 (index 1): 评分与评价卡 (Interactive Rating + Collector Review + Barcode)
        // ---------------------------------------------------------------------
        Rectangle {
            id: card1
            readonly property int idx: 1
            width: fanOverlay.cardW
            height: fanOverlay.cardH
            x: pokerFanStage.centerX - width * 0.5 + pokerFanStage.cardOffsetX(idx)
            y: pokerFanStage.cardArcY(idx)
            z: pokerFanStage.cardZ(idx)
            rotation: pokerFanStage.cardAngle(idx)
            scale: (fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx) ? 1.035 : (0.92 + 0.08 * fanOverlay.fanProgress)
            opacity: Math.min(1.0, fanOverlay.fanProgress * 1.5)
            color: fanOverlay.cardBgRaised
            border.width: (fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx) ? 1.5 : 1
            border.color: (fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx) ? fanOverlay.cardBorderHi : fanOverlay.cardBorder
            clip: true

            Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutExpo } }
            Behavior on rotation { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutExpo } }
            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: 190; easing.type: Easing.OutExpo } }

            MouseArea {
                anchors.fill: parent; hoverEnabled: true; z: 0
                onEntered: fanOverlay.hoveredCardIdx = 1
                onExited: if (fanOverlay.hoveredCardIdx === 1) fanOverlay.hoveredCardIdx = -1
                onClicked: fanOverlay.activeCardIdx = (fanOverlay.activeCardIdx === 1 ? -1 : 1)
            }

            ColumnLayout {
                anchors.fill: parent; anchors.margins: 14; spacing: 10; z: 2

                Item {
                    Layout.fillWidth: true; Layout.preferredHeight: 16
                    Text { anchors.left: parent.left; text: "02 / REVIEW"; color: fanOverlay.ink3; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold; font.letterSpacing: 1.0 }
                    Text {
                        anchors.right: parent.right
                        text: fanOverlay.editingReview ? "完成" : "编辑"
                        color: fanOverlay.accentInk; font.pixelSize: 10; font.weight: Font.Medium
                        MouseArea {
                            anchors.fill: parent; anchors.margins: -4; cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                if (fanOverlay.editingReview) fanOverlay.saveReviewEdits()
                                else { fanOverlay.activeCardIdx = 1; fanOverlay.editingReview = true; reviewNoteEdit.forceActiveFocus() }
                            }
                        }
                    }
                }

                // Film Title & Specs
                Column {
                    Layout.fillWidth: true; spacing: 3
                    Text {
                        visible: !fanOverlay.editingReview
                        width: parent.width; text: fanOverlay.editTitle || "未命名影片"
                        color: fanOverlay.ink1; font.family: Theme.fontSans; font.pixelSize: 15; font.weight: Font.Bold
                        elide: Text.ElideRight
                    }
                    Rectangle {
                        visible: fanOverlay.editingReview
                        width: parent.width; height: 28; color: "transparent"
                        border.width: 1; border.color: fanOverlay.cardBorderHi
                        TextInput {
                            anchors.fill: parent; anchors.leftMargin: 6; anchors.rightMargin: 6
                            verticalAlignment: TextInput.AlignVCenter
                            text: fanOverlay.editTitle; color: fanOverlay.ink1; font.pixelSize: 13; clip: true
                            Accessible.role: Accessible.EditableText; Accessible.name: "影片片名"
                            activeFocusOnTab: true
                            onTextChanged: fanOverlay.editTitle = text
                            onAccepted: fanOverlay.saveReviewEdits()
                        }
                    }
                    Text {
                        width: parent.width; text: fanOverlay.activeData.specs || "LumaCinema"
                        color: fanOverlay.ink3; font.family: Theme.fontMono; font.pixelSize: 9; elide: Text.ElideRight
                    }
                }

                // Keyboard-Accessible 5-Star Rating Control
                Item {
                    Layout.fillWidth: true; Layout.preferredHeight: 28
                    activeFocusOnTab: true
                    Accessible.role: Accessible.Slider
                    Accessible.name: "观影评分：" + fanOverlay.editRating + " 星"
                    Keys.onLeftPressed: {
                        fanOverlay.editRating = Math.max(1, fanOverlay.editRating - 1)
                        fanOverlay.saveReviewEdits()
                    }
                    Keys.onRightPressed: {
                        fanOverlay.editRating = Math.min(5, fanOverlay.editRating + 1)
                        fanOverlay.saveReviewEdits()
                    }
                    Row {
                        anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                        Repeater {
                            model: 5
                            Text {
                                required property int index
                                text: "★"; font.pixelSize: 18
                                color: (index + 1) <= fanOverlay.editRating ? fanOverlay.accentInk : fanOverlay.cardBorder
                                MouseArea {
                                    anchors.fill: parent; anchors.margins: -3; cursorShape: Qt.PointingHandCursor
                                    onClicked: {
                                        fanOverlay.editRating = index + 1
                                        fanOverlay.saveReviewEdits()
                                    }
                                }
                            }
                        }
                    }
                    Text {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                        text: fanOverlay.editRating.toFixed(1) + " / 5"
                        color: fanOverlay.ink2; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.Bold
                    }
                }

                Rectangle { Layout.fillWidth: true; Layout.preferredHeight: 1; color: fanOverlay.cardBorder; opacity: 0.5 }

                // Review Body (Reading mode or Inline Edit mode)
                Item {
                    Layout.fillWidth: true; Layout.fillHeight: true
                    Text {
                        visible: !fanOverlay.editingReview
                        anchors.fill: parent
                        text: fanOverlay.editNote.length > 0 ? fanOverlay.editNote : "点击右上角「编辑」写下这段观影评语"
                        color: fanOverlay.editNote.length > 0 ? fanOverlay.ink1 : fanOverlay.ink3
                        font.family: Theme.fontSans; font.pixelSize: 12; lineHeight: 1.6
                        wrapMode: Text.Wrap; elide: Text.ElideRight
                    }
                    Rectangle {
                        visible: fanOverlay.editingReview
                        anchors.fill: parent; color: "transparent"
                        border.width: 1; border.color: fanOverlay.cardBorder
                        TextEdit {
                            id: reviewNoteEdit
                            anchors.fill: parent; anchors.margins: 6
                            text: fanOverlay.editNote; color: fanOverlay.ink1; font.pixelSize: 12
                            wrapMode: TextEdit.Wrap; clip: true
                            Accessible.role: Accessible.EditableText; Accessible.name: "观影短评"
                            activeFocusOnTab: true
                            onTextChanged: fanOverlay.editNote = text
                        }
                    }
                }

                // Bottom 96-Slice Color DNA Hairline Strip
                Canvas {
                    id: reviewBarcodeCanvas
                    Layout.fillWidth: true; Layout.preferredHeight: 14
                    onWidthChanged: requestPaint()
                    Connections {
                        target: fanOverlay
                        function onBarcodeListChanged() { reviewBarcodeCanvas.requestPaint() }
                        function onOpenChanged() { if (fanOverlay.open) reviewBarcodeCanvas.requestPaint() }
                    }
                    onPaint: {
                        var ctx = getContext("2d")
                        ctx.clearRect(0, 0, width, height)
                        var list = fanOverlay.barcodeList
                        if (!list || list.length === 0 || width <= 0) return
                        var step = width / list.length
                        for (var i = 0; i < list.length; ++i) {
                            ctx.fillStyle = String(list[i])
                            ctx.fillRect(Math.floor(i * step), 0, Math.ceil(step) + 1, height)
                        }
                    }
                }
            }
        }

        // ---------------------------------------------------------------------
        // CARD 03 (index 2): 黑胶播放器卡 (Vinyl Record Player — Film Music)
        // ---------------------------------------------------------------------
        Rectangle {
            id: card2
            readonly property int idx: 2
            width: fanOverlay.cardW
            height: fanOverlay.cardH
            x: pokerFanStage.centerX - width * 0.5 + pokerFanStage.cardOffsetX(idx)
            y: pokerFanStage.cardArcY(idx)
            z: pokerFanStage.cardZ(idx)
            rotation: pokerFanStage.cardAngle(idx)
            scale: (fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx) ? 1.035 : (0.92 + 0.08 * fanOverlay.fanProgress)
            opacity: Math.min(1.0, fanOverlay.fanProgress * 1.4)
            color: fanOverlay.cardBgRaised
            border.width: (fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx || fanOverlay.vinylPlaying) ? 1.5 : 1
            border.color: fanOverlay.vinylPlaying ? fanOverlay.accentInk : ((fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx) ? fanOverlay.cardBorderHi : fanOverlay.cardBorder)
            clip: true

            Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutExpo } }
            Behavior on rotation { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutExpo } }
            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: 190; easing.type: Easing.OutExpo } }

            MouseArea {
                anchors.fill: parent; hoverEnabled: true; z: 0
                onEntered: fanOverlay.hoveredCardIdx = 2
                onExited: if (fanOverlay.hoveredCardIdx === 2) fanOverlay.hoveredCardIdx = -1
                onClicked: fanOverlay.activeCardIdx = 2
            }

            ColumnLayout {
                anchors.fill: parent; anchors.margins: 14; spacing: 8; z: 2

                Item {
                    Layout.fillWidth: true; Layout.preferredHeight: 16
                    Text { anchors.left: parent.left; text: "03 / VINYL"; color: fanOverlay.ink3; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold; font.letterSpacing: 1.0 }
                    Row {
                        anchors.right: parent.right; spacing: 5
                        Rectangle {
                            width: 5; height: 5; anchors.verticalCenter: parent.verticalCenter
                            color: fanOverlay.vinylPlaying ? fanOverlay.accentInk : fanOverlay.cardBorder
                        }
                        Text {
                            text: (hub.extractingTicketAudio && fanOverlay.lastAudioMode === "vinyl")
                                  ? "读取中"
                                  : (fanOverlay.vinylPlaying ? "播放中" : "影片原声")
                            color: fanOverlay.vinylPlaying ? fanOverlay.accentInk : fanOverlay.ink3
                            font.family: Theme.fontMono; font.pixelSize: 9
                        }
                    }
                }

                // Interactive Spinning Vinyl Turntable + Real RMS Outer Ring + Pivoting Brass Tonearm!
                Item {
                    id: vinylStage
                    Layout.fillWidth: true
                    Layout.fillHeight: true

                    readonly property real discSize: Math.min(width - 14, height - 10)

                    // Outer real-RMS acoustic breathing ring
                    Canvas {
                        id: vinylRingCanvas
                        anchors.centerIn: parent
                        width: vinylStage.discSize + 14
                        height: width
                        onWidthChanged: requestPaint()
                        onPaint: {
                            var ctx = getContext("2d")
                            ctx.clearRect(0, 0, width, height)
                            var cx = width * 0.5, cy = height * 0.5
                            var r = vinylStage.discSize * 0.5 + 3
                            var e = fanOverlay.vinylPlaying ? ticketAudio.energyLevel : 0.0
                            ctx.strokeStyle = fanOverlay.vinylPlaying
                                              ? ("rgba(197, 161, 107, " + (0.35 + e * 0.6).toFixed(2) + ")")
                                              : (Theme.darkMode ? "rgba(83,97,102,0.45)" : "rgba(189,184,173,0.6)")
                            ctx.lineWidth = 1.2 + e * 1.8
                            ctx.beginPath()
                            ctx.arc(cx, cy, r, 0, Math.PI * 2)
                            ctx.stroke()
                        }
                    }

                    // Physical Spinning Black Vinyl Disc with Grooves & Film-Still Label
                    Item {
                        id: vinylDisc
                        anchors.centerIn: parent
                        width: vinylStage.discSize
                        height: vinylStage.discSize
                        rotation: fanOverlay.vinylSpinDeg

                        Canvas {
                            anchors.fill: parent
                            onWidthChanged: requestPaint()
                            onPaint: {
                                var ctx = getContext("2d")
                                ctx.clearRect(0, 0, width, height)
                                var cx = width * 0.5, cy = height * 0.5, r = width * 0.5 - 1
                                // Deep vinyl lacquer base
                                ctx.beginPath(); ctx.arc(cx, cy, r, 0, Math.PI * 2)
                                ctx.fillStyle = "#111316"; ctx.fill()
                                // Subtle diagonal specular light sheen across vinyl grooves
                                var g = ctx.createLinearGradient(0, 0, width, height)
                                g.addColorStop(0.0, "rgba(255,255,255,0.03)")
                                g.addColorStop(0.45, "rgba(255,255,255,0.12)")
                                g.addColorStop(0.55, "rgba(255,255,255,0.02)")
                                g.addColorStop(1.0, "rgba(255,255,255,0.08)")
                                ctx.fillStyle = g; ctx.fill()
                                // Concentric precision micro-grooves
                                for (var gr = r * 0.44; gr < r * 0.94; gr += 4.2) {
                                    ctx.beginPath(); ctx.arc(cx, cy, gr, 0, Math.PI * 2)
                                    ctx.strokeStyle = "rgba(255,255,255,0.075)"; ctx.lineWidth = 0.7; ctx.stroke()
                                }
                                // Outer beveled edge
                                ctx.beginPath(); ctx.arc(cx, cy, r, 0, Math.PI * 2)
                                ctx.strokeStyle = "rgba(255,255,255,0.22)"; ctx.lineWidth = 1; ctx.stroke()
                            }
                        }

                        // Circular Center Record Label (cropped film still!)
                        RoundedImage {
                            anchors.centerIn: parent
                            width: Math.round(parent.width * 0.38)
                            height: width
                            radius: width * 0.5
                            source: fanOverlay.stillUrl
                            maxDecodeWidth: 160
                        }
                        Rectangle {
                            anchors.centerIn: parent
                            width: Math.round(parent.width * 0.38); height: width; radius: width * 0.5
                            color: "transparent"; border.width: 1.5; border.color: "#ccdfd6c5"
                        }
                        // Center metallic spindle hole
                        Rectangle {
                            anchors.centerIn: parent
                            width: 7; height: 7; radius: 3.5
                            color: fanOverlay.cardBgRaised; border.width: 1; border.color: "#88000000"
                        }
                    }

                    // Machined Brass Tonearm (pivots smoothly onto vinyl groove when playing!)
                    Item {
                        anchors.top: parent.top; anchors.right: parent.right
                        anchors.topMargin: 2; anchors.rightMargin: 6
                        width: 14; height: Math.round(vinylStage.discSize * 0.58)
                        transformOrigin: Item.Top
                        rotation: fanOverlay.vinylPlaying ? 26 : 6
                        Behavior on rotation { enabled: !Theme.reducedMotion; NumberAnimation { duration: 360; easing.type: Easing.OutCubic } }

                        Rectangle { anchors.horizontalCenter: parent.horizontalCenter; y: 0; width: 12; height: 12; radius: 6; color: fanOverlay.accentInk; border.width: 1; border.color: fanOverlay.ink1 }
                        Rectangle { anchors.horizontalCenter: parent.horizontalCenter; y: 10; width: 2; height: parent.height - 16; color: fanOverlay.accentInk }
                        Rectangle { anchors.horizontalCenter: parent.horizontalCenter; y: parent.height - 8; width: 6; height: 8; color: fanOverlay.ink1 }
                    }

                    // Click Vinyl Disc directly to play/pause film music!
                    MouseArea {
                        anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                        enabled: fanOverlay.hasPlayablePath && !hub.extractingTicketAudio
                        onClicked: {
                            fanOverlay.activeCardIdx = 2
                            fanOverlay.triggerAudio("vinyl")
                        }
                    }
                }

                // Bottom Hairline Progress + Play/Pause Strip
                Column {
                    Layout.fillWidth: true; spacing: 6
                    Item {
                        width: parent.width; height: 6
                        Rectangle {
                            anchors.left: parent.left; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                            height: 1.5; color: fanOverlay.cardBorder
                            Rectangle {
                                height: parent.height; color: fanOverlay.accentInk
                                width: parent.width * ((fanOverlay.isThisAudio && fanOverlay.lastAudioMode === "vinyl" && ticketAudio.durationSec > 0)
                                                       ? Math.max(0.0, Math.min(1.0, ticketAudio.positionSec / ticketAudio.durationSec)) : 0.0)
                            }
                        }
                    }
                    Rectangle {
                        width: parent.width; height: 30
                        color: vBtnMa.containsMouse ? fanOverlay.accentInk : (fanOverlay.vinylPlaying ? fanOverlay.ink1 : "transparent")
                        border.width: 1; border.color: fanOverlay.vinylPlaying ? fanOverlay.ink1 : fanOverlay.cardBorder
                        Accessible.role: Accessible.Button; Accessible.name: "播放或暂停影片原声音乐"
                        Row {
                            anchors.centerIn: parent; spacing: 6
                            VectorIcon {
                                name: fanOverlay.vinylPlaying ? "pause" : "play"; size: 11
                                color: (vBtnMa.containsMouse || fanOverlay.vinylPlaying) ? (Theme.darkMode ? "#11181b" : "#f4f2ed") : fanOverlay.ink1
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            Text {
                                text: fanOverlay.vinylPlaying
                                      ? ("暂停 · " + Theme.formatTime(ticketAudio.positionSec))
                                      : "点击唱片播放原声"
                                color: (vBtnMa.containsMouse || fanOverlay.vinylPlaying) ? (Theme.darkMode ? "#11181b" : "#f4f2ed") : fanOverlay.ink1
                                font.pixelSize: 11; font.weight: Font.Medium
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }
                        MouseArea {
                            id: vBtnMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            enabled: fanOverlay.hasPlayablePath && !hub.extractingTicketAudio
                            onClicked: {
                                fanOverlay.activeCardIdx = 2
                                fanOverlay.triggerAudio("vinyl")
                            }
                        }
                    }
                }
            }
        }

        // ---------------------------------------------------------------------
        // CARD 04 (index 3): 随机声音卡 (Random Film Sound Echo + 16-Band RMS Matrix)
        // ---------------------------------------------------------------------
        Rectangle {
            id: card3
            readonly property int idx: 3
            width: fanOverlay.cardW
            height: fanOverlay.cardH
            x: pokerFanStage.centerX - width * 0.5 + pokerFanStage.cardOffsetX(idx)
            y: pokerFanStage.cardArcY(idx)
            z: pokerFanStage.cardZ(idx)
            rotation: pokerFanStage.cardAngle(idx)
            scale: (fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx) ? 1.035 : (0.92 + 0.08 * fanOverlay.fanProgress)
            opacity: Math.min(1.0, fanOverlay.fanProgress * 1.35)
            color: fanOverlay.cardBgRaised
            border.width: (fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx || fanOverlay.randomPlaying) ? 1.5 : 1
            border.color: fanOverlay.randomPlaying ? fanOverlay.accentInk : ((fanOverlay.activeCardIdx === idx || fanOverlay.hoveredCardIdx === idx) ? fanOverlay.cardBorderHi : fanOverlay.cardBorder)
            clip: true

            Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutExpo } }
            Behavior on rotation { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutExpo } }
            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: 190; easing.type: Easing.OutExpo } }

            MouseArea {
                anchors.fill: parent; hoverEnabled: true; z: 0
                onEntered: fanOverlay.hoveredCardIdx = 3
                onExited: if (fanOverlay.hoveredCardIdx === 3) fanOverlay.hoveredCardIdx = -1
                onClicked: fanOverlay.activeCardIdx = 3
            }

            ColumnLayout {
                anchors.fill: parent; anchors.margins: 14; spacing: 8; z: 2

                Item {
                    Layout.fillWidth: true; Layout.preferredHeight: 16
                    Text { anchors.left: parent.left; text: "04 / ECHO"; color: fanOverlay.ink3; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold; font.letterSpacing: 1.0 }
                    Text {
                        anchors.right: parent.right
                        text: (fanOverlay.isThisAudio && fanOverlay.lastAudioMode === "random")
                              ? ("TC " + Theme.formatTime(ticketAudio.clipTimestampSec))
                              : "RANDOM"
                        color: fanOverlay.randomPlaying ? fanOverlay.accentInk : fanOverlay.ink3
                        font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                    }
                }

                // Real-Time 16-Band RMS Acoustic Oscilloscope Matrix
                Rectangle {
                    Layout.fillWidth: true; Layout.fillHeight: true
                    color: Theme.darkMode ? "#10171a" : "#ebe8e0"
                    border.width: 1; border.color: fanOverlay.cardBorder; clip: true

                    Canvas {
                        id: randomEchoCanvas
                        anchors.fill: parent; anchors.margins: 10
                        onWidthChanged: requestPaint()
                        onHeightChanged: requestPaint()
                        onPaint: {
                            var ctx = getContext("2d")
                            ctx.clearRect(0, 0, width, height)
                            var midY = height * 0.5
                            // Crisp architectural reference baseline
                            ctx.strokeStyle = Theme.darkMode ? "rgba(166,176,177,0.18)" : "rgba(8,10,8,0.14)"
                            ctx.lineWidth = 1
                            ctx.beginPath(); ctx.moveTo(0, midY); ctx.lineTo(width, midY); ctx.stroke()

                            var bands = (fanOverlay.randomPlaying && ticketAudio.spectrumBands && ticketAudio.spectrumBands.length >= 16)
                                        ? ticketAudio.spectrumBands : []
                            var n = 16
                            var step = width / n
                            for (var i = 0; i < n; ++i) {
                                var v = bands.length > i ? Number(bands[i]) : (0.20 + 0.14 * Math.abs(Math.sin(i * 0.65 + 0.4)))
                                var barH = Math.max(6, v * (height * 0.78))
                                var bx = i * step + step * 0.24
                                var bw = Math.max(2.5, step * 0.48)
                                ctx.fillStyle = fanOverlay.randomPlaying
                                                ? (i % 3 === 0 ? "#c5a16b" : (Theme.darkMode ? "#e0e3dc" : "#222520"))
                                                : (i % 4 === 0
                                                   ? (Theme.darkMode ? "rgba(197,161,107,0.56)" : "rgba(143,103,52,0.52)")
                                                   : (Theme.darkMode ? "rgba(224,227,220,0.36)" : "rgba(8,10,8,0.28)"))
                                ctx.fillRect(bx, midY - barH * 0.5, bw, barH)
                            }
                        }
                    }

                    Text {
                        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                        anchors.margins: 8; horizontalAlignment: Text.AlignHCenter
                        text: (hub.extractingTicketAudio && fanOverlay.lastAudioMode === "random")
                              ? "正在随机定位影片音轨…"
                              : (fanOverlay.randomPlaying
                                 ? ("截取自 " + Theme.formatTime(ticketAudio.clipTimestampSec) + " · " + Theme.formatTime(ticketAudio.positionSec) + "/" + Theme.formatTime(ticketAudio.durationSec))
                                 : "随机抽取影片任意时刻 20 秒声音")
                        color: fanOverlay.ink2; font.family: Theme.fontMono; font.pixelSize: 9; elide: Text.ElideRight
                    }

                    MouseArea {
                        anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                        enabled: fanOverlay.hasPlayablePath && !hub.extractingTicketAudio
                        onClicked: {
                            fanOverlay.activeCardIdx = 3
                            fanOverlay.triggerAudio("random")
                        }
                    }
                }

                // Bottom Random Trigger / Pause Controls
                RowLayout {
                    Layout.fillWidth: true; spacing: 6
                    Rectangle {
                        Layout.fillWidth: true; Layout.preferredHeight: 30
                        color: rBtnMa.containsMouse ? fanOverlay.accentInk : fanOverlay.ink1
                        Accessible.role: Accessible.Button; Accessible.name: "随机抽取影片声音片段"
                        Row {
                            anchors.centerIn: parent; spacing: 6
                            VectorIcon { name: "shuffle"; size: 11; color: Theme.darkMode ? "#11181b" : "#f4f2ed"; anchors.verticalCenter: parent.verticalCenter }
                            Text {
                                text: fanOverlay.randomPlaying ? "换一段声音" : "随机播放声音"
                                color: Theme.darkMode ? "#11181b" : "#f4f2ed"
                                font.pixelSize: 11; font.weight: Font.DemiBold
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }
                        MouseArea {
                            id: rBtnMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            enabled: fanOverlay.hasPlayablePath && !hub.extractingTicketAudio
                            onClicked: {
                                fanOverlay.activeCardIdx = 3
                                fanOverlay.triggerAudio("random")
                            }
                        }
                    }
                    Rectangle {
                        visible: fanOverlay.isThisAudio && fanOverlay.lastAudioMode === "random"
                        Layout.preferredWidth: 32; Layout.preferredHeight: 30
                        color: "transparent"; border.width: 1; border.color: fanOverlay.cardBorder
                        Accessible.role: Accessible.Button; Accessible.name: ticketAudio.playing ? "暂停随机声音" : "继续随机声音"
                        VectorIcon { anchors.centerIn: parent; name: ticketAudio.playing ? "pause" : "play"; size: 11; color: fanOverlay.ink1 }
                        MouseArea {
                            anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                            onClicked: ticketAudio.togglePlay()
                        }
                    }
                }
            }
        }
    }
}
