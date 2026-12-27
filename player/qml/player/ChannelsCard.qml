pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema
import "../components"

// In-Player Live TV Channel Switcher Glass Drawer with inline search & group filter
GlassIsland {
    id: drawer
    width: 340
    height: Math.min(520, Math.min(parent ? Math.max(240, parent.height - 178) : 480, Math.max(220, filteredChannels.length * 42 + 140)))
    radius: 16

    property string searchQuery: ""
    property string selectedGroup: "全部"

    readonly property var filteredChannels: {
        var q = searchQuery.trim().toLowerCase()
        var g = selectedGroup
        var out = []
        for (var i = 0; i < Hub.iptvChannels.length; ++i) {
            var ch = Hub.iptvChannels[i]
            if (g !== "全部" && g !== "" && (ch.groupName || "") !== g) continue
            if (q.length > 0) {
                var n = (ch.name || "").toLowerCase()
                var gn = (ch.groupName || "").toLowerCase()
                if (n.indexOf(q) < 0 && gn.indexOf(q) < 0) continue
            }
            out.push(ch)
        }
        return out
    }

    signal channelPicked(string url, string name, string userAgent, string referrer)

    Column {
        anchors.fill: parent
        anchors.margins: 16
        spacing: 8

        Row {
            width: parent.width
            Text {
                text: "电视直播频道 (" + drawer.filteredChannels.length + "/" + Hub.iptvChannels.length + ")"
                color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 14; font.weight: Font.DemiBold
                width: parent.width - 48; elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter
            }
            Rectangle {
                height: 20; width: 40; radius: 6; color: "#b91c1c"
                anchors.verticalCenter: parent.verticalCenter
                Text { anchors.centerIn: parent; text: "直播"; color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 10; font.weight: Font.DemiBold }
            }
        }

        // Inline channel search box
        Rectangle {
            width: parent.width; height: 32; radius: 8
            color: "#1effffff"; border.width: 1; border.color: chSearch.activeFocus ? "#60a5fa" : "#2affffff"
            Row {
                anchors.fill: parent; anchors.leftMargin: 8; anchors.rightMargin: 8; spacing: 8
                VectorIcon { name: "search"; size: 12; color: "#9aa2b1"; anchors.verticalCenter: parent.verticalCenter }
                TextInput {
                    id: chSearch
                    width: parent.width - 20; anchors.verticalCenter: parent.verticalCenter
                    color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 12; clip: true
                    activeFocusOnTab: true
                    Accessible.role: Accessible.EditableText
                    Accessible.name: "搜索直播频道"
                    onTextChanged: drawer.searchQuery = text
                    Text {
                        visible: chSearch.text.length === 0
                        text: "搜索频道"
                        color: "#8e96a6"; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter
                    }
                }
            }
        }

        // Group filter chips (when > 1 group)
        Flickable {
            visible: Hub.iptvGroups.length > 1
            width: parent.width; height: 28
            contentWidth: grpRow.implicitWidth; contentHeight: 28
            clip: true; boundsBehavior: Flickable.StopAtBounds
            Row {
                id: grpRow
                spacing: 4
                Repeater {
                    model: Hub.iptvGroups
                    Rectangle {
                        required property string modelData
                        readonly property bool sel: drawer.selectedGroup === modelData
                        height: 24; width: gLbl.implicitWidth + 16; radius: 8
                        color: sel ? "#403b82f6" : "#18ffffff"
                        border.width: 1; border.color: sel ? "#60a5fa" : "#22ffffff"
                        Text { id: gLbl; anchors.centerIn: parent; text: modelData; color: sel ? "#ffffff" : "#cfd5e0"; font.pixelSize: 11 }
                        MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: drawer.selectedGroup = modelData }
                    }
                }
            }
        }

        Text {
            visible: drawer.filteredChannels.length === 0
            width: parent.width
            topPadding: 20
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            text: Hub.iptvChannels.length === 0
                  ? "尚未导入直播频道，请先在「电视直播」页导入 M3U 订阅"
                  : "当前筛选条件下没有匹配的频道"
            color: "#9aa2b1"; font.pixelSize: 12
        }

        ListView {
            visible: drawer.filteredChannels.length > 0
            width: parent.width
            height: Math.max(80, parent.height - (Hub.iptvGroups.length > 1 ? 104 : 72))
            spacing: 4
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: drawer.filteredChannels

            delegate: Rectangle {
                required property var modelData
                readonly property bool isCurrent: modelData.url === Player.currentPath
                width: ListView.view.width
                height: 38
                radius: 8
                color: isCurrent ? "#3c3b82f6" : (chMa.containsMouse ? "#1effffff" : "transparent")
                border.width: isCurrent ? 1 : 0
                border.color: "#7860a5fa"

                Row {
                    anchors.left: parent.left; anchors.leftMargin: 10
                    anchors.right: parent.right; anchors.rightMargin: 10
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 8
                    VectorIcon { name: isCurrent ? "play" : "tv"; size: 13; color: isCurrent ? "#93c5fd" : "#b4bac6"; anchors.verticalCenter: parent.verticalCenter }
                    Text {
                        text: modelData.name
                        color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: isCurrent ? Font.DemiBold : Font.Normal
                        elide: Text.ElideRight; width: parent.width - 82; anchors.verticalCenter: parent.verticalCenter
                    }
                    Text {
                        text: modelData.groupName || ""
                        color: "#9aa2b1"; font.pixelSize: 10; horizontalAlignment: Text.AlignRight; elide: Text.ElideRight
                        width: 56; anchors.verticalCenter: parent.verticalCenter
                    }
                }

                MouseArea {
                    id: chMa
                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    onClicked: drawer.channelPicked(modelData.url, modelData.name, modelData.userAgent || "", modelData.referrer || "")
                }
            }
        }
    }
}
