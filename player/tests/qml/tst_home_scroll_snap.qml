import QtQuick
import QtTest
import LumaCinema

Item {
    id: root
    width: 1280
    height: 800

    Item { id: host; anchors.fill: parent; visible: true }

    Component {
        id: harnessComp
        Item {
            id: harness
            width: 1280
            height: 800
            property alias flick: flickItem
            property alias ctrl: scrollCtrl
            readonly property bool heroDominant: flickItem.contentY < scrollCtrl.bodySnapY * 0.45

            Flickable {
                id: flickItem
                anchors.fill: parent
                contentWidth: width
                contentHeight: 2600
                boundsBehavior: Flickable.StopAtBounds
            }

            HomeScrollController {
                id: scrollCtrl
                flickable: flickItem
                bodySnapY: 800
                reducedMotion: true
            }
        }
    }

    TestCase {
        id: tc
        name: "HomeScrollSnap"
        when: windowShown

        function test_mouse_wheel_snap_and_burst_lock() {
            const h = createTemporaryObject(harnessComp, host)
            verify(h !== null)
            compare(h.flick.contentY, 0)
            compare(h.heroDominant, true)

            // 1 notch down on Hero -> snaps cleanly to bodySnapY
            compare(h.ctrl.handleWheel(0, 0, 0, -120, Qt.NoScrollPhase, 1000), true)
            compare(h.flick.contentY, 800)
            compare(h.heroDominant, false)

            // 5 rapid follow-up notches inside lock window -> zero overshoot
            for (let i = 1; i <= 5; ++i) {
                h.ctrl.handleWheel(0, 0, 0, -120, Qt.NoScrollPhase, 1000 + i * 50)
            }
            compare(h.flick.contentY, 800)

            // After lock window expires (>420ms), mouse wheel down scrolls body freely
            h.ctrl.handleWheel(0, 0, 0, -120, Qt.NoScrollPhase, 1500)
            compare(h.flick.contentY, 1000)

            // Scroll up from body -> clamps cleanly at bodySnapY first instead of yanking to Hero
            h.ctrl.handleWheel(0, 0, 0, 120, Qt.NoScrollPhase, 1600)
            compare(h.flick.contentY, 800)

            // Immediate follow-up notch up during body-top guard stays parked at bodySnapY
            h.ctrl.handleWheel(0, 0, 0, 120, Qt.NoScrollPhase, 1700)
            compare(h.flick.contentY, 800)

            // Deliberate notch up after guard expires -> snaps back to Hero (0)
            h.ctrl.handleWheel(0, 0, 0, 120, Qt.NoScrollPhase, 1950)
            compare(h.flick.contentY, 0)
            compare(h.heroDominant, true)
        }

        function test_touchpad_pixel_delta_inertia_and_horizontal_guard() {
            const h = createTemporaryObject(harnessComp, host)
            verify(h !== null)

            // Horizontal two-finger swipe with tiny vertical drift -> ignored (returns false, no snap)
            compare(h.ctrl.handleWheel(-28, -2, -28, -2, Qt.ScrollUpdate, 2000), false)
            compare(h.flick.contentY, 0)

            // Tiny 2px finger brush -> does not misfire Hero snap
            compare(h.ctrl.handleWheel(0, -2, 0, -2, Qt.ScrollBegin, 2100), true)
            compare(h.flick.contentY, 0)

            // Deliberate two-finger upward swipe (>=10px cumulative) -> snaps to bodySnapY
            h.ctrl.handleWheel(0, -5, 0, -5, Qt.ScrollUpdate, 2108)
            compare(h.flick.contentY, 0) // cumulative -7 < 10
            h.ctrl.handleWheel(0, -6, 0, -6, Qt.ScrollUpdate, 2116)
            compare(h.flick.contentY, 800) // cumulative -13 >= 10 -> snapped!

            // Long Wayland libinput kinetic inertia tail (900ms of ScrollMomentum) -> zero overshoot!
            for (let t = 2130; t <= 3000; t += 16) {
                h.ctrl.handleWheel(0, -8, 0, -8, Qt.ScrollMomentum, t)
            }
            compare(h.flick.contentY, 800)

            // Phase-less rapid coasting tail on X11/XWayland (<135ms gaps) -> also absorbed!
            const h2 = createTemporaryObject(harnessComp, host)
            h2.ctrl.handleWheel(0, -14, 0, -14, Qt.NoScrollPhase, 4000)
            compare(h2.flick.contentY, 800)
            for (let t = 4050; t <= 4900; t += 40) {
                h2.ctrl.handleWheel(0, -9, 0, -9, Qt.NoScrollPhase, t)
            }
            compare(h2.flick.contentY, 800)

            // Fresh finger gesture (ScrollBegin) right after snap animation finishes (350ms) -> unlocks immediately & tracks 1:1
            const h3 = createTemporaryObject(harnessComp, host)
            h3.ctrl.handleWheel(0, -14, 0, -14, Qt.ScrollBegin, 5000)
            compare(h3.flick.contentY, 800)
            h3.ctrl.handleWheel(0, -20, 0, -20, Qt.ScrollBegin, 5350)
            compare(Math.round(h3.flick.contentY), Math.round(800 + 20 * h3.ctrl.touchpadGain))
            compare(h3.ctrl.animating, false) // 1:1 direct tracking, zero animation lag!
        }

        function test_touchpad_body_upward_clamp_then_hero_return() {
            const h = createTemporaryObject(harnessComp, host)
            verify(h !== null)
            h.flick.contentY = 1100

            // Fast upward two-finger scroll inside body -> clamps at bodySnapY (800), never yanks to Hero mid-swipe
            for (let i = 0; i < 15; ++i) {
                h.ctrl.handleWheel(0, 30, 0, 30, Qt.ScrollUpdate, 6000 + i * 16)
            }
            compare(h.flick.contentY, 800)

            // Momentum tail after hitting bodySnapY stays parked at 800
            for (let i = 0; i < 10; ++i) {
                h.ctrl.handleWheel(0, 15, 0, 15, Qt.ScrollMomentum, 6260 + i * 16)
            }
            compare(h.flick.contentY, 800)

            // New deliberate two-finger downward gesture at bodySnapY -> snaps cleanly back to Hero (0)
            h.ctrl.handleWheel(0, 12, 0, 12, Qt.ScrollBegin, 6500)
            compare(h.flick.contentY, 0)
        }

        function test_animated_mode_targets_and_snap_smoothness() {
            const h = createTemporaryObject(harnessComp, host)
            verify(h !== null)
            h.ctrl.reducedMotion = false

            h.ctrl.handleWheel(0, 0, 0, -120, Qt.NoScrollPhase, 8000)
            compare(h.ctrl.animating, true)
            compare(h.ctrl.animTargetY, 800)
            tryCompare(h.flick, "contentY", 800, 1000)
            compare(h.heroDominant, false)

            // Return to Hero via touchpad swipe after lock expires
            h.ctrl.handleWheel(0, 14, 0, 14, Qt.ScrollBegin, 8500)
            compare(h.ctrl.animating, true)
            compare(h.ctrl.animTargetY, 0)
            tryCompare(h.flick, "contentY", 0, 1000)
            compare(h.heroDominant, true)
        }
    }
}
