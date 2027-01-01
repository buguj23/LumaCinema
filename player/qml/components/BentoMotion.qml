pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Reusable GPU-composited Bento motion wrapper (opacity + scale + Translate only).
// - Starts entrance from opacity: 0 and scale in [0.94, 0.97] with a short Translate settle.
// - Never animates CPU layout properties (x, y, width, height, anchors) or scale(0).
// - Automatically honors Theme.reducedMotion.
Item {
    id: motionRoot

    // Controls entrance/exit state.
    property bool active: true
    // When true, plays a one-shot entrance settle from opacity 0 / enterScale on mount.
    property bool animateOnMount: false
    // Optional hover/press micro-interaction states.
    property bool hovered: false
    property bool pressed: false
    // Optional Bento list/grid stagger index (-1 disables stagger).
    property int staggerIndex: -1

    // Standardized GPU transform parameters (enterScale clamped to [0.94, 0.97]).
    property real enterScale: Theme.bentoEnterScale
    property real hoverScale: 1.0
    property real pressScale: 0.98
    property real enterOffsetX: 0
    property real enterOffsetY: 8
    property real hoverOffsetY: 0

    // Timing & curves (respect Theme.reducedMotion automatically).
    property int enterDuration: Theme.durDrawerEnter
    property int exitDuration: Theme.durDrawerExit
    property int feedbackDuration: Theme.durFeedbackFast
    property int enterEasing: Theme.easeOutEmphasized
    property int exitEasing: Theme.easeOut

    // Optional automatic visibility management for overlays/pills.
    property bool manageVisible: false

    // Internal mount & stagger readiness state.
    property bool _mounted: !animateOnMount && staggerIndex < 0
    property bool _staggerReady: staggerIndex <= 0 || Theme.reducedMotion

    readonly property real safeEnterScale: Math.max(0.94, Math.min(0.97, enterScale))
    readonly property bool shown: active && (Theme.reducedMotion || (_mounted && _staggerReady))

    visible: manageVisible ? (opacity > 0.01 || active) : true
    opacity: shown ? 1.0 : 0.0
    scale: {
        if (Theme.reducedMotion) return 1.0
        if (!shown) return safeEnterScale
        if (pressed) return Math.max(0.92, pressScale)
        if (hovered) return hoverScale
        return 1.0
    }

    transform: Translate {
        id: motionTx
        x: (Theme.reducedMotion || motionRoot.shown) ? 0 : motionRoot.enterOffsetX
        y: Theme.reducedMotion
           ? 0
           : (motionRoot.shown
              ? (motionRoot.hovered ? motionRoot.hoverOffsetY : 0)
              : motionRoot.enterOffsetY)

        Behavior on x {
            enabled: !Theme.reducedMotion
            NumberAnimation {
                duration: motionRoot.shown ? motionRoot.enterDuration : motionRoot.exitDuration
                easing.type: motionRoot.shown ? motionRoot.enterEasing : motionRoot.exitEasing
            }
        }
        Behavior on y {
            enabled: !Theme.reducedMotion
            NumberAnimation {
                duration: motionRoot.shown
                          ? (motionRoot.hovered ? motionRoot.feedbackDuration : motionRoot.enterDuration)
                          : motionRoot.exitDuration
                easing.type: motionRoot.shown ? motionRoot.enterEasing : motionRoot.exitEasing
            }
        }
    }

    Behavior on opacity {
        enabled: !Theme.reducedMotion
        NumberAnimation {
            duration: motionRoot.shown ? motionRoot.enterDuration : motionRoot.exitDuration
            easing.type: motionRoot.exitEasing
        }
    }

    Behavior on scale {
        enabled: !Theme.reducedMotion
        NumberAnimation {
            duration: motionRoot.pressed
                      ? Theme.durPress
                      : (motionRoot.hovered ? motionRoot.feedbackDuration : (motionRoot.shown ? motionRoot.enterDuration : motionRoot.exitDuration))
            easing.type: motionRoot.shown ? motionRoot.enterEasing : motionRoot.exitEasing
        }
    }

    Timer {
        id: staggerTimer
        interval: Math.max(1, Theme.staggerDelay(motionRoot.staggerIndex))
        repeat: false
        onTriggered: {
            motionRoot._mounted = true
            motionRoot._staggerReady = true
        }
    }

    Component.onCompleted: {
        if (Theme.reducedMotion) {
            _mounted = true
            _staggerReady = true
            return
        }
        if (staggerIndex > 0 && active) {
            _mounted = false
            _staggerReady = false
            staggerTimer.restart()
        } else if (animateOnMount || staggerIndex === 0) {
            _mounted = false
            _staggerReady = true
            Qt.callLater(function() {
                motionRoot._mounted = true
            })
        }
    }

    onActiveChanged: {
        if (!active) {
            staggerTimer.stop()
            return
        }
        if (Theme.reducedMotion) {
            _mounted = true
            _staggerReady = true
        } else if (staggerIndex > 0 && !_staggerReady) {
            staggerTimer.restart()
        } else {
            _mounted = true
            _staggerReady = true
        }
    }
}
