#include "ipc/HubClient.hpp"

#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QMetaObject>
#include <QPointer>
#include <QStandardPaths>
#include <QThreadPool>

namespace luma {

HubClient::HubClient(QObject *parent) : QObject(parent) {
    QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (runtimeDir.isEmpty()) {
        runtimeDir = QDir::tempPath();
    }
    m_socketPath = runtimeDir + QStringLiteral("/lumacinema-hub.sock");

    m_defaultVideosDir = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    if (m_defaultVideosDir.isEmpty() || !QDir(m_defaultVideosDir).exists()) {
        m_defaultVideosDir = QDir::homePath();
    }
    m_browsePath = m_defaultVideosDir;
}

HubClient::~HubClient() = default;

void HubClient::setConnectedState(bool connected) {
    if (m_connected == connected) {
        return;
    }
    m_connected = connected;
    if (!m_connected) {
        m_statusMessage = QStringLiteral("独立模式（luma-hub 未连接）");
        emit statusChanged();
    }
    emit connectionChanged();
}

void HubClient::callRpcAsync(const QString &method, const QVariantMap &params, int timeoutMs, Callback cb) {
    const QString sockPath = m_socketPath;
    const int reqId = m_nextId.fetch_add(1);
    QPointer<HubClient> self(this);

    QThreadPool::globalInstance()->start([self, sockPath, reqId, method, params, timeoutMs, cb = std::move(cb)]() {
        bool ok = false;
        bool connected = false;
        QVariantMap result;

        QLocalSocket sock;
        sock.connectToServer(sockPath);
        if (sock.waitForConnected(250)) {
            connected = true;
            QJsonObject req;
            req[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
            req[QStringLiteral("id")] = reqId;
            req[QStringLiteral("method")] = method;
            req[QStringLiteral("params")] = QJsonObject::fromVariantMap(params);

            QByteArray payload = QJsonDocument(req).toJson(QJsonDocument::Compact);
            payload.append('\n');
            sock.write(payload);
            sock.flush();

            QByteArray respData;
            int remaining = timeoutMs;
            while (!respData.endsWith('\n') && remaining > 0) {
                const int step = std::min(remaining, 1000);
                if (!sock.waitForReadyRead(step)) {
                    break;
                }
                respData.append(sock.readAll());
                remaining -= step;
            }

            const int nl = respData.indexOf('\n');
            if (nl > 0) {
                respData.truncate(nl);
            }

            QJsonParseError err{};
            QJsonDocument doc = QJsonDocument::fromJson(respData, &err);
            if (err.error == QJsonParseError::NoError && doc.isObject()) {
                const QJsonObject obj = doc.object();
                if (!obj.contains(QStringLiteral("error"))) {
                    ok = true;
                    result = obj.value(QStringLiteral("result")).toObject().toVariantMap();
                }
            }
            sock.disconnectFromServer();
        }

        if (!self) {
            return;
        }
        QMetaObject::invokeMethod(self, [self, connected, ok, result, cb = std::move(cb)]() {
            if (!self) {
                return;
            }
            self->setConnectedState(connected);
            if (cb) {
                cb(ok, result);
            }
        }, Qt::QueuedConnection);
    });
}

void HubClient::ping() {
    callRpcAsync(QStringLiteral("hub.ping"), {}, 3000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_statusMessage = QStringLiteral("luma-hub %1 · %2 部影片")
                                  .arg(res.value(QStringLiteral("version")).toString(),
                                       QString::number(res.value(QStringLiteral("itemCount")).toInt()));
            emit statusChanged();
            refreshAll();
        }
    });
}

void HubClient::refreshAll() {
    refreshSettings();
    refreshCurrentLibrary();
    refreshHistory();
    refreshFavorites();
    refreshFolders();
    refreshTickets();
    refreshSources();
    refreshIptv(m_lastIptvGroup, m_lastIptvQuery);
    browseFolder(m_browsePath);
}

void HubClient::refreshLibrary(const QString &query, const QString &filter, const QString &folder) {
    m_lastLibQuery = query.trimmed();
    m_lastLibFilter = filter.trimmed().isEmpty() ? QStringLiteral("all") : filter.trimmed();
    m_lastLibFolder = folder.trimmed();
    refreshCurrentLibrary();
}

void HubClient::refreshCurrentLibrary() {
    QVariantMap params;
    if (!m_lastLibQuery.isEmpty()) params[QStringLiteral("query")] = m_lastLibQuery;
    if (!m_lastLibFilter.isEmpty()) params[QStringLiteral("filter")] = m_lastLibFilter;
    if (!m_lastLibFolder.isEmpty()) params[QStringLiteral("folder")] = m_lastLibFolder;
    callRpcAsync(QStringLiteral("library.list"), params, 5000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_libraryItems = res.value(QStringLiteral("items")).toList();
            emit libraryChanged();
        }
    });
}

