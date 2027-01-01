pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Discrete-bucket rounded artwork with DPR-aware sizing + ICC color management
// (reuses luma::RoundedImageProvider center-crop pipeline without resize cache thrash).
Item {
    id: root
    property string source: ""
    property real radius: 12
    property int maxDim: 960
    property color skeletonColor: Theme.darkMode ? "#16181e" : "#e7e4dd"
    readonly property bool ready: img.status === Image.Ready

    readonly property real dpr: Screen.devicePixelRatio > 0 ? Math.min(2.0, Screen.devicePixelRatio) : 1.0
    readonly property real aspect: width / Math.max(1, height)
    readonly property int bucketW: {
        if (aspect >= 1.25) {
            if (width <= 120) return Math.round(160 * dpr)
            return Math.round((maxDim > 560 ? 480 : 360) * dpr)
        }
        if (aspect <= 0.85) return Math.round(208 * dpr)
        return Math.round(200 * dpr)
    }
    readonly property int bucketH: {
        if (aspect >= 1.25) {
            if (width <= 120) return Math.round(90 * dpr)
            return Math.round((maxDim > 560 ? 270 : 202) * dpr)
        }
        if (aspect <= 0.85) return Math.round(300 * dpr)
        return Math.round(200 * dpr)
    }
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

    readonly property string resolvedSource: {
        if (root.width < 2 || root.height < 2) return ""
        if (localPath.length > 0) {
            let colorGen = Desktop.artworkColorGeneration
            let rev = root._fileRevOverride.length > 0 ? root._fileRevOverride : Desktop.fileRevision(localPath)
            return "image://rounded/" + root.bucketRadius
                   + "/" + root.bucketW + "x" + root.bucketH
                   + "/" + encodeURIComponent(localPath)
                   + "?v=" + encodeURIComponent(rev + "-" + colorGen)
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
        sourceSize: Qt.size(root.bucketW, root.bucketH)
        fillMode: root.localPath.length > 0 ? Image.Stretch : Image.PreserveAspectCrop
        asynchronous: true
        cache: true
        smooth: true
        mipmap: false
        opacity: status === Image.Ready ? 1.0 : 0.0
        Behavior on opacity {
            enabled: !Theme.reducedMotion
            NumberAnimation { duration: 240; easing.type: Easing.OutCubic }
        }
    }
}
