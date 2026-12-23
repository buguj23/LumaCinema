import QtQuick

// Reusable Desktop Right-Click Context Menu (Posters, History, Folders, IPTV)
Item {
    id: menuRoot
    anchors.fill: parent
    z: 94
    visible: open

    property bool open: false
    property real menuX: 0
    property real menuY: 0
    property var actions: [] // [{ icon, label, danger, separator, callback }]

    function popup(gx, gy, actionList) {
        actions = actionList || []
        var estH = Math.max(48, actions.length * 32 + 16)
        menuX = Math.max(8, Math.min(gx, width - 216))
        menuY = Math.max(8, Math.min(gy, height - estH - 8))
        open = true
    }

    function dismiss() {
        open = false
    }

    MouseArea {
        anchors.fill: parent
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        onPressed: menuRoot.dismiss()
    }

    Rectangle {
        x: menuRoot.menuX
        y: menuRoot.menuY
        width: 208
        height: menuCol.implicitHeight + 12
        radius: 12
        color: Theme.bgRaised
        border.width: 1
        border.color: Theme.borderStrong

        MouseArea { anchors.fill: parent }

        Column {
            id: menuCol
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.margins: 6
            spacing: 2

            Repeater {
                model: menuRoot.actions
                Item {
                    required property var modelData
                    width: menuCol.width
                    height: modelData.separator ? 9 : 30

                    Rectangle {
                        visible: !!modelData.separator
                        anchors.verticalCenter: parent.verticalCenter
                        width: parent.width - 12
                        anchors.horizontalCenter: parent.horizontalCenter
                        height: 1
                        color: Theme.borderSubtle
                    }

                    Rectangle {
                        visible: !modelData.separator
                        anchors.fill: parent
                        radius: 7
                        color: actMa.containsMouse ? (modelData.danger ? "#26ef4444" : Theme.bgControl) : "transparent"

                        Row {
                            anchors.left: parent.left; anchors.leftMargin: 10
                            anchors.right: parent.right; anchors.rightMargin: 10
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 9

                            VectorIcon {
                                visible: !!(modelData.icon && modelData.icon.length > 0)
                                name: modelData.icon || ""
                                size: 14
                                color: modelData.danger ? "#ef4444" : Theme.ink2
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            Text {
                                text: modelData.label || ""
                                color: modelData.danger ? "#ef4444" : Theme.ink1
                                font.family: Theme.fontSans; font.pixelSize: 12; font.weight: Font.Medium
                                elide: Text.ElideRight
                                width: parent.width - 24
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }

                        MouseArea {
                            id: actMa
                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                var fn = modelData.callback
                                menuRoot.dismiss()
                                if (fn) fn()
                            }
                        }
                    }
                }
            }
        }
    }
}
