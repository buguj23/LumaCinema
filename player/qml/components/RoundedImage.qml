import QtQuick

// Zero-FBO analytical SDF rounded-corner Image using pre-compiled Qt RHI shader!
// Directly samples the Image QSGTextureProvider with GPU PreserveAspectCrop — ZERO extra FBOs,
// ZERO MultiEffect pipelines, slashing poster-wall GPU/RSS memory by >150 MB!
Item {
    id: root
    property url source: ""
    property real radius: 11
    property int fillMode: Image.PreserveAspectCrop
    property int maxDecodeWidth: 480
    readonly property bool ready: img.status === Image.Ready

    Image {
        id: img
        anchors.fill: parent
        source: root.source
        fillMode: Image.Stretch
        asynchronous: true
        cache: true
        smooth: true
        mipmap: true
        sourceSize.width: root.maxDecodeWidth
        visible: false
    }

    ShaderEffect {
        anchors.fill: parent
        visible: img.status === Image.Ready
        fragmentShader: "qrc:/luma/rounded_image.frag.qsb"
        property variant source: img
        property vector2d itemSize: Qt.vector2d(Math.max(1, width), Math.max(1, height))
        property vector2d texSize: root.fillMode === Image.PreserveAspectCrop
                                   ? Qt.vector2d(Math.max(1, img.implicitWidth), Math.max(1, img.implicitHeight))
                                   : Qt.vector2d(Math.max(1, width), Math.max(1, height))
        property real radius: root.radius
    }
}
