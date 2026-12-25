import QtQuick
import QtQuick.Layouts
import "../components"

// LumaCinema v0.6 — Collector Ticket Wallet: 4 Physical QSB Materials + 3D Fanned Deck + "Year in Film" Spectrum Poster Export
Item {
    id: walletView
    signal openNewTicketModal()
    signal openTicketFromScrapbook(string path, string title, double timestampSec, string quote)
    signal confirmDeleteTicket(int id, string title)
    signal playMedia(string path, double resumeSec, bool directHdr, string title, int sourceId)

    property string activeTab: "tickets" // tickets | scrapbook
    property var selectedScrapIds: []
    property string ticketTheme: (hub.settings && hub.settings.ticketTheme) ? String(hub.settings.ticketTheme) : "classic"
    property bool deckMode: false
    property int focusedDeckIndex: 0
    property bool annualPosterOpen: false
    readonly property bool showcaseOpen: showcaseModal.open || annualPosterOpen
    function closeShowcase() {
        showcaseModal.dismiss()
        annualPosterOpen = false
    }

    function scrapOrderIndex(id) {
        return selectedScrapIds.indexOf(id)
    }

    function toggleScrapSelection(id) {
        var next = selectedScrapIds.slice(0)
        var idx = next.indexOf(id)
        if (idx >= 0) {
            next.splice(idx, 1)
        } else {
            if (next.length >= 4) next.shift()
            next.push(id)
        }
        selectedScrapIds = next
    }

    function stitchSelectedScrapbook() {
        var list = hub.scrapbookFrames || []
        var picked = []
        for (var i = 0; i < selectedScrapIds.length; ++i) {
            var sid = selectedScrapIds[i]
            for (var j = 0; j < list.length; ++j) {
                if (list[j].id === sid) {
                    picked.push(list[j])
                    break
                }
            }
        }
        if (picked.length > 0) {
            hub.stitchScrapbookFrames(picked, picked[0].title || "")
        }
    }

    Component.onCompleted: hub.refreshScrapbook()

    Connections {
        target: hub
        function onSettingsChanged() {
            if (hub.settings && hub.settings.ticketTheme) {
                walletView.ticketTheme = String(hub.settings.ticketTheme)
            }
        }
        function onTicketsChanged() {
            if (walletView.focusedDeckIndex >= hub.tickets.length) {
                walletView.focusedDeckIndex = Math.max(0, hub.tickets.length - 1)
            }
        }
    }

    readonly property real avgRating: {
        if (!hub.tickets || hub.tickets.length === 0) return 0.0
        var sum = 0
        for (var i = 0; i < hub.tickets.length; ++i) sum += (hub.tickets[i].rating || 5)
        return sum / hub.tickets.length
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.topMargin: 64
        anchors.leftMargin: 24
        anchors.rightMargin: 16
        anchors.bottomMargin: 16
        spacing: 16

        Item {
            Layout.fillWidth: true; Layout.preferredHeight: 42
            Row {
                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 12
                SegmentedControl {
                    width: 214; height: 32; onDarkSurface: false
                    anchors.verticalCenter: parent.verticalCenter
                    currentValue: walletView.activeTab
                    options: [
                        { value: "tickets",   label: "票夹 (" + hub.tickets.length + ")" },
                        { value: "scrapbook", label: "分镜本 (" + hub.scrapbookFrames.length + ")" }
                    ]
                    onSelected: function(v) {
                        walletView.activeTab = v
                        if (v === "scrapbook") hub.refreshScrapbook()
                    }
                }
                Text {
                    visible: walletView.width >= 1100
                    anchors.verticalCenter: parent.verticalCenter
                    text: walletView.activeTab === "tickets"
                          ? (hub.tickets.length > 0 ? ("均分 " + walletView.avgRating.toFixed(1) + " ★ · 96 切片 Movie Barcode") : "")
                          : "播放时按 Shift+G 定格名场面与台词 · 勾选 2～4 帧拼接高清台词长图"
                    color: Theme.ink3; font.pixelSize: 11
                }
            }

            // Right Controls for Tickets Tab
            Row {
                id: walletRightRow
                visible: walletView.activeTab === "tickets"
                anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter
                spacing: 8

                // 4-Material Physical Ticket Selector
                SegmentedControl {
                    width: walletView.width >= 1060 ? 316 : 256; height: 30; onDarkSurface: false
                    anchors.verticalCenter: parent.verticalCenter
                    currentValue: walletView.ticketTheme
                    options: [
                        { value: "classic", label: "IMAX 箔金" },
                        { value: "swiss",   label: "棉纸压纹" },
                        { value: "film",    label: "35mm 胶片" },
                        { value: "hanken",  label: "映画半券" }
                    ]
                    onSelected: function(v) {
                        walletView.ticketTheme = v
                        hub.setSetting("ticketTheme", v)
                    }
                }

                // Grid vs 3D Fanned Collector Deck Toggle
                IconButton {
                    visible: hub.tickets.length > 0
                    iconName: walletView.deckMode ? "grid" : "gallery"
                    label: walletView.deckMode ? "网格" : "3D 展台"
                    compact: true; outlined: true; active: walletView.deckMode
                    onClicked: walletView.deckMode = !walletView.deckMode
                }

                // Year in Film Museum Spectrum Poster Exporter
                IconButton {
                    visible: hub.tickets.length > 0
                    iconName: "palette"
                    label: "年度光谱"
                    compact: true; outlined: true
                    onClicked: {
                        walletView.annualPosterOpen = true
                        annualCanvas.requestPaint()
                    }
                }

                IconButton {
                    iconName: "plus"; label: "新建票根"; compact: true; accentFilled: true
                    onClicked: walletView.openNewTicketModal()
                }
            }

            // Right Controls for Frame Scrapbook Tab
            Row {
                visible: walletView.activeTab === "scrapbook"
                anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter
                spacing: 8

                IconButton {
                    visible: walletView.selectedScrapIds.length > 0
                    label: "清空已选"
                    compact: true; outlined: true
                    onClicked: walletView.selectedScrapIds = []
                }

                IconButton {
                    iconName: "download"
                    label: walletView.selectedScrapIds.length > 0
                           ? ("拼接台词长图 (" + walletView.selectedScrapIds.length + " 格)")
                           : "勾选 2～4 帧拼接长图"
                    compact: true
                    accentFilled: walletView.selectedScrapIds.length > 0
                    outlined: walletView.selectedScrapIds.length === 0
                    enabled: walletView.selectedScrapIds.length > 0
                    onClicked: walletView.stitchSelectedScrapbook()
                }
            }
        }

        Rectangle {
            visible: walletView.activeTab === "tickets" && hub.tickets.length === 0
            Layout.fillWidth: true; Layout.preferredHeight: 150; radius: Theme.radiusCard
            color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
            Text {
                anchors.centerIn: parent
                text: "暂无观影票根 · 影片播至片尾 90% 时会自动滑出可撕票根，也可随时点击右上角新建"
                color: Theme.ink3; font.pixelSize: 13; wrapMode: Text.Wrap
                width: parent.width - 40; horizontalAlignment: Text.AlignHCenter
            }
        }

        Item {
            visible: walletView.activeTab === "tickets" && hub.tickets.length === 0
            Layout.fillHeight: true
        }

        // MODE A: Virtualized Collector Grid
        GridView {
            visible: walletView.activeTab === "tickets" && hub.tickets.length > 0 && !walletView.deckMode
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            cellWidth: 372
            cellHeight: 308
            model: hub.tickets

            delegate: Item {
                required property int index
                required property var modelData
                width: 372; height: 308
                TicketCard {
                    ticketData: modelData
                    themeStyle: walletView.ticketTheme
                    serialIndex: Math.max(1, hub.tickets.length - index)
                    onDeleteRequested: function(id) { walletView.confirmDeleteTicket(id, modelData.title) }
                    onInspectRequested: function(data, serial) { showcaseModal.present(data, serial) }
                }
            }
        }

        // MODE B: 3D Fanned Collector Ticket Deck (wheel/click to fan through cards, click centered card to showcase!)
        Item {
            id: deckStage
            visible: walletView.activeTab === "tickets" && hub.tickets.length > 0 && walletView.deckMode
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true

            MouseArea {
                anchors.fill: parent
                onWheel: function(w) {
                    if (w.angleDelta.y > 0) walletView.focusedDeckIndex = Math.max(0, walletView.focusedDeckIndex - 1)
                    else if (w.angleDelta.y < 0) walletView.focusedDeckIndex = Math.min(hub.tickets.length - 1, walletView.focusedDeckIndex + 1)
                }
            }

            Repeater {
                model: hub.tickets
                Item {
                    id: deckSlot
                    required property int index
                    required property var modelData
                    readonly property int rel: index - walletView.focusedDeckIndex
                    readonly property int absRel: Math.abs(rel)
                    visible: absRel <= 4
                    width: 356; height: 292
                    z: 20 - absRel
                    x: (deckStage.width - width) * 0.5 + rel * 138
                    y: (deckStage.height - height) * 0.46 + absRel * 18
                    scale: Math.max(0.76, 1.0 - absRel * 0.085)
                    opacity: Math.max(0.32, 1.0 - absRel * 0.18)
                    rotation: rel * 6.5

                    Behavior on x { enabled: !Theme.reducedMotion; NumberAnimation { duration: 300; easing.type: Easing.OutQuint } }
                    Behavior on y { enabled: !Theme.reducedMotion; NumberAnimation { duration: 300; easing.type: Easing.OutQuint } }
                    Behavior on scale { enabled: !Theme.reducedMotion; NumberAnimation { duration: 300; easing.type: Easing.OutQuint } }
                    Behavior on rotation { enabled: !Theme.reducedMotion; NumberAnimation { duration: 300; easing.type: Easing.OutQuint } }
                    Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 240 } }

                    TicketCard {
                        anchors.fill: parent
                        ticketData: deckSlot.modelData
                        themeStyle: walletView.ticketTheme
                        serialIndex: Math.max(1, hub.tickets.length - deckSlot.index)
                        onDeleteRequested: function(id) { walletView.confirmDeleteTicket(id, deckSlot.modelData.title) }
                        onInspectRequested: function(data, serial) {
                            if (deckSlot.rel !== 0) {
                                walletView.focusedDeckIndex = deckSlot.index
                            } else {
                                showcaseModal.present(data, serial)
                            }
                        }
                    }
                }
            }

            // Deck navigation capsule at bottom
            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 18
                spacing: 12
                z: 40

                IconButton {
                    iconName: "chevron-left"; compact: true; outlined: true
                    enabled: walletView.focusedDeckIndex > 0
                    onClicked: walletView.focusedDeckIndex = Math.max(0, walletView.focusedDeckIndex - 1)
                }
                Text {
                    text: (walletView.focusedDeckIndex + 1) + " / " + hub.tickets.length + " · 滚轮翻阅，点击居中票根放大鉴赏"
                    color: Theme.ink2; font.family: Theme.fontMono; font.pixelSize: 11
                    anchors.verticalCenter: parent.verticalCenter
                }
                IconButton {
                    iconName: "chevron-right"; compact: true; outlined: true
                    enabled: walletView.focusedDeckIndex < hub.tickets.length - 1
                    onClicked: walletView.focusedDeckIndex = Math.min(hub.tickets.length - 1, walletView.focusedDeckIndex + 1)
                }
            }
        }

        // =====================================================================
        // TAB 2: FRAME SCRAPBOOK (名场面分镜本 & 多格台词长图拼接器)
        // =====================================================================
        Rectangle {
            visible: walletView.activeTab === "scrapbook" && hub.scrapbookFrames.length === 0
            Layout.fillWidth: true; Layout.preferredHeight: 164; radius: Theme.radiusCard
            color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
            Column {
                anchors.centerIn: parent; spacing: 8; width: parent.width - 48
                Text {
                    width: parent.width; horizontalAlignment: Text.AlignHCenter
                    text: "分镜本尚无收藏静帧"
                    color: Theme.ink1; font.pixelSize: 14; font.weight: Font.DemiBold
                }
                Text {
                    width: parent.width; horizontalAlignment: Text.AlignHCenter; wrapMode: Text.Wrap
                    text: "观影时按 Shift+G（或右键菜单 → 定格名场面）即可自动截取高清净帧、提取 5 色 Oklab 电影色卡并记录当前字幕台词；支持勾选 2～4 张一键拼接经典电影台词长图，或直接送入票根。"
                    color: Theme.ink3; font.pixelSize: 12; lineHeight: 1.45
                }
            }
        }

        Item {
            visible: walletView.activeTab === "scrapbook" && hub.scrapbookFrames.length === 0
            Layout.fillHeight: true
        }

        GridView {
            visible: walletView.activeTab === "scrapbook" && hub.scrapbookFrames.length > 0
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            cellWidth: 320
            cellHeight: 282
            model: hub.scrapbookFrames

            delegate: Item {
                id: scrapCell
                required property int index
                required property var modelData
                width: 320; height: 282

                readonly property int selOrder: walletView.scrapOrderIndex(modelData.id)
                readonly property bool isSelected: selOrder >= 0
                readonly property var pal: modelData.palette || []

                Rectangle {
                    anchors.fill: parent
                    anchors.rightMargin: 14
                    anchors.bottomMargin: 14
                    radius: 10
                    color: Theme.bgRaised
                    border.width: scrapCell.isSelected ? 2 : 1
                    border.color: scrapCell.isSelected ? Theme.badgeHdr : Theme.borderSubtle
                    clip: true

                    Column {
                        anchors.fill: parent
                        spacing: 0

                        // 1. Clean 16:9 Still Frame (click to jump straight to timestamp!)
                        Item {
                            width: parent.width
                            height: 158
                            Rectangle { anchors.fill: parent; color: "#0b0d12" }
                            RoundedImage {
                                anchors.fill: parent
                                radius: 0
                                source: (scrapCell.modelData.imagePath && scrapCell.modelData.imagePath.length > 0) ? ("file://" + scrapCell.modelData.imagePath) : ""
                                maxDecodeWidth: 420
                            }
                            MouseArea {
                                anchors.fill: parent
                                cursorShape: Qt.PointingHandCursor
                                onClicked: walletView.playMedia(scrapCell.modelData.mediaPath, Number(scrapCell.modelData.timestampSec || 0), false, scrapCell.modelData.title || "", 0)
                            }

                            // Top-left selection order badge (click to toggle for multi-panel stitch!)
                            Rectangle {
                                anchors.top: parent.top; anchors.left: parent.left; anchors.margins: 8
                                width: 24; height: 24; radius: 12
                                color: scrapCell.isSelected ? "#e8b44c" : "#aa0b0c10"
                                border.width: 1.5
                                border.color: scrapCell.isSelected ? "#fef08a" : "#88ffffff"
                                Text {
                                    anchors.centerIn: parent
                                    text: scrapCell.isSelected ? String(scrapCell.selOrder + 1) : "+"
                                    color: scrapCell.isSelected ? "#111318" : "#ffffff"
                                    font.family: Theme.fontMono; font.pixelSize: 11; font.weight: Font.Bold
                                }
                                MouseArea {
                                    anchors.fill: parent; anchors.margins: -4; cursorShape: Qt.PointingHandCursor
                                    onClicked: walletView.toggleScrapSelection(scrapCell.modelData.id)
                                }
                            }

                            // Top-right timecode pill
                            Rectangle {
                                anchors.top: parent.top; anchors.right: parent.right; anchors.margins: 8
                                height: 20; width: stcLbl.implicitWidth + 12; radius: 5
                                color: "#cc080a0f"; border.width: 1; border.color: "#33ffffff"
                                Text {
                                    id: stcLbl; anchors.centerIn: parent
                                    text: "↦ " + Theme.formatTime(scrapCell.modelData.timestampSec || 0)
                                    color: "#f5d07a"; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.DemiBold
                                }
                            }
                        }

                        // 2. 5-Color Oklab Palette Swatch Strip
                        Row {
                            width: parent.width
                            height: 10
                            Repeater {
                                model: scrapCell.pal.length > 0 ? scrapCell.pal : ["#181b22"]
                                Rectangle {
                                    required property string modelData
                                    width: parent.width / Math.max(1, scrapCell.pal.length)
                                    height: 10
                                    color: modelData
                                }
                            }
                        }

                        // 3. Film Title, Subtitle Quote & Direct-to-Ticket Actions
                        Column {
                            width: parent.width
                            padding: 10
                            spacing: 6

                            Text {
                                width: parent.width - 20
                                text: modelData.subtitleText && modelData.subtitleText.length > 0
                                      ? ("「" + modelData.subtitleText + "」")
                                      : (modelData.note && modelData.note.length > 0 ? modelData.note : "（无字幕定格静帧）")
                                color: Theme.ink1; font.pixelSize: 12; font.weight: Font.Medium
                                elide: Text.ElideRight; maximumLineCount: 2; wrapMode: Text.Wrap
                                height: 34
                            }

                            Item {
                                width: parent.width - 20
                                height: 26
                                Text {
                                    anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                    width: Math.max(60, parent.width - 134)
                                    text: modelData.title || "未命名影片"
                                    color: Theme.ink3; font.pixelSize: 11; elide: Text.ElideRight
                                }
                                Row {
                                    anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                    spacing: 4
                                    IconButton {
                                        iconName: "ticket"; label: "入票根"; compact: true; buttonHeight: 24; outlined: true
                                        tooltip: "将此帧剧照与台词直接生成纪念票根"
                                        onClicked: walletView.openTicketFromScrapbook(
                                            modelData.mediaPath || "",
                                            modelData.title || "",
                                            Number(modelData.timestampSec || 0),
                                            modelData.subtitleText || ""
                                        )
                                    }
                                    IconButton {
                                        iconName: "trash"; compact: true; buttonHeight: 24
                                        tooltip: "删除静帧"
                                        onClicked: hub.deleteScrapbookFrame(modelData.id)
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // =========================================================================
    // "YEAR IN FILM" MUSEUM SPECTRUM POSTER MODAL + 2x PNG EXPORT
    // =========================================================================
    Item {
        id: annualModal
        anchors.fill: parent
        z: 75
        opacity: walletView.annualPosterOpen ? 1.0 : 0.0
        visible: opacity > 0.01
        enabled: walletView.annualPosterOpen
        Behavior on opacity { enabled: !Theme.reducedMotion; NumberAnimation { duration: 220; easing.type: Easing.OutQuint } }

        Rectangle {
            anchors.fill: parent
            color: Theme.darkMode ? "#dc050609" : "#b00a0c12"
            MouseArea { anchors.fill: parent; onClicked: walletView.annualPosterOpen = false }
        }

        Column {
            anchors.centerIn: parent
            spacing: 14

            // Exportable Archival Museum Poster Surface
            Rectangle {
                id: annualPosterSurface
                width: Math.min(540, walletView.width - 72)
                height: Math.min(620, walletView.height - 140)
                radius: 10
                color: "#0b0c10"
                border.width: 1; border.color: "#38d4b375"
                clip: true

                MouseArea { anchors.fill: parent }

                Column {
                    anchors.fill: parent
                    anchors.margins: 28
                    spacing: 14

                    // Museum Header
                    Item {
                        width: parent.width; height: 46
                        Column {
                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 3
                            Text {
                                text: "YEAR IN FILM · " + new Date().getFullYear()
                                color: "#e6c27a"
                                font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold; font.letterSpacing: 2.2
                            }
                            Text {
                                text: "年度私人观影色彩光谱志"
                                color: "#f7f6f2"
                                font.family: Theme.fontSans; font.pixelSize: 20; font.weight: Font.Bold
                            }
                        }
                        Column {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                            Text {
                                anchors.right: parent.right
                                text: hub.tickets.length + " FILMS"
                                color: "#f5f4f0"; font.family: Theme.fontMono; font.pixelSize: 13; font.weight: Font.Bold
                            }
                            Text {
                                anchors.right: parent.right
                                text: "AVG ★ " + walletView.avgRating.toFixed(1)
                                color: "#9aa2b1"; font.family: Theme.fontMono; font.pixelSize: 10
                            }
                        }
                    }

                    Rectangle { width: parent.width; height: 1; color: "#28d4b375" }

                    // Multi-Film Stacked 96-Slice Movie Barcode Wall
                    Rectangle {
                        width: parent.width
                        height: parent.height - 118
                        radius: 6
                        color: "#06070a"
                        border.width: 1; border.color: "#22ffffff"
                        clip: true

                        Canvas {
                            id: annualCanvas
                            anchors.fill: parent
                            anchors.margins: 10
                            onWidthChanged: if (walletView.annualPosterOpen) requestPaint()
                            onHeightChanged: if (walletView.annualPosterOpen) requestPaint()
                            onPaint: {
                                var ctx = getContext("2d")
                                ctx.clearRect(0, 0, width, height)
                                var list = hub.tickets || []
                                if (list.length === 0 || width <= 0 || height <= 0) return
                                var count = Math.min(list.length, 32)
                                var gap = count > 16 ? 3 : 6
                                var rowH = Math.max(6, (height - gap * (count - 1)) / count)
                                for (var r = 0; r < count; ++r) {
                                    var bc = list[r].barcode || []
                                    var y = r * (rowH + gap)
                                    if (bc.length === 0) {
                                        ctx.fillStyle = "#1e293b"
                                        ctx.fillRect(0, y, width, rowH)
                                    } else {
                                        var step = width / bc.length
                                        for (var c = 0; c < bc.length; ++c) {
                                            ctx.fillStyle = String(bc[c])
                                            ctx.fillRect(Math.floor(c * step), y, Math.ceil(step) + 1, rowH)
                                        }
                                    }
                                    // Subtle title label left-aligned when rows are tall enough
                                    if (rowH >= 15) {
                                        ctx.fillStyle = "rgba(6,7,10,0.52)"
                                        ctx.fillRect(0, y, Math.min(width * 0.45, 180), rowH)
                                        ctx.fillStyle = "#f5f4f0"
                                        ctx.font = "500 10px sans-serif"
                                        ctx.fillText(String(list[r].title || "").slice(0, 22), 6, y + rowH * 0.68)
                                    }
                                }
                            }
                        }
                    }

                    // Archival Footer Colophon
                    Item {
                        width: parent.width; height: 24
                        Text {
                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                            text: "LUMACINEMA ATELIER · ARCHIVAL COLOR SPECTRUM"
                            color: "#7c8494"; font.family: Theme.fontMono; font.pixelSize: 9; font.letterSpacing: 1.0
                        }
                        Text {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                            text: (displayColor && displayColor.summaryTag) ? displayColor.summaryTag : "DP3 · OKLAB"
                            color: "#b89f68"; font.family: Theme.fontMono; font.pixelSize: 9; font.weight: Font.Bold
                        }
                    }
                }
            }

            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: 10
                IconButton {
                    iconName: "copy"; label: "复制年度海报"; onDarkSurface: true; outlined: true
                    onClicked: desktop.copyItemImage(annualPosterSurface)
                }
                IconButton {
                    iconName: "download"; label: "保存 2× 高清 PNG"; accentFilled: true
                    onClicked: desktop.exportItemToPng(annualPosterSurface, "LumaCinema-YearInFilm-" + new Date().getFullYear(), false)
                }
                IconButton {
                    iconName: "close"; label: "关闭"; onDarkSurface: true; outlined: true
                    onClicked: walletView.annualPosterOpen = false
                }
            }
        }
    }

    TicketShowcaseModal {
        id: showcaseModal
        themeStyle: walletView.ticketTheme
        onPlayRequested: function(path, title, sourceId) {
            walletView.playMedia(path, 0, false, title, sourceId || 0)
        }
    }
}
