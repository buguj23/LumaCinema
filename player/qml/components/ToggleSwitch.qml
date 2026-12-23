import QtQuick

Item {
    id: sw
    implicitWidth: 40
    implicitHeight: 22

    property bool checked: false
    property bool onDarkSurface: false
    signal toggled(bool value)

    Rectangle {
        anchors.fill: parent
        radius: height / 2
        color: sw.checked
               ? (sw.onDarkSurface ? "#3b82f6" : Theme.accent)
               : (sw.onDarkSurface ? "#38ffffff" : (Theme.darkMode ? "#2cffffff" : "#2617191f"))
        Behavior on color { ColorAnimation { duration: Theme.durFast } }

        Rectangle {
            width: 18
            height: 18
            radius: 9
            y: 2
            x: sw.checked ? (parent.width - width - 2) : 2
            color: sw.checked ? (sw.onDarkSurface ? "#ffffff" : Theme.accentFg) : "#ffffff"
            Behavior on x { NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutCubic } }
        }
    }

    MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: sw.toggled(!sw.checked)
    }
}
