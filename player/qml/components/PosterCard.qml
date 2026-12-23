import QtQuick

// 1:1 MyPlayerGO Poster Card with TRUE rounded-corner artwork mask & proper z-order!
Item {
    id: card
    width: 164
    height: 278

    property var itemData: ({})
    signal clicked(var item)
    signal playClicked(var item)
    signal favoriteToggled(var item)
    signal contextMenuRequested(real gx, real gy, var item)

    readonly property bool hovered: cardMa.containsMouse || heartMa.containsMouse || playMa.containsMouse
    readonly property string posterUrl: (itemData && itemData.posterPath && itemData.posterPath.length > 0)
                                        ? ("file://" + itemData.posterPath) : ""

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
            height: 230

            // Base card MouseArea sits at z: 0 BELOW heart & play buttons (z: 10)!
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
                radius: 11
                border.width: card.hovered ? 1.5 : 1
                border.color: card.hovered ? Theme.accent : Theme.borderSubtle
                scale: card.hovered ? 1.022 : 1.0
                Behavior on scale { NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutCubic } }

                gradient: Gradient {
                    GradientStop { position: 0.0; color: card.grad[0] }
                    GradientStop { position: 1.0; color: card.grad[1] }
                }

                // TRUE rounded-corner masked artwork (zero sharp corners poking out!)
                RoundedImage {
                    id: posterImg
                    anchors.fill: parent
                    anchors.margins: 1
                    radius: 10
                    source: card.posterUrl
                    maxDecodeWidth: 360
                }

                // Subtle bottom readability scrim when artwork is present
                Rectangle {
                    visible: posterImg.ready
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    anchors.margins: 1
                    height: 58; radius: 10
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: "#00000000" }
                        GradientStop { position: 1.0; color: "#cc090b0f" }
                    }
                }

                // Fallback monogram + title ONLY when no artwork exists
                Text {
                    visible: !posterImg.ready
                    anchors.centerIn: parent
                    anchors.verticalCenterOffset: -10
                    text: (card.itemData.title || "L").substring(0, 1).toUpperCase()
                    color: "#22ffffff"
                    font.family: Theme.fontSans
                    font.pixelSize: 64
                    font.weight: Font.Bold
                }

                Text {
                    visible: !posterImg.ready
                    anchors.left: parent.left; anchors.right: parent.right
                    anchors.bottom: parent.bottom; anchors.margins: 10
                    text: card.itemData.title || "Untitled"
                    color: "#f0f2f6"
                    font.pixelSize: 12; font.weight: Font.DemiBold
                    maximumLineCount: 2; wrapMode: Text.Wrap; elide: Text.ElideRight
                }

                // Top-left crisp spec badges
                Row {
                    anchors.top: parent.top; anchors.left: parent.left; anchors.margins: 8
                    spacing: 4
                    Repeater {
                        model: {
                            var out = (card.itemData.badges || []).slice(0, 2)
                            if ((card.itemData.episodeCount || 0) > 1) {
                                out = ["共 " + card.itemData.episodeCount + " 集"].concat(out.slice(0, 1))
                            }
                            return out
                        }
                        Rectangle {
                            required property string modelData
                            height: 17; width: bTxt.implicitWidth + 9; radius: 4
                            color: modelData.indexOf("共 ") === 0 ? "#e02563eb" : "#cc101218"
                            border.width: 1; border.color: "#2effffff"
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

                // Watched checkmark pill (bottom-left when watched & no active progress)
                Rectangle {
                    visible: !!card.itemData.isWatched && (card.itemData.progress || 0) <= 0.01
                    anchors.left: parent.left; anchors.bottom: parent.bottom; anchors.margins: 8
                    width: 20; height: 20; radius: 10
                    color: "#dd16a34a"
                    border.width: 1; border.color: "#66ffffff"
                    VectorIcon { anchors.centerIn: parent; name: "check"; size: 11; color: "#ffffff" }
                }

                // Progress bar
                Rectangle {
                    visible: (card.itemData.progress || 0) > 0.01
                    anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                    anchors.leftMargin: 6; anchors.rightMargin: 6; anchors.bottomMargin: 5
                    height: 3; radius: 1.5; color: "#44000000"
                    Rectangle {
                        height: parent.height; radius: 1.5
                        width: parent.width * Math.min(1.0, card.itemData.progress || 0)
                        color: "#ffffff"
                    }
                }
            }

            // Heart favorite button at z: 10
            Rectangle {
                z: 10
                anchors.top: parent.top; anchors.right: parent.right; anchors.margins: 8
                width: 28; height: 28; radius: 14
                visible: card.hovered || !!card.itemData.isFavorite
                color: !!card.itemData.isFavorite ? "#e0e11d48" : "#c8101218"
                border.width: 1; border.color: "#40ffffff"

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

            // Quick play button at z: 10
            Rectangle {
                z: 10
                anchors.right: parent.right; anchors.bottom: parent.bottom; anchors.margins: 10
                width: 34; height: 34; radius: 17
                visible: card.hovered
                color: "#f2ffffff"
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
                spacing: 6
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
