import QtQuick

// LumaCinema v0.4 — Frameless Archival Poster Card
// - Crisp 6px film-print corners (zero bubbly SaaS card rounding)
// - Maximum 1 restrained top-right micro-tag (no rainbow badge pile)
// - Clean 2-line typography footer (Title + Year / Rating; file size moved to DetailSheet)
// - Pure GPU hover polish: crisp 1px edge highlight + fade-in play emblem (zero layout-shifting float!)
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

            MouseArea {
                id: cardMa
                z: 0
                anchors.fill: parent
                hoverEnabled: true
                acceptedButtons: Qt.LeftButton | Qt.RightButton
                cursorShape: Qt.PointingHandCursor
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
                border.width: (card.hovered || card.activeFocus) ? 1.5 : 1
                border.color: (card.hovered || card.activeFocus)
                              ? (Theme.darkMode ? "#b8ffffff" : Theme.accent)
                              : Theme.borderSubtle
                scale: (cardMa.pressed && !Theme.reducedMotion) ? 0.982 : 1.0
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                Behavior on border.color { ColorAnimation { duration: Theme.durFast } }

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

                // Razor-thin 2px optical progress line
                Rectangle {
                    visible: card.hasProgress
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    anchors.leftMargin: 8; anchors.rightMargin: 8; anchors.bottomMargin: 8
                    height: 2; radius: 1; color: "#40ffffff"
                    Rectangle {
                        height: parent.height; radius: 1
                        width: parent.width * Math.min(1.0, card.itemData.progress || 0)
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
