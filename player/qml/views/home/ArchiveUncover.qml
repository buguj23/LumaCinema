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
        id: stageBox
        anchors.fill: parent
        opacity: root.revealP
        scale: Theme.reducedMotion ? 1.0 : (Theme.bentoEnterScale + (1.0 - Theme.bentoEnterScale) * root.revealP)
        transform: Translate {
            y: Theme.reducedMotion ? 0 : (1.0 - root.revealP) * 8
        }

        Item {
            id: fixedBox
            anchors.fill: parent
        }

        Rectangle {
            anchors.fill: parent
            color: Theme.surface
            opacity: (1.0 - root.revealP) * 0.42
            visible: root.revealP < 0.995
        }
    }

    function play() {
        uncoverAnim.stop()
        if (Theme.reducedMotion) { root.revealP = 1.0; return }
        root.revealP = 0.0
        uncoverAnim.start()
    }

    NumberAnimation {
        id: uncoverAnim
        target: root
        property: "revealP"
        from: 0.0
        to: 1.0
        duration: Theme.durRoute
        easing.type: Theme.easeOutEmphasized
    }

    Component.onCompleted: if (playOnStart) Qt.callLater(play)
}
