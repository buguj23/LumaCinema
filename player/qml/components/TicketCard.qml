pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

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
    readonly property bool isLightStock: isSwiss || isHanken || isHolo
    readonly property real shaderMaterialMode: {
        if (isSwiss) return 1.0
        if (isFilm) return 2.0
        if (isHanken) return 3.0
        if (isHolo) return 4.0
        if (isVelvet) return 5.0
        return 0.0
    }
    readonly property string materialBadgeText: {
        if (isFilm) return "银盐 · 35mm"
        if (isSwiss) return "棉纸 · 350g"
        if (isHanken) return "越前和紙"
        if (isHolo) return "珠光 · 云母"
        if (isVelvet) return "亚麻 · 布纹"
        return "黑卡 · 烫金"
    }
    readonly property color cardBg: {
        if (isSwiss) return "#f6f2e8"   // 350gsm Museum Cotton Rag
        if (isFilm) return "#171614"    // Silver-Halide Darkroom Baryta
        if (isHanken) return "#f0e9da"  // Handmade Echizen Kozo Washi
        if (isHolo) return "#eeece6"    // Japanese Mineral Pearl-Mica Paper
        if (isVelvet) return "#1d1e20"  // Bookbinder's Charcoal Linen Cloth
        return "#141312"                // 400gsm Uncoated Matte Black Cotton
    }
    readonly property color cardBorder: {
        if (isSwiss) return "#d6cfc0"
        if (isFilm) return "#36332e"
        if (isHanken) return "#cec3ae"
        if (isHolo) return "#d3d1c9"
        if (isVelvet) return "#393b3f"
        return "#3b352a"
    }
    readonly property color titleColor: isLightStock ? "#171614" : "#f2ede4"
    readonly property color bodyColor: isLightStock ? "#46423b" : "#c7c1b6"
    readonly property color mutedColor: isLightStock ? "#7d776b" : "#8b857a"
    readonly property color badgeBg: {
        if (isSwiss) return "#e8f6f2e8"
        if (isFilm) return "#d4171614"
        if (isHanken) return "#e69b2c2c"
        if (isHolo) return "#e8eeece6"
        if (isVelvet) return "#d41d1e20"
        return "#d4141312"
    }
    readonly property color badgeFg: {
        if (isSwiss) return "#8f2b2b"
        if (isFilm) return "#d8d1c2"
        if (isHanken) return "#faf6ee"
        if (isHolo) return "#5b5c58"
        if (isVelvet) return "#cfd2d6"
        return "#c9a66b"
    }
    readonly property color starColor: isLightStock ? "#9a6b28" : (isFilm ? "#d4cbb8" : (isVelvet ? "#c9ccd1" : "#c9a66b"))
    readonly property color perfColor: {
        if (isSwiss) return "#c7bfb0"
        if (isFilm) return "#4a463f"
        if (isHanken) return "#b38d7e"
        if (isHolo) return "#c2c0b7"
        if (isVelvet) return "#4d5056"
        return "#5a4d36"
    }
    readonly property var barcodeSamples: {
        var raw = barcodeList || []
        var len = raw.length
        if (len === 0) return []
        var target = Math.min(32, len)
        var out = []
        for (let i = 0; i < target; ++i) {
            let idx = (target === 1) ? 0 : Math.floor(i * (len - 1) / (target - 1))
            out.push(String(raw[idx]))
        }
        return out
    }
    readonly property color ticketAccent: {
        var list = barcodeSamples
        var best = ""
        var bestScore = -1.0
        for (let i = 0; i < list.length; ++i) {
            let s = list[i]
            if (s.length < 7 || s[0] !== "#") continue
            let c = Qt.color(s)
            let mx = Math.max(c.r, c.g, c.b), mn = Math.min(c.r, c.g, c.b)
            let l = (mx + mn) * 0.5
            let sat = (mx - mn < 0.001) ? 0.0 : ((mx - mn) / (1.0 - Math.abs(2.0 * l - 1.0)))
            let score = sat * Math.max(0.05, 1.0 - Math.abs(l - 0.46) * 1.9)
            if (score > bestScore) { bestScore = score; best = s }
        }
        return best.length > 0 ? best : "#c8a566"
    }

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
                Desktop.copyItemImage(ticketSurface)
            } else if (ticket.pendingExportAction === "png") {
                Desktop.exportItemToPng(ticketSurface, ticket.ticketData.title || "ticket", false)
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
        target: Desktop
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
        radius: 8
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

        // Archival letterpress blind-embossed inner hairline frame
        Rectangle {
            anchors.fill: parent
            anchors.margins: 5
            radius: 4
            color: "transparent"
            border.width: 1
            border.color: ticket.isLightStock ? "#1c171614" : "#1cf2ede4"
            z: 6
        }

        // Restrained monochrome darkroom 35mm contact sprocket ticks when "film" stock active
        Row {
            visible: ticket.isFilm
            anchors.top: parent.top; anchors.topMargin: 4
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: 16; z: 6
            Repeater {
                model: 14
                Rectangle { width: 7; height: 3; radius: 0.5; color: "#38d8d1c2" }
            }
        }
        Row {
            visible: ticket.isFilm
            anchors.bottom: parent.bottom; anchors.bottomMargin: 4
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: 16; z: 6
            Repeater {
                model: 14
                Rectangle { width: 7; height: 3; radius: 0.5; color: "#38d8d1c2" }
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

        // Passive Physical Paper Grain Layer (z: 1 BEHIND still/text/barcode so prints & color bar stay tack-sharp!)
        ShaderEffect {
            anchors.fill: parent; anchors.margins: 1
            z: 1
            visible: !Theme.reducedMotion
            property real materialMode: ticket.shaderMaterialMode
            property real tiltX: ticket.exportingClean ? 0.25 : ticket.hoverTiltX
            property real tiltY: ticket.exportingClean ? -0.15 : ticket.hoverTiltY
            property real hoverAmt: ticket.exportingClean ? 0.48 : (cardMa.containsMouse ? 0.85 : 0.38)
            property real pressWipe: 0.0
            property real photoFlash: 0.0
            property vector2d cardSize: Qt.vector2d(width, height)
            property color accentColor: ticket.ticketAccent
            fragmentShader: "qrc:/luma/ticket_material.frag.qsb"
        }

        // Active Ceremony Press/Flash Overlay ONLY while pressing or flashing (0% overhead when settled!)
        ShaderEffect {
            anchors.fill: parent; anchors.margins: 1
            z: 9
            visible: !Theme.reducedMotion && (ticket.pressWipe > 0.001 || ticket.photoFlash > 0.001)
            property real materialMode: ticket.shaderMaterialMode
            property real tiltX: 0.2
            property real tiltY: -0.15
            property real hoverAmt: 0.75
            property real pressWipe: ticket.pressWipe
            property real photoFlash: ticket.photoFlash
            property vector2d cardSize: Qt.vector2d(width, height)
            property color accentColor: ticket.ticketAccent
            fragmentShader: "qrc:/luma/ticket_material.frag.qsb"
        }

        Column {
            anchors.fill: parent
            z: 2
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

                // Perforated tear-line visual accent (single lightweight dashed Canvas instead of 34 Repeater nodes)
                Canvas {
                    id: perfLineCanvas
                    width: parent.width; height: 2
                    property color strokeCol: ticket.perfColor
                    onStrokeColChanged: requestPaint()
                    onWidthChanged: requestPaint()
                    onPaint: {
                        var ctx = getContext("2d")
                        ctx.clearRect(0, 0, width, height)
                        ctx.fillStyle = strokeCol
                        ctx.globalAlpha = 0.72
                        for (let x = 0; x < width; x += 10) {
                            ctx.fillRect(x, 0, 5, 1)
                        }
                    }
                }

                // Crisp GPU-Native 32-Slice Movie DNA Color Strip (zero Canvas blur or overdraw!)
                Item {
                    width: parent.width
                    height: 22

                    Rectangle {
                        id: cardBarcodeFrame
                        anchors.fill: parent
                        radius: 4
                        clip: true
                        color: ticket.isLightStock ? "#e5dfd3" : "#11131a"

                        Item {
                            id: cardBarcodeTrack
                            anchors.fill: parent
                            anchors.margins: 1
                            Repeater {
                                model: ticket.barcodeSamples
                                Rectangle {
                                    required property int index
                                    required property string modelData
                                    readonly property int total: Math.max(1, ticket.barcodeSamples.length)
                                    readonly property real x0: Math.round(index * cardBarcodeTrack.width / total)
                                    readonly property real x1: Math.round((index + 1) * cardBarcodeTrack.width / total)
                                    x: x0
                                    y: 0
                                    width: Math.max(1, x1 - x0)
                                    height: cardBarcodeTrack.height
                                    color: modelData
                                    antialiasing: false
                                }
                            }
                        }
                    }

                    Rectangle {
                        anchors.fill: parent; radius: 4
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
