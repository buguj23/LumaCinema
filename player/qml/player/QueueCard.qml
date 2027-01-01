pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Floating Frosted-Glass Playback Queue / Episode Switcher Drawer (Shortcut: P)
GlassIsland {
    id: card
    width: 344
    height: Player.queueTitles.length > 0
            ? Math.min(460, Math.min(parent ? Math.max(200, parent.height - 178) : 460, 88 + Player.queueTitles.length * 40))
            : 102
    radius: 16

    Column {
        anchors.fill: parent
        anchors.margins: 16
        spacing: 10

        Item {
            width: parent.width
            height: 24

            Row {
                anchors.left: parent.left
                anchors.verticalCenter: parent.verticalCenter
                spacing: 8
                VectorIcon { name: "list"; size: 14; color: "#93c5fd"; anchors.verticalCenter: parent.verticalCenter }
                Text {
                    text: "播放队列 (" + Player.queueCount + ")"
                    color: "#ffffff"
                    font.family: Theme.fontSans; font.pixelSize: 14; font.weight: Font.DemiBold
                    anchors.verticalCenter: parent.verticalCenter
                }
            }

            Row {
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                spacing: 4
                IconButton {
                    label: Player.queueLoopMode === "one" ? "单曲"
                           : (Player.queueLoopMode === "all" ? "循环"
                              : (Player.queueLoopMode === "shuffle" ? "随机" : "顺序"))
                    compact: true; buttonHeight: 24; onDarkSurface: true; outlined: true
                    active: Player.queueLoopMode !== "off"
                    tooltip: "切换队列循环/随机模式"
                    onClicked: {
                        var order = ["off", "all", "one", "shuffle"]
                        var next = order[(order.indexOf(Player.queueLoopMode) + 1) % order.length]
                        Player.setQueueLoopMode(next)
                    }
                }
                IconButton {
                    iconName: "prev"; compact: true; buttonHeight: 24; onDarkSurface: true
                    enabled: Player.queueIndex > 0
                    tooltip: "上一项"
                    onClicked: Player.playPrevInQueue()
                }
                IconButton {
                    iconName: "next"; compact: true; buttonHeight: 24; onDarkSurface: true
                    enabled: Player.hasNextInQueue
                    tooltip: "下一项"
                    onClicked: Player.playNextInQueue()
                }
            }
        }

        Rectangle { width: parent.width; height: 1; color: "#20ffffff" }

        Text {
            visible: Player.queueTitles.length === 0
            text: "当前为单文件播放 · 从片库或剧集起播自动生成队列"
            color: "#9aa2b1"
            font.pixelSize: 11
            wrapMode: Text.Wrap
            width: parent.width
        }

        ListView {
            visible: Player.queueTitles.length > 0
            width: Math.max(0, parent.width)
            height: Math.max(40, parent.height - 46)
            spacing: 4
            clip: true
            highlightFollowsCurrentItem: false
            highlightResizeDuration: 0
            highlightMoveDuration: 0
            boundsBehavior: Flickable.StopAtBounds
            model: Player.queueTitles

            delegate: BentoMotion {
                id: qRow
                required property int index
                required property string modelData
                readonly property bool isCurrent: index === Player.queueIndex
                width: Math.max(0, ListView.view.width)
                height: 36
                staggerIndex: Math.min(index, 8)
                enterOffsetY: 6
                enterDuration: Theme.durFeedbackSlow
                hovered: qMa.containsMouse
                pressed: qMa.pressed
                hoverScale: 1.0
                pressScale: 0.985

                Rectangle {
                    anchors.fill: parent
                    radius: 9
                    color: qRow.isCurrent ? "#383b82f6" : (qMa.containsMouse ? "#1affffff" : "transparent")
                    border.width: qRow.isCurrent ? 1 : 0
                    border.color: "#6660a5fa"
                    Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durFast } }

                    MouseArea {
                        id: qMa
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: Player.playQueueIndex(qRow.index)
                    }

                    Row {
                        anchors.left: parent.left; anchors.right: parent.right
                        anchors.leftMargin: 10; anchors.rightMargin: 8
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 6

                        Text {
                            visible: !qRow.isCurrent
                            text: (qRow.index + 1) >= 100 ? String(qRow.index + 1) : ("00" + (qRow.index + 1)).slice(-2)
                            color: "#7c8596"
                            font.family: Theme.fontMono; font.pixelSize: 11
                            width: 22
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        VectorIcon {
                            visible: qRow.isCurrent
                            name: Player.paused ? "pause" : "play"
                            size: 11; color: "#60a5fa"
                            width: 22
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Text {
                            text: qRow.modelData || ("项目 " + (qRow.index + 1))
                            color: qRow.isCurrent ? "#ffffff" : "#d8dee9"
                            font.family: Theme.fontSans; font.pixelSize: 12
                            font.weight: qRow.isCurrent ? Font.DemiBold : Font.Normal
                            elide: Text.ElideRight
                            width: Math.max(40, parent.width - 82)
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Row {
                            spacing: 2
                            anchors.verticalCenter: parent.verticalCenter
                            visible: qMa.containsMouse || qRow.isCurrent
                            IconButton {
                                label: "↑"; compact: true; buttonHeight: 20; onDarkSurface: true
                                enabled: qRow.index > 0
                                tooltip: "上移"
                                onClicked: Player.moveQueueItem(qRow.index, qRow.index - 1)
                            }
                            IconButton {
                                iconName: "close"; compact: true; buttonHeight: 20; onDarkSurface: true
                                tooltip: "从队列移除"
                                onClicked: Player.removeQueueIndex(qRow.index)
                            }
                        }
                    }
                }
            }
        }
    }
}
