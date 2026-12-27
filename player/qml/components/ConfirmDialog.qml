pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

Item {
    id: dlg
    anchors.fill: parent
    z: 90
    opacity: open ? 1.0 : 0.0
    visible: opacity > 0.01
    enabled: open
    focus: open
    Accessible.role: Accessible.Dialog
    Accessible.name: titleText
    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: dlg.open ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }

    property bool open: false
    property string titleText: "确认操作"
    property string messageText: ""
    property string confirmLabel: "确认"
    property var onConfirmCallback: null

    function ask(title, message, label, callback) {
        titleText = title
        messageText = message
        confirmLabel = label || "确认"
        onConfirmCallback = callback
        open = true
        // Safe default focus on Cancel so accidental Enter never triggers destructive deletion!
        cancelBtn.forceActiveFocus()
    }

    function triggerConfirm() {
        var fn = dlg.onConfirmCallback
        dlg.open = false
        if (fn) fn()
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.darkMode ? "#aa050608" : "#66101218"
        MouseArea { anchors.fill: parent; enabled: dlg.open; onClicked: dlg.open = false }
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(392, parent.width - 48)
        height: col.implicitHeight + 48
        radius: 16
        color: Theme.bgRaised
        border.width: 1
        border.color: Theme.borderStrong
        scale: dlg.open ? 1.0 : 0.96
        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: dlg.open ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }

        // Absorb clicks on dialog body so clicking blank space NEVER accidentally dismisses!
        MouseArea { anchors.fill: parent }

        Column {
            id: col
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.margins: 24
            spacing: 16

            Text { text: dlg.titleText; color: Theme.ink1; font.pixelSize: 16; font.weight: Font.DemiBold; width: parent.width; wrapMode: Text.Wrap }
            Text { text: dlg.messageText; color: Theme.ink2; font.pixelSize: 13; wrapMode: Text.Wrap; width: parent.width; lineHeight: 1.45 }

            Row {
                anchors.right: parent.right
                spacing: 8
                IconButton {
                    id: cancelBtn
                    label: "取消"
                    compact: true
                    outlined: true
                    onClicked: dlg.open = false
                }
                Rectangle {
                    id: confirmBtn
                    height: 30; width: cTxt.implicitWidth + 24; radius: Theme.radiusControl
                    color: cMa.pressed ? "#b91c1c" : (cMa.containsMouse ? "#ef4444" : "#dc2626")
                    border.width: confirmBtn.activeFocus ? 1.5 : 0
                    border.color: "#fecaca"
                    scale: (cMa.pressed && !Theme.reducedMotion) ? 0.96 : 1.0
                    activeFocusOnTab: true
                    Accessible.role: Accessible.Button
                    Accessible.name: dlg.confirmLabel
                    Keys.onReturnPressed: dlg.triggerConfirm()
                    Keys.onSpacePressed: dlg.triggerConfirm()
                    Behavior on color { ColorAnimation { duration: Theme.durFast } }
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                    Text { id: cTxt; anchors.centerIn: parent; text: dlg.confirmLabel; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.DemiBold }
                    MouseArea {
                        id: cMa
                        anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                        onClicked: dlg.triggerConfirm()
                    }
                }
            }
        }
    }
}
