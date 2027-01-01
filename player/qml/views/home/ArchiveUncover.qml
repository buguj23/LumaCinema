pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Folia PICTURE uncover: uncovers from left (inset clip) beneath a matte tonal scrim.
Item {
    id: root
    default property alias content: fixedBox.data
    property real revealP: 1.0 // 0 -> 1
    property bool playOnStart: true

    implicitWidth: fixedBox.children.length > 0 && fixedBox.children[0].implicitWidth > 0 ? fixedBox.children[0].implicitWidth : 180
    implicitHeight: fixedBox.children.length > 0 && fixedBox.children[0].implicitHeight > 0 ? fixedBox.children[0].implicitHeight : 280

    Item {
        id: clipOuter
        width: root.width * Math.max(0.001, Math.min(1, root.revealP))
        height: root.height
        clip: true

        Item {
            id: fixedBox
            width: root.width
            height: root.height
        }

        Rectangle {
            anchors.fill: parent
            color: Theme.bg
            opacity: (1.0 - root.revealP) * 0.42
            visible: root.revealP < 0.995
        }
    }

    function play() {
        if (Theme.reducedMotion) { root.revealP = 1.0; return }
        uncoverAnim.stop()
        root.revealP = 0.0
        uncoverAnim.start()
    }

    NumberAnimation {
        id: uncoverAnim
        target: root
        property: "revealP"
        from: 0.0
        to: 1.0
        duration: 700
        easing.type: Easing.OutQuint
    }

    Component.onCompleted: if (playOnStart) Qt.callLater(play)
}
