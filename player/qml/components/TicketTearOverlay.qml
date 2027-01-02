pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// LumaCinema v0.6 — Tactile Drag-to-Tear End-Credits Cinema Ticket Ritual
// - Peeks quietly from the right edge during end credits (>=90% runtime)
// - Drag the detachable stub across the perforation seam (1:1 pointer tracking) OR click to tear
// - Spring-damped stub detachment + ±3° archival red cinema ink stamp ("ADMITTED")
Item {
    id: tearRoot
    property bool active: false
    property string filmTitle: ""
    property string specsLine: ""
    signal tearCompleted()
    signal dismissed()

    property real tearProgress: 0.0   // 0..1 across perforation seam
    property bool torn: false
    property bool dragging: false
    property real dragStartX: 0.0
    property real stampAngle: -2.6

    width: 312
    height: 112
    visible: active || opacity > 0.01
    enabled: active
    opacity: active ? 1.0 : 0.0
    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 320; easing.type: Easing.OutQuint } }

    onActiveChanged: {
        if (active) {
            torn = false
            tearProgress = 0.0
            dragging = false
            stampAngle = -3.0 + (Math.random() * 6.0)
        }
    }

    function completeTear() {
        if (torn) return
        torn = true
        tearProgress = 1.0
        tearDelayTimer.restart()
    }

    Timer {
        id: tearDelayTimer
        interval: Theme.reducedMotion ? 120 : 620
        repeat: false
        onTriggered: tearRoot.tearCompleted()
    }

    // Slide-in peek from right edge; glides fully in on hover or drag
    Item {
        id: ticketCarrier
        anchors.fill: parent
        readonly property real targetOffsetX: tearRoot.active ? ((cardHover.hovered || tearRoot.dragging || tearRoot.torn) ? 0 : 78) : 340
        transform: Translate {
            x: ticketCarrier.targetOffsetX
            Behavior on x {
                enabled: !Theme.reducedMotion
                NumberAnimation { duration: Theme.durDrawerEnter; easing.type: Theme.easeOutEmphasized }
            }
        }

        HoverHandler { id: cardHover }

        // =====================================================================
        // LEFT MAIN TICKET BODY (stays anchored, receives the red ink stamp!)
        // =====================================================================
        Rectangle {
            id: mainBody
            x: 0; y: 0
            width: 214; height: parent.height
            radius: 10
            color: "#f2111319"
            border.width: 1
            border.color: tearRoot.torn ? "#e6c27a" : "#66d4b375"
            clip: true

            // Iridescent gold foil subtle shimmer via QSB shader
            ShaderEffect {
                anchors.fill: parent; anchors.margins: 1
                visible: !Theme.reducedMotion
                property real materialMode: 0.0
                property real tiltX: tearRoot.tearProgress * 0.85
                property real tiltY: -0.2
                property real hoverAmt: (cardHover.hovered || tearRoot.dragging) ? 0.9 : 0.35
                property real pressWipe: 0.0
                property real photoFlash: 0.0
                property vector2d cardSize: Qt.vector2d(width, height)
                property color accentColor: "#d99a26"
                fragmentShader: "qrc:/luma/ticket_material.frag.qsb"
            }

            // Dismiss small X top-left
            Rectangle {
                z: 10
                anchors.top: parent.top; anchors.left: parent.left; anchors.margins: 6
                width: 18; height: 18; radius: 9
                color: dismissMa.containsMouse ? "#44ffffff" : "#18ffffff"
                VectorIcon { anchors.centerIn: parent; name: "close"; size: 9; color: "#cfd5e2" }
                MouseArea {
                    id: dismissMa
                    anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                    onClicked: tearRoot.dismissed()
                }
            }

            Column {
                anchors.left: parent.left; anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                anchors.leftMargin: 16; anchors.rightMargin: 14
                spacing: 5

                Text {
                    text: "片尾观影留念"
                    color: "#e6c27a"
                    font.family: Theme.fontSans; font.pixelSize: 10; font.weight: Font.DemiBold
                }
                Text {
                    width: parent.width
                    text: tearRoot.filmTitle || "LumaCinema"
                    color: "#f7f6f2"
                    font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.DemiBold
                    elide: Text.ElideRight
                }
                Text {
                    width: parent.width
                    text: tearRoot.specsLine || "LumaCinema Atelier"
                    color: "#9aa2b1"
                    font.family: Theme.fontMono; font.pixelSize: 9
                    elide: Text.ElideRight
                }
                Text {
                    text: tearRoot.torn ? "✓ 票根已撕下 · 正在入册" : "← 拖动右侧副券撕下入册"
                    color: tearRoot.torn ? "#4ade80" : "#d4b375"
                    font.family: Theme.fontSans; font.pixelSize: 10; font.weight: Font.Medium
                }
            }

            // Archival Red Ink Stamp ("ADMITTED") stamped cleanly at ±3° when torn!
            Rectangle {
                id: inkStamp
                z: 12
                anchors.right: parent.right; anchors.bottom: parent.bottom
                anchors.rightMargin: 10; anchors.bottomMargin: 10
                width: 78; height: 26; radius: 4
                color: "#22b91c1c"
                border.width: 1.5; border.color: "#e0ef4444"
                rotation: tearRoot.stampAngle
                opacity: tearRoot.torn ? 0.94 : 0.0
                scale: tearRoot.torn ? 1.0 : 1.75
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFeedbackSlow; easing.type: Theme.easeOutEmphasized } }

                Text {
                    anchors.centerIn: parent
                    text: "已入册"
                    color: "#f87171"
                    font.family: Theme.fontSans; font.pixelSize: 11; font.weight: Font.Bold; font.letterSpacing: 1.2
                }
            }
        }

        // =====================================================================
        // PERFORATION TEAR SEAM (glows and parts proportionally to tearProgress)
        // =====================================================================
        Column {
            x: 214
            y: 8
            width: 6
            height: parent.height - 16
            spacing: 4
            z: 8
            opacity: tearRoot.torn ? 0.15 : 0.95
            Repeater {
                model: 12
                Rectangle {
                    required property int index
                    readonly property bool broken: (index / 12.0) < tearRoot.tearProgress
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: broken ? 1 : 2
                    height: 4
                    radius: 1
                    color: broken ? "#33e6c27a" : "#cce6c27a"
                }
            }
        }

        // =====================================================================
        // RIGHT DETACHABLE STUB (1:1 drag tracking + spring detach physics)
        // =====================================================================
        Rectangle {
            id: tearStub
            z: 9
            x: 218
            y: 0
            width: 88
            height: parent.height
            radius: 10
            color: "#f5161922"
            border.width: 1
            border.color: stubMa.containsMouse || tearRoot.dragging ? "#f3d285" : "#66d4b375"
            opacity: tearRoot.torn ? 0.0 : 1.0
            rotation: tearRoot.torn ? 18 : tearRoot.tearProgress * 9.5

            readonly property real detachOffsetX: tearRoot.torn ? 56 : tearRoot.tearProgress * 32
            readonly property real detachOffsetY: tearRoot.torn ? 36 : tearRoot.tearProgress * 10
            transform: Translate {
                x: tearStub.detachOffsetX
                y: tearStub.detachOffsetY
                Behavior on x { enabled: !tearRoot.dragging && !Theme.reducedMotion; NumberAnimation { duration: tearRoot.torn ? Theme.durRoute : Theme.durDrawerExit; easing.type: Theme.easeOutEmphasized } }
                Behavior on y { enabled: !tearRoot.dragging && !Theme.reducedMotion; NumberAnimation { duration: tearRoot.torn ? Theme.durRoute : Theme.durDrawerExit; easing.type: Theme.easeOut } }
            }
            Behavior on rotation { enabled: !tearRoot.dragging && !Theme.reducedMotion; NumberAnimation { duration: Theme.durDrawerEnter; easing.type: Theme.easeOut } }
            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durDrawerEnter; easing.type: Theme.easeOut } }

            // Semi-circular perforation cutouts along the left tear seam
            Rectangle { x: -5; y: -5; width: 10; height: 10; radius: 5; color: "#08090c" }
            Rectangle { x: -5; y: parent.height - 5; width: 10; height: 10; radius: 5; color: "#08090c" }

            Column {
                anchors.centerIn: parent
                spacing: 6
                VectorIcon {
                    anchors.horizontalCenter: parent.horizontalCenter
                    name: "ticket"; size: 20; color: "#f3d285"
                }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: "撕下票根"
                    color: "#f5f4f0"
                    font.family: Theme.fontSans; font.pixelSize: 11; font.weight: Font.DemiBold
                }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: "向右拖动 ›"
                    color: "#b89f68"
                    font.family: Theme.fontSans; font.pixelSize: 9
                }
            }

            MouseArea {
                id: stubMa
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: tearRoot.dragging ? Qt.ClosedHandCursor : Qt.OpenHandCursor
                preventStealing: true
                onPressed: function(m) {
                    if (tearRoot.torn) return
                    tearRoot.dragging = true
                    tearRoot.dragStartX = m.x
                }
                onPositionChanged: function(m) {
                    if (!tearRoot.dragging || tearRoot.torn) return
                    var dx = Math.max(0, m.x - tearRoot.dragStartX)
                    tearRoot.tearProgress = Math.max(0.0, Math.min(1.0, dx / 62.0))
                    if (tearRoot.tearProgress >= 0.72) {
                        tearRoot.dragging = false
                        tearRoot.completeTear()
                    }
                }
                onReleased: {
                    if (!tearRoot.dragging || tearRoot.torn) return
                    tearRoot.dragging = false
                    if (tearRoot.tearProgress >= 0.55) {
                        tearRoot.completeTear()
                    } else if (tearRoot.tearProgress < 0.08) {
                        // Direct click also cleanly triggers the tear ritual!
                        tearRoot.completeTear()
                    } else {
                        // Spring back to intact seam
                        tearRoot.tearProgress = 0.0
                    }
                }
            }
        }
    }
}
