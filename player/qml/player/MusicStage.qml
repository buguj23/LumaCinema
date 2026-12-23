import QtQuick

// MyPlayerGO-inspired Spinning Vinyl Record Turntable + Animated Tonearm for Audio-Only Playback (FLAC/WAV/MP3/OPUS/DSF)
Item {
    id: stage
    anchors.fill: parent

    readonly property bool spinning: visible && player.hasMedia && !player.paused && !player.eofReached
    readonly property string codecUpper: (player.mediaInfo.audioCodec || "AUDIO").toUpperCase()
    readonly property bool isLossless: codecUpper === "FLAC" || codecUpper === "ALAC" || codecUpper === "PCM_S16LE"
                                    || codecUpper === "PCM_S24LE" || codecUpper === "WAV" || codecUpper === "DSD"
                                    || codecUpper === "APE" || codecUpper === "WAVPACK"

    Rectangle {
        anchors.fill: parent
        gradient: Gradient {
            GradientStop { position: 0.0; color: "#0c0e13" }
            GradientStop { position: 0.55; color: "#12151e" }
            GradientStop { position: 1.0; color: "#090a0e" }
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

            // Outer Platter Shadow Ring
            Rectangle {
                anchors.fill: parent
                radius: width / 2
                color: "#08090c"
                border.width: 2
                border.color: "#22ffffff"
            }

            // Rotating Vinyl Disc
            Item {
                id: vinylDisc
                anchors.fill: parent
                anchors.margins: 8

                RotationAnimation on rotation {
                    from: 0
                    to: 360
                    duration: 12000
                    loops: Animation.Infinite
                    running: stage.spinning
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

                    // Center Album Label
                    Rectangle {
                        anchors.centerIn: parent
                        width: parent.width * 0.36
                        height: width
                        radius: width / 2
                        color: stage.isLossless ? "#d97706" : Theme.accent
                        border.width: 2
                        border.color: "#44ffffff"

                        // Inner engraved ring
                        Rectangle {
                            anchors.centerIn: parent
                            width: parent.width * 0.78
                            height: width
                            radius: width / 2
                            color: "transparent"
                            border.width: 1
                            border.color: "#40ffffff"
                        }

                        Text {
                            anchors.horizontalCenter: parent.horizontalCenter
                            anchors.top: parent.top
                            anchors.topMargin: Math.round(parent.height * 0.17)
                            text: stage.isLossless ? "HI-RES" : "LUMA"
                            color: "#f8fafc"
                            font.family: Theme.fontMono
                            font.pixelSize: Math.max(8, Math.round(parent.width * 0.12))
                            font.weight: Font.Bold
                        }

                        Text {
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
                            border.width: 2; border.color: "#b8c0ce"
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
                    color: stage.isLossless ? "#30f59e0b" : "#24ffffff"
                    border.width: 1; border.color: stage.isLossless ? "#f59e0b" : "#38ffffff"
                    Text {
                        id: hrTxt
                        anchors.centerIn: parent
                        text: stage.isLossless ? "HI-RES LOSSLESS" : stage.codecUpper
                        color: stage.isLossless ? "#fbbf24" : "#e2e6ef"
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
                        text: ((player.mediaInfo.audioSampleRate || 48000) / 1000.0).toFixed(1) + " kHz · " + (player.mediaInfo.audioChannels || "stereo")
                        color: "#cfd5e0"
                        font.family: Theme.fontMono; font.pixelSize: 10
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
                width: parent.width
                text: "PipeWire 原生音频链路 · "
                    + (pipewire.passthroughEnabled ? "HDMI 源码直通"
                       : (pipewire.spatialProfile === "headphones-hrtf" ? "耳机双耳交叉声场" : "直通立体声"))
                color: "#9aa2b1"
                font.family: Theme.fontSans; font.pixelSize: 12; wrapMode: Text.Wrap
            }
        }
    }
}
