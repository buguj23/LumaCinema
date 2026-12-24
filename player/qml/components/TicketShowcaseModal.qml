import QtQuick

// Collector Cinema Ticket Showcase Overlay (click any ticket in TicketWalletView):
// - Physical 3D perspective tilt + dynamic foil specular sweep on pointer hover (disabled under reducedMotion)
// - Widescreen HD Movie Still banner + Enlarged 12-Point Movie Barcode + 2x Clean PNG Export & Replay
Item {
    id: showcase
    anchors.fill: parent
    z: 70
    opacity: open ? 1.0 : 0.0
    visible: opacity > 0.01
    enabled: open
    Accessible.role: Accessible.Dialog
    Accessible.name: activeData.title ? ("观影票根：" + activeData.title) : "观影票根展示"
    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: showcase.open ? Theme.durBase : Theme.durFast; easing.type: Easing.OutQuint } }

    property bool open: false
    property var ticketData: ({})
    property int serialIndex: 1
    property string themeStyle: "classic"
    property bool exportingClean: false
    property string pendingExportAction: ""
    property real tiltNormX: 0.0 // -1..+1
    property real tiltNormY: 0.0 // -1..+1
    property bool cardHovered: false

    signal playRequested(string path, string title, int sourceId)

    readonly property var activeData: ticketData || ({})
    readonly property var barcodeList: activeData.barcode || []
    readonly property string stillUrl: (activeData.stillPath && activeData.stillPath.length > 0) ? ("file://" + activeData.stillPath) : ""
    readonly property bool hasPlayablePath: !!(activeData.path && activeData.path.length > 0)
    readonly property bool isSwiss: themeStyle === "swiss"
    readonly property bool isFilm: themeStyle === "film"
    readonly property color cardBg: isSwiss ? "#f8f6f1" : (isFilm ? "#0c1220" : "#141720")
    readonly property color cardBorder: isSwiss ? "#d8d3c8" : (isFilm ? "#55f59e0b" : "#55e6c27a")
    readonly property color titleColor: isSwiss ? "#14161b" : "#f5f7fb"
    readonly property color bodyColor: isSwiss ? "#3c414d" : "#d4dae6"
    readonly property color mutedColor: isSwiss ? "#757b88" : "#959eb0"
    readonly property color badgeBg: isSwiss ? "#e6ffffff" : (isFilm ? "#cc1c1408" : "#cc141720")
    readonly property color badgeFg: isSwiss ? "#be123c" : (isFilm ? "#fbbf24" : "#f3d285")
    readonly property color starColor: isSwiss ? "#d97706" : (isFilm ? "#f59e0b" : "#f3d285")
    readonly property color perfColor: isSwiss ? "#c6c0b4" : (isFilm ? "#66f59e0b" : "#55e6c27a")

    function present(data, serial) {
        ticketData = data || ({})
        serialIndex = serial || 1
        tiltNormX = 0.0
        tiltNormY = 0.0
        cardHovered = false
        open = true
    }

    function dismiss() {
        open = false
        tiltNormX = 0.0
        tiltNormY = 0.0
        cardHovered = false
    }

    function triggerCleanCapture(action) {
        exportingClean = true
        pendingExportAction = action
        tiltNormX = 0.0
        tiltNormY = 0.0
        captureDelay.restart()
        captureSafetyTimer.restart()
    }

    Timer {
        id: captureDelay
        interval: 40
        repeat: false
        onTriggered: {
            if (showcase.pendingExportAction === "copy") {
                desktop.copyItemImage(showcaseTicketSurface)
            } else if (showcase.pendingExportAction === "png") {
                desktop.exportItemToPng(showcaseTicketSurface, showcase.activeData.title || "ticket", false)
            }
            showcase.pendingExportAction = ""
        }
    }

    Timer {
        id: captureSafetyTimer
        interval: 1500
        repeat: false
        onTriggered: showcase.exportingClean = false
    }

    Connections {
        target: desktop
        function onItemGrabFinished() {
            if (showcase.exportingClean) {
                captureSafetyTimer.stop()
                showcase.exportingClean = false
            }
        }
    }

    // Dimmed cinema backdrop
    Rectangle {
        anchors.fill: parent
        color: Theme.darkMode ? "#d8050609" : "#aa0b0d14"
        MouseArea {
            anchors.fill: parent
            enabled: showcase.open
            onClicked: showcase.dismiss()
        }
    }

    // Centered Showcase Stage (Ticket + Action Dock carried as one choreographed unit)
    Column {
        id: stageCol
        anchors.centerIn: parent
        width: Math.min(540, parent.width - 56)
        spacing: 16
        scale: showcase.open ? 1.0 : 0.92
        transform: Translate {
            y: showcase.open ? 0 : 18
            Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: showcase.open ? Theme.durSlow : Theme.durFast; easing.type: Easing.OutQuint } }
        }
        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: showcase.open ? Theme.durSlow : Theme.durFast; easing.type: Easing.OutQuint } }

        // Ambient glow behind collector ticket (subtle, never tacky)
        Item {
            width: parent.width
            height: showcaseTicketSurface.height

            Rectangle {
                anchors.fill: parent
                anchors.margins: -8
                radius: 24
                color: showcase.isSwiss ? "#18ffffff" : (showcase.isFilm ? "#1ef59e0b" : "#1ce6c27a")
                opacity: showcase.open ? 0.75 : 0.0
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durSlow } }
            }

            // Collector Ticket with physical 3D tilt & specular sheen
            Rectangle {
                id: showcaseTicketSurface
                width: parent.width
                height: ticketBodyCol.implicitHeight
                radius: 18
                color: showcase.cardBg
                border.width: 1
                border.color: showcase.cardBorder
                clip: true

                transform: [
                    Rotation {
                        origin.x: showcaseTicketSurface.width * 0.5
                        origin.y: showcaseTicketSurface.height * 0.5
                        axis { x: 0; y: 1; z: 0 }
                        angle: (!Theme.reducedMotion && !showcase.exportingClean && showcase.cardHovered) ? (showcase.tiltNormX * 5.2) : 0
                        Behavior on angle { enabled: !Theme.reducedMotion; NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                    },
                    Rotation {
                        origin.x: showcaseTicketSurface.width * 0.5
                        origin.y: showcaseTicketSurface.height * 0.5
                        axis { x: 1; y: 0; z: 0 }
                        angle: (!Theme.reducedMotion && !showcase.exportingClean && showcase.cardHovered) ? (-showcase.tiltNormY * 3.8) : 0
                        Behavior on angle { enabled: !Theme.reducedMotion; NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                    }
                ]

                // Absorb clicks & drive physical 3D tilt + foil sheen
                MouseArea {
                    anchors.fill: parent
                    hoverEnabled: true
                    onEntered: showcase.cardHovered = true
                    onExited: {
                        showcase.cardHovered = false
                        showcase.tiltNormX = 0.0
                        showcase.tiltNormY = 0.0
                    }
                    onPositionChanged: function(m) {
                        showcase.tiltNormX = Math.max(-1.0, Math.min(1.0, (m.x / Math.max(1, width)) * 2.0 - 1.0))
                        showcase.tiltNormY = Math.max(-1.0, Math.min(1.0, (m.y / Math.max(1, height)) * 2.0 - 1.0))
                    }
                }

                // 35mm Sprocket Strip for Film theme
                Row {
                    visible: showcase.isFilm
                    anchors.top: parent.top; anchors.topMargin: 5
                    anchors.horizontalCenter: parent.horizontalCenter
                    spacing: 20; z: 8
                    Repeater {
                        model: 18
                        Rectangle { width: 10; height: 4; radius: 1.5; color: "#44fbbf24" }
                    }
                }

                // Boarding-pass tear notches aligned pixel-center to perforation divider
                Rectangle {
                    x: -9; y: stillFrameBox.height + infoBlock.implicitHeight - 8
                    width: 18; height: 18; radius: 9
                    color: Theme.darkMode ? "#08090d" : "#2e313a"
                    border.width: 1; border.color: showcase.cardBorder
                    z: 9
                }
                Rectangle {
                    x: parent.width - 9; y: stillFrameBox.height + infoBlock.implicitHeight - 8
                    width: 18; height: 18; radius: 9
                    color: Theme.darkMode ? "#08090d" : "#2e313a"
                    border.width: 1; border.color: showcase.cardBorder
                    z: 9
                }

                Column {
                    id: ticketBodyCol
                    width: parent.width
                    spacing: 0

                    // 1. Widescreen CinemaScope Movie Still Artwork (scales gracefully at 600px height!)
                    Item {
                        id: stillFrameBox
                        width: parent.width
                        height: Math.max(132, Math.min(224, showcase.height - 372))
                        clip: true

                        Rectangle {
                            anchors.fill: parent
                            gradient: Gradient {
                                GradientStop { position: 0.0; color: showcase.isSwiss ? "#283044" : "#152036" }
                                GradientStop { position: 1.0; color: showcase.isSwiss ? "#161a24" : "#0b0f18" }
                            }
                        }

                        Image {
                            id: showcaseStillImg
                            anchors.fill: parent
                            source: showcase.stillUrl
                            fillMode: Image.PreserveAspectCrop
                            asynchronous: true
                            cache: true
                            sourceSize.width: 1280
                            smooth: true
                            scale: (showcase.open && !Theme.reducedMotion) ? 1.0 : 1.05
                            Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: 480; easing.type: Easing.OutQuint } }
                        }

                        // Graceful fallback emblem when manual ticket has no video file
                        Column {
                            visible: showcaseStillImg.status !== Image.Ready
                            anchors.centerIn: parent
                            spacing: 8
                            VectorIcon { anchors.horizontalCenter: parent.horizontalCenter; name: "ticket"; size: 32; color: "#55ffffff" }
                            Text {
                                anchors.horizontalCenter: parent.horizontalCenter
                                text: "LUMACINEMA · COLLECTOR PASS"
                                color: "#66ffffff"; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold
                            }
                        }

                        // Top & bottom cinema framing vignettes
                        Rectangle {
                            anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
                            height: 64
                            gradient: Gradient {
                                GradientStop { position: 0.0; color: "#a807090d" }
                                GradientStop { position: 1.0; color: "#0007090d" }
                            }
                        }
                        Rectangle {
                            anchors.bottom: parent.bottom; anchors.left: parent.left; anchors.right: parent.right
                            height: 76
                            gradient: Gradient {
                                GradientStop { position: 0.0; color: "#00000000" }
                                GradientStop { position: 1.0; color: showcase.cardBg }
                            }
                        }

                        // Floating Stamp & Serial Strip over Movie Still
                        Item {
                            anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
                            anchors.topMargin: showcase.isFilm ? 16 : 14
                            anchors.leftMargin: 18; anchors.rightMargin: 18
                            height: 24

                            Row {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                                Rectangle {
                                    height: 22; width: shAdmit.implicitWidth + 14; radius: 5
                                    color: showcase.badgeBg
                                    border.width: 1; border.color: showcase.cardBorder
                                    Text {
                                        id: shAdmit; anchors.centerIn: parent
                                        text: showcase.isFilm ? "35MM · REEL" : (showcase.isSwiss ? "CINEMA PASS" : "ADMIT ONE")
                                        color: showcase.badgeFg; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold
                                    }
                                }
                                Rectangle {
                                    height: 22; width: shSerial.implicitWidth + 14; radius: 5
                                    color: "#960a0c12"
                                    Text {
                                        id: shSerial; anchors.centerIn: parent
                                        text: "#" + (showcase.serialIndex >= 1000 ? String(showcase.serialIndex) : ("000" + showcase.serialIndex).slice(-3)) + " · " + (showcase.activeData.watchedAt || "")
                                        color: "#e2e6ef"; font.family: Theme.fontMono; font.pixelSize: 10
                                    }
                                }
                            }
                        }
                    }

                    // 2. Title, Rating, Specs & Collector Note
                    Column {
                        id: infoBlock
                        width: parent.width - 40
                        anchors.horizontalCenter: parent.horizontalCenter
                        topPadding: 6
                        bottomPadding: 18
                        spacing: 8

                        Row {
                            width: parent.width
                            spacing: 10
                            Text {
                                text: showcase.activeData.title || "Cinema Ticket"
                                color: showcase.titleColor
                                font.family: Theme.fontSans; font.pixelSize: 21; font.weight: Font.Bold
                                elide: Text.ElideRight
                                width: parent.width - 104
                            }
                            Text {
                                text: "★".repeat(Math.max(1, Math.min(5, showcase.activeData.rating || 5)))
                                color: showcase.starColor; font.pixelSize: 15
                                width: 94; horizontalAlignment: Text.AlignRight
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }

                        Text {
                            width: parent.width
                            text: showcase.activeData.specs || "LumaCinema"
                            color: showcase.mutedColor; font.family: Theme.fontMono; font.pixelSize: 11
                            elide: Text.ElideRight
                        }

                        Text {
                            width: parent.width
                            text: showcase.activeData.note || "LumaCinema 观影留念"
                            color: showcase.bodyColor; font.family: Theme.fontSans; font.pixelSize: 13
                            lineHeight: 1.5; wrapMode: Text.Wrap; maximumLineCount: 3; elide: Text.ElideRight
                        }
                    }

                    // 3. Perforated Tear Line
                    Row {
                        width: parent.width - 32
                        anchors.horizontalCenter: parent.horizontalCenter
                        spacing: 6; clip: true; height: 2
                        Repeater {
                            model: 48
                            Rectangle { width: 6; height: 1; color: showcase.perfColor; opacity: 0.78 }
                        }
                    }

                    // 4. Enlarged 12-Point Full-Duration Movie Barcode Stub
                    Column {
                        width: parent.width - 40
                        anchors.horizontalCenter: parent.horizontalCenter
                        topPadding: 16
                        bottomPadding: 18
                        spacing: 8

                        Item {
                            width: parent.width
                            height: 34

                            Row {
                                anchors.fill: parent
                                Repeater {
                                    model: showcase.barcodeList
                                    Item {
                                        required property int index
                                        required property string modelData
                                        readonly property bool isFirst: index === 0
                                        readonly property bool isLast: index === showcase.barcodeList.length - 1
                                        width: parent.width / Math.max(1, showcase.barcodeList.length)
                                        height: parent.height
                                        Rectangle { anchors.fill: parent; radius: (parent.isFirst || parent.isLast) ? 7 : 0; color: parent.modelData }
                                        Rectangle { visible: parent.isFirst && !parent.isLast; anchors.right: parent.right; anchors.top: parent.top; anchors.bottom: parent.bottom; width: Math.min(10, parent.width * 0.5); color: parent.modelData }
                                        Rectangle { visible: parent.isLast && !parent.isFirst; anchors.left: parent.left; anchors.top: parent.top; anchors.bottom: parent.bottom; width: Math.min(10, parent.width * 0.5); color: parent.modelData }
                                    }
                                }
                            }
                            Rectangle { anchors.fill: parent; radius: 7; color: "transparent"; border.width: 1; border.color: showcase.cardBorder }
                        }

                        Item {
                            width: parent.width; height: 14
                            Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "00:00"; color: showcase.mutedColor; font.family: Theme.fontMono; font.pixelSize: 10; opacity: 0.85 }
                            Text { anchors.horizontalCenter: parent.horizontalCenter; anchors.verticalCenter: parent.verticalCenter; text: "LUMACINEMA · MEMORY PASS"; color: showcase.mutedColor; font.family: Theme.fontMono; font.pixelSize: 9; opacity: 0.72 }
                            Text { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "END · " + Math.max(12, showcase.barcodeList.length) + "F"; color: showcase.mutedColor; font.family: Theme.fontMono; font.pixelSize: 10; opacity: 0.85 }
                        }
                    }
                }

                // Dynamic Specular Foil Sheen sweeping smoothly with pointer
                Rectangle {
                    visible: !Theme.reducedMotion && !showcase.exportingClean
                    z: 10
                    width: parent.width * 0.55
                    height: parent.height * 1.4
                    y: -parent.height * 0.2
                    x: (showcase.tiltNormX * 0.45 + 0.22) * parent.width
                    rotation: 18
                    opacity: showcase.cardHovered ? (showcase.isSwiss ? 0.24 : 0.12) : 0.0
                    Behavior on x { enabled: !Theme.reducedMotion; NumberAnimation { duration: 160; easing.type: Easing.OutCubic } }
                    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durBase } }
                    gradient: Gradient {
                        orientation: Gradient.Horizontal
                        GradientStop { position: 0.0; color: "#00ffffff" }
                        GradientStop { position: 0.5; color: "#ffffffff" }
                        GradientStop { position: 1.0; color: "#00ffffff" }
                    }
                }
            }
        }

        // Action Dock below Ticket Showcase
        Row {
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: 10

            IconButton {
                visible: showcase.hasPlayablePath
                iconName: "play"; label: "播放此片"; accentFilled: true
                onClicked: {
                    var d = showcase.activeData
                    showcase.dismiss()
                    showcase.playRequested(d.path, d.title || "", d.sourceId || 0)
                }
            }
            IconButton {
                iconName: "copy"; label: "复制票根图"; onDarkSurface: true; outlined: true
                onClicked: showcase.triggerCleanCapture("copy")
            }
            IconButton {
                iconName: "download"; label: "保存 2× PNG"; onDarkSurface: true; outlined: true
                onClicked: showcase.triggerCleanCapture("png")
            }
            IconButton {
                iconName: "close"; label: "关闭"; onDarkSurface: true; outlined: true
                onClicked: showcase.dismiss()
            }
        }
    }
}
