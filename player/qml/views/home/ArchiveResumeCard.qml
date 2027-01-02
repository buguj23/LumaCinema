pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Fladder large landscape resume card + Folia tilt & sheen
Item {
    id: card
    property var itemData: ({})
    property color accentColor: "#c5a16b"
    property color bgColor: Theme.darkMode ? "#182024" : "#e8e5e1"
    property bool hovered: cardMa.containsMouse

    signal playRequested(var item)
    signal detailRequested(var item)
    signal favoriteRequested(var item)
    signal contextMenuRequested(real gx, real gy, var item)

    function safeMeta(it) {
        if (!it) return ""
        if (it.badges && it.badges.length > 0) return String(it.badges[0])
        if (it.container) return String(it.container).toUpperCase()
        return "正片"
    }

    readonly property real progress: {
        if (!itemData) return 0
        var p = Number(itemData.progress || 0)
        if (p <= 0 && (itemData.resumeSec || 0) > 0 && (itemData.durationSec || 0) > 0) {
            p = Number(itemData.resumeSec) / Number(itemData.durationSec)
        }
        return Math.max(0, Math.min(1, p))
    }
    readonly property string artSource: {
        if (!itemData) return ""
        if (itemData.backdropPath && String(itemData.backdropPath).length > 0) return String(itemData.backdropPath)
        return itemData.posterPath ? String(itemData.posterPath) : ""
    }

    property real hoverT: 0
    Behavior on hoverT { enabled: !Theme.reducedMotion; NumberAnimation { duration: 340; easing.type: Easing.OutQuint } }
    hoverT: hovered ? 1.0 : 0.0

    height: Math.round(width * 9 / 16)

    transform: Translate { y: -card.hoverT * 4 }

    // Soft ambient shadow
    Rectangle {
        anchors.fill: artBox
        radius: 12
        color: "transparent"
        border.width: 1
        border.color: card.accentColor
        opacity: card.hoverT * 0.28
    }

    Item {
        id: artBox
        width: parent.width
        height: Math.round(parent.width * 9 / 16)
        clip: false

        ArtImage {
            width: parent.width
            height: parent.height
            radius: 12
            maxDim: 1200
            source: card.artSource
            skeletonColor: card.bgColor === "#e8e5e1" ? "#dcd8cf" : "#20292d"
            transform: Scale { origin.x: width/2; origin.y: height/2; xScale: 1 + card.hoverT * 0.035; yScale: 1 + card.hoverT * 0.035 }
            clip: true
        }

        // Bottom gradient for legibility (Fladder banner gradient)
        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
            height: Math.round(parent.height * 0.56)
            radius: 12
            gradient: Gradient {
                GradientStop { position: 0.0; color: "#00000000" }
                GradientStop { position: 0.45; color: "#66000000" }
                GradientStop { position: 1.0; color: "#dc000000" }
            }
        }

        // Hairline border (Folia Hairline / Fladder defaultPosterDecoration)
        Rectangle {
            anchors.fill: parent
            radius: 12
            color: "transparent"
            border.width: 1
            border.color: Theme.darkMode ? "#2effffff" : "#1a000000"
        }

        // Sheen band following pointer horizontally
        Rectangle {
            width: parent.width * 0.42
            height: parent.height * 1.6
            y: -parent.height * 0.3
            x: cardMa.mouseX - width * 0.5 - 40
            rotation: 18
            opacity: card.hoverT * 0.10
            visible: card.hoverT > 0.01
            gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop { position: 0.0; color: "#00ffffff" }
                GradientStop { position: 0.5; color: "#ffffffff" }
                GradientStop { position: 1.0; color: "#00ffffff" }
            }
        }

        // Heart badge (top-left corner, never overlaps title)
        Rectangle {
            visible: !!(card.itemData && card.itemData.isFavorite)
            width: 24; height: 24; radius: 12
            x: 12; y: 12
            color: "#d9564a"
            Text {
                anchors.centerIn: parent
                text: "♥"
                color: "#ffffff"
                font.pixelSize: 13
            }
        }

        // Title & subtitle bottom-left on image (Fladder style)
        Column {
            anchors.left: parent.left; anchors.leftMargin: 18
            anchors.bottom: parent.bottom; anchors.bottomMargin: 20
            anchors.right: playFab.left; anchors.rightMargin: 14
            spacing: 4

            Text {
                width: parent.width
                text: (card.itemData && card.itemData.title) ? String(card.itemData.title) : ""
                color: "#ffffff"
                font.family: Theme.fontSans
                font.pixelSize: 19
                font.weight: Font.Bold
                elide: Text.ElideRight
            }
            Text {
                width: parent.width
                text: {
                    if (!card.itemData) return ""
                    var parts = []
                    if (card.itemData.year) parts.push(String(card.itemData.year))
                    var rem = (card.itemData.resumeSec || 0)
                    if (rem > 10) parts.push("续播 " + Theme.formatTime(rem))
                    else if (card.itemData.durationSec) parts.push(Theme.formatTime(card.itemData.durationSec))
                    if (card.itemData.badges && card.itemData.badges.length > 0) parts.push(String(card.itemData.badges[0]))
                    return parts.join("  ·  ")
                }
                color: "#d9ffffff"
                font.family: Theme.fontSans
                font.pixelSize: 12
                elide: Text.ElideRight
            }
        }

        // White circular quick-play FAB (Folia ActionMark + Fladder badge)
        Rectangle {
            id: playFab
            width: 46; height: 46; radius: 23
            anchors.right: parent.right; anchors.rightMargin: 14
            anchors.bottom: parent.bottom; anchors.bottomMargin: 14
            color: cardMa.containsMouse ? "#ffffff" : "#f2ffffff"
            scale: card.hovered ? 1.06 : 1.0
            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized } }

            VectorIcon { anchors.centerIn: parent; name: "play"; size: 20; color: "#14181a" }

            MouseArea {
                anchors.fill: parent
                hoverEnabled: false
                cursorShape: Qt.PointingHandCursor
                onClicked: function(m) { m.accepted = true; card.playRequested(card.itemData) }
            }
        }

        // Fladder bottom progress bar (flush with lower rounded edge)
        Item {
            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
            anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.bottomMargin: 4
            height: 3
            visible: card.progress > 0.005

            Rectangle { anchors.fill: parent; radius: 1.5; color: "#38ffffff" }
            Rectangle {
                width: parent.width * card.progress
                height: parent.height
                radius: 1.5
                color: card.accentColor
            }
        }

        MouseArea {
            id: cardMa
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            cursorShape: Qt.PointingHandCursor
            onClicked: function(m) {
                if (m.button === Qt.RightButton) {
                    var gp = card.mapToGlobal(m.x, m.y)
                    card.contextMenuRequested(gp.x, gp.y, card.itemData)
                } else {
                    card.detailRequested(card.itemData)
                }
            }
        }
    }

}
