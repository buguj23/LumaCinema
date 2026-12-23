import QtQuick

Item {
    id: card
    width: 164
    height: 278

    property var itemData: ({})
    signal clicked(var item)
    signal playClicked(var item)
    signal favoriteToggled(var item)

    function hashHue(str) {
        var h = 0
        for (var i = 0; i < str.length; ++i) h = (h * 31 + str.charCodeAt(i)) % 360
        return h / 360.0
    }

    readonly property real hue: hashHue(itemData.title || "Luma")
    readonly property string posterUrl: (itemData.posterPath && itemData.posterPath.length > 0) ? ("file://" + itemData.posterPath) : ""

    // P0 FIX (#1): Card background MouseArea sits at z: 0 BEFORE top buttons (z: 10),
    // so Favorite Heart and Hover Play buttons are 100% clickable!
    MouseArea {
        id: ma
        anchors.fill: parent
        z: 0
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: card.clicked(card.itemData)
        onDoubleClicked: card.playClicked(card.itemData)
    }

    Column {
        anchors.fill: parent
        z: 1
        spacing: 7

        Item {
            width: parent.width
            height: 226
            scale: (ma.containsMouse || heartMa.containsMouse || playMa.containsMouse) ? 1.03 : 1.0
            Behavior on scale { NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutCubic } }

            Rectangle {
                anchors.fill: parent
                radius: 11
                clip: true
                border.width: 1
                border.color: (ma.containsMouse || heartMa.containsMouse || playMa.containsMouse) ? Theme.accent : Theme.borderSubtle

                gradient: Gradient {
                    GradientStop { position: 0.0; color: Qt.hsla(card.hue, 0.34, 0.24, 1.0) }
                    GradientStop { position: 0.55; color: Qt.hsla((card.hue + 0.08) % 1.0, 0.28, 0.14, 1.0) }
                    GradientStop { position: 1.0; color: "#0e1015" }
                }

                // Real local poster.jpg or ffmpeg-extracted video frame thumbnail
                Image {
                    id: posterImg
                    anchors.fill: parent
                    source: card.posterUrl
                    fillMode: Image.PreserveAspectCrop
                    asynchronous: true
                    cache: true
                    smooth: true
                    sourceSize.width: 328
                    visible: status === Image.Ready
                }

                // Subtle bottom readability gradient over real poster art
                Rectangle {
                    visible: posterImg.visible
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    height: 64
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: "#00000000" }
                        GradientStop { position: 1.0; color: "#a8080a0e" }
                    }
                }

                // Fallback typography ONLY when no poster/thumbnail exists
                Text {
                    visible: !posterImg.visible
                    anchors.centerIn: parent
                    width: parent.width - 22
                    text: card.itemData.title || "Untitled"
                    color: "#f2f4f8"
                    font.pixelSize: 15
                    font.weight: Font.DemiBold
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.Wrap
                    maximumLineCount: 3
                    elide: Text.ElideRight
                }

                // Top-Left spec badges
                Row {
                    anchors.top: parent.top; anchors.left: parent.left; anchors.margins: 8
                    spacing: 4
                    Repeater {
                        model: (card.itemData.badges || []).slice(0, 2)
                        Rectangle {
                            required property string modelData
                            height: 18; width: bTxt.implicitWidth + 10; radius: 5
                            color: "#c4101217"; border.width: 1; border.color: "#28ffffff"
                            Text { id: bTxt; anchors.centerIn: parent; text: modelData; color: "#ffffff"; font.pixelSize: 10; font.weight: Font.Bold; font.family: Theme.fontMono }
                        }
                    }
                }

                // Top-Right Clickable Favorite Heart (z: 10 above card MouseArea!)
                Rectangle {
                    z: 10
                    visible: ma.containsMouse || heartMa.containsMouse || playMa.containsMouse || !!card.itemData.isFavorite
                    anchors.top: parent.top; anchors.right: parent.right; anchors.margins: 8
                    width: 28; height: 28; radius: 14
                    color: heartMa.containsMouse ? "#e6101217" : "#bc101217"
                    border.width: 1; border.color: "#32ffffff"

                    VectorIcon {
                        anchors.centerIn: parent
                        name: "heart"
                        size: 13
                        filled: !!card.itemData.isFavorite
                        color: card.itemData.isFavorite ? "#ef4444" : "#f3f5f8"
                    }

                    MouseArea {
                        id: heartMa
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: function(mouse) {
                            mouse.accepted = true
                            card.favoriteToggled(card.itemData)
                        }
                    }
                }

                // Bottom-Right Clickable Instant Play Pill (z: 10 above card MouseArea!)
                Rectangle {
                    z: 10
                    visible: ma.containsMouse || heartMa.containsMouse || playMa.containsMouse
                    anchors.bottom: parent.bottom; anchors.right: parent.right; anchors.margins: 9
                    width: 34; height: 34; radius: 17
                    color: playMa.containsMouse ? "#ffffff" : "#ebffffff"

                    VectorIcon { anchors.centerIn: parent; name: "play"; size: 12; color: "#111214" }

                    MouseArea {
                        id: playMa
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: function(mouse) {
                            mouse.accepted = true
                            card.playClicked(card.itemData)
                        }
                    }
                }

                // Resume progress bar
                Rectangle {
                    visible: (card.itemData.progress || 0) > 0.01
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    height: 3; color: "#55000000"
                    Rectangle { height: parent.height; width: parent.width * Math.min(1.0, card.itemData.progress || 0); color: "#ffffff" }
                }
            }
        }

        Column {
            width: parent.width
            spacing: 2
            Text {
                width: parent.width
                text: card.itemData.title || "Unknown"
                color: Theme.ink1; font.pixelSize: 13; font.weight: Font.Medium; elide: Text.ElideRight
            }
            Text {
                width: parent.width
                text: {
                    var parts = []
                    if (card.itemData.year) parts.push("" + card.itemData.year)
                    if (card.itemData.seasonEpisode) parts.push(card.itemData.seasonEpisode)
                    var sz = Theme.formatBytes(card.itemData.sizeBytes)
                    if (sz.length > 0) parts.push(sz)
                    return parts.join("  ") || (card.itemData.container || "MEDIA").toUpperCase()
                }
                color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11; elide: Text.ElideRight
            }
        }
    }
}
