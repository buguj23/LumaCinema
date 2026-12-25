import QtQuick

// LumaCinema v0.6 — 4-Material Physical Cinema Ticket Card (QSB Material Shader + 96-Slice HD Movie Barcode)
Item {
    id: ticket
    width: 356
    height: 292

    property var ticketData: ({})
    property int serialIndex: 1
    property string themeStyle: "classic" // classic (IMAX箔金) | swiss (Criterion棉纸) | film (35mm胶片) | hanken (映画半券)
    property bool exportingClean: false
    property string pendingExportAction: ""
    property real hoverTiltX: 0.0
    property real hoverTiltY: 0.0
    signal deleteRequested(int id)
    signal inspectRequested(var data, int serialIndex)

    readonly property var barcodeList: ticketData.barcode || []
    readonly property string stillUrl: (ticketData.stillPath && ticketData.stillPath.length > 0) ? ("file://" + ticketData.stillPath) : ""
    readonly property bool hasPlayablePath: !!(ticketData.path && ticketData.path.length > 0)
    readonly property bool isSwiss: themeStyle === "swiss"
    readonly property bool isFilm: themeStyle === "film"
    readonly property bool isHanken: themeStyle === "hanken"
    readonly property real shaderMaterialMode: isSwiss ? 1.0 : (isFilm ? 2.0 : (isHanken ? 3.0 : 0.0))
    readonly property color cardBg: isSwiss ? "#f6f3eb" : (isFilm ? "#0b0f19" : (isHanken ? "#f4efe2" : "#11131a"))
    readonly property color cardBorder: isSwiss ? "#d8d2c5" : (isFilm ? "#4ce59b25" : (isHanken ? "#c9bea6" : "#4ce6c27a"))
    readonly property color titleColor: (isSwiss || isHanken) ? "#16171c" : "#f5f7fb"
    readonly property color bodyColor: (isSwiss || isHanken) ? "#3b404b" : "#cfd5e2"
    readonly property color mutedColor: (isSwiss || isHanken) ? "#707582" : "#8f98aa"
    readonly property color badgeBg: isSwiss ? "#e6ffffff" : (isFilm ? "#cc1c1408" : (isHanken ? "#e6b91c1c" : "#cc141720"))
    readonly property color badgeFg: isSwiss ? "#be123c" : (isFilm ? "#fbbf24" : (isHanken ? "#ffffff" : "#f3d285"))
    readonly property color starColor: (isSwiss || isHanken) ? "#c87a12" : (isFilm ? "#f59e0b" : "#f3d285")
    readonly property color perfColor: isSwiss ? "#c6c0b4" : (isFilm ? "#66f59e0b" : (isHanken ? "#b91c1c" : "#55e6c27a"))
    readonly property color ticketAccent: (barcodeList.length > 0) ? String(barcodeList[Math.floor(barcodeList.length / 2)]) : "#d99a26"

    function triggerCleanCapture(action) {
        exportingClean = true
        pendingExportAction = action
        captureDelay.restart()
        captureSafetyTimer.restart()
    }

    Timer {
        id: captureDelay
        interval: 32
        repeat: false
        onTriggered: {
            if (ticket.pendingExportAction === "copy") {
                desktop.copyItemImage(ticketSurface)
            } else if (ticket.pendingExportAction === "png") {
                desktop.exportItemToPng(ticketSurface, ticket.ticketData.title || "ticket", false)
            }
            ticket.pendingExportAction = ""
        }
    }

    Timer {
        id: captureSafetyTimer
        interval: 1500
        repeat: false
        onTriggered: ticket.exportingClean = false
    }

    Connections {
        target: desktop
        function onItemGrabFinished() {
            if (ticket.exportingClean) {
                captureSafetyTimer.stop()
                ticket.exportingClean = false
            }
        }
    }

    Rectangle {
        id: ticketSurface
        anchors.fill: parent
        radius: 15
        color: ticket.cardBg
        border.width: 1
        border.color: cardMa.containsMouse && !ticket.exportingClean ? ticket.badgeFg : ticket.cardBorder
        clip: true
        scale: (cardMa.pressed && !Theme.reducedMotion && !ticket.exportingClean) ? 0.985 : 1.0
        transform: Translate {
            y: (cardMa.containsMouse && !Theme.reducedMotion && !ticket.exportingClean) ? -3 : 0
            Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutQuint } }
        }
        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
        Behavior on border.color { ColorAnimation { duration: Theme.durFast } }

        // 35mm Cinema Sprocket Holes along top & bottom edges in "film" theme
        Row {
            visible: ticket.isFilm
            anchors.top: parent.top; anchors.topMargin: 4
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: 16; z: 6
            Repeater {
                model: 14
                Rectangle { width: 8; height: 4; radius: 1.5; color: "#38fbbf24" }
            }
        }
        Row {
            visible: ticket.isFilm
            anchors.bottom: parent.bottom; anchors.bottomMargin: 4
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: 16; z: 6
            Repeater {
                model: 14
                Rectangle { width: 8; height: 4; radius: 1.5; color: "#38fbbf24" }
            }
        }

        // Boarding-pass tear notches aligned pixel-center to the perforated line (y=198)
        Rectangle {
            x: -7; y: 191; width: 14; height: 14; radius: 7
            color: Theme.bgCanvas; border.width: 1; border.color: ticket.cardBorder
            z: 7
        }
        Rectangle {
            x: parent.width - 7; y: 191; width: 14; height: 14; radius: 7
            color: Theme.bgCanvas; border.width: 1; border.color: ticket.cardBorder
            z: 7
        }

        MouseArea {
            id: cardMa
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onPositionChanged: function(m) {
                ticket.hoverTiltX = Math.max(-1.0, Math.min(1.0, (m.x / Math.max(1, width)) * 2.0 - 1.0))
                ticket.hoverTiltY = Math.max(-1.0, Math.min(1.0, (m.y / Math.max(1, height)) * 2.0 - 1.0))
            }
            onExited: { ticket.hoverTiltX = 0.0; ticket.hoverTiltY = 0.0 }
            onClicked: ticket.inspectRequested(ticket.ticketData, ticket.serialIndex)
        }

        // Physical QSB Material Surface Layer (IMAX laser foil / Criterion cotton / 35mm backlight / Japanese washi)
        ShaderEffect {
            anchors.fill: parent; anchors.margins: 1
            z: 8
            visible: !Theme.reducedMotion
            property real materialMode: ticket.shaderMaterialMode
            property real tiltX: ticket.exportingClean ? 0.25 : ticket.hoverTiltX
            property real tiltY: ticket.exportingClean ? -0.15 : ticket.hoverTiltY
            property real hoverAmt: ticket.exportingClean ? 0.5 : (cardMa.containsMouse ? 1.0 : 0.35)
            property vector2d cardSize: Qt.vector2d(width, height)
            property color accentColor: ticket.ticketAccent
            fragmentShader: "qrc:/luma/ticket_material.frag.qsb"
        }

        Column {
            anchors.fill: parent
            spacing: 0

            // Top Cinema Movie Still Banner (104px widescreen crop!)
            Item {
                width: parent.width
                height: 104
                clip: true

                Rectangle {
                    anchors.fill: parent
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: ticket.isSwiss ? "#283044" : "#182238" }
                        GradientStop { position: 1.0; color: ticket.isSwiss ? "#141822" : "#0c101a" }
                    }
                }

                Image {
                    id: cardStillImg
                    anchors.fill: parent
                    source: ticket.stillUrl
                    fillMode: Image.PreserveAspectCrop
                    asynchronous: true
                    cache: true
                    sourceSize.width: 640
                    smooth: true
                    scale: (cardMa.containsMouse && !Theme.reducedMotion && !ticket.exportingClean) ? 1.04 : 1.0
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durSlow; easing.type: Easing.OutQuint } }
                }

                VectorIcon {
                    visible: cardStillImg.status !== Image.Ready
                    anchors.centerIn: parent
                    name: "ticket"; size: 24; color: "#38ffffff"
                }

                // Top & bottom cinema blend scrims
                Rectangle {
                    anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
                    height: 44
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: "#b407090d" }
                        GradientStop { position: 1.0; color: "#0007090d" }
                    }
                }
                Rectangle {
                    anchors.bottom: parent.bottom; anchors.left: parent.left; anchors.right: parent.right
                    height: 44
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: "#00000000" }
                        GradientStop { position: 1.0; color: ticket.cardBg }
                    }
                }

                // Header strip floating crisply over movie still
                Item {
                    anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
                    anchors.topMargin: ticket.isFilm ? 12 : 10
                    anchors.leftMargin: 12; anchors.rightMargin: 12
                    height: 22

                    Row {
                        anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                        Rectangle {
                            height: 18; width: admitLbl.implicitWidth + 12; radius: 4
                            color: ticket.badgeBg
                            Text {
                                id: admitLbl; anchors.centerIn: parent
                                text: ticket.isFilm ? "35MM · REEL" : (ticket.isSwiss ? "CRITERION" : (ticket.isHanken ? "映画鑑賞券" : "IMAX · PASS"))
                                color: ticket.badgeFg; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                            }
                        }
                        Rectangle {
                            height: 18; width: serLbl.implicitWidth + 10; radius: 4
                            color: "#880a0c12"
                            Text {
                                id: serLbl; anchors.centerIn: parent
                                text: "#" + (ticket.serialIndex >= 1000 ? String(ticket.serialIndex) : ("000" + ticket.serialIndex).slice(-3)) + " · " + (ticket.ticketData.watchedAt || "")
                                color: "#e2e6ef"; font.family: Theme.fontMono; font.pixelSize: 9
                            }
                        }
                    }

                    Row {
                        visible: !ticket.exportingClean
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                        z: 5
                        Rectangle {
                            width: 22; height: 22; radius: 6
                            color: copyMa.containsMouse ? "#cc141720" : "#800a0c12"
                            VectorIcon { anchors.centerIn: parent; name: "copy"; size: 12; color: copyMa.containsMouse ? ticket.badgeFg : "#e2e6ef" }
                            MouseArea {
                                id: copyMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: ticket.triggerCleanCapture("copy")
                            }
                        }
                        Rectangle {
                            width: 22; height: 22; radius: 6
                            color: expMa.containsMouse ? "#cc141720" : "#800a0c12"
                            VectorIcon { anchors.centerIn: parent; name: "download"; size: 12; color: expMa.containsMouse ? ticket.badgeFg : "#e2e6ef" }
                            MouseArea {
                                id: expMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: ticket.triggerCleanCapture("png")
                            }
                        }
                        Rectangle {
                            width: 22; height: 22; radius: 6
                            color: delMa.containsMouse ? "#cc450a0a" : "#800a0c12"
                            VectorIcon { anchors.centerIn: parent; name: "trash"; size: 12; color: delMa.containsMouse ? "#f87171" : "#e2e6ef" }
                            MouseArea {
                                id: delMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: ticket.deleteRequested(ticket.ticketData.id || 0)
                            }
                        }
                    }
                }
            }

            // Ticket Info + Perforation + 12-Point Barcode
            Column {
                width: parent.width - 28
                anchors.horizontalCenter: parent.horizontalCenter
                topPadding: 6
                spacing: 7

                Row {
                    width: parent.width
                    Text {
                        text: ticket.ticketData.title || "Cinema Ticket"
                        color: ticket.titleColor
                        font.family: Theme.fontSans; font.pixelSize: 16; font.weight: Font.Bold
                        elide: Text.ElideRight
                        width: parent.width - 74
                    }
                    Text {
                        text: "★".repeat(Math.max(1, Math.min(5, ticket.ticketData.rating || 5)))
                        color: ticket.starColor; font.pixelSize: 12
                        width: 74; horizontalAlignment: Text.AlignRight
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }

                Text {
                    width: parent.width
                    text: ticket.ticketData.specs || "LumaCinema"
                    color: ticket.mutedColor; font.family: Theme.fontMono; font.pixelSize: 10
                    elide: Text.ElideRight
                }

                Text {
                    width: parent.width
                    text: ticket.ticketData.note || "LumaCinema 观影留念"
                    color: ticket.bodyColor; font.family: Theme.fontSans; font.pixelSize: 12
                    elide: Text.ElideRight; maximumLineCount: 2; wrapMode: Text.Wrap
                    height: 32
                }

                // Perforated tear-line visual accent
                Row {
                    width: parent.width; spacing: 5; clip: true; height: 2
                    Repeater {
                        model: 34
                        Rectangle { width: 5; height: 1; color: ticket.perfColor; opacity: 0.72 }
                    }
                }

                // Dynamic Full-Duration 96-Slice HD Movie Barcode Strip (single-pass Canvas)
                Item {
                    width: parent.width
                    height: 24

                    Rectangle {
                        anchors.fill: parent
                        radius: 6
                        clip: true
                        color: "#11131a"

                        Canvas {
                            id: cardBarcodeCanvas
                            anchors.fill: parent
                            onWidthChanged: requestPaint()
                            Connections {
                                target: ticket
                                function onBarcodeListChanged() { cardBarcodeCanvas.requestPaint() }
                            }
                            onPaint: {
                                var ctx = getContext("2d")
                                ctx.clearRect(0, 0, width, height)
                                var list = ticket.barcodeList
                                if (!list || list.length === 0 || width <= 0) return
                                var n = list.length
                                var step = width / n
                                for (var i = 0; i < n; ++i) {
                                    ctx.fillStyle = String(list[i])
                                    ctx.fillRect(Math.floor(i * step), 0, Math.ceil(step) + 1, height)
                                }
                            }
                        }
                    }

                    Rectangle {
                        anchors.fill: parent; radius: 6
                        color: "transparent"; border.width: 1; border.color: ticket.cardBorder
                    }
                }

                Item {
                    width: parent.width; height: 14
                    Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "00:00"; color: ticket.mutedColor; font.family: Theme.fontMono; font.pixelSize: 9; opacity: 0.85 }
                    Text { anchors.horizontalCenter: parent.horizontalCenter; anchors.verticalCenter: parent.verticalCenter; text: ticket.exportingClean ? "LUMACINEMA · MEMORY PASS" : "50%"; color: ticket.mutedColor; font.family: Theme.fontMono; font.pixelSize: 9; opacity: 0.72 }
                    Text { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "END · " + Math.max(12, ticket.barcodeList.length) + "F"; color: ticket.mutedColor; font.family: Theme.fontMono; font.pixelSize: 9; opacity: 0.85 }
                }
            }
        }
    }
}
