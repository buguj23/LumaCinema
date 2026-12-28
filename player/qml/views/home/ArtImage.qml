pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// High-resolution rounded artwork with exact DPR pixel sizing + ICC color management
// (reuses luma::RoundedImageProvider center-crop pipeline at arbitrary aspect buckets).
Item {
    id: root
    property string source: ""
    property real radius: 12
    property int maxDim: 1280
    property color skeletonColor: Theme.darkMode ? "#16181e" : "#e7e4dd"
    readonly property bool ready: img.status === Image.Ready

    readonly property real dpr: Screen.devicePixelRatio > 0 ? Math.min(2.0, Screen.devicePixelRatio) : 1.0
    readonly property int pxW: Math.max(32, Math.min(maxDim, (Math.round(width * dpr / 8) * 8)))
    readonly property int pxH: Math.max(32, Math.min(maxDim, (Math.round(height * dpr / 8) * 8)))
    readonly property int pxR: Math.max(0, Math.min(Math.round(radius * dpr), Math.floor(Math.min(pxW, pxH) * 0.5)))

    readonly property string localPath: {
        let s = root.source ? String(root.source) : ""
        if (s.indexOf("file://") === 0) return s.slice(7)
        if (s.indexOf("/") === 0) return s
        return ""
    }

    readonly property string resolvedSource: {
        if (root.pxW < 16 || root.pxH < 16) return ""
        if (localPath.length > 0) {
            return "image://rounded/" + root.pxR
                   + "/" + root.pxW + "x" + root.pxH
                   + "/" + encodeURIComponent(localPath)
                   + "?v=" + encodeURIComponent(Desktop.fileRevision(localPath))
        }
        return root.source ? String(root.source) : ""
    }

    Rectangle {
        anchors.fill: parent
        radius: root.radius
        color: root.skeletonColor
        visible: !root.ready
    }

    Image {
        id: img
        anchors.fill: parent
        source: root.resolvedSource
        fillMode: root.localPath.length > 0 ? Image.Stretch : Image.PreserveAspectCrop
        asynchronous: true
        cache: true
        smooth: true
        opacity: status === Image.Ready ? 1.0 : 0.0
        Behavior on opacity {
            enabled: !Theme.reducedMotion
            NumberAnimation { duration: 240; easing.type: Easing.OutCubic }
        }
    }
}
