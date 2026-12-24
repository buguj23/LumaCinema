import QtQuick
import "../components"

// Virtualized GridView Favorites Wall with proper 180x294 spacing around 164x278 PosterCard (zero overlap!)
Item {
    id: favView
    signal playMedia(string path, double resumeSec, bool directHdr, string title, int sourceId)
    signal playQueue(var items, int startIdx)
    signal posterContextMenuRequested(real gx, real gy, var item)
    signal confirmDeleteMedia(string path, string title)
    property var selectedDetail: null
    readonly property bool detailOpen: selectedDetail !== null
    function closeDetail() { selectedDetail = null }

    Column {
        anchors.fill: parent
        anchors.topMargin: 64
        anchors.leftMargin: 24
        anchors.rightMargin: 14
        anchors.bottomMargin: 16
        spacing: 16

        Text {
            text: "我的收藏 (" + hub.favoriteItems.length + ")"
            color: Theme.ink1
            font.family: Theme.fontSans
            font.pixelSize: 16
            font.weight: Font.DemiBold
        }

        Rectangle {
            visible: hub.favoriteItems.length === 0
            width: parent.width - 10; height: 150; radius: Theme.radiusCard
            color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle
            Text {
                anchors.centerIn: parent
                text: "暂无收藏影片 · 点击任意海报右上角爱心即可收藏"
                color: Theme.ink3; font.family: Theme.fontSans; font.pixelSize: 13
            }
        }

        GridView {
            visible: hub.favoriteItems.length > 0
            width: parent.width
            height: Math.max(200, parent.height - 40)
            clip: true
            model: hub.favoriteItems
            cellWidth: 180
            cellHeight: 294
            cacheBuffer: 400
            boundsBehavior: Flickable.StopAtBounds

            delegate: Item {
                required property var modelData
                width: 180; height: 294
                PosterCard {
                    itemData: modelData
                    onClicked: function(item) { favView.selectedDetail = item }
                    onPlayClicked: function(item) {
                        if (item.episodes && item.episodes.length > 1) favView.playQueue(item.episodes, 0)
                        else favView.playMedia(item.path, item.resumeSec || 0, false, item.title || "", item.sourceId || 0)
                    }
                    onFavoriteToggled: function(item) {
                        if (item.episodes && item.episodes.length > 1) {
                            var paths = []
                            for (var i = 0; i < item.episodes.length; ++i) {
                                if (item.episodes[i] && item.episodes[i].path) paths.push(item.episodes[i].path)
                            }
                            hub.setFavoriteBatch(paths, !item.isFavorite, item.sourceId || 0)
                        } else {
                            hub.toggleFavorite(item.path, item.sourceId || 0)
                        }
                    }
                    onContextMenuRequested: function(gx, gy, item) { favView.posterContextMenuRequested(gx, gy, item) }
                }
            }
        }
    }

    DetailSheet {
        z: 40
        itemData: favView.selectedDetail
        onClosed: favView.selectedDetail = null
        onPlayItem: function(item, directHdr) { favView.playMedia(item.path, item.resumeSec || 0, directHdr, item.title || "", item.sourceId || 0) }
        onPlayEpisodeQueue: function(eps, startIdx) { favView.playQueue(eps, startIdx) }
        onConfirmDeleteItem: function(item) { favView.confirmDeleteMedia(item.path, item.title || "未命名影片") }
    }
}
