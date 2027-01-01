pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Discrete-Bucket RoundedImage — Zero Cache-Thrash on Window Resize + Tight RAM Budget!
// Maps arbitrary runtime widget sizes to fixed canonical aspect buckets (tiny 16:9, 2:3, 16:9, 1:1)
// so resizing the window hits 100% QPixmapCache with zero CPU re-decoding and minimal RSS footprint.
Item {
    id: root
    property string source: ""
    property real radius: 6
    property int fillMode: Image.PreserveAspectCrop
    property int maxDecodeWidth: 480
    readonly property bool ready: img.status === Image.Ready

    readonly property real dpr: Screen.devicePixelRatio > 0 ? Math.min(2.0, Screen.devicePixelRatio) : 1.0
    readonly property real aspect: width / Math.max(1, height)
    readonly property int bucketW: {
        if (aspect >= 1.25) {
            if (width <= 120) return Math.round(160 * dpr)
            return Math.round((maxDecodeWidth > 560 ? 480 : 360) * dpr)
        }
        if (aspect <= 0.85) return Math.round(208 * dpr)
        return Math.round(200 * dpr)
    }
    readonly property int bucketH: {
        if (aspect >= 1.25) {
            if (width <= 120) return Math.round(90 * dpr)
            return Math.round((maxDecodeWidth > 560 ? 270 : 202) * dpr)
        }
        if (aspect <= 0.85) return Math.round(300 * dpr)
        return Math.round(200 * dpr)
    }
    // Fixed per-DPR radius (supports true circular crops when radius >= ~half min dimension)
    readonly property bool isCircleCrop: root.width > 2 && root.height > 2 && root.radius >= Math.min(root.width, root.height) * 0.48
    readonly property int bucketRadius: isCircleCrop
                                        ? Math.round(Math.min(bucketW, bucketH) * 0.5)
                                        : Math.max(0, Math.min(48, Math.round(root.radius * dpr)))

    readonly property string localPath: {
        let s = root.source ? String(root.source) : ""
        if (s.indexOf("file://") === 0) return s.slice(7)
        if (s.indexOf("/") === 0) return s
        return ""
    }

    property string _fileRevOverride: ""
    onLocalPathChanged: root._fileRevOverride = ""

    Connections {
        target: Desktop
        function onFileRevisionChanged(changedPath: string, revision: string) {
            if (changedPath === root.localPath) {
                root._fileRevOverride = revision
            }
        }
    }

    readonly property bool isRoundedProvider: resolvedSource.indexOf("image://rounded/") === 0

    readonly property string resolvedSource: {
        var s = root.source ? String(root.source) : ""
        if (s.length === 0 || root.width < 2 || root.height < 2) return ""
        if (root.localPath.length > 0) {
            let colorGen = Desktop.artworkColorGeneration
            let rev = root._fileRevOverride.length > 0 ? root._fileRevOverride : Desktop.fileRevision(root.localPath)
            return "image://rounded/" + root.bucketRadius
                 + "/" + root.bucketW + "x" + root.bucketH
                 + "/" + encodeURIComponent(root.localPath)
                 + "?v=" + encodeURIComponent(rev + "-" + colorGen)
        }
        return s
    }

    clip: !isRoundedProvider

    // Quiet skeleton placeholder while image decodes asynchronously off-thread
    Rectangle {
        anchors.fill: parent
        radius: root.radius
        visible: !root.ready && root.resolvedSource.length > 0
        color: Theme.darkMode ? "#161920" : "#e6e3db"
    }

    Image {
        id: img
        anchors.fill: parent
        source: root.resolvedSource
        sourceSize: Qt.size(root.bucketW, root.bucketH)
        fillMode: root.isRoundedProvider ? Image.Stretch : root.fillMode
        asynchronous: true
        opacity: status === Image.Ready ? 1.0 : 0.0
        Behavior on opacity {
            enabled: !Theme.reducedMotion
            NumberAnimation { duration: 160; easing.type: Easing.OutCubic }
        }
        cache: true
        smooth: true
        mipmap: false
    }
}
