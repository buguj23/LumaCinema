import QtQuick

// MyPlayerGO Open Network Stream URL Modal (Ctrl+U)
Item {
    id: modal
    anchors.fill: parent
    z: 89
    visible: open

    property bool open: false
    signal playUrl(string url, string title, bool isLive)

    function showModal() {
        urlIn.text = ""
        titleIn.text = ""
        open = true
        urlIn.forceActiveFocus()
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.darkMode ? "#b8050608" : "#78101218"
        MouseArea { anchors.fill: parent; onClicked: modal.open = false }
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(480, parent.width - 48)
        height: col.implicitHeight + 44
        radius: 16
        color: Theme.bgRaised
        border.width: 1; border.color: Theme.borderStrong

        MouseArea { anchors.fill: parent }

        Column {
            id: col
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.margins: 22
            spacing: 14

            Row {
                width: parent.width
                Text { text: "打开网络视频或直播流"; color: Theme.ink1; font.pixelSize: 16; font.weight: Font.DemiBold; width: parent.width - 30; anchors.verticalCenter: parent.verticalCenter }
                IconButton { iconName: "close"; compact: true; onClicked: modal.open = false }
            }

            Column {
                width: parent.width; spacing: 5
                Text { text: "流媒体地址 (HTTP / HTTPS / M3U8 / RTSP / RTMP)"; color: Theme.ink2; font.pixelSize: 12 }
                Rectangle {
                    width: parent.width; height: 36; radius: 9; color: Theme.fieldBg
                    border.width: 1; border.color: urlIn.activeFocus ? Theme.accent : Theme.borderSubtle
                    TextInput {
                        id: urlIn
                        anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 10
                        verticalAlignment: TextInput.AlignVCenter
                        color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 12; clip: true
                        onAccepted: submitBtn.triggerSubmit()
                        Text { visible: urlIn.text.length === 0; text: "https://example.com/movie.mkv 或 live.m3u8"; color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11; anchors.verticalCenter: parent.verticalCenter }
                    }
                }
            }

            Column {
                width: parent.width; spacing: 5
                Text { text: "自定义标题（可选）"; color: Theme.ink2; font.pixelSize: 12 }
                Rectangle {
                    width: parent.width; height: 34; radius: 9; color: Theme.fieldBg
                    border.width: 1; border.color: titleIn.activeFocus ? Theme.accent : Theme.borderSubtle
                    TextInput {
                        id: titleIn
                        anchors.fill: parent; anchors.leftMargin: 10; anchors.rightMargin: 10
                        verticalAlignment: TextInput.AlignVCenter
                        color: Theme.ink1; font.family: Theme.fontSans; font.pixelSize: 12; clip: true
                        onAccepted: submitBtn.triggerSubmit()
                        Text { visible: titleIn.text.length === 0; text: "留空则自动识别片名或频道名"; color: Theme.ink3; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                    }
                }
            }

            Row {
                anchors.right: parent.right; spacing: 8
                IconButton { label: "取消"; compact: true; onClicked: modal.open = false }
                IconButton {
                    id: submitBtn
                    iconName: "play"
                    label: "立即播放"
                    compact: true
                    accentFilled: true
                    function triggerSubmit() {
                        var u = urlIn.text.trim()
                        if (u.length === 0) return
                        var low = u.toLowerCase()
                        var isLive = low.indexOf(".m3u8") >= 0 || low.indexOf("rtsp://") === 0 || low.indexOf("rtmp://") === 0 || low.indexOf("/live/") >= 0
                        modal.open = false
                        modal.playUrl(u, titleIn.text.trim(), isLive)
                    }
                    onClicked: triggerSubmit()
                }
            }
        }
    }
}
