pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// GPU-Tinted Vector Icon: monochrome SVG is rasterized ONCE per name/size (Qt image cache),
// then tinted by a single precompiled shader uniform. Hover/theme color changes cost ZERO
// XML re-parse, ZERO CPU SVG rasterization and ZERO texture re-upload!
Item {
    id: root
    property string name: ""
    property color color: Theme.ink1
    property real size: 16
    property bool filled: false

    width: size
    height: size
    implicitWidth: size
    implicitHeight: size

    function bodyFor(n, col, isFilled) {
        var fillAttr = isFilled ? col : "none"
        switch (n) {
        case "home": return "<path d='M3 10.5L12 3l9 7.5M5.5 9.5V20h13V9.5'/>"
        case "server": return "<rect x='3' y='3.5' width='18' height='6.5' rx='2'/><rect x='3' y='14' width='18' height='6.5' rx='2'/><circle cx='7' cy='6.75' r='1' fill='" + col + "'/><circle cx='7' cy='17.25' r='1' fill='" + col + "'/>"
        case "history": return "<path d='M3.5 12a8.5 8.5 0 1 0 2.5-6.1L3.5 8.5M3.5 4v4.5H8'/><path d='M12 7.5V12l3.2 1.8'/>"
        case "heart": return "<path fill='" + fillAttr + "' d='M12 20C4 15 3 9.5 6 6.5c2-2 4.8-1.3 6 .9 1.2-2.2 4-2.9 6-.9 3 3 2 8.5-6 13.5z'/>"
        case "ticket": return "<rect x='3' y='5.5' width='18' height='13' rx='2.5'/><path d='M9 5.5v13'/>"
        case "tv": return "<rect x='3' y='6.5' width='18' height='13' rx='2'/><path d='M8 3l4 3.5L16 3'/>"
        case "folder": return "<path d='M3 7v11.5h18v-10H12l-2.2-3H4.5z'/>"
        case "settings": return "<circle cx='12' cy='12' r='3.2'/><path d='M12 2.5v2.2M12 19.3v2.2M4.8 4.8l1.6 1.6M17.6 17.6l1.6 1.6M2.5 12h2.2M19.3 12h2.2M4.8 19.2l1.6-1.6M17.6 6.4l1.6-1.6'/><circle cx='12' cy='12' r='7'/>"
        case "search": return "<circle cx='10.8' cy='10.8' r='6.5'/><path d='M15.6 15.6L20.5 20.5'/>"
        case "sun": return "<circle cx='12' cy='12' r='4'/><path d='M12 2.5v2.5M12 19v2.5M4.5 4.5l1.8 1.8M17.7 17.7l1.8 1.8M2.5 12H5M19 12h2.5M4.5 19.5l1.8-1.8M17.7 6.3l1.8-1.8'/>"
        case "moon": return "<path d='M20 14.5A8 8 0 1 1 9.5 4a6.5 6.5 0 0 0 10.5 10.5z'/>"
        case "palette": return "<circle cx='12' cy='12' r='8.5'/><circle cx='9' cy='10' r='1.2' fill='" + col + "'/><circle cx='13.5' cy='8.5' r='1.2' fill='" + col + "'/><circle cx='16' cy='12.5' r='1.2' fill='" + col + "'/>"
        case "play": return "<polygon fill='" + col + "' stroke='none' points='7.5,4.8 19.8,12 7.5,19.2'/>"
        case "pause": return "<rect fill='" + col + "' stroke='none' x='6.5' y='5' width='4' height='14' rx='1'/><rect fill='" + col + "' stroke='none' x='13.5' y='5' width='4' height='14' rx='1'/>"
        case "prev": return "<path d='M6 6v12M18 6l-8.5 6 8.5 6z'/>"
        case "next": return "<path d='M18 6v12M6 6l8.5 6L6 18z'/>"
        case "back10": return "<path d='M12.5 7l-6 5 6 5M18.5 7l-6 5 6 5'/>"
        case "fwd10": return "<path d='M5.5 7l6 5-6 5M11.5 7l6 5-6 5'/>"
        case "volume": return "<path d='M4 9.5h4.5l5-4v13l-5-4H4z'/><path d='M16.5 8.8a4.5 4.5 0 0 1 0 6.4M19 6.5a7.5 7.5 0 0 1 0 11'/>"
        case "mute": return "<path d='M4 9.5h4.5l5-4v13l-5-4H4z'/><path d='M16.5 9l4.5 6M21 9l-4.5 6'/>"
        case "sparkles": return "<path d='M12 3c.5 8 1 8.5 9 9-8 .5-8.5 1-9 9-.5-8-1-8.5-9-9 8-.5 8.5-1 9-9z'/>"
        case "subtitles": return "<rect x='3' y='5.5' width='18' height='13' rx='2.5'/><path d='M6.5 12.5h5.5M14.5 12.5h3M6.5 15.5h3.5M12.5 15.5h5'/>"
        case "audio": return "<path d='M5 10v4M9.5 6v12M14.5 8v8M19 10.5v3'/>"
        case "split": return "<rect x='3.5' y='5' width='17' height='14' rx='2'/><path d='M12 4v16'/>"
        case "scope": return "<rect x='3.5' y='5' width='17' height='14' rx='2'/><path d='M5.5 14l3.5-4 3.5 3.5 3-5 3 3.5'/>"
        case "camera": return "<rect x='3.5' y='6.5' width='17' height='12' rx='2.5'/><circle cx='12' cy='12.5' r='3.2'/>"
        case "info": return "<circle cx='12' cy='12' r='8.5'/><path d='M12 11v5'/><circle cx='12' cy='8' r='1' fill='" + col + "' stroke='none'/>"
        case "fullscreen": return "<path d='M4 9V4h5M15 4h5v5M20 15v5h-5M9 20H4v-5'/>"
        case "back": return "<path d='M15 5.5L8.5 12l6.5 6.5'/>"
        case "chevron-down": return "<path d='M6.5 9.5L12 15l5.5-5.5'/>"
        case "sidebar": return "<rect x='3.5' y='4.5' width='17' height='15' rx='2.5'/><path d='M9.5 4.5v15'/>"
        case "headphones": return "<path d='M4.5 13a7.5 7.5 0 0 1 15 0'/><rect x='3.5' y='12.5' width='3.5' height='6' rx='1.5'/><rect x='17' y='12.5' width='3.5' height='6' rx='1.5'/>"
        case "sliders": return "<path d='M4 7h16M4 12h16M4 17h16'/><circle cx='9' cy='7' r='2' fill='" + col + "'/><circle cx='15' cy='12' r='2' fill='" + col + "'/><circle cx='10' cy='17' r='2' fill='" + col + "'/>"
        case "minimize": return "<path d='M5 12h14'/>"
        case "maximize": return "<rect x='5.5' y='5.5' width='13' height='13' rx='2'/>"
        case "close": return "<path d='M6 6l12 12M18 6L6 18'/>"
        case "plus": return "<path d='M12 5v14M5 12h14'/>"
        case "trash": return "<path d='M4.5 6.5h15M9 6.5v-2h6v2M6.5 6.5l1 13h9l1-13'/>"
        case "refresh": return "<path d='M19 12a7 7 0 1 1-2-4.9L19.5 9.5M19.5 4.5v5h-5'/>"
        case "bot": return "<rect x='4.5' y='7' width='15' height='11.5' rx='3'/><path d='M12 3.5V7'/><circle cx='9.2' cy='12.2' r='1.3' fill='" + col + "' stroke='none'/><circle cx='14.8' cy='12.2' r='1.3' fill='" + col + "' stroke='none'/>"
        case "cpu": return "<rect x='6.5' y='6.5' width='11' height='11' rx='2'/><path d='M9.5 3.5v3M14.5 3.5v3M9.5 17.5v3M14.5 17.5v3M3.5 9.5h3M3.5 14.5h3M17.5 9.5h3M17.5 14.5h3'/>"
        case "rotate": return "<path d='M20 11a8 8 0 1 0-2.3 5.6'/><path d='M20 5v6h-6'/>"
        case "link": return "<path d='M10 13a5 5 0 0 0 7.54.54l3-3a5 5 0 0 0-7.07-7.07l-1.72 1.71'/><path d='M14 11a5 5 0 0 0-7.54-.54l-3 3a5 5 0 0 0 7.07 7.07l1.71-1.71'/>"
        case "copy": return "<rect x='9' y='9' width='11' height='11' rx='2'/><path d='M5 15H4a2 2 0 0 1-2-2V4a2 2 0 0 1 2-2h9a2 2 0 0 1 2 2v1'/>"
        case "download": return "<path d='M12 3v12m0 0l-4.5-4.5M12 15l4.5-4.5'/><path d='M4 19.5h16'/>"
        case "check": return "<path d='M5 12.5l4.5 4.5L19 7.5'/>"
        case "keyboard": return "<rect x='2.5' y='5.5' width='19' height='13' rx='2.5'/><path d='M6.5 9.5h.01M10 9.5h.01M13.5 9.5h.01M17 9.5h.01M7.5 14.5h9'/>"
        case "music": return "<path d='M9 18V5l12-2v13'/><circle cx='6' cy='18' r='3'/><circle cx='18' cy='16' r='3'/>"
        case "list": return "<path d='M8 6h12M8 12h12M8 18h12M4 6h.01M4 12h.01M4 18h.01'/>"
        case "external": return "<path d='M14 4h6v6M10 14L20 4'/><path d='M18 13v6a1.5 1.5 0 0 1-1.5 1.5h-11A1.5 1.5 0 0 1 4 19V7.5A1.5 1.5 0 0 1 5.5 6h6'/>"
        case "stats": return "<path d='M4 19V5M4 19h16'/><path d='M7 15l4-5 3.5 3L19 7'/>"
        case "pin": return "<path d='M12 17v5M9 4h6l-1 5 3 3v2H7v-2l3-3-1-5z'/>"
        case "sort": return "<path d='M4 7h11M4 12h8M4 17h5'/><path d='M17 7v10m0 0l-2.5-2.5M17 17l2.5-2.5'/>"
        case "grid": return "<rect x='4' y='4' width='6.5' height='6.5' rx='1.5'/><rect x='13.5' y='4' width='6.5' height='6.5' rx='1.5'/><rect x='4' y='13.5' width='6.5' height='6.5' rx='1.5'/><rect x='13.5' y='13.5' width='6.5' height='6.5' rx='1.5'/>"
        case "gallery": return "<rect x='3.5' y='5' width='17' height='14' rx='2'/><path d='M12 5v14'/>"
        case "chevron-left": return "<path d='M14.5 6.5L9 12l5.5 5.5'/>"
        case "chevron-right": return "<path d='M9.5 6.5L15 12l-5.5 5.5'/>"
        case "folder-open": return "<path d='M3 7.5A1.5 1.5 0 0 1 4.5 6H9l2 2h8.5A1.5 1.5 0 0 1 21 9.5v8a1.5 1.5 0 0 1-1.5 1.5h-15A1.5 1.5 0 0 1 3 17.5z'/>"
        case "clock": return "<circle cx='12' cy='12' r='8.5'/><path d='M12 7.5V12l3 2'/>"
        case "filter": return "<path d='M4 6h16l-6 7v5l-4-2v-3z'/>"
        case "aperture": return "<circle cx='12' cy='12' r='8.5'/><path d='M14.3 8l5.7 9.9M9.7 8h11.5M7.4 12l5.7-9.9M9.7 16L4 6.1M14.3 16H2.8M16.6 12l-5.7 9.9'/>"
        case "shuffle": return "<path d='M16 4h4v4M4 20L20 4M20 16v4h-4M15 15l5 5M4 4l5 5'/>"
        case "film": return "<rect x='3' y='4.5' width='18' height='15' rx='2'/><path d='M7 4.5v15M17 4.5v15M3 9.5h4M3 14.5h4M17 9.5h4M17 14.5h4'/>"
        case "layers": return "<path d='M12 3l9 4.5-9 4.5-9-4.5z'/><path d='M3 12.5l9 4.5 9-4.5'/><path d='M3 17l9 4.5 9-4.5'/>"
        case "arrow-right": return "<path d='M5 12h14M13.5 6.5L19 12l-5.5 5.5'/>"
        case "arrow-up-right": return "<path d='M7 17L17 7M8.5 7H17v8.5'/>"
        case "edit": return "<path d='M12 20h9M16.5 3.5a2.1 2.1 0 0 1 3 3L8 18l-4 1 1-4z'/>"
        case "more": return "<circle cx='6' cy='12' r='1.35' fill='" + col + "' stroke='none'/><circle cx='12' cy='12' r='1.35' fill='" + col + "' stroke='none'/><circle cx='18' cy='12' r='1.35' fill='" + col + "' stroke='none'/>"
        default: return "<circle cx='12' cy='12' r='5'/>"
        }
    }

    readonly property string svgSource: {
        if (!name || name.length === 0) return ""
        var col = "%23ffffff"
        return "data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' fill='none' stroke='" + col + "' stroke-width='1.85' stroke-linecap='round' stroke-linejoin='round'>" + bodyFor(name, col, filled) + "</svg>"
    }

    onSvgSourceChanged: Qt.callLater(function() { glyphSrc.scheduleUpdate() })

    Image {
        id: glyphImg
        anchors.fill: parent
        source: root.svgSource
        sourceSize: Qt.size(Math.ceil(root.size * 2), Math.ceil(root.size * 2))
        fillMode: Image.PreserveAspectFit
        smooth: true
        mipmap: true
        cache: true
        onStatusChanged: if (status === Image.Ready) glyphSrc.scheduleUpdate()
    }

    ShaderEffectSource {
        id: glyphSrc
        anchors.fill: parent
        sourceItem: glyphImg
        hideSource: true
        live: false
        smooth: true
    }

    ShaderEffect {
        anchors.fill: parent
        property variant source: glyphSrc
        property color tint: root.color
        fragmentShader: "qrc:/luma/icon_tint.frag.qsb"
    }
}
