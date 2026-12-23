import QtQuick

// MyPlayerGO-inspired Cinema Boarding-Pass Ticket Card with HD PNG Export & Clipboard Copy!
Item {
    id: ticket
    width: 344
    height: 204

    property var ticketData: ({})
    property int serialIndex: 1
    signal deleteRequested(int id)
    signal playRequested(string path, string title, int sourceId)

    readonly property var barcodeList: ticketData.barcode || []
    readonly property bool hasPlayablePath: !!(ticketData.path && ticketData.path.length > 0)

    Rectangle {
        id: ticketSurface
        anchors.fill: parent
        radius: 15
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
                    ticket.playRequested(ticket.ticketData.path, ticket.ticketData.title || "", ticket.ticketData.sourceId || 0)
                }
            }
        }

        Column {
            anchors.fill: parent
            anchors.margins: 16
            spacing: 7

            // Boarding-pass header strip: ADMIT ONE + Serial # + Export/Copy/Delete controls
            Item {
                width: parent.width; height: 22

                Row {
                    anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                    Rectangle {
                        height: 18; width: admitLbl.implicitWidth + 12; radius: 4
                        color: Theme.accentSoft
                        Text {
                            id: admitLbl; anchors.centerIn: parent
                            text: "ADMIT ONE"
                            color: Theme.accent; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                        }
                    }
                    Text {
                        text: "#" + ("000" + ticket.serialIndex).slice(-3) + " · " + (ticket.ticketData.watchedAt || "")
                        color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 10
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }

                Row {
                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                    z: 5
                    VectorIcon {
                        name: "copy"; size: 13
                        color: copyMa.containsMouse ? Theme.accent : Theme.ink3
                        anchors.verticalCenter: parent.verticalCenter
                        MouseArea {
                            id: copyMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: desktop.copyItemImage(ticketSurface)
                        }
                    }
                    VectorIcon {
                        name: "download"; size: 13
                        color: expMa.containsMouse ? Theme.accent : Theme.ink3
                        anchors.verticalCenter: parent.verticalCenter
                        MouseArea {
                            id: expMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: desktop.exportItemToPng(ticketSurface, ticket.ticketData.title || "ticket", false)
                        }
                    }
                    VectorIcon {
                        name: "trash"; size: 13
                        color: delMa.containsMouse ? "#ef4444" : Theme.ink3
                        anchors.verticalCenter: parent.verticalCenter
                        MouseArea {
                            id: delMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: ticket.deleteRequested(ticket.ticketData.id || 0)
                        }
                    }
                }
            }

            // Title + Rating
            Row {
                width: parent.width
                Text {
                    text: ticket.ticketData.title || "Cinema Ticket"
                    color: Theme.ink1
                    font.family: Theme.fontSans; font.pixelSize: 16; font.weight: Font.Bold
                    elide: Text.ElideRight
                    width: parent.width - 74
                }
                Text {
                    text: "★".repeat(Math.max(1, Math.min(5, ticket.ticketData.rating || 5)))
                    color: Theme.badgeHdr; font.pixelSize: 12
                    width: 74; horizontalAlignment: Text.AlignRight
                    anchors.verticalCenter: parent.verticalCenter
                }
            }

            // Technical cinema specs
            Text {
                width: parent.width
                text: ticket.ticketData.specs || "Linux Wayland HDR · PipeWire · mpv 0.42"
                color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 10
                elide: Text.ElideRight
            }

            // Personal note
            Text {
                width: parent.width
                text: ticket.ticketData.note || "LumaCinema 观影留念"
                color: Theme.ink2; font.family: Theme.fontSans; font.pixelSize: 12
                elide: Text.ElideRight; maximumLineCount: 2; wrapMode: Text.Wrap
                height: 32
            }

            // Perforated tear-line visual accent
            Row {
                width: parent.width; spacing: 5; clip: true; height: 2
                Repeater {
                    model: 34
                    Rectangle { width: 5; height: 1; color: Theme.borderStrong; opacity: 0.65 }
                }
            }

            // Dynamic Full-Duration 12-Point Movie Barcode Strip (zero-FBO pure Qt Quick rounded caps!)
            Item {
                width: parent.width
                height: 24

                Row {
                    anchors.fill: parent
                    Repeater {
                        model: ticket.barcodeList
                        Item {
                            required property int index
                            required property string modelData
                            readonly property bool isFirst: index === 0
                            readonly property bool isLast: index === ticket.barcodeList.length - 1
                            width: parent.width / Math.max(1, ticket.barcodeList.length)
                            height: parent.height

                            Rectangle {
                                anchors.fill: parent
                                radius: (parent.isFirst || parent.isLast) ? 6 : 0
                                color: parent.modelData
                            }
                            // Square off inner edge of first/last stripes so stripes join seamlessly
                            Rectangle {
                                visible: parent.isFirst && !parent.isLast
                                anchors.right: parent.right; anchors.top: parent.top; anchors.bottom: parent.bottom
                                width: Math.min(8, parent.width * 0.5)
                                color: parent.modelData
                            }
                            Rectangle {
                                visible: parent.isLast && !parent.isFirst
                                anchors.left: parent.left; anchors.top: parent.top; anchors.bottom: parent.bottom
                                width: Math.min(8, parent.width * 0.5)
                                color: parent.modelData
                            }
                        }
                    }
                }

                Rectangle {
                    anchors.fill: parent; radius: 6
                    color: "transparent"; border.width: 1; border.color: Theme.borderSubtle
                }
            }

            // Footer
            Item {
                width: parent.width; height: 14
                Text {
                    anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                    text: ticket.hasPlayablePath ? "点击票根回看影片" : "纪念票根 · LumaCinema"
                    color: ticket.hasPlayablePath ? Theme.accent : Theme.ink3
                    font.pixelSize: 10
                }
                Text {
                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                    text: "右上角可复制或导出高清 PNG"
                    color: Theme.ink4; font.pixelSize: 9
                }
            }
        }
    }
}
