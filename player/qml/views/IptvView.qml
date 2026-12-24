import QtQuick
import QtQuick.Layouts
import QtQuick.Dialogs
import "../components"

// Virtualized IPTV Channel Manager with HTTP/File/Multi-line M3U Import, Group Tabs & Live Channel Search!
Item {
    id: iptvView
    property string selectedGroup: "全部"
    property string searchQuery: ""
    signal playChannel(string url, string name, string userAgent, string referrer)
    signal confirmClearIptv()

    Connections {
        target: hub
        function onIptvImported(ok) {
            if (ok) m3uInput.text = ""
        }
    }

    function applyExternalSearch(q) {
        searchQuery = q
        chanSearchIn.text = q
        hub.refreshIptv(selectedGroup === "全部" ? "" : selectedGroup, q)
    }

    FileDialog {
        id: m3uFileDialog
        title: "选择本地 M3U / M3U8 直播源"
        nameFilters: ["M3U Playlists (*.m3u *.m3u8 *.txt)", "All Files (*)"]
        onAccepted: hub.importIptv(selectedFile.toString())
    }

    Timer {
        id: chanSearchDebounce
        interval: 180
        onTriggered: hub.refreshIptv(iptvView.selectedGroup === "全部" ? "" : iptvView.selectedGroup, iptvView.searchQuery)
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.topMargin: 64
        anchors.leftMargin: 24
        anchors.rightMargin: 24
        anchors.bottomMargin: 16
        spacing: 14

        // Import M3U Card
        Rectangle {
            Layout.fillWidth: true; Layout.preferredHeight: impCol.implicitHeight + 28; radius: Theme.radiusCard
            color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle

            Column {
                id: impCol
                anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                anchors.margins: 14; spacing: 8

                Text { text: "导入 M3U / M3U8 直播源（支持 HTTP/HTTPS 订阅链接、本地文件或多行 #EXTM3U）"; color: Theme.ink1; font.pixelSize: 13; font.weight: Font.DemiBold; wrapMode: Text.Wrap; width: parent.width }

                Rectangle {
                    width: parent.width; height: 54; radius: 8; color: Theme.fieldBg; border.width: 1; border.color: Theme.borderSubtle
                    TextEdit {
                        id: m3uInput
                        anchors.fill: parent; anchors.margins: 8
                        color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 11
                        wrapMode: TextEdit.WrapAnywhere; clip: true
                        Text {
                            visible: m3uInput.text.length === 0
                            text: "https://example.com/playlist.m3u  或直接粘贴多行 #EXTM3U 文本"
                            color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                        }
                    }
                }

                Flow {
                    width: parent.width; spacing: 8
                    IconButton {
                        iconName: "plus"; label: "导入订阅 / 文本"; compact: true; accentFilled: true
                        enabled: m3uInput.text.trim().length > 0
                        onClicked: {
                            if (m3uInput.text.trim().length > 0) {
                                hub.importIptv(m3uInput.text)
                            }
                        }
                    }
                    IconButton { iconName: "folder"; label: "选择本地 M3U 文件"; compact: true; onClicked: m3uFileDialog.open() }
                    IconButton {
                        visible: hub.iptvTotal > 0
                        iconName: "trash"; label: "清空频道"; compact: true
                        onClicked: iptvView.confirmClearIptv()
                    }
                }
            }
        }

        // Group Filter + Inline Channel Search
        Item {
            Layout.fillWidth: true; Layout.preferredHeight: 34
            Text {
                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                text: "直播频道 (" + hub.iptvChannels.length + " / 共 " + hub.iptvTotal + ")"
                color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold
            }
            Rectangle {
                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                width: Math.min(260, parent.width * 0.45); height: 30; radius: Theme.radiusPill
                color: Theme.bgRaised; border.width: 1; border.color: chanSearchIn.activeFocus ? Theme.accent : Theme.borderSubtle
                Row {
                    anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 10; spacing: 6
                    VectorIcon { name: "search"; size: 12; color: Theme.ink3; anchors.verticalCenter: parent.verticalCenter }
                    TextInput {
                        id: chanSearchIn
                        width: parent.width - 22; anchors.verticalCenter: parent.verticalCenter
                        color: Theme.ink1; font.pixelSize: 12; clip: true
                        onTextChanged: {
                            iptvView.searchQuery = text
                            chanSearchDebounce.restart()
                        }
                        Text { visible: chanSearchIn.text.length === 0; text: "搜索直播频道名…"; color: Theme.ink3; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                    }
                }
            }
        }

        // Single-row horizontally scrollable group filter bar (30+ groups NEVER crush the channel list!)
        ListView {
            visible: hub.iptvGroups.length > 1
            Layout.fillWidth: true
            Layout.preferredHeight: 30
            orientation: ListView.Horizontal
            spacing: 6
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: hub.iptvGroups
            delegate: IconButton {
                required property string modelData
                label: modelData; compact: true; buttonHeight: 28
                active: iptvView.selectedGroup === modelData
                onClicked: {
                    iptvView.selectedGroup = modelData
                    hub.refreshIptv(modelData === "全部" ? "" : modelData, iptvView.searchQuery)
                }
            }
        }

        Rectangle {
            visible: hub.iptvChannels.length === 0
            Layout.fillWidth: true; Layout.preferredHeight: 110; radius: Theme.radiusCard
            color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
            Text { anchors.centerIn: parent; text: "暂无匹配直播频道 · 支持 HTTP/HTTPS M3U 订阅链接与本地文件导入"; color: Theme.ink3; font.pixelSize: 13 }
        }

        // Virtualized Channel ListView — ColumnLayout fillHeight guarantees ZERO overflow even with 15+ groups!
        ListView {
            visible: hub.iptvChannels.length > 0
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 8
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: hub.iptvChannels

            delegate: Rectangle {
                required property var modelData
                width: ListView.view.width; height: 50; radius: 10
                color: Theme.bgRaised
                border.width: 1; border.color: chMa.containsMouse ? Theme.accent : Theme.borderSubtle

                MouseArea {
                    id: chMa
                    z: 0
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: iptvView.playChannel(modelData.url, modelData.name, modelData.userAgent || "", modelData.referrer || "")
                }

                Row {
                    anchors.left: parent.left; anchors.leftMargin: 14; anchors.verticalCenter: parent.verticalCenter
                    width: parent.width - 132
                    spacing: 10
                    Item {
                        width: 24; height: 24
                        anchors.verticalCenter: parent.verticalCenter
                        readonly property string safeLogo: {
                            var u = String(modelData.logoUrl || "")
                            return (u.indexOf("http://") === 0 || u.indexOf("https://") === 0) ? u : ""
                        }
                        Image {
                            id: logoImg
                            visible: parent.safeLogo.length > 0 && status === Image.Ready
                            anchors.fill: parent
                            source: parent.safeLogo
                            fillMode: Image.PreserveAspectFit
                            sourceSize: Qt.size(48, 48)
                            asynchronous: true; cache: true; smooth: true
                        }
                        VectorIcon { visible: !logoImg.visible; anchors.centerIn: parent; name: "tv"; size: 15; color: Theme.accent }
                    }
                    Text {
                        text: modelData.name
                        color: Theme.ink1; font.pixelSize: 13; font.weight: Font.Medium
                        elide: Text.ElideRight; width: Math.max(80, parent.width - grpBadge.width - 48)
                        anchors.verticalCenter: parent.verticalCenter
                    }
                    Rectangle {
                        id: grpBadge
                        height: 20; width: Math.min(110, gTxt.implicitWidth + 12); radius: 5; color: Theme.bgSunken
                        anchors.verticalCenter: parent.verticalCenter
                        Text { id: gTxt; anchors.centerIn: parent; width: parent.width - 8; horizontalAlignment: Text.AlignHCenter; elide: Text.ElideRight; text: modelData.groupName || "默认"; color: Theme.ink3; font.pixelSize: 10 }
                    }
                }

                Row {
                    z: 5
                    anchors.right: parent.right; anchors.rightMargin: 12; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                    IconButton { iconName: "heart"; active: !!modelData.isFavorite; compact: true; tooltip: modelData.isFavorite ? "取消收藏频道" : "收藏频道"; onClicked: hub.toggleIptvFavorite(modelData.id) }
                    IconButton { iconName: "play"; label: "播放"; compact: true; accentFilled: true; onClicked: iptvView.playChannel(modelData.url, modelData.name, modelData.userAgent || "", modelData.referrer || "") }
                }
            }
        }
    }
}
