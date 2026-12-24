import QtQuick

// Refined Editorial Poster Card:
// - Clean border/elevation on bright white anime scenes (no muddy bottom stain when no progress bar!)
// - Dedicated 1:1 Vinyl Sleeve framing for square audio album art (never stretched to 2:3 movie poster!)
// - Tactile pointer-down press scale (0.98) + quiet unhovered favorite dot
Item {
    id: card
    width: 164
    height: artHeight + 48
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

    readonly property int artHeight: landscapeMode ? Math.round(width * 9 / 16) : Math.round(width * 1.40)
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

    function badgePriority(b) {
        var u = String(b || "").toUpperCase()
        if (u === "8K" || u === "4K" || u === "1080P" || u === "720P") return 10
        if (u === "DV" || u === "HDR10+" || u === "HDR10" || u === "HDR" || u === "HLG") return 20
        if (u === "10-BIT" || u === "12-BIT") return 30
        if (u === "ATMOS" || u === "TRUEHD" || u === "DTS-HD" || u === "HI-RES" || u === "FLAC") return 40
        if (u === "HEVC" || u === "AV1" || u === "AVC") return 50
        return 60
    }

    function prioritizedBadges(raw) {
        if (!raw || raw.length === 0) return []
        var arr = raw.slice()
        arr.sort(function(a, b) { return badgePriority(a) - badgePriority(b) })
        var out = []
        var hasRes = false
        for (var i = 0; i < arr.length; ++i) {
            var p = badgePriority(arr[i])
            if (p === 10) {
                if (hasRes) continue
                hasRes = true
            }
            out.push(arr[i])
        }
        return out
    }

    function fallbackMonogram(title) {
        var raw = String(title || "L").trim()
        var stripped = raw.replace(/^[\d\s._\-]+/, "")
        var src = stripped.length > 0 ? stripped : raw
        return (src.length > 0 ? src.substring(0, 1) : "L").toUpperCase()
    }

    function hueGradient(seed) {
        var palettes = [
            ["#1a2333", "#2b3b54"],
            ["#241d31", "#3b2c52"],
            ["#192826", "#254440"],
            ["#2f211a", "#523526"],
            ["#26242c", "#3e3b47"],
            ["#1c2530", "#2f4156"]
        ]
        var h = 0
        var s = seed || "Luma"
        for (var i = 0; i < s.length; ++i) h = ((h << 5) - h + s.charCodeAt(i)) | 0
        return palettes[Math.abs(h) % palettes.length]
    }

    readonly property var grad: hueGradient(itemData.title)

    Column {
        anchors.fill: parent
        spacing: 8

        Item {
            id: posterWrap
            width: parent.width
            height: card.artHeight

            // Subtle neutral elevation shadow (GPU Translate — zero layout reflow!)
            Rectangle {
                z: 0
                x: 4
                y: 3
                width: parent.width - 8
                height: parent.height - 2
                radius: 12
                color: Theme.darkMode ? (card.hovered ? "#54000000" : "#2c000000")
                                      : (card.hovered ? "#240f172a" : "#140f172a")
                transform: Translate {
                    y: (card.hovered && !Theme.reducedMotion) ? 4 : 0
                    Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutQuint } }
                }
            }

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
                width: parent.width
                height: parent.height
                radius: 12
                border.width: (card.hovered || card.activeFocus) ? 1.5 : 1
                border.color: (card.hovered || card.activeFocus) ? Theme.accent : (Theme.darkMode ? "#20ffffff" : "#1c0f172a")
                scale: (cardMa.pressed && !Theme.reducedMotion) ? 0.98 : 1.0
                transform: Translate {
                    y: (card.hovered && !Theme.reducedMotion) ? -2 : 0
                    Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutQuint } }
                }
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                Behavior on border.color { ColorAnimation { duration: Theme.durFast } }

                gradient: Gradient {
                    GradientStop { position: 0.0; color: card.grad[0] }
                    GradientStop { position: 1.0; color: card.grad[1] }
                }

                // Video Poster / Backdrop (full bleed rounded artwork)
                RoundedImage {
                    id: posterImg
                    visible: !card.isAudioItem
                    anchors.fill: parent
                    anchors.margins: 1
                    radius: 11
                    source: card.isAudioItem ? "" : card.posterUrl
                    maxDecodeWidth: card.landscapeMode ? 520 : 360
                }

                // Dedicated Square Album Sleeve presentation for Audio items (no stretched 2:3 neon rectangles!)
                Item {
                    id: audioSleeve
                    visible: card.isAudioItem
                    anchors.fill: parent
                    anchors.margins: 1

                    readonly property real sleeveSize: Math.min(width - 24, height - 46)

                    // Subtle dark vinyl disc peeking out behind album sleeve
                    Rectangle {
                        visible: !card.landscapeMode
                        width: audioSleeve.sleeveSize * 0.84
                        height: width
                        radius: width / 2
                        anchors.horizontalCenter: parent.horizontalCenter
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.verticalCenterOffset: -18
                        color: "#0b0d12"
                        border.width: 1; border.color: "#28ffffff"
                    }

                    Rectangle {
                        anchors.centerIn: parent
                        anchors.verticalCenterOffset: card.landscapeMode ? 0 : 8
                        width: audioSleeve.sleeveSize
                        height: audioSleeve.sleeveSize
                        radius: 10
                        color: "#151821"
                        border.width: 1; border.color: "#36ffffff"

                        RoundedImage {
                            id: audioCoverImg
                            anchors.fill: parent; anchors.margins: 1; radius: 9
                            source: card.isAudioItem ? card.posterUrl : ""
                            maxDecodeWidth: 260
                        }

                        VectorIcon {
                            visible: !audioCoverImg.ready
                            anchors.centerIn: parent
                            name: "music"; size: 32; color: "#55ffffff"
                        }
                    }
                }

                // Bottom scrim ONLY when progress bar or fallback title sits on the artwork (keeps bright posters clean!)
                Rectangle {
                    visible: card.hasProgress || (!card.isAudioItem && !posterImg.ready)
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    anchors.margins: 1
                    height: card.hasProgress ? 36 : 56; radius: 11
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: "#00000000" }
                        GradientStop { position: 1.0; color: "#cc090b0f" }
                    }
                }

                // Video monogram fallback ONLY when no artwork exists
                Text {
                    visible: !card.isAudioItem && !posterImg.ready
                    anchors.centerIn: parent
                    anchors.verticalCenterOffset: -10
                    text: card.fallbackMonogram(card.itemData.title)
                    color: "#24ffffff"
                    font.family: Theme.fontSans
                    font.pixelSize: 58
                    font.weight: Font.Bold
                }

                Text {
                    visible: !card.isAudioItem && !posterImg.ready
                    anchors.left: parent.left; anchors.right: parent.right
                    anchors.bottom: parent.bottom; anchors.margins: 10
                    text: card.itemData.title || "Untitled"
                    color: "#f0f2f6"
                    font.pixelSize: 12; font.weight: Font.DemiBold
                    maximumLineCount: 2; wrapMode: Text.Wrap; elide: Text.ElideRight
                }

                // Top-left refined spec badges (clamped away from top-right favorite heart!)
                Row {
                    anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
                    anchors.topMargin: 8; anchors.leftMargin: 8; anchors.rightMargin: 40
                    spacing: 4
                    clip: true
                    Repeater {
                        model: {
                            var sorted = card.prioritizedBadges(card.itemData.badges)
                            var out = sorted.slice(0, 2)
                            if (card.itemData.isExtra) {
                                out = ["特典"].concat(out.slice(0, 1))
                            } else if ((card.itemData.episodeCount || 0) > 1) {
                                out = ["共 " + card.itemData.episodeCount + " 集"].concat(out.slice(0, 1))
                            }
                            return out
                        }
                        Rectangle {
                            required property string modelData
                            height: 17; width: bTxt.implicitWidth + 9; radius: 4
                            color: modelData === "特典" ? "#cc7c3aed"
                                 : (modelData.indexOf("共 ") === 0 ? "#d62563eb"
                                 : (modelData === "DV" ? "#d66d28d9"
                                 : ((modelData === "HDR" || modelData === "HDR10+" || modelData === "HDR10" || modelData === "HLG") ? "#ccb45309"
                                 : "#bf0e1016")))
                            border.width: 1; border.color: "#28ffffff"
                            Text {
                                id: bTxt
                                anchors.centerIn: parent
                                text: modelData
                                color: "#f3f5f8"
                                font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.DemiBold
                            }
                        }
                    }
                }

                // Watched checkmark pill (quiet dark translucent dot)
                Rectangle {
                    visible: !!card.itemData.isWatched && !card.hasProgress
                    anchors.left: parent.left; anchors.bottom: parent.bottom; anchors.margins: 8
                    width: 20; height: 20; radius: 10
                    color: "#d416a34a"
                    border.width: 1; border.color: "#55ffffff"
                    VectorIcon { anchors.centerIn: parent; name: "check"; size: 11; color: "#ffffff" }
                }

                // Playback Progress bar
                Rectangle {
                    visible: card.hasProgress
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    anchors.leftMargin: 8; anchors.rightMargin: 8; anchors.bottomMargin: 7
                    height: 3; radius: 1.5; color: "#44ffffff"
                    Rectangle {
                        height: parent.height; radius: 1.5
                        width: parent.width * Math.min(1.0, card.itemData.progress || 0)
                        color: "#ffffff"
                    }
                }
            }

            // Tasteful Favorite Heart (fixed 28x28 GPU-scaled pill: 0.785 resting -> 1.0 hover, zero layout thrash!)
            Rectangle {
                z: 10
                anchors.top: parent.top; anchors.right: parent.right; anchors.margins: 8
                width: 28
                height: 28
                radius: 14
                visible: card.hovered || !!card.itemData.isFavorite
                color: !!card.itemData.isFavorite ? (card.hovered ? "#e8e11d48" : "#c4be123c") : "#c4101218"
                border.width: 1; border.color: "#38ffffff"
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

            // Hover Quick-Play Button (fades & scales subtly from 0.92 -> 1.0)
            Rectangle {
                z: 10
                anchors.right: parent.right; anchors.bottom: parent.bottom; anchors.margins: 10
                width: 34; height: 34; radius: 17
                visible: opacity > 0.01
                opacity: card.hovered ? 1.0 : 0.0
                scale: (playMa.pressed && !Theme.reducedMotion) ? 0.92 : (card.hovered ? 1.0 : 0.92)
                color: "#f4ffffff"
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast } }
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutQuint } }
                VectorIcon { anchors.centerIn: parent; name: "play"; size: 13; color: "#0c0d10" }
                MouseArea {
                    id: playMa
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: card.playClicked(card.itemData)
                }
            }
        }

        // Card Typography Footer (clean 2-row hierarchy with tabular monospace metadata)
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
            Row {
                width: parent.width
                clip: true
                spacing: 6
                Text {
                    visible: (card.itemData.rating || 0) > 0.05
                    text: "★ " + Number(card.itemData.rating || 0).toFixed(1)
                    color: Theme.badgeHdr; font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.DemiBold
                }
                Text {
                    visible: !!(card.itemData.year && card.itemData.year > 0)
                    text: card.itemData.year ? String(card.itemData.year) : ""
                    color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                }
                Text {
                    visible: !!(card.itemData.seasonEpisode && card.itemData.seasonEpisode.length > 0)
                    text: card.itemData.seasonEpisode || ""
                    color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                }
                Text {
                    visible: (card.itemData.sizeBytes || 0) > 0
                    text: Theme.formatSize(card.itemData.sizeBytes)
                    color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                }
            }
        }
    }
}
