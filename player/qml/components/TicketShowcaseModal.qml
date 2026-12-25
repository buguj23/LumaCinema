import QtQuick
import QtQuick.Layouts

// LumaCinema v0.7 — Integrated Collector Ticket Showcase Modal
// Clicking any ticket opens a 2-column atelier inspection stage combining:
//   - Left: Interactive 3D-tilting 6-Material GPU Ticket (96-slice Barcode <-> Vinyl Color Ring, 2x PNG Download/Copy, Replay)
//   - Right Tab 1 ("检视与材质"): Live 6-Material Hot-Foil Re-Emboss, Inline Title/Note/Rating Editor
//   - Right Tab 2 ("分镜本"): Integrated Storyboard Book for this film (9 gacha cards + Shift+G captures, jump-to-scene, swap cover, stitch)
//   - Right Tab 3 ("原声回响"): Game-Grade Möbius Signal Ring + Brass Radial Visualizer playing real 20s film soundtrack / random sound clips!
Item {
    id: showcase
    anchors.fill: parent
    z: 75
    opacity: open ? 1.0 : 0.0
    visible: opacity > 0.01
    enabled: open
    Accessible.role: Accessible.Dialog
    Accessible.name: activeData.title ? ("观影票根：" + activeData.title) : "观影票根展示"
    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: showcase.open ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }

    property bool open: false
    property var ticketData: ({})
    property int serialIndex: 1
    property string activeTab: "inspect" // "inspect" | "storyboard" | "audio"
    property bool barcodeRingMode: false
    property bool exportingClean: false
    property string pendingExportAction: ""
    property real tiltNormX: 0.0
    property real tiltNormY: 0.0
    property bool cardHovered: false

    // Live editable overrides & hot-foil roll wipe on material change
    property string liveMaterial: "classic"
    property string liveStillPath: ""
    property double liveStillTimestampSec: -1.0
    property string editTitle: ""
    property string editNote: ""
    property int editRating: 5
    property real pressWipeAmt: 0.0

    // Storyboard sub-state
    property int selectedBoardIdx: 0
    property var selectedStitchIds: []

    // Acoustic visualizer local animation state
    property real vizPhase: 0.0
    property var currentWaveform: []

    signal playRequested(string path, double resumeSec, string title, int sourceId)
    signal deleteRequested(int id, string title)

    readonly property var activeData: ticketData || ({})
    readonly property int ticketId: Number(activeData.id || 0)
    readonly property var barcodeList: activeData.barcode || []
    readonly property string stillUrl: liveStillPath.length > 0 ? ("file://" + liveStillPath) : ""
    readonly property bool hasPlayablePath: !!(activeData.path && String(activeData.path).length > 0)
    readonly property bool isCompact: showcase.width < 1040 || showcase.height < 660

    readonly property bool isSwiss: liveMaterial === "swiss"
    readonly property bool isFilm: liveMaterial === "film"
    readonly property bool isHanken: liveMaterial === "hanken"
    readonly property bool isHolo: liveMaterial === "holo"
    readonly property bool isVelvet: liveMaterial === "velvet"
    readonly property bool isLightStock: isSwiss || isHanken
    readonly property real shaderMaterialMode: isSwiss ? 1.0 : (isFilm ? 2.0 : (isHanken ? 3.0 : (isHolo ? 4.0 : (isVelvet ? 5.0 : 0.0))))
    readonly property color cardBg: isSwiss ? "#f6f3eb" : (isFilm ? "#0b0f19" : (isHanken ? "#f4efe2" : (isHolo ? "#0d101b" : (isVelvet ? "#111217" : "#11131a"))))
    readonly property color cardBorder: isSwiss ? "#d8d2c5" : (isFilm ? "#55f59e0b" : (isHanken ? "#c9bea6" : (isHolo ? "#667dd3fc" : (isVelvet ? "#55cbd5e1" : "#55e6c27a"))))
    readonly property color titleColor: isLightStock ? "#16171c" : "#f5f7fb"
    readonly property color bodyColor: isLightStock ? "#3b404b" : "#d4dae6"
    readonly property color mutedColor: isLightStock ? "#707582" : "#959eb0"
    readonly property color badgeBg: isSwiss ? "#e6ffffff" : (isFilm ? "#cc1c1408" : (isHanken ? "#e6b91c1c" : (isHolo ? "#cc10192b" : (isVelvet ? "#cc181a22" : "#cc141720"))))
    readonly property color badgeFg: isSwiss ? "#be123c" : (isFilm ? "#fbbf24" : (isHanken ? "#ffffff" : (isHolo ? "#bae6fd" : (isVelvet ? "#e2e8f0" : "#f3d285"))))
    readonly property color starColor: isLightStock ? "#c87a12" : (isFilm ? "#f59e0b" : (isHolo ? "#7dd3fc" : (isVelvet ? "#cbd5e1" : "#f3d285")))
    readonly property color perfColor: isSwiss ? "#c6c0b4" : (isFilm ? "#66f59e0b" : (isHanken ? "#b91c1c" : (isHolo ? "#667dd3fc" : (isVelvet ? "#55cbd5e1" : "#55e6c27a"))))
    readonly property color ticketAccent: (barcodeList.length > 0) ? String(barcodeList[Math.floor(barcodeList.length / 2)]) : "#d99a26"

    readonly property var materialCatalog: [
        { id: "classic", name: "IMAX 箔金",  tag: "IMAX · LASER", rim: "#f3d285", swatch: "#11131a" },
        { id: "swiss",   name: "棉纸压纹",   tag: "CRITERION",    rim: "#be123c", swatch: "#f6f3eb" },
        { id: "film",    name: "35mm 胶片",  tag: "35MM · REEL",  rim: "#fbbf24", swatch: "#0b0f19" },
        { id: "hanken",  name: "映画半券",   tag: "映画鑑賞券",   rim: "#b91c1c", swatch: "#f4efe2" },
        { id: "holo",    name: "全息镭射",   tag: "HOLO · PRISM", rim: "#7dd3fc", swatch: "#0e1426" },
        { id: "velvet",  name: "暗银丝绒",   tag: "VELVET · AG",  rim: "#cbd5e1", swatch: "#13151b" }
    ]

    // Storyboard frames belonging specifically to this ticket's movie!
    readonly property var filmStoryboardFrames: {
        var all = hub.scrapbookFrames || []
        var mp = String(activeData.path || "")
        if (mp.length === 0) return []
        var out = []
        for (var i = 0; i < all.length; ++i) {
            if (all[i] && String(all[i].mediaPath || "") === mp) {
                out.push(all[i])
            }
        }
        return out
    }

    readonly property bool isThisTicketAudio: ticketAudio.hasClip && ticketAudio.sourceTicketId === ticketId

    function present(data, serial, initialTab) {
        ticketData = data || ({})
        serialIndex = serial || 1
        activeTab = initialTab || "inspect"
        var m = String(activeData.materialTheme || "classic")
        liveMaterial = (m === "obsidian") ? "velvet" : m
        liveStillPath = String(activeData.stillPath || "")
        liveStillTimestampSec = (activeData.stillTimestampSec !== undefined && activeData.stillTimestampSec !== null)
                                ? Number(activeData.stillTimestampSec) : -1.0
        editTitle = String(activeData.title || "")
        editNote = String(activeData.note || "")
        editRating = Math.max(1, Math.min(5, Number(activeData.rating || 5)))
        selectedBoardIdx = 0
        selectedStitchIds = []
        tiltNormX = 0.0
        tiltNormY = 0.0
        cardHovered = false
        pressWipeAmt = 0.0
        open = true
        hub.refreshScrapbook()
        if (hasPlayablePath) {
            hub.fetchDialogueCues(String(activeData.path), 80)
        }
    }

    function dismiss() {
        open = false
        tiltNormX = 0.0
        tiltNormY = 0.0
        cardHovered = false
    }

    function applyMaterialChange(matId) {
        if (liveMaterial === matId) return
        liveMaterial = matId
        if (!Theme.reducedMotion) {
            reEmbossAnim.restart()
        }
        if (ticketId > 0) {
            hub.updateTicket(ticketId, { materialTheme: matId })
        }
    }

    function saveMetadataEdits() {
        if (ticketId <= 0) return
        hub.updateTicket(ticketId, {
            title: editTitle.trim() || activeData.title || "Cinema Ticket",
            note: editNote.trim(),
            rating: editRating
        })
    }

    function setStoryboardFrameAsCover(frame) {
        if (!frame || !frame.imagePath) return
        liveStillPath = String(frame.imagePath)
        liveStillTimestampSec = Number(frame.timestampSec || 0)
        if (ticketId > 0) {
            hub.updateTicket(ticketId, {
                stillPath: liveStillPath,
                stillTimestampSec: liveStillTimestampSec
            })
        }
    }

    function toggleStitchPick(fid) {
        var next = selectedStitchIds.slice(0)
        var i = next.indexOf(fid)
        if (i >= 0) next.splice(i, 1)
        else {
            if (next.length >= 4) next.shift()
            next.push(fid)
        }
        selectedStitchIds = next
    }

    function stitchSelectedFrames() {
        var picked = []
        var list = filmStoryboardFrames
        for (var i = 0; i < selectedStitchIds.length; ++i) {
            for (var j = 0; j < list.length; ++j) {
                if (list[j].id === selectedStitchIds[i]) {
                    picked.push(list[j])
                    break
                }
            }
        }
        if (picked.length > 0) {
            hub.stitchScrapbookFrames(picked, editTitle || activeData.title || "")
        }
    }

    function triggerAudioClip(randomMode) {
        if (!hasPlayablePath) return
        ticketAudio.setLoading(true)
        var ts = randomMode ? -1.0 : (liveStillTimestampSec >= 0 ? liveStillTimestampSec : -1.0)
        hub.extractTicketAudioClip(ticketId, String(activeData.path), editTitle || String(activeData.title || ""), ts, !!randomMode, 20.0)
    }

    function triggerCleanCapture(action) {
        exportingClean = true
        pendingExportAction = action
        tiltNormX = 0.0
        tiltNormY = 0.0
        captureDelay.restart()
        captureSafetyTimer.restart()
    }

    SequentialAnimation {
        id: reEmbossAnim
        NumberAnimation { target: showcase; property: "pressWipeAmt"; from: 0.02; to: 0.98; duration: 480; easing.type: Easing.OutCubic }
        ScriptAction { script: showcase.pressWipeAmt = 0.0 }
    }

    Timer {
        id: captureDelay
        interval: 40; repeat: false
        onTriggered: {
            if (showcase.pendingExportAction === "copy") {
                desktop.copyItemImage(showcaseTicketSurface)
            } else if (showcase.pendingExportAction === "png") {
                desktop.exportItemToPng(showcaseTicketSurface, showcase.editTitle || showcase.activeData.title || "ticket", false)
            }
            showcase.pendingExportAction = ""
        }
    }

    Timer {
        id: captureSafetyTimer
        interval: 1500; repeat: false
        onTriggered: showcase.exportingClean = false
    }

    Connections {
        target: desktop
        function onItemGrabFinished() {
            if (showcase.exportingClean) {
                captureSafetyTimer.stop()
                showcase.exportingClean = false
            }
        }
    }

    Connections {
        target: hub
        function onTicketAudioClipReady(ok, tid, title, audioPath, timestampSec, clipDurationSec, waveform, errorMsg) {
            if (!showcase.open || tid !== showcase.ticketId) return
            ticketAudio.setLoading(false)
            if (ok && audioPath && audioPath.length > 0) {
                showcase.currentWaveform = waveform || []
                ticketAudio.playClip(tid, title, audioPath, timestampSec, showcase.currentWaveform)
                waveformCanvas.requestPaint()
            }
        }
    }

    // Continuous 30fps visualizer refresh while audio tab is open (zero idle wakeups when closed!)
    Timer {
        id: vizTickTimer
        interval: 33
        running: showcase.open && showcase.activeTab === "audio" && !Theme.reducedMotion
        repeat: true
        onTriggered: {
            showcase.vizPhase += ticketAudio.playing ? (0.045 + ticketAudio.energyLevel * 0.08) : 0.015
            mobiusCanvas.requestPaint()
            if (ticketAudio.playing) waveformCanvas.requestPaint()
        }
    }

    // Dimmed cinema backdrop
    Rectangle {
        anchors.fill: parent
        color: Theme.darkMode ? "#e0050609" : "#bd0a0c12"
        MouseArea {
            anchors.fill: parent
            enabled: showcase.open
            onClicked: showcase.dismiss()
        }
    }

    // =========================================================================
    // TWO-COLUMN INTEGRATED COLLECTOR STAGE
    // =========================================================================
    Item {
        id: stageContainer
        anchors.centerIn: parent
        width: Math.min(1120, parent.width - 40)
        height: Math.min(648, parent.height - 44)
        scale: showcase.open ? 1.0 : 0.94
        transform: Translate {
            y: showcase.open ? 0 : 16
            Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: showcase.open ? Theme.durSlow : Theme.durFast; easing.type: Easing.OutQuint } }
        }
        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: showcase.open ? Theme.durSlow : Theme.durFast; easing.type: Easing.OutQuint } }

        // Absorb clicks inside stage
        MouseArea { anchors.fill: parent }

        RowLayout {
            anchors.fill: parent
            spacing: showcase.isCompact ? 16 : 24

            readonly property real leftColW: showcase.isCompact ? Math.min(410, Math.round(stageContainer.width * 0.44)) : 468

            // =================================================================
            // LEFT COLUMN: INTERACTIVE 3D PHYSICAL TICKET + CORE ACTIONS
            // =================================================================
            ColumnLayout {
                Layout.fillWidth: false
                Layout.preferredWidth: parent.leftColW
                Layout.minimumWidth: parent.leftColW
                Layout.maximumWidth: parent.leftColW
                Layout.fillHeight: true
                spacing: 14

                Item { Layout.fillHeight: true; Layout.maximumHeight: 16 }

                // Collector Ticket Surface with 3D Tilt & Real-Time GPU 6-Material Shader
                Item {
                    Layout.fillWidth: true
                    Layout.preferredHeight: showcaseTicketSurface.height

                    Rectangle {
                        anchors.fill: parent; anchors.margins: -8; radius: 24
                        color: showcase.badgeFg
                        opacity: showcase.open ? 0.14 : 0.0
                        Behavior on color { ColorAnimation { duration: 280 } }
                    }

                    Rectangle {
                        id: showcaseTicketSurface
                        width: parent.width
                        height: ticketBodyCol.implicitHeight
                        radius: 18
                        color: showcase.cardBg
                        border.width: 1; border.color: showcase.cardBorder
                        clip: true
                        Behavior on color { ColorAnimation { duration: 260 } }
                        Behavior on border.color { ColorAnimation { duration: 220 } }

                        transform: [
                            Rotation {
                                origin.x: showcaseTicketSurface.width * 0.5; origin.y: showcaseTicketSurface.height * 0.5
                                axis { x: 0; y: 1; z: 0 }
                                angle: (!Theme.reducedMotion && !showcase.exportingClean && showcase.cardHovered) ? (showcase.tiltNormX * 5.2) : 0
                                Behavior on angle { enabled: !Theme.reducedMotion; NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                            },
                            Rotation {
                                origin.x: showcaseTicketSurface.width * 0.5; origin.y: showcaseTicketSurface.height * 0.5
                                axis { x: 1; y: 0; z: 0 }
                                angle: (!Theme.reducedMotion && !showcase.exportingClean && showcase.cardHovered) ? (-showcase.tiltNormY * 3.8) : 0
                                Behavior on angle { enabled: !Theme.reducedMotion; NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                            }
                        ]

                        MouseArea {
                            anchors.fill: parent; hoverEnabled: true
                            onEntered: showcase.cardHovered = true
                            onExited: { showcase.cardHovered = false; showcase.tiltNormX = 0.0; showcase.tiltNormY = 0.0 }
                            onPositionChanged: function(m) {
                                showcase.tiltNormX = Math.max(-1.0, Math.min(1.0, (m.x / Math.max(1, width)) * 2.0 - 1.0))
                                showcase.tiltNormY = Math.max(-1.0, Math.min(1.0, (m.y / Math.max(1, height)) * 2.0 - 1.0))
                            }
                        }

                        // Velvet silver inner filigree
                        Rectangle {
                            visible: showcase.isVelvet
                            anchors.fill: parent; anchors.margins: 6; radius: 13
                            color: "transparent"; border.width: 1; border.color: "#2be2e8f0"; z: 8
                        }

                        // 35mm Sprocket Strip
                        Row {
                            visible: showcase.isFilm
                            anchors.top: parent.top; anchors.topMargin: 5; anchors.horizontalCenter: parent.horizontalCenter
                            spacing: 18; z: 8
                            Repeater { model: 16; Rectangle { width: 9; height: 4; radius: 1.5; color: "#44fbbf24" } }
                        }

                        // Boarding-pass tear notches
                        Rectangle {
                            x: -9; y: stillFrameBox.height + infoBlock.implicitHeight - 8
                            width: 18; height: 18; radius: 9
                            color: "#090b10"; border.width: 1; border.color: showcase.cardBorder; z: 9
                        }
                        Rectangle {
                            x: parent.width - 9; y: stillFrameBox.height + infoBlock.implicitHeight - 8
                            width: 18; height: 18; radius: 9
                            color: "#090b10"; border.width: 1; border.color: showcase.cardBorder; z: 9
                        }

                        Column {
                            id: ticketBodyCol
                            width: parent.width
                            spacing: 0

                            // 1. Widescreen Movie Still
                            Item {
                                id: stillFrameBox
                                width: parent.width
                                height: showcase.isCompact ? 156 : 196
                                clip: true

                                Rectangle {
                                    anchors.fill: parent
                                    gradient: Gradient {
                                        GradientStop { position: 0.0; color: showcase.isSwiss ? "#283044" : "#152036" }
                                        GradientStop { position: 1.0; color: showcase.isSwiss ? "#161a24" : "#0b0f18" }
                                    }
                                }
                                Image {
                                    id: showcaseStillImg
                                    anchors.fill: parent
                                    source: showcase.stillUrl
                                    fillMode: Image.PreserveAspectCrop
                                    asynchronous: true; cache: true; sourceSize.width: 1280; smooth: true
                                }
                                Column {
                                    visible: showcaseStillImg.status !== Image.Ready
                                    anchors.centerIn: parent; spacing: 6
                                    VectorIcon { anchors.horizontalCenter: parent.horizontalCenter; name: "ticket"; size: 28; color: "#55ffffff" }
                                    Text { anchors.horizontalCenter: parent.horizontalCenter; text: "LUMACINEMA · COLLECTOR PASS"; color: "#66ffffff"; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold }
                                }
                                Rectangle {
                                    anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right; height: 56
                                    gradient: Gradient { GradientStop { position: 0.0; color: "#a807090d" } GradientStop { position: 1.0; color: "#0007090d" } }
                                }
                                Rectangle {
                                    anchors.bottom: parent.bottom; anchors.left: parent.left; anchors.right: parent.right; height: 68
                                    gradient: Gradient { GradientStop { position: 0.0; color: "#00000000" } GradientStop { position: 1.0; color: showcase.cardBg } }
                                }
                                Row {
                                    anchors.top: parent.top; anchors.left: parent.left
                                    anchors.topMargin: showcase.isFilm ? 15 : 12; anchors.leftMargin: 16
                                    spacing: 8
                                    Rectangle {
                                        height: 20; width: shAdmit.implicitWidth + 14; radius: 5
                                        color: showcase.badgeBg; border.width: 1; border.color: showcase.cardBorder
                                        Text {
                                            id: shAdmit; anchors.centerIn: parent
                                            text: showcase.isFilm ? "35MM · REEL" : (showcase.isSwiss ? "CRITERION" : (showcase.isHanken ? "映画鑑賞券" : (showcase.isHolo ? "HOLO · PRISM" : (showcase.isVelvet ? "VELVET · AG" : "IMAX · LASER"))))
                                            color: showcase.badgeFg; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                                        }
                                    }
                                    Rectangle {
                                        height: 20; width: shSerial.implicitWidth + 12; radius: 5
                                        color: "#960a0c12"
                                        Text {
                                            id: shSerial; anchors.centerIn: parent
                                            text: "L-" + (showcase.serialIndex >= 1000 ? String(showcase.serialIndex) : ("000" + showcase.serialIndex).slice(-3)) + " · " + (showcase.activeData.watchedAt || "")
                                            color: "#e2e6ef"; font.family: Theme.fontMono; font.pixelSize: 9
                                        }
                                    }
                                }
                            }

                            // 2. Title, Rating, Specs & Note
                            Column {
                                id: infoBlock
                                width: parent.width - 36
                                anchors.horizontalCenter: parent.horizontalCenter
                                topPadding: 6; bottomPadding: 14; spacing: 6

                                Row {
                                    width: parent.width; spacing: 8
                                    Text {
                                        text: showcase.editTitle || showcase.activeData.title || "Cinema Ticket"
                                        color: showcase.titleColor
                                        font.family: Theme.fontSans; font.pixelSize: 19; font.weight: Font.Bold
                                        elide: Text.ElideRight; width: parent.width - 90
                                    }
                                    Text {
                                        text: "★".repeat(Math.max(1, Math.min(5, showcase.editRating)))
                                        color: showcase.starColor; font.pixelSize: 14
                                        width: 82; horizontalAlignment: Text.AlignRight; anchors.verticalCenter: parent.verticalCenter
                                    }
                                }
                                Text {
                                    width: parent.width
                                    text: (showcase.activeData.specs || "LumaCinema") + (showcase.liveStillTimestampSec >= 0 ? ("  ·  TC " + Theme.formatTime(showcase.liveStillTimestampSec)) : "")
                                    color: showcase.mutedColor; font.family: Theme.fontMono; font.pixelSize: 10; elide: Text.ElideRight
                                }
                                Text {
                                    width: parent.width
                                    text: showcase.editNote || "LumaCinema 观影留念"
                                    color: showcase.bodyColor; font.family: Theme.fontSans; font.pixelSize: 12
                                    lineHeight: 1.45; wrapMode: Text.Wrap; maximumLineCount: 2; elide: Text.ElideRight
                                }
                            }

                            // 3. Perforation Line
                            Row {
                                width: parent.width - 30; anchors.horizontalCenter: parent.horizontalCenter
                                spacing: 5; clip: true; height: 2
                                Repeater { model: 46; Rectangle { width: 5; height: 1; color: showcase.perfColor; opacity: 0.78 } }
                            }

                            // 4. 96-Slice Linear Barcode OR Concentric Vinyl Color DNA Ring
                            Column {
                                width: parent.width - 36; anchors.horizontalCenter: parent.horizontalCenter
                                topPadding: 12; bottomPadding: 14; spacing: 8

                                Item {
                                    visible: !showcase.barcodeRingMode
                                    width: parent.width; height: 34
                                    Rectangle {
                                        anchors.fill: parent; radius: 6; clip: true; color: "#0e1017"
                                        Canvas {
                                            id: showcaseLinearCanvas
                                            anchors.fill: parent
                                            onWidthChanged: requestPaint()
                                            Connections {
                                                target: showcase
                                                function onBarcodeListChanged() { showcaseLinearCanvas.requestPaint() }
                                                function onOpenChanged() { if (showcase.open) showcaseLinearCanvas.requestPaint() }
                                            }
                                            onPaint: {
                                                var ctx = getContext("2d")
                                                ctx.clearRect(0, 0, width, height)
                                                var list = showcase.barcodeList
                                                if (!list || list.length === 0 || width <= 0) return
                                                var step = width / list.length
                                                for (var i = 0; i < list.length; ++i) {
                                                    ctx.fillStyle = String(list[i])
                                                    ctx.fillRect(Math.floor(i * step), 0, Math.ceil(step) + 1, height)
                                                }
                                            }
                                        }
                                    }
                                    Rectangle { anchors.fill: parent; radius: 6; color: "transparent"; border.width: 1; border.color: showcase.cardBorder }
                                }

                                Item {
                                    visible: showcase.barcodeRingMode
                                    width: parent.width; height: 96
                                    Canvas {
                                        id: showcaseRingCanvas
                                        width: 92; height: 92; anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                        Connections {
                                            target: showcase
                                            function onBarcodeListChanged() { showcaseRingCanvas.requestPaint() }
                                            function onBarcodeRingModeChanged() { if (showcase.barcodeRingMode) showcaseRingCanvas.requestPaint() }
                                            function onOpenChanged() { if (showcase.open && showcase.barcodeRingMode) showcaseRingCanvas.requestPaint() }
                                        }
                                        onPaint: {
                                            var ctx = getContext("2d")
                                            ctx.clearRect(0, 0, width, height)
                                            var list = showcase.barcodeList
                                            if (!list || list.length === 0) return
                                            var cx = width * 0.5, cy = height * 0.5
                                            var outerR = Math.min(cx, cy) - 2, innerR = outerR * 0.24
                                            var ringW = (outerR - innerR) / list.length
                                            for (var i = 0; i < list.length; ++i) {
                                                ctx.beginPath(); ctx.arc(cx, cy, Math.max(1, outerR - (i + 0.5) * ringW), 0, Math.PI * 2)
                                                ctx.strokeStyle = String(list[i]); ctx.lineWidth = Math.max(1.2, ringW + 0.6); ctx.stroke()
                                            }
                                            ctx.beginPath(); ctx.arc(cx, cy, innerR * 0.88, 0, Math.PI * 2)
                                            ctx.fillStyle = String(showcase.cardBg); ctx.fill()
                                            ctx.strokeStyle = String(showcase.cardBorder); ctx.lineWidth = 1; ctx.stroke()
                                        }
                                    }
                                    Column {
                                        anchors.left: showcaseRingCanvas.right; anchors.leftMargin: 14; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 4
                                        Text { text: "VINYL COLOR RING · " + Math.max(12, showcase.barcodeList.length) + " SLICES"; color: showcase.badgeFg; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold }
                                        Text { width: parent.width; wrapMode: Text.Wrap; text: "外圈 00:00 → 中心片尾 · Oklab 感知光影年轮"; color: showcase.mutedColor; font.pixelSize: 11 }
                                    }
                                }

                                Item {
                                    width: parent.width; height: 14
                                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "00:00"; color: showcase.mutedColor; font.family: Theme.fontMono; font.pixelSize: 9; opacity: 0.85 }
                                    Text { anchors.horizontalCenter: parent.horizontalCenter; anchors.verticalCenter: parent.verticalCenter; text: "LUMACINEMA · COLLECTOR PASS"; color: showcase.mutedColor; font.family: Theme.fontMono; font.pixelSize: 9; opacity: 0.72 }
                                    Text { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "END · " + Math.max(12, showcase.barcodeList.length) + "F"; color: showcase.mutedColor; font.family: Theme.fontMono; font.pixelSize: 9; opacity: 0.85 }
                                }
                            }
                        }

                        // Real-time GPU 6-Material Shader + Hot-Foil Re-Emboss Wipe
                        ShaderEffect {
                            visible: !Theme.reducedMotion
                            z: 10
                            anchors.fill: parent; anchors.margins: 1
                            property real materialMode: showcase.shaderMaterialMode
                            property real tiltX: showcase.exportingClean ? 0.25 : showcase.tiltNormX
                            property real tiltY: showcase.exportingClean ? -0.15 : showcase.tiltNormY
                            property real hoverAmt: showcase.exportingClean ? 0.55 : (showcase.cardHovered ? 1.0 : 0.44)
                            property real pressWipe: showcase.pressWipeAmt
                            property real photoFlash: 0.0
                            property vector2d cardSize: Qt.vector2d(width, height)
                            property color accentColor: showcase.ticketAccent
                            fragmentShader: "qrc:/luma/ticket_material.frag.qsb"
                        }
                    }
                }

                // Core Ticket Action Bar (Replay / Jump to Scene / Ring Toggle / Download 2x PNG / Copy)
                Flow {
                    Layout.fillWidth: true
                    spacing: 8

                    IconButton {
                        visible: showcase.hasPlayablePath
                        iconName: "play"; label: "重温全片"; accentFilled: true; compact: true
                        onClicked: {
                            var d = showcase.activeData
                            ticketAudio.stop()
                            showcase.dismiss()
                            showcase.playRequested(d.path, 0, showcase.editTitle || d.title || "", d.sourceId || 0)
                        }
                    }
                    IconButton {
                        visible: showcase.hasPlayablePath && showcase.liveStillTimestampSec >= 2.0
                        iconName: "clock"; label: "从此帧重温 (" + Theme.formatTime(showcase.liveStillTimestampSec) + ")"
                        compact: true; onDarkSurface: true; outlined: true
                        onClicked: {
                            var d = showcase.activeData
                            ticketAudio.stop()
                            showcase.dismiss()
                            showcase.playRequested(d.path, showcase.liveStillTimestampSec, showcase.editTitle || d.title || "", d.sourceId || 0)
                        }
                    }
                    IconButton {
                        iconName: "aperture"
                        label: showcase.barcodeRingMode ? "条形色带" : "黑胶色环"
                        active: showcase.barcodeRingMode; compact: true; onDarkSurface: true; outlined: true
                        onClicked: showcase.barcodeRingMode = !showcase.barcodeRingMode
                    }
                    IconButton {
                        iconName: "download"; label: "下载 2× PNG"; compact: true; onDarkSurface: true; outlined: true
                        onClicked: showcase.triggerCleanCapture("png")
                    }
                    IconButton {
                        iconName: "copy"; label: "复制"; compact: true; onDarkSurface: true; outlined: true
                        onClicked: showcase.triggerCleanCapture("copy")
                    }
                }

                Item { Layout.fillHeight: true }
            }

            // =================================================================
            // RIGHT COLUMN: INTEGRATED 3-TAB COLLECTOR INSPECTOR PANEL
            // (1. 检视与材质  |  2. 分镜本  |  3. 原声回响)
            // =================================================================
            Rectangle {
                Layout.fillWidth: true
                Layout.minimumWidth: 360
                Layout.fillHeight: true
                radius: 14
                color: "#f20d0f15"
                border.width: 1
                border.color: "#2cffffff"
                clip: true

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 18
                    spacing: 14

                    // Inspector Header + 3 Tabs + Close
                    Item {
                        Layout.fillWidth: true
                        Layout.preferredHeight: 34

                        SegmentedControl {
                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                            width: Math.min(parent.width - 44, 344); height: 32; onDarkSurface: true
                            currentValue: showcase.activeTab
                            options: [
                                { value: "inspect",    label: "检视与材质" },
                                { value: "storyboard", label: "分镜本 (" + showcase.filmStoryboardFrames.length + ")" },
                                { value: "audio",      label: "原声回响" }
                            ]
                            onSelected: function(v) {
                                showcase.activeTab = v
                                if (v === "storyboard") hub.refreshScrapbook()
                                if (v === "audio") {
                                    mobiusCanvas.requestPaint()
                                    waveformCanvas.requestPaint()
                                }
                            }
                        }

                        IconButton {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                            iconName: "close"; compact: true; onDarkSurface: true; outlined: true
                            tooltip: "关闭 (Esc)"
                            onClicked: showcase.dismiss()
                        }
                    }

                    // ---------------------------------------------------------
                    // TAB 1: 检视与材质 (Live 6-Material Re-Emboss + Edit Metadata)
                    // ---------------------------------------------------------
                    Flickable {
                        visible: showcase.activeTab === "inspect"
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        contentWidth: width
                        contentHeight: inspectCol.implicitHeight
                        clip: true
                        boundsBehavior: Flickable.StopAtBounds

                        Column {
                            id: inspectCol
                            width: parent.width
                            spacing: 16

                            // 6-Material Live Switcher (rolls new material right across the ticket!)
                            Column {
                                width: parent.width; spacing: 8
                                Text {
                                    text: "PHYSICAL STOCK · 实体材质工艺（点击实时重压）"
                                    color: "#d4b375"; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold; font.letterSpacing: 1.2
                                }
                                Grid {
                                    width: parent.width; columns: 3; columnSpacing: 8; rowSpacing: 8
                                    Repeater {
                                        model: showcase.materialCatalog
                                        Rectangle {
                                            id: matCell
                                            required property var modelData
                                            readonly property bool sel: showcase.liveMaterial === modelData.id
                                            width: Math.floor((inspectCol.width - 16) / 3)
                                            height: 46; radius: 8
                                            color: sel ? "#26e6c27a" : (mMa.containsMouse ? "#1affffff" : "#0effffff")
                                            border.width: sel ? 1.5 : 1
                                            border.color: sel ? modelData.rim : "#22ffffff"
                                            Row {
                                                anchors.fill: parent; anchors.margins: 8; spacing: 8
                                                Rectangle {
                                                    width: 18; height: 28; radius: 4
                                                    color: matCell.modelData.swatch; border.width: 1.5; border.color: matCell.modelData.rim
                                                    anchors.verticalCenter: parent.verticalCenter
                                                }
                                                Column {
                                                    width: parent.width - 26; anchors.verticalCenter: parent.verticalCenter; spacing: 1
                                                    Text { width: parent.width; text: matCell.modelData.name; color: "#f5f4f0"; font.pixelSize: 11; font.weight: Font.DemiBold; elide: Text.ElideRight }
                                                    Text { width: parent.width; text: matCell.modelData.tag; color: "#8c93a3"; font.family: Theme.fontMono; font.pixelSize: 8; elide: Text.ElideRight }
                                                }
                                            }
                                            MouseArea {
                                                id: mMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                                onClicked: showcase.applyMaterialChange(matCell.modelData.id)
                                            }
                                        }
                                    }
                                }
                            }

                            Rectangle { width: parent.width; height: 1; color: "#1affffff" }

                            // Inline Metadata Editor (Title, 5-Star Rating, Collector Note)
                            Column {
                                width: parent.width; spacing: 10
                                Text {
                                    text: "ARCHIVE RECORD · 票面题记与评分"
                                    color: "#9aa2b1"; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold; font.letterSpacing: 1.2
                                }
                                Rectangle {
                                    width: parent.width; height: 34; radius: 8
                                    color: "#14ffffff"; border.width: 1; border.color: titleEditIn.activeFocus ? "#e6c27a" : "#22ffffff"
                                    TextInput {
                                        id: titleEditIn
                                        anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 10
                                        verticalAlignment: TextInput.AlignVCenter
                                        text: showcase.editTitle
                                        color: "#f5f4f0"; font.pixelSize: 13; font.weight: Font.Medium; clip: true
                                        onTextChanged: showcase.editTitle = text
                                    }
                                }
                                Row {
                                    spacing: 10
                                    Text { text: "评分"; color: "#9aa2b1"; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                                    Row {
                                        spacing: 4; anchors.verticalCenter: parent.verticalCenter
                                        Repeater {
                                            model: 5
                                            Text {
                                                required property int index
                                                text: "★"; font.pixelSize: 18
                                                color: (index + 1) <= showcase.editRating ? "#f3d285" : "#3a3f4a"
                                                MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: showcase.editRating = index + 1 }
                                            }
                                        }
                                    }
                                }
                                Rectangle {
                                    width: parent.width; height: 70; radius: 8
                                    color: "#14ffffff"; border.width: 1; border.color: noteEditIn.activeFocus ? "#e6c27a" : "#22ffffff"
                                    TextEdit {
                                        id: noteEditIn
                                        anchors.fill: parent; anchors.margins: 10
                                        text: showcase.editNote
                                        color: "#e2e6ef"; font.pixelSize: 12; wrapMode: TextEdit.Wrap; clip: true
                                        onTextChanged: showcase.editNote = text
                                    }
                                }
                                Row {
                                    spacing: 8
                                    IconButton {
                                        iconName: "check"; label: "保存修改"; compact: true; accentFilled: true
                                        onClicked: showcase.saveMetadataEdits()
                                    }
                                    IconButton {
                                        iconName: "trash"; label: "删除票根"; compact: true; onDarkSurface: true; outlined: true
                                        onClicked: {
                                            var id = showcase.ticketId
                                            var ttl = showcase.editTitle || showcase.activeData.title || ""
                                            showcase.dismiss()
                                            showcase.deleteRequested(id, ttl)
                                        }
                                    }
                                }
                            }

                            // Quick jump shortcuts to Storyboard & Audio tabs
                            Rectangle {
                                width: parent.width; height: 54; radius: 10
                                color: "#14ffffff"; border.width: 1; border.color: "#22ffffff"
                                Row {
                                    anchors.fill: parent; anchors.margins: 10; spacing: 10
                                    IconButton {
                                        visible: showcase.hasPlayablePath
                                        iconName: "music"; label: "聆听影片原声 / 随机声音"
                                        compact: true; onDarkSurface: true; outlined: true
                                        anchors.verticalCenter: parent.verticalCenter
                                        onClicked: {
                                            showcase.activeTab = "audio"
                                            if (!showcase.isThisTicketAudio) showcase.triggerAudioClip(false)
                                        }
                                    }
                                    IconButton {
                                        iconName: "film"; label: "查看分镜本 (" + showcase.filmStoryboardFrames.length + ")"
                                        compact: true; onDarkSurface: true; outlined: true
                                        anchors.verticalCenter: parent.verticalCenter
                                        onClicked: showcase.activeTab = "storyboard"
                                    }
                                }
                            }
                        }
                    }

                    // ---------------------------------------------------------
                    // TAB 2: 分镜本 (INTEGRATED STORYBOARD BOOK FOR THIS TICKET!)
                    // ---------------------------------------------------------
                    ColumnLayout {
                        visible: showcase.activeTab === "storyboard"
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        spacing: 10

                        // Empty storyboard state
                        Rectangle {
                            visible: showcase.filmStoryboardFrames.length === 0
                            Layout.fillWidth: true; Layout.fillHeight: true; radius: 10
                            color: "#0effffff"; border.width: 1; border.color: "#1effffff"
                            Column {
                                anchors.centerIn: parent; width: parent.width - 40; spacing: 10
                                VectorIcon { anchors.horizontalCenter: parent.horizontalCenter; name: "film"; size: 28; color: "#7c8494" }
                                Text {
                                    width: parent.width; horizontalAlignment: Text.AlignHCenter
                                    text: "这张票根尚未关联分镜剧照"
                                    color: "#f5f4f0"; font.pixelSize: 13; font.weight: Font.DemiBold
                                }
                                Text {
                                    width: parent.width; horizontalAlignment: Text.AlignHCenter; wrapMode: Text.Wrap
                                    text: "锻造票根时勾选「其余 9 帧存入分镜本」，或在播放影片时按 Shift+G 定格名场面，都会自动收录到这张票根的专属分镜本里。"
                                    color: "#9aa2b1"; font.pixelSize: 11; lineHeight: 1.5
                                }
                            }
                        }

                        // Enlarged Selected Storyboard Lightbox Frame
                        Rectangle {
                            id: boardHeroBox
                            visible: showcase.filmStoryboardFrames.length > 0
                            Layout.fillWidth: true
                            Layout.preferredHeight: 196
                            radius: 10; clip: true; color: "#090b10"
                            border.width: 1; border.color: "#38e6c27a"

                            readonly property var curFrame: (showcase.selectedBoardIdx >= 0 && showcase.selectedBoardIdx < showcase.filmStoryboardFrames.length)
                                                            ? showcase.filmStoryboardFrames[showcase.selectedBoardIdx]
                                                            : (showcase.filmStoryboardFrames.length > 0 ? showcase.filmStoryboardFrames[0] : null)

                            Image {
                                anchors.fill: parent
                                source: (boardHeroBox.curFrame && boardHeroBox.curFrame.imagePath) ? ("file://" + boardHeroBox.curFrame.imagePath) : ""
                                fillMode: Image.PreserveAspectCrop; asynchronous: true; sourceSize.width: 840
                            }
                            Rectangle {
                                anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom; height: 64
                                gradient: Gradient { GradientStop { position: 0.0; color: "#0007090d" } GradientStop { position: 1.0; color: "#e607090d" } }
                            }
                            Row {
                                anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                                anchors.margins: 10; spacing: 8
                                Text {
                                    text: boardHeroBox.curFrame ? ("TC " + Theme.formatTime(boardHeroBox.curFrame.timestampSec || 0)) : ""
                                    color: "#f3d285"; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.Bold
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                                Text {
                                    width: Math.max(40, parent.width - 270)
                                    text: (boardHeroBox.curFrame && boardHeroBox.curFrame.subtitleText) ? ("「" + boardHeroBox.curFrame.subtitleText + "」") : "典藏分镜静帧"
                                    color: "#e2e6ef"; font.pixelSize: 11; elide: Text.ElideRight
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                                IconButton {
                                    iconName: "play"; label: "从此帧播放"; compact: true; buttonHeight: 26; accentFilled: true
                                    onClicked: {
                                        if (!boardHeroBox.curFrame) return
                                        var ts = Number(boardHeroBox.curFrame.timestampSec || 0)
                                        var d = showcase.activeData
                                        ticketAudio.stop()
                                        showcase.dismiss()
                                        showcase.playRequested(d.path, ts, showcase.editTitle || d.title || "", d.sourceId || 0)
                                    }
                                }
                                IconButton {
                                    iconName: "camera"; label: "设为票面"; compact: true; buttonHeight: 26; onDarkSurface: true; outlined: true
                                    onClicked: showcase.setStoryboardFrameAsCover(boardHeroBox.curFrame)
                                }
                            }
                        }

                        // Storyboard Stitch Bar
                        Row {
                            visible: showcase.filmStoryboardFrames.length > 0
                            Layout.fillWidth: true
                            spacing: 8
                            Text {
                                text: "共 " + showcase.filmStoryboardFrames.length + " 帧分镜 · 点击切换预览，点左上角 + 勾选 2～4 帧拼接长图"
                                color: "#9aa2b1"; font.pixelSize: 11
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            IconButton {
                                visible: showcase.selectedStitchIds.length > 0
                                iconName: "download"
                                label: "拼接长图 (" + showcase.selectedStitchIds.length + ")"
                                compact: true; buttonHeight: 26; accentFilled: true
                                onClicked: showcase.stitchSelectedFrames()
                            }
                        }

                        // 35mm Contact Sheet Grid of All Storyboard Stills for this Ticket
                        GridView {
                            visible: showcase.filmStoryboardFrames.length > 0
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            clip: true
                            boundsBehavior: Flickable.StopAtBounds
                            cellWidth: Math.max(146, Math.floor(width / 3))
                            cellHeight: 108
                            model: showcase.filmStoryboardFrames

                            delegate: Item {
                                id: sbCell
                                required property int index
                                required property var modelData
                                readonly property bool isCur: showcase.selectedBoardIdx === index
                                readonly property int pickIdx: showcase.selectedStitchIds.indexOf(modelData.id)
                                width: GridView.view.cellWidth
                                height: GridView.view.cellHeight

                                Rectangle {
                                    anchors.fill: parent; anchors.rightMargin: 8; anchors.bottomMargin: 8
                                    radius: 7; clip: true; color: "#0b0d13"
                                    border.width: sbCell.isCur ? 2 : 1
                                    border.color: sbCell.isCur ? "#f3d285" : "#26ffffff"

                                    Image {
                                        anchors.fill: parent
                                        source: sbCell.modelData.imagePath ? ("file://" + sbCell.modelData.imagePath) : ""
                                        fillMode: Image.PreserveAspectCrop; asynchronous: true; sourceSize.width: 320
                                    }

                                    // 5-Color Oklab micro-swatch bar along bottom edge
                                    Row {
                                        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom; height: 4
                                        Repeater {
                                            model: (sbCell.modelData.palette && sbCell.modelData.palette.length > 0) ? sbCell.modelData.palette : []
                                            Rectangle {
                                                required property string modelData
                                                width: parent.width / Math.max(1, (sbCell.modelData.palette || []).length)
                                                height: 4; color: modelData
                                            }
                                        }
                                    }

                                    // Timecode tag bottom-right
                                    Rectangle {
                                        anchors.right: parent.right; anchors.bottom: parent.bottom; anchors.rightMargin: 5; anchors.bottomMargin: 7
                                        height: 16; width: sbTc.implicitWidth + 8; radius: 3; color: "#cc07090e"
                                        Text { id: sbTc; anchors.centerIn: parent; text: Theme.formatTime(sbCell.modelData.timestampSec || 0); color: "#f5d07a"; font.family: Theme.fontMono; font.pixelSize: 9 }
                                    }

                                    MouseArea {
                                        anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                        onClicked: showcase.selectedBoardIdx = sbCell.index
                                    }

                                    // Top-left stitch selection dot
                                    Rectangle {
                                        anchors.top: parent.top; anchors.left: parent.left; anchors.margins: 5
                                        width: 20; height: 20; radius: 10
                                        color: sbCell.pickIdx >= 0 ? "#f3d285" : "#99090b10"
                                        border.width: 1; border.color: sbCell.pickIdx >= 0 ? "#fef08a" : "#66ffffff"
                                        Text {
                                            anchors.centerIn: parent
                                            text: sbCell.pickIdx >= 0 ? String(sbCell.pickIdx + 1) : "+"
                                            color: sbCell.pickIdx >= 0 ? "#111318" : "#ffffff"
                                            font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold
                                        }
                                        MouseArea {
                                            anchors.fill: parent; anchors.margins: -3; cursorShape: Qt.PointingHandCursor
                                            onClicked: showcase.toggleStitchPick(sbCell.modelData.id)
                                        }
                                    }
                                }
                            }
                        }
                    }

                    // ---------------------------------------------------------
                    // TAB 3: 原声回响 (GAME-GRADE MÖBIUS SIGNAL RING + REAL FILM AUDIO!)
                    // ---------------------------------------------------------
                    ColumnLayout {
                        visible: showcase.activeTab === "audio"
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        spacing: 12

                        // Centerpiece: RhineLab Möbius Signal Ring + Reverse-1999 Brass Radial Visualizer
                        Rectangle {
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            radius: 12
                            color: "#090b10"
                            border.width: 1
                            border.color: ticketAudio.playing ? "#55e6c27a" : "#1effffff"
                            clip: true

                            // Subtle ambient still glow behind the Möbius Visualizer
                            Image {
                                anchors.fill: parent
                                source: showcase.stillUrl
                                fillMode: Image.PreserveAspectCrop
                                opacity: ticketAudio.playing ? 0.22 : 0.10
                                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 400 } }
                            }
                            Rectangle { anchors.fill: parent; color: "#cc080a0f" }

                            Canvas {
                                id: mobiusCanvas
                                anchors.fill: parent
                                onWidthChanged: requestPaint()
                                onHeightChanged: requestPaint()
                                onPaint: {
                                    var ctx = getContext("2d")
                                    ctx.clearRect(0, 0, width, height)
                                    var cx = width * 0.5
                                    var cy = height * 0.5
                                    var baseR = Math.min(width, height) * 0.30
                                    var energy = showcase.isThisTicketAudio && ticketAudio.playing ? ticketAudio.energyLevel : 0.08
                                    var bands = (showcase.isThisTicketAudio && ticketAudio.spectrumBands && ticketAudio.spectrumBands.length >= 16)
                                                ? ticketAudio.spectrumBands : []
                                    var t = showcase.vizPhase

                                    // 1. Outer Reverse:1999 Brass Astrolabe Dial + 36 Precision Ticks
                                    ctx.strokeStyle = "rgba(214, 177, 102, 0.24)"
                                    ctx.lineWidth = 1
                                    ctx.beginPath()
                                    ctx.arc(cx, cy, baseR * 1.32, 0, Math.PI * 2)
                                    ctx.stroke()

                                    for (var k = 0; k < 36; ++k) {
                                        var ang = (k / 36.0) * Math.PI * 2 + t * 0.12
                                        var major = (k % 3 === 0)
                                        var tickLen = major ? 9 : 4
                                        ctx.strokeStyle = major ? "rgba(243, 210, 133, 0.45)" : "rgba(214, 177, 102, 0.18)"
                                        ctx.beginPath()
                                        ctx.moveTo(cx + Math.cos(ang) * (baseR * 1.32 - tickLen), cy + Math.sin(ang) * (baseR * 1.32 - tickLen))
                                        ctx.lineTo(cx + Math.cos(ang) * (baseR * 1.32), cy + Math.sin(ang) * (baseR * 1.32))
                                        ctx.stroke()
                                    }

                                    // 2. 32 Symmetric Real-Spectrum Brass Radial Bars (driven by authentic extracted RMS!)
                                    var barCount = 32
                                    for (var b = 0; b < barCount; ++b) {
                                        var bi = b % 16
                                        var bv = bands.length > bi ? Number(bands[bi]) : (0.12 + 0.06 * Math.sin(t * 2.0 + b * 0.5))
                                        var bAng = (b / barCount) * Math.PI * 2 - Math.PI * 0.5
                                        var inner = baseR * (0.76 + energy * 0.06)
                                        var barLen = 6 + bv * (baseR * 0.48)
                                        ctx.strokeStyle = b % 2 === 0
                                                          ? "rgba(243, 210, 133, " + (0.35 + bv * 0.60).toFixed(2) + ")"
                                                          : "rgba(186, 230, 253, " + (0.22 + bv * 0.42).toFixed(2) + ")"
                                        ctx.lineWidth = 2.4
                                        ctx.beginPath()
                                        ctx.moveTo(cx + Math.cos(bAng) * inner, cy + Math.sin(bAng) * inner)
                                        ctx.lineTo(cx + Math.cos(bAng) * (inner + barLen), cy + Math.sin(bAng) * (inner + barLen))
                                        ctx.stroke()
                                    }

                                    // 3. RhineLab Möbius Signal Ribbon (Twin Flowing Acoustic Sine Loops!)
                                    for (var layer = 0; layer < 2; ++layer) {
                                        ctx.beginPath()
                                        var steps = 96
                                        var amp = baseR * (0.10 + energy * 0.24) * (layer === 0 ? 1.0 : -0.78)
                                        var freq = layer === 0 ? 3.0 : 5.0
                                        for (var s = 0; s <= steps; ++s) {
                                            var theta = (s / steps) * Math.PI * 2
                                            var r = baseR * 0.92 + Math.sin(theta * freq + t * (layer === 0 ? 2.4 : -1.8)) * amp
                                            var px = cx + Math.cos(theta) * r
                                            var py = cy + Math.sin(theta) * r
                                            if (s === 0) ctx.moveTo(px, py)
                                            else ctx.lineTo(px, py)
                                        }
                                        ctx.closePath()
                                        ctx.strokeStyle = layer === 0
                                                          ? "rgba(246, 214, 136, " + (0.45 + energy * 0.50).toFixed(2) + ")"
                                                          : "rgba(255, 245, 214, " + (0.22 + energy * 0.35).toFixed(2) + ")"
                                        ctx.lineWidth = layer === 0 ? 1.8 : 1.1
                                        ctx.stroke()
                                    }

                                    // 4. Floating Acoustic Dust Motes reacting to beat energy
                                    for (var d = 0; d < 12; ++d) {
                                        var da = d * 0.5236 + t * (0.35 + (d % 3) * 0.12)
                                        var dr = baseR * (1.04 + 0.38 * Math.sin(t * 0.9 + d * 1.7)) + energy * 14
                                        ctx.fillStyle = "rgba(246, 217, 140, " + (0.25 + energy * 0.55).toFixed(2) + ")"
                                        ctx.beginPath()
                                        ctx.arc(cx + Math.cos(da) * dr, cy + Math.sin(da) * dr, 1.4 + energy * 1.6, 0, Math.PI * 2)
                                        ctx.fill()
                                    }
                                }
                            }

                            // Center Readout inside the Möbius Ring
                            Column {
                                anchors.centerIn: parent
                                spacing: 4
                                Text {
                                    anchors.horizontalCenter: parent.horizontalCenter
                                    text: (hub.extractingTicketAudio || ticketAudio.loading)
                                          ? "SIGNAL SEEKING…"
                                          : (showcase.isThisTicketAudio && ticketAudio.playing
                                             ? "ACOUSTIC ECHO · LIVE"
                                             : "MÖBIUS SIGNAL RING")
                                    color: "#e6c27a"; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold; font.letterSpacing: 1.5
                                }
                                Text {
                                    anchors.horizontalCenter: parent.horizontalCenter
                                    text: showcase.isThisTicketAudio
                                          ? ("TC " + Theme.formatTime(ticketAudio.clipTimestampSec))
                                          : (showcase.liveStillTimestampSec >= 0 ? ("TC " + Theme.formatTime(showcase.liveStillTimestampSec)) : "STANDBY")
                                    color: "#f7f6f2"; font.family: Theme.fontMono; font.pixelSize: 18; font.weight: Font.Bold
                                }
                                Text {
                                    anchors.horizontalCenter: parent.horizontalCenter
                                    text: showcase.isThisTicketAudio
                                          ? (Theme.formatTime(ticketAudio.positionSec) + " / " + Theme.formatTime(ticketAudio.durationSec))
                                          : "点击下方抽取本帧原声或随机电影声景"
                                    color: "#9aa2b1"; font.family: Theme.fontSans; font.pixelSize: 10
                                }
                            }
                        }

                        // Real 120-Bin RMS Scrubbable Waveform Bar
                        Item {
                            Layout.fillWidth: true
                            Layout.preferredHeight: 40

                            Rectangle {
                                anchors.fill: parent; radius: 8
                                color: "#12ffffff"; border.width: 1; border.color: "#22ffffff"
                                Canvas {
                                    id: waveformCanvas
                                    anchors.fill: parent; anchors.margins: 6
                                    onWidthChanged: requestPaint()
                                    onPaint: {
                                        var ctx = getContext("2d")
                                        ctx.clearRect(0, 0, width, height)
                                        var wf = showcase.currentWaveform || []
                                        var n = wf.length > 0 ? wf.length : 60
                                        var prog = (showcase.isThisTicketAudio && ticketAudio.durationSec > 0)
                                                   ? (ticketAudio.positionSec / ticketAudio.durationSec) : 0.0
                                        var step = width / n
                                        for (var i = 0; i < n; ++i) {
                                            var v = wf.length > i ? Number(wf[i]) : 0.16
                                            var h = Math.max(3, v * height)
                                            var passed = (i / n) <= prog
                                            ctx.fillStyle = passed ? "#f3d285" : "rgba(180, 188, 204, 0.30)"
                                            ctx.fillRect(i * step, (height - h) * 0.5, Math.max(1.5, step - 1.2), h)
                                        }
                                    }
                                }
                            }
                            MouseArea {
                                anchors.fill: parent
                                enabled: showcase.isThisTicketAudio && ticketAudio.durationSec > 0
                                cursorShape: Qt.PointingHandCursor
                                onClicked: function(m) {
                                    ticketAudio.seekRatio(m.x / Math.max(1, width))
                                }
                            }
                        }

                        // Audio Trigger Buttons (Scene Soundtrack + Random Film Sound + Play/Pause)
                        Row {
                            Layout.alignment: Qt.AlignHCenter
                            spacing: 10

                            IconButton {
                                visible: showcase.isThisTicketAudio
                                iconName: ticketAudio.playing ? "pause" : "play"
                                label: ticketAudio.playing ? "暂停" : "继续播放"
                                accentFilled: true; compact: true
                                onClicked: ticketAudio.togglePlay()
                            }
                            IconButton {
                                iconName: "music"
                                label: hub.extractingTicketAudio ? "截取原声中…" : "播放本帧原声 (20s)"
                                accentFilled: !showcase.isThisTicketAudio
                                onDarkSurface: true; outlined: showcase.isThisTicketAudio
                                compact: true
                                enabled: showcase.hasPlayablePath && !hub.extractingTicketAudio
                                onClicked: showcase.triggerAudioClip(false)
                            }
                            IconButton {
                                iconName: "shuffle"
                                label: "随机抽取影片声音"
                                onDarkSurface: true; outlined: true; compact: true
                                enabled: showcase.hasPlayablePath && !hub.extractingTicketAudio
                                onClicked: showcase.triggerAudioClip(true)
                            }
                        }
                    }
                }
            }
        }
    }
}
