import QtQuick
import QtQuick.Effects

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

    readonly property bool blurActive: root.liveBlur && !Theme.blurDisabled && root.backdropItem !== null

    // Reactive crop rect: explicitly depends on x, y, width, height & backdropItem size so resize/maximize NEVER misaligns!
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
        layer.enabled: true
    }

    Item {
        id: blurContainer
        anchors.fill: parent
        visible: root.blurActive
        layer.enabled: true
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
            visible: false
        }

        MultiEffect {
            anchors.fill: parent
            source: backdropSample
            blurEnabled: true
            blur: 0.92
            blurMax: 44
            blurMultiplier: 1.15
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
            anchors.margins: 1; height: 1; radius: 1
            color: "#3dffffff"
            opacity: 0.5
        }
    }

    Item {
        id: contentLayer
        anchors.fill: parent
    }
}
