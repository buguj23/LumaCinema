import QtQuick

// MyPlayerGO-inspired Cinema Boarding-Pass Ticket Card with HD PNG Export & Clipboard Copy!
Item {
    id: ticket
    width: 344
    height: 214

    property var ticketData: ({})
    property int serialIndex: 1
    property string themeStyle: "classic" // classic (暗金影院) | swiss (极简白卡) | film (胶片宽幕)
    property bool exportingClean: false
    property string pendingExportAction: ""
    signal deleteRequested(int id)
    signal playRequested(string path, string title, int sourceId)

    readonly property var barcodeList: ticketData.barcode || []
    readonly property bool hasPlayablePath: !!(ticketData.path && ticketData.path.length > 0)
    readonly property bool isSwiss: themeStyle === "swiss"
    readonly property bool isFilm: themeStyle === "film"
    readonly property color cardBg: isSwiss ? "#f8f6f1" : (isFilm ? "#0c1220" : "#141720")
    readonly property color cardBorder: isSwiss ? "#d8d3c8" : (isFilm ? "#44f59e0b" : "#44e6c27a")
    readonly property color titleColor: isSwiss ? "#14161b" : "#f5f7fb"
    readonly property color bodyColor: isSwiss ? "#3c414d" : "#cfd5e2"
    readonly property color mutedColor: isSwiss ? "#757b88" : "#8f98aa"
    readonly property color badgeBg: isSwiss ? "#1ce11d48" : (isFilm ? "#28f59e0b" : "#24e6c27a")
    readonly property color badgeFg: isSwiss ? "#be123c" : (isFilm ? "#fbbf24" : "#f3d285")
    readonly property color starColor: isSwiss ? "#d97706" : (isFilm ? "#f59e0b" : "#f3d285")
    readonly property color perfColor: isSwiss ? "#c6c0b4" : (isFilm ? "#66f59e0b" : "#55e6c27a")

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
        border.color: cardMa.containsMouse && ticket.hasPlayablePath && !ticket.exportingClean ? ticket.badgeFg : ticket.cardBorder
        clip: true

        // 35mm Cinema Sprocket Holes along top & bottom edges in "film" theme
        Row {
            visible: ticket.isFilm
            anchors.top: parent.top; anchors.topMargin: 4
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: 16; z: 4
            Repeater {
                model: 14
                Rectangle { width: 8; height: 4; radius: 1.5; color: "#28fbbf24" }
            }
        }
        Row {
            visible: ticket.isFilm
            anchors.bottom: parent.bottom; anchors.bottomMargin: 4
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: 16; z: 4
            Repeater {
                model: 14
                Rectangle { width: 8; height: 4; radius: 1.5; color: "#28fbbf24" }
            }
        }

        // Subtle boarding-pass tear notches aligned to the perforated line
        Rectangle {
            x: -7; y: 126; width: 14; height: 14; radius: 7
            color: Theme.bgCanvas; border.width: 1; border.color: ticket.cardBorder
            z: 6
        }
        Rectangle {
            x: parent.width - 7; y: 126; width: 14; height: 14; radius: 7
            color: Theme.bgCanvas; border.width: 1; border.color: ticket.cardBorder
            z: 6
        }

        MouseArea {
            id: cardMa
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: ticket.hasPlayablePath ? Qt.PointingHandCursor : Qt.ArrowCursor
            onClicked: {
                if (ticket.hasPlayablePath) {
                    ticket.playRequested(ticket.ticketData.path, ticket.ticketData.title || "", ticket.ticketData.sourceId || 0)
                }
            }
        }

        Column {
            anchors.fill: parent
            anchors.margins: 16
            spacing: 7

            // Boarding-pass header strip: ADMIT ONE + Serial # + Export/Copy/Delete controls
            Item {
                width: parent.width; height: 22

                Row {
                    anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                    Rectangle {
                        height: 18; width: admitLbl.implicitWidth + 12; radius: 4
                        color: ticket.badgeBg
                        Text {
                            id: admitLbl; anchors.centerIn: parent
                            text: ticket.isFilm ? "35MM · REEL" : (ticket.isSwiss ? "CINEMA PASS" : "ADMIT ONE")
                            color: ticket.badgeFg; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                        }
                    }
                    Text {
                        text: "#" + ("000" + ticket.serialIndex).slice(-3) + " · " + (ticket.ticketData.watchedAt || "")
                        color: ticket.mutedColor; font.family: Theme.fontMono; font.pixelSize: 10
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }

                Row {
                    visible: !ticket.exportingClean
                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                    z: 5
                    VectorIcon {
                        name: "copy"; size: 13
                        color: copyMa.containsMouse ? ticket.badgeFg : ticket.mutedColor
                        anchors.verticalCenter: parent.verticalCenter
                        MouseArea {
                            id: copyMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: ticket.triggerCleanCapture("copy")
                        }
                    }
                    VectorIcon {
                        name: "download"; size: 13
                        color: expMa.containsMouse ? ticket.badgeFg : ticket.mutedColor
                        anchors.verticalCenter: parent.verticalCenter
                        MouseArea {
                            id: expMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: ticket.triggerCleanCapture("png")
                        }
                    }
                    VectorIcon {
                        name: "trash"; size: 13
                        color: delMa.containsMouse ? "#ef4444" : ticket.mutedColor
                        anchors.verticalCenter: parent.verticalCenter
                        MouseArea {
                            id: delMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: ticket.deleteRequested(ticket.ticketData.id || 0)
                        }
                    }
                }
            }

            // Title + Rating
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

            // Technical cinema specs
            Text {
                width: parent.width
                text: ticket.ticketData.specs || "LumaCinema"
                color: ticket.mutedColor; font.family: Theme.fontMono; font.pixelSize: 10
                elide: Text.ElideRight
            }

            // Personal note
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

            // Dynamic Full-Duration 12-Point Movie Barcode Strip (zero-FBO pure Qt Quick rounded caps!)
            Item {
                width: parent.width
                height: 24

                Row {
                    anchors.fill: parent
                    Repeater {
                        model: ticket.barcodeList
                        Item {
                            required property int index
                            required property string modelData
                            readonly property bool isFirst: index === 0
                            readonly property bool isLast: index === ticket.barcodeList.length - 1
                            width: parent.width / Math.max(1, ticket.barcodeList.length)
                            height: parent.height

                            Rectangle {
                                anchors.fill: parent
                                radius: (parent.isFirst || parent.isLast) ? 6 : 0
                                color: parent.modelData
                            }
                            // Square off inner edge of first/last stripes so stripes join seamlessly
                            Rectangle {
                                visible: parent.isFirst && !parent.isLast
                                anchors.right: parent.right; anchors.top: parent.top; anchors.bottom: parent.bottom
                                width: Math.min(8, parent.width * 0.5)
                                color: parent.modelData
                            }
                            Rectangle {
                                visible: parent.isLast && !parent.isFirst
                                anchors.left: parent.left; anchors.top: parent.top; anchors.bottom: parent.bottom
                                width: Math.min(8, parent.width * 0.5)
                                color: parent.modelData
                            }
                        }
                    }
                }

                Rectangle {
                    anchors.fill: parent; radius: 6
                    color: "transparent"; border.width: 1; border.color: ticket.cardBorder
                }
            }

            // Pure Movie Barcode timeline axis (no UI instructions crammed onto data ticks!)
            Item {
                width: parent.width; height: 14
                Text {
                    anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                    text: "00:00"
                    color: ticket.mutedColor; font.family: Theme.fontMono; font.pixelSize: 9; opacity: 0.85
                }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter; anchors.verticalCenter: parent.verticalCenter
                    text: ticket.exportingClean ? "LUMACINEMA · MEMORY PASS" : "50%"
                    color: ticket.mutedColor; font.family: Theme.fontMono; font.pixelSize: 9; opacity: 0.72
                }
                Text {
                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                    text: "END · " + Math.max(12, ticket.barcodeList.length) + "F"
                    color: ticket.mutedColor; font.family: Theme.fontMono; font.pixelSize: 9; opacity: 0.85
                }
            }
        }
    }
}
