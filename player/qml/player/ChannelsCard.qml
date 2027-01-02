pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// In-Player Live TV Channel Switcher Bento Drawer with inline search & group filter
BentoDrawerFrame {
    id: drawer
    height: Math.min(520, Math.min(maxDrawerHeight, Math.max(220, Hub.playerIptvModel.count * 42 + 140)))

    property string searchQuery: ""
    property string selectedGroup: "全部"

    function formatEpgTime(isoStr) {
        var s = String(isoStr || "")
        if (s.length === 0) return ""
        var d = new Date(s)
        if (isNaN(d.getTime())) return ""
        var hh = d.getHours()
        var mm = d.getMinutes()
        return (hh < 10 ? "0" : "") + hh + ":" + (mm < 10 ? "0" : "") + mm
    }

    function triggerServerRefresh() {
        Hub.refreshPlayerIptv(selectedGroup === "全部" ? "" : selectedGroup, searchQuery)
    }

    onOpenChanged: {
        if (open) {
            searchDebounce.stop()
            triggerServerRefresh()
        }
    }

    Timer {
        id: searchDebounce
        interval: 180
        onTriggered: {
            if (drawer.open) drawer.triggerServerRefresh()
        }
    }

    signal channelPicked(string url, string name, string userAgent, string referrer)

    Column {
        anchors.fill: parent
        anchors.margins: 16
        spacing: 8

        Row {
            width: parent.width
            Text {
                text: "电视直播频道 (" + Hub.playerIptvModel.count + "/" + Hub.playerIptvTotal + ")"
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
                    onTextChanged: {
                        drawer.searchQuery = text
                        searchDebounce.restart()
                    }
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
                    BentoMotion {
                        id: rectangleObj94
                        required property string modelData
                        readonly property bool sel: drawer.selectedGroup === modelData
                        height: 24; width: gLbl.implicitWidth + 16
                        hovered: grpMa.containsMouse
                        pressed: grpMa.pressed
                        hoverScale: 1.02
                        pressScale: Theme.bentoPressScale
                        Rectangle {
                            anchors.fill: parent
                            radius: 8
                            color: rectangleObj94.sel ? "#403b82f6" : (grpMa.containsMouse ? "#26ffffff" : "#18ffffff")
                            border.width: 1; border.color: rectangleObj94.sel ? "#60a5fa" : "#22ffffff"
                            Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
                            Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
                            Text { id: gLbl; anchors.centerIn: parent; text: rectangleObj94.modelData; color: rectangleObj94.sel ? "#ffffff" : "#cfd5e0"; font.pixelSize: 11 }
                            MouseArea {
                                id: grpMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    drawer.selectedGroup = rectangleObj94.modelData
                                    searchDebounce.stop()
                                    drawer.triggerServerRefresh()
                                }
                            }
                        }
                    }
                }
            }
        }

        Text {
            visible: Hub.playerIptvModel.count === 0 && !Hub.playerIptvLoading
            width: parent.width
            topPadding: 20
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            text: Hub.iptvTotal === 0
                  ? "尚未导入直播频道，请先在「电视直播」页导入 M3U 订阅"
                  : "当前筛选条件下没有匹配的频道"
            color: "#9aa2b1"; font.pixelSize: 12
        }

        ListView {
            id: drawerChanList
            visible: Hub.playerIptvModel.count > 0
            width: parent.width
            height: Math.max(80, parent.height - (Hub.iptvGroups.length > 1 ? 104 : 72))
            spacing: 4
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: Hub.playerIptvModel

            onContentYChanged: {
                if (Hub.playerIptvHasMore && !Hub.playerIptvLoading
                        && contentHeight > 0
                        && (contentY + height) >= (contentHeight - 280)) {
                    Hub.loadMorePlayerIptv()
                }
            }

            delegate: BentoMotion {
                id: rectangleObj137
                required property int index
                required property var itemData
                readonly property bool isCurrent: itemData.url === Player.currentPath
                readonly property string nowTitle: String(itemData.nowTitle || "")
                readonly property string nextTitle: String(itemData.nextTitle || "")
                readonly property string nextStartText: drawer.formatEpgTime(itemData.nextStart)
                readonly property bool hasNow: nowTitle.length > 0
                readonly property bool hasNext: nextTitle.length > 0
                readonly property bool hasEpg: hasNow || hasNext
                width: ListView.view.width
                height: hasEpg ? (hasNow && hasNext ? 66 : 52) : 38
                staggerIndex: Math.min(index, 8)
                enterOffsetY: 6
                enterDuration: Theme.durFeedbackSlow
                hovered: chMa.containsMouse
                pressed: chMa.pressed
                hoverScale: 1.0
                pressScale: 0.985

                Rectangle {
                    anchors.fill: parent
                    radius: 8
                    color: rectangleObj137.isCurrent ? "#25344d" : (chMa.containsMouse ? "#212632" : "#161922")
                    border.width: 1
                    border.color: rectangleObj137.isCurrent ? "#60a5fa" : (chMa.containsMouse ? "#32394a" : "#1f2430")
                    Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }
                    Behavior on border.color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }

                    Column {
                        id: chCol
                        anchors.left: parent.left; anchors.leftMargin: 10
                        anchors.right: parent.right; anchors.rightMargin: 10
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 3

                        Row {
                            width: chCol.width
                            spacing: 8
                            VectorIcon { name: rectangleObj137.isCurrent ? "play" : "tv"; size: 13; color: rectangleObj137.isCurrent ? "#93c5fd" : "#b4bac6"; anchors.verticalCenter: parent.verticalCenter }
                            Text {
                                text: rectangleObj137.itemData.name
                                color: "#ffffff"; font.family: Theme.fontSans; font.pixelSize: 12; font.weight: rectangleObj137.isCurrent ? Font.DemiBold : Font.Normal
                                elide: Text.ElideRight; maximumLineCount: 1
                                width: Math.max(60, chCol.width - 82); anchors.verticalCenter: parent.verticalCenter
                            }
                            Text {
                                text: rectangleObj137.itemData.groupName || ""
                                color: "#9aa2b1"; font.pixelSize: 10; horizontalAlignment: Text.AlignRight; elide: Text.ElideRight; maximumLineCount: 1
                                width: 56; anchors.verticalCenter: parent.verticalCenter
                            }
                        }

                        Row {
                            visible: rectangleObj137.hasNow
                            width: chCol.width
                            spacing: 5
                            Item { width: 16; height: 1 }
                            Rectangle {
                                id: cardNowPill
                                height: 15; width: cardNowPillTxt.implicitWidth + 8; radius: 4
                                color: "#22354f"
                                anchors.verticalCenter: parent.verticalCenter
                                Text {
                                    id: cardNowPillTxt
                                    anchors.centerIn: parent
                                    text: "正在"
                                    color: "#93c5fd"
                                    font.family: Theme.fontSans; font.pixelSize: 9; font.weight: Font.DemiBold
                                }
                            }
                            Text {
                                text: rectangleObj137.nowTitle
                                color: "#dbe4f0"; font.family: Theme.fontSans; font.pixelSize: 10
                                elide: Text.ElideRight; maximumLineCount: 1
                                width: Math.max(40, chCol.width - 21 - cardNowPill.width - 5)
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }

                        Row {
                            visible: rectangleObj137.hasNext
                            width: chCol.width
                            spacing: 5
                            Item { width: 16; height: 1 }
                            Text {
                                text: "稍后 " + (rectangleObj137.nextStartText.length > 0 ? (rectangleObj137.nextStartText + " ") : "") + rectangleObj137.nextTitle
                                color: "#9aa2b1"; font.family: Theme.fontSans; font.pixelSize: 10
                                elide: Text.ElideRight; maximumLineCount: 1
                                width: Math.max(40, chCol.width - 21)
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }
                    }

                    MouseArea {
                        id: chMa
                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: drawer.channelPicked(rectangleObj137.itemData.url, rectangleObj137.itemData.name, rectangleObj137.itemData.userAgent || "", rectangleObj137.itemData.referrer || "")
                    }
                }
            }
        }
    }
}
