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
               ? Theme.uiAccent
               : (sw.onDarkSurface ? "#38ffffff" : (Theme.darkMode ? "#2cffffff" : "#2617191f"))
        border.width: sw.activeFocus ? 1.5 : (sw.checked ? 0 : 1)
        border.color: sw.activeFocus ? Theme.uiAccent : Theme.cardRim
        Behavior on color { ColorAnimation { duration: Theme.durFast } }

        Rectangle {
            width: 18
            height: 18
            radius: 9
            y: 2
            x: 2
            color: sw.checked ? Theme.uiAccentFg : "#ffffff"
            transform: Translate {
                x: sw.checked ? Math.max(0, sw.width - 22) : 0
                Behavior on x {
                    enabled: !Theme.reducedMotion
                    SpringAnimation { spring: Theme.springStiffness; damping: Theme.springDamping; epsilon: Theme.springEpsilon }
                }
            }
        }
    }

    MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: sw.toggled(!sw.checked)
    }
}
