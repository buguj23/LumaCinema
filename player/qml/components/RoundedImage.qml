import QtQuick
import QtQuick.Effects

// True pixel-accurate rounded-corner Image (Qt Quick Rectangle.clip does NOT clip rounded corners!)
Item {
    id: root
    property url source: ""
    property real radius: 11
    property int fillMode: Image.PreserveAspectCrop
    property int maxDecodeWidth: 480
    readonly property bool ready: img.status === Image.Ready

    Rectangle {
        id: maskRect
        anchors.fill: parent
        radius: root.radius
        visible: false
        layer.enabled: true
    }

    Image {
        id: img
        anchors.fill: parent
        source: root.source
        fillMode: root.fillMode
        asynchronous: true
        cache: true
        smooth: true
        sourceSize.width: root.maxDecodeWidth
        visible: false
    }

    MultiEffect {
        anchors.fill: parent
        source: img
        visible: img.status === Image.Ready
        maskEnabled: true
        maskSource: maskRect
        maskThresholdMin: 0.45
        maskSpreadAtMin: 0.25
    }
}
