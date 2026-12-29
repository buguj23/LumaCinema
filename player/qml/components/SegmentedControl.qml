pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Tactile Gliding-Pill Segmented Control (OutQuint sliding indicator, soft pill elevation, warm-gold focus)
Rectangle {
    id: seg
    height: 34
    radius: Theme.radiusPill
    readonly property bool isInteractiveControl: true
    property bool onDarkSurface: true
    property var options: [] // [{ value: ..., label: "..." }]
    property var currentValue: null
    signal selected(var value)

    function selectStep(delta, moveFocus) {
        if (!options || options.length < 2) return
        var base = currentIndex >= 0 ? currentIndex : 0
        var next = (base + delta + options.length) % options.length
        selected(options[next].value)
        if (moveFocus && segRep.itemAt(next)) {
            segRep.itemAt(next).forceActiveFocus()
        }
    }

    Keys.onLeftPressed: function(event) { selectStep(-1, false); event.accepted = true }
    Keys.onRightPressed: function(event) { selectStep(1, false); event.accepted = true }
    Keys.onSpacePressed: function(event) { selectStep(1, false); event.accepted = true }
    Keys.onReturnPressed: function(event) { event.accepted = true }
    Keys.onEnterPressed: function(event) { event.accepted = true }

    readonly property int currentIndex: {
        for (let i = 0; i < options.length; ++i) {
            if (options[i].value === currentValue) return i
        }
        return -1
    }
    readonly property real itemWidth: (width - 8) / Math.max(1, options.length)

    color: onDarkSurface ? "#1effffff" : Theme.bgSunken
    border.width: 1
    border.color: onDarkSurface ? "#1affffff" : Theme.borderSubtle

    // Soft contact shadow beneath the active capsule (gives physical separation from track)
    Rectangle {
        visible: seg.currentIndex >= 0
        x: activePill.x
        y: activePill.y + 2
        width: activePill.width
        height: activePill.height
        radius: Theme.radiusPill
        color: seg.onDarkSurface ? "#40000000" : "#1f141210"
        border.width: 0
        Behavior on x { enabled: !Theme.reducedMotion; NumberAnimation { duration: 210; easing.type: Easing.OutQuint } }
        Behavior on width { enabled: !Theme.reducedMotion; NumberAnimation { duration: 210; easing.type: Easing.OutQuint } }
    }

    // Smoothly gliding active capsule indicator
    Rectangle {
        id: activePill
        visible: seg.currentIndex >= 0
        x: 4 + seg.currentIndex * seg.itemWidth
        y: 4
        width: Math.max(0, seg.itemWidth)
        height: Math.max(0, seg.height - 8)
        radius: Theme.radiusPill
        color: seg.onDarkSurface ? "#2e2a25" : (Theme.darkMode ? "#2c2823" : "#ffffff")
        border.width: 1
        border.color: seg.onDarkSurface ? "#4ac5a16b" : Theme.borderSubtle

        Behavior on x {
            enabled: !Theme.reducedMotion
            NumberAnimation { duration: 210; easing.type: Easing.OutQuint }
        }
        Behavior on width {
            enabled: !Theme.reducedMotion
            NumberAnimation { duration: 210; easing.type: Easing.OutQuint }
        }

        // Subtle 1px top specular catch-light
        Rectangle {
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.leftMargin: 12; anchors.rightMargin: 12; anchors.topMargin: 1
            height: 1; radius: 0.5
            color: seg.onDarkSurface ? "#40ffffff" : "#b3ffffff"
        }
    }

    Row {
        anchors.fill: parent
        anchors.margins: 4

        Repeater {
            id: segRep
            model: seg.options

            Item {
                id: segOpt
                required property var modelData
                required property int index
                readonly property bool isInteractiveControl: true
                readonly property bool isCurrent: seg.currentValue === modelData.value
                width: seg.itemWidth
                height: parent.height
                activeFocusOnTab: true
                Accessible.role: Accessible.RadioButton
                Accessible.name: modelData.label || ""
                Keys.onReturnPressed: function(event) { seg.selected(modelData.value); event.accepted = true }
                Keys.onEnterPressed: function(event) { seg.selected(modelData.value); event.accepted = true }
                Keys.onSpacePressed: function(event) { seg.selected(modelData.value); event.accepted = true }
                Keys.onLeftPressed: function(event) {
                    if (seg.options.length > 1) {
                        const prev = (segOpt.index - 1 + seg.options.length) % seg.options.length
                        seg.selected(seg.options[prev].value)
                        if (segRep.itemAt(prev)) segRep.itemAt(prev).forceActiveFocus()
                        event.accepted = true
                    }
                }
                Keys.onRightPressed: function(event) {
                    if (seg.options.length > 1) {
                        const next = (segOpt.index + 1) % seg.options.length
                        seg.selected(seg.options[next].value)
                        if (segRep.itemAt(next)) segRep.itemAt(next).forceActiveFocus()
                        event.accepted = true
                    }
                }

                Rectangle {
                    anchors.fill: parent
                    anchors.margins: 1
                    radius: Theme.radiusPill
                    color: (!segOpt.isCurrent && ma.containsMouse)
                           ? (seg.onDarkSurface ? "#14ffffff" : Theme.bgControl)
                           : "transparent"
                    border.width: segOpt.activeFocus ? 1.5 : 0
                    border.color: Theme.uiAccent
                    Behavior on color { ColorAnimation { duration: Theme.durFast } }
                }

                Text {
                    anchors.centerIn: parent
                    width: Math.max(8, parent.width - 14)
                    horizontalAlignment: Text.AlignHCenter
                    elide: Text.ElideRight
                    text: segOpt.modelData.label
                    scale: (ma.pressed && !Theme.reducedMotion) ? 0.96 : 1.0
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
                    color: {
                        if (seg.onDarkSurface) return segOpt.isCurrent ? Theme.uiAccent : (ma.containsMouse ? "#eef2f8" : "#c4cbd8")
                        return segOpt.isCurrent ? Theme.ink1 : (ma.containsMouse ? Theme.ink1 : Theme.ink2)
                    }
                    font.family: Theme.fontSans
                    font.pixelSize: 12
                    font.weight: segOpt.isCurrent ? Font.DemiBold : Font.Normal
                }

                MouseArea {
                    id: ma
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: seg.selected(segOpt.modelData.value)
                }
            }
        }
    }
}
