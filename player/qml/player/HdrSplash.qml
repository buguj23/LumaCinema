pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Broadcast-grade HDR Opening Badge (Dolby Vision / HDR10+ / HDR10 / HLG)
Item {
    id: splash
    width: pill.width
    height: pill.height

    property string formatTag: ""
    property bool showing: false
    property bool allowed: true

    function trigger(tag) {
        if (!tag || tag.length === 0) return
        formatTag = tag
        showing = true
        hideTimer.restart()
    }

    opacity: (showing && allowed) ? 1.0 : 0.0
    scale: (showing && allowed) ? 1.0 : 0.94
    visible: opacity > 0.01

    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durSlow; easing.type: Easing.OutCubic } }
    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durSlow; easing.type: Easing.OutCubic } }

    Timer {
        id: hideTimer
        interval: 2800
        repeat: false
        onTriggered: splash.showing = false
    }

    Rectangle {
        id: pill
        height: 44
        width: row.implicitWidth + 32
        radius: 12
        color: "#e6101218"
        border.width: 1
        border.color: splash.formatTag === "Dolby Vision" ? "#90a855f7"
                    : splash.formatTag === "HDR10+"       ? "#90f59e0b"
                    : "#66ffffff"

        Row {
            id: row
            anchors.centerIn: parent
            spacing: 10

            Rectangle {
                width: 8; height: 8; radius: 4
                anchors.verticalCenter: parent.verticalCenter
                color: splash.formatTag === "Dolby Vision" ? Theme.badgeDv
                     : splash.formatTag === "HDR10+"       ? Theme.badgeHdr
                     : splash.formatTag === "HLG"          ? Theme.badgeAtmos
                     : "#60a5fa"
            }

            Column {
                anchors.verticalCenter: parent.verticalCenter
                spacing: 1
                Text {
                    text: splash.formatTag
                    color: "#ffffff"
                    font.family: Theme.fontSans; font.pixelSize: 14; font.weight: Font.Bold
                    font.letterSpacing: 0.6
                }
                Text {
                    text: (Player.mediaInfo.primaries || "bt.2020").toUpperCase() + " · " + (Player.mediaInfo.gamma || "pq").toUpperCase()
                    color: "#9aa2b1"
                    font.family: Theme.fontMono; font.pixelSize: 9
                }
            }
        }
    }
}