void HubClient::deleteMediaItem(const QString &path) {
    if (path.isEmpty()) return;
    callRpcAsync(QStringLiteral("library.delete"), {{QStringLiteral("path"), path}}, 4000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            refreshCurrentLibrary();
            refreshHistory();
            refreshFavorites();
            refreshFolders();
        }
    });
}

void HubClient::scanFolder(const QString &folderPath) {
    if (folderPath.trimmed().isEmpty()) {
        return;
    }
    m_scanning = true;
    emit scanningChanged();

    // Generous 120s timeout on background thread so large NAS/local folders never timeout or freeze UI!
    callRpcAsync(QStringLiteral("library.scan"), {{QStringLiteral("path"), folderPath.trimmed()}}, 120000,
                 [this](bool ok, const QVariantMap &res) {
                     m_scanning = false;
                     emit scanningChanged();
                     if (ok) {
                         const int idx = res.value(QStringLiteral("indexed")).toInt();
                         const int pruned = res.value(QStringLiteral("pruned")).toInt();
                         m_statusMessage = pruned > 0
                                               ? QStringLiteral("已扫描 %1 个文件，清理 %2 条失效记录").arg(idx).arg(pruned)
                                               : QStringLiteral("已扫描入库 %1 个媒体文件").arg(idx);
                         emit statusChanged();
                         emit toastMessage(m_statusMessage, false);
                         refreshCurrentLibrary();
                         refreshFolders();
                     } else {
                         emit toastMessage(QStringLiteral("扫描失败：请检查 luma-hub 连接与目录权限"), true);
                     }
                 });
}

void HubClient::browseFolder(const QString &folderPath) {
    const QString target = folderPath.trimmed().isEmpty() ? m_defaultVideosDir : folderPath.trimmed();
    callRpcAsync(QStringLiteral("fs.browse"), {{QStringLiteral("path"), target}}, 5000,
                 [this](bool ok, const QVariantMap &res) {
                     if (ok) {
                         m_browsePath = res.value(QStringLiteral("path")).toString();
                         m_browseParent = res.value(QStringLiteral("parent")).toString();
                         m_browseEntries = res.value(QStringLiteral("entries")).toList();
                         emit browseChanged();
                     }
                 });
}

void HubClient::addFolderBookmark(const QString &name, const QString &path) {
    if (path.trimmed().isEmpty()) return;
    const QString trimmed = path.trimmed();
    callRpcAsync(QStringLiteral("folders.add"), {{QStringLiteral("name"), name}, {QStringLiteral("path"), trimmed}}, 4000,
                 [this, trimmed](bool ok, const QVariantMap &) {
                     if (ok) {
                         scanFolder(trimmed);
                         refreshFolders();
                     }
                 });
}

void HubClient::removeFolderBookmark(const QString &path, bool deleteItems) {
    callRpcAsync(QStringLiteral("folders.remove"),
                 {{QStringLiteral("path"), path}, {QStringLiteral("deleteItems"), deleteItems}}, 6000,
                 [this, path](bool ok, const QVariantMap &) {
                     if (ok) {
                         if (m_lastLibFolder == path) {
                             m_lastLibFolder.clear();
                         }
                         refreshFolders();
                         refreshCurrentLibrary();
                         refreshHistory();
                         refreshFavorites();
                     }
                 });
}

void HubClient::refreshFolders() {
    callRpcAsync(QStringLiteral("folders.list"), {}, 4000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_folderBookmarks = res.value(QStringLiteral("folders")).toList();
            emit foldersChanged();
        }
    });
}

void HubClient::saveProgress(const QString &path, const QString &title, double position, double duration) {
    if (path.isEmpty() || duration <= 1.0) return;
    QVariantMap params;
    params[QStringLiteral("path")] = path;
    params[QStringLiteral("title")] = title;
    params[QStringLiteral("position")] = position;
    params[QStringLiteral("duration")] = duration;
    // Completely async; refreshes history & preserves active library filter without resetting user search!
    callRpcAsync(QStringLiteral("history.save"), params, 3000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            refreshHistory();
            refreshCurrentLibrary();
        }
    });
}

void HubClient::refreshHistory() {
    callRpcAsync(QStringLiteral("history.list"), {}, 4000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_historyItems = res.value(QStringLiteral("items")).toList();
            emit historyChanged();
        }
    });
}

void HubClient::removeHistory(const QString &path) {
    callRpcAsync(QStringLiteral("history.remove"), {{QStringLiteral("path"), path}}, 4000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            refreshHistory();
            refreshCurrentLibrary();
        }
    });
}

