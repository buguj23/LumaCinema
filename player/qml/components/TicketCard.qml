import QtQuick

Item {
    id: ticket
    width: 344
    height: 162

    property var ticketData: ({})
    signal deleteRequested(int id)

    Rectangle {
        anchors.fill: parent
        radius: 14
        color: Theme.bgRaised
        border.width: 1
        border.color: ma.containsMouse ? Theme.accent : Theme.borderStrong
        scale: ma.containsMouse ? 1.015 : 1.0
        Behavior on scale { NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutCubic } }
        Behavior on border.color { ColorAnimation { duration: Theme.durFast } }

        // Movie Barcode strip cleanly inset inside rounded top edge
        Rectangle {
            id: barcodeMask
            anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
            anchors.topMargin: 10; anchors.leftMargin: 16; anchors.rightMargin: 16
            height: 8; radius: 4; clip: true; color: "transparent"

            Row {
                anchors.fill: parent
                Repeater {
                    model: ticket.ticketData.barcode || ["#1e293b", "#334155", "#3b82f6", "#0ea5e9", "#f59e0b", "#ef4444", "#7c3aed", "#10b981", "#1e293b", "#64748b", "#38bdf8", "#a855f7"]
                    Rectangle {
                        required property string modelData
                        width: barcodeMask.width / 12
                        height: 8
                        color: modelData
                    }
                }
            }
        }

        // Ticket side notches matching canvas background
        Rectangle { width: 14; height: 14; radius: 7; color: Theme.bgCanvas; anchors.left: parent.left; anchors.leftMargin: -7; anchors.verticalCenter: parent.verticalCenter }
        Rectangle { width: 14; height: 14; radius: 7; color: Theme.bgCanvas; anchors.right: parent.right; anchors.rightMargin: -7; anchors.verticalCenter: parent.verticalCenter }

        Column {
            anchors.fill: parent
            anchors.topMargin: 26; anchors.leftMargin: 18; anchors.rightMargin: 18; anchors.bottomMargin: 14
            spacing: 8

            Row {
                width: parent.width
                spacing: 8

                Text {
                    text: ticket.ticketData.title || "Cinema Ticket"
                    color: Theme.ink1
                    font.family: Theme.fontSans
                    font.pixelSize: 15
                    font.weight: Font.DemiBold
                    elide: Text.ElideRight
                    width: parent.width - 96
                }

                Text {
                    text: "★".repeat(Math.max(1, Math.min(5, ticket.ticketData.rating || 5)))
                    color: Theme.badgeHdr
                    font.pixelSize: 12
                    anchors.verticalCenter: parent.verticalCenter
                }

                VectorIcon {
                    visible: ma.containsMouse && (ticket.ticketData.id || 0) > 0
                    name: "trash"
                    size: 13
                    color: Theme.ink3
                    anchors.verticalCenter: parent.verticalCenter
                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: ticket.deleteRequested(ticket.ticketData.id)
                    }
                }
            }

            Text {
                width: parent.width
                text: ticket.ticketData.note || "Watched in LumaCinema Linux HDR Theater"
                color: Theme.ink2
                font.family: Theme.fontSans
                font.pixelSize: 12
                wrapMode: Text.Wrap
                maximumLineCount: 2
                elide: Text.ElideRight
            }

            Item { width: 1; height: 2 }

            Row {
                width: parent.width
                spacing: 8
                clip: true

                Text {
                    id: dateTxt
                    text: ticket.ticketData.watchedAt || "2026-12-23"
                    color: Theme.ink3; font.pixelSize: 11; font.family: Theme.fontMono
                }
                Text { text: "·"; color: Theme.ink3 }
                Text {
                    text: ticket.ticketData.specs || "HDR · Wayland · PipeWire"
                    color: Theme.ink3; font.pixelSize: 11; font.family: Theme.fontMono
                    width: parent.width - dateTxt.implicitWidth - 22
                    elide: Text.ElideRight
                }
            }
        }
    }

    MouseArea {
        id: ma
        anchors.fill: parent
        z: -1
        hoverEnabled: true
    }
}
