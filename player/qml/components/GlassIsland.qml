import QtQuick

// Zero-Overhead Darkroom Optical Surface (v0.4 Cinema Atelier)
// Replaces the 4-pass live GPU MultiEffect/ShaderEffectSource blur bottleneck with a crisp,
// single-layer translucent obsidian charcoal surface — zero frame-time jank even on 4K60 HDR!
Item {
    id: root

    // Kept as API-compatible properties so existing player drawers wire seamlessly
    property Item backdropItem: null
    property Item coordinateRoot: null
    property bool liveBlur: false
    property real radius: 12
    property color tintColor: Theme.theaterGlassTint
    property color solidColor: Theme.theaterGlassSolid
    property color borderColor: Theme.theaterGlassBorder
    default property alias contentData: contentLayer.data

    Rectangle {
        anchors.fill: parent
        radius: root.radius
        color: Theme.blurDisabled ? root.solidColor : root.tintColor
        border.width: 1
        border.color: root.borderColor

        // Subtle optical top hairline
        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.leftMargin: Math.min(root.radius, parent.width * 0.35)
            anchors.rightMargin: Math.min(root.radius, parent.width * 0.35)
            anchors.topMargin: 1
            height: 1; radius: 1
            color: "#22ffffff"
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