void HubClient::clearHistory() {
    callRpcAsync(QStringLiteral("history.clear"), {}, 4000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            refreshHistory();
            refreshCurrentLibrary();
            emit toastMessage(QStringLiteral("播放记录已清空"), false);
        }
    });
}

void HubClient::toggleFavorite(const QString &path) {
    if (path.isEmpty()) return;
    callRpcAsync(QStringLiteral("favorites.toggle"), {{QStringLiteral("path"), path}}, 4000,
                 [this](bool ok, const QVariantMap &res) {
                     if (ok) {
                         const bool fav = res.value(QStringLiteral("isFavorite")).toBool();
                         emit toastMessage(fav ? QStringLiteral("已加入收藏") : QStringLiteral("已取消收藏"), false);
                         refreshFavorites();
                         refreshCurrentLibrary();
                         refreshHistory();
                     } else {
                         emit toastMessage(QStringLiteral("收藏操作失败：luma-hub 未连接"), true);
                     }
                 });
}

void HubClient::refreshFavorites() {
    callRpcAsync(QStringLiteral("favorites.list"), {}, 4000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_favoriteItems = res.value(QStringLiteral("items")).toList();
            emit favoritesChanged();
        }
    });
}

void HubClient::generateTicket(const QString &path, const QString &title, int rating, const QString &note, const QString &specs) {
    QVariantMap params;
    params[QStringLiteral("path")] = path;
    params[QStringLiteral("title")] = title;
    params[QStringLiteral("rating")] = rating;
    params[QStringLiteral("note")] = note;
    params[QStringLiteral("specs")] = specs;
    // Allow up to 15s for real ffmpeg 12-frame Movie Barcode extraction on background thread
    callRpcAsync(QStringLiteral("tickets.create"), params, 15000, [this](bool ok, const QVariantMap &res) {
        if (ok && res.value(QStringLiteral("ok")).toBool()) {
            refreshTickets();
            emit toastMessage(QStringLiteral("已生成纪念票根并提取影片色彩条形码"), false);
        } else {
            emit toastMessage(QStringLiteral("生成票根失败：luma-hub 未连接"), true);
        }
    });
}

void HubClient::deleteTicket(int id) {
    callRpcAsync(QStringLiteral("tickets.delete"), {{QStringLiteral("id"), id}}, 4000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            refreshTickets();
        }
    });
}

void HubClient::refreshTickets() {
    callRpcAsync(QStringLiteral("tickets.list"), {}, 4000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_tickets = res.value(QStringLiteral("tickets")).toList();
            emit ticketsChanged();
        }
    });
}

void HubClient::addRemoteSource(const QString &name, const QString &protocol, const QString &url, const QString &username, const QString &secret) {
    if (url.trimmed().isEmpty()) return;
    QVariantMap params;
    params[QStringLiteral("name")] = name.trimmed().isEmpty() ? protocol.toUpper() : name.trimmed();
    params[QStringLiteral("protocol")] = protocol;
    params[QStringLiteral("url")] = url.trimmed();
    params[QStringLiteral("username")] = username.trimmed();
    params[QStringLiteral("secret")] = secret;
    callRpcAsync(QStringLiteral("sources.add"), params, 12000, [this](bool ok, const QVariantMap &res) {
        if (ok && res.value(QStringLiteral("ok")).toBool()) {
            refreshSources();
            const bool online = res.value(QStringLiteral("online")).toBool();
            const QString msg = res.value(QStringLiteral("message")).toString();
            emit toastMessage(online ? (QStringLiteral("已保存并连通：") + msg) : (QStringLiteral("已保存（连接待检查）：") + msg), !online);
        } else {
            emit toastMessage(QStringLiteral("保存远程源失败"), true);
        }
    });
}

void HubClient::testRemoteSource(int id) {
    callRpcAsync(QStringLiteral("sources.test"), {{QStringLiteral("id"), id}}, 12000, [this](bool ok, const QVariantMap &res) {
        refreshSources();
        if (ok && res.value(QStringLiteral("online")).toBool()) {
            emit toastMessage(res.value(QStringLiteral("message")).toString(), false);
        } else {
            emit toastMessage(QStringLiteral("连接失败：") + res.value(QStringLiteral("error")).toString(), true);
        }
    });
}

