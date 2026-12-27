pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema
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
        target: Player
        function onMediaStateChanged() {
            if (Player.currentPath !== skipRoot.lastMediaPath) {
                skipRoot.lastMediaPath = Player.currentPath
                skipRoot.showingUndo = false
                skipRoot.undoPos = -1
                undoTimer.stop()
            }
        }
    }

    // Detect if current chapter matches OP/Intro or ED/Outro/Credits, OR if near end with a queued next episode
    readonly property var skipAction: {
        if (!Player.hasMedia || Player.isLiveStream || Player.isAudioOnly || Player.duration < 30) return null
        if (Player.chapters && Player.chapters.length > 1 && Player.chapterIndex >= 0 && Player.chapterIndex < Player.chapters.length) {
            var title = (Player.chapterTitle || "").trim().toLowerCase()
            var isIntro = /(^|[\s\-_:\[\(])(op|op\d+|opening|intro|recap)($|[\s\-_:\]\)])/.test(title)
                       || /(片头曲?|片頭曲?|前情提要|前情回顾|前情回顧|オープニング)/.test(title)
            var isOutro = /(^|[\s\-_:\[\(])(ed|ed\d+|ending|outro|credits|preview)($|[\s\-_:\]\)])/.test(title)
                       || /(片尾曲?|片尾|下集预告|下集預告|エンディング)/.test(title)
            if (isIntro && Player.chapterIndex + 1 < Player.chapters.length) {
                var nextStart = Player.chapters[Player.chapterIndex + 1].time || 0
                if (nextStart > Player.position + 2) {
                    return { label: "跳过片头", targetSec: nextStart, nextEp: false }
                }
            }
            if (isOutro && Player.queueIndex >= 0 && Player.queueIndex + 1 < Player.queueCount) {
                return { label: "跳过片尾 · 下一集", targetSec: -1, nextEp: true }
            }
        }
        if (Player.queueIndex >= 0 && Player.queueIndex + 1 < Player.queueCount &&
            Player.duration > 60 && (Player.duration - Player.position) <= 20 && (Player.duration - Player.position) > 1) {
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
                    Player.seekAbsolute(skipRoot.undoPos)
                    skipRoot.showingUndo = false
                    skipRoot.undoPos = -1
                    return
                }
                var act = skipRoot.skipAction
                if (!act) return
                if (act.nextEp) {
                    Player.playNextInQueue()
                } else if (act.targetSec > 0) {
                    skipRoot.undoPos = Player.position
                    Player.seekAbsolute(act.targetSec)
                    skipRoot.showingUndo = true
                    undoTimer.restart()
                }
            }
        }
    }
}
