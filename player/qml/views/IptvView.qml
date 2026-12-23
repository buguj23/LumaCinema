import QtQuick
import QtQuick.Dialogs
import "../components"

Item {
    id: iptvView
    property string selectedGroup: "全部"
    signal playChannel(string url, string name)
    signal confirmClearIptv()

    FileDialog {
        id: m3uFileDialog
        title: "选择本地 M3U / M3U8 直播源"
        nameFilters: ["M3U Playlists (*.m3u *.m3u8 *.txt)", "All Files (*)"]
        onAccepted: hub.importIptv(selectedFile.toString())
    }

    Flickable {
        anchors.fill: parent
        contentWidth: width
        contentHeight: col.implicitHeight + 60
        clip: true

        Column {
            id: col
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.topMargin: 64; anchors.leftMargin: 24; anchors.rightMargin: 24
            spacing: 16

            // Import M3U Card: supports HTTP(S) subscription URLs, local FileDialog, AND multi-line #EXTM3U!
            Rectangle {
                width: parent.width; height: impCol.implicitHeight + 32; radius: Theme.radiusCard
                color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle

                Column {
                    id: impCol
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                    anchors.margins: 16; spacing: 10

                    Text { text: "导入 M3U / M3U8 直播源（支持 HTTP/HTTPS 订阅链接、本地文件或直接粘贴多行 #EXTM3U）"; color: Theme.ink1; font.pixelSize: 14; font.weight: Font.DemiBold; wrapMode: Text.Wrap; width: parent.width }

                    Rectangle {
                        width: parent.width; height: 64; radius: 8; color: Theme.fieldBg; border.width: 1; border.color: Theme.borderSubtle
                        TextEdit {
                            id: m3uInput
                            anchors.fill: parent; anchors.margins: 8
                            color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 12
                            wrapMode: TextEdit.WrapAnywhere; clip: true
                            Text {
                                visible: m3uInput.text.length === 0
                                text: "粘贴 https://.../playlist.m3u 订阅地址，或多行 #EXTM3U 文本..."
                                color: Theme.ink3; font.pixelSize: 12
                            }
                        }
                    }

                    Row {
                        spacing: 8
                        IconButton {
                            iconName: "plus"; label: "导入链接 / 文本"; compact: true; accentFilled: true
                            onClicked: { hub.importIptv(m3uInput.text); m3uInput.text = "" }
                        }
                        IconButton {
                            iconName: "folder"; label: "选择本地 M3U 文件"; compact: true
                            onClicked: m3uFileDialog.open()
                        }
                        IconButton {
                            visible: hub.iptvTotal > 0
                            iconName: "trash"; label: "清空频道"; compact: true
                            onClicked: iptvView.confirmClearIptv()
                        }
                    }
                }
            }

            // Real Group Filter Tabs
            Flow {
                visible: hub.iptvGroups.length > 1
                width: parent.width; spacing: 6
                Repeater {
                    model: hub.iptvGroups
                    IconButton {
                        required property string modelData
                        label: modelData; compact: true
                        active: iptvView.selectedGroup === modelData
                        onClicked: {
                            iptvView.selectedGroup = modelData
                            hub.refreshIptv(modelData, "")
                        }
                    }
                }
            }

            Text { text: "频道列表 (" + hub.iptvChannels.length + " / 共 " + hub.iptvTotal + " 个)"; color: Theme.ink1; font.pixelSize: 16; font.weight: Font.DemiBold }

            Rectangle {
                visible: hub.iptvChannels.length === 0
                width: parent.width; height: 140; radius: Theme.radiusCard
                color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
                Text { anchors.centerIn: parent; text: "暂无直播频道 · 在上方导入订阅链接或本地 M3U 文件即可观看"; color: Theme.ink3; font.pixelSize: 13 }
            }

            Flow {
                width: parent.width; spacing: 12
                Repeater {
                    model: hub.iptvChannels
                    Rectangle {
                        required property var modelData
                        width: 244; height: 64; radius: 12
                        color: Theme.bgRaised; border.width: 1; border.color: chMa.containsMouse ? Theme.accent : Theme.borderSubtle

                        MouseArea {
                            id: chMa
                            anchors.fill: parent; z: 0; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: iptvView.playChannel(modelData.url, modelData.name)
                        }

                        Column {
                            z: 1
                            anchors.left: parent.left; anchors.leftMargin: 14; anchors.verticalCenter: parent.verticalCenter
                            width: parent.width - 56; spacing: 3
                            Text { text: modelData.name; color: Theme.ink1; font.pixelSize: 13; font.weight: Font.DemiBold; elide: Text.ElideRight; width: parent.width }
                            Text { text: modelData.groupName; color: Theme.ink3; font.pixelSize: 11; elide: Text.ElideRight; width: parent.width }
                        }

                        Rectangle {
                            z: 5
                            anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter
                            width: 28; height: 28; radius: 14; color: favChMa.containsMouse ? Theme.bgControl : "transparent"
                            VectorIcon {
                                anchors.centerIn: parent; name: "heart"; size: 14
                                filled: !!modelData.isFavorite
                                color: modelData.isFavorite ? "#ef4444" : Theme.ink3
                            }
                            MouseArea {
                                id: favChMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: function(m) { m.accepted = true; hub.toggleIptvFavorite(modelData.id) }
                            }
                        }
                    }
                }
            }
        }
    }
}
