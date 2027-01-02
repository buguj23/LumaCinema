pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema
import QtQuick.Layouts
import QtQuick.Dialogs

// LumaCinema v0.6 — Cinema Atelier Broadcast Live Tuner (IPTV)
// Edge-to-edge darkroom stage header, spring-expanding M3U subscription drawer,
// gliding group filter ribbon, and tactile broadcast channel grid.
Item {
    id: iptvView
    property string selectedGroup: "全部"
    property string searchQuery: ""
    property bool importDrawerOpen: Hub.iptvTotal === 0
    signal playChannel(string url, string name, string userAgent, string referrer)
    signal confirmClearIptv()
    signal browseLibraryRequested()

    Connections {
        target: Hub
        function onIptvImported(ok) {
            if (ok) {
                m3uInput.text = ""
                iptvView.importDrawerOpen = false
            }
        }
    }

    function applyExternalSearch(q) {
        searchQuery = q
        chanSearchIn.text = q
        Hub.refreshIptv(selectedGroup === "全部" ? "" : selectedGroup, q)
    }

    function formatEpgTime(isoStr) {
        var s = String(isoStr || "")
        if (s.length === 0) return ""
        var d = new Date(s)
        if (isNaN(d.getTime())) return ""
        var hh = d.getHours()
        var mm = d.getMinutes()
        return (hh < 10 ? "0" : "") + hh + ":" + (mm < 10 ? "0" : "") + mm
    }

    FileDialog {
        id: m3uFileDialog
        title: "选择本地 M3U / M3U8 直播源"
        nameFilters: ["M3U Playlists (*.m3u *.m3u8 *.txt)", "All Files (*)"]
        onAccepted: Hub.importIptv(selectedFile.toString())
    }

    Component {
        id: m3uDropZoneComp
        Rectangle {
            id: dzRoot
            property bool compact: false
            readonly property real zoneH: compact ? 54 : 66
            width: 380
            height: zoneH
            radius: 10
            color: dzDrop.containsDrag ? Theme.uiAccentSoft : (Theme.darkMode ? "#101317" : Theme.fieldBg)

            Canvas {
                id: dzCanvas
                anchors.fill: parent
                Connections { target: Theme; function onDarkModeChanged() { dzCanvas.requestPaint() } }
                Connections { target: Theme; function onUiAccentChanged() { dzCanvas.requestPaint() } }
                onPaint: {
                    var ctx = getContext("2d")
                    ctx.clearRect(0, 0, width, height)
                    var x = 1, y = 1, w = width - 2, h = height - 2, r = 9
                    ctx.beginPath()
                    ctx.moveTo(x + r, y)
                    ctx.lineTo(x + w - r, y)
                    ctx.arcTo(x + w, y, x + w, y + r, r)
                    ctx.lineTo(x + w, y + h - r)
                    ctx.arcTo(x + w, y + h, x + w - r, y + h, r)
                    ctx.lineTo(x + r, y + h)
                    ctx.arcTo(x, y + h, x, y + h - r, r)
                    ctx.lineTo(x, y + r)
                    ctx.arcTo(x, y, x + r, y, r)
                    ctx.closePath()
                    ctx.setLineDash([6, 4])
                    ctx.lineWidth = dzDrop.containsDrag ? 1.8 : 1.2
                    ctx.strokeStyle = dzDrop.containsDrag ? Theme.uiAccent
                                                          : Qt.rgba(Theme.uiAccent.r, Theme.uiAccent.g, Theme.uiAccent.b, 0.55)
                    ctx.stroke()
                }
            }
            onCompactChanged: dzCanvas.requestPaint()

            Row {
                anchors.centerIn: parent
                spacing: 8
                VectorIcon { name: "folder"; size: 16; color: dzDrop.containsDrag ? Theme.uiAccent : Theme.ink3; anchors.verticalCenter: parent.verticalCenter }
                Text {
                    text: dzDrop.containsDrag ? "松开即可导入 M3U / M3U8" : "拖拽 .m3u / .m3u8 文件到此处直接导入"
                    color: dzDrop.containsDrag ? Theme.uiAccent : Theme.ink2
                    font.family: Theme.fontSans; font.pixelSize: 12
                    anchors.verticalCenter: parent.verticalCenter
                }
            }

            DropArea {
                id: dzDrop
                anchors.fill: parent
                onEntered: function(drag) { dzCanvas.requestPaint() }
                onExited: dzCanvas.requestPaint()
                onDropped: function(drop) {
                    dzCanvas.requestPaint()
                    var urls = drop.urls || []
                    var handled = false
                    for (var i = 0; i < urls.length; ++i) {
                        var u = String(urls[i]).toLowerCase()
                        if (u.endsWith(".m3u") || u.endsWith(".m3u8")) {
                            Hub.importIptv(String(urls[i]))
                            handled = true
                        }
                    }
                    if (!handled && drop.hasText && drop.text.indexOf("#EXTM3U") !== -1) {
                        Hub.importIptv(drop.text)
                        handled = true
                    }
                    if (handled) drop.accept(Qt.AcceptAction)
                    else drop.accept(Qt.IgnoreAction)
                }
            }
        }
    }

    Timer {
        id: chanSearchDebounce
        interval: 180
        onTriggered: Hub.refreshIptv(iptvView.selectedGroup === "全部" ? "" : iptvView.selectedGroup, iptvView.searchQuery)
    }

    readonly property real pagePad: 28
    readonly property int gridCols: Math.max(1, Math.floor((Math.max(360, width - pagePad * 2) + 16) / 316))
    readonly property real tileW: Math.floor((Math.max(360, width - pagePad * 2) - (gridCols - 1) * 16) / gridCols)

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // 1. Full-Bleed Broadcast Header
        AtelierPageHeader {
            Layout.fillWidth: true
            eyebrow: ""
            title: "直播频道"
            subtitle: Hub.iptvTotal > 0
                      ? ("当前显示 " + Hub.iptvModel.count + " / 共 " + Hub.iptvTotal + " 个频道 · " + Math.max(1, Hub.iptvGroups.length - 1) + " 个分组")
                      : "支持 HTTP/HTTPS M3U 订阅链接与本地播放列表"
            accentTint: "#1f4f5c"
            sidePadding: iptvView.pagePad

            // Header Actions
            IconButton {
                iconName: iptvView.importDrawerOpen ? "close" : "plus"
                label: iptvView.importDrawerOpen ? "收起导入" : "导入直播源"
                compact: true; onDarkSurface: Theme.darkMode; accentFilled: !iptvView.importDrawerOpen; outlined: iptvView.importDrawerOpen
                onClicked: iptvView.importDrawerOpen = !iptvView.importDrawerOpen
            }
            IconButton {
                visible: Hub.iptvTotal > 0
                iconName: "refresh"
                label: Hub.iptvEpgRefreshing ? "更新节目单…" : "刷新节目单"
                enabled: !Hub.iptvEpgRefreshing
                compact: true; onDarkSurface: Theme.darkMode; outlined: true
                onClicked: Hub.refreshIptvEpg()
            }
            IconButton {
                visible: Hub.iptvTotal > 0
                iconName: "trash"; label: "清空"; compact: true; onDarkSurface: Theme.darkMode; outlined: true
                onClicked: iptvView.confirmClearIptv()
            }
        }

        // 2. Main Darkroom Body
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: iptvView.pagePad
            Layout.rightMargin: iptvView.pagePad
            Layout.topMargin: 16
            Layout.bottomMargin: 20
            spacing: 16

            // Collapsible Spring-Animated M3U Import Drawer
            Item {
                Layout.fillWidth: true
                Layout.preferredHeight: iptvView.importDrawerOpen ? (impCol.implicitHeight + 32) : 0
                clip: true
                opacity: iptvView.importDrawerOpen ? 1.0 : 0.0
                Behavior on Layout.preferredHeight { enabled: !Theme.reducedMotion; NumberAnimation { duration: 320; easing.type: Easing.OutExpo } }
                Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }

                Rectangle {
                    anchors.fill: parent
                    radius: 14
                    color: Theme.darkMode ? "#cc13161c" : Theme.bgRaised
                    border.width: 1; border.color: Theme.borderStrong

                    // Optical top specular hairline
                    Rectangle {
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                        anchors.leftMargin: 16; anchors.rightMargin: 16; anchors.topMargin: 1
                        height: 1; color: Theme.darkMode ? "#24ffffff" : "#40ffffff"
                    }

                    Column {
                        id: impCol
                        anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                        anchors.margins: 16; spacing: 12

                        Text {
                            text: "导入 M3U / M3U8 直播源（支持 HTTP/HTTPS 订阅链接、本地文件或多行 #EXTM3U）"
                            color: Theme.ink1; font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.DemiBold
                            wrapMode: Text.Wrap; width: parent.width
                        }

                        Rectangle {
                            width: parent.width; height: 60; radius: 8
                            color: Theme.fieldBg; border.width: 1
                            border.color: m3uInput.activeFocus ? Theme.uiAccent : Theme.borderSubtle
                            Behavior on border.color { ColorAnimation { duration: Theme.durFast } }
                            TextEdit {
                                id: m3uInput
                                anchors.fill: parent; anchors.margins: 10
                                color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 11
                                wrapMode: TextEdit.WrapAnywhere; clip: true
                                activeFocusOnTab: true
                                Accessible.role: Accessible.EditableText
                                Accessible.name: "M3U 订阅链接或播放列表文本"
                                Text {
                                    visible: m3uInput.text.length === 0
                                    text: "https://example.com/playlist.m3u 或直接粘贴多行 #EXTM3U 文本"
                                    color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                                }
                            }
                        }

                        Flow {
                            width: parent.width; spacing: 8
                            IconButton {
                                iconName: "plus"; label: "导入订阅 / 文本"; compact: true; accentFilled: true
                                enabled: m3uInput.text.trim().length > 0
                                onClicked: {
                                    if (m3uInput.text.trim().length > 0) Hub.importIptv(m3uInput.text)
                                }
                            }
                            IconButton { iconName: "folder"; label: "选择本地 M3U 文件"; compact: true; outlined: true; onClicked: m3uFileDialog.open() }
                        }
                        Loader {
                            width: parent.width
                            sourceComponent: m3uDropZoneComp
                            onLoaded: item.compact = true
                        }
                    }
                }
            }

            // Group Ribbon + Inline Search Capsule
            RowLayout {
                Layout.fillWidth: true
                Layout.preferredHeight: 34
                spacing: 12
                visible: Hub.iptvTotal > 0

                ListView {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 30
                    orientation: ListView.Horizontal
                    spacing: 6; clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    model: Hub.iptvGroups
                    delegate: Rectangle {
                        id: grpChip
                        required property string modelData
                        readonly property bool sel: iptvView.selectedGroup === modelData
                        height: 28; width: grpTxt.implicitWidth + 22; radius: 14
                        color: sel ? Theme.uiAccentSoft : (grpMa.containsMouse ? Theme.bgControl : "transparent")
                        border.width: 1
                        border.color: sel ? Theme.uiAccent
                                          : (grpMa.containsMouse ? Theme.borderStrong : Theme.borderSubtle)
                        scale: (grpMa.pressed && !Theme.reducedMotion) ? 0.95 : 1.0
                        Behavior on color { ColorAnimation { duration: Theme.durFast } }
                        Behavior on border.color { ColorAnimation { duration: Theme.durFast } }
                        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }

                        Text {
                            id: grpTxt; anchors.centerIn: parent
                            text: grpChip.modelData
                            color: grpChip.sel ? Theme.ink1 : Theme.ink2
                            font.family: Theme.fontSans; font.pixelSize: 12
                            font.weight: grpChip.sel ? Font.DemiBold : Font.Normal
                        }
                        MouseArea {
                            id: grpMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: {
                                iptvView.selectedGroup = grpChip.modelData
                                Hub.refreshIptv(grpChip.modelData === "全部" ? "" : grpChip.modelData, iptvView.searchQuery)
                            }
                        }
                    }
                }

                Rectangle {
                    Layout.preferredWidth: Math.min(240, iptvView.width * 0.34)
                    Layout.preferredHeight: 32; radius: 16
                    color: Theme.bgRaised; border.width: 1
                    border.color: chanSearchIn.activeFocus ? Theme.uiAccent : Theme.borderSubtle
                    Behavior on border.color { ColorAnimation { duration: Theme.durFast } }
                    Row {
                        anchors.fill: parent; anchors.leftMargin: 12; anchors.rightMargin: 12; spacing: 8
                        VectorIcon { name: "search"; size: 12; color: Theme.ink3; anchors.verticalCenter: parent.verticalCenter }
                        TextInput {
                            id: chanSearchIn
                            width: parent.width - 24; anchors.verticalCenter: parent.verticalCenter
                            color: Theme.ink1; font.family: Theme.fontSans; font.pixelSize: 12; clip: true
                            activeFocusOnTab: true
                            Accessible.role: Accessible.EditableText
                            Accessible.name: "筛选直播频道"
                            onTextChanged: {
                                iptvView.searchQuery = text
                                chanSearchDebounce.restart()
                            }
                            Text {
                                visible: chanSearchIn.text.length === 0
                                text: "筛选频道"; color: Theme.ink3; font.pixelSize: 12
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }
                    }
                }
            }

            // Editorial Empty State (vertically centered in remaining viewport, narrow card, warm icon + actions + dropzone)
            Item {
                visible: Hub.iptvModel.count === 0 && !Hub.iptvLoading
                Layout.fillWidth: true; Layout.fillHeight: true
                Rectangle {
                    anchors.centerIn: parent
                    width: Math.min(480, parent.width)
                    height: iptvEmptyCol.implicitHeight + 52
                    radius: 16
                    color: Theme.darkMode ? "#d414171e" : Theme.bgRaised
                    border.width: 1; border.color: Theme.cardRim

                    Column {
                        id: iptvEmptyCol
                        anchors.centerIn: parent
                        width: parent.width - 40
                        spacing: 10

                        Rectangle {
                            anchors.horizontalCenter: parent.horizontalCenter
                            width: 56; height: 56; radius: 28
                            color: Theme.uiAccentSoft
                            VectorIcon { anchors.centerIn: parent; name: "tv"; size: 26; color: Theme.uiAccent }
                        }
                        Text {
                            anchors.horizontalCenter: parent.horizontalCenter
                            text: Hub.iptvTotal === 0 ? "尚未导入直播源" : "没有匹配的直播频道"
                            color: Theme.ink1; font.pixelSize: 17; font.weight: Font.DemiBold
                        }
                        Text {
                            anchors.horizontalCenter: parent.horizontalCenter
                            width: parent.width
                            horizontalAlignment: Text.AlignHCenter
                            wrapMode: Text.Wrap
                            text: Hub.iptvTotal === 0
                                  ? "支持 HTTP/HTTPS M3U 订阅链接、本地播放列表，或直接粘贴 #EXTM3U 文本"
                                  : "尝试切换上方分组或更换搜索关键词"
                            color: Theme.ink3; font.pixelSize: 12
                        }
                        Item { width: 1; height: 2 }
                        Item {
                            width: parent.width; height: 34
                            Row {
                                anchors.centerIn: parent
                                spacing: 8
                                IconButton {
                                    visible: Hub.iptvTotal === 0
                                    iconName: "plus"; label: "导入 M3U 订阅"; compact: true; accentFilled: true; buttonHeight: 34
                                    onClicked: {
                                        iptvView.importDrawerOpen = true
                                        m3uInput.forceActiveFocus()
                                    }
                                }
                                IconButton {
                                    visible: Hub.iptvTotal === 0
                                    iconName: "folder"; label: "选择本地 M3U 文件"; compact: true; outlined: true; buttonHeight: 34
                                    onClicked: m3uFileDialog.open()
                                }
                                IconButton {
                                    iconName: "grid"; label: "去放映厅浏览"; compact: true; outlined: true; buttonHeight: 34
                                    onClicked: iptvView.browseLibraryRequested()
                                }
                            }
                        }
                        Item { width: 1; height: 2 }
                        Loader {
                            width: parent.width
                            visible: !iptvView.importDrawerOpen
                            height: visible ? (item ? item.zoneH : 66) : 0
                            sourceComponent: m3uDropZoneComp
                        }
                    }
                }
            }

            // Responsive Broadcast Channel Grid (exact integer fit so 3 channels NEVER leave a right dead void!)
            GridView {
                id: chGrid
                visible: Hub.iptvModel.count > 0
                Layout.fillWidth: true
                Layout.fillHeight: true
                readonly property int cols: Math.max(1, Math.floor((Math.max(300, width) + 16) / 316))
                cellWidth: Math.floor(Math.max(300, width) / cols)
                cellHeight: 96
                clip: true
                cacheBuffer: 420
                highlightFollowsCurrentItem: false
                highlightMoveDuration: 0
                boundsBehavior: Flickable.StopAtBounds
                model: Hub.iptvModel

                onContentYChanged: {
                    if (Hub.iptvHasMore && !Hub.iptvLoading
                            && contentHeight > 0
                            && (contentY + height) >= (contentHeight - Math.max(480, Math.round(height * 0.85)))) {
                        Hub.loadMoreIptv()
                    }
                }

                footer: Item {
                    width: chGrid.width
                    height: (Hub.iptvHasMore || Hub.iptvLoading) ? 56 : 0
                    visible: height > 0
                    Row {
                        anchors.centerIn: parent
                        spacing: 10
                        Text {
                            anchors.verticalCenter: parent.verticalCenter
                            text: Hub.iptvLoading
                                  ? "正在载入更多频道…"
                                  : ("已加载 " + Hub.iptvModel.count + " / 共 " + Hub.iptvTotal + " 个频道")
                            color: Theme.ink3
                            font.family: Theme.fontMono; font.pixelSize: 11
                        }
                        IconButton {
                            visible: Hub.iptvHasMore && !Hub.iptvLoading
                            iconName: "chevron-down"; label: "继续加载"; compact: true; outlined: true
                            onClicked: Hub.loadMoreIptv()
                        }
                    }
                }

                delegate: Item {
                    id: chCell
                    required property var itemData
                    readonly property string nowTitle: String(itemData.nowTitle || "")
                    readonly property string nowStartText: iptvView.formatEpgTime(itemData.nowStart)
                    readonly property string nowEndText: iptvView.formatEpgTime(itemData.nowEnd)
                    readonly property string nextTitle: String(itemData.nextTitle || "")
                    readonly property string nextStartText: iptvView.formatEpgTime(itemData.nextStart)
                    readonly property bool hasNow: nowTitle.length > 0
                    readonly property bool hasNext: nextTitle.length > 0
                    readonly property bool hasEpg: hasNow || hasNext
                    width: Math.max(120, GridView.view.cellWidth - 16)
                    height: 88

                    Rectangle {
                        id: chCard
                        anchors.fill: parent
                        radius: 12
                        color: chMa.containsMouse
                               ? (Theme.darkMode ? "#1c202a" : Theme.bgControl)
                               : (Theme.darkMode ? "#141821" : Theme.bgRaised)
                        border.width: 1
                        border.color: chMa.containsMouse
                                      ? (Qt.rgba(Theme.uiAccent.r, Theme.uiAccent.g, Theme.uiAccent.b, 0.45))
                                      : Theme.borderSubtle
                        scale: (chMa.pressed && !Theme.reducedMotion) ? 0.985 : 1.0
                        Behavior on color { ColorAnimation { duration: Theme.durFast } }
                        Behavior on border.color { ColorAnimation { duration: Theme.durFast } }
                        Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: Theme.durPress; easing.type: Easing.OutCubic } }

                        MouseArea {
                            id: chMa
                            z: 0; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                            onClicked: iptvView.playChannel(chCell.itemData.url, chCell.itemData.name, chCell.itemData.userAgent || "", chCell.itemData.referrer || "")
                        }

                        Row {
                            id: chInfoRow
                            anchors.left: parent.left; anchors.leftMargin: 12; anchors.verticalCenter: parent.verticalCenter
                            width: Math.max(120, chCard.width - 98)
                            spacing: 11

                            // Framed Channel Emblem
                            Rectangle {
                                width: 38; height: 38; radius: 8
                                color: Theme.darkMode ? "#1b1f29" : Theme.bgSunken
                                border.width: 1; border.color: Theme.borderSubtle
                                anchors.verticalCenter: parent.verticalCenter

                                readonly property string safeLogo: {
                                    var u = String(chCell.itemData.logoUrl || "")
                                    return (u.indexOf("http://") === 0 || u.indexOf("https://") === 0) ? u : ""
                                }
                                Image {
                                    id: logoImg
                                    visible: parent.safeLogo.length > 0 && status === Image.Ready
                                    anchors.fill: parent; anchors.margins: 4
                                    source: parent.safeLogo
                                    fillMode: Image.PreserveAspectFit
                                    sourceSize: Qt.size(64, 64)
                                    asynchronous: true; cache: true; smooth: true
                                }
                                VectorIcon {
                                    visible: !logoImg.visible
                                    anchors.centerIn: parent; name: "tv"; size: 16
                                    color: chMa.containsMouse ? "#f5c451" : Theme.ink3
                                }
                            }

                            Column {
                                id: chTextCol
                                anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(80, chInfoRow.width - 50)
                                spacing: chCell.hasEpg ? 3 : 4

                                Row {
                                    width: chTextCol.width
                                    spacing: 6
                                    Text {
                                        width: chCell.hasEpg
                                               ? Math.max(40, chTextCol.width - chGrpInline.width - 6)
                                               : chTextCol.width
                                        text: chCell.itemData.name
                                        color: Theme.ink1; font.family: Theme.fontSans; font.pixelSize: 13; font.weight: Font.DemiBold
                                        elide: Text.ElideRight; maximumLineCount: 1
                                        anchors.verticalCenter: parent.verticalCenter
                                    }
                                    Text {
                                        id: chGrpInline
                                        visible: chCell.hasEpg
                                        width: visible ? Math.min(68, implicitWidth) : 0
                                        text: chCell.itemData.groupName || "直播"
                                        color: Theme.ink3; font.family: Theme.fontSans; font.pixelSize: 10
                                        elide: Text.ElideRight; maximumLineCount: 1
                                        horizontalAlignment: Text.AlignRight
                                        anchors.verticalCenter: parent.verticalCenter
                                    }
                                }

                                // Fallback: channel group display when no EPG schedule matches
                                Row {
                                    visible: !chCell.hasEpg
                                    width: chTextCol.width
                                    spacing: 6
                                    Rectangle {
                                        width: 5; height: 5; radius: 2.5
                                        color: chMa.containsMouse ? "#34d399" : "#4b5563"
                                        anchors.verticalCenter: parent.verticalCenter
                                        Behavior on color { ColorAnimation { duration: Theme.durFast } }
                                    }
                                    Text {
                                        text: chCell.itemData.groupName || "直播"
                                        color: Theme.ink3; font.family: Theme.fontSans; font.pixelSize: 11
                                        elide: Text.ElideRight; maximumLineCount: 1
                                        width: Math.max(40, chTextCol.width - 14)
                                        anchors.verticalCenter: parent.verticalCenter
                                    }
                                }

                                // Compact Now broadcast row (matte tonal Bento pill)
                                Row {
                                    visible: chCell.hasNow
                                    width: chTextCol.width
                                    spacing: 5
                                    Rectangle {
                                        id: nowPill
                                        height: 16; width: nowPillTxt.implicitWidth + 8; radius: 4
                                        color: Theme.uiAccentSoft
                                        anchors.verticalCenter: parent.verticalCenter
                                        Text {
                                            id: nowPillTxt
                                            anchors.centerIn: parent
                                            text: "正在"
                                            color: Theme.uiAccent
                                            font.family: Theme.fontSans; font.pixelSize: 9; font.weight: Font.DemiBold
                                        }
                                    }
                                    Text {
                                        readonly property string timePrefix: {
                                            if (chCell.nowStartText.length > 0 && chCell.nowEndText.length > 0)
                                                return chCell.nowStartText + "-" + chCell.nowEndText + " "
                                            if (chCell.nowStartText.length > 0)
                                                return chCell.nowStartText + " "
                                            return ""
                                        }
                                        text: timePrefix + chCell.nowTitle
                                        color: Theme.ink2; font.family: Theme.fontSans; font.pixelSize: 11
                                        elide: Text.ElideRight; maximumLineCount: 1
                                        width: Math.max(30, chTextCol.width - nowPill.width - 5)
                                        anchors.verticalCenter: parent.verticalCenter
                                    }
                                }

                                // Compact Next broadcast row
                                Row {
                                    visible: chCell.hasNext
                                    width: chTextCol.width
                                    spacing: 5
                                    Rectangle {
                                        id: nextPill
                                        height: 15; width: nextPillTxt.implicitWidth + 8; radius: 4
                                        color: Theme.darkMode ? "#1f2430" : Theme.bgSunken
                                        anchors.verticalCenter: parent.verticalCenter
                                        Text {
                                            id: nextPillTxt
                                            anchors.centerIn: parent
                                            text: "稍后"
                                            color: Theme.ink3
                                            font.family: Theme.fontSans; font.pixelSize: 9; font.weight: Font.Medium
                                        }
                                    }
                                    Text {
                                        text: (chCell.nextStartText.length > 0 ? (chCell.nextStartText + " ") : "") + chCell.nextTitle
                                        color: Theme.ink3; font.family: Theme.fontSans; font.pixelSize: 10
                                        elide: Text.ElideRight; maximumLineCount: 1
                                        width: Math.max(30, chTextCol.width - nextPill.width - 5)
                                        anchors.verticalCenter: parent.verticalCenter
                                    }
                                }
                            }
                        }

                        Row {
                            z: 5
                            anchors.right: parent.right; anchors.rightMargin: 10; anchors.verticalCenter: parent.verticalCenter
                            spacing: 4
                            IconButton {
                                iconName: "heart"; active: !!chCell.itemData.isFavorite; compact: true
                                tooltip: chCell.itemData.isFavorite ? "取消收藏频道" : "收藏频道"
                                onClicked: Hub.toggleIptvFavorite(chCell.itemData.id)
                            }
                            Rectangle {
                                width: 30; height: 30; radius: 15
                                color: chMa.containsMouse ? "#f2f1ed" : Theme.bgControl
                                border.width: 1; border.color: chMa.containsMouse ? "#ffffff" : Theme.borderSubtle
                                Behavior on color { ColorAnimation { duration: Theme.durFast } }
                                VectorIcon {
                                    anchors.centerIn: parent; name: "play"; size: 11
                                    color: chMa.containsMouse ? "#090a0c" : Theme.ink2
                                }
                                MouseArea {
                                    anchors.fill: parent; cursorShape: Qt.PointingHandCursor
                                    onClicked: iptvView.playChannel(chCell.itemData.url, chCell.itemData.name, chCell.itemData.userAgent || "", chCell.itemData.referrer || "")
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
