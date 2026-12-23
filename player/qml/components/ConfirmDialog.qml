import QtQuick

Item {
    id: dlg
    anchors.fill: parent
    z: 90
    visible: open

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
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.darkMode ? "#aa050608" : "#66101218"
        MouseArea { anchors.fill: parent; onClicked: dlg.open = false }
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(390, parent.width - 48)
        height: col.implicitHeight + 44
        radius: 16
        color: Theme.bgRaised
        border.width: 1
        border.color: Theme.borderStrong

        // Absorb clicks on dialog body so clicking blank space NEVER accidentally dismisses!
        MouseArea { anchors.fill: parent }

        Column {
            id: col
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.margins: 22
            spacing: 14

            Text { text: dlg.titleText; color: Theme.ink1; font.pixelSize: 16; font.weight: Font.DemiBold; width: parent.width; wrapMode: Text.Wrap }
            Text { text: dlg.messageText; color: Theme.ink2; font.pixelSize: 13; wrapMode: Text.Wrap; width: parent.width; lineHeight: 1.45 }

            Row {
                anchors.right: parent.right
                spacing: 8
                IconButton {
                    label: "取消"
                    compact: true
                    onClicked: dlg.open = false
                }
                Rectangle {
                    height: 30; width: cTxt.implicitWidth + 24; radius: 8
                    color: "#dc2626"
                    Text { id: cTxt; anchors.centerIn: parent; text: dlg.confirmLabel; color: "#ffffff"; font.pixelSize: 12; font.weight: Font.DemiBold }
                    MouseArea {
                        anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            var fn = dlg.onConfirmCallback
                            dlg.open = false
                            if (fn) fn()
                        }
                    }
                }
            }
        }
    }
}
