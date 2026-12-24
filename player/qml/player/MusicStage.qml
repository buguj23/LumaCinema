import QtQuick
import "../components"

// Spinning Vinyl Record Turntable + Real Album Cover + Animated Tonearm for Audio-Only Playback
Item {
    id: stage
    anchors.fill: parent

    readonly property bool spinning: visible && player.hasMedia && !player.paused && !player.eofReached && !Theme.reducedMotion
    readonly property string codecUpper: (player.mediaInfo.audioCodec || "AUDIO").toUpperCase()
    readonly property bool isLossless: codecUpper === "FLAC" || codecUpper === "ALAC" || codecUpper === "PCM_S16LE"
                                    || codecUpper === "PCM_S24LE" || codecUpper === "WAV" || codecUpper === "DSD"
                                    || codecUpper === "APE" || codecUpper === "WAVPACK"
    readonly property bool isHiRes: !!player.mediaInfo.isHiResAudio

    readonly property var matchedLibraryItem: {
        var cur = player.currentPath || ""
        var catalog = (hub.allLibraryItems && hub.allLibraryItems.length > 0) ? hub.allLibraryItems : hub.libraryItems
        if (cur.length === 0 || !catalog) return null
        for (var i = 0; i < catalog.length; ++i) {
            if (catalog[i].path === cur) return catalog[i]
        }
        return null
    }
    readonly property string albumArtUrl: {
        if (matchedLibraryItem && matchedLibraryItem.posterPath && matchedLibraryItem.posterPath.length > 0) {
            return "file://" + matchedLibraryItem.posterPath
        }
        return ""
    }
    readonly property color stageAccent: {
        var hex = (matchedLibraryItem && matchedLibraryItem.accentColor) ? String(matchedLibraryItem.accentColor) : ""
        if (/^#[0-9a-fA-F]{6}$/.test(hex)) return hex
        return isLossless ? "#d97706" : Theme.accent
    }

    Rectangle {
        anchors.fill: parent
        gradient: Gradient {
            GradientStop { position: 0.0; color: "#0b0d12" }
            GradientStop { position: 0.5; color: Qt.rgba(stage.stageAccent.r * 0.22, stage.stageAccent.g * 0.22, stage.stageAccent.b * 0.26, 1.0) }
            GradientStop { position: 1.0; color: "#08090d" }
        }
    }

    Row {
        anchors.centerIn: parent
        spacing: Math.min(54, Math.max(24, parent.width * 0.05))

        // Turntable Platter + Tonearm
        Item {
            width: Math.min(260, Math.max(180, stage.height * 0.56))
            height: width
            anchors.verticalCenter: parent.verticalCenter

            // Outer Platter Shadow Ring + Click Vinyl to Toggle Play/Pause!
            Item {
                anchors.fill: parent
                scale: (vinylClickMa.pressed && !Theme.reducedMotion) ? 0.985 : 1.0
                Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }

                Rectangle {
                    anchors.fill: parent
                    radius: width / 2
                    color: "#08090c"
                    border.width: 2
                    border.color: vinylClickMa.containsMouse ? "#44ffffff" : "#22ffffff"
                    Behavior on border.color { ColorAnimation { duration: Theme.durFast } }
                }

                MouseArea {
                    id: vinylClickMa
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: player.togglePause()
                }
            }

            // Rotating Vinyl Disc (pauses cleanly in-place without snapping to 0°; respects Theme.reducedMotion!)
            Item {
                id: vinylDisc
                anchors.fill: parent
                anchors.margins: 8

                NumberAnimation {
                    id: discSpinAnim
                    target: vinylDisc
                    property: "rotation"
                    from: 0
                    to: 360
                    duration: 12000
                    loops: Animation.Infinite
                    running: stage.visible && !Theme.reducedMotion
                    paused: discSpinAnim.running && !stage.spinning
                }

                Rectangle {
                    anchors.fill: parent
                    radius: width / 2
                    gradient: Gradient {
                        GradientStop { position: 0.0; color: "#1c1f26" }
                        GradientStop { position: 0.45; color: "#0d0f13" }
                        GradientStop { position: 0.55; color: "#222630" }
                        GradientStop { position: 1.0; color: "#0d0f13" }
                    }
                    border.width: 1; border.color: "#28ffffff"

                    // Subtle vinyl groove rings
                    Repeater {
                        model: [0.86, 0.74, 0.62, 0.50]
                        Rectangle {
                            required property real modelData
                            anchors.centerIn: parent
                            width: parent.width * modelData
                            height: width
                            radius: width / 2
                            color: "transparent"
                            border.width: 1
                            border.color: "#16ffffff"
                        }
                    }

                    // Center Album Label (uses albumArtUrl check so RoundedImage.ready NEVER creates a size binding loop!)
                    Rectangle {
                        id: centerLabel
                        anchors.centerIn: parent
                        width: parent.width * (stage.albumArtUrl.length > 0 ? 0.48 : 0.36)
                        height: width
                        radius: width / 2
                        color: stage.isLossless ? "#d97706" : Theme.accent
                        border.width: 2
                        border.color: coverImg.ready ? "#66ffffff" : "#44ffffff"

                        RoundedImage {
                            id: coverImg
                            anchors.fill: parent
                            anchors.margins: 2
                            radius: width / 2
                            source: stage.albumArtUrl
                            maxDecodeWidth: 320
                        }

                        // Inner engraved ring (shown only when no album cover exists)
                        Rectangle {
                            visible: !coverImg.ready
                            anchors.centerIn: parent
                            width: parent.width * 0.78
                            height: width
                            radius: width / 2
                            color: "transparent"
                            border.width: 1
                            border.color: "#40ffffff"
                        }

                        Text {
                            visible: !coverImg.ready
                            anchors.horizontalCenter: parent.horizontalCenter
                            anchors.top: parent.top
                            anchors.topMargin: Math.round(parent.height * 0.17)
                            text: stage.isHiRes ? "HI-RES" : (stage.isLossless ? "LOSSLESS" : "LUMA")
                            color: "#f8fafc"
                            font.family: Theme.fontMono
                            font.pixelSize: Math.max(8, Math.round(parent.width * 0.12))
                            font.weight: Font.Bold
                        }

                        Text {
                            visible: !coverImg.ready
                            anchors.horizontalCenter: parent.horizontalCenter
                            anchors.bottom: parent.bottom
                            anchors.bottomMargin: Math.round(parent.height * 0.17)
                            text: "33⅓ RPM"
                            color: "#e2e8f0"
                            font.family: Theme.fontMono
                            font.pixelSize: Math.max(7, Math.round(parent.width * 0.10))
                        }

                        // Metallic spindle collar + hole
                        Rectangle {
                            anchors.centerIn: parent
                            width: 14; height: 14; radius: 7
                            color: "#090a0d"
                            border.width: 2; border.color: "#d4dce8"
                        }
                    }
                }
            }

            // Physical Tonearm with lift/drop animation on Play/Pause!
            Item {
                id: tonearmPivot
                width: 24; height: 24
                anchors.top: parent.top; anchors.right: parent.right
                anchors.topMargin: 6; anchors.rightMargin: 6
                rotation: stage.spinning ? 18 : -14
                Behavior on rotation { NumberAnimation { duration: Theme.durSlow; easing.type: Easing.OutCubic } }

                Rectangle {
                    anchors.centerIn: parent
                    width: 22; height: 22; radius: 11
                    color: "#2b303b"
                    border.width: 1.5; border.color: "#66ffffff"
                }

                Rectangle {
                    x: 10; y: 12
                    width: 4; height: Math.max(96, vinylDisc.height * 0.54)
                    radius: 2
                    color: "#cfd5e0"

                    // Cartridge head
                    Rectangle {
                        anchors.horizontalCenter: parent.horizontalCenter
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: -6
                        width: 10; height: 16; radius: 3
                        color: "#f3f5f8"
                        border.width: 1; border.color: "#55000000"
                    }
                }
            }
        }

        // Track Metadata & Hi-Res Audio Specs
        Column {
            width: Math.min(340, Math.max(180, stage.width * 0.38))
            anchors.verticalCenter: parent.verticalCenter
            spacing: 12

            Row {
                spacing: 6
                Rectangle {
                    height: 22; width: hrTxt.implicitWidth + 14; radius: 6
                    color: stage.isHiRes ? "#30f59e0b" : (stage.isLossless ? "#283b82f6" : "#24ffffff")
                    border.width: 1; border.color: stage.isHiRes ? "#f59e0b" : (stage.isLossless ? "#60a5fa" : "#38ffffff")
                    Text {
                        id: hrTxt
                        anchors.centerIn: parent
                        text: stage.isHiRes ? "HI-RES LOSSLESS" : (stage.isLossless ? "CD LOSSLESS" : stage.codecUpper)
                        color: stage.isHiRes ? "#fbbf24" : (stage.isLossless ? "#93c5fd" : "#e2e6ef")
                        font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold
                    }
                }
                Rectangle {
                    visible: (player.mediaInfo.audioSampleRate || 0) > 0
                    height: 22; width: srTxt.implicitWidth + 14; radius: 6
                    color: "#20ffffff"; border.width: 1; border.color: "#32ffffff"
                    Text {
                        id: srTxt
                        anchors.centerIn: parent
                        text: ((player.mediaInfo.audioSampleRate || 48000) / 1000.0).toFixed(1) + " kHz"
                            + ((player.mediaInfo.audioBitDepth || 0) > 0 ? (" · " + player.mediaInfo.audioBitDepth + "-bit") : "")
                            + " · " + (player.mediaInfo.audioChannels || "stereo")
                        color: "#cfd5e0"
                        font.family: Theme.fontMono; font.pixelSize: 10
                    }
                }
                // GPU-only 4-bar playback level indicator (Scale transform — ZERO layout reflow!)
                Row {
                    visible: player.hasMedia
                    spacing: 3
                    height: 16
                    anchors.verticalCenter: parent.verticalCenter
                    Repeater {
                        model: [
                            { lo: 0.25, hi: 0.82, dur: 520 },
                            { lo: 0.36, hi: 1.00, dur: 430 },
                            { lo: 0.30, hi: 0.75, dur: 610 },
                            { lo: 0.25, hi: 0.94, dur: 470 }
                        ]
                        Rectangle {
                            required property var modelData
                            width: 2.5
                            height: 16
                            radius: 1.25
                            color: stage.isHiRes ? "#fbbf24" : "#93c5fd"
                            transform: Scale {
                                id: eqScale
                                origin.y: 8
                                yScale: stage.spinning ? modelData.hi : modelData.lo
                                SequentialAnimation on yScale {
                                    running: stage.spinning
                                    loops: Animation.Infinite
                                    NumberAnimation { from: modelData.lo; to: modelData.hi; duration: modelData.dur; easing.type: Easing.InOutSine }
                                    NumberAnimation { from: modelData.hi; to: modelData.lo; duration: modelData.dur; easing.type: Easing.InOutSine }
                                }
                            }
                        }
                    }
                }
            }

            Text {
                width: parent.width
                text: player.mediaTitle || "无损音频播放"
                color: "#ffffff"
                font.family: Theme.fontSans; font.pixelSize: 22; font.weight: Font.Bold
                wrapMode: Text.Wrap; maximumLineCount: 2; elide: Text.ElideRight
            }

            Text {
                visible: (player.mediaInfo.audioArtist || "").length > 0 || (player.mediaInfo.audioAlbum || "").length > 0
                width: parent.width
                text: {
                    var parts = []
                    if (player.mediaInfo.audioArtist) parts.push(player.mediaInfo.audioArtist)
                    if (player.mediaInfo.audioAlbum) parts.push(player.mediaInfo.audioAlbum)
                    if ((player.mediaInfo.audioBitrateKbps || 0) > 0) parts.push(Math.round(player.mediaInfo.audioBitrateKbps) + " kbps")
                    return parts.join(" · ")
                }
                color: "#cfd5e0"
                font.family: Theme.fontSans; font.pixelSize: 13; elide: Text.ElideRight
            }

            Text {
                width: parent.width
                text: {
                    var ch = String(player.mediaInfo.audioChannels || "").toLowerCase()
                    var chDesc = (ch === "mono" || ch === "1") ? "单声道直通"
                               : (ch.indexOf("5.1") >= 0 || ch.indexOf("7.1") >= 0 ? (ch + " 环绕直通") : "立体声直通")
                    return "PipeWire 原生音频链路 · "
                        + (pipewire.passthroughEnabled ? "HDMI 源码直通"
                           : (pipewire.spatialProfile === "headphones-hrtf" ? "耳机双耳交叉声场" : chDesc))
                }
                color: "#9aa2b1"
                font.family: Theme.fontSans; font.pixelSize: 12; wrapMode: Text.Wrap
            }

            // Synced Rolling .lrc / Embedded Lyrics Stage (click any line to seek!)
            Rectangle {
                visible: player.hasLyrics
                width: parent.width
                height: Math.min(184, Math.max(116, stage.height * 0.28))
                radius: 12
                color: "#22ffffff"
                border.width: 1; border.color: "#1effffff"
                clip: true

                ListView {
                    id: lyricsList
                    anchors.fill: parent
                    anchors.margins: 10
                    spacing: 6
                    clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    highlightFollowsCurrentItem: true
                    highlightMoveDuration: Theme.reducedMotion ? 0 : 280
                    preferredHighlightBegin: height * 0.35
                    preferredHighlightEnd: height * 0.55
                    highlightRangeMode: ListView.ApplyRange
                    currentIndex: player.currentLyricIndex >= 0 ? player.currentLyricIndex : 0
                    model: player.lyricsLines

                    delegate: Item {
                        required property int index
                        required property var modelData
                        readonly property bool isCurrent: index === player.currentLyricIndex
                        width: lyricsList.width
                        height: Math.max(24, lyrTxt.implicitHeight + 4)

                        Text {
                            id: lyrTxt
                            anchors.left: parent.left; anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            text: modelData.text || ""
                            color: parent.isCurrent ? "#ffffff" : "#80cfd5e0"
                            font.family: Theme.fontSans
                            font.pixelSize: parent.isCurrent ? 14 : 12
                            font.weight: parent.isCurrent ? Font.DemiBold : Font.Normal
                            wrapMode: Text.Wrap
                            Behavior on color { enabled: !Theme.reducedMotion; ColorAnimation { duration: Theme.durBase } }
                        }

                        MouseArea {
                            anchors.fill: parent
                            cursorShape: Qt.PointingHandCursor
                            onClicked: player.seekAbsolute(modelData.timeSec || 0)
                        }
                    }
                }
            }
        }
    }
}
