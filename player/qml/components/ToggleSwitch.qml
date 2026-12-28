pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

Item {
    id: sw
    implicitWidth: 40
    implicitHeight: 22

    readonly property bool isInteractiveControl: true
    property bool checked: false
    property bool onDarkSurface: false
    signal toggled(bool value)

    activeFocusOnTab: enabled
    Accessible.role: Accessible.CheckBox
    Accessible.checked: checked
    Keys.onSpacePressed: function(event) {
        if (sw.enabled) {
            sw.toggled(!sw.checked)
            event.accepted = true
        }
    }
    Keys.onReturnPressed: function(event) {
        if (sw.enabled) {
            sw.toggled(!sw.checked)
            event.accepted = true
        }
    }
    Keys.onEnterPressed: function(event) {
        if (sw.enabled) {
            sw.toggled(!sw.checked)
            event.accepted = true
        }
    }

    Rectangle {
        anchors.fill: parent
        radius: height / 2
        color: sw.checked
               ? (sw.onDarkSurface ? "#3b82f6" : Theme.accent)
               : (sw.onDarkSurface ? "#38ffffff" : (Theme.darkMode ? "#2cffffff" : "#2617191f"))
        border.width: sw.activeFocus ? 1.5 : 0
        border.color: sw.onDarkSurface ? "#93c5fd" : Theme.accent
        Behavior on color { ColorAnimation { duration: Theme.durFast } }

        Rectangle {
            width: 18
            height: 18
            radius: 9
            y: 2
            x: sw.checked ? (parent.width - width - 2) : 2
            color: sw.checked ? (sw.onDarkSurface ? "#ffffff" : Theme.accentFg) : "#ffffff"
            Behavior on x { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durBase; easing.type: Easing.OutCubic } }
        }
    }

    MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: sw.toggled(!sw.checked)
    }
}
