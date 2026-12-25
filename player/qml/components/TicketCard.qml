import QtQuick

// LumaCinema v0.7 — 6-Material Physical Cinema Ticket Card
// Materials: classic (IMAX 箔金) | swiss (棉纸压纹) | film (35mm 胶片) | hanken (映画半券) | holo (全息镭射) | velvet (暗银丝绒)
Item {
    id: ticket
    width: 356
    height: 292

    property var ticketData: ({})
    property int serialIndex: 1
    property string themeStyle: "classic"      // fallback when ticketData.materialTheme is empty
    property string overrideThemeStyle: ""     // non-empty forces preview material regardless of ticketData
    property bool exportingClean: false
    property bool interactive: true
    property real pressWipe: 0.0
    property real photoFlash: 0.0
    property string pendingExportAction: ""
    property real hoverTiltX: 0.0
    property real hoverTiltY: 0.0
    signal deleteRequested(int id)
    signal inspectRequested(var data, int serialIndex)

    readonly property string effectiveTheme: {
        var raw = (overrideThemeStyle && overrideThemeStyle.length > 0)
                  ? overrideThemeStyle
                  : ((ticketData && ticketData.materialTheme && String(ticketData.materialTheme).length > 0)
                     ? String(ticketData.materialTheme)
                     : themeStyle)
        if (raw === "obsidian") return "velvet"
        return raw || "classic"
    }

    readonly property var barcodeList: ticketData.barcode || []
    readonly property string stillUrl: (ticketData.stillPath && ticketData.stillPath.length > 0) ? ("file://" + ticketData.stillPath) : ""
    readonly property bool hasPlayablePath: !!(ticketData.path && ticketData.path.length > 0)
    readonly property bool isSwiss: effectiveTheme === "swiss"
    readonly property bool isFilm: effectiveTheme === "film"
    readonly property bool isHanken: effectiveTheme === "hanken"
    readonly property bool isHolo: effectiveTheme === "holo"
    readonly property bool isVelvet: effectiveTheme === "velvet"
    readonly property bool isLightStock: isSwiss || isHanken
    readonly property real shaderMaterialMode: {
        if (isSwiss) return 1.0
        if (isFilm) return 2.0
        if (isHanken) return 3.0
        if (isHolo) return 4.0
        if (isVelvet) return 5.0
        return 0.0
    }
    readonly property string materialBadgeText: {
        if (isFilm) return "35MM · REEL"
        if (isSwiss) return "CRITERION"
        if (isHanken) return "映画鑑賞券"
        if (isHolo) return "HOLO · PRISM"
        if (isVelvet) return "VELVET · AG"
        return "IMAX · PASS"
    }
    readonly property color cardBg: {
        if (isSwiss) return "#f6f3eb"
        if (isFilm) return "#0b0f19"
        if (isHanken) return "#f4efe2"
        if (isHolo) return "#0d101b"
        if (isVelvet) return "#111217"
        return "#11131a"
    }
    readonly property color cardBorder: {
        if (isSwiss) return "#d8d2c5"
        if (isFilm) return "#55e59b25"
        if (isHanken) return "#c9bea6"
        if (isHolo) return "#667dd3fc"
        if (isVelvet) return "#52cbd5e1"
        return "#4ce6c27a"
    }
    readonly property color titleColor: isLightStock ? "#16171c" : "#f5f7fb"
    readonly property color bodyColor: isLightStock ? "#3b404b" : "#cfd5e2"
    readonly property color mutedColor: isLightStock ? "#707582" : "#8f98aa"
    readonly property color badgeBg: {
        if (isSwiss) return "#e6ffffff"
        if (isFilm) return "#cc1c1408"
        if (isHanken) return "#e6b91c1c"
        if (isHolo) return "#cc10192b"
        if (isVelvet) return "#cc181a22"
        return "#cc141720"
    }
    readonly property color badgeFg: {
        if (isSwiss) return "#be123c"
        if (isFilm) return "#fbbf24"
        if (isHanken) return "#ffffff"
        if (isHolo) return "#bae6fd"
        if (isVelvet) return "#e2e8f0"
        return "#f3d285"
    }
    readonly property color starColor: isLightStock ? "#c87a12" : (isFilm ? "#f59e0b" : (isHolo ? "#7dd3fc" : (isVelvet ? "#cbd5e1" : "#f3d285")))
    readonly property color perfColor: {
        if (isSwiss) return "#c6c0b4"
        if (isFilm) return "#66f59e0b"
        if (isHanken) return "#b91c1c"
        if (isHolo) return "#667dd3fc"
        if (isVelvet) return "#55cbd5e1"
        return "#55e6c27a"
    }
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
        border.color: (ticket.interactive && cardMa.containsMouse && !ticket.exportingClean) ? ticket.badgeFg : ticket.cardBorder
        clip: true
        scale: (ticket.interactive && cardMa.pressed && !Theme.reducedMotion && !ticket.exportingClean) ? 0.985 : 1.0
        transform: Translate {
            y: (ticket.interactive && cardMa.containsMouse && !Theme.reducedMotion && !ticket.exportingClean) ? -3 : 0
            Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durFast; easing.type: Easing.OutQuint } }
        }
        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }
        Behavior on border.color { ColorAnimation { duration: Theme.durFast } }
        Behavior on color { ColorAnimation { duration: Theme.durBase } }

        // Velvet Silver inner double-hairline frame
        Rectangle {
            visible: ticket.isVelvet
            anchors.fill: parent
            anchors.margins: 5
            radius: 11
            color: "transparent"
            border.width: 1
            border.color: "#22e2e8f0"
            z: 6
        }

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
            enabled: ticket.interactive
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onPositionChanged: function(m) {
                ticket.hoverTiltX = Math.max(-1.0, Math.min(1.0, (m.x / Math.max(1, width)) * 2.0 - 1.0))
                ticket.hoverTiltY = Math.max(-1.0, Math.min(1.0, (m.y / Math.max(1, height)) * 2.0 - 1.0))
            }
            onExited: { ticket.hoverTiltX = 0.0; ticket.hoverTiltY = 0.0 }
            onClicked: ticket.inspectRequested(ticket.ticketData, ticket.serialIndex)
        }

        // Physical QSB Material Surface Layer (6 tactile materials + ceremony pressWipe/photoFlash)
        ShaderEffect {
            anchors.fill: parent; anchors.margins: 1
            z: 8
            visible: !Theme.reducedMotion
            property real materialMode: ticket.shaderMaterialMode
            property real tiltX: ticket.exportingClean ? 0.25 : ticket.hoverTiltX
            property real tiltY: ticket.exportingClean ? -0.15 : ticket.hoverTiltY
            property real hoverAmt: ticket.exportingClean ? 0.55 : (cardMa.containsMouse ? 1.0 : 0.42)
            property real pressWipe: ticket.pressWipe
            property real photoFlash: ticket.photoFlash
            property vector2d cardSize: Qt.vector2d(width, height)
            property color accentColor: ticket.ticketAccent
            fragmentShader: "qrc:/luma/ticket_material.frag.qsb"
        }

        Column {
            anchors.fill: parent
            spacing: 0

            // Top Cinema Movie Still Banner (104px widescreen crop)
            Item {
                width: parent.width
                height: 104
                clip: true

                Rectangle {
                    anchors.fill: parent
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: ticket.isSwiss ? "#283044" : (ticket.isHolo ? "#131c32" : "#182238") }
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
                    scale: (ticket.interactive && cardMa.containsMouse && !Theme.reducedMotion && !ticket.exportingClean) ? 1.04 : 1.0
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durSlow; easing.type: Easing.OutQuint } }
                }

                VectorIcon {
                    visible: cardStillImg.status !== Image.Ready
                    anchors.centerIn: parent
                    name: "ticket"; size: 24; color: "#38ffffff"
                }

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
                                text: ticket.materialBadgeText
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
                        visible: !ticket.exportingClean && ticket.interactive
                        anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 4
                        z: 5
                        Rectangle {
                            width: 28; height: 28; radius: 6
                            color: copyMa.containsMouse ? "#cc141720" : "#800a0c12"
                            Accessible.role: Accessible.Button; Accessible.name: "复制票根图片"
                            activeFocusOnTab: true
                            Keys.onReturnPressed: ticket.triggerCleanCapture("copy")
                            Keys.onSpacePressed: ticket.triggerCleanCapture("copy")
                            VectorIcon { anchors.centerIn: parent; name: "copy"; size: 12; color: copyMa.containsMouse ? ticket.badgeFg : "#e2e6ef" }
                            MouseArea {
                                id: copyMa; anchors.fill: parent; anchors.margins: -2; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: ticket.triggerCleanCapture("copy")
                            }
                        }
                        Rectangle {
                            width: 28; height: 28; radius: 6
                            color: expMa.containsMouse ? "#cc141720" : "#800a0c12"
                            Accessible.role: Accessible.Button; Accessible.name: "导出高清 PNG 票根"
                            activeFocusOnTab: true
                            Keys.onReturnPressed: ticket.triggerCleanCapture("png")
                            Keys.onSpacePressed: ticket.triggerCleanCapture("png")
                            VectorIcon { anchors.centerIn: parent; name: "download"; size: 12; color: expMa.containsMouse ? ticket.badgeFg : "#e2e6ef" }
                            MouseArea {
                                id: expMa; anchors.fill: parent; anchors.margins: -2; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: ticket.triggerCleanCapture("png")
                            }
                        }
                        Rectangle {
                            width: 28; height: 28; radius: 6
                            color: delMa.containsMouse ? "#cc450a0a" : "#800a0c12"
                            Accessible.role: Accessible.Button; Accessible.name: "删除票根"
                            activeFocusOnTab: true
                            Keys.onReturnPressed: ticket.deleteRequested(ticket.ticketData.id || 0)
                            Keys.onSpacePressed: ticket.deleteRequested(ticket.ticketData.id || 0)
                            VectorIcon { anchors.centerIn: parent; name: "trash"; size: 12; color: delMa.containsMouse ? "#f87171" : "#e2e6ef" }
                            MouseArea {
                                id: delMa; anchors.fill: parent; anchors.margins: -2; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: ticket.deleteRequested(ticket.ticketData.id || 0)
                            }
                        }
                    }
                }
            }

            // Ticket Info + Perforation + 96-Slice Barcode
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

                // Dynamic Full-Duration 96-Slice HD Movie Barcode Strip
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
