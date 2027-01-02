pragma ComponentBehavior: Bound
import QtQuick

// Home Hero <-> Body scroll/snap controller supporting both discrete mouse wheel
// (angleDelta) and high-resolution Wayland/X11 touchpads (pixelDelta + ScrollPhase).
Item {
    id: ctrl
    visible: false
    width: 0
    height: 0

    property Flickable flickable: null
    property real bodySnapY: 660
    property bool reducedMotion: false
    property int snapDurationMs: 300
    property int freeScrollDurationMs: 150
    property real wheelNotchPx: 200
    property real touchpadGain: 1.2
    property real touchpadSnapThresholdPx: 10

    readonly property bool animating: scrollAnim.running
    readonly property real animTargetY: scrollAnim.to

    property double snapLockUntilMs: 0
    property double snapLockHardMaxMs: 0
    property double snapAnimEndMs: 0
    property double snapLastEventMs: 0
    property int snapLockDir: 0 // +1 = Hero->Body, -1 = Body->Hero
    property double bodyTopGuardUntilMs: 0
    property double bodyTopLastUpMs: 0
    property real touchSnapAccumY: 0
    property double touchSnapAccumMs: 0

    NumberAnimation {
        id: scrollAnim
        target: ctrl.flickable
        property: "contentY"
        duration: ctrl.snapDurationMs
        easing.type: Easing.OutQuint
    }

    function clampScrollY(v) {
        if (!flickable) return 0
        var minY = flickable.originY
        var maxY = minY + Math.max(0, flickable.contentHeight - flickable.height)
        return Math.max(minY, Math.min(v, maxY))
    }

    function resetGuards() {
        snapLockDir = 0
        snapLockUntilMs = 0
        snapLockHardMaxMs = 0
        snapAnimEndMs = 0
        snapLastEventMs = 0
        bodyTopGuardUntilMs = 0
        bodyTopLastUpMs = 0
        touchSnapAccumY = 0
        touchSnapAccumMs = 0
    }

    function snapTo(v, durMs) {
        if (!flickable) return
        var target = clampScrollY(v)
        var dur = durMs || snapDurationMs
        if (reducedMotion) {
            scrollAnim.stop()
            flickable.contentY = target
            return
        }
        if (scrollAnim.running && Math.abs(scrollAnim.to - target) < 0.5) return
        scrollAnim.stop()
        scrollAnim.from = flickable.contentY
        scrollAnim.to = target
        scrollAnim.duration = dur
        scrollAnim.easing.type = Easing.OutQuint
        scrollAnim.start()
    }

    function freeScrollTo(v) {
        if (!flickable) return
        var target = clampScrollY(v)
        if (reducedMotion) {
            scrollAnim.stop()
            flickable.contentY = target
            return
        }
        scrollAnim.stop()
        scrollAnim.from = flickable.contentY
        scrollAnim.to = target
        scrollAnim.duration = freeScrollDurationMs
        scrollAnim.easing.type = Easing.OutCubic
        scrollAnim.start()
    }

    function scrollToLibrary() {
        resetGuards()
        var minY = flickable ? flickable.originY : 0
        snapTo(minY + bodySnapY, snapDurationMs)
    }

    function scrollToHeroTop() {
        resetGuards()
        var minY = flickable ? flickable.originY : 0
        snapTo(minY, snapDurationMs)
    }

    // Returns true if the wheel event was handled vertically and should be accepted,
    // false for horizontal-dominant gestures that should pass through untouched.
    function handleWheel(px, py, ax, ay, phase, nowMs) {
        if (!flickable) return false
        var now = (nowMs !== undefined && nowMs > 0) ? nowMs : Date.now()
        var ph = (phase !== undefined) ? phase : Qt.NoScrollPhase

        if (ph === Qt.ScrollBegin) {
            touchSnapAccumY = 0
            touchSnapAccumMs = 0
            if (snapLockDir !== 0 && now >= snapAnimEndMs) {
                snapLockDir = 0
                snapLockUntilMs = 0
                snapLockHardMaxMs = 0
            }
            bodyTopGuardUntilMs = 0
            bodyTopLastUpMs = 0
        } else if (ph === Qt.ScrollEnd) {
            touchSnapAccumY = 0
            touchSnapAccumMs = 0
            if (Math.abs(py) < 0.5 && Math.abs(ay) < 0.5) return true
        }

        var absX = Math.abs(px) > 0 ? Math.abs(px) : Math.abs(ax)
        var absY = Math.abs(py) > 0 ? Math.abs(py) : Math.abs(ay)
        if (absX > absY * 1.2 && absX > 3) return false

        var hasPixel = Math.abs(py) > 0
        var isTouchpad = hasPixel || ph !== Qt.NoScrollPhase
        var rawY = hasPixel ? py : ay
        if (Math.abs(rawY) < 0.5) return true

        var goingDown = rawY < 0 // wheel down / two-finger upward swipe -> contentY increases
        var evDir = goingDown ? 1 : -1

        // Post-snap inertia guard: absorbs OS ScrollMomentum & phase-less touchpad coasting tails
        if (snapLockDir !== 0) {
            if (ph === Qt.ScrollMomentum && now < snapLockHardMaxMs) {
                snapLastEventMs = now
                return true
            }
            if (now < snapLockUntilMs) {
                if (isTouchpad && evDir === snapLockDir) snapLastEventMs = now
                return true
            }
            if (isTouchpad && evDir === snapLockDir && now < snapLockHardMaxMs && (now - snapLastEventMs) < 135) {
                snapLastEventMs = now
                return true
            }
            snapLockDir = 0
            snapLockUntilMs = 0
            snapLockHardMaxMs = 0
        }

        var minY = flickable.originY
        var bodyY = clampScrollY(minY + bodySnapY)
        if (bodyY - minY < 1) return true
        var curY = flickable.contentY

        if (goingDown) {
            bodyTopGuardUntilMs = 0
            bodyTopLastUpMs = 0
            if (curY < bodyY - 2) {
                if (ph === Qt.ScrollMomentum) return true
                if (isTouchpad) {
                    if (now - touchSnapAccumMs > 200 || touchSnapAccumY > 0) touchSnapAccumY = 0
                    touchSnapAccumY += (hasPixel ? py : (ay * 0.25))
                    touchSnapAccumMs = now
                    if (Math.abs(touchSnapAccumY) < touchpadSnapThresholdPx) return true
                }
                touchSnapAccumY = 0
                snapLockDir = 1
                snapAnimEndMs = now + snapDurationMs
                snapLockUntilMs = now + snapDurationMs + 120
                snapLockHardMaxMs = now + 1400
                snapLastEventMs = now
                snapTo(bodyY, snapDurationMs)
                return true
            }
            touchSnapAccumY = 0
            if (hasPixel) {
                scrollAnim.stop()
                flickable.contentY = clampScrollY(curY - py * touchpadGain)
            } else {
                var baseD = scrollAnim.running ? scrollAnim.to : curY
                var stepD = -(ay / 120.0) * wheelNotchPx
                freeScrollTo(baseD + stepD)
            }
            return true
        }

        // Going up (rawY > 0)
        var effectiveY = (!hasPixel && scrollAnim.running) ? scrollAnim.to : curY
        if (curY > bodyY + 2 && effectiveY > bodyY + 2) {
            touchSnapAccumY = 0
            if (hasPixel) {
                scrollAnim.stop()
                var nextY = curY - py * touchpadGain
                if (nextY <= bodyY) {
                    flickable.contentY = bodyY
                    bodyTopGuardUntilMs = now + 260
                    bodyTopLastUpMs = now
                } else {
                    flickable.contentY = clampScrollY(nextY)
                }
            } else {
                var stepU = -(ay / 120.0) * wheelNotchPx
                var targetU = effectiveY + stepU
                if (targetU <= bodyY) {
                    bodyTopGuardUntilMs = now + 260
                    bodyTopLastUpMs = now
                    freeScrollTo(bodyY)
                } else {
                    freeScrollTo(targetU)
                }
            }
            return true
        }

        if (curY <= minY + 1) return true

        // At top of body: absorb residual upward coasting so scrolling up settles cleanly at bodyY first
        if (curY >= bodyY - 2) {
            if (ph === Qt.ScrollMomentum) return true
            if (now < bodyTopGuardUntilMs) {
                if (isTouchpad) bodyTopLastUpMs = now
                return true
            }
            if (isTouchpad && bodyTopLastUpMs > 0 && (now - bodyTopLastUpMs) < 160) {
                bodyTopLastUpMs = now
                return true
            }
            bodyTopGuardUntilMs = 0
            bodyTopLastUpMs = 0
        }

        if (isTouchpad) {
            if (now - touchSnapAccumMs > 200 || touchSnapAccumY < 0) touchSnapAccumY = 0
            touchSnapAccumY += (hasPixel ? py : (ay * 0.25))
            touchSnapAccumMs = now
            if (Math.abs(touchSnapAccumY) < touchpadSnapThresholdPx) return true
        }
        touchSnapAccumY = 0
        snapLockDir = -1
        snapAnimEndMs = now + snapDurationMs
        snapLockUntilMs = now + snapDurationMs + 120
        snapLockHardMaxMs = now + 1400
        snapLastEventMs = now
        snapTo(minY, snapDurationMs)
        return true
    }
}
