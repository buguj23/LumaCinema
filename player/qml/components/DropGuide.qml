pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Drag-and-Drop Visual Guide Overlay (zero GPU cost while hidden)
Item {
    id: guide
    anchors.fill: parent
    z: 96
    property bool active: false
    opacity: active ? 1.0 : 0.0
    visible: opacity > 0.01
    Behavior on opacity { NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutCubic } }

    Rectangle {
        anchors.fill: parent
        color: Theme.darkMode ? "#d8090b0f" : "#c812141a"
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(480, parent.width - 64)
        height: 206
        radius: 20
        color: "#f216181e"
        border.width: 1.5
        border.color: Theme.uiAccent

        Column {
            anchors.centerIn: parent
            width: parent.width - 48
            spacing: 12

            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                width: 52; height: 52; radius: 26
                color: Qt.rgba(Theme.uiAccent.r, Theme.uiAccent.g, Theme.uiAccent.b, 0.18)
                border.width: 1; border.color: Theme.uiAccent
                VectorIcon { anchors.centerIn: parent; name: "play"; size: 20; color: Theme.uiAccent }
            }

            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: "松开鼠标，立即播放、导入直播或加载字幕"
                color: "#f4f2ee"
                font.family: Theme.fontSans; font.pixelSize: 16; font.weight: Font.DemiBold
            }

            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                text: "支持本地视频、无损音乐、外挂字幕 (.srt / .ass) 与直播播放列表 (.m3u / .m3u8)"
                color: "#b4bac6"
                font.family: Theme.fontSans; font.pixelSize: 12; lineHeight: 1.4
            }
        }
    }
}
