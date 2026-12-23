import QtQuick
import "../components"

Item {
    id: serversView
    signal playMedia(string path, double resumeSec, bool directHdr, string title)
    signal confirmDeleteSource(int id, string name)

    // Honestly expose ONLY protocols backed by real working VFS clients in luma-hub!
    property string selectedProto: "webdav" // webdav | jellyfin | emby | http

    Flickable {
        anchors.fill: parent
        contentWidth: width
        contentHeight: col.implicitHeight + 60
        clip: true

        Column {
            id: col
            anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
            anchors.topMargin: 64; anchors.leftMargin: 24; anchors.rightMargin: 24
            spacing: 20

            // Section 1: Add Real Remote Source (WebDAV/OpenList, Jellyfin, Emby, HTTP) with Credentials!
            Rectangle {
                width: parent.width; height: addCol.implicitHeight + 32; radius: Theme.radiusCard
                color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle

                Column {
                    id: addCol
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                    anchors.margins: 16; spacing: 12

                    Text { text: "添加媒体服务器与 WebDAV / OpenList（支持认证与真实目录浏览）"; color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold }

                    Flow {
                        width: parent.width; spacing: 6
                        Repeater {
                            model: [
                                { id: "webdav",   label: "WebDAV / OpenList" },
                                { id: "jellyfin", label: "Jellyfin" },
                                { id: "emby",     label: "Emby" },
                                { id: "http",     label: "HTTP 直链" }
                            ]
                            IconButton {
                                required property var modelData
                                label: modelData.label; compact: true
                                active: serversView.selectedProto === modelData.id
                                onClicked: serversView.selectedProto = modelData.id
                            }
                        }
                    }

                    Row {
                        width: parent.width; spacing: 8
                        Rectangle {
                            width: 150; height: 34; radius: 8; color: Theme.fieldBg; border.width: 1; border.color: Theme.borderSubtle
                            TextInput {
                                id: nameInput
                                anchors.fill: parent; anchors.margins: 8; color: Theme.ink1; font.pixelSize: 12; clip: true
                                Text { visible: nameInput.text.length === 0; text: "名称（如 NAS）"; color: Theme.ink3; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                            }
                        }
                        Rectangle {
                            width: Math.max(200, addCol.width - 160); height: 34; radius: 8; color: Theme.fieldBg; border.width: 1; border.color: Theme.borderSubtle
                            TextInput {
                                id: urlInput
                                anchors.fill: parent; anchors.margins: 8; color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 12; clip: true
                                Text {
                                    visible: urlInput.text.length === 0
                                    text: serversView.selectedProto === "webdav" ? "http://127.0.0.1:5244/dav"
                                        : (serversView.selectedProto === "jellyfin" || serversView.selectedProto === "emby") ? "http://192.168.1.10:8096"
                                        : "https://example.com/movie.mkv"
                                    color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter
                                }
                            }
                        }
                    }

                    Row {
                        width: parent.width; spacing: 8
                        Rectangle {
                            visible: serversView.selectedProto === "webdav"
                            width: 160; height: 34; radius: 8; color: Theme.fieldBg; border.width: 1; border.color: Theme.borderSubtle
                            TextInput {
                                id: userInput
                                anchors.fill: parent; anchors.margins: 8; color: Theme.ink1; font.pixelSize: 12; clip: true
                                Text { visible: userInput.text.length === 0; text: "用户名（可选）"; color: Theme.ink3; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                            }
                        }
                        Rectangle {
                            visible: serversView.selectedProto !== "http"
                            width: 240; height: 34; radius: 8; color: Theme.fieldBg; border.width: 1; border.color: Theme.borderSubtle
                            TextInput {
                                id: secretInput
                                anchors.fill: parent; anchors.margins: 8; color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 12; clip: true
                                echoMode: TextInput.Password
                                Text {
                                    visible: secretInput.text.length === 0
                                    text: serversView.selectedProto === "webdav" ? "密码（可选）" : "API Key / Access Token"
                                    color: Theme.ink3; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter
                                }
                            }
                        }
                        IconButton {
                            iconName: "plus"; label: "保存并测试"; compact: true; accentFilled: true
                            onClicked: {
                                if (urlInput.text.trim().length > 0) {
                                    hub.addRemoteSource(nameInput.text, serversView.selectedProto, urlInput.text, userInput.text, secretInput.text)
                                    nameInput.text = ""; urlInput.text = ""; userInput.text = ""; secretInput.text = ""
                                }
                            }
                        }
                        IconButton {
                            visible: serversView.selectedProto === "http"
                            iconName: "play"; label: "立即播放直链"; compact: true
                            onClicked: if (urlInput.text.trim().length > 0) serversView.playMedia(urlInput.text.trim(), 0, false, nameInput.text.trim())
                        }
                    }
                }
            }

            // Section 2: Saved Servers (with real Test / Browse / Delete buttons!)
            Rectangle {
                width: parent.width; height: srcListCol.implicitHeight + 32; radius: Theme.radiusCard
                color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle

                Column {
                    id: srcListCol
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                    anchors.margins: 16; spacing: 10

                    Text { text: "已保存的远程源 (" + hub.sources.length + ")"; color: Theme.ink1; font.pixelSize: 15; font.weight: Font.DemiBold }
                    Text { visible: hub.sources.length === 0; text: "暂无已保存源。SMB/NFS 共享可先通过系统挂载或 OpenList WebDAV 接入。"; color: Theme.ink3; font.pixelSize: 12 }

                    Repeater {
                        model: hub.sources
                        Rectangle {
                            required property var modelData
                            width: parent.width; height: 54; radius: 10
                            color: Theme.bgSunken; border.width: 1; border.color: Theme.borderSubtle

                            Row {
                                anchors.left: parent.left; anchors.leftMargin: 12; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                                Rectangle {
                                    width: 8; height: 8; radius: 4; anchors.verticalCenter: parent.verticalCenter
                                    color: modelData.online ? Theme.badgeOk : Theme.badgeWarn
                                }
                                Rectangle {
                                    height: 22; width: 66; radius: 5; color: Theme.accentSoft; anchors.verticalCenter: parent.verticalCenter
                                    Text { anchors.centerIn: parent; text: modelData.protocol.toUpperCase(); color: Theme.accent; font.family: Theme.fontMono; font.pixelSize: 10; font.weight: Font.Bold }
                                }
                                Column {
                                    anchors.verticalCenter: parent.verticalCenter
                                    Text { text: modelData.name; color: Theme.ink1; font.pixelSize: 13; font.weight: Font.Medium }
                                    Text {
                                        text: modelData.lastError && modelData.lastError.length > 0 ? ("⚠ " + modelData.lastError) : modelData.url
                                        color: modelData.lastError && modelData.lastError.length > 0 ? Theme.badgeWarn : Theme.ink3
                                        font.family: Theme.fontMono; font.pixelSize: 11; width: 320; elide: Text.ElideRight
                                    }
                                }
                            }

                            Row {
                                anchors.right: parent.right; anchors.rightMargin: 10; anchors.verticalCenter: parent.verticalCenter; spacing: 6
                                IconButton {
                                    iconName: "refresh"; label: "测速连通"; compact: true
                                    onClicked: hub.testRemoteSource(modelData.id)
                                }
                                IconButton {
                                    iconName: modelData.protocol === "http" ? "play" : "folder"
                                    label: modelData.protocol === "http" ? "播放" : "浏览目录"
                                    compact: true; accentFilled: true
                                    onClicked: {
                                        if (modelData.protocol === "http") serversView.playMedia(modelData.url, 0, false, modelData.name)
                                        else hub.browseRemoteSource(modelData.id, "")
                                    }
                                }
                                IconButton {
                                    iconName: "trash"; compact: true; tooltip: "删除源"
                                    onClicked: serversView.confirmDeleteSource(modelData.id, modelData.name)
                                }
                            }
                        }
                    }
                }
            }

            // Section 2.5: Live Remote VFS Directory Browser (WebDAV / OpenList / Jellyfin / Emby)
            Rectangle {
                visible: hub.remoteBrowseSourceId > 0
                width: parent.width; height: remCol.implicitHeight + 32; radius: Theme.radiusCard
                color: Theme.bgRaised; border.width: 1; border.color: Theme.accent

                Column {
                    id: remCol
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                    anchors.margins: 16; spacing: 10

                    Item {
                        width: parent.width; height: 30
                        Row {
                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                            IconButton {
                                iconName: "back"; compact: true; tooltip: "返回远程根目录"
                                onClicked: hub.browseRemoteSource(hub.remoteBrowseSourceId, "")
                            }
                            Text {
                                text: "远程目录 · " + hub.remoteBrowseTitle + (hub.remoteBrowseSubpath ? (" / " + hub.remoteBrowseSubpath) : "")
                                color: Theme.ink1; font.pixelSize: 13; font.weight: Font.DemiBold; anchors.verticalCenter: parent.verticalCenter
                            }
                        }
                        IconButton { anchors.right: parent.right; iconName: "close"; compact: true; onClicked: hub.closeRemoteBrowser() }
                    }

                    Text { visible: hub.remoteBrowseError.length > 0; text: "错误：" + hub.remoteBrowseError; color: Theme.badgeWarn; font.pixelSize: 12; wrapMode: Text.Wrap; width: parent.width }

                    Repeater {
                        model: hub.remoteBrowseEntries
                        Rectangle {
                            required property var modelData
                            width: parent.width; height: 36; radius: 8
                            color: rEntMa.containsMouse ? Theme.bgControl : "transparent"
                            Row {
                                anchors.left: parent.left; anchors.leftMargin: 10; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                                VectorIcon { name: modelData.isDir ? "folder" : "play"; size: 14; color: modelData.isDir ? Theme.accent : Theme.ink2; anchors.verticalCenter: parent.verticalCenter }
                                Text { text: modelData.name; color: Theme.ink1; font.pixelSize: 13; width: remCol.width - 130; elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter }
                            }
                            Text { visible: !modelData.isDir && modelData.sizeBytes > 0; anchors.right: parent.right; anchors.rightMargin: 10; anchors.verticalCenter: parent.verticalCenter; text: Theme.formatBytes(modelData.sizeBytes); color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11 }
                            MouseArea {
                                id: rEntMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    if (modelData.isDir) hub.browseRemoteSource(hub.remoteBrowseSourceId, modelData.path)
                                    else if (modelData.playUrl) serversView.playMedia(modelData.playUrl, 0, false, modelData.name)
                                }
                            }
                        }
                    }
                }
            }

            // Section 3: Local Directory Browser
            Rectangle {
                width: parent.width; height: brCol.implicitHeight + 32; radius: Theme.radiusCard
                color: Theme.bgRaised; border.width: 1; border.color: Theme.borderSubtle

                Column {
                    id: brCol
                    anchors.left: parent.left; anchors.right: parent.right; anchors.top: parent.top
                    anchors.margins: 16; spacing: 10

                    Item {
                        width: parent.width; height: 32
                        Row {
                            anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter; spacing: 8
                            IconButton {
                                iconName: "back"; compact: true; tooltip: "上级目录"
                                onClicked: if (hub.browseParent.length > 0) hub.browseFolder(hub.browseParent)
                            }
                            Text { text: "本地文件浏览器 · " + hub.browsePath; color: Theme.ink1; font.family: Theme.fontMono; font.pixelSize: 12; anchors.verticalCenter: parent.verticalCenter }
                        }
                        IconButton {
                            anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter
                            iconName: "plus"; label: "收藏并扫描当前目录"; compact: true; accentFilled: true
                            onClicked: hub.addFolderBookmark("", hub.browsePath)
                        }
                    }

                    Repeater {
                        model: hub.browseEntries
                        Rectangle {
                            required property var modelData
                            width: parent.width; height: 38; radius: 8
                            color: entMa.containsMouse ? Theme.bgControl : "transparent"
                            Row {
                                anchors.left: parent.left; anchors.leftMargin: 10; anchors.verticalCenter: parent.verticalCenter; spacing: 10
                                VectorIcon { name: modelData.isDir ? "folder" : "play"; size: 14; color: modelData.isDir ? Theme.accent : Theme.ink2; anchors.verticalCenter: parent.verticalCenter }
                                Text { text: modelData.name; color: Theme.ink1; font.pixelSize: 13; width: brCol.width - 140; elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter }
                            }
                            Text { visible: !modelData.isDir; anchors.right: parent.right; anchors.rightMargin: 12; anchors.verticalCenter: parent.verticalCenter; text: Theme.formatBytes(modelData.sizeBytes); color: Theme.ink3; font.family: Theme.fontMono; font.pixelSize: 11 }
                            MouseArea {
                                id: entMa
                                anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor
                                onClicked: {
                                    if (modelData.isDir) hub.browseFolder(modelData.path)
                                    else serversView.playMedia(modelData.path, 0, false, modelData.name)
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
