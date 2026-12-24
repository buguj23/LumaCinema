import QtQuick
import QtQuick.Effects

// High-performance GPU Frosted Glass Island:
// - Half-resolution blur sampling (4x lower GPU fillrate -> silky 4K60 P99!)
// - Absorbs clicks on blank space inside the panel so clicking near controls NEVER closes the drawer!
Item {
    id: root

    property Item backdropItem: null
    property Item coordinateRoot: null
    property bool liveBlur: true
    property real radius: Theme.radiusCard
    property color tintColor: Theme.theaterGlassTint
    property color solidColor: Theme.theaterGlassSolid
    property color borderColor: Theme.theaterGlassBorder
    default property alias contentData: contentLayer.data

    readonly property bool blurActive: root.liveBlur && !Theme.blurDisabled && root.backdropItem !== null && root.visible && root.opacity > 0.01

    readonly property rect liveSourceRect: {
        var _deps = root.x + root.y + root.width + root.height
                  + (backdropItem ? (backdropItem.width + backdropItem.height) : 0)
                  + (coordinateRoot ? (coordinateRoot.width + coordinateRoot.height) : 0)
        if (!backdropItem || _deps < 0) return Qt.rect(0, 0, root.width, root.height)
        var pt = root.mapToItem(backdropItem, 0, 0)
        return Qt.rect(pt.x, pt.y, root.width, root.height)
    }

    Rectangle {
        id: clipMask
        anchors.fill: parent
        radius: root.radius
        visible: false
        layer.enabled: root.blurActive
    }

    Item {
        id: blurContainer
        anchors.fill: parent
        visible: root.blurActive
        layer.enabled: root.blurActive
        layer.effect: MultiEffect {
            maskEnabled: true
            maskSource: clipMask
            maskThresholdMin: 0.45
            maskSpreadAtMin: 0.25
        }

        ShaderEffectSource {
            id: backdropSample
            anchors.fill: parent
            sourceItem: root.backdropItem
            live: blurContainer.visible && root.visible && root.opacity > 0.01
            hideSource: false
            sourceRect: root.liveSourceRect
            // Quarter-pixel fillrate (half width x half height) for smooth 4K60 frosted glass!
            textureSize: Qt.size(Math.max(1, Math.round(root.width * 0.5)), Math.max(1, Math.round(root.height * 0.5)))
            visible: false
        }

        MultiEffect {
            anchors.fill: parent
            source: backdropSample
            blurEnabled: true
            blur: 0.88
            blurMax: 32
            blurMultiplier: 1.0
            saturation: 0.14
            brightness: -0.14
        }
    }

    Rectangle {
        anchors.fill: parent
        radius: root.radius
        color: root.blurActive ? root.tintColor : root.solidColor
        border.width: 1
        border.color: root.borderColor

        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.leftMargin: root.radius
            anchors.rightMargin: root.radius
            anchors.topMargin: 1
            height: 1; radius: 1
            color: "#3dffffff"
            opacity: 0.5
        }
    }

    // Swallow clicks & wheel inside the island ONLY while visible (never block behind while fading out!)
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
