import QtQuick

// Ultra-low-memory native antialiased rounded-corner Image via async C++ QQuickImageProvider!
// Uses Qt Quick's built-in single-shader batched QSGSimpleTextureNode — ZERO MultiEffect,
// ZERO ShaderEffect, ZERO offscreen FBOs, ZERO NVIDIA GLSL compiler heap bloat!
Item {
    id: root
    // Use plain string (NOT url) so local filesystem paths containing '#' or '%20'
    // are NEVER truncated as URL fragments or double-decoded!
    property string source: ""
    property real radius: 11
    property int fillMode: Image.PreserveAspectCrop
    property int maxDecodeWidth: 480
    readonly property bool ready: img.status === Image.Ready

    readonly property int reqLogicalW: Math.max(1, Math.round(width))
    readonly property int reqLogicalH: Math.max(1, Math.round(height))
    readonly property real dpr: Screen.devicePixelRatio > 0 ? Math.min(2.0, Screen.devicePixelRatio) : 1.0
    readonly property int targetPxW: Math.min(root.maxDecodeWidth, Math.max(16, Math.round(reqLogicalW * dpr)))
    readonly property int targetPxH: Math.max(16, Math.round(targetPxW * (reqLogicalH / Math.max(1, reqLogicalW))))

    readonly property string resolvedSource: {
        var s = root.source ? String(root.source) : ""
        if (s.length === 0 || root.width < 2 || root.height < 2) return ""
        if (s.indexOf("file://") === 0) {
            // Preserve exact raw local filesystem path (including literal '#' and '%20')
            var localPath = s.slice(7)
            return "image://rounded/" + Math.round(root.radius)
                 + "/" + root.reqLogicalW + "x" + root.reqLogicalH
                 + "/" + encodeURIComponent(localPath)
        }
        if (s.indexOf("/") === 0) {
            return "image://rounded/" + Math.round(root.radius)
                 + "/" + root.reqLogicalW + "x" + root.reqLogicalH
                 + "/" + encodeURIComponent(s)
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
