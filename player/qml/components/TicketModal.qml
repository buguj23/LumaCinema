import QtQuick

Item {
    id: modal
    anchors.fill: parent
    z: 88
    opacity: open ? 1.0 : 0.0
    visible: opacity > 0.01
    enabled: open
    Accessible.role: Accessible.Dialog
    Accessible.name: "生成观影纪念票根"
    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: modal.open ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }

    property bool open: false
    property string mediaPath: ""
    property string mediaTitle: ""
    property string mediaSpecs: ""
    property int mediaSourceId: 0
    property double mediaTimestamp: -1.0
    property int rating: 5

    function openFor(path, title, specs, sourceId, timestampSec, initialNote) {
        mediaPath = path || ""
        mediaTitle = title || ""
        mediaSpecs = specs || ""
        mediaSourceId = sourceId || 0
        mediaTimestamp = (timestampSec !== undefined && timestampSec !== null) ? Number(timestampSec) : -1.0
        titleInput.text = mediaTitle
        noteInput.text = (initialNote !== undefined && initialNote !== null) ? String(initialNote) : ""
        rating = 5
        open = true
        noteInput.forceActiveFocus()
    }

    Connections {
        target: hub
        function onTicketCreated(ok) {
            if (modal.open && ok) {
                modal.open = false
            }
        }
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.darkMode ? "#aa050608" : "#66101218"
        MouseArea { anchors.fill: parent; enabled: modal.open; onClicked: if (!hub.generatingTicket) modal.open = false }
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(440, parent.width - 48)
        height: col.implicitHeight + 48
        radius: 16
        color: Theme.bgRaised
        border.width: 1; border.color: Theme.borderStrong
        scale: modal.open ? 1.0 : 0.96
        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: modal.open ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }

        // Absorb clicks on modal card so clicking beside stars or text inputs NEVER closes and wipes user notes!
        MouseArea { anchors.fill: parent }

        Column {
            id: col
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.margins: 24
            spacing: 14

            Row {
                width: parent.width
                Text { text: "生成观影纪念票根"; color: Theme.ink1; font.pixelSize: 16; font.weight: Font.DemiBold; width: parent.width - 30 }
                IconButton { iconName: "close"; compact: true; enabled: !hub.generatingTicket; onClicked: modal.open = false }
            }

            Column {
                width: parent.width; spacing: 4
                Text { text: "影片标题"; color: Theme.ink2; font.pixelSize: 12 }
                Rectangle {
                    width: parent.width; height: 34; radius: 8; color: Theme.fieldBg
                    border.width: 1; border.color: titleInput.activeFocus ? Theme.accent : Theme.borderSubtle
                    TextInput { id: titleInput; anchors.fill: parent; anchors.margins: 8; color: Theme.ink1; font.pixelSize: 13; clip: true; activeFocusOnTab: true }
                }
            }

            Row {
                spacing: 8
                Text { text: "评分"; color: Theme.ink2; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                Row {
                    spacing: 4
                    Repeater {
                        model: 5
                        Text {
                            required property int index
                            text: "★"
                            font.pixelSize: 20
                            color: (index + 1) <= modal.rating ? Theme.badgeHdr : Theme.ink4
                            MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: modal.rating = index + 1 }
                        }
                    }
                }
            }

            Column {
                width: parent.width; spacing: 4
                Text { text: "观影短评"; color: Theme.ink2; font.pixelSize: 12 }
                Rectangle {
                    width: parent.width; height: 76; radius: 8; color: Theme.fieldBg
                    border.width: 1; border.color: noteInput.activeFocus ? Theme.accent : Theme.borderSubtle
                    Flickable {
                        id: noteFlick
                        anchors.fill: parent; anchors.margins: 8
                        contentWidth: width
                        contentHeight: Math.max(height, noteInput.contentHeight)
                        clip: true
                        boundsBehavior: Flickable.StopAtBounds
                        TextEdit {
                            id: noteInput
                            width: noteFlick.width
                            height: Math.max(noteFlick.height, contentHeight)
                            color: Theme.ink1; font.pixelSize: 13; wrapMode: TextEdit.Wrap
                            activeFocusOnTab: true
                            onCursorRectangleChanged: {
                                if (noteFlick.contentY >= cursorRectangle.y) noteFlick.contentY = cursorRectangle.y
                                else if (noteFlick.contentY + noteFlick.height <= cursorRectangle.y + cursorRectangle.height) {
                                    noteFlick.contentY = cursorRectangle.y + cursorRectangle.height - noteFlick.height
                                }
                            }
                        }
                    }
                }
            }

            Text {
                text: modal.mediaPath.length > 0 ? "将截取高清影片剧照，并按全片时长提取 96 切片高清 Movie Barcode 色彩 DNA 与真实放映硬件指纹。" : "纯手动纪念票根（未绑定视频文件）。"
                color: Theme.ink3; font.pixelSize: 11; wrapMode: Text.Wrap; width: parent.width
            }

            Row {
                anchors.right: parent.right; spacing: 8
                IconButton { label: "取消"; compact: true; enabled: !hub.generatingTicket; onClicked: modal.open = false }
                IconButton {
                    iconName: hub.generatingTicket ? "refresh" : "ticket"
                    label: hub.generatingTicket ? "正在提取剧照与色带…" : "保存票根"
                    compact: true
                    accentFilled: true
                    enabled: !hub.generatingTicket
                    onClicked: {
                        var t = titleInput.text.trim() || "未命名影片"
                        var n = noteInput.text.trim() || "LumaCinema 观影留念"
                        hub.generateTicket(modal.mediaPath, t, modal.rating, n, modal.mediaSpecs, modal.mediaSourceId, modal.mediaTimestamp)
                    }
                }
            }
        }
    }
}
