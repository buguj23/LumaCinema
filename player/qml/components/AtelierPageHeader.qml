pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// LumaCinema v0.7 — Compact Full-Bleed Secondary Page Header
// Quiet darkroom surface that stays compact at 960x600 without decorative orbs
// or wide-tracked uppercase eyebrows.
Item {
    id: hdr
    width: parent ? parent.width : 960
    height: Math.max(132, 64 + Math.max(leftBlock.implicitHeight, actionsSlot.implicitHeight)
                     + (bottomBarSlot.children.length > 0 ? (bottomBarSlot.implicitHeight + 24) : 20))
    clip: true

    property string eyebrow: ""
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

    // Full-Bleed Atmospheric Header (seamless dynamic tonal surface in Dark & Light modes)
    Rectangle {
        anchors.fill: parent
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0.0; color: Theme.surfaceContainerLow }
            GradientStop { position: 0.6; color: Theme.surfaceContainerLow }
            GradientStop { position: 1.0; color: Theme.surface }
        }
    }

    // Subtle darkroom accent tint wash (fades cleanly into Theme.surface)
    Rectangle {
        anchors.fill: parent
        visible: Theme.darkMode
        opacity: 0.22
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0.0; color: Qt.darker(hdr.accentTint, 3.2) }
            GradientStop { position: 0.6; color: Qt.darker(hdr.accentTint, 4.0) }
            GradientStop { position: 1.0; color: "transparent" }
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
        opacity: status === Image.Ready ? (Theme.darkMode ? 0.24 : 0.09) : 0.0
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 420; easing.type: Easing.OutQuint } }
    }

    // Readability scrim
    Rectangle {
        anchors.fill: parent
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0.0;  color: Qt.rgba(Theme.surface.r, Theme.surface.g, Theme.surface.b, 0.90) }
            GradientStop { position: 0.55; color: Qt.rgba(Theme.surface.r, Theme.surface.g, Theme.surface.b, Theme.darkMode ? 0.62 : 0.68) }
            GradientStop { position: 1.0;  color: Qt.rgba(Theme.surface.r, Theme.surface.g, Theme.surface.b, Theme.darkMode ? 0.40 : 0.45) }
        }
    }

    // Soft bottom feather into dynamic Theme.surface canvas (zero seam)
    Rectangle {
        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
        height: Math.round(parent.height * 0.48)
        gradient: Gradient {
            GradientStop { position: 0.0;  color: Qt.rgba(Theme.surface.r, Theme.surface.g, Theme.surface.b, 0.0) }
            GradientStop { position: 0.50; color: Qt.rgba(Theme.surface.r, Theme.surface.g, Theme.surface.b, Theme.darkMode ? 0.35 : 0.40) }
            GradientStop { position: 0.88; color: Qt.rgba(Theme.surface.r, Theme.surface.g, Theme.surface.b, 0.90) }
            GradientStop { position: 1.0;  color: Theme.surface }
        }
    }

    // Crisp hairline edge in Light mode using dynamic outlineVariant
    Rectangle {
        visible: !Theme.darkMode
        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
        height: 1; color: Qt.rgba(Theme.outlineVariant.r, Theme.outlineVariant.g, Theme.outlineVariant.b, 0.45)
    }

    // 2. Title Block (Left) + Actions (Right)
    Item {
        id: headerRow
        anchors.left: parent.left; anchors.right: parent.right
        anchors.top: parent.top
        anchors.leftMargin: hdr.sidePadding; anchors.rightMargin: hdr.sidePadding
        anchors.topMargin: 64
        height: Math.max(leftBlock.implicitHeight, actionsSlot.implicitHeight)

        Column {
            id: leftBlock
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            width: Math.max(220, parent.width - actionsSlot.implicitWidth - (actionsSlot.implicitWidth > 0 ? 24 : 0))
            spacing: 4

            // Optional restrained context label (hidden when empty)
            Text {
                visible: hdr.eyebrow.length > 0
                width: parent.width
                text: hdr.eyebrow
                color: Theme.onSurfaceVariant
                font.family: Theme.fontSans
                font.pixelSize: 12
                font.weight: Font.Normal
                elide: Text.ElideRight
                opacity: hdr.entered ? 0.92 : 0.0
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutCubic } }
            }

            // Primary Page Title
            Text {
                width: parent.width
                text: hdr.title
                color: Theme.onSurface
                font.family: Theme.fontSans
                font.pixelSize: 24
                font.weight: Font.DemiBold
                font.letterSpacing: -0.2
                elide: Text.ElideRight
                opacity: hdr.entered ? 1.0 : 0.0
                transform: Translate {
                    y: hdr.entered ? 0 : 8
                    Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durDrawerEnter; easing.type: Theme.easeOutEmphasized } }
                }
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 260; easing.type: Easing.OutCubic } }
            }

            // Plain Contextual Subtitle
            Text {
                visible: hdr.subtitle.length > 0
                width: parent.width
                text: hdr.subtitle
                color: Theme.onSurfaceVariant
                font.family: Theme.fontSans
                font.pixelSize: 12
                elide: Text.ElideRight
                opacity: hdr.entered ? 1.0 : 0.0
                transform: Translate {
                    y: hdr.entered ? 0 : 6
                    Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durRoute; easing.type: Theme.easeOutEmphasized } }
                }
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 280; easing.type: Easing.OutCubic } }
            }
        }

        Row {
            id: actionsSlot
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            spacing: 8
            opacity: hdr.entered ? 1.0 : 0.0
            Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 260; easing.type: Easing.OutCubic } }
        }
    }

    // 3. Optional Bottom Strip Slot (e.g. Segmented Switcher / Search)
    Row {
        id: bottomBarSlot
        anchors.left: parent.left; anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.leftMargin: hdr.sidePadding; anchors.rightMargin: hdr.sidePadding
        anchors.bottomMargin: 12
        spacing: 8
        opacity: hdr.entered ? 1.0 : 0.0
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 300; easing.type: Easing.OutCubic } }
    }
}
