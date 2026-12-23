import QtQuick
import "../components"

Item {
    id: modal
    anchors.fill: parent
    visible: itemData !== null

    property var itemData: null
    signal closed()
    signal playItem(var item, bool directHdr)

    readonly property string artUrl: {
        if (!itemData) return ""
        if (itemData.posterPath && itemData.posterPath.length > 0) return "file://" + itemData.posterPath
        if (itemData.backdropPath && itemData.backdropPath.length > 0) return "file://" + itemData.backdropPath
        return ""
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.darkMode ? "#b806080b" : "#7814161c"
        MouseArea { anchors.fill: parent; onClicked: modal.closed() }
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(640, parent.width - 64)
        height: detailRow.implicitHeight + 48
        radius: 18
        color: Theme.bgRaised
        border.width: 1
        border.color: Theme.borderStrong

        // Absorb clicks inside modal so background backdrop doesn't accidentally dismiss
        MouseArea { anchors.fill: parent }

        Row {
            id: detailRow
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.margins: 24
            spacing: 18

            // Real poster / thumbnail preview when available
            Rectangle {
                visible: modal.artUrl.length > 0
                width: 120; height: 174; radius: 12
                color: Theme.bgSunken
                border.width: 1; border.color: Theme.borderSubtle
                clip: true
                Image {
                    anchors.fill: parent
                    source: modal.artUrl
                    fillMode: Image.PreserveAspectCrop
                    asynchronous: true
                    cache: true
                }
            }

            Column {
                id: detailCol
                width: parent.width - (modal.artUrl.length > 0 ? 138 : 0)
                spacing: 12

                Row {
                    width: parent.width
                    Text {
                        text: modal.itemData ? (modal.itemData.title || "Untitled") : ""
                        color: Theme.ink1
                        font.family: Theme.fontSans
                        font.pixelSize: 20
                        font.weight: Font.Bold
                        width: parent.width - 36
                        elide: Text.ElideRight
                    }
                    IconButton { iconName: "close"; compact: true; onClicked: modal.closed() }
                }

                Flow {
                    width: parent.width
                    spacing: 6
                    Repeater {
                        model: modal.itemData ? (modal.itemData.badges || []) : []
                        Rectangle {
                            required property string modelData
                            height: 22; width: bt.implicitWidth + 14; radius: 6
                            color: Theme.bgSunken
                            border.width: 1; border.color: Theme.borderSubtle
                            Text { id: bt; anchors.centerIn: parent; text: modelData; color: Theme.ink1; font.pixelSize: 11; font.family: Theme.fontMono }
                        }
                    }
                }

                Text {
                    width: parent.width
                    text: modal.itemData ? (modal.itemData.path || "未关联本地文件") : ""
                    color: Theme.ink3
                    font.pixelSize: 11
                    font.family: Theme.fontMono
                    wrapMode: Text.WrapAnywhere
                }

                Flow {
                    width: parent.width
                    spacing: 8
                    IconButton {
                        iconName: "play"
                        label: (modal.itemData && (modal.itemData.resumeSec || 0) > 5) ? ("继续播放 (" + Theme.formatTime(modal.itemData.resumeSec) + ")") : "立即播放"
                        accentFilled: true
                        onClicked: {
                            var item = modal.itemData
                            modal.closed()
                            if (item && item.path) modal.playItem(item, false)
                        }
                    }
                    IconButton {
                        iconName: "sparkles"
                        label: "Wayland HDR 直出"
                        onClicked: {
                            var item = modal.itemData
                            modal.closed()
                            if (item && item.path) modal.playItem(item, true)
                        }
                    }
                    IconButton {
                        iconName: "heart"
                        label: (modal.itemData && modal.itemData.isFavorite) ? "已收藏" : "收藏"
                        active: !!(modal.itemData && modal.itemData.isFavorite)
                        onClicked: {
                            if (modal.itemData && modal.itemData.path) {
                                hub.toggleFavorite(modal.itemData.path)
                                modal.closed()
                            }
                        }
                    }
                    IconButton {
                        iconName: "trash"
                        label: "移出片库"
                        onClicked: {
                            if (modal.itemData && modal.itemData.path) {
                                hub.deleteMediaItem(modal.itemData.path)
                                modal.closed()
                            }
                        }
                    }
                }
            }
        }
    }
}
