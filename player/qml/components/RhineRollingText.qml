pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// LumaCinema v0.7 — 1:1 port of LBEILC/RhineLabUI's @kitlangton/rolling-number / rolling-text
// Direction-aware vertical slot-machine rolling transition (460ms, interruptible mid-flight, 0% idle CPU).
Item {
    id: roll
    clip: true

    property string text: ""
    property color color: "#e0e3dc"
    property string fontFamily: Theme.fontSans
    property int fontPixelSize: 16
    property int fontWeight: Font.Normal
    property real letterSpacing: 0
    property int durationMs: 460
    property int rollDirection: 1   // +1 = roll up (stepping down / forward), -1 = roll down (stepping up / back)
    property int elideMode: Text.ElideRight

    implicitWidth: Math.max(curText.implicitWidth, prevText.implicitWidth)
    implicitHeight: Math.max(Math.ceil(fontPixelSize * 1.32), curText.implicitHeight)

    property string _shownText: ""
    property string _outText: ""
    property real _progress: 1.0
    property int _activeDir: 1

    Component.onCompleted: {
        _shownText = text
        _outText = text
        _progress = 1.0
    }

    onTextChanged: {
        if (text === _shownText) return
        if (Theme.reducedMotion || !visible) {
            rollAnim.stop()
            _outText = text
            _shownText = text
            _progress = 1.0
            return
        }
        // Interruptible handoff: immediately freeze whatever is currently displayed as outgoing
        _outText = _shownText
        _shownText = text
        _activeDir = (rollDirection >= 0) ? 1 : -1
        rollAnim.stop()
        _progress = 0.0
        rollAnim.restart()
    }

    NumberAnimation {
        id: rollAnim
        target: roll
        property: "_progress"
        from: 0.0; to: 1.0
        duration: roll.durationMs
        easing.type: Theme.easeOutEmphasized
    }

    Text {
        id: prevText
        width: roll.width > 0 ? roll.width : implicitWidth
        text: roll._outText
        color: roll.color
        font.family: roll.fontFamily
        font.pixelSize: roll.fontPixelSize
        font.weight: roll.fontWeight
        font.letterSpacing: roll.letterSpacing
        elide: roll.elideMode
        visible: roll._progress < 0.999
        opacity: Math.max(0.0, 1.0 - roll._progress * 1.25)
        anchors.verticalCenter: parent.verticalCenter
        transform: Translate {
            y: -roll._activeDir * roll._progress * Math.max(12, roll.height * 0.92)
        }
    }

    Text {
        id: curText
        width: roll.width > 0 ? roll.width : implicitWidth
        text: roll._shownText
        color: roll.color
        font.family: roll.fontFamily
        font.pixelSize: roll.fontPixelSize
        font.weight: roll.fontWeight
        font.letterSpacing: roll.letterSpacing
        elide: roll.elideMode
        opacity: Math.min(1.0, 0.15 + roll._progress * 1.15)
        anchors.verticalCenter: parent.verticalCenter
        transform: Translate {
            y: roll._activeDir * (1.0 - roll._progress) * Math.max(12, roll.height * 0.92)
        }
    }
}
