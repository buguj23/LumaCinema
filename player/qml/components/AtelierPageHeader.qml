import QtQuick

// LumaCinema v0.6 — Unified Full-Bleed Cinema Atelier Editorial Stage Header
// Aligns every secondary route (票夹 / 直播 / 媒体源 / 播放记录 / 收藏 / 设置)
// with 放映厅's edge-to-edge optical materiality, monospace archival metadata,
// bottom 4-stop feathering, and choreographed entrance motion.
Item {
    id: hdr
    width: parent ? parent.width : 960
    height: Math.max(182, 74 + leftBlock.implicitHeight + (bottomBarSlot.children.length > 0 ? (bottomBarSlot.implicitHeight + 18) : 28))
    clip: true

    property string eyebrow: "ATELIER"
    property string title: ""
    property string subtitle: ""
    property color accentTint: "#3a455a"
    property string backdropUrl: ""
    property real sidePadding: 28
    default property alias actions: actionsSlot.data
    property alias bottomContent: bottomBarSlot.data

    property bool entered: false
    Component.onCompleted: {
        if (Theme.reducedMotion) entered = true
        else enterTimer.start()
    }
    Timer {
        id: enterTimer
        interval: 16
        repeat: false
        onTriggered: hdr.entered = true
    }

    // 1. Edge-to-Edge Darkroom Stage Atmosphere
    Rectangle {
        anchors.fill: parent
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0.0; color: Qt.darker(hdr.accentTint, 3.6) }
            GradientStop { position: 0.52; color: Qt.darker(hdr.accentTint, 2.7) }
            GradientStop { position: 1.0; color: "#0a0b0e" }
        }
    }

    // Optional soft film-still atmospheric wash (e.g. latest favorite / watched still)
    Image {
        visible: hdr.backdropUrl.length > 0
        anchors.fill: parent
        source: hdr.backdropUrl
        sourceSize.width: 960
        fillMode: Image.PreserveAspectCrop
        asynchronous: true
        cache: true
        smooth: true
        opacity: status === Image.Ready ? 0.28 : 0.0
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 480; easing.type: Easing.OutQuint } }
    }

    // Optical left-to-right readability scrim
    Rectangle {
        anchors.fill: parent
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0.0;  color: Qt.rgba(0.035, 0.039, 0.047, 0.88) }
            GradientStop { position: 0.55; color: Qt.rgba(0.035, 0.039, 0.047, 0.56) }
            GradientStop { position: 1.0;  color: Qt.rgba(0.035, 0.039, 0.047, 0.32) }
        }
    }

    // Subtle projector-lens ambient glow ellipse in top-left
    Rectangle {
        x: -120; y: -110
        width: 480; height: 260; radius: 130
        color: hdr.accentTint
        opacity: 0.14
    }

    // 4-stop optical bottom feather seamlessly melting into Theme.bgCanvas
    Rectangle {
        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
        height: Math.round(parent.height * 0.56)
        gradient: Gradient {
            GradientStop { position: 0.0;  color: "#00090a0c" }
            GradientStop { position: 0.45; color: "#58090a0c" }
            GradientStop { position: 0.85; color: Theme.darkMode ? "#e6090a0c" : "#dc090a0c" }
            GradientStop { position: 1.0;  color: Theme.darkMode ? "#ff090a0c" : "#f2090a0c" }
        }
    }

    // Crisp hairline edge in Light Ivory mode
    Rectangle {
        visible: !Theme.darkMode
        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
        height: 1; color: "#28090a0c"
    }

    // 2. Editorial Typography Block (Left) + Restrained Actions (Right)
    Item {
        id: headerRow
        anchors.left: parent.left; anchors.right: parent.right
        anchors.top: parent.top
        anchors.leftMargin: hdr.sidePadding; anchors.rightMargin: hdr.sidePadding
        anchors.topMargin: 70
        height: Math.max(leftBlock.implicitHeight, actionsSlot.implicitHeight)

        Column {
            id: leftBlock
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            width: Math.max(220, parent.width - actionsSlot.implicitWidth - (actionsSlot.implicitWidth > 0 ? 24 : 0))
            spacing: 6

            // Monospace Archival Eyebrow
            Text {
                text: hdr.eyebrow
                color: "#c8a96e"
                font.family: Theme.fontMono
                font.pixelSize: 10
                font.weight: Font.DemiBold
                font.letterSpacing: 1.8
                opacity: hdr.entered ? 0.92 : 0.0
                transform: Translate {
                    y: hdr.entered ? 0 : 8
                    Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 300; easing.type: Easing.OutExpo } }
                }
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 260; easing.type: Easing.OutCubic } }
            }

            // Bold Cinema Display Title
            Text {
                width: parent.width
                text: hdr.title
                color: "#f7f6f2"
                font.family: Theme.fontSans
                font.pixelSize: 30
                font.weight: Font.Bold
                font.letterSpacing: -0.6
                elide: Text.ElideRight
                opacity: hdr.entered ? 1.0 : 0.0
                transform: Translate {
                    y: hdr.entered ? 0 : 12
                    Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 360; easing.type: Easing.OutExpo } }
                }
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 320; easing.type: Easing.OutCubic } }
            }

            // Tabular-Mono Optical Spec Ruler Subtitle
            Text {
                visible: hdr.subtitle.length > 0
                width: parent.width
                text: hdr.subtitle
                color: "#b9c0cc"
                font.family: Theme.fontMono
                font.pixelSize: 11
                elide: Text.ElideRight
                opacity: hdr.entered ? 1.0 : 0.0
                transform: Translate {
                    y: hdr.entered ? 0 : 10
                    Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 400; easing.type: Easing.OutExpo } }
                }
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 360; easing.type: Easing.OutCubic } }
            }
        }

        Row {
            id: actionsSlot
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            spacing: 8
            opacity: hdr.entered ? 1.0 : 0.0
            transform: Translate {
                y: hdr.entered ? 0 : 8
                Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 380; easing.type: Easing.OutExpo } }
            }
            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 340; easing.type: Easing.OutCubic } }
        }
    }

    // 3. Optional Bottom Strip Slot (e.g. Segmented Switcher / Category Jump Pills)
    Row {
        id: bottomBarSlot
        anchors.left: parent.left; anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.leftMargin: hdr.sidePadding; anchors.rightMargin: hdr.sidePadding
        anchors.bottomMargin: 14
        spacing: 10
        opacity: hdr.entered ? 1.0 : 0.0
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 400; easing.type: Easing.OutCubic } }
    }
}
