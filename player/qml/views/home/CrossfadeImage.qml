pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Smooth crossfade + subtle Folia PICTURE scale settle when artwork changes.
// Two fixed-z layers: old frame stays solid underneath while new frame fades in on top (no black flash, no role swap bugs).
Item {
    id: root
    property string source: ""
    property string fallbackSource: ""
    clip: true

    Image {
        id: imgBottom
        width: root.width; height: root.height
        fillMode: Image.PreserveAspectCrop
        smooth: true
        asynchronous: false
        z: 1
        opacity: 0.0
    }
    Image {
        id: imgTop
        width: root.width; height: root.height
        fillMode: Image.PreserveAspectCrop
        smooth: true
        asynchronous: false
        z: 2
        opacity: 0.0
    }

    function artSrc() {
        if (root.source && String(root.source).length > 0) return String(root.source)
        return String(root.fallbackSource || "")
    }

    function applySource(initial) {
        var s = artSrc()
        if (!initial && imgTop.source.toString() === s && imgTop.opacity > 0.98) return
        if (initial) {
            imgTop.source = s
            imgTop.opacity = s.length > 0 ? 1.0 : 0.0
            imgTop.scale = 1.0
            imgBottom.source = ""
            imgBottom.opacity = 0.0
            return
        }
        imgBottom.source = imgTop.source
        imgBottom.opacity = imgTop.source.toString().length > 0 ? 1.0 : 0.0
        imgBottom.scale = 1.0
        imgTop.source = s
        imgTop.opacity = 0.0
        imgTop.scale = Theme.reducedMotion ? 1.0 : 1.06
        fadeAnim.restart()
    }

    ParallelAnimation {
        id: fadeAnim
        NumberAnimation { target: imgTop; property: "opacity"; to: 1.0; duration: Theme.reducedMotion ? 1 : 360; easing.type: Easing.OutCubic }
        NumberAnimation { target: imgBottom; property: "opacity"; to: 0.0; duration: Theme.reducedMotion ? 1 : 360; easing.type: Easing.OutCubic }
        NumberAnimation { target: imgTop; property: "scale"; to: 1.0; duration: Theme.reducedMotion ? 1 : 540; easing.type: Easing.OutQuint }
    }

    Component.onCompleted: Qt.callLater(function() { applySource(true) })
    onSourceChanged: Qt.callLater(function() { applySource(false) })
    onFallbackSourceChanged: Qt.callLater(function() { applySource(false) })
}
