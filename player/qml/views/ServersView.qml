pragma ComponentBehavior: Bound
import QtQuick
import LumaCinema

// Remote VFS (WebDAV/OpenList, Jellyfin, Emby, Plex, OpenSubsonic, HTTP) & Local File Browser
// - Passes ephemeral HTTP auth headers in-memory (NEVER in playUrl!)
// - Real parent-directory stack navigation (hub.browseRemoteParent())
// - Bounded elided paths safe at 960x600 minimum window width
// - Virtualized ListViews for fast browsing of large directories
Item {
    id: serversView
    signal playMedia(string path, double resumeSec, bool directHdr, string title, var httpHeaders, int sourceId)
    signal confirmDeleteSource(int id, string name)

    property string selectedProto: "webdav" // webdav | jellyfin | emby | plex | subsonic | http
    property bool addDrawerOpen: Hub.sources.length === 0
    readonly property real scrollY: serversFlick.contentY

    Connections {
        target: Hub
        function onSourceAdded(ok) {
            if (ok) {
                nameInput.text = ""
                urlInput.text = ""
                userInput.text = ""
                secretInput.text = ""
                serversView.addDrawerOpen = false
            }
        }
    }

    function buildBreadcrumbs(p) {
        var raw = String(p || "/")
        var parts = raw.split("/").filter(function(s) { return s.length > 0 })
        var out = [{ label: "/", fullPath: "/" }]
        var acc = ""
        for (let i = 0; i < parts.length; ++i) {
            acc += "/" + parts[i]
            out.push({ label: parts[i], fullPath: acc })
        }
        return out
    }

    Flickable {
        id: serversFlick
        anchors.fill: parent
        contentWidth: width
        contentHeight: outerServerCol.implicitHeight + 48
        boundsBehavior: Flickable.StopAtBounds
        clip: true

        Column {
            id: outerServerCol
            width: parent.width
            spacing: 0

            AtelierPageHeader {
                width: parent.width
                eyebrow: ""
                title: "媒体源与文件库"
                subtitle: Hub.sources.length > 0
                          ? ("已连接 " + Hub.sources.length + " 个远程节点 · 支持 WebDAV、Jellyfin、Emby、Plex 与 OpenSubsonic")
                          : "支持 WebDAV / OpenList、Jellyfin、Emby、Plex、OpenSubsonic 与本地目录浏览"
                accentTint: "#2b3d63"
                sidePadding: 28

                IconButton {
                    iconName: serversView.addDrawerOpen ? "close" : "plus"
                    label: serversView.addDrawerOpen ? "收起表单" : "连接服务器"
                    compact: true; onDarkSurface: Theme.darkMode
                    accentFilled: !serversView.addDrawerOpen
                    outlined: serversView.addDrawerOpen
                    onClicked: serversView.addDrawerOpen = !serversView.addDrawerOpen
                }
            }

        Column {
            id: col
            anchors.left: parent.left; anchors.right: parent.right
            anchors.leftMargin: 28; anchors.rightMargin: 28
            topPadding: 16
            spacing: 16

            // Section 1: Collapsible Add Remote Source Drawer (GPU-composited via BentoMotion)
            Item {
                width: parent.width
                height: serversView.addDrawerOpen ? (addCol.implicitHeight + 32) : 0
                visible: serversView.addDrawerOpen
                clip: true

                BentoMotion {
                    anchors.fill: parent
                    active: serversView.addDrawerOpen
                    enterOffsetY: -10
                    enterDuration: Theme.durDrawerEnter
                    exitDuration: Theme.durDrawerExit

            Rectangle {
                anchors.fill: parent; radius: 14
                color: Theme.darkMode ? "#cc13161c" : Theme.bgRaised
                border.width: 1
                border.color: Theme.cardRim

                Column {
                    id: addCol
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                    anchors.margins: 16; spacing: 12

                    Item {
                        width: parent.width; height: 28
                        Text { anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; text: "添加媒体服务器"; color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold }
                        Text { anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; text: "凭据仅用于内存鉴权，不写入播放链接"; color: Theme.ink3; font.pixelSize: 11 }
                    }

                    SegmentedControl {
                        width: Math.min(720, parent.width); onDarkSurface: false
                        currentValue: serversView.selectedProto
                        options: [
                            { value: "webdav",   label: "WebDAV" },
                            { value: "jellyfin", label: "Jellyfin" },
                            { value: "emby",     label: "Emby" },
                            { value: "plex",     label: "Plex" },
                            { value: "subsonic", label: "OpenSubsonic" },
                            { value: "http",     label: "HTTP 直链" }
                        ]
                        onSelected: function(v) { serversView.selectedProto = v }
                    }

                    Row {
                        width: parent.width; spacing: 8
                        Rectangle {
                            width: Math.min(180, parent.width * 0.28); height: 36; radius: 8; color: Theme.fieldBg
                            border.width: 1; border.color: nameInput.activeFocus ? Theme.uiAccent : Theme.borderSubtle
                            TextInput {
                                id: nameInput
                                anchors.fill: parent; anchors.margins: 8; color: Theme.ink1; font.pixelSize: 12; clip: true
                                activeFocusOnTab: true
                                Accessible.role: Accessible.EditableText
                                Accessible.name: "服务器备注名"
                                Text { visible: nameInput.text.length === 0; text: "服务器备注名"; color: Theme.ink3; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                            }
                        }
                        Rectangle {
                            width: parent.width - Math.min(180, parent.width * 0.28) - 8; height: 36; radius: 8; color: Theme.fieldBg
                            border.width: 1; border.color: urlInput.activeFocus ? Theme.uiAccent : Theme.borderSubtle
                            TextInput {
                                id: urlInput
                                anchors.fill: parent; anchors.margins: 8; color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 11; clip: true
                                activeFocusOnTab: true
                                Accessible.role: Accessible.EditableText
                                Accessible.name: "服务器地址"
                                Text {
                                    visible: urlInput.text.length === 0
                                    text: serversView.selectedProto === "webdav"
                                          ? "http://127.0.0.1:5244/dav"
                                          : serversView.selectedProto === "plex"
                                              ? "http://192.168.1.10:32400"
                                              : serversView.selectedProto === "subsonic"
                                                  ? "http://192.168.1.10:4533"
                                                  : serversView.selectedProto === "http"
                                                      ? "https://example.com/movie.mkv"
                                                      : "http://192.168.1.10:8096"
                                    color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11; anchors.verticalCenter: parent.verticalCenter
                                }
                            }
                        }
                    }

                    Column {
                        width: parent.width
                        spacing: 10
                        Row {
                            id: credRow
                            width: parent.width; spacing: 8
                            readonly property bool hasUser: serversView.selectedProto !== "http" && serversView.selectedProto !== "plex"
                            Rectangle {
                                visible: credRow.hasUser
                                width: Math.min(240, credRow.width * 0.3); height: 36; radius: 8; color: Theme.fieldBg
                                border.width: 1; border.color: userInput.activeFocus ? Theme.uiAccent : Theme.cardRim
                                TextInput {
                                    id: userInput
                                    anchors.fill: parent; anchors.margins: 8; color: Theme.ink1; font.pixelSize: 12; clip: true
                                    activeFocusOnTab: true
                                    Accessible.role: Accessible.EditableText
                                    Accessible.name: serversView.selectedProto === "subsonic" ? "OpenSubsonic 用户名" : "服务器用户名"
                                    Text {
                                        visible: userInput.text.length === 0
                                        text: serversView.selectedProto === "subsonic" ? "用户名（Navidrome / Subsonic）" : "用户名（可选）"
                                        color: Theme.ink3; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter
                                    }
                                }
                            }
                            Rectangle {
                                visible: serversView.selectedProto !== "http"
                                width: Math.max(120, credRow.width - (credRow.hasUser ? Math.min(240, credRow.width * 0.3) + 8 : 0)); height: 36; radius: 8; color: Theme.fieldBg
                                border.width: 1; border.color: secretInput.activeFocus ? Theme.uiAccent : Theme.cardRim
                                TextInput {
                                    id: secretInput
                                    anchors.fill: parent; anchors.margins: 8; color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 11; clip: true
                                    echoMode: TextInput.Password
                                    activeFocusOnTab: true
                                    Accessible.role: Accessible.EditableText
                                    Accessible.name: serversView.selectedProto === "webdav"
                                                     ? "服务器密码"
                                                     : serversView.selectedProto === "plex"
                                                         ? "Plex X-Plex-Token"
                                                         : serversView.selectedProto === "subsonic"
                                                             ? "OpenSubsonic 密码"
                                                             : "API Key 或 Access Token"
                                    Text {
                                        visible: secretInput.text.length === 0
                                        text: serversView.selectedProto === "webdav"
                                              ? "密码（支持 Basic Auth）"
                                              : serversView.selectedProto === "plex"
                                                  ? "X-Plex-Token"
                                                  : serversView.selectedProto === "subsonic"
                                                      ? "密码（Basic Auth，仅内存鉴权）"
                                                      : "API Key / Access Token"
                                        color: Theme.ink3; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter
                                    }
                                }
                            }
                        }
                        Item {
                            width: parent.width
                            height: 32
                            Text {
                                anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                                width: Math.max(0, parent.width - saveBtn.implicitWidth - 16)
                                text: "填写地址后自动连通性测试并写入媒体源"
                                color: Theme.ink3; font.pixelSize: 11; elide: Text.ElideRight
                            }
                            IconButton {
                                id: saveBtn
                                anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                                iconName: "plus"; label: "测试并保存"; compact: true; accentFilled: true; buttonHeight: 32
                                enabled: urlInput.text.trim().length > 0
                                onClicked: {
                                    if (urlInput.text.trim().length > 0) {
                                        Hub.addRemoteSource(nameInput.text, serversView.selectedProto, urlInput.text, userInput.text, secretInput.text)
                                    }
                                }
                            }
                        }
                    }

                    Text {
                        text: "SMB / NFS / 网盘挂载建议使用系统 GVFS/cifs 或 OpenList WebDAV 接入，保证低延迟与完整权限管理。"
                        color: Theme.ink3; font.pixelSize: 11; wrapMode: Text.Wrap; width: parent.width
                    }
                }
            }
                }
            } // end addDrawer Item

            // Section 2: Saved Remote Sources
            Column {
                width: parent.width; spacing: 8
                visible: Hub.sources.length > 0
                Text { text: "已配置服务器 · " + Hub.sources.length; color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold }

                Repeater {
                    model: Hub.sources
                    Rectangle {
                        id: srvNodeCard
                        required property var modelData
                        width: parent.width; height: 68; radius: 12
                        color: srvNodeHover.hovered
                               ? (Theme.darkMode ? "#1c202a" : Theme.bgRaised)
                               : (Theme.darkMode ? "#cc13161c" : Theme.bgRaised)
                        border.width: 1
                        border.color: srvNodeHover.hovered
                                      ? (Theme.darkMode ? "#50ffffff" : Theme.accent)
                                      : Theme.borderSubtle
                        Behavior on color { ColorAnimation { duration: Theme.durFast } }
                        Behavior on border.color { ColorAnimation { duration: Theme.durFast } }
                        HoverHandler { id: srvNodeHover }

                        Row {
                            anchors.left: parent.left; anchors.leftMargin: 14; anchors.verticalCenter: parent.verticalCenter
                            width: parent.width - 238
                            spacing: 10
                            Rectangle {
                                width: 8; height: 8; radius: 4
                                color: !!srvNodeCard.modelData.online ? "#22c55e" : "#ef4444"
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            Column {
                                width: parent.width - 20; spacing: 2
                                Text {
                                    text: srvNodeCard.modelData.name + "  [" + (srvNodeCard.modelData.protocol || "").toUpperCase() + "]"
                                          + (srvNodeCard.modelData.secretStorage === "keyring"
                                                 ? " · 钥匙串已认证"
                                                 : srvNodeCard.modelData.secretStorage === "memory"
                                                     ? (srvNodeCard.modelData.hasSecret ? " · 仅本次会话认证" : " · 凭据已失效（请重输）")
                                                     : srvNodeCard.modelData.secretStorage === "plaintext_fallback"
                                                         ? " · 本地明文凭据"
                                                         : (srvNodeCard.modelData.hasSecret ? " · 已认证" : ""))
                                    color: Theme.ink1; font.pixelSize: 13; font.weight: Font.Medium; elide: Text.ElideRight; width: parent.width
                                }
                                Text {
                                    text: srvNodeCard.modelData.lastError && srvNodeCard.modelData.lastError.length > 0 ? ("错误: " + srvNodeCard.modelData.lastError) : srvNodeCard.modelData.url
                                    color: srvNodeCard.modelData.lastError && srvNodeCard.modelData.lastError.length > 0 ? "#ef4444" : Theme.ink3
                                    font.family: Theme.fontMono; font.pixelSize: 11; elide: Text.ElideMiddle; width: parent.width
                                }
                            }
                        }

                        Row {
                            anchors.right: parent.right; anchors.rightMargin: 12; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                            IconButton { iconName: "refresh"; label: "测试"; compact: true; onClicked: Hub.testRemoteSource(srvNodeCard.modelData.id) }
                            IconButton {
                                iconName: srvNodeCard.modelData.protocol === "http" ? "play" : "folder"
                                label: srvNodeCard.modelData.protocol === "http" ? "播放" : "浏览"
                                compact: true; accentFilled: true
                                onClicked: {
                                    if (srvNodeCard.modelData.protocol === "http") {
                                        serversView.playMedia(srvNodeCard.modelData.url, 0, false, srvNodeCard.modelData.name, [], srvNodeCard.modelData.id || 0)
                                    } else {
                                        Hub.browseRemoteSource(srvNodeCard.modelData.id, "")
                                    }
                                }
                            }
                            IconButton { iconName: "trash"; compact: true; tooltip: "删除服务器"; onClicked: serversView.confirmDeleteSource(srvNodeCard.modelData.id, srvNodeCard.modelData.name) }
                        }
                    }
                }
            }

            // Section 3: Virtualized Live Remote VFS Directory Browser
            Rectangle {
                visible: Hub.remoteBrowseSourceId > 0
                width: parent.width; height: Math.min(390, 96 + Math.max(44, Hub.remoteBrowseEntries.length * 42)); radius: Theme.radiusCard
                color: Theme.bgRaised; border.width: 1; border.color: Theme.accent

                Column {
                    anchors.fill: parent; anchors.margins: 16; spacing: 10

                    Item {
                        width: parent.width; height: 32
                        Row {
                            id: remLeftRow
                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                            width: Math.max(120, parent.width - remRightRow.implicitWidth - 12)
                            spacing: 8
                            VectorIcon { name: "server"; size: 15; color: Theme.accent; anchors.verticalCenter: parent.verticalCenter }
                            Text {
                                text: "远程浏览 · " + Hub.remoteBrowseTitle + (Hub.remoteBrowseSubpath.length > 0 ? (" / " + Hub.remoteBrowseSubpath) : "")
                                color: Theme.ink1; font.pixelSize: 13; font.weight: Font.DemiBold
                                width: Math.max(80, parent.width - 26); elide: Text.ElideMiddle
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }
                        Row {
                            id: remRightRow
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                            IconButton {
                                visible: Hub.remoteBrowseSubpath.length > 0
                                iconName: "back"; label: "返回上级"; compact: true
                                onClicked: Hub.browseRemoteParent()
                            }
                            IconButton { iconName: "close"; label: "关闭"; compact: true; onClicked: Hub.closeRemoteBrowser() }
                        }
                    }

                    Text {
                        visible: Hub.remoteBrowseError.length > 0
                        text: "读取失败：" + Hub.remoteBrowseError
                        color: "#ef4444"; font.pixelSize: 12; wrapMode: Text.Wrap; width: parent.width
                    }

                    Text {
                        visible: Hub.remoteBrowseLoading && Hub.remoteBrowseError.length === 0
                        text: "正在读取远程目录…"
                        color: Theme.ink3; font.pixelSize: 12
                    }

                    Text {
                        visible: !Hub.remoteBrowseLoading && Hub.remoteBrowseError.length === 0 && Hub.remoteBrowseEntries.length === 0
                        text: "当前目录暂无可播放媒体"
                        color: Theme.ink3; font.pixelSize: 12
                    }

                    ListView {
                        visible: Hub.remoteBrowseEntries.length > 0
                        width: Math.max(0, parent.width)
                        height: Math.max(44, parent.height - 52)
                        spacing: 4; clip: true
                        highlightFollowsCurrentItem: false
                        highlightResizeDuration: 0
                        highlightMoveDuration: 0
                        boundsBehavior: Flickable.StopAtBounds
                        interactive: contentHeight > height
                        model: Hub.remoteBrowseEntries
                        delegate: Rectangle {
                            id: browseRow
                            required property var modelData
                            readonly property bool hasPoster: !!(modelData.posterUrl && (String(browseRow.modelData.posterUrl).indexOf("http://") === 0 || String(browseRow.modelData.posterUrl).indexOf("https://") === 0))
                            width: Math.max(0, ListView.view.width); height: hasPoster ? 48 : 38; radius: 8
                            color: rMa.containsMouse ? Theme.bgControl : "transparent"
                            border.width: rMa.containsMouse ? 1 : 0
                            border.color: Qt.rgba(Theme.uiAccent.r, Theme.uiAccent.g, Theme.uiAccent.b, 0.25)

                            Row {
                                anchors.left: parent.left; anchors.leftMargin: 10; anchors.verticalCenter: parent.verticalCenter
                                width: parent.width - 156; spacing: 10
                                Item {
                                    width: browseRow.hasPoster ? 28 : 18
                                    height: browseRow.hasPoster ? 38 : 18
                                    anchors.verticalCenter: parent.verticalCenter
                                    RoundedImage {
                                        id: remThumb
                                        visible: browseRow.hasPoster && ready
                                        anchors.fill: parent; radius: 4
                                        source: browseRow.hasPoster ? String(browseRow.modelData.posterUrl) : ""
                                        maxDecodeWidth: 96
                                    }
                                    VectorIcon { visible: !remThumb.visible; anchors.centerIn: parent; name: browseRow.modelData.isDir ? "folder" : "play"; size: 15; color: browseRow.modelData.isDir ? Theme.uiAccent : Theme.ink3 }
                                }
                                Text { text: browseRow.modelData.name; color: Theme.ink1; font.pixelSize: 13; elide: Text.ElideRight; width: parent.width - 38; anchors.verticalCenter: parent.verticalCenter }
                            }
                            Row {
                                anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter
                                spacing: 6
                                Text {
                                    anchors.verticalCenter: parent.verticalCenter
                                    text: {
                                        if (browseRow.modelData.isDir) return "目录"
                                        var p = []
                                        if ((browseRow.modelData.durationSec || 0) > 1) p.push(Theme.formatTime(browseRow.modelData.durationSec))
                                        if ((browseRow.modelData.sizeBytes || 0) > 0) p.push(Theme.formatSize(browseRow.modelData.sizeBytes))
                                        return p.join(" · ")
                                    }
                                    color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                                }
                                VectorIcon {
                                    visible: browseRow.modelData.isDir
                                    name: "chevron-right"; size: 14; color: rMa.containsMouse ? Theme.uiAccent : Theme.ink3
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                            }
                            MouseArea {
                                id: rMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    if (browseRow.modelData.isDir) {
                                        Hub.browseRemoteSource(Hub.remoteBrowseSourceId, browseRow.modelData.path)
                                    } else if (browseRow.modelData.playUrl && browseRow.modelData.playUrl.length > 0) {
                                        serversView.playMedia(browseRow.modelData.playUrl, 0, false, browseRow.modelData.name, browseRow.modelData.httpHeaders || [], browseRow.modelData.sourceId || Hub.remoteBrowseSourceId || 0)
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // Section 4: Virtualized Local File System Browser (bounded path text!)
            Rectangle {
                width: parent.width; height: 420; radius: Theme.radiusCard
                color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle

                Column {
                    anchors.fill: parent; anchors.margins: 16; spacing: 10

                    Item {
                        width: parent.width; height: 32
                        Row {
                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                            width: Math.max(120, parent.width - locBtns.implicitWidth - 12)
                            spacing: 6
                            IconButton { iconName: "back"; compact: true; outlined: true; tooltip: "上一级目录"; onClicked: if (Hub.browseParent.length > 0) Hub.browseFolder(Hub.browseParent) }

                            // Interactive Clickable Path Breadcrumbs
                            Flickable {
                                width: Math.max(80, parent.width - 42); height: 28
                                contentWidth: crumbRow.implicitWidth; contentHeight: height
                                clip: true; boundsBehavior: Flickable.StopAtBounds
                                anchors.verticalCenter: parent.verticalCenter
                                Row {
                                    id: crumbRow
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 2
                                    Repeater {
                                        model: serversView.buildBreadcrumbs(Hub.browsePath)
                                        Row {
                                            id: crumbItem
                                            required property int index
                                            required property var modelData
                                            readonly property bool isLast: index === serversView.buildBreadcrumbs(Hub.browsePath).length - 1
                                            spacing: 2; anchors.verticalCenter: parent.verticalCenter
                                            Text {
                                                visible: crumbItem.index > 0
                                                text: "›"; color: Theme.ink4; font.pixelSize: 12
                                                anchors.verticalCenter: parent.verticalCenter
                                            }
                                            Rectangle {
                                                height: 24; width: cLbl.implicitWidth + 12; radius: 6
                                                color: cMa.containsMouse ? Theme.bgControl : "transparent"
                                                Text {
                                                    id: cLbl; anchors.centerIn: parent
                                                    text: crumbItem.modelData.label
                                                    color: crumbItem.isLast ? Theme.ink1 : Theme.ink2
                                                    font.family: Theme.fontMono; font.pixelSize: 11
                                                    font.weight: crumbItem.isLast ? Font.DemiBold : Font.Normal
                                                }
                                                MouseArea {
                                                    id: cMa; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                                    onClicked: Hub.browseFolder(crumbItem.modelData.fullPath)
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        Row {
                            id: locBtns
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                            IconButton { iconName: "home"; label: "视频"; compact: true; outlined: true; tooltip: "跳转至默认视频目录"; onClicked: Hub.browseFolder(Desktop.defaultVideosDir || Hub.defaultVideosDir) }
                            IconButton { iconName: "folder"; label: "收藏此目录"; compact: true; outlined: true; onClicked: Hub.addFolderBookmark("", Hub.browsePath) }
                            IconButton { iconName: "refresh"; label: "扫描入库"; compact: true; accentFilled: true; onClicked: Hub.scanFolder(Hub.browsePath) }
                        }
                    }

                    Rectangle { width: parent.width; height: 1; color: Theme.borderSubtle }

                    Text {
                        visible: Hub.browseEntries.length === 0
                        width: parent.width
                        topPadding: 16
                        horizontalAlignment: Text.AlignHCenter
                        text: "当前目录为空，或包含的媒体格式暂不受支持"
                        color: Theme.ink3; font.pixelSize: 12
                    }

                    ListView {
                        visible: Hub.browseEntries.length > 0
                        width: Math.max(0, parent.width)
                        height: Math.max(44, parent.height - 54)
                        spacing: 4; clip: true
                        highlightFollowsCurrentItem: false
                        highlightResizeDuration: 0
                        highlightMoveDuration: 0
                        boundsBehavior: Flickable.StopAtBounds
                        interactive: contentHeight > height
                        model: Hub.browseEntries
                        delegate: Rectangle {
                            id: rectangleObj495
                            required property var modelData
                            readonly property int bookmarkCount: {
                                if (!modelData.isDir) return -1
                                var bms = Hub.folderBookmarks || []
                                for (var i = 0; i < bms.length; ++i) {
                                    if (String(bms[i].path || "") === String(modelData.path || "") && bms[i].itemCount !== undefined)
                                        return Number(bms[i].itemCount)
                                }
                                return -1
                            }
                            width: Math.max(0, ListView.view.width); height: 40; radius: 8
                            color: rowMa.containsMouse ? Theme.bgControl : "transparent"
                            border.width: rowMa.containsMouse ? 1 : 0
                            border.color: Qt.rgba(Theme.uiAccent.r, Theme.uiAccent.g, Theme.uiAccent.b, 0.25)

                            Row {
                                anchors.left: parent.left; anchors.leftMargin: 10; anchors.verticalCenter: parent.verticalCenter
                                width: parent.width - 178; spacing: 10
                                VectorIcon { name: rectangleObj495.modelData.isDir ? "folder" : "play"; size: 15; color: rectangleObj495.modelData.isDir ? Theme.uiAccent : Theme.ink3; anchors.verticalCenter: parent.verticalCenter }
                                Text { text: rectangleObj495.modelData.name; color: Theme.ink1; font.pixelSize: 13; elide: Text.ElideRight; width: parent.width - 28; anchors.verticalCenter: parent.verticalCenter }
                            }
                            Row {
                                anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter
                                spacing: 6
                                Text {
                                    anchors.verticalCenter: parent.verticalCenter
                                    text: rectangleObj495.modelData.isDir
                                          ? (rectangleObj495.bookmarkCount >= 0 ? (rectangleObj495.bookmarkCount + " 部影片") : "文件夹")
                                          : Theme.formatSize(rectangleObj495.modelData.sizeBytes)
                                    color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11
                                }
                                IconButton {
                                    visible: rectangleObj495.modelData.isDir
                                    anchors.verticalCenter: parent.verticalCenter
                                    iconName: "refresh"; compact: true; tooltip: "扫描此目录入库"
                                    opacity: rowMa.containsMouse ? 1.0 : 0.0
                                    enabled: rowMa.containsMouse
                                    onClicked: Hub.scanFolder(rectangleObj495.modelData.path)
                                }
                                VectorIcon {
                                    visible: rectangleObj495.modelData.isDir
                                    name: "chevron-right"; size: 14; color: rowMa.containsMouse ? Theme.uiAccent : Theme.ink3
                                    anchors.verticalCenter: parent.verticalCenter
                                }
                            }
                            MouseArea {
                                id: rowMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    if (rectangleObj495.modelData.isDir) Hub.browseFolder(rectangleObj495.modelData.path)
                                    else serversView.playMedia(rectangleObj495.modelData.path, 0, false, "", [], 0)
                                }
                            }
                        }
                    }
                }
            }
        }
        } // end outerServerCol
    }
}
