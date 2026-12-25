import QtQuick

// Directional Optical Darkroom Acrylic Surface (v0.6 Cinema Atelier)
// Replaces flat 4-sided 1px boxes with physical directional lighting:
// - Subtle outer contact shadow
// - Crisp 1px top specular rim catching overhead projector light
// - Recessed bottom inner shadow groove for anodized acrylic depth
// Zero live multi-pass blur FBOs -> silky 4K60 P99 frame pacing!
Item {
    id: root

    property real radius: 12
    property color tintColor: Theme.theaterGlassTint
    property color solidColor: Theme.theaterGlassSolid
    property color borderColor: Theme.theaterGlassBorder
    default property alias contentData: contentLayer.data

    // Soft outer contact shadow halo (physical elevation without heavy blur shader)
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
        anchors.fill: parent
        radius: root.radius
        color: Theme.blurDisabled ? root.solidColor : root.tintColor
        border.width: 1
        border.color: Theme.blurDisabled ? "#3effffff" : root.borderColor
        clip: true

        // Subtle vertical luminance gradient simulating overhead darkroom illumination
        Rectangle {
            anchors.fill: parent
            radius: root.radius
            gradient: Gradient {
                GradientStop { position: 0.0; color: "#12ffffff" }
                GradientStop { position: 0.22; color: "#00ffffff" }
                GradientStop { position: 1.0; color: "#1c000000" }
            }
        }

        // Directional top specular rim (brightest at center, tapering cleanly toward corners)
        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.leftMargin: Math.min(root.radius * 0.9, parent.width * 0.25)
            anchors.rightMargin: Math.min(root.radius * 0.9, parent.width * 0.25)
            anchors.topMargin: 1
            height: 1; radius: 1
            gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop { position: 0.0; color: "#08ffffff" }
                GradientStop { position: 0.5; color: "#42ffffff" }
                GradientStop { position: 1.0; color: "#08ffffff" }
            }
        }

        // Recessed bottom inner shadow groove
        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
            anchors.leftMargin: Math.min(root.radius, parent.width * 0.25)
            anchors.rightMargin: Math.min(root.radius, parent.width * 0.25)
            anchors.bottomMargin: 1
            height: 1
            color: "#55000000"
        }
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
