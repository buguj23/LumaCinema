import QtQuick
import "../components"

Item {
    id: walletView
    signal openNewTicketModal()
    signal confirmDeleteTicket(int id, string title)

    Flickable {
        anchors.fill: parent
        contentWidth: width
        contentHeight: col.implicitHeight + 60
        clip: true

        Column {
            id: col
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.topMargin: 64; anchors.leftMargin: 24; anchors.rightMargin: 24
            spacing: 20

            Item {
                width: parent.width; height: 34
                Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "我的观影票夹 (" + hub.tickets.length + ")"; color: Theme.ink1; font.pixelSize: 16; font.weight: Font.DemiBold }
                IconButton {
                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                    iconName: "plus"; label: "新建纪念票根"; compact: true; accentFilled: true
                    onClicked: walletView.openNewTicketModal()
                }
            }

            Flow {
                width: parent.width; spacing: 16
                Repeater {
                    model: hub.tickets
                    TicketCard {
                        required property var modelData
                        ticketData: modelData
                        onDeleteRequested: function(id) { walletView.confirmDeleteTicket(id, modelData.title) }
                    }
                }
            }

            Rectangle {
                visible: hub.tickets.length === 0
                width: parent.width; height: 140; radius: Theme.radiusCard
                color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                Text { anchors.centerIn: parent; text: "票夹为空 · 播完影片或点击右上角新建你的第一张带真实色彩条形码的纪念票根"; color: Theme.ink3; font.pixelSize: 13 }
            }
        }
    }
}
