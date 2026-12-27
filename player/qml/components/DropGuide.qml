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
        width: Math.min(460, parent.width - 64)
        height: 196
        radius: 20
        color: "#f016181f"
        border.width: 2
        border.color: Theme.accent

        Column {
            anchors.centerIn: parent
            width: parent.width - 48
            spacing: 12

            Rectangle {
                anchors.horizontalCenter: parent.horizontalCenter
                width: 52; height: 52; radius: 26
                color: "#283b82f6"
                border.width: 1; border.color: "#60a5fa"
                VectorIcon { anchors.centerIn: parent; name: "play"; size: 20; color: "#ffffff" }
            }

            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: "松开鼠标，立即播放或加载字幕"
                color: "#ffffff"
                font.family: Theme.fontSans; font.pixelSize: 17; font.weight: Font.DemiBold
            }

            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                text: "支持本地 4K HDR/DV 视频、蓝光 ISO、无损 FLAC/WAV 音乐，以及外挂字幕 (.srt / .ass / .sup)"
                color: "#b4bac6"
                font.family: Theme.fontSans; font.pixelSize: 12; lineHeight: 1.4
            }
        }
    }
}
