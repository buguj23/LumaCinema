pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// LumaCinema v0.6 — Cinema Atelier Curated Favorites Wall
// Matches 放映厅's exact symmetric full-bleed responsive poster wall & optical header.
Item {
    id: favView
    signal playMedia(string path, double resumeSec, bool directHdr, string title, int sourceId)
    signal playQueue(var items, int startIdx)
    signal posterContextMenuRequested(real gx, real gy, var item)
    signal confirmDeleteMedia(string path, string title)
    signal browseLibraryRequested()
    property var selectedDetail: null
    property bool detailWarmed: false
    readonly property bool detailOpen: selectedDetail !== null
    readonly property real scrollY: favGrid.contentY
    function closeDetail() { selectedDetail = null }

    readonly property real pagePad: 28
    readonly property real gridGap: 16
    readonly property real availGridW: Math.max(360, favGrid.width - pagePad * 2)
    readonly property int gridCols: Math.max(2, Math.floor((availGridW + gridGap) / 184))
    readonly property real cardWidth: Math.floor((availGridW - (gridCols - 1) * gridGap) / gridCols)
    readonly property real cardHeight: Math.round(cardWidth * 1.44) + 44
    readonly property real symmetricSidePad: Math.max(pagePad, Math.floor((favGrid.width - (gridCols * cardWidth + (gridCols - 1) * gridGap)) / 2))

    readonly property string latestFavBackdrop: {
        var list = Hub.favoriteItems || []
        for (let i = 0; i < list.length; ++i) {
            if (list[i].backdropPath && list[i].backdropPath.length > 0) return "file://" + list[i].backdropPath
            if (list[i].posterPath && list[i].posterPath.length > 0) return "file://" + list[i].posterPath
        }
        return ""
    }

    GridView {
        id: favGrid
        anchors.fill: parent
        bottomMargin: 44
        clip: true
        highlightFollowsCurrentItem: false
        highlightMoveDuration: 0
        model: Hub.favoriteItems
        cellWidth: favView.cardWidth + favView.gridGap
        cellHeight: favView.cardHeight + 20
        cacheBuffer: 600
        boundsBehavior: Flickable.StopAtBounds

        header: Column {
            width: favGrid.width
            spacing: 0

            AtelierPageHeader {
                width: parent.width
                eyebrow: ""
                title: "我的收藏"
                subtitle: Hub.favoriteItems.length > 0
                          ? ("已收藏 " + Hub.favoriteItems.length + " 部影片")
                          : "在片库点击海报爱心即可加入收藏"
                accentTint: "#6e2938"
                backdropUrl: favView.latestFavBackdrop
                sidePadding: favView.symmetricSidePad
            }

            Item {
                visible: Hub.favoriteItems.length === 0
                width: parent.width
                height: Math.max(380, favView.height - 170)
                BentoMotion {
                    anchors.centerIn: parent
                    width: Math.min(460, parent.width - favView.symmetricSidePad * 2)
                    height: favEmptyCol.implicitHeight + 56
                    active: Hub.favoriteItems.length === 0
                    animateOnMount: true
                    enterOffsetY: 12
                    enterDuration: Theme.durDrawerEnter
                    exitDuration: Theme.durDrawerExit

                    Rectangle {
                        anchors.fill: parent
                        radius: 16
                        color: Theme.darkMode ? "#d414171e" : Theme.bgRaised
                        border.width: 1; border.color: Theme.cardRim

                        Column {
                            id: favEmptyCol
                            anchors.centerIn: parent
                            width: parent.width - 40
                            spacing: 10
                            Rectangle {
                                anchors.horizontalCenter: parent.horizontalCenter
                                width: 56; height: 56; radius: 28
                                color: Theme.uiAccentSoft
                                VectorIcon { anchors.centerIn: parent; name: "heart"; size: 26; color: Theme.uiAccent }
                            }
                            Item { width: 1; height: 2 }
                            Text { anchors.horizontalCenter: parent.horizontalCenter; text: "尚未收藏任何影片"; color: Theme.ink1; font.pixelSize: 17; font.weight: Font.DemiBold }
                            Text {
                                anchors.horizontalCenter: parent.horizontalCenter
                                width: parent.width
                                horizontalAlignment: Text.AlignHCenter
                                wrapMode: Text.Wrap
                                text: "在放映厅或网格视图中点击海报上的爱心，\n喜欢的影片会整齐收纳在这里。"
                                color: Theme.ink3; font.pixelSize: 12; lineHeight: 1.4
                            }
                            Item { width: 1; height: 4 }
                            Item {
                                width: parent.width; height: 34
                                Row {
                                    anchors.centerIn: parent; spacing: 10
                                    IconButton {
                                        iconName: "heart"; label: "去放映厅浏览"; compact: true; accentFilled: true; buttonHeight: 34
                                        onClicked: favView.browseLibraryRequested()
                                    }
                                }
                            }
                        }
                    }
                }
            }

            Item { visible: Hub.favoriteItems.length > 0; width: 1; height: 20 }
        }

        delegate: Item {
            id: itemObj94
            required property int index
            required property var modelData
            width: favGrid.cellWidth
            height: favGrid.cellHeight

            BentoMotion {
                x: favView.symmetricSidePad - Math.floor((itemObj94.index % favView.gridCols) * 0)
                width: favView.cardWidth
                height: favView.cardHeight
                staggerIndex: Math.min(itemObj94.index, 11)
                enterOffsetY: 12
                enterDuration: Theme.durDrawerEnter

                PosterCard {
                    anchors.fill: parent
                    itemData: itemObj94.modelData
                    onClicked: function(item) { favView.detailWarmed = true; favView.selectedDetail = item }
                    onPlayClicked: function(item) {
                        if (item.episodes && item.episodes.length > 1) favView.playQueue(item.episodes, 0)
                        else favView.playMedia(item.path, item.resumeSec || 0, false, item.title || "", item.sourceId || 0)
                    }
                    onFavoriteToggled: function(item) {
                        if (item.episodes && item.episodes.length > 1) {
                            let paths = []
                            for (let i = 0; i < item.episodes.length; ++i) {
                                if (item.episodes[i] && item.episodes[i].path) paths.push(item.episodes[i].path)
                            }
                            Hub.setFavoriteBatch(paths, !item.isFavorite, item.sourceId || 0)
                        } else {
                            Hub.toggleFavorite(item.path, item.sourceId || 0)
                        }
                    }
                    onContextMenuRequested: function(gx, gy, item) { favView.posterContextMenuRequested(gx, gy, item) }
                }
            }
        }
    }

    Loader {
        id: detailLoader
        anchors.fill: parent
        z: 40
        active: favView.selectedDetail !== null || favView.detailWarmed
        sourceComponent: DetailSheet {
            itemData: favView.selectedDetail
            onClosed: favView.selectedDetail = null
            onPlayItem: function(item, directHdr) { favView.playMedia(item.path, item.resumeSec || 0, directHdr, item.title || "", item.sourceId || 0) }
            onPlayEpisodeQueue: function(eps, startIdx) { favView.playQueue(eps, startIdx) }
            onConfirmDeleteItem: function(item) { favView.confirmDeleteMedia(item.path, item.title || "未命名影片") }
        }
    }
}
