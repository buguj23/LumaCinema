pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema
import QtQuick.Effects

// Directional Optical Darkroom Frosted Glass Surface (v0.7 Real Backdrop Blur)
// - Real in-app frosted glass: captures the supplied backdrop item (live video/player
//   frame) through ShaderEffectSource and blurs it with MultiEffect while hasLiveBackdrop
//   is true (visible, opacity > 0.01, backdrop supplied, blur not disabled). Both the
//   offscreen source and MultiEffect are gated off when the panel is hidden or no backdrop
//   is attached; blur cost when live still depends on panel size/DPR and should be A/B tested.
// - Falls back to the acrylic darkroom surface when no backdrop or blurDisabled is set.
Item {
    id: root

    property real radius: 12
    property color tintColor: Theme.theaterGlassTint
    property color solidColor: Theme.theaterGlassSolid
    property color borderColor: Theme.theaterGlassBorder
    // Optional live backdrop source (e.g. the playing video item / post-effect output).
    property Item backdropItem: null
    property real backdropBlur: 0.78
    property int backdropBlurMax: 40
    property real backdropSaturation: 1.08
    property real backdropBrightness: 0.92
    // Opaque scrim composited over the live blur; busy UIs (e.g. HDR controls) can raise
    // this for stable text contrast while keeping the blur as an optional appearance layer.
    property color liveOverlayColor: Qt.rgba(0.051, 0.059, 0.078, 0.58)
    default property alias contentData: contentLayer.data

    // True only while this glass panel is actually shown over a live backdrop.
    readonly property bool hasLiveBackdrop: backdropItem !== null
                                            && !Theme.blurDisabled
                                            && visible
                                            && opacity > 0.01
                                            && width > 0 && height > 0

    // Soft outer contact shadow halo (physical elevation without heavy blur shader)
    Rectangle {
        anchors.fill: parent
        anchors.leftMargin: -1
        anchors.rightMargin: -1
        anchors.topMargin: 2
        anchors.bottomMargin: -4
        radius: root.radius + 2
        color: "#52000000"
    }

    // Real frosted-glass backdrop: crop the corresponding region of the live source
    // into an offscreen texture, then blur/grade it with QtQuick.Effects MultiEffect.
    ShaderEffectSource {
        id: backdropSrc
        visible: false
        sourceItem: root.hasLiveBackdrop ? root.backdropItem : null
        sourceRect: {
            // Depend on geometry so the crop follows panel placement/animation.
            var _dep = root.x + root.y + root.width + root.height
            if (!root.backdropItem) return Qt.rect(0, 0, 0, 0)
            var p = root.mapToItem(root.backdropItem, 0, 0)
            return Qt.rect(p.x, p.y, root.width, root.height)
        }
        live: root.hasLiveBackdrop
        smooth: true
        recursive: false
    }

    MultiEffect {
        anchors.fill: parent
        visible: root.hasLiveBackdrop
        source: backdropSrc
        blurEnabled: true
        blur: root.backdropBlur
        blurMax: root.backdropBlurMax
        saturation: root.backdropSaturation
        brightness: root.backdropBrightness
        maskEnabled: true
        maskSource: blurMaskSrc
    }

    // Rounded-corner alpha mask for the blurred backdrop
    Rectangle {
        id: blurMaskShape
        anchors.fill: parent
        radius: root.radius
        color: "#ffffffff"
    }
    ShaderEffectSource {
        id: blurMaskSrc
        visible: false
        sourceItem: blurMaskShape
        hideSource: true
        live: root.hasLiveBackdrop
    }

    Rectangle {
        anchors.fill: parent
        radius: root.radius
        color: root.hasLiveBackdrop
               ? root.liveOverlayColor
               : (Theme.blurDisabled ? root.solidColor : root.tintColor)
        border.width: 1
        border.color: Theme.blurDisabled ? "#3effffff" : root.borderColor
        clip: true

        // Subtle vertical luminance gradient simulating overhead darkroom illumination
        Rectangle {
            anchors.fill: parent
            radius: root.radius
            gradient: Gradient {
                GradientStop { position: 0.0; color: "#12ffffff" }
                GradientStop { position: 0.22; color: "#00ffffff" }
                GradientStop { position: 1.0; color: "#1c000000" }
            }
        }

        // Directional top specular rim (brightest at center, tapering cleanly toward corners)
        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.leftMargin: Math.min(root.radius * 0.9, parent.width * 0.25)
            anchors.rightMargin: Math.min(root.radius * 0.9, parent.width * 0.25)
            anchors.topMargin: 1
            height: 1; radius: 1
            gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop { position: 0.0; color: "#08ffffff" }
                GradientStop { position: 0.5; color: "#42ffffff" }
                GradientStop { position: 1.0; color: "#08ffffff" }
            }
        }

        // Recessed bottom inner shadow groove
        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
            anchors.leftMargin: Math.min(root.radius, parent.width * 0.25)
            anchors.rightMargin: Math.min(root.radius, parent.width * 0.25)
            anchors.bottomMargin: 1
            height: 1
            color: "#55000000"
        }
    }

    // Absorb pointer & wheel events inside the open panel ONLY while open (interrupt-ui safe!)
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
