pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Matte Material 3 Expressive Bento / Darkroom Surface
// - Crisp blur-free darkroom surface using Theme.theaterGlassTint (tinted darkroom charcoal)
//   or Theme.theaterGlassSolid (opaque high-contrast solid when Theme.blurDisabled is enabled).
// - Preserves contact shadow halo, 1px hairline border, pointer/wheel absorption, and contentData.
Item {
    id: root

    property real radius: 22
    property color tintColor: Theme.theaterGlassTint
    property color solidColor: Theme.theaterGlassSolid
    property color borderColor: Theme.theaterGlassBorder
    // Deprecated no-op kept for API compatibility; live backdrop blur is permanently disabled.
    property Item backdropItem: null
    property bool motionActive: true
    property real enterOffsetX: 0
    property real enterOffsetY: 6
    default property alias contentData: contentLayer.data

    readonly property bool hasLiveBackdrop: false
    readonly property color surfaceColor: Theme.blurDisabled ? root.solidColor : root.tintColor
    readonly property color effectiveBorderColor: Theme.blurDisabled ? "#3effffff" : root.borderColor

    BentoMotion {
        id: motionShell
        objectName: "glassIslandMotion"
        anchors.fill: parent
        active: root.motionActive ? root.visible : true
        enterScale: Theme.bentoEnterScale
        enterOffsetX: root.motionActive ? root.enterOffsetX : 0
        enterOffsetY: root.motionActive ? root.enterOffsetY : 0
        enterDuration: root.motionActive ? Theme.durDrawerEnter : 0
        exitDuration: root.motionActive ? Theme.durDrawerExit : 0

        // Soft outer contact shadow halo (physical elevation without blur shader)
        Rectangle {
            anchors.fill: parent
            anchors.leftMargin: -1
            anchors.rightMargin: -1
            anchors.topMargin: 2
            anchors.bottomMargin: -4
            radius: root.radius + 2
            color: "#52000000"
        }

        Rectangle {
            id: surfaceRect
            objectName: "glassIslandSurface"
            anchors.fill: parent
            radius: root.radius
            color: root.surfaceColor
            border.width: 1
            border.color: root.effectiveBorderColor
            clip: true
        }

        // Absorb pointer & wheel events inside the open panel ONLY while open (interrupt-ui safe!)
        MouseArea {
            anchors.fill: parent
            enabled: root.visible && root.opacity > 0.12
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            onClicked: function(m) { m.accepted = true }
            onWheel: function(w) { w.accepted = true }
        }

        Item {
            id: contentLayer
            anchors.fill: parent
        }
    }
}
