import QtQuick
import QtQuick.Layouts
import "../components"

// Virtualized Cinema Boarding-Pass Ticket Wallet with Annual Summary & HD PNG Export
Item {
    id: walletView
    signal openNewTicketModal()
    signal confirmDeleteTicket(int id, string title)
    signal playMedia(string path, double resumeSec, bool directHdr, string title, int sourceId)

    property string ticketTheme: (hub.settings && hub.settings.ticketTheme) ? String(hub.settings.ticketTheme) : "classic"
    readonly property bool showcaseOpen: showcaseModal.open
    function closeShowcase() { showcaseModal.dismiss() }

    Connections {
        target: hub
        function onSettingsChanged() {
            if (hub.settings && hub.settings.ticketTheme) {
                walletView.ticketTheme = String(hub.settings.ticketTheme)
            }
        }
    }

    readonly property real avgRating: {
        if (!hub.tickets || hub.tickets.length === 0) return 0.0
        var sum = 0
        for (var i = 0; i < hub.tickets.length; ++i) sum += (hub.tickets[i].rating || 5)
        return sum / hub.tickets.length
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.topMargin: 64
        anchors.leftMargin: 24
        anchors.rightMargin: 16
        anchors.bottomMargin: 16
        spacing: 16

        Item {
            Layout.fillWidth: true; Layout.preferredHeight: 38
            Column {
                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                width: Math.max(120, parent.width - walletRightRow.implicitWidth - 20)
                Text {
                    width: parent.width; elide: Text.ElideRight
                    text: "我的观影票夹 (" + hub.tickets.length + ")"
                    color: Theme.ink1; font.pixelSize: 16; font.weight: Font.DemiBold
                }
                Text {
                    width: parent.width; elide: Text.ElideRight
                    visible: hub.tickets.length > 0
                    text: "已珍藏 " + hub.tickets.length + " 张电影登机牌票根 · 平均评分 " + walletView.avgRating.toFixed(1) + " ★ · 支持一键导出 2× 高清 PNG"
                    color: Theme.ink3; font.pixelSize: 11
                }
            }
            Row {
                id: walletRightRow
                anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter
                spacing: 10

                // 3-Theme Cinema Ticket Gliding Selector (暗金影院 / 极简白卡 / 胶片宽幕)
                SegmentedControl {
                    width: 246; height: 30; onDarkSurface: false
                    anchors.verticalCenter: parent.verticalCenter
                    currentValue: walletView.ticketTheme
                    options: [
                        { value: "classic", label: "暗金影院" },
                        { value: "swiss",   label: "极简白卡" },
                        { value: "film",    label: "胶片宽幕" }
                    ]
                    onSelected: function(v) {
                        walletView.ticketTheme = v
                        hub.setSetting("ticketTheme", v)
                    }
                }

                IconButton {
                    iconName: "plus"; label: "新建纪念票根"; compact: true; accentFilled: true
                    onClicked: walletView.openNewTicketModal()
                }
            }
        }

        Rectangle {
            visible: hub.tickets.length === 0
            Layout.fillWidth: true; Layout.preferredHeight: 150; radius: Theme.radiusCard
            color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
            Text {
                anchors.centerIn: parent
                text: "暂无观影票根 · 影片播至片尾时会自动轻柔弹出生成提示，也可随时点击右上角新建"
                color: Theme.ink3; font.pixelSize: 13; wrapMode: Text.Wrap
                width: parent.width - 40; horizontalAlignment: Text.AlignHCenter
            }
        }

        Item {
            visible: hub.tickets.length === 0
            Layout.fillHeight: true
        }

        GridView {
            visible: hub.tickets.length > 0
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            cellWidth: 372
            cellHeight: 308
            model: hub.tickets

            delegate: Item {
                required property int index
                required property var modelData
                width: 372; height: 308
                TicketCard {
                    ticketData: modelData
                    themeStyle: walletView.ticketTheme
                    serialIndex: Math.max(1, hub.tickets.length - index)
                    onDeleteRequested: function(id) { walletView.confirmDeleteTicket(id, modelData.title) }
                    onInspectRequested: function(data, serial) { showcaseModal.present(data, serial) }
                }
            }
        }
    }

    TicketShowcaseModal {
        id: showcaseModal
        themeStyle: walletView.ticketTheme
        onPlayRequested: function(path, title, sourceId) {
            walletView.playMedia(path, 0, false, title, sourceId || 0)
        }
    }
}
