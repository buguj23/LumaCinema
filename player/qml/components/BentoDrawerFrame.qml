pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Shared Matte Bento Drawer Frame for all 5 PlayerView overlays
// - Strictly matte tonal darkroom surface (ZERO ShaderEffectSource, MultiEffect, or live backdrop blur)
// - Standardized 372px width, 22px Bento radius (Theme.radiusBentoSheet), and crisp 1px hairline border
// - GPU-composited BentoMotion (opacity + scale clamped to [0.94, 0.97] + Translate) honoring Theme.reducedMotion
// - Zero-ghosting choreography: when swappingAway is true, snaps closed immediately so drawers never overlap
Item {
    id: frame

    property bool open: true
    property bool swappingAway: false
    property real radius: Theme.radiusBentoSheet
    property color tintColor: Theme.theaterGlassTint
    property color solidColor: Theme.theaterGlassSolid
    property color borderColor: Theme.theaterGlassBorder
    property real enterOffsetX: 14
    property real enterOffsetY: 0
    property real maxDrawerHeight: parent ? Math.max(220, parent.height) : 560
    default property alias contentData: contentLayer.data

    implicitWidth: 372
    width: 372

    readonly property bool hasLiveBackdrop: false
    readonly property color surfaceColor: Theme.blurDisabled ? frame.solidColor : frame.tintColor
    readonly property color effectiveBorderColor: Theme.blurDisabled ? "#3effffff" : frame.borderColor

    visible: !swappingAway && (motionShell.opacity > 0.01 || open)
    enabled: open

    BentoMotion {
        id: motionShell
        objectName: "bentoDrawerMotion"
        anchors.fill: parent
        active: frame.open
        enterScale: Theme.bentoEnterScale
        enterOffsetX: frame.swappingAway ? 0 : frame.enterOffsetX
        enterOffsetY: frame.swappingAway ? 0 : frame.enterOffsetY
        enterDuration: frame.swappingAway ? 0 : Theme.durDrawerEnter
        exitDuration: frame.swappingAway ? 0 : Theme.durDrawerExit

        // Soft outer contact shadow halo (physical elevation without blur shader)
        Rectangle {
            anchors.fill: parent
            anchors.leftMargin: -1
            anchors.rightMargin: -1
            anchors.topMargin: 2
            anchors.bottomMargin: -4
            radius: frame.radius + 2
            color: "#52000000"
        }

        Rectangle {
            id: surfaceRect
            objectName: "bentoDrawerSurface"
            anchors.fill: parent
            radius: frame.radius
            color: frame.surfaceColor
            border.width: 1
            border.color: frame.effectiveBorderColor
            clip: true
        }

        // Absorb pointer & wheel events inside the open drawer ONLY while open
        MouseArea {
            anchors.fill: parent
            enabled: frame.visible && frame.open && motionShell.opacity > 0.12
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
