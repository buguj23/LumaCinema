import QtQuick
import "../components"

// Virtualized Ticket Wallet GridView (clicking any ticket replays its linked movie!)
Item {
    id: walletView
    signal openNewTicketModal()
    signal confirmDeleteTicket(int id, string title)
    signal playMedia(string path, double resumeSec, bool directHdr, string title, int sourceId)

    Column {
        anchors.fill: parent
        anchors.topMargin: 64
        anchors.leftMargin: 24
        anchors.rightMargin: 16
        anchors.bottomMargin: 16
        spacing: 16

        Item {
            width: parent.width - 8; height: 34
            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "我的观影票夹 (" + hub.tickets.length + ")"; color: Theme.ink1; font.pixelSize: 16; font.weight: Font.DemiBold }
            IconButton {
                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                iconName: "plus"; label: "新建纪念票根"; compact: true; accentFilled: true
                onClicked: walletView.openNewTicketModal()
            }
        }

        Rectangle {
            visible: hub.tickets.length === 0
            width: parent.width - 8; height: 140; radius: Theme.radiusCard
            color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
            Text { anchors.centerIn: parent; text: "暂无观影票根 · 观影时点票根图标可生成含全片 12 点 Movie Barcode 的纪念票根"; color: Theme.ink3; font.pixelSize: 13; wrapMode: Text.Wrap; width: parent.width - 40; horizontalAlignment: Text.AlignHCenter }
        }

        GridView {
            visible: hub.tickets.length > 0
            width: parent.width
            height: Math.max(200, parent.height - 50)
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            cellWidth: 336
            cellHeight: 200
            model: hub.tickets

            delegate: Item {
                required property var modelData
                width: 336; height: 200
                TicketCard {
                    ticketData: modelData
                    onDeleteRequested: function(id) { walletView.confirmDeleteTicket(id, modelData.title) }
                    onPlayRequested: function(path, title, sourceId) { walletView.playMedia(path, 0, false, title, sourceId || 0) }
                }
            }
        }
    }
}
