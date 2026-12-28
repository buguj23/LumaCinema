pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// 首页单张全幅 Hero 背景（替代旧拼贴照片墙）：
//   - 未观看 / 未生成票根 / 未看完：默认展示电影海报（横版 fanart 优先，其次封装封面）。
//     元数据未封装海报（无本地海报/仅有自动抽帧缓存）时，每次启动随机位置截取一帧静帧。
//   - 已看完且已生成票根：优先展示纪念票根的高清静帧。
//   - 静态全幅铺满，无任何鼠标视差、漂移或步进器。
Item {
    id: root

    property var item: null
    property var tickets: []
    property color paper: Theme.darkMode ? "#11181b" : "#e8e5e1"
    property bool darkMode: Theme.darkMode
    property bool reducedMotion: false

    signal playRequested(var item)

    function localUrl(p) {
        var s = p ? String(p) : ""
        if (s.length === 0) return ""
        return s.indexOf("/") === 0 ? ("file://" + s) : s
    }

    function isAutoThumb(p) {
        return /\/thumb_[0-9a-f]{16}\.jpg$/i.test(String(p || ""))
    }

    readonly property var matchedTicket: {
        if (!item || !item.path) return null
        var p = String(item.path)
        var arr = root.tickets || []
        for (var i = 0; i < arr.length; ++i) {
            var t = arr[i]
            if (!t) continue
            var tp = String(t.path || t.mediaPath || "")
            if (tp === p) return t
        }
        return null
    }

    readonly property bool watchedFinished: {
        if (!item) return false
        return !!item.isWatched && Number(item.resumeSec || 0) < 2
    }

    readonly property bool useTicketStill: !!(watchedFinished && matchedTicket
                                              && matchedTicket.stillPath
                                              && String(matchedTicket.stillPath).length > 0)

    // Session-scoped random stills: picked once per app launch per media path so every
    // new launch gets a fresh random frame while navigating within a session stays stable.
    property var sessionStills: ({})
    property string pendingStillPath: ""
    property real pendingStillTs: -1
    property bool retriedStill: false

    function needsRandomStill(it) {
        if (!it || useTicketStill) return false
        if (it.backdropPath && String(it.backdropPath).length > 0) return false
        var pp = String(it.posterPath || "")
        // Non-thumb cache path = local artwork poster packaged alongside the film.
        if (pp.length > 0 && !isAutoThumb(pp)) return false
        return true
    }

    function requestSessionStill(it) {
        if (!needsRandomStill(it)) return
        var p = String(it.path || "")
        if (!p.length || sessionStills[p]) return
        var dur = Number(it.durationSec || 0)
        var span = dur > 30 ? dur : 90
        var lo = dur > 30 ? Math.max(2, span * 0.15) : Math.max(3, span * 0.15)
        var hi = dur > 30 ? span * 0.70 : span * 0.60
        var ts = Math.round((lo + Math.random() * Math.max(1, hi - lo)) * 10) / 10
        pendingStillPath = p
        pendingStillTs = ts
        retriedStill = false
        Hub.extractSingleFrame(p, ts)
    }

    Connections {
        target: Hub
        function onSingleFrameReady(ok, imagePath, timestampSec) {
            if (!root.pendingStillPath) return
            if (Math.abs(Number(timestampSec) - root.pendingStillTs) > 1.0) return
            if (!ok || !imagePath) {
                // Short clip / trailer or timestamp past EOF: retry once nearer the start.
                if (!root.retriedStill && root.pendingStillTs > 4) {
                    root.retriedStill = true
                    root.pendingStillTs = Math.max(0.5, root.pendingStillTs * 0.25)
                    Hub.extractSingleFrame(root.pendingStillPath, root.pendingStillTs)
                } else {
                    root.pendingStillPath = ""
                }
                return
            }
            if (Math.abs(Number(timestampSec) - root.pendingStillTs) > 1.0) return
            var map = root.sessionStills
            map[root.pendingStillPath] = String(imagePath)
            root.sessionStills = map
            root.pendingStillPath = ""
        }
    }

    onItemChanged: Qt.callLater(function() { root.requestSessionStill(root.item) })

    readonly property string heroSourcePath: {
        if (!item) return ""
        if (useTicketStill) return String(matchedTicket.stillPath)
        if (item.backdropPath && String(item.backdropPath).length > 0) return String(item.backdropPath)
        var st = sessionStills[String(item.path || "")]
        if (st) return String(st)
        if (item.posterPath && String(item.posterPath).length > 0) return String(item.posterPath)
        return ""
    }

    readonly property bool isPortraitArt: {
        if (useTicketStill || !item || !item.posterPath) return false
        if (item.backdropPath && String(item.backdropPath).length > 0) return false
        if (heroSourcePath !== String(item.posterPath)) return false
        return !isAutoThumb(item.posterPath)
    }

    Rectangle {
        anchors.fill: parent
        color: root.paper
    }

    Image {
        id: heroImg
        anchors.fill: parent
        source: root.localUrl(root.heroSourcePath)
        fillMode: Image.PreserveAspectCrop
        verticalAlignment: root.isPortraitArt ? Image.AlignTop : Image.AlignVCenter
        asynchronous: true
        cache: true
        smooth: true
        opacity: status === Image.Ready ? 1.0 : 0.0
        Behavior on opacity {
            enabled: !root.reducedMotion
            NumberAnimation { duration: 420; easing.type: Easing.OutCubic }
        }

        // Gentle click-to-play on background double-click (single click selects nothing unexpected)
        MouseArea {
            anchors.fill: parent
            enabled: root.heroSourcePath.length > 0
            onDoubleClicked: if (root.item) root.playRequested(root.item)
        }
    }

    // Top & bottom scrims keep filter pills, serif title and Play/Info buttons legible
    Rectangle {
        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
        height: 144
        gradient: Gradient {
            GradientStop { position: 0.0; color: root.paper }
            GradientStop { position: 0.45; color: Qt.rgba(root.paper.r, root.paper.g, root.paper.b, 0.72) }
            GradientStop { position: 1.0; color: Qt.rgba(root.paper.r, root.paper.g, root.paper.b, 0) }
        }
    }
    Rectangle {
        anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
        height: 260
        gradient: Gradient {
            GradientStop { position: 0.0; color: Qt.rgba(root.paper.r, root.paper.g, root.paper.b, 0) }
            GradientStop { position: 0.42; color: Qt.rgba(root.paper.r, root.paper.g, root.paper.b, 0.74) }
            GradientStop { position: 0.75; color: Qt.rgba(root.paper.r, root.paper.g, root.paper.b, 0.95) }
            GradientStop { position: 1.0; color: root.paper }
        }
    }

    Component.onCompleted: root.requestSessionStill(root.item)
}
