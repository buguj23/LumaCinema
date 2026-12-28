pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Cinematic gallery photo wall hero:
//   - Mixes film backdrops + scrapbook stills (full wall even with a tiny library)
//   - Ivory archival print mats, soft shadows, gentle Dutch-angle gallery plane
//   - Slow counter-drifting columns, one lit color focus print, others softly veiled
//   - Folia-style staggered uncover on entry; click to select, double-click to play
Item {
    id: root

    property var items: []
    property var frames: []
    property int selectedIndex: 0
    property color accent: "#c5a16b"
    property color paper: "#11181b"
    property color surface: "#172024"
    property bool darkMode: true
    property bool reducedMotion: false
    property bool wallActive: true

    signal filmSelected(int index)
    signal playRequested(var item)

    readonly property color wallBg: darkMode ? "#0d1316" : "#e6e2db"
    readonly property color matColor: darkMode ? "#f2eee5" : "#fcfbf7"

    property string focusedKey: ""
    property bool internalSelect: false
    property real clockSec: 0
    property real revealP: 0

    NumberAnimation on clockSec {
        from: 0
        to: 86400
        duration: 86400000
        loops: Animation.Infinite
        running: true
        paused: !root.wallActive || root.reducedMotion
    }

    NumberAnimation {
        id: revealAnim
        target: root
        property: "revealP"
        from: 0
        to: 1
        duration: 900
        easing.type: Easing.OutQuint
    }

    function triggerReveal() {
        if (root.reducedMotion) { root.revealP = 1; return }
        revealAnim.restart()
    }

    function gcd(a, b) {
        a = Math.abs(a); b = Math.abs(b)
        while (b !== 0) { var t = b; b = a % b; a = t }
        return a
    }
    function artUrl(p) {
        if (!p) return ""
        var s = String(p)
        if (s.length === 0) return ""
        return s.indexOf("/") === 0 ? ("file://" + s) : s
    }
    function isTooDarkFrame(f) {
        var pal = f && f.palette
        if (!pal || !pal.length) return false
        var maxL = 0
        for (var i = 0; i < pal.length; ++i) {
            var c = Qt.color(String(pal[i]))
            var l = 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b
            if (l > maxL) maxL = l
        }
        return maxL < 0.08
    }

    readonly property var pool: {
        var out = []
        var seen = ({})
        var list = root.items || []
        for (var i = 0; i < list.length && i < 80; ++i) {
            var it = list[i]
            if (!it) continue
            var u = root.artUrl(it.backdropPath || it.posterPath || "")
            if (u.length > 0 && !seen[u]) {
                seen[u] = true
                out.push({ url: u, mediaIndex: i })
            }
        }
        if (out.length < 18) {
            var paths = {}
            for (var k = 0; k < list.length; ++k) {
                if (list[k] && list[k].path) paths[String(list[k].path)] = k
            }
            var fr = root.frames || []
            for (var j = 0; j < fr.length; ++j) {
                var f = fr[j]
                if (!f || !f.imagePath || isTooDarkFrame(f)) continue
                var mp = String(f.mediaPath || "")
                var mi = (mp in paths) ? paths[mp] : -1
                if (mi < 0) {
                    if (list.length === 1) mi = 0
                    else continue
                }
                var fu = root.artUrl(f.imagePath)
                if (fu.length > 0 && !seen[fu]) {
                    seen[fu] = true
                    out.push({ url: fu, mediaIndex: mi })
                }
            }
            for (var m = 0; m < list.length; ++m) {
                var it2 = list[m]
                if (!it2) continue
                var pu = root.artUrl(it2.posterPath || "")
                if (pu.length > 0 && !seen[pu]) {
                    seen[pu] = true
                    out.push({ url: pu, mediaIndex: m })
                }
            }
        }
        return out
    }

    function colSpeed(c) {
        var s = [13.0, -10.5, 9.0, -13.5, 11.0, -9.0, 12.0, -11.5]
        return s[c % s.length]
    }

    function strideFor(n) {
        if (n <= 1) return 1
        var cand = [7, 5, 3, 4, 9, 2, 1]
        for (var i = 0; i < cand.length; ++i) {
            if (cand[i] < n && gcd(cand[i], n) === 1) return cand[i]
        }
        return 1
    }

    function photoFor(c, slot) {
        var n = pool.length
        if (n === 0) return null
        var st = strideFor(n)
        var colStep = Math.max(1, Math.floor(n / Math.max(1, colCount)))
        return pool[(slot * st + c * colStep) % n]
    }

    function cardY(c, k) {
        var raw = k * pitch + colSpeed(c) * clockSec + colOffset(c) + pitch
        var m = ((raw % cycleH) + cycleH) % cycleH
        return -pitch + m
    }
    function colOffset(c) { return (c % 2) * (pitch * 0.5) + ((c * 41) % 53) }

    function syncFocusToSelection() {
        if (pool.length === 0) { focusedKey = ""; return }
        var targetC = Math.max(0, Math.min(colCount - 1, Math.round(colCount * 0.42)))
        var bestC = targetC, bestSlot = 0, bestScore = 1e12
        for (var c = 0; c < colCount; ++c) {
            for (var s = 0; s < rowsPerHalf; ++s) {
                var ph = photoFor(c, s)
                if (!ph) continue
                var y = cardY(c, s)
                var score = (ph.mediaIndex === selectedIndex ? 0 : 1000000)
                            + Math.abs(c - targetC) * 90
                            + Math.abs(y - planeH * 0.34)
                if (score < bestScore) { bestScore = score; bestSlot = s; bestC = c }
            }
        }
        focusedKey = bestC + ":" + bestSlot
    }

    onSelectedIndexChanged: if (!internalSelect) syncFocusToSelection()
    onPoolChanged: Qt.callLater(syncFocusToSelection)

    Rectangle { anchors.fill: parent; color: root.wallBg }

    // Soft studio wash behind prints
    Rectangle {
        anchors.fill: parent
        color: "transparent"
        gradient: Gradient {
            GradientStop { position: 0.0; color: root.darkMode ? "#00000000" : "#00000000" }
            GradientStop { position: 1.0; color: root.darkMode ? "#40000000" : "#18120a" }
        }
    }

    // Geometry shared by columns
    readonly property int colCount: width < 960 ? 5 : (width < 1360 ? 6 : 7)
    readonly property real gap: 26
    readonly property real matPx: 6
    readonly property real planeW: Math.round(width * 1.48)
    readonly property real planeH: Math.round(height * 1.64)
    readonly property real colW: Math.floor((planeW - (colCount - 1) * gap) / colCount)
    readonly property real imgW: colW - 2 * matPx
    readonly property real imgH: Math.round(imgW * 9 / 16)
    readonly property real cardH: imgH + 2 * matPx
    readonly property real pitch: cardH + gap
    readonly property int rowsPerHalf: Math.max(4, Math.ceil((planeH + pitch * 2) / pitch))
    readonly property real cycleH: rowsPerHalf * pitch
    property real parallaxX: 0
    property real parallaxY: 0
    Behavior on parallaxX { NumberAnimation { duration: 900; easing.type: Easing.OutCubic } }
    Behavior on parallaxY { NumberAnimation { duration: 900; easing.type: Easing.OutCubic } }

    Item {
        id: planeContainer
        width: root.planeW
        height: root.planeH
        x: (root.width - width) / 2 + root.parallaxX
        y: (root.height - height) / 2 + root.parallaxY
        rotation: -7
        transformOrigin: Item.Center

        Repeater {
            model: root.colCount
            delegate: Item {
                id: colItem
                required property int index
                x: index * (root.colW + root.gap)
                y: 0
                width: root.colW
                height: planeContainer.height

                Repeater {
                    model: root.rowsPerHalf + 1
                    delegate: Item {
                        id: cardSlot
                        required property int index
                        readonly property int slot: index % root.rowsPerHalf
                        readonly property var photo: root.photoFor(colItem.index, slot)
                        readonly property string slotKey: colItem.index + ":" + slot
                        readonly property bool isFocus: root.focusedKey === slotKey
                        readonly property bool isHover: cardMa.containsMouse
                        readonly property bool isLit: isFocus || isHover

                        // Local staggered entrance (Folia PICTURE timing)
                        readonly property real delayF: Math.min(0.55, (index * 0.032 + colItem.index * 0.045))
                        readonly property real localT: Math.max(0, Math.min(1, (root.revealP - delayF) / (1 - delayF)))

                        width: root.colW
                        height: root.cardH
                        y: root.cardY(colItem.index, index) + (1 - localT) * 30
                        opacity: localT
                        z: isHover ? 30 : (isFocus ? 20 : (index + 1))

                        // Soft layered print shadow (no FBO cost)
                        Rectangle {
                            x: -4; y: 12
                            width: parent.width + 8; height: parent.height
                            radius: 8
                            color: root.darkMode ? "#52000000" : "#2428141e"
                            opacity: cardSlot.isLit ? 1.0 : 0.6
                        }
                        Rectangle {
                            x: -2; y: 4
                            width: parent.width + 4; height: parent.height
                            radius: 5
                            color: root.darkMode ? "#66000000" : "#3828141e"
                        }

                        Item {
                            id: cardInner
                            anchors.fill: parent
                            scale: cardSlot.isHover ? 1.07 : (cardSlot.isFocus ? 1.05 : 1.0)
                            Behavior on scale { NumberAnimation { duration: 460; easing.type: Easing.OutQuint } }

                            // Archival ivory print body
                            Rectangle {
                                id: printBody
                                anchors.fill: parent
                                radius: 4
                                color: root.matColor

                                ArtImage {
                                    x: root.matPx; y: root.matPx
                                    width: root.imgW; height: root.imgH
                                    source: cardSlot.photo ? cardSlot.photo.url : ""
                                    radius: 2
                                    maxDim: 720
                                    skeletonColor: root.darkMode ? "#1b2327" : "#dcd7ce"
                                }

                                Rectangle {
                                    x: root.matPx; y: root.matPx
                                    width: root.imgW; height: 1
                                    color: "#28ffffff"
                                }
                            }

                            // Dimming veil for non-focused prints (soft dark veil in dark, warm paper fade in light)
                            Rectangle {
                                anchors.fill: parent
                                radius: 4
                                color: root.darkMode ? "#0a0f13" : root.paper
                                opacity: cardSlot.isLit ? 0.0 : (root.darkMode ? 0.50 : 0.44)
                                Behavior on opacity { NumberAnimation { duration: 420; easing.type: Easing.OutCubic } }
                            }

                            // Outer accent ring framing the ivory mat on lit print
                            Rectangle {
                                x: -3; y: -3
                                width: parent.width + 6; height: parent.height + 6
                                radius: 6
                                color: "transparent"
                                border.width: 3
                                border.color: root.accent
                                opacity: cardSlot.isLit ? 1.0 : 0.0
                                Behavior on opacity { NumberAnimation { duration: 320 } }
                            }

                            MouseArea {
                                id: cardMa
                                anchors.fill: parent
                                hoverEnabled: true
                                cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    if (!cardSlot.photo) return
                                    root.focusedKey = cardSlot.slotKey
                                    root.internalSelect = true
                                    root.filmSelected(cardSlot.photo.mediaIndex)
                                    root.internalSelect = false
                                }
                                onDoubleClicked: {
                                    if (!cardSlot.photo) return
                                    var arr = root.items || []
                                    var it = arr[cardSlot.photo.mediaIndex]
                                    if (it) root.playRequested(it)
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Optical parallax with cursor
    MouseArea {
        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.NoButton
        z: 35
        onPositionChanged: function(m) {
            if (root.reducedMotion || width <= 0 || height <= 0) return
            root.parallaxX = -(m.x / width - 0.5) * 26
            root.parallaxY = -(m.y / height - 0.5) * 20
        }
        onExited: { root.parallaxX = 0; root.parallaxY = 0 }
    }

    // Top & bottom scrims so existing hero typography & pills stay crisp
    Rectangle {
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
        height: 136
        z: 40
        gradient: Gradient {
            GradientStop { position: 0.0; color: root.paper }
            GradientStop { position: 0.45; color: Qt.rgba(root.paper.r, root.paper.g, root.paper.b, 0.72) }
            GradientStop { position: 1.0; color: Qt.rgba(root.paper.r, root.paper.g, root.paper.b, 0) }
        }
    }
    Rectangle {
        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
        height: 250
        z: 40
        gradient: Gradient {
            GradientStop { position: 0.0; color: Qt.rgba(root.paper.r, root.paper.g, root.paper.b, 0) }
            GradientStop { position: 0.42; color: Qt.rgba(root.paper.r, root.paper.g, root.paper.b, 0.74) }
            GradientStop { position: 0.75; color: Qt.rgba(root.paper.r, root.paper.g, root.paper.b, 0.95) }
            GradientStop { position: 1.0; color: root.paper }
        }
    }

    Component.onCompleted: {
        if (root.reducedMotion) root.revealP = 1
        else revealAnim.start()
        syncFocusToSelection()
    }
}