void HubClient::browseRemoteSource(int id, const QString &subpath) {
    m_remoteBrowseSourceId = id;
    m_remoteBrowseSubpath = subpath;
    m_remoteBrowseError.clear();
    emit remoteBrowseChanged();

    callRpcAsync(QStringLiteral("sources.browse"), {{QStringLiteral("id"), id}, {QStringLiteral("subpath"), subpath}}, 15000,
                 [this](bool ok, const QVariantMap &res) {
                     refreshSources();
                     if (ok && res.value(QStringLiteral("ok")).toBool()) {
                         m_remoteBrowseTitle = res.value(QStringLiteral("sourceName")).toString();
                         m_remoteBrowseEntries = res.value(QStringLiteral("entries")).toList();
                         m_remoteBrowseError.clear();
                     } else {
                         m_remoteBrowseEntries.clear();
                         m_remoteBrowseError = res.value(QStringLiteral("error")).toString();
                         if (m_remoteBrowseError.isEmpty()) m_remoteBrowseError = QStringLiteral("远程目录读取失败");
                     }
                     emit remoteBrowseChanged();
                 });
}

void HubClient::closeRemoteBrowser() {
    m_remoteBrowseSourceId = 0;
    m_remoteBrowseTitle.clear();
    m_remoteBrowseSubpath.clear();
    m_remoteBrowseEntries.clear();
    m_remoteBrowseError.clear();
    emit remoteBrowseChanged();
}

void HubClient::deleteRemoteSource(int id) {
    callRpcAsync(QStringLiteral("sources.delete"), {{QStringLiteral("id"), id}}, 4000, [this, id](bool ok, const QVariantMap &) {
        if (ok) {
            if (m_remoteBrowseSourceId == id) closeRemoteBrowser();
            refreshSources();
        }
    });
}

void HubClient::refreshSources() {
    callRpcAsync(QStringLiteral("sources.list"), {}, 4000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_sources = res.value(QStringLiteral("sources")).toList();
            emit sourcesChanged();
        }
    });
}

void HubClient::importIptv(const QString &sourceOrContent) {
    if (sourceOrContent.trimmed().isEmpty()) return;
    callRpcAsync(QStringLiteral("iptv.import"), {{QStringLiteral("source"), sourceOrContent.trimmed()}}, 15000,
                 [this](bool ok, const QVariantMap &res) {
                     if (ok && res.value(QStringLiteral("ok")).toBool()) {
                         const int n = res.value(QStringLiteral("imported")).toInt();
                         emit toastMessage(QStringLiteral("已导入 %1 个直播频道").arg(n), false);
                         refreshIptv(m_lastIptvGroup, m_lastIptvQuery);
                     } else {
                         const QString err = res.value(QStringLiteral("error")).toString();
                         emit toastMessage(QStringLiteral("导入失败：") + (err.isEmpty() ? QStringLiteral("请检查链接或 M3U 格式") : err), true);
                     }
                 });
}

void HubClient::refreshIptv(const QString &group, const QString &query) {
    m_lastIptvGroup = group.trimmed();
    m_lastIptvQuery = query.trimmed();
    QVariantMap params;
    if (!m_lastIptvGroup.isEmpty()) params[QStringLiteral("group")] = m_lastIptvGroup;
    if (!m_lastIptvQuery.isEmpty()) params[QStringLiteral("query")] = m_lastIptvQuery;
    params[QStringLiteral("limit")] = 500;
    callRpcAsync(QStringLiteral("iptv.list"), params, 5000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_iptvChannels = res.value(QStringLiteral("channels")).toList();
            m_iptvGroups.clear();
            for (const QVariant &v : res.value(QStringLiteral("groups")).toList()) {
                m_iptvGroups.append(v.toString());
            }
            if (m_iptvGroups.isEmpty()) m_iptvGroups.append(QStringLiteral("全部"));
            m_iptvTotal = res.value(QStringLiteral("total")).toInt();
            emit iptvChanged();
        }
    });
}

void HubClient::toggleIptvFavorite(int id) {
    callRpcAsync(QStringLiteral("iptv.toggle_fav"), {{QStringLiteral("id"), id}}, 4000, [this](bool ok, const QVariantMap &) {
        if (ok) refreshIptv(m_lastIptvGroup, m_lastIptvQuery);
    });
}

void HubClient::clearIptv() {
    callRpcAsync(QStringLiteral("iptv.clear"), {}, 4000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            m_lastIptvGroup.clear();
            refreshIptv();
            emit toastMessage(QStringLiteral("直播频道已清空"), false);
        }
    });
}

void HubClient::refreshSettings() {
    callRpcAsync(QStringLiteral("settings.get"), {}, 4000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_settings = res.value(QStringLiteral("settings")).toMap();
            emit settingsChanged();
        }
    });
}

void HubClient::setSetting(const QString &key, const QString &value) {
    if (key.isEmpty()) return;
    m_settings[key] = value;
    emit settingsChanged();
    callRpcAsync(QStringLiteral("settings.set"), {{QStringLiteral("key"), key}, {QStringLiteral("value"), value}}, 3000, nullptr);
}

QString HubClient::getSetting(const QString &key, const QString &fallback) const {
    return m_settings.contains(key) ? m_settings.value(key).toString() : fallback;
}

} // namespace luma
