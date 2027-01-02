pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Shapes
import LumaCinema
import QtQuick.Layouts

// LumaCinema v0.7 — Game-Grade Cinema Ticket Forging Ceremony (Reverse: 1999 / Leica Darkroom Brass Craft)
// 5 Choreographed Stages:
//   0. pick_film   — Optional manual library film picker (when launched manually without a film)
//   1. arrive      — Blank ticket rises from below in a lively 3D spiral arc (pre-warms 10-card gacha in parallel)
//   2. title       — Film title floats above/around the blank ticket (click to edit); click ticket -> letterpress drop-stamp!
//   3. draw        — 10-card 3D flip gacha draw + zero-guess Visual Filmstrip Frame Scrubber + remaining 9 -> storyboard
//      press_frame — Brass Optical Film-Gate Press descends, exposure-flashes, & imprints chosen frame into ticket!
//   4. material    — 6 Physical QSB Materials (IMAX 箔金 / 棉纸压纹 / 35mm 胶片 / 映画半券 / 全息镭射 / 暗银丝绒)
//      press_mat   — Brass Hot-Foil Embossing Roller sweeps L->R synced 1:1 with shader pressWipe seam!
//   5. fly_out     — Archival red seal stamp + parabolic flight into the top-nav Ticket Wallet tab!
Item {
    id: forge
    anchors.fill: parent
    z: 86
    opacity: open ? 1.0 : 0.0
    visible: opacity > 0.01
    enabled: open
    Accessible.role: Accessible.Dialog
    Accessible.name: "观影票根锻造工坊"
    Behavior on opacity {
        enabled: !Theme.reducedMotion
        NumberAnimation { duration: forge.open ? 240 : 180; easing.type: Easing.OutQuint }
    }

    property bool open: false
    // Stage machine: "pick_film" | "arrive" | "title" | "stamping" | "draw" | "press_frame" | "material" | "fly_out"
    property string stage: "arrive"

    // Film context
    property string mediaPath: ""
    property string customTitle: ""
    property string specsLine: ""
    property int sourceId: 0
    property int rating: 5
    property string noteText: ""
    property double initialTimestampSec: -1.0

    // Title floating & letterpress stamp state
    property bool titleEditing: false
    property bool titleStamped: false
    property var titleChars: []
    property int stampedCharCount: 0

    // Phase 3: 10-card gacha + visual frame picker
    property var gachaCards: []
    property double filmDurationSec: 0.0
    property int selectedCardIdx: 0
    property bool gachaFlipped: false
    property bool customPickerMode: false
    property double customTimestampSec: 0.0
    property string customStillPath: ""
    property string customAccentHex: "#d4a853"
    property bool saveRestToStoryboard: true
    property bool loadingCustomFrame: false
    property bool framePressedIn: false
    property string finalStillPath: ""
    property double finalTimestampSec: -1.0
    property color finalAccentColor: "#d99a26"

    // Phase 4: 6-Material hot-foil emboss state
    property string selectedMaterial: "classic"
    property string renderedMaterial: "classic"
    property bool materialApplied: false
    property real rollerProgress: 0.0       // 0..1 sweeps left->right
    property bool rollerActive: false

    // Ceremony motion parameters
    property real spiralProgress: 0.0       // 0..1 blank ticket spiral arrival
    property real ticketRecoilY: 0.0
    property real ticketRecoilScale: 1.0
    property real filmGateProgress: 0.0     // 0=retracted above, 1=clamped on ticket
    property real photoFlashAmt: 0.0        // 0..1 darkroom exposure flash
    property bool sealStamped: false
    property real flyProgress: 0.0          // 0..1 parabolic flight to Ticket Wallet nav tab
    property bool savingTicket: false
    property bool quickSaveMode: false
    property var forgeSessionId: 0

    // Target coordinates for parabolic flight (top-nav "票夹" tab)
    property real walletTargetX: 218
    property real walletTargetY: 26

    signal flightStarted()
    signal forgingCompleted(var createdTicket)
    signal dismissed()

    readonly property bool isCompact: forge.height < 670 || forge.width < 1040
    readonly property bool hasLocalFilm: mediaPath.length > 0 && mediaPath.indexOf("http://") !== 0 && mediaPath.indexOf("https://") !== 0

    readonly property var materialCatalog: [
        { id: "swiss",   name: "棉纸压纹",   tag: "COTTON · 350G", swatch: "#f6f2e8", rim: "#8f2b2b", desc: "美术馆 350g 棉纸" },
        { id: "classic", name: "黑卡哑金",   tag: "BLACK · FOIL",  swatch: "#141312", rim: "#c9a66b", desc: "400g 黑棉纸哑金" },
        { id: "hanken",  name: "越前和纸",   tag: "越前和紙",      swatch: "#f0e9da", rim: "#9b2c2c", desc: "桑皮手工长纤维" },
        { id: "holo",    name: "云母珠光",   tag: "PEARL · MICA",  swatch: "#eeece6", rim: "#8c8a82", desc: "矿物贝母丝光纸" },
        { id: "film",    name: "银盐暗房",   tag: "银盐 · 35mm", swatch: "#171614", rim: "#b5aea0", desc: "暗房巴里塔印相" },
        { id: "velvet",  name: "精装亚麻",   tag: "LINEN · CLOTH", swatch: "#1d1e20", rim: "#9fa4ad", desc: "典藏书布经纬纹" }
    ]

    function materialMeta(matId) {
        var id = (matId === "obsidian") ? "velvet" : (matId || "classic")
        for (let i = 0; i < materialCatalog.length; ++i) {
            if (materialCatalog[i].id === id) return materialCatalog[i]
        }
        return materialCatalog[0]
    }

    function openFor(path, title, specs, sid, tsSec, defaultNote) {
        stopAllAnimations()
        quickSaveMode = false
        forgeSessionId = Hub.beginForgeSession()
        mediaPath = (path || "").trim()
        customTitle = (title || "").trim()
        specsLine = (specs || "").trim()
        sourceId = sid || 0
        initialTimestampSec = (tsSec !== undefined && tsSec !== null && isFinite(tsSec)) ? Number(tsSec) : -1.0
        rating = 5
        noteText = (defaultNote || "").trim()

        titleEditing = false
        titleStamped = false
        titleChars = []
        stampedCharCount = 0

        gachaCards = []
        filmDurationSec = 0.0
        selectedCardIdx = 0
        gachaFlipped = false
        customPickerMode = false
        customTimestampSec = initialTimestampSec >= 0 ? initialTimestampSec : 0.0
        customStillPath = ""
        customAccentHex = "#d4a853"
        saveRestToStoryboard = true
        loadingCustomFrame = false
        framePressedIn = false
        finalStillPath = ""
        finalTimestampSec = initialTimestampSec
        finalAccentColor = "#d99a26"

        selectedMaterial = (Hub.settings && Hub.settings.ticketTheme) ? String(Hub.settings.ticketTheme) : "swiss"
        if (selectedMaterial === "obsidian") selectedMaterial = "velvet"
        renderedMaterial = "swiss"
        materialApplied = false
        rollerProgress = 0.0
        rollerActive = false

        spiralProgress = 0.0
        ticketRecoilY = 0.0
        ticketRecoilScale = 1.0
        filmGateProgress = 0.0
        photoFlashAmt = 0.0
        sealStamped = false
        flyProgress = 0.0
        savingTicket = false

        open = true

        if (mediaPath.length === 0 && customTitle.length === 0) {
            stage = "pick_film"
        } else {
            if (customTitle.length === 0) customTitle = "LumaCinema 特别放映"
            beginArrivalCeremony()
        }
    }

    function openManualFromLibraryItem(item) {
        if (!item) return
        stopAllAnimations()
        quickSaveMode = false
        forgeSessionId = Hub.beginForgeSession()
        mediaPath = item.path || ""
        customTitle = item.title || "未命名影片"
        var badges = item.badges || []
        specsLine = badges.length > 0 ? badges.slice(0, 4).join(" · ") : (item.container ? String(item.container).toUpperCase() : "LumaCinema")
        sourceId = item.sourceId || 0
        initialTimestampSec = (item.resumeSec && item.resumeSec > 5) ? Number(item.resumeSec) : -1.0
        customTimestampSec = initialTimestampSec >= 0 ? initialTimestampSec : 0.0
        beginArrivalCeremony()
    }

    function openBlankManualTicket() {
        stopAllAnimations()
        quickSaveMode = false
        forgeSessionId = Hub.beginForgeSession()
        mediaPath = ""
        customTitle = "私人放映留念"
        specsLine = "LUMACINEMA · ATELIER"
        sourceId = 0
        initialTimestampSec = -1.0
        beginArrivalCeremony()
    }

    function stopAllAnimations() {
        arrivalAnim.stop()
        charStampTimer.stop()
        stampToDrawTimer.stop()
        gachaFlipTimer.stop()
        framePressAnim.stop()
        materialRollAnim.stop()
        flyOutAnim.stop()
        recoilAnim.stop()
        forgeSaveGuardTimer.stop()
        customScrubDebounce.stop()
    }

    function dismiss() {
        stopAllAnimations()
        Hub.invalidateForgeSession()
        forgeSessionId = 0
        quickSaveMode = false
        open = false
        savingTicket = false
        dismissed()
    }

    function beginArrivalCeremony() {
        stage = "arrive"
        titleStamped = false
        titleEditing = false
        framePressedIn = false
        materialApplied = false
        sealStamped = false
        flyProgress = 0.0

        // Parallel pre-warm: immediately extract 10 gacha candidates in Rust while blank ticket spirals in!
        if (hasLocalFilm) {
            Hub.extractForgeFrames(mediaPath, 10, false)
        }

        if (Theme.reducedMotion) {
            spiralProgress = 1.0
            stage = "title"
        } else {
            spiralProgress = 0.0
            arrivalAnim.restart()
        }
    }

    function startLetterpressStamp() {
        if (stage !== "title") return
        var clean = customTitle.trim()
        if (clean.length === 0) clean = "LumaCinema 放映"
        customTitle = clean
        titleEditing = false
        stage = "stamping"

        // Split Unicode safely into individual glyphs for character-by-character drop-in
        var glyphs = []
        var arr = Array.from(clean)
        var maxG = Math.min(arr.length, 30)
        for (let i = 0; i < maxG; ++i) glyphs.push(arr[i])
        if (arr.length > 30) glyphs.push("…")
        titleChars = glyphs
        stampedCharCount = 0

        if (Theme.reducedMotion) {
            stampedCharCount = glyphs.length
            titleStamped = true
            advanceFromTitleToDraw()
        } else {
            charStampTimer.interval = 42
            charStampTimer.restart()
        }
    }

    function advanceFromTitleToDraw() {
        if (hasLocalFilm) {
            stage = "draw"
            if (gachaCards.length > 0 && !gachaFlipped) {
                gachaFlipTimer.restart()
            } else if (gachaCards.length === 0 && !Hub.forgingFrames) {
                Hub.extractForgeFrames(mediaPath, 10, false)
            }
        } else {
            // Pure manual ticket without a video file skips frame gacha straight to 6-material embossing
            stage = "material"
            triggerMaterialRoll(selectedMaterial)
        }
    }

    function redrawGacha10() {
        if (!hasLocalFilm || Hub.forgingFrames) return
        gachaFlipped = false
        selectedCardIdx = 0
        customPickerMode = false
        Hub.extractForgeFrames(mediaPath, 10, true)
    }

    function enterCustomVisualPicker() {
        customPickerMode = true
        if (customStillPath.length === 0) {
            if (gachaCards.length > 0 && selectedCardIdx >= 0 && selectedCardIdx < gachaCards.length) {
                let c = gachaCards[selectedCardIdx]
                customTimestampSec = Number(c.timestampSec || 0)
                customStillPath = c.imagePath || ""
                customAccentHex = c.accentHex || "#d4a853"
            } else if (hasLocalFilm) {
                let fallbackTs = customTimestampSec > 1.0 ? customTimestampSec : (filmDurationSec > 2 ? filmDurationSec * 0.35 : 30.0)
                requestCustomFrameAt(fallbackTs)
            }
        }
    }

    function requestCustomFrameAt(ts) {
        if (!hasLocalFilm) return
        var clamped = Math.max(0.0, filmDurationSec > 0 ? Math.min(filmDurationSec - 0.5, ts) : ts)
        customTimestampSec = clamped
        customScrubDebounce.restart()
    }

    function confirmChosenFrameAndPress() {
        if (stage !== "draw") return
        if (customPickerMode && customStillPath.length > 0) {
            finalStillPath = customStillPath
            finalTimestampSec = customTimestampSec
            finalAccentColor = customAccentHex || "#d99a26"
        } else if (gachaCards.length > 0) {
            let idx = Math.max(0, Math.min(selectedCardIdx, gachaCards.length - 1))
            let chosen = gachaCards[idx]
            finalStillPath = chosen.imagePath || ""
            finalTimestampSec = Number(chosen.timestampSec || 0)
            finalAccentColor = chosen.accentHex || "#d99a26"
        } else {
            finalStillPath = ""
            finalTimestampSec = initialTimestampSec
        }

        stage = "press_frame"
        if (Theme.reducedMotion) {
            framePressedIn = true
            stage = "material"
            triggerMaterialRoll(selectedMaterial)
        } else {
            framePressAnim.restart()
        }
    }

    function triggerMaterialRoll(matId) {
        selectedMaterial = matId
        materialRollAnim.stop()
        if (Theme.reducedMotion) {
            renderedMaterial = matId
            materialApplied = true
            rollerActive = false
            rollerProgress = 0.0
            return
        }
        renderedMaterial = matId
        materialApplied = true
        rollerProgress = 0.01
        rollerActive = true
        materialRollAnim.restart()
    }

    function quickFinalize() {
        if (savingTicket || stage === "pick_film" || stage === "fly_out") return
        quickSaveMode = true
        stopAllAnimations()
        if (finalStillPath.length === 0 && gachaCards.length > 0) {
            let idx = Math.max(0, Math.min(selectedCardIdx, gachaCards.length - 1))
            let card = gachaCards[idx]
            if (card) {
                finalStillPath = card.imagePath || ""
                finalTimestampSec = Number(card.timestampSec || 0)
                finalAccentColor = card.accentHex || "#d99a26"
            }
        }
        if (finalTimestampSec < 0) finalTimestampSec = initialTimestampSec
        if (finalStillPath.length === 0 && finalTimestampSec < 0 && filmDurationSec > 2) {
            finalTimestampSec = filmDurationSec * 0.35
        }
        finalizeAndFlyToWallet()
    }

    function finalizeAndFlyToWallet() {
        if (savingTicket) return
        savingTicket = true

        // Collect remaining gacha cards for integrated Storyboard archiving
        var extras = []
        if (saveRestToStoryboard && gachaCards.length > 0) {
            for (let i = 0; i < gachaCards.length; ++i) {
                let c = gachaCards[i]
                if (!c || !c.imagePath) continue
                if (!customPickerMode && i === selectedCardIdx) continue
                if (c.imagePath === finalStillPath) continue
                extras.push({
                    timestampSec: Number(c.timestampSec || 0),
                    imagePath: String(c.imagePath),
                    subtitleText: ""
                })
            }
        }

        Hub.setSetting("ticketTheme", selectedMaterial)
        forgeSaveGuardTimer.restart()
        Hub.generateTicketRich(
            mediaPath,
            customTitle.trim() || "LumaCinema 观影留念",
            rating,
            noteText.trim(),
            specsLine,
            sourceId,
            finalTimestampSec,
            selectedMaterial,
            finalStillPath,
            extras
        )
    }

    function launchFlightAfterPersist() {
        forgeSaveGuardTimer.stop()
        if (Theme.reducedMotion || quickSaveMode) {
            quickSaveMode = false
            sealStamped = true
            finishFlightAndClose()
            return
        }
        stage = "fly_out"
        flightStarted()
        sealStamped = true
        flyOutAnim.restart()
    }

    Timer {
        id: forgeSaveGuardTimer
        interval: 22000
        repeat: false
        onTriggered: {
            if (forge.savingTicket && forge.stage !== "fly_out") {
                forge.savingTicket = false
            }
        }
    }

    function finishFlightAndClose() {
        savingTicket = false
        open = false
        forgingCompleted({
            title: customTitle,
            materialTheme: selectedMaterial,
            stillPath: finalStillPath,
            stillTimestampSec: finalTimestampSec
        })
    }

    // =========================================================================
    // HUB ASYNC SIGNAL CONNECTIONS
    // =========================================================================
    Connections {
        target: Hub
        function onTicketForged(ok, ticket, sessionId) {
            if (sessionId !== forge.forgeSessionId) return
            if (!forge.open || !forge.savingTicket) return
            forgeSaveGuardTimer.stop()
            if (ok) {
                forge.launchFlightAfterPersist()
            } else {
                forge.quickSaveMode = false
                forge.savingTicket = false
            }
        }
        function onForgeFramesReady(ok, frames, durationSec, sessionId) {
            if (sessionId !== forge.forgeSessionId) return
            if (!forge.open) return
            if (ok && frames && frames.length > 0) {
                forge.gachaCards = frames
                forge.filmDurationSec = durationSec > 0 ? durationSec : 60.0
                if (forge.selectedCardIdx >= frames.length) forge.selectedCardIdx = 0
                if (forge.customPickerMode && forge.customStillPath.length === 0) {
                    let c0 = frames[forge.selectedCardIdx] || frames[0]
                    forge.customStillPath = c0.imagePath || ""
                    forge.customTimestampSec = Number(c0.timestampSec || 0)
                    forge.customAccentHex = c0.accentHex || "#d4a853"
                }
                if (forge.stage === "draw") {
                    forge.gachaFlipped = false
                    gachaFlipTimer.restart()
                }
            }
        }
        function onSingleFrameReady(ok, imagePath, timestampSec, accentHex, sessionId) {
            if (sessionId !== forge.forgeSessionId) return
            if (!forge.open) return
            forge.loadingCustomFrame = false
            if (ok && imagePath && imagePath.length > 0) {
                forge.customStillPath = imagePath
                forge.customTimestampSec = timestampSec
                if (accentHex && accentHex.length > 0) forge.customAccentHex = accentHex
            }
        }
    }

    // =========================================================================
    // CHOREOGRAPHED TIMERS & ANIMATIONS
    // =========================================================================

    // Phase 1: Vivid 3D Spiral Rise
    SequentialAnimation {
        id: arrivalAnim
        NumberAnimation {
            target: forge; property: "spiralProgress"
            from: 0.0; to: 1.0; duration: 760
            easing.type: Theme.easeOutEmphasized
        }
        ScriptAction {
            script: {
                if (forge.open && forge.stage === "arrive") {
                    forge.stage = "title"
                }
            }
        }
    }

    // Phase 2: Non-uniform shrinking character-by-character letterpress drop
    Timer {
        id: charStampTimer
        interval: 42
        repeat: true
        onTriggered: {
            if (forge.stampedCharCount < forge.titleChars.length) {
                forge.stampedCharCount += 1
                // Tactile letterpress micro-recoil on the ticket body
                recoilAnim.restart()
                // Shrinking stagger interval for organic wave acceleration (38ms -> 18ms)
                interval = Math.max(18, Math.round(42 - forge.stampedCharCount * 1.4))
            } else {
                stop()
                forge.titleStamped = true
                stampToDrawTimer.restart()
            }
        }
    }

    SequentialAnimation {
        id: recoilAnim
        NumberAnimation { target: forge; property: "ticketRecoilY"; to: 2.5; duration: 38; easing.type: Theme.easeOut }
        NumberAnimation { target: forge; property: "ticketRecoilY"; to: 0.0; duration: 90; easing.type: Easing.OutCubic }
    }

    Timer {
        id: stampToDrawTimer
        interval: 300
        repeat: false
        onTriggered: {
            if (forge.open && forge.stage === "stamping") {
                forge.advanceFromTitleToDraw()
            }
        }
    }

    Timer {
        id: gachaFlipTimer
        interval: 90
        repeat: false
        onTriggered: forge.gachaFlipped = true
    }

    Timer {
        id: customScrubDebounce
        interval: 120
        repeat: false
        onTriggered: {
            if (forge.hasLocalFilm) {
                forge.loadingCustomFrame = true
                Hub.extractSingleFrame(forge.mediaPath, forge.customTimestampSec)
            }
        }
    }

    // Phase 3B: Brass Optical Film-Gate Press-In Ceremony
    SequentialAnimation {
        id: framePressAnim
        // 1. Descend Brass Film-Gate onto ticket
        NumberAnimation { target: forge; property: "filmGateProgress"; from: 0.0; to: 1.0; duration: Theme.durDrawerExit; easing.type: Theme.easeOutEmphasized }
        // 2. Exposure flash + physical stamp impact + imprint frame!
        ScriptAction {
            script: {
                forge.framePressedIn = true
                forge.photoFlashAmt = 1.0
            }
        }
        ParallelAnimation {
            NumberAnimation { target: forge; property: "ticketRecoilScale"; from: 1.0; to: 0.962; duration: Theme.durRelease; easing.type: Theme.easeOut }
            NumberAnimation { target: forge; property: "photoFlashAmt"; from: 1.0; to: 0.0; duration: Theme.durSheet; easing.type: Theme.easeOut }
        }
        // 3. Rebound & retract Film-Gate cleanly
        ParallelAnimation {
            NumberAnimation { target: forge; property: "ticketRecoilScale"; to: 1.0; duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized }
            NumberAnimation { target: forge; property: "filmGateProgress"; to: 0.0; duration: 260; easing.type: Easing.InOutCubic }
        }
        ScriptAction {
            script: {
                if (forge.open && forge.stage === "press_frame") {
                    forge.stage = "material"
                    forge.triggerMaterialRoll(forge.selectedMaterial)
                }
            }
        }
    }

    // Phase 4: Brass Hot-Foil Embossing Roller Sweep (Left -> Right synced 1:1 with GPU shader pressWipe)
    SequentialAnimation {
        id: materialRollAnim
        ParallelAnimation {
            NumberAnimation { target: forge; property: "rollerProgress"; from: 0.01; to: 0.99; duration: 540; easing.type: Easing.OutCubic }
            SequentialAnimation {
                NumberAnimation { target: forge; property: "ticketRecoilScale"; to: 0.988; duration: Theme.durFeedback; easing.type: Theme.easeOut }
                NumberAnimation { target: forge; property: "ticketRecoilScale"; to: 1.0; duration: 360; easing.type: Easing.OutCubic }
            }
        }
        ScriptAction {
            script: {
                forge.rollerActive = false
                forge.rollerProgress = 0.0
            }
        }
    }

    // Phase 5: Archival Seal Pause + 3D Parabolic Flight straight into the live RhineLab 3D Slot!
    SequentialAnimation {
        id: flyOutAnim
        PauseAnimation { duration: 160 }
        NumberAnimation { target: forge; property: "flyProgress"; from: 0.0; to: 1.0; duration: 640; easing.type: Easing.InOutCubic }
        ScriptAction { script: forge.finishFlightAndClose() }
    }

    // =========================================================================
    // LAYER 0: CINEMATIC DARKROOM BACKDROP (fades smoothly during fly_out so live RhineLab appears!)
    // =========================================================================
    Rectangle {
        anchors.fill: parent
        color: "#ff07080a"
        opacity: forge.stage === "fly_out" ? Math.max(0.0, 1.0 - forge.flyProgress * 1.65) : 1.0
        MouseArea {
            anchors.fill: parent
            enabled: forge.stage !== "fly_out"
            // Only click outside dismisses if in pick_film or title editing closed
            onClicked: {
                if (forge.stage === "pick_film") forge.dismiss()
            }
        }
    }

    // Faint warm golden-brass astronomical calibration astrolabe (native scene-graph primitives, zero Canvas/FBO)
    Item {
        id: astrolabeBg
        anchors.centerIn: parent
        width: Math.min(parent.width, parent.height) * 0.92
        height: width
        opacity: forge.stage === "fly_out" ? Math.max(0.0, 0.34 * (1.0 - forge.flyProgress * 2.2)) : (forge.stage === "pick_film" ? 0.16 : 0.34)
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 360 } }

        property real dialAngle: 0.0
        rotation: 0

        // Outer optical ring
        Rectangle {
            anchors.centerIn: parent
            width: parent.width * 0.92
            height: width
            radius: width * 0.5
            color: "transparent"
            border.width: 1
            border.color: Qt.rgba(214 / 255, 177 / 255, 102 / 255, 0.22)
        }

        // Dashed middle calibration ring
        Shape {
            anchors.fill: parent
            ShapePath {
                fillColor: "transparent"
                strokeColor: Qt.rgba(214 / 255, 177 / 255, 102 / 255, 0.13)
                strokeWidth: 1
                strokeStyle: ShapePath.DashLine
                dashPattern: [4, 8]
                PathAngleArc {
                    centerX: astrolabeBg.width * 0.5
                    centerY: astrolabeBg.height * 0.5
                    radiusX: astrolabeBg.width * 0.36
                    radiusY: astrolabeBg.height * 0.36
                    startAngle: 0
                    sweepAngle: 360
                }
            }
        }

        // Inner optical ring
        Rectangle {
            anchors.centerIn: parent
            width: parent.width * 0.50
            height: width
            radius: width * 0.5
            color: "transparent"
            border.width: 1
            border.color: Qt.rgba(214 / 255, 177 / 255, 102 / 255, 0.18)
        }

        // 24 brass vernier ticks around the outer optical ring
        Repeater {
            model: 24
            Item {
                id: astrolabeTick
                required property int index
                readonly property bool isMajor: (index % 6) === 0
                readonly property real tickLen: isMajor ? 14 : 6
                anchors.centerIn: parent
                width: astrolabeBg.width * 0.92
                height: 1
                rotation: index * 15
                Rectangle {
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    width: astrolabeTick.tickLen
                    height: 1
                    color: astrolabeTick.isMajor
                           ? Qt.rgba(232 / 255, 198 / 255, 122 / 255, 0.42)
                           : Qt.rgba(214 / 255, 177 / 255, 102 / 255, 0.20)
                }
            }
        }
    }

    // =========================================================================
    // TOP CEREMONY PROGRESS HEADER + CLOSE BUTTON
    // =========================================================================
    Item {
        id: topCeremonyBar
        z: 30
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        height: 54
        opacity: forge.stage === "fly_out" ? 0.0 : 1.0
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 200 } }

        Row {
            anchors.left: parent.left; anchors.leftMargin: 24
            anchors.verticalCenter: parent.verticalCenter
            spacing: 10
            VectorIcon { name: "aperture"; size: 16; color: "#e6c27a"; anchors.verticalCenter: parent.verticalCenter }
            Text {
                text: "票根锻造"
                color: "#e6c27a"
                font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.DemiBold; font.letterSpacing: 0.6
                anchors.verticalCenter: parent.verticalCenter
            }
        }

        // 4-step tactile ceremony breadcrumb indicator
        Row {
            visible: forge.stage !== "pick_film"
            anchors.centerIn: parent
            spacing: 16
            Repeater {
                model: [
                    { idx: 1, key: "title",    label: "01 落印片名" },
                    { idx: 2, key: "draw",     label: "02 抽帧压印" },
                    { idx: 3, key: "material", label: "03 热烫材质" },
                    { idx: 4, key: "fly_out",  label: "04 封缄入册" }
                ]
                Row {
                    id: rowObj709
                    required property var modelData
                    readonly property int curNum: {
                        if (forge.stage === "arrive" || forge.stage === "title" || forge.stage === "stamping") return 1
                        if (forge.stage === "draw" || forge.stage === "press_frame") return 2
                        if (forge.stage === "material") return 3
                        return 4
                    }
                    readonly property bool isCur: curNum === modelData.idx
                    readonly property bool isDone: curNum > modelData.idx
                    spacing: 6
                    Rectangle {
                        width: 6; height: 6; radius: 3
                        anchors.verticalCenter: parent.verticalCenter
                        color: rowObj709.isCur ? "#f3d285" : (rowObj709.isDone ? "#4ade80" : "#3a3f4a")
                    }
                    Text {
                        text: rowObj709.modelData.label
                        color: rowObj709.isCur ? "#f5f4f0" : (rowObj709.isDone ? "#9aa2b1" : "#5a606e")
                        font.family: Theme.fontMono; font.pixelSize: 10; font.weight: rowObj709.isCur ? Font.Bold : Font.Normal
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }
            }
        }

        IconButton {
            id: forgeQuickSaveBtn
            anchors.right: forgeExitBtn.left; anchors.rightMargin: 8
            anchors.verticalCenter: parent.verticalCenter
            visible: forge.open && forge.stage !== "pick_film" && forge.stage !== "fly_out" && !forge.savingTicket
            iconName: "check"; label: "快速封存"; tooltip: "跳过仪式，使用默认标题与当前首帧立即保存"
            compact: true; onDarkSurface: true; outlined: true
            onClicked: forge.quickFinalize()
        }

        IconButton {
            id: forgeExitBtn
            anchors.right: parent.right; anchors.rightMargin: 20
            anchors.verticalCenter: parent.verticalCenter
            iconName: "close"; label: "退出"; compact: true; onDarkSurface: true; outlined: true
            onClicked: forge.dismiss()
        }
    }

    // =========================================================================
    // STAGE 0: MANUAL FILM PICKER (when user clicks "+ 锻造新票根" in Wallet)
    // =========================================================================
    Item {
        id: filmPickerStage
        visible: forge.stage === "pick_film"
        anchors.fill: parent
        anchors.topMargin: 64
        anchors.bottomMargin: 28
        anchors.leftMargin: 36
        anchors.rightMargin: 36
        z: 20

        ColumnLayout {
            anchors.centerIn: parent
            width: Math.min(820, parent.width)
            height: Math.min(480, parent.height)
            spacing: 16

            Column {
                Layout.fillWidth: true
                spacing: 6
                Text {
                    text: "选择影片"
                    color: "#d4b375"
                    font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.Medium
                }
                Text {
                    text: "选择要制作票根的影片，支持十帧抽取、时间轴选帧与六种材质压印"
                    color: "#f5f4f0"
                    font.family: Theme.fontSans; font.pixelSize: 17; font.weight: Font.DemiBold
                }
            }

            // Library film shelf (local video files ready for visual frame picking!)
            GridView {
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                cellWidth: 196
                cellHeight: 146
                boundsBehavior: Flickable.StopAtBounds
                model: (forge.open && forge.stage === "pick_film")
                       ? ((Hub.libraryModel && Hub.libraryModel.count > 0)
                          ? Hub.libraryModel.displayItems(0, 120)
                          : Hub.allLibraryItems)
                       : []

                delegate: Item {
                    id: pickCell
                    required property var modelData
                    width: 196; height: 146

                    Rectangle {
                        anchors.fill: parent
                        anchors.rightMargin: 12; anchors.bottomMargin: 12
                        radius: 10
                        color: "#12151d"
                        border.width: 1
                        border.color: pickMa.containsMouse ? "#e6c27a" : "#26ffffff"
                        clip: true
                        scale: (pickMa.pressed && !Theme.reducedMotion) ? 0.97 : 1.0
                        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Theme.easeOut } }
                        Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }

                        Image {
                            anchors.fill: parent
                            source: {
                                var p = pickCell.modelData.backdropPath || pickCell.modelData.posterPath || ""
                                return p.length > 0 ? ("file://" + p) : ""
                            }
                            fillMode: Image.PreserveAspectCrop
                            asynchronous: true; sourceSize.width: 360
                        }
                        Rectangle {
                            anchors.fill: parent
                            gradient: Gradient {
                                GradientStop { position: 0.0; color: "#22080a0f" }
                                GradientStop { position: 1.0; color: "#e8080a0f" }
                            }
                        }
                        Column {
                            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                            anchors.margins: 10; spacing: 2
                            Text {
                                width: parent.width
                                text: pickCell.modelData.title || "未命名影片"
                                color: "#f5f4f0"; font.pixelSize: 12; font.weight: Font.DemiBold; elide: Text.ElideRight
                            }
                            Text {
                                width: parent.width
                                text: (pickCell.modelData.durationSec > 0 ? Theme.formatTime(pickCell.modelData.durationSec) + " · " : "")
                                      + ((pickCell.modelData.container || "video").toUpperCase())
                                color: "#b89f68"; font.family: Theme.fontMono; font.pixelSize: 9; elide: Text.ElideRight
                            }
                        }
                        MouseArea {
                            id: pickMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: forge.openManualFromLibraryItem(pickCell.modelData)
                        }
                    }
                }
            }

            Row {
                Layout.alignment: Qt.AlignRight
                spacing: 10
                IconButton {
                    iconName: "ticket"; label: "纯手动空白票根（无影片）"; onDarkSurface: true; outlined: true
                    onClicked: forge.openBlankManualTicket()
                }
            }
        }
    }

    // =========================================================================
    // CENTER HERO STAGE: THE LIVING PHYSICAL TICKET + FLOATING TITLE + PRESS TOOLS
    // =========================================================================
    Item {
        id: ceremonyStage
        visible: forge.stage !== "pick_film"
        anchors.fill: parent
        anchors.topMargin: 54
        z: 15

        // Compute dynamic Y center for the ticket: centered during arrival/title, rises smoothly to give room for 10-card gacha / 6-material dock!
        readonly property real ticketW: forge.isCompact ? 372 : 416
        readonly property real ticketH: forge.isCompact ? 248 : 274
        readonly property real targetRestX: (width - ticketW) * 0.5
        readonly property real targetRestY: {
            if (forge.stage === "arrive" || forge.stage === "title" || forge.stage === "stamping") {
                return Math.max(88, (height - ticketH) * 0.48)
            }
            if (forge.stage === "draw" || forge.stage === "press_frame") {
                return forge.isCompact ? 10 : 20
            }
            return Math.max(24, (height - ticketH) * 0.28)
        }

        // Smooth vertical carriage between ceremony phases
        property real smoothRestY: targetRestY
        Behavior on smoothRestY {
            enabled: !Theme.reducedMotion
            NumberAnimation { duration: Theme.durSheet; easing.type: Theme.easeOutEmphasized }
        }

        // =====================================================================
        // PHASE 2: FLOATING TITLE HALO AROUND THE BLANK TICKET (Click to Edit!)
        // =====================================================================
        Item {
            id: floatingTitleAnchor
            z: 24
            anchors.horizontalCenter: parent.horizontalCenter
            y: Math.max(12, ceremonyStage.smoothRestY - 78)
            width: Math.min(580, parent.width - 64)
            height: 66
            opacity: (forge.stage === "title") ? 1.0 : 0.0
            visible: opacity > 0.01
            enabled: forge.stage === "title"
            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }

            // Gentle continuous sine-wave up & down levitation around the blank ticket
            property real bobPhase: 0.0
            NumberAnimation on bobPhase {
                running: forge.open && forge.Window.active && forge.stage === "title" && !forge.titleEditing && !Theme.reducedMotion
                from: 0.0; to: Math.PI * 2; duration: 1600; loops: 1
            }

            // Delicate vertical brass leader thread connecting floating title down to ticket
            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.top: titleFloatCapsule.bottom
                anchors.topMargin: 4
                width: 1
                height: Math.max(12, ceremonyStage.smoothRestY - (floatingTitleAnchor.y + titleFloatCapsule.y + titleFloatCapsule.height) + 8)
                gradient: Gradient {
                    GradientStop { position: 0.0; color: "#aaecd08c" }
                    GradientStop { position: 1.0; color: "#00ecd08c" }
                }
            }

            // Interactive floating title capsule (click to customize title / rating / note!)
            Rectangle {
                id: titleFloatCapsule
                anchors.horizontalCenter: parent.horizontalCenter
                y: Math.sin(floatingTitleAnchor.bobPhase) * 6.5
                width: forge.titleEditing ? Math.min(540, parent.width) : Math.min(parent.width, floatTitleRow.implicitWidth + 34)
                height: forge.titleEditing ? 46 : 42
                radius: 21
                color: titleFloatMa.containsMouse || forge.titleEditing ? "#e6191d28" : "#cc11141c"
                border.width: 1
                border.color: forge.titleEditing ? "#f3d285" : (titleFloatMa.containsMouse ? "#aae6c27a" : "#55e6c27a")
                scale: (titleFloatMa.pressed && !Theme.reducedMotion) ? Theme.bentoPressScale : 1.0
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Theme.easeOut } }
                Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }

                // View mode: floating luminous film title + edit pencil hint
                Row {
                    id: floatTitleRow
                    visible: !forge.titleEditing
                    anchors.centerIn: parent
                    spacing: 10

                    Text {
                        text: forge.customTitle || "LumaCinema"
                        color: "#faf7ef"
                        font.family: Theme.fontSans; font.pixelSize: 17; font.weight: Font.Bold; font.letterSpacing: 0.4
                        elide: Text.ElideRight
                        width: Math.min(implicitWidth, floatingTitleAnchor.width - 130)
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Rectangle {
                        height: 20; width: editHintRow.implicitWidth + 12; radius: 10
                        color: "#22e6c27a"; border.width: 1; border.color: "#44e6c27a"
                        anchors.verticalCenter: parent.verticalCenter
                        Row {
                            id: editHintRow; anchors.centerIn: parent; spacing: 4
                            VectorIcon { name: "edit"; size: 10; color: "#f3d285"; anchors.verticalCenter: parent.verticalCenter }
                            Text { text: "自定义"; color: "#f3d285"; font.pixelSize: 10; font.weight: Font.Medium; anchors.verticalCenter: parent.verticalCenter }
                        }
                    }
                }

                MouseArea {
                    id: titleFloatMa
                    visible: !forge.titleEditing
                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        forge.titleEditing = true
                        titleEditorInput.forceActiveFocus()
                        titleEditorInput.selectAll()
                    }
                }

                // Inline customization mode: edit title + confirm
                Row {
                    visible: forge.titleEditing
                    anchors.fill: parent
                    anchors.leftMargin: 16; anchors.rightMargin: 8
                    spacing: 8

                    TextInput {
                        id: titleEditorInput
                        width: parent.width - 104
                        anchors.verticalCenter: parent.verticalCenter
                        text: forge.customTitle
                        color: "#faf7ef"
                        selectionColor: "#55e6c27a"
                        font.family: Theme.fontSans; font.pixelSize: 15; font.weight: Font.DemiBold
                        clip: true
                        onTextChanged: forge.customTitle = text
                        onAccepted: forge.titleEditing = false
                    }
                    IconButton {
                        label: "完成"; compact: true; buttonHeight: 28; accentFilled: true
                        anchors.verticalCenter: parent.verticalCenter
                        onClicked: forge.titleEditing = false
                    }
                }
            }
        }

        // =====================================================================
        // THE LIVING FORGED TICKET CARRIER (3D Spiral Arrival + Recoil + Parabolic Flight!)
        // =====================================================================
        Item {
            id: ticketCarrier
            width: ceremonyStage.ticketW
            height: ceremonyStage.ticketH
            z: 20

            // Parametric 3D Spiral Arrival -> Settled Stage -> Parabolic Flight to Top-Nav "票夹"!
            readonly property real spInv: 1.0 - forge.spiralProgress
            readonly property real spiralDx: Math.sin(spInv * Math.PI * 1.45) * 168 * spInv
            readonly property real spiralDy: spInv * 285 - Math.sin(forge.spiralProgress * Math.PI) * 26

            readonly property real fp: forge.flyProgress
            readonly property real flyStartX: ceremonyStage.targetRestX
            readonly property real flyStartY: ceremonyStage.smoothRestY
            readonly property real flyEndX: forge.walletTargetX - width * 0.5
            readonly property real flyEndY: (forge.walletTargetY - 54) - height * 0.5
            // Graceful 3D dive directly INTO the live RhineLab cassette slot!
            readonly property real flyX: flyStartX + (flyEndX - flyStartX) * fp
            readonly property real flyY: flyStartY + (flyEndY - flyStartY) * fp - Math.sin(fp * Math.PI) * 78

            x: forge.stage === "fly_out" ? flyX : (ceremonyStage.targetRestX + spiralDx)
            y: forge.stage === "fly_out" ? flyY : (ceremonyStage.smoothRestY + spiralDy + forge.ticketRecoilY)
            scale: forge.stage === "fly_out"
                   ? (1.0 - fp * 0.44)
                   : ((0.64 + 0.36 * forge.spiralProgress) * forge.ticketRecoilScale)
            opacity: forge.stage === "fly_out"
                     ? Math.max(0.0, 1.0 - Math.max(0.0, (fp - 0.72) / 0.28))
                     : Math.min(1.0, forge.spiralProgress * 2.4)

            transform: [
                Rotation {
                    origin.x: ticketCarrier.width * 0.5
                    origin.y: ticketCarrier.height * 0.5
                    axis { x: 0; y: 1; z: 0 }
                    angle: (1.0 - forge.spiralProgress) * -215.0 + (forge.stage === "fly_out" ? (forge.flyProgress * -36.0) : 0.0)
                },
                Rotation {
                    origin.x: ticketCarrier.width * 0.5
                    origin.y: ticketCarrier.height * 0.5
                    axis { x: 1; y: 0; z: 0 }
                    angle: (1.0 - forge.spiralProgress) * 26.0 + (forge.stage === "fly_out" ? (forge.flyProgress * 12.0) : 0.0)
                },
                Rotation {
                    origin.x: ticketCarrier.width * 0.5
                    origin.y: ticketCarrier.height * 0.5
                    axis { x: 0; y: 0; z: 1 }
                    angle: (1.0 - forge.spiralProgress) * -14.0 + (forge.stage === "fly_out" ? (-forge.flyProgress * 18.0) : 0.0)
                }
            ]

            // Subtle ambient rim glow behind the physical ticket
            Rectangle {
                anchors.fill: parent
                anchors.margins: -8
                radius: 22
                color: forge.materialApplied ? forge.materialMeta(forge.renderedMaterial).rim : "#d4b375"
                opacity: forge.stage === "title" ? 0.18 : 0.13
                Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durSlow } }
            }

            // PHYSICAL TICKET BODY (transitions live from pristine blank stock -> stamped -> photo -> embossed!)
            Rectangle {
                id: liveTicket
                anchors.fill: parent
                radius: 8
                clip: true

                readonly property bool isSwiss: forge.materialApplied && forge.renderedMaterial === "swiss"
                readonly property bool isFilm: forge.materialApplied && forge.renderedMaterial === "film"
                readonly property bool isHanken: forge.materialApplied && forge.renderedMaterial === "hanken"
                readonly property bool isHolo: forge.materialApplied && forge.renderedMaterial === "holo"
                readonly property bool isVelvet: forge.materialApplied && forge.renderedMaterial === "velvet"
                readonly property bool isLightStock: isSwiss || isHanken || isHolo
                readonly property real matMode: isSwiss ? 1.0 : (isFilm ? 2.0 : (isHanken ? 3.0 : (isHolo ? 4.0 : (isVelvet ? 5.0 : 0.0))))

                color: !forge.materialApplied ? "#151412"
                       : (isSwiss ? "#f6f2e8" : (isFilm ? "#171614" : (isHanken ? "#f0e9da" : (isHolo ? "#eeece6" : (isVelvet ? "#1d1e20" : "#141312")))))
                border.width: 1
                border.color: (forge.stage === "title" && ticketStampMa.containsMouse)
                              ? "#c9a66b"
                              : (!forge.materialApplied ? "#42c9a66b"
                                 : (isSwiss ? "#d6cfc0" : (isFilm ? "#3a3731" : (isHanken ? "#cec3ae" : (isHolo ? "#d3d1c9" : (isVelvet ? "#3c3e44" : "#3f382c"))))))
                Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durSlow } }
                Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFeedbackSlow } }

                // Letterpress inner blind-embossed frame
                Rectangle {
                    visible: forge.materialApplied
                    anchors.fill: parent; anchors.margins: 6; radius: 4
                    color: "transparent"; border.width: 1
                    border.color: liveTicket.isLightStock ? "#1c171614" : "#1cf2ede4"; z: 8
                }

                // Subtle monochrome darkroom sprockets when "film" stock active
                Row {
                    visible: liveTicket.isFilm
                    anchors.top: parent.top; anchors.topMargin: 4; anchors.horizontalCenter: parent.horizontalCenter
                    spacing: 18; z: 8
                    Repeater { model: 15; Rectangle { width: 7; height: 3; radius: 0.5; color: "#38d8d1c2" } }
                }
                Row {
                    visible: liveTicket.isFilm
                    anchors.bottom: parent.bottom; anchors.bottomMargin: 4; anchors.horizontalCenter: parent.horizontalCenter
                    spacing: 18; z: 8
                    Repeater { model: 15; Rectangle { width: 7; height: 3; radius: 0.5; color: "#38d8d1c2" } }
                }

                // Perforated boarding-pass side notches
                Rectangle { x: -7; y: parent.height - 64; width: 14; height: 14; radius: 7; color: "#07080b"; border.width: 1; border.color: liveTicket.border.color; z: 10 }
                Rectangle { x: parent.width - 7; y: parent.height - 64; width: 14; height: 14; radius: 7; color: "#07080b"; border.width: 1; border.color: liveTicket.border.color; z: 10 }

                // TOP STILL IMAGE WINDOW (starts pristine blank optical frame; fills on Phase 3 Press-In!)
                Item {
                    id: ticketStillWindow
                    anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
                    height: Math.round(parent.height * 0.44)
                    clip: true

                    Rectangle {
                        anchors.fill: parent
                        color: liveTicket.isLightStock ? "#e7e2d5" : "#0b0d14"
                    }

                    // Blank optical crosshair guide (visible BEFORE frame is pressed in)
                    Item {
                        anchors.fill: parent
                        visible: !forge.framePressedIn
                        opacity: 0.45
                        Rectangle { anchors.centerIn: parent; width: 28; height: 1; color: "#b89f68" }
                        Rectangle { anchors.centerIn: parent; width: 1; height: 28; color: "#b89f68" }
                        Rectangle {
                            anchors.centerIn: parent; width: 54; height: 32; radius: 3
                            color: "transparent"; border.width: 1; border.color: "#66b89f68"
                        }
                        Text {
                            anchors.horizontalCenter: parent.horizontalCenter
                            anchors.bottom: parent.bottom; anchors.bottomMargin: 10
                            text: forge.stage === "title" ? "BLANK STOCK · 点击票根落印片名" : "OPTICAL FILM GATE · 等待压印画面"
                            color: "#9aa2b1"; font.family: Theme.fontMono; font.pixelSize: 9; font.letterSpacing: 1.0
                        }
                    }

                    // Imprinted Movie Still Frame (appears cleanly right at exposure flash!)
                    Image {
                        anchors.fill: parent
                        visible: forge.framePressedIn && forge.finalStillPath.length > 0
                        source: forge.finalStillPath.length > 0 ? ("file://" + forge.finalStillPath) : ""
                        fillMode: Image.PreserveAspectCrop
                        smooth: true; asynchronous: false; sourceSize.width: 960
                    }

                    // Bottom gradient blend into ticket stock
                    Rectangle {
                        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                        height: 40
                        gradient: Gradient {
                            GradientStop { position: 0.0; color: "#00000000" }
                            GradientStop { position: 1.0; color: liveTicket.color }
                        }
                    }

                    // Top badge strip (material stamp + timecode)
                    Row {
                        anchors.top: parent.top; anchors.left: parent.left
                        anchors.topMargin: liveTicket.isFilm ? 13 : 10; anchors.leftMargin: 14
                        spacing: 6; z: 5
                        Rectangle {
                            height: 18; width: matChipLbl.implicitWidth + 12; radius: 4
                            color: liveTicket.isHanken ? "#e6b91c1c" : (liveTicket.isSwiss ? "#e6ffffff" : "#cc0e1017")
                            border.width: 1; border.color: liveTicket.border.color
                            Text {
                                id: matChipLbl; anchors.centerIn: parent
                                text: forge.materialApplied ? forge.materialMeta(forge.renderedMaterial).tag : "BLANK · DRAFT"
                                color: liveTicket.isHanken ? "#ffffff" : (liveTicket.isSwiss ? "#be123c" : forge.materialMeta(forge.renderedMaterial).rim)
                                font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                            }
                        }
                        Rectangle {
                            visible: forge.framePressedIn && forge.finalTimestampSec >= 0
                            height: 18; width: tsChipLbl.implicitWidth + 10; radius: 4
                            color: "#a807090e"
                            Text {
                                id: tsChipLbl; anchors.centerIn: parent
                                text: "TC " + Theme.formatTime(forge.finalTimestampSec)
                                color: "#f3d285"; font.family: Theme.fontMono; font.pixelSize: 9
                            }
                        }
                    }
                }

                // MIDDLE TITLE ZONE: CHARACTER-BY-CHARACTER LETTERPRESS DROP-STAMP!
                Item {
                    id: ticketTitleZone
                    anchors.top: ticketStillWindow.bottom
                    anchors.left: parent.left; anchors.right: parent.right
                    anchors.leftMargin: 18; anchors.rightMargin: 18
                    height: 78

                    // Blank subtle letterpress prompt before stamping
                    Text {
                        visible: forge.stage === "arrive" || forge.stage === "title"
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.verticalCenterOffset: -10
                        text: forge.stage === "title" ? "[ 点击此空白票根，将片名逐字落印 ]" : ""
                        color: "#5c6373"
                        font.family: Theme.fontSans; font.pixelSize: 13
                    }

                    // Per-character staggered letterpress glyphs (visible from Phase 2 stamping onward!)
                    Row {
                        id: stampedGlyphRow
                        visible: forge.stage !== "arrive" && forge.stage !== "title"
                        anchors.left: parent.left
                        anchors.top: parent.top; anchors.topMargin: 8
                        spacing: 0
                        clip: true
                        width: parent.width - 78

                        Repeater {
                            model: forge.titleChars
                            Text {
                                id: glyphItem
                                required property int index
                                required property string modelData
                                readonly property bool landed: index < forge.stampedCharCount
                                text: modelData
                                color: liveTicket.isLightStock ? "#16171c" : "#f7f6f2"
                                font.family: Theme.fontSans
                                font.pixelSize: forge.titleChars.length > 18 ? 15 : 18
                                font.weight: Font.Bold
                                opacity: landed ? 1.0 : 0.0
                                scale: landed ? 1.0 : 1.48
                                transform: Translate {
                                    y: glyphItem.landed ? 0 : -28
                                    Behavior on y {
                                        enabled: !Theme.reducedMotion
                                        NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized }
                                    }
                                }
                                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 120 } }
                                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: 190; easing.type: Easing.OutQuint } }
                            }
                        }
                    }

                    // Rating stars (right aligned)
                    Text {
                        visible: forge.titleStamped || forge.stampedCharCount > 0
                        anchors.right: parent.right
                        anchors.top: parent.top; anchors.topMargin: 12
                        text: "★".repeat(Math.max(1, Math.min(5, forge.rating)))
                        color: liveTicket.isLightStock ? "#c87a12" : forge.materialMeta(forge.renderedMaterial).rim
                        font.pixelSize: 13
                    }

                    // Specs + optional note line
                    Text {
                        visible: forge.titleStamped || forge.stampedCharCount > 0
                        anchors.left: parent.left; anchors.right: parent.right
                        anchors.top: stampedGlyphRow.bottom; anchors.topMargin: 6
                        text: forge.noteText.length > 0 ? ("「" + forge.noteText + "」") : (forge.specsLine || "LUMACINEMA · COLLECTOR PASS")
                        color: liveTicket.isLightStock ? "#525662" : "#9aa2b1"
                        font.family: forge.noteText.length > 0 ? Theme.fontSans : Theme.fontMono
                        font.pixelSize: 11; elide: Text.ElideRight
                    }
                }

                // BOTTOM STUB: PERFORATION LINE + ACCENT SPECTRUM PREVIEW
                Row {
                    anchors.left: parent.left; anchors.right: parent.right
                    anchors.leftMargin: 16; anchors.rightMargin: 16
                    anchors.bottom: parent.bottom; anchors.bottomMargin: 56
                    spacing: 5; clip: true; height: 2
                    Repeater {
                        model: 38
                        Rectangle { width: 5; height: 1; color: liveTicket.border.color; opacity: 0.72 }
                    }
                }

                Item {
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    anchors.leftMargin: 18; anchors.rightMargin: 18; anchors.bottomMargin: 14
                    height: 32

                    Rectangle {
                        anchors.fill: parent; radius: 5
                        color: liveTicket.isLightStock ? "#14000000" : "#18ffffff"
                        border.width: 1; border.color: liveTicket.border.color
                        Row {
                            anchors.centerIn: parent; spacing: 8
                            Text {
                                text: forge.materialApplied
                                      ? ("STOCK: " + forge.materialMeta(forge.renderedMaterial).name + " · 96-SLICE BARCODE ON SEAL")
                                      : "LUMACINEMA · ARCHIVAL MEMORY TICKET"
                                color: liveTicket.isLightStock ? "#5c606d" : "#9aa2b1"
                                font.family: Theme.fontMono; font.pixelSize: 9; font.letterSpacing: 0.8
                            }
                        }
                    }
                }

                // REAL-TIME GPU 6-MATERIAL SHADER + HOT-FOIL PRESS WIPE + OPTICAL PHOTO FLASH!
                ShaderEffect {
                    anchors.fill: parent; anchors.margins: 1
                    z: 11
                    visible: !Theme.reducedMotion
                    property real materialMode: liveTicket.matMode
                    property real tiltX: forge.rollerActive ? (forge.rollerProgress * 2.0 - 1.0) : 0.25
                    property real tiltY: -0.18
                    property real hoverAmt: forge.materialApplied ? 0.92 : 0.35
                    property real pressWipe: forge.rollerActive ? forge.rollerProgress : 0.0
                    property real photoFlash: forge.photoFlashAmt
                    property vector2d cardSize: Qt.vector2d(width, height)
                    property color accentColor: forge.finalAccentColor
                    fragmentShader: "qrc:/luma/ticket_material.frag.qsb"
                }

                // PHASE 5: ARCHIVAL VERMILION INK SEAL STAMP ("ARCHIVE · 封缄")
                Rectangle {
                    z: 15
                    anchors.right: parent.right; anchors.bottom: parent.bottom
                    anchors.rightMargin: 18; anchors.bottomMargin: 58
                    width: 108; height: 30; radius: 4
                    color: "#22b91c1c"
                    border.width: 1.6; border.color: "#e6ef4444"
                    rotation: -5.5
                    opacity: forge.sealStamped ? 0.96 : 0.0
                    scale: forge.sealStamped ? 1.0 : 1.85
                    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 150; easing.type: Easing.OutCubic } }
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized } }
                    Text {
                        anchors.centerIn: parent
                        text: "ARCHIVED · 封缄"
                        color: "#f87171"
                        font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold; font.letterSpacing: 0.9
                    }
                }

                // Click blank ticket in Phase 2 -> Letterpress Stamp!
                MouseArea {
                    id: ticketStampMa
                    anchors.fill: parent
                    enabled: forge.stage === "title"
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: forge.startLetterpressStamp()
                }
            }

            // =================================================================
            // PHYSICAL PRESS MECHANISM #1: BRASS OPTICAL FILM-GATE PRESS (Phase 3B)
            // Descends onto ticket with 4 machined brass registration brackets + optical lens ring!
            // =================================================================
            Item {
                id: brassFilmGate
                z: 25
                anchors.fill: parent
                anchors.margins: -10
                visible: forge.filmGateProgress > 0.01
                opacity: Math.min(1.0, forge.filmGateProgress * 1.4)
                transform: [
                    Translate { y: (1.0 - forge.filmGateProgress) * -96 },
                    Scale {
                        origin.x: brassFilmGate.width * 0.5
                        origin.y: brassFilmGate.height * 0.5
                        xScale: 1.0 + (1.0 - forge.filmGateProgress) * 0.14
                        yScale: 1.0 + (1.0 - forge.filmGateProgress) * 0.14
                    }
                ]

                // Anodized brass pressure frame
                Rectangle {
                    anchors.fill: parent; radius: 18
                    color: "#28141008"
                    border.width: 2.5; border.color: "#e6c27a"
                }
                // 4 Corner precision alignment brackets
                Rectangle { x: 6; y: 6; width: 22; height: 3; color: "#fde68a" }
                Rectangle { x: 6; y: 6; width: 3; height: 22; color: "#fde68a" }
                Rectangle { x: parent.width - 28; y: 6; width: 22; height: 3; color: "#fde68a" }
                Rectangle { x: parent.width - 9; y: 6; width: 3; height: 22; color: "#fde68a" }
                Rectangle { x: 6; y: parent.height - 9; width: 22; height: 3; color: "#fde68a" }
                Rectangle { x: 6; y: parent.height - 28; width: 3; height: 22; color: "#fde68a" }
                Rectangle { x: parent.width - 28; y: parent.height - 9; width: 22; height: 3; color: "#fde68a" }
                Rectangle { x: parent.width - 9; y: parent.height - 28; width: 3; height: 22; color: "#fde68a" }

                // Center machined optical exposure aperture ring
                Rectangle {
                    anchors.horizontalCenter: parent.horizontalCenter
                    y: parent.height * 0.14
                    width: 64; height: 64; radius: 32
                    color: "#380d0b08"
                    border.width: 2; border.color: "#f3d285"
                    VectorIcon { anchors.centerIn: parent; name: "aperture"; size: 28; color: "#fde68a" }
                }
            }

            // =================================================================
            // PHYSICAL PRESS MECHANISM #2: BRASS HOT-FOIL EMBOSSING ROLLER (Phase 4)
            // Sweeps L->R synchronized 1:1 with GPU shader pressWipe seam!
            // =================================================================
            Item {
                id: brassRoller
                z: 26
                visible: forge.rollerActive
                x: forge.rollerProgress * ticketCarrier.width - width * 0.5
                y: -14
                width: 22
                height: ticketCarrier.height + 28

                // Molten thermal halo glowing along the contact line
                Rectangle {
                    anchors.centerIn: parent
                    width: 44; height: parent.height - 16; radius: 22
                    color: "#38f5b942"
                }
                // Cylindrical machined brass roller bar (horizontal metallic shading gradient)
                Rectangle {
                    anchors.centerIn: parent
                    width: 14; height: parent.height - 12; radius: 7
                    border.width: 1; border.color: "#fef08a"
                    gradient: Gradient {
                        orientation: Gradient.Horizontal
                        GradientStop { position: 0.0; color: "#6b4c14" }
                        GradientStop { position: 0.35; color: "#f6d98c" }
                        GradientStop { position: 0.58; color: "#fff5d6" }
                        GradientStop { position: 1.0; color: "#7a5819" }
                    }
                }
                // Top & bottom gantry bearings
                Rectangle { anchors.top: parent.top; anchors.horizontalCenter: parent.horizontalCenter; width: 22; height: 8; radius: 3; color: "#2b2416"; border.width: 1; border.color: "#e6c27a" }
                Rectangle { anchors.bottom: parent.bottom; anchors.horizontalCenter: parent.horizontalCenter; width: 22; height: 8; radius: 3; color: "#2b2416"; border.width: 1; border.color: "#e6c27a" }
            }
        }

        // =====================================================================
        // PHASE 2 BOTTOM PROMPT + QUICK RATING & NOTE BAR
        // =====================================================================
        Column {
            visible: forge.stage === "title"
            z: 22
            anchors.horizontalCenter: parent.horizontalCenter
            y: ceremonyStage.smoothRestY + ceremonyStage.ticketH + 18
            spacing: 12

            // Star rating + short collector note strip
            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: 12

                // 5-star quick selector (keyboard-accessible Left/Right & Tab)
                Row {
                    id: forgeStarRow
                    spacing: 4
                    anchors.verticalCenter: parent.verticalCenter
                    activeFocusOnTab: true
                    Accessible.role: Accessible.Slider
                    Accessible.name: "观影评分：" + forge.rating + " 星（共 5 星）"
                    Keys.onLeftPressed: forge.rating = Math.max(1, forge.rating - 1)
                    Keys.onRightPressed: forge.rating = Math.min(5, forge.rating + 1)
                    Repeater {
                        model: 5
                        Text {
                            id: textObj1459
                            required property int index
                            text: "★"
                            font.pixelSize: 18
                            color: (index + 1) <= forge.rating ? "#f3d285" : "#3a3f4a"
                            Accessible.role: Accessible.Button
                            Accessible.name: (index + 1) + " 星"
                            MouseArea {
                                anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                onClicked: forge.rating = textObj1459.index + 1
                            }
                        }
                    }
                }

                Rectangle {
                    width: 240; height: 30; radius: 8
                    color: "#cc11141c"; border.width: 1; border.color: noteIn.activeFocus ? "#e6c27a" : "#2cffffff"
                    TextInput {
                        id: noteIn
                        anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 10
                        verticalAlignment: TextInput.AlignVCenter
                        text: forge.noteText
                        color: "#f5f4f0"; font.pixelSize: 12; clip: true
                        activeFocusOnTab: true
                        Accessible.role: Accessible.EditableText
                        Accessible.name: "观影短评"
                        onTextChanged: forge.noteText = text
                        Text {
                            visible: noteIn.text.length === 0
                            anchors.verticalCenter: parent.verticalCenter
                            text: "可选：写一句今夜观影短记…"
                            color: "#6b7280"; font.pixelSize: 11
                        }
                    }
                }
            }

            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: 10
                IconButton {
                    iconName: "sparkles"; label: "点击票根或点此落印片名"; accentFilled: true
                    onClicked: forge.startLetterpressStamp()
                }
            }
        }

        // =====================================================================
        // PHASE 3: 10-CARD GACHA DRAW + ZERO-GUESS VISUAL FRAME SCRUBBER DOCK
        // =====================================================================
        Item {
            id: drawDock
            z: 22
            anchors.left: parent.left; anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.leftMargin: 28; anchors.rightMargin: 28; anchors.bottomMargin: 16
            height: Math.max(240, parent.height - (ceremonyStage.smoothRestY + ceremonyStage.ticketH + 16))
            opacity: (forge.stage === "draw") ? 1.0 : 0.0
            visible: opacity > 0.01
            enabled: forge.stage === "draw"
            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }

            ColumnLayout {
                anchors.fill: parent
                spacing: 10

                // Control header bar: Gacha 10 <-> Visual Custom Scrubber + Storyboard toggle + Press-In CTA
                Item {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 34

                    Row {
                        anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                        SegmentedControl {
                            width: 226; height: 30; onDarkSurface: true
                            currentValue: forge.customPickerMode ? "custom" : "gacha"
                            options: [
                                { value: "gacha",  label: "十连抽帧 (10)" },
                                { value: "custom", label: "可视化自选帧" }
                            ]
                            onSelected: function(v) {
                                if (v === "custom") forge.enterCustomVisualPicker()
                                else forge.customPickerMode = false
                            }
                        }

                        IconButton {
                            visible: !forge.customPickerMode
                            iconName: "shuffle"; label: Hub.forgingFrames ? "抽取中…" : "重抽 10 帧"
                            compact: true; onDarkSurface: true; outlined: true
                            enabled: !Hub.forgingFrames
                            onClicked: forge.redrawGacha10()
                        }

                        // Toggle: Archive remaining 9 cards into integrated Storyboard Book!
                        Rectangle {
                            visible: forge.gachaCards.length > 1
                            height: 30; width: sbToggleRow.implicitWidth + 18; radius: 8
                            color: forge.saveRestToStoryboard ? "#28e6c27a" : "#16ffffff"
                            border.width: 1; border.color: forge.saveRestToStoryboard ? "#88e6c27a" : "#26ffffff"
                            Row {
                                id: sbToggleRow; anchors.centerIn: parent; spacing: 6
                                VectorIcon {
                                    name: forge.saveRestToStoryboard ? "check" : "film"
                                    size: 12
                                    color: forge.saveRestToStoryboard ? "#f3d285" : "#9aa2b1"
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                                Text {
                                    text: "其余 " + Math.max(0, forge.gachaCards.length - 1) + " 帧存入分镜本"
                                    color: forge.saveRestToStoryboard ? "#faf2dc" : "#9aa2b1"
                                    font.pixelSize: 11; font.weight: Font.Medium
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                            }
                            MouseArea {
                                anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                onClicked: forge.saveRestToStoryboard = !forge.saveRestToStoryboard
                            }
                        }
                    }

                    Row {
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                        IconButton {
                            iconName: "aperture"
                            label: "压印此帧入票"
                            accentFilled: true
                            enabled: forge.customPickerMode ? (forge.customStillPath.length > 0) : (forge.gachaCards.length > 0)
                            onClicked: forge.confirmChosenFrameAndPress()
                        }
                    }
                }

                // -------------------------------------------------------------
                // MODE 3A: 10-CARD GACHA SPREAD (5×2 3D Flip Reveal!)
                // -------------------------------------------------------------
                Item {
                    visible: !forge.customPickerMode
                    Layout.fillWidth: true
                    Layout.fillHeight: true

                    // Loading state while ffmpeg extracts 10 HDR stills in parallel
                    Column {
                        visible: Hub.forgingFrames && forge.gachaCards.length === 0
                        anchors.centerIn: parent; spacing: 10
                        VectorIcon { anchors.horizontalCenter: parent.horizontalCenter; name: "aperture"; size: 28; color: "#e6c27a" }
                        Text {
                            anchors.horizontalCenter: parent.horizontalCenter
                            text: "暗房正在平行冲洗 10 帧电影定格…"
                            color: "#cfd5e2"; font.family: Theme.fontSans; font.pixelSize: 13
                        }
                    }

                    Grid {
                        id: gachaGrid
                        visible: forge.gachaCards.length > 0
                        anchors.centerIn: parent
                        columns: 5
                        columnSpacing: 12
                        rowSpacing: 10

                        readonly property real cardW: Math.min(212, Math.max(150, (drawDock.width - 48) / 5))
                        readonly property real cardH: Math.min(118, Math.max(84, (parent.height - 14) / 2))

                        Repeater {
                            model: forge.gachaCards
                            Item {
                                id: gachaSlot
                                required property int index
                                required property var modelData
                                readonly property bool isSel: forge.selectedCardIdx === index
                                width: gachaGrid.cardW
                                height: gachaGrid.cardH

                                // Organic non-uniform flip stagger (front cards lead, wave accelerates)
                                property bool flipped: false
                                Component.onCompleted: {
                                    if (forge.gachaFlipped) {
                                        if (Theme.reducedMotion) flipped = true
                                        else flipDelay.restart()
                                    }
                                }
                                Connections {
                                    target: forge
                                    function onGachaFlippedChanged() {
                                        if (forge.gachaFlipped) {
                                            if (Theme.reducedMotion) gachaSlot.flipped = true
                                            else flipDelay.restart()
                                        } else {
                                            flipDelay.stop()
                                            gachaSlot.flipped = false
                                        }
                                    }
                                }
                                Timer {
                                    id: flipDelay
                                    interval: Math.round(gachaSlot.index * 36 + (gachaSlot.index >= 5 ? 40 : 0))
                                    repeat: false
                                    onTriggered: gachaSlot.flipped = true
                                }

                                property real flipAngle: flipped ? 0.0 : 180.0
                                Behavior on flipAngle {
                                    enabled: !Theme.reducedMotion
                                    NumberAnimation { duration: Theme.durSheet; easing.type: Theme.easeOutEmphasized }
                                }

                                transform: [
                                    Rotation {
                                        origin.x: gachaSlot.width * 0.5; origin.y: gachaSlot.height * 0.5
                                        axis { x: 0; y: 1; z: 0 }
                                        angle: gachaSlot.flipAngle
                                    },
                                    Translate {
                                        y: (gachaSlot.isSel || gachaMa.containsMouse) && !Theme.reducedMotion ? -4 : 0
                                        Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 150; easing.type: Easing.OutQuint } }
                                    }
                                ]

                                // Card Back (visible while flipAngle >= 90; counter-mirrored so text reads upright!)
                                Rectangle {
                                    anchors.fill: parent; radius: 8
                                    visible: gachaSlot.flipAngle >= 90
                                    color: "#151822"
                                    border.width: 1; border.color: "#66d4b375"
                                    transform: Scale { origin.x: gachaSlot.width * 0.5; xScale: -1 }
                                    Column {
                                        anchors.centerIn: parent; spacing: 4
                                        VectorIcon { anchors.horizontalCenter: parent.horizontalCenter; name: "aperture"; size: 18; color: "#c9a664" }
                                        Text {
                                            anchors.horizontalCenter: parent.horizontalCenter
                                            text: "REEL · " + (gachaSlot.index < 9 ? "0" : "") + (gachaSlot.index + 1)
                                            color: "#9aa2b1"; font.family: Theme.fontMono; font.pixelSize: 9
                                        }
                                    }
                                }

                                // Card Front: Real Movie Still + Timecode + Accent Dot!
                                Rectangle {
                                    anchors.fill: parent; radius: 8; clip: true
                                    visible: gachaSlot.flipAngle < 90
                                    color: "#0b0d13"
                                    border.width: gachaSlot.isSel ? 2 : 1
                                    border.color: gachaSlot.isSel ? "#f3d285" : (gachaMa.containsMouse ? "#99f3d285" : "#2effffff")

                                    Image {
                                        anchors.fill: parent
                                        source: gachaSlot.modelData.imagePath ? ("file://" + gachaSlot.modelData.imagePath) : ""
                                        fillMode: Image.PreserveAspectCrop
                                        asynchronous: true; sourceSize.width: 400
                                    }

                                    Rectangle {
                                        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                                        height: 30
                                        gradient: Gradient {
                                            GradientStop { position: 0.0; color: "#0006080d" }
                                            GradientStop { position: 1.0; color: "#d806080d" }
                                        }
                                    }

                                    // Card serial top-left
                                    Rectangle {
                                        anchors.top: parent.top; anchors.left: parent.left; anchors.margins: 6
                                        width: 20; height: 16; radius: 4
                                        color: gachaSlot.isSel ? "#f3d285" : "#aa080a0f"
                                        Text {
                                            anchors.centerIn: parent
                                            text: (gachaSlot.index < 9 ? "0" : "") + (gachaSlot.index + 1)
                                            color: gachaSlot.isSel ? "#111318" : "#e2e6ef"
                                            font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                                        }
                                    }

                                    // Timecode & Oklab swatch dot bottom strip
                                    Row {
                                        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                                        anchors.leftMargin: 7; anchors.rightMargin: 7; anchors.bottomMargin: 5
                                        spacing: 6
                                        Rectangle {
                                            width: 7; height: 7; radius: 3.5
                                            color: gachaSlot.modelData.accentHex || "#e6c27a"
                                            anchors.verticalCenter: parent.verticalCenter
                                        }
                                        Text {
                                            text: Theme.formatTime(gachaSlot.modelData.timestampSec || 0)
                                            color: "#f5f4f0"; font.family: Theme.fontMono; font.pixelSize: 10
                                            anchors.verticalCenter: parent.verticalCenter
                                        }
                                    }
                                }

                                MouseArea {
                                    id: gachaMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                    onClicked: forge.selectedCardIdx = gachaSlot.index
                                    onDoubleClicked: {
                                        forge.selectedCardIdx = gachaSlot.index
                                        forge.confirmChosenFrameAndPress()
                                    }
                                }
                            }
                        }
                    }
                }

                // -------------------------------------------------------------
                // MODE 3B: ZERO-GUESS VISUAL CUSTOM FRAME SCRUBBER (~100 LOC!)
                // Live 16:9 Viewfinder + 10-Frame Visual Filmstrip Timeline + ±0.5s/±2s/±10s precision nudge!
                // -------------------------------------------------------------
                RowLayout {
                    visible: forge.customPickerMode
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    spacing: 18

                    // Left: Crisp True 16:9 Live Optical Viewfinder
                    Rectangle {
                        readonly property real vfW: Math.min(400, Math.round(drawDock.width * 0.36))
                        Layout.preferredWidth: vfW
                        Layout.preferredHeight: Math.min(Math.round(vfW * 9 / 16), Math.max(150, drawDock.height - 54))
                        Layout.alignment: Qt.AlignVCenter
                        radius: 10; clip: true
                        color: "#090b10"
                        border.width: 1; border.color: "#66e6c27a"

                        Image {
                            anchors.fill: parent
                            source: forge.customStillPath.length > 0 ? ("file://" + forge.customStillPath) : ""
                            fillMode: Image.PreserveAspectCrop
                            asynchronous: true; cache: false; sourceSize.width: 720
                        }
                        // Optical reticle corner ticks
                        Rectangle { x: 8; y: 8; width: 12; height: 1.5; color: "#bbf3d285" }
                        Rectangle { x: 8; y: 8; width: 1.5; height: 12; color: "#bbf3d285" }
                        Rectangle { x: parent.width - 20; y: parent.height - 9.5; width: 12; height: 1.5; color: "#bbf3d285" }
                        Rectangle { x: parent.width - 9.5; y: parent.height - 20; width: 1.5; height: 12; color: "#bbf3d285" }

                        Rectangle {
                            anchors.left: parent.left; anchors.bottom: parent.bottom; anchors.margins: 8
                            height: 20; width: vfTcLbl.implicitWidth + 12; radius: 5
                            color: "#cc07090e"
                            Text {
                                id: vfTcLbl; anchors.centerIn: parent
                                text: (forge.loadingCustomFrame ? "取帧中… " : "LIVE VIEW · ")
                                      + Theme.formatTime(forge.customTimestampSec)
                                      + (forge.filmDurationSec > 0 ? (" / " + Theme.formatTime(forge.filmDurationSec)) : "")
                                color: "#f3d285"; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.DemiBold
                            }
                        }
                    }

                    // Right: Visual Filmstrip Timeline + Precision Nudge Controls
                    ColumnLayout {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        spacing: 10

                        Text {
                            text: "拖动或点击下方全片胶片时间条定位任意画面，再用微调按钮精确定帧"
                            color: "#cfd5e2"; font.pixelSize: 12
                        }

                        // Visual 10-Frame Filmstrip Scrubber Bar (reuses already-extracted gacha frames!)
                        Item {
                            id: filmstripRail
                            Layout.fillWidth: true
                            Layout.preferredHeight: 68

                            Rectangle {
                                anchors.fill: parent; radius: 8; clip: true
                                color: "#0b0d13"; border.width: 1; border.color: "#44e6c27a"

                                Row {
                                    anchors.fill: parent; spacing: 1
                                    Repeater {
                                        model: forge.gachaCards
                                        Image {
                                            required property var modelData
                                            width: filmstripRail.width / Math.max(1, forge.gachaCards.length)
                                            height: filmstripRail.height
                                            source: modelData.imagePath ? ("file://" + modelData.imagePath) : ""
                                            fillMode: Image.PreserveAspectCrop
                                            asynchronous: true; sourceSize.width: 180
                                        }
                                    }
                                }

                                // Brass playhead optical needle
                                Rectangle {
                                    readonly property real ratio: forge.filmDurationSec > 0
                                                                  ? Math.max(0.0, Math.min(1.0, forge.customTimestampSec / forge.filmDurationSec))
                                                                  : 0.0
                                    x: Math.round(ratio * (parent.width - 3))
                                    y: 0; width: 3; height: parent.height
                                    color: "#fde68a"
                                    Rectangle {
                                        anchors.horizontalCenter: parent.horizontalCenter; y: -2
                                        width: 11; height: 8; radius: 2; color: "#f3d285"
                                    }
                                }
                            }

                            MouseArea {
                                anchors.fill: parent; cursorShape: Qt.SizeHorCursor
                                function seekAt(mx) {
                                    if (forge.filmDurationSec <= 0) return
                                    var r = Math.max(0.0, Math.min(1.0, mx / Math.max(1, width)))
                                    forge.requestCustomFrameAt(r * forge.filmDurationSec)
                                }
                                onPressed: function(m) { seekAt(m.x) }
                                onPositionChanged: function(m) { if (pressed) seekAt(m.x) }
                            }
                        }

                        // Precision step buttons (±10s / ±2s / ±0.5s)
                        Row {
                            spacing: 6
                            Repeater {
                                model: [
                                    { label: "-10s", delta: -10.0 },
                                    { label: "-2s",  delta: -2.0 },
                                    { label: "-0.5s", delta: -0.5 },
                                    { label: "+0.5s", delta: 0.5 },
                                    { label: "+2s",  delta: 2.0 },
                                    { label: "+10s", delta: 10.0 }
                                ]
                                IconButton {
                                    required property var modelData
                                    label: modelData.label; compact: true; onDarkSurface: true; outlined: true
                                    onClicked: forge.requestCustomFrameAt(forge.customTimestampSec + modelData.delta)
                                }
                            }
                        }

                        Item { Layout.fillHeight: true }
                    }
                }
            }
        }

        // =====================================================================
        // PHASE 4: 6-MATERIAL PHYSICAL STOCK SELECTOR + HOT-FOIL EMBOSS DOCK
        // =====================================================================
        Column {
            id: materialDock
            z: 22
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom
            anchors.bottomMargin: forge.isCompact ? 18 : 28
            width: Math.min(860, parent.width - 48)
            spacing: 14
            opacity: (forge.stage === "material") ? 1.0 : 0.0
            visible: opacity > 0.01
            enabled: forge.stage === "material"
            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }

            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: "选择实体材质后，黄铜热烫压印辊将实时滚压票面 — 支持反复试压全部 6 种物理工艺"
                color: "#b8bcc8"; font.pixelSize: 12
            }

            // 6 Material Swatch Cards
            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: 10

                Repeater {
                    model: forge.materialCatalog
                    Rectangle {
                        id: matBtn
                        required property var modelData
                        readonly property bool sel: forge.selectedMaterial === modelData.id
                        width: Math.min(134, Math.max(114, Math.floor((materialDock.width - 50) / 6)))
                        height: 68
                        radius: 10
                        color: sel ? "#28e6c27a" : (matMa.containsMouse ? "#1effffff" : "#12ffffff")
                        border.width: (sel || matBtn.activeFocus) ? 1.5 : 1
                        border.color: sel ? modelData.rim : (matBtn.activeFocus ? Theme.borderFocus : "#28ffffff")
                        activeFocusOnTab: true
                        Accessible.role: Accessible.RadioButton
                        Accessible.name: modelData.name + "，" + modelData.desc
                        Keys.onReturnPressed: forge.triggerMaterialRoll(matBtn.modelData.id)
                        Keys.onSpacePressed: forge.triggerMaterialRoll(matBtn.modelData.id)
                        scale: (matMa.pressed && !Theme.reducedMotion) ? 0.96 : 1.0
                        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Theme.easeOut } }
                        Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFeedbackFast } }

                        Row {
                            anchors.fill: parent; anchors.margins: 10; spacing: 9
                            Rectangle {
                                width: 28; height: 46; radius: 5
                                color: matBtn.modelData.swatch
                                border.width: 1.5; border.color: matBtn.modelData.rim
                                anchors.verticalCenter: parent.verticalCenter
                                // Mini foil diagonal glint bar
                                Rectangle {
                                    anchors.centerIn: parent; width: 22; height: 3; rotation: -35
                                    color: matBtn.modelData.rim; opacity: 0.72
                                }
                            }
                            Column {
                                width: parent.width - 37
                                anchors.verticalCenter: parent.verticalCenter
                                spacing: 3
                                Text {
                                    width: parent.width; text: matBtn.modelData.name
                                    color: "#f5f4f0"; font.pixelSize: 12; font.weight: Font.Bold; elide: Text.ElideRight
                                }
                                Text {
                                    width: parent.width; text: matBtn.modelData.desc
                                    color: "#9aa2b1"; font.pixelSize: 10; elide: Text.ElideRight
                                }
                            }
                        }

                        MouseArea {
                            id: matMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: forge.triggerMaterialRoll(matBtn.modelData.id)
                        }
                    }
                }
            }

            // Final Action Row
            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: 12
                IconButton {
                    visible: forge.hasLocalFilm
                    iconName: "back"; label: "重选剧照"; onDarkSurface: true; outlined: true
                    onClicked: {
                        forge.stage = "draw"
                        forge.framePressedIn = false
                    }
                }
                IconButton {
                    iconName: "check"
                    label: forge.savingTicket ? "正在封缄入册…" : "封缄完成 · 飞入票夹"
                    accentFilled: true
                    enabled: !forge.savingTicket
                    onClicked: {
                        forge.quickSaveMode = false
                        forge.finalizeAndFlyToWallet()
                    }
                }
            }
        }
    }
}
