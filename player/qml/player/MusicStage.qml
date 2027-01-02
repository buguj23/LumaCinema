pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// LumaCinema v0.6 — Physical Vinyl Turntable + Sliding Cardboard Sleeve + Real PipeWire 16-Band RT Spectrum
Item {
    id: stage
    anchors.fill: parent

    property bool foreground: true
    readonly property bool windowActive: stage.Window.active
    readonly property bool stageVisible: foreground && visible && windowActive
    readonly property bool spinning: stageVisible && Player.hasMedia && !Player.paused && !Player.eofReached && !Theme.reducedMotion
    readonly property bool wantSpectrum: stageVisible && Player.hasMedia && !Player.paused && !Player.eofReached && PipeWire && PipeWire.spectrumEnabled

    function syncSpinAnimation() {
        if (spinning) {
            if (!discSpinAnim.running) {
                const cur = ((vinylDisc.rotation % 360) + 360) % 360
                discSpinAnim.from = cur
                discSpinAnim.to = cur + 360
                discSpinAnim.start()
            }
        } else if (discSpinAnim.running) {
            discSpinAnim.stop()
        }
    }

    onSpinningChanged: syncSpinAnimation()
    onWantSpectrumChanged: {
        if (PipeWire) PipeWire.setSpectrumActive(wantSpectrum)
    }
    Component.onCompleted: {
        syncSpinAnimation()
        if (PipeWire) PipeWire.setSpectrumActive(wantSpectrum)
        syncStageAmbient()
    }
    Component.onDestruction: {
        discSpinAnim.stop()
        if (PipeWire) PipeWire.setSpectrumActive(false)
    }
    readonly property string codecUpper: (Player.mediaInfo.audioCodec || "AUDIO").toUpperCase()
    readonly property bool isLossless: codecUpper === "FLAC" || codecUpper === "ALAC" || codecUpper === "PCM_S16LE"
                                    || codecUpper === "PCM_S24LE" || codecUpper === "WAV" || codecUpper === "DSD"
                                    || codecUpper === "APE" || codecUpper === "WAVPACK"
    readonly property bool isHiRes: !!Player.mediaInfo.isHiResAudio

    readonly property var matchedLibraryItem: {
        var cur = Player.currentPath || ""
        var catalog = (Hub.allLibraryItems && Hub.allLibraryItems.length > 0) ? Hub.allLibraryItems : Hub.libraryItems
        if (cur.length === 0 || !catalog) return null
        for (let i = 0; i < catalog.length; ++i) {
            if (catalog[i].path === cur) return catalog[i]
        }
        return null
    }
    function syncStageAmbient() {
        if (!stage.visible) return
        const accent = (stage.matchedLibraryItem && stage.matchedLibraryItem.accentColor)
                       ? stage.matchedLibraryItem.accentColor : ""
        Theme.setAmbientOrDefault(accent)
    }
    onMatchedLibraryItemChanged: syncStageAmbient()
    onVisibleChanged: if (visible) syncStageAmbient()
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

        // Turntable Platter + Sliding Cardboard LP Sleeve + Articulated Tonearm
        Item {
            id: turntableAssembly
            readonly property real discSize: Math.min(256, Math.max(176, stage.height * 0.54))
            readonly property bool showSleeve: stage.albumArtUrl.length > 0 && stage.width >= 760
            width: showSleeve ? (discSize + 88) : discSize
            height: discSize
            anchors.verticalCenter: parent.verticalCenter

            // Physical LP Cardboard Jacket (vinyl slides gracefully out when playing!)
            Rectangle {
                id: lpSleeve
                visible: turntableAssembly.showSleeve
                z: 4
                anchors.left: parent.left
                anchors.verticalCenter: parent.verticalCenter
                width: turntableAssembly.discSize * 0.94
                height: width
                radius: 6
                color: "#12141a"
                border.width: 1
                border.color: "#38ffffff"

                // Spine wear crease on left edge of cardboard jacket
                Rectangle {
                    x: 8; anchors.top: parent.top; anchors.bottom: parent.bottom
                    width: 1; color: "#28ffffff"; z: 3
                }
                // Overhead specular rim
                Rectangle {
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                    anchors.leftMargin: 6; anchors.rightMargin: 6; anchors.topMargin: 1
                    height: 1; color: "#36ffffff"; z: 3
                }

                RoundedImage {
                    anchors.fill: parent; anchors.margins: 1; radius: 5
                    source: stage.albumArtUrl
                    maxDecodeWidth: 420
                }

                // Right opening shadow mouth where vinyl slides out
                Rectangle {
                    anchors.right: parent.right; anchors.top: parent.top; anchors.bottom: parent.bottom
                    width: 12; radius: 4
                    gradient: Gradient {
                        orientation: Gradient.Horizontal
                        GradientStop { position: 0.0; color: "#00000000" }
                        GradientStop { position: 1.0; color: "#88000000" }
                    }
                }
            }

            // Sliding Vinyl Platter Group (glides out from sleeve when spinning via GPU Translate)
            Item {
                id: platterGroup
                z: 2
                width: turntableAssembly.discSize
                height: turntableAssembly.discSize
                anchors.verticalCenter: parent.verticalCenter
                x: turntableAssembly.showSleeve ? 54 : 0
                transform: Translate {
                    x: (turntableAssembly.showSleeve && stage.spinning) ? 34 : 0
                    Behavior on x { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durSheet; easing.type: Theme.easeOutEmphasized } }
                }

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
                        onClicked: Player.togglePause()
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
                        running: false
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
                            model: [0.88, 0.78, 0.68, 0.58, 0.48]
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

                        // Center Album Label
                        Rectangle {
                            id: centerLabel
                            anchors.centerIn: parent
                            width: parent.width * (stage.albumArtUrl.length > 0 ? 0.46 : 0.36)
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
                    z: 6
                    width: 24; height: 24
                    anchors.top: parent.top; anchors.right: parent.right
                    anchors.topMargin: 6; anchors.rightMargin: 6
                    rotation: stage.spinning ? 20 : -14
                    Behavior on rotation { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durSlow; easing.type: Easing.OutCubic } }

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
                    visible: (Player.mediaInfo.audioSampleRate || 0) > 0
                    height: 22; width: srTxt.implicitWidth + 14; radius: 6
                    color: "#20ffffff"; border.width: 1; border.color: "#32ffffff"
                    Text {
                        id: srTxt
                        anchors.centerIn: parent
                        text: ((Player.mediaInfo.audioSampleRate || 48000) / 1000.0).toFixed(1) + " kHz"
                            + ((Player.mediaInfo.audioBitDepth || 0) > 0 ? (" · " + Player.mediaInfo.audioBitDepth + "-bit") : "")
                            + " · " + (Player.mediaInfo.audioChannels || "stereo")
                        color: "#cfd5e0"
                        font.family: Theme.fontMono; font.pixelSize: 10
                    }
                }
                // Live PipeWire momentary LUFS readout
                Rectangle {
                    visible: Player.hasMedia && PipeWire && PipeWire.spectrumActive
                    height: 22; width: lufsTxt.implicitWidth + 12; radius: 6
                    color: "#1c090a0d"; border.width: 1; border.color: "#26ffffff"
                    Text {
                        id: lufsTxt
                        anchors.centerIn: parent
                        text: (PipeWire.momentaryLufs > -68 ? PipeWire.momentaryLufs.toFixed(1) : "-∞") + " LUFS"
                        color: PipeWire.peakDbfs > -1.0 ? "#f87171" : "#9aa2b1"
                        font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.DemiBold
                    }
                }
            }

            // Real PipeWire 16-Band RT Goertzel Audio Spectrum (GPU Scale transform, zero fake animations!)
            Rectangle {
                visible: Player.hasMedia
                width: parent.width
                height: 36
                radius: 8
                color: "#2206070a"
                border.width: 1; border.color: "#1effffff"

                Row {
                    anchors.left: parent.left; anchors.right: parent.right
                    anchors.bottom: parent.bottom; anchors.top: parent.top
                    anchors.leftMargin: 10; anchors.rightMargin: 10
                    anchors.topMargin: 6; anchors.bottomMargin: 6
                    spacing: 4

                    Repeater {
                        model: 16
                        Item {
                            id: itemObj376
                            required property int index
                            readonly property real bandVal: (PipeWire && PipeWire.spectrumBands && PipeWire.spectrumBands.length > index)
                                    ? Math.max(0.06, Math.min(1.0, Number(PipeWire.spectrumBands[index]) || 0.06))
                                    : 0.06
                            width: Math.max(4, Math.floor((parent.width - 15 * 4) / 16))
                            height: parent.height

                            Rectangle {
                                id: spectrumBar
                                anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
                                height: parent.height
                                radius: 2
                                color: stage.isHiRes ? "#f5b841" : (stage.isLossless ? "#74b0ff" : "#e5e6e8")
                                opacity: 0.35 + itemObj376.bandVal * 0.65
                                transform: Scale {
                                    origin.y: spectrumBar.height
                                    yScale: itemObj376.bandVal
                                }
                            }
                        }
                    }
                }
            }

            Text {
                width: parent.width
                text: Player.mediaTitle || "无损音频播放"
                color: "#ffffff"
                font.family: Theme.fontSans; font.pixelSize: 22; font.weight: Font.Bold
                wrapMode: Text.Wrap; maximumLineCount: 2; elide: Text.ElideRight
            }

            Text {
                visible: (Player.mediaInfo.audioArtist || "").length > 0 || (Player.mediaInfo.audioAlbum || "").length > 0
                width: parent.width
                text: {
                    var parts = []
                    if (Player.mediaInfo.audioArtist) parts.push(Player.mediaInfo.audioArtist)
                    if (Player.mediaInfo.audioAlbum) parts.push(Player.mediaInfo.audioAlbum)
                    if ((Player.mediaInfo.audioBitrateKbps || 0) > 0) parts.push(Math.round(Player.mediaInfo.audioBitrateKbps) + " kbps")
                    return parts.join(" · ")
                }
                color: "#cfd5e0"
                font.family: Theme.fontSans; font.pixelSize: 13; elide: Text.ElideRight
            }

            Text {
                width: parent.width
                text: {
                    var ch = String(Player.mediaInfo.audioChannels || "").toLowerCase()
                    var chDesc = (ch === "mono" || ch === "1") ? "单声道直通"
                               : (ch.indexOf("5.1") >= 0 || ch.indexOf("7.1") >= 0 ? (ch + " 环绕直通") : "立体声直通")
                    return "PipeWire 原生音频链路 · "
                        + (PipeWire.passthroughEnabled ? "HDMI 源码直通"
                           : (PipeWire.spatialProfile === "headphones-hrtf" ? "耳机双耳交叉声场" : chDesc))
                }
                color: "#9aa2b1"
                font.family: Theme.fontSans; font.pixelSize: 12; wrapMode: Text.Wrap
            }

            // Synced Rolling .lrc / Embedded Lyrics Stage (click any line to seek!)
            Rectangle {
                visible: Player.hasLyrics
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
                    currentIndex: Player.currentLyricIndex >= 0 ? Player.currentLyricIndex : 0
                    model: Player.lyricsLines

                    delegate: Item {
                        id: itemObj459
                        required property int index
                        required property var modelData
                        readonly property bool isCurrent: index === Player.currentLyricIndex
                        width: lyricsList.width
                        height: Math.max(24, lyrTxt.implicitHeight + 4)

                        Text {
                            id: lyrTxt
                            anchors.left: parent.left; anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            text: itemObj459.modelData.text || ""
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
                            onClicked: Player.seekAbsolute(itemObj459.modelData.timeSec || 0)
                        }
                    }
                }
            }
        }
    }
}
