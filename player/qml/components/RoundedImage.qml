import QtQuick

// Ultra-low-memory native antialiased rounded-corner Image via async C++ QQuickImageProvider!
// Uses Qt Quick's built-in single-shader batched QSGSimpleTextureNode — ZERO MultiEffect,
// ZERO ShaderEffect, ZERO offscreen FBOs, ZERO NVIDIA GLSL compiler heap bloat!
Item {
    id: root
    property url source: ""
    property real radius: 11
    property int fillMode: Image.PreserveAspectCrop
    property int maxDecodeWidth: 480
    readonly property bool ready: img.status === Image.Ready

    readonly property int reqLogicalW: width > 400
        ? Math.max(32, Math.round(width / 32) * 32)
        : Math.max(1, Math.round(width))
    readonly property int reqLogicalH: width > 400
        ? Math.max(32, Math.round(height / 32) * 32)
        : Math.max(1, Math.round(height))
    readonly property real dpr: Screen.devicePixelRatio > 0 ? Math.min(2.0, Screen.devicePixelRatio) : 1.0
    readonly property int targetPxW: Math.min(root.maxDecodeWidth, Math.max(16, Math.round(reqLogicalW * dpr)))
    readonly property int targetPxH: Math.max(16, Math.round(targetPxW * (reqLogicalH / Math.max(1, reqLogicalW))))

    readonly property string resolvedSource: {
        var s = root.source ? root.source.toString() : ""
        if (s.length === 0 || root.width < 2 || root.height < 2) return ""
        if (s.indexOf("file://") === 0) {
            var raw = s.slice(7)
            var localPath = raw
            try { localPath = decodeURIComponent(raw) } catch (e) { localPath = raw }
            return "image://rounded/" + Math.round(root.radius)
                 + "/" + root.reqLogicalW + "x" + root.reqLogicalH
                 + "/" + encodeURIComponent(localPath)
        }
        return s
    }

    Image {
        id: img
        anchors.fill: parent
        source: root.resolvedSource
        sourceSize: Qt.size(root.targetPxW, root.targetPxH)
        fillMode: Image.Stretch
        asynchronous: true
        cache: true
        smooth: true
        mipmap: false
    }
}
