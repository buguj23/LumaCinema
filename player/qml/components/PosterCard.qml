import QtQuick

// LumaCinema v0.6 — Cinema Atelier Archival Poster Card
// - Physical series slipcase stack spines (fan outward on hover)
// - Pointer-tracked coated-paper specular foil sweep (poster_sheen.frag.qsb) + ±2.2° GPU micro-tilt
// - Perforated 35mm film-frame progress ruler
// - Oklab ambient spill trigger on hover + zero-layout-shift GPU interaction
Item {
    id: card
    width: 164
    height: artHeight + 44
    activeFocusOnTab: true
    Accessible.role: Accessible.Button
    Accessible.name: (itemData && itemData.title) ? String(itemData.title) : "媒体项目"
    Keys.onReturnPressed: card.clicked(card.itemData)
    Keys.onEnterPressed: card.clicked(card.itemData)
    Keys.onSpacePressed: card.playClicked(card.itemData)

    property var itemData: ({})
    property bool landscapeMode: false
    signal clicked(var item)
    signal playClicked(var item)
    signal favoriteToggled(var item)
    signal contextMenuRequested(real gx, real gy, var item)

    readonly property int artHeight: landscapeMode ? Math.round(width * 9 / 16) : Math.round(width * 1.44)
    readonly property bool hovered: cardMa.containsMouse || heartMa.containsMouse || playMa.containsMouse
    readonly property bool hasProgress: (itemData && (itemData.progress || 0) > 0.01 && !itemData.isWatched)
    readonly property bool isSeriesStack: !landscapeMode && !!itemData && ((itemData.episodeCount || 0) > 1)
    property real ptrX: 0.5
    property real ptrY: 0.35
    property real hoverAmount: hovered ? 1.0 : 0.0
    Behavior on hoverAmount { enabled: !Theme.reducedMotion; NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }

    onHoveredChanged: {
        if (hovered && itemData) {
            var hex = itemData.accentColor || itemData.dominantColor || itemData.colorHex || ""
            if (!hex && itemData.colorPalette && itemData.colorPalette.length > 0) hex = String(itemData.colorPalette[0])
            if (hex && hex.length >= 7) Theme.setAmbientFromHex(hex)
        }
    }
    readonly property string posterUrl: {
        if (!itemData) return ""
        if (landscapeMode) {
            if (itemData.backdropPath && itemData.backdropPath.length > 0) return "file://" + itemData.backdropPath
            if (itemData.posterPath && itemData.posterPath.length > 0) return "file://" + itemData.posterPath
            return ""
        }
        if (itemData.posterPath && itemData.posterPath.length > 0) return "file://" + itemData.posterPath
        if (itemData.backdropPath && itemData.backdropPath.length > 0) return "file://" + itemData.backdropPath
        return ""
    }
    readonly property bool isAudioItem: {
        var c = (itemData && itemData.container ? String(itemData.container) : "").toLowerCase()
        return c === "flac" || c === "wav" || c === "mp3" || c === "aac" || c === "ogg"
            || c === "opus" || c === "m4a" || c === "dsf" || c === "dff" || c === "alac" || c === "ape"
    }

    // Single most-meaningful micro-tag on poster corner (zero visual noise)
    readonly property string singleMicroTag: {
        if (!itemData) return ""
        if (itemData.isExtra) return "特典"
        if ((itemData.episodeCount || 0) > 1) return "共 " + itemData.episodeCount + " 集"
        var raw = itemData.badges || []
        var best = ""
        var bestRank = 999
        for (var i = 0; i < raw.length; ++i) {
            var u = String(raw[i] || "").toUpperCase()
            var r = 999
            if (isAudioItem) {
                if (u === "HI-RES") r = 1
                else if (u === "FLAC" || u === "DSD" || u === "ALAC") r = 2
            } else {
                if (u === "DV") r = 1
                else if (u === "HDR10+" || u === "HDR10" || u === "HDR" || u === "HLG") r = 2
                else if (u === "8K" || u === "4K") r = 3
                else if (u === "10-BIT" || u === "12-BIT") r = 4
                else if (u === "1080P") r = 5
            }
            if (r < bestRank) { bestRank = r; best = raw[i] }
        }
        return best
    }

    readonly property bool microTagWarm: {
        var u = singleMicroTag.toUpperCase()
        return u === "DV" || u === "HDR10+" || u === "HDR10" || u === "HDR" || u === "HLG"
    }

    function fallbackMonogram(title) {
        var raw = String(title || "L").trim()
        var stripped = raw.replace(/^[\d\s._\-]+/, "")
        var src = stripped.length > 0 ? stripped : raw
        return (src.length > 0 ? src.substring(0, 1) : "L").toUpperCase()
    }

    function tonalNeutral(seed) {
        var palettes = [
            ["#15171c", "#22252d"],
            ["#18161c", "#282430"],
            ["#141918", "#202b29"],
            ["#1b1614", "#2e2520"],
            ["#16171b", "#25272e"]
        ]
        var h = 0
        var s = seed || "Luma"
        for (var i = 0; i < s.length; ++i) h = ((h << 5) - h + s.charCodeAt(i)) | 0
        return palettes[Math.abs(h) % palettes.length]
    }

    readonly property var grad: tonalNeutral(itemData.title)

    Column {
        anchors.fill: parent
        spacing: 8

        Item {
            id: posterWrap
            width: parent.width
            height: card.artHeight

            // Physical series slipcase stack (2 offset archival spines behind grouped series)
            Rectangle {
                visible: card.isSeriesStack
                z: 0
                anchors.horizontalCenter: parent.horizontalCenter
                width: parent.width * 0.88
                height: parent.height
                y: card.hovered ? -9 : -6
                radius: 6
                color: Theme.darkMode ? "#171920" : "#dcd8d0"
                border.width: 1
                border.color: Theme.darkMode ? "#1cffffff" : "#22000000"
                rotation: card.hovered ? -2.2 : -0.6
                Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutQuint } }
                Behavior on rotation { enabled: !Theme.reducedMotion; NumberAnimation { duration: 240; easing.type: Easing.OutQuint } }
            }
            Rectangle {
                visible: card.isSeriesStack
                z: 0
                anchors.horizontalCenter: parent.horizontalCenter
                width: parent.width * 0.94
                height: parent.height
                y: card.hovered ? -5 : -3
                radius: 6
                color: Theme.darkMode ? "#1d2028" : "#e5e1d9"
                border.width: 1
                border.color: Theme.darkMode ? "#26ffffff" : "#2a000000"
                rotation: card.hovered ? 1.5 : 0.4
                Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 200; easing.type: Easing.OutQuint } }
                Behavior on rotation { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutQuint } }
            }

            // Grounded physical contact shadow (darkroom shelf depth)
            Rectangle {
                z: 0
                anchors.left: parent.left; anchors.right: parent.right
                anchors.leftMargin: 6; anchors.rightMargin: 6
                y: parent.height - 6
                height: card.hovered ? 13 : 9
                radius: 7
                color: Theme.darkMode ? "#66000000" : "#24000000"
                opacity: card.hovered ? 0.95 : 0.65
                Behavior on height { enabled: !Theme.reducedMotion; NumberAnimation { duration: 200 } }
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 200 } }
            }

            MouseArea {
                id: cardMa
                z: 0
                anchors.fill: parent
                hoverEnabled: true
                acceptedButtons: Qt.LeftButton | Qt.RightButton
                cursorShape: Qt.PointingHandCursor
                onPositionChanged: function(m) {
                    if (width > 0 && height > 0) {
                        card.ptrX = Math.max(0.0, Math.min(1.0, m.x / width))
                        card.ptrY = Math.max(0.0, Math.min(1.0, m.y / height))
                    }
                }
                onExited: {
                    card.ptrX = 0.5
                    card.ptrY = 0.35
                }
                onClicked: function(m) {
                    if (m.button === Qt.RightButton) {
                        var pt = cardMa.mapToItem(null, m.x, m.y)
                        card.contextMenuRequested(pt.x, pt.y, card.itemData)
                    } else {
                        card.clicked(card.itemData)
                    }
                }
            }

            Rectangle {
                id: posterBox
                z: 1
                anchors.fill: parent
                radius: 6
                clip: true
                border.width: (card.hovered || card.activeFocus) ? 1.5 : 1
                border.color: (card.hovered || card.activeFocus)
                              ? (Theme.darkMode ? "#b8ffffff" : Theme.accent)
                              : Theme.borderSubtle
                scale: (cardMa.pressed && !Theme.reducedMotion) ? 0.982 : (card.hovered && !Theme.reducedMotion ? 1.012 : 1.0)
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                Behavior on border.color { ColorAnimation { duration: Theme.durFast } }

                // GPU-only ±2.2° optical tilt tracking pointer position
                transform: [
                    Rotation {
                        origin.x: posterBox.width * 0.5
                        origin.y: posterBox.height * 0.5
                        axis { x: 0; y: 1; z: 0 }
                        angle: (!Theme.reducedMotion && card.hovered) ? (card.ptrX - 0.5) * 4.4 : 0.0
                        Behavior on angle { enabled: !Theme.reducedMotion; NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                    },
                    Rotation {
                        origin.x: posterBox.width * 0.5
                        origin.y: posterBox.height * 0.5
                        axis { x: 1; y: 0; z: 0 }
                        angle: (!Theme.reducedMotion && card.hovered) ? (0.5 - card.ptrY) * 4.0 : 0.0
                        Behavior on angle { enabled: !Theme.reducedMotion; NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                    }
                ]

                gradient: Gradient {
                    GradientStop { position: 0.0; color: card.grad[0] }
                    GradientStop { position: 1.0; color: card.grad[1] }
                }

                // Video Poster / Backdrop (only decode when card is visible!)
                RoundedImage {
                    id: posterImg
                    visible: !card.isAudioItem
                    anchors.fill: parent
                    anchors.margins: 1
                    radius: 5
                    source: (card.visible && !card.isAudioItem) ? card.posterUrl : ""
                    maxDecodeWidth: card.landscapeMode ? 520 : 360
                }

                // 1:1 Vinyl Sleeve presentation for lossless audio tracks
                Item {
                    id: audioSleeve
                    visible: card.isAudioItem
                    anchors.fill: parent
                    anchors.margins: 1

                    readonly property real sleeveSize: Math.min(width - 24, height - 44)

                    Rectangle {
                        visible: !card.landscapeMode
                        width: audioSleeve.sleeveSize * 0.84
                        height: width
                        radius: width / 2
                        anchors.horizontalCenter: parent.horizontalCenter
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.verticalCenterOffset: -16
                        color: "#090a0c"
                        border.width: 1; border.color: "#22ffffff"
                    }

                    Rectangle {
                        anchors.centerIn: parent
                        anchors.verticalCenterOffset: card.landscapeMode ? 0 : 8
                        width: audioSleeve.sleeveSize
                        height: audioSleeve.sleeveSize
                        radius: 6
                        color: "#12141a"
                        border.width: 1; border.color: "#2cffffff"

                        RoundedImage {
                            id: audioCoverImg
                            anchors.fill: parent; anchors.margins: 1; radius: 5
                            source: (card.visible && card.isAudioItem) ? card.posterUrl : ""
                            maxDecodeWidth: 260
                        }

                        VectorIcon {
                            visible: !audioCoverImg.ready
                            anchors.centerIn: parent
                            name: "music"; size: 28; color: "#48ffffff"
                        }
                    }
                }

                // Bottom scrim ONLY when progress hairline or fallback monogram sits on artwork
                Rectangle {
                    visible: card.hasProgress || (!card.isAudioItem && !posterImg.ready)
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    anchors.margins: 1
                    height: card.hasProgress ? 28 : 56; radius: 5
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: "#00000000" }
                        GradientStop { position: 1.0; color: "#cc07080a" }
                    }
                }

                // Fallback monogram when no cover exists yet
                Text {
                    visible: !card.isAudioItem && !posterImg.ready
                    anchors.centerIn: parent
                    anchors.verticalCenterOffset: -8
                    text: card.fallbackMonogram(card.itemData.title)
                    color: "#20ffffff"
                    font.family: Theme.fontSans
                    font.pixelSize: 54
                    font.weight: Font.Bold
                }

                Text {
                    visible: !card.isAudioItem && !posterImg.ready
                    anchors.left: parent.left; anchors.right: parent.right
                    anchors.bottom: parent.bottom; anchors.margins: 10
                    text: card.itemData.title || "Untitled"
                    color: "#e6e8ec"
                    font.pixelSize: 12; font.weight: Font.Medium
                    maximumLineCount: 2; wrapMode: Text.Wrap; elide: Text.ElideRight
                }

                // Single quiet top-right technical micro-tag (zero overlap with top-left heart!)
                Rectangle {
                    visible: card.singleMicroTag.length > 0
                    anchors.top: parent.top; anchors.right: parent.right
                    anchors.topMargin: 8; anchors.rightMargin: 8
                    height: 18; width: Math.min(parent.width - 48, tagTxt.implicitWidth + 10); radius: 4
                    color: "#cf090a0c"
                    border.width: 1; border.color: card.microTagWarm ? "#55d99a26" : "#22ffffff"
                    Text {
                        id: tagTxt
                        anchors.centerIn: parent
                        width: Math.min(implicitWidth, parent.width - 8)
                        elide: Text.ElideRight
                        text: card.singleMicroTag
                        color: card.microTagWarm ? "#f5c451" : "#e5e6e8"
                        font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.DemiBold
                    }
                }

                // Quiet watched indicator dot
                Rectangle {
                    visible: !!card.itemData.isWatched && !card.hasProgress
                    anchors.left: parent.left; anchors.bottom: parent.bottom; anchors.margins: 8
                    width: 18; height: 18; radius: 9
                    color: "#cc15803d"
                    border.width: 1; border.color: "#44ffffff"
                    VectorIcon { anchors.centerIn: parent; name: "check"; size: 10; color: "#ffffff" }
                }

                // Directional 1px overhead catchlight on poster print top edge
                Rectangle {
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                    anchors.leftMargin: 5; anchors.rightMargin: 5; anchors.topMargin: 1
                    height: 1
                    color: card.hovered ? "#44ffffff" : "#1affffff"
                }

                // Coated-paper / Blu-ray slipcase diagonal specular foil sweep (active only on hover!)
                Loader {
                    anchors.fill: parent
                    anchors.margins: 1
                    active: card.hoverAmount > 0.01 && !Theme.reducedMotion
                    sourceComponent: ShaderEffect {
                        property real hoverAmt: card.hoverAmount
                        property vector2d mouseUv: Qt.vector2d(card.ptrX, card.ptrY)
                        property color accentTint: card.microTagWarm ? "#f5c451" : Theme.ambientSpillColor
                        fragmentShader: "qrc:/luma/poster_sheen.frag.qsb"
                    }
                }

                // Perforated 35mm film-frame progress ruler
                Item {
                    visible: card.hasProgress
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    anchors.leftMargin: 8; anchors.rightMargin: 8; anchors.bottomMargin: 7
                    height: 7

                    // Filmstrip base rail
                    Rectangle {
                        anchors.left: parent.left; anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        height: 3; radius: 1.5
                        color: "#44000000"
                        border.width: 1; border.color: "#22ffffff"
                    }

                    // Micro sprocket ticks across the rail
                    Row {
                        anchors.fill: parent
                        anchors.leftMargin: 2; anchors.rightMargin: 2
                        spacing: Math.max(4, Math.floor((width - 4) / 14))
                        Repeater {
                            model: 12
                            Rectangle {
                                width: 1.5; height: 2
                                anchors.verticalCenter: parent.verticalCenter
                                color: "#34ffffff"
                            }
                        }
                    }

                    // Watched film segment in warm cinema amber-gold / ivory
                    Rectangle {
                        id: progressFill
                        anchors.left: parent.left
                        anchors.verticalCenter: parent.verticalCenter
                        height: 3; radius: 1.5
                        width: Math.max(4, parent.width * Math.min(1.0, card.itemData.progress || 0))
                        gradient: Gradient {
                            orientation: Gradient.Horizontal
                            GradientStop { position: 0.0; color: "#e8b44c" }
                            GradientStop { position: 1.0; color: "#fff4d4" }
                        }
                    }

                    // Bright playhead needle
                    Rectangle {
                        x: Math.min(parent.width - 2, Math.max(0, progressFill.width - 1))
                        anchors.verticalCenter: parent.verticalCenter
                        width: 2; height: 7; radius: 1
                        color: "#ffffff"
                    }
                }
            }

            // Top-Left Favorite Heart (fixed 28x28 GPU-scaled, cleanly separated from top-right micro-tag)
            Rectangle {
                z: 10
                anchors.top: parent.top; anchors.left: parent.left; anchors.margins: 8
                width: 28; height: 28; radius: 14
                visible: card.hovered || !!card.itemData.isFavorite
                color: !!card.itemData.isFavorite ? (card.hovered ? "#e6c82822" : "#c0a81d18") : "#c0090a0c"
                border.width: 1; border.color: "#32ffffff"
                scale: (heartMa.pressed && !Theme.reducedMotion) ? 0.90 : (card.hovered ? 1.0 : 0.785)
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutQuint } }

                VectorIcon {
                    anchors.centerIn: parent
                    name: "heart"
                    size: 13
                    filled: !!card.itemData.isFavorite
                    color: "#ffffff"
                }
                MouseArea {
                    id: heartMa
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: card.favoriteToggled(card.itemData)
                }
            }

            // Quiet Hover Quick-Play Button (GPU opacity + scale only)
            Rectangle {
                z: 10
                anchors.right: parent.right; anchors.bottom: parent.bottom; anchors.margins: 10
                width: 32; height: 32; radius: 16
                visible: opacity > 0.01
                opacity: card.hovered ? 1.0 : 0.0
                scale: (playMa.pressed && !Theme.reducedMotion) ? 0.92 : (card.hovered ? 1.0 : 0.92)
                color: "#f5f4f0"
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutQuint } }
                VectorIcon { anchors.centerIn: parent; name: "play"; size: 12; color: "#090a0c" }
                MouseArea {
                    id: playMa
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: card.playClicked(card.itemData)
                }
            }
        }

        // Restrained Editorial Footer: Title + Year · Rating (file size belongs in DetailSheet!)
        Column {
            width: parent.width
            spacing: 2
            Text {
                width: parent.width
                text: card.itemData.title || "Untitled"
                color: Theme.ink1
                font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.Medium
                elide: Text.ElideRight
            }
            Text {
                width: parent.width
                elide: Text.ElideRight
                color: Theme.ink3
                font.family: Theme.fontMono; font.pixelSize: 11
                text: {
                    var parts = []
                    if (card.itemData.year && card.itemData.year > 0) parts.push(String(card.itemData.year))
                    if ((card.itemData.rating || 0) > 0.05) parts.push("★ " + Number(card.itemData.rating).toFixed(1))
                    if (card.itemData.seasonEpisode && card.itemData.seasonEpisode.length > 0) parts.push(card.itemData.seasonEpisode)
                    if (parts.length === 0 && (card.itemData.durationSec || 0) > 30) parts.push(Theme.formatTime(card.itemData.durationSec))
                    if (parts.length === 0 && card.itemData.container) parts.push(String(card.itemData.container).toUpperCase())
                    return parts.join(" · ")
                }
            }
        }
    }
}
