import QtQuick
import "../components"

// Smart Chapter-Aware Skip Intro / Skip Outro / Next Episode Pill with Undo
Item {
    id: skipRoot
    width: pill.width
    height: pill.height

    property bool allowed: true
    property real undoPos: -1
    property bool showingUndo: false
    property string lastMediaPath: ""

    Connections {
        target: player
        function onMediaStateChanged() {
            if (player.currentPath !== skipRoot.lastMediaPath) {
                skipRoot.lastMediaPath = player.currentPath
                skipRoot.showingUndo = false
                skipRoot.undoPos = -1
                undoTimer.stop()
            }
        }
    }

    // Detect if current chapter matches OP/Intro or ED/Outro/Credits, OR if near end with a queued next episode
    readonly property var skipAction: {
        if (!player.hasMedia || player.isLiveStream || player.isAudioOnly || player.duration < 30) return null
        if (player.chapters && player.chapters.length > 1 && player.chapterIndex >= 0 && player.chapterIndex < player.chapters.length) {
            var title = (player.chapterTitle || "").trim().toLowerCase()
            var isIntro = /(^|[\s\-_:\[\(])(op|op\d+|opening|intro|recap)($|[\s\-_:\]\)])/.test(title)
                       || /(片头曲?|片頭曲?|前情提要|前情回顾|前情回顧|オープニング)/.test(title)
            var isOutro = /(^|[\s\-_:\[\(])(ed|ed\d+|ending|outro|credits|preview)($|[\s\-_:\]\)])/.test(title)
                       || /(片尾曲?|片尾|下集预告|下集預告|エンディング)/.test(title)
            if (isIntro && player.chapterIndex + 1 < player.chapters.length) {
                var nextStart = player.chapters[player.chapterIndex + 1].time || 0
                if (nextStart > player.position + 2) {
                    return { label: "跳过片头", targetSec: nextStart, nextEp: false }
                }
            }
            if (isOutro && player.queueIndex >= 0 && player.queueIndex + 1 < player.queueCount) {
                return { label: "跳过片尾 · 下一集", targetSec: -1, nextEp: true }
            }
        }
        if (player.queueIndex >= 0 && player.queueIndex + 1 < player.queueCount &&
            player.duration > 60 && (player.duration - player.position) <= 20 && (player.duration - player.position) > 1) {
            return { label: "即将播完 · 下一集", targetSec: -1, nextEp: true }
        }
        return null
    }

    visible: allowed && (skipAction !== null || showingUndo)

    Timer {
        id: undoTimer
        interval: 5000
        repeat: false
        onTriggered: { skipRoot.showingUndo = false; skipRoot.undoPos = -1 }
    }

    Rectangle {
        id: pill
        height: 36
        width: row.implicitWidth + 24
        radius: 18
        color: "#ea14161c"
        border.width: 1
        border.color: "#55ffffff"

        Row {
            id: row
            anchors.centerIn: parent
            spacing: 8

            VectorIcon {
                name: skipRoot.showingUndo ? "back" : "next"
                size: 13
                color: "#ffffff"
                anchors.verticalCenter: parent.verticalCenter
            }
            Text {
                text: skipRoot.showingUndo ? "已跳过 · 点此撤销" : (skipRoot.skipAction ? skipRoot.skipAction.label : "")
                color: "#ffffff"
                font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.DemiBold
                anchors.verticalCenter: parent.verticalCenter
            }
        }

        MouseArea {
            anchors.fill: parent
            cursorShape: Qt.PointingHandCursor
            onClicked: {
                if (skipRoot.showingUndo && skipRoot.undoPos >= 0) {
                    player.seekAbsolute(skipRoot.undoPos)
                    skipRoot.showingUndo = false
                    skipRoot.undoPos = -1
                    return
                }
                var act = skipRoot.skipAction
                if (!act) return
                if (act.nextEp) {
                    player.playNextInQueue()
                } else if (act.targetSec > 0) {
                    skipRoot.undoPos = player.position
                    player.seekAbsolute(act.targetSec)
                    skipRoot.showingUndo = true
                    undoTimer.restart()
                }
            }
        }
    }
}
