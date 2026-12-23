import QtQuick

Item {
    id: ticket
    width: 320
    height: 184

    property var ticketData: ({})
    signal deleteRequested(int id)
    signal playRequested(string path, string title)

    readonly property var barcodeList: ticketData.barcode || []
    readonly property bool hasPlayablePath: !!(ticketData.path && ticketData.path.length > 0)

    Rectangle {
        anchors.fill: parent
        radius: 14
        color: Theme.bgRaised
        border.width: 1
        border.color: cardMa.containsMouse && ticket.hasPlayablePath ? Theme.accent : Theme.borderSubtle

        MouseArea {
            id: cardMa
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: ticket.hasPlayablePath ? Qt.PointingHandCursor : Qt.ArrowCursor
            onClicked: {
                if (ticket.hasPlayablePath) {
                    ticket.playRequested(ticket.ticketData.path, ticket.ticketData.title || "")
                }
            }
        }

        Column {
            anchors.fill: parent
            anchors.margins: 16
            spacing: 8

            Row {
                width: parent.width
                Text {
                    text: ticket.ticketData.title || "Cinema Ticket"
                    color: Theme.ink1
                    font.family: Theme.fontSans
                    font.pixelSize: 15
                    font.weight: Font.Bold
                    elide: Text.ElideRight
                    width: parent.width - 68
                }
                Row {
                    spacing: 4
                    Text {
                        text: "★".repeat(Math.max(1, Math.min(5, ticket.ticketData.rating || 5)))
                        color: Theme.badgeHdr
                        font.pixelSize: 11
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    VectorIcon {
                        name: "trash"
                        size: 13
                        color: delMa.containsMouse ? "#ef4444" : Theme.ink3
                        anchors.verticalCenter: parent.verticalCenter
                        MouseArea {
                            id: delMa
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: ticket.deleteRequested(ticket.ticketData.id || 0)
                        }
                    }
                }
            }

            Text {
                width: parent.width
                text: (ticket.ticketData.watchedAt || "") + (ticket.ticketData.specs ? (" · " + ticket.ticketData.specs) : "")
                color: Theme.ink3
                font.family: Theme.fontMono
                font.pixelSize: 10
                elide: Text.ElideRight
            }

            Text {
                width: parent.width
                text: ticket.ticketData.note || "LumaCinema 观影留念"
                color: Theme.ink2
                font.family: Theme.fontSans
                font.pixelSize: 12
                elide: Text.ElideRight
                maximumLineCount: 2
                wrapMode: Text.Wrap
            }

            // Dynamic Movie Barcode Strip (strictly divides by barcodeList.length!)
            Rectangle {
                width: parent.width
                height: 22
                radius: 6
                clip: true
                color: Theme.bgSunken
                border.width: 1
                border.color: Theme.borderSubtle

                Row {
                    anchors.fill: parent
                    Repeater {
                        model: ticket.barcodeList
                        Rectangle {
                            required property string modelData
                            width: parent.width / Math.max(1, ticket.barcodeList.length)
                            height: parent.height
                            color: modelData
                        }
                    }
                }
            }

            Text {
                visible: ticket.hasPlayablePath
                text: "点击票根回看影片"
                color: Theme.accent
                font.pixelSize: 10
            }
        }
    }
}
