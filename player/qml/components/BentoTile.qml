pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Shared Matte Tonal Bento Tile Container
// - Strictly matte (zero ShaderEffectSource, MultiEffect, or live backdrop blur)
// - Standardized 22px Bento radius (Theme.radiusBentoTile) and crisp 1px outlineVariant hairline
Item {
    id: tile

    property real radius: Theme.radiusBentoTile
    property color surfaceColor: Theme.bgRaised
    property color borderColor: Theme.borderSubtle
    property real borderWidth: 1
    property bool clipContent: true
    default property alias contentData: contentLayer.data

    Rectangle {
        id: surfaceRect
        objectName: "bentoTileSurface"
        anchors.fill: parent
        radius: tile.radius
        color: tile.surfaceColor
        border.width: tile.borderWidth
        border.color: tile.borderColor
        clip: tile.clipContent

        Item {
            id: contentLayer
            anchors.fill: parent
        }
    }
}
