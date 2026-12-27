pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Reusable Desktop Right-Click Context Menu (Posters, History, Folders, IPTV)
Item {
    id: menuRoot
    anchors.fill: parent
    z: 94
    opacity: open ? 1.0 : 0.0
    visible: opacity > 0.01
    enabled: open
    focus: open
    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: menuRoot.open ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }

    property bool open: false
    property real menuX: 0
    property real menuY: 0
    property var actions: [] // [{ icon, label, danger, separator, callback }]
    property int selectedIndex: -1

    function moveSelection(delta) {
        var n = actions.length
        if (n <= 0) { selectedIndex = -1; return }
        var start = selectedIndex < 0 ? (delta > 0 ? -1 : n) : selectedIndex
        for (let step = 1; step <= n; ++step) {
            let idx = (start + delta * step + n * 4) % n
            if (actions[idx] && !actions[idx].separator) {
                selectedIndex = idx
                return
            }
        }
    }

    function activateSelected() {
        if (selectedIndex < 0 || selectedIndex >= actions.length) return
        var item = actions[selectedIndex]
        if (!item || item.separator) return
        var fn = item.callback
        dismiss()
        if (fn) fn()
    }

    function popup(gx, gy, actionList) {
        actions = actionList || []
        selectedIndex = -1
        menuX = gx
        menuY = gy
        open = true
        menuRoot.forceActiveFocus()
    }

    function dismiss() {
        open = false
    }

    Keys.onUpPressed: moveSelection(-1)
    Keys.onDownPressed: moveSelection(1)
    Keys.onReturnPressed: activateSelected()
    Keys.onEnterPressed: activateSelected()

    MouseArea {
        anchors.fill: parent
        enabled: menuRoot.open
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        onPressed: menuRoot.dismiss()
    }

    Rectangle {
        id: menuCard
        x: Math.max(8, Math.min(menuRoot.menuX, menuRoot.width - width - 8))
        y: Math.max(8, Math.min(menuRoot.menuY, menuRoot.height - height - 8))
        width: 212
        height: menuCol.implicitHeight + 12
        radius: 12
        color: Theme.bgRaised
        border.width: 1
        border.color: Theme.borderStrong
        transformOrigin: Item.TopLeft
        scale: menuRoot.open ? 1.0 : 0.96
        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: menuRoot.open ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }

        MouseArea { anchors.fill: parent }

        Column {
            id: menuCol
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.margins: 6
            spacing: 2

            Repeater {
                model: menuRoot.actions
                Item {
                    id: itemObj101
                    required property int index
                    required property var modelData
                    readonly property bool highlighted: actMa.containsMouse || menuRoot.selectedIndex === index
                    width: menuCol.width
                    height: modelData.separator ? 9 : 30

                    Rectangle {
                        visible: !!itemObj101.modelData.separator
                        anchors.verticalCenter: parent.verticalCenter
                        width: parent.width - 12
                        anchors.horizontalCenter: parent.horizontalCenter
                        height: 1
                        color: Theme.borderSubtle
                    }

                    Rectangle {
                        visible: !itemObj101.modelData.separator
                        anchors.fill: parent
                        radius: 7
                        color: parent.highlighted ? (itemObj101.modelData.danger ? "#26ef4444" : Theme.bgControl) : "transparent"

                        Row {
                            anchors.left: parent.left; anchors.leftMargin: 10
                            anchors.right: parent.right; anchors.rightMargin: 10
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 9

                            VectorIcon {
                                visible: !!(itemObj101.modelData.icon && itemObj101.modelData.icon.length > 0)
                                name: itemObj101.modelData.icon || ""
                                size: 14
                                color: itemObj101.modelData.danger ? "#ef4444" : Theme.ink2
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            Text {
                                text: itemObj101.modelData.label || ""
                                color: itemObj101.modelData.danger ? "#ef4444" : Theme.ink1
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
                            onEntered: menuRoot.selectedIndex = itemObj101.index
                            onClicked: {
                                var fn = itemObj101.modelData.callback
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
