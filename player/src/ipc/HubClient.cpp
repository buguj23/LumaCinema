#include "ipc/HubClient.hpp"
#include "core/UrlSanitizer.hpp"

#include <QDir>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QStandardPaths>
#include <QThreadPool>
#include <QTimer>
#include <algorithm>

namespace luma {

HubClient::HubClient(QObject *parent)
    : QObject(parent), m_emitter(std::make_shared<SafeEmitter<HubClient>>(this)) {
    m_socketPath = UrlSanitizer::privateRuntimeDir() + QStringLiteral("/lumacinema-hub.sock");

    m_defaultVideosDir = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    if (m_defaultVideosDir.isEmpty() || !QDir(m_defaultVideosDir).exists()) {
        m_defaultVideosDir = QDir::homePath();
    }
    m_browsePath = m_defaultVideosDir;
}

HubClient::~HubClient() {
    m_emitter->invalidate();
}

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

void HubClient::callRpcRawForTest(const QString &method, const QVariantMap &params, int timeoutMs, Callback cb) {
    callRpcAsync(method, params, timeoutMs, std::move(cb));
}

void HubClient::callRpcAsync(const QString &method, const QVariantMap &params, int timeoutMs, Callback cb) {
    const QString sockPath = m_socketPath;
    const int reqId = m_nextId.fetch_add(1);
    auto emitter = m_emitter;

    QThreadPool::globalInstance()->start([emitter, sockPath, reqId, method, params, timeoutMs, cb = std::move(cb)]() mutable {
        bool ok = false;
        bool connected = false;
        QVariantMap result;

        QLocalSocket sock;
        sock.connectToServer(sockPath);
        if (sock.waitForConnected(400)) {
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

            // Wall-clock elapsed timeout loop (FIXES P0 #1: NEVER aborts early at 1.0s on SocketTimeoutError!)
            QElapsedTimer timer;
            timer.start();
            QByteArray respData;
            while (!respData.contains('\n')) {
                const qint64 elapsed = timer.elapsed();
                if (elapsed >= timeoutMs) {
                    break;
                }
                const int step = static_cast<int>(std::min<qint64>(timeoutMs - elapsed, 500));
                if (sock.bytesAvailable() > 0) {
                    respData.append(sock.readAll());
                    continue;
                }
                if (!sock.waitForReadyRead(step)) {
                    if (sock.error() == QLocalSocket::SocketTimeoutError &&
                        sock.state() == QLocalSocket::ConnectedState) {
                        // Normal idle wait while hub is still processing (e.g. scan / barcode / WebDAV)
                        continue;
                    }
                    // Peer disconnected or real I/O error
                    respData.append(sock.readAll());
                    break;
                }
                respData.append(sock.readAll());
            }

            const int nl = respData.indexOf('\n');
            if (nl > 0) {
                respData.truncate(nl);
            }

            QJsonParseError err{};
            const QJsonDocument doc = QJsonDocument::fromJson(respData, &err);
            if (err.error == QJsonParseError::NoError && doc.isObject()) {
                const QJsonObject obj = doc.object();
                if (!obj.contains(QStringLiteral("error"))) {
                    ok = true;
                    result = obj.value(QStringLiteral("result")).toObject().toVariantMap();
                }
            }
            sock.disconnectFromServer();
        }

        emitter->post([connected, ok, result = std::move(result), cb = std::move(cb)](HubClient *self) {
            self->setConnectedState(connected);
            if (cb) {
                cb(ok, result);
            }
        });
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
    const uint64_t seq = ++m_libSeq;
    QVariantMap params;
    if (!m_lastLibQuery.isEmpty()) params[QStringLiteral("query")] = m_lastLibQuery;
    if (!m_lastLibFilter.isEmpty()) params[QStringLiteral("filter")] = m_lastLibFilter;
    if (!m_lastLibFolder.isEmpty()) params[QStringLiteral("folder")] = m_lastLibFolder;
    callRpcAsync(QStringLiteral("library.list"), params, 8000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && seq == m_libSeq) {
            m_libraryItems = res.value(QStringLiteral("items")).toList();
            emit libraryChanged();
        }
    });
}

void HubClient::deleteMediaItem(const QString &path) {
    if (path.isEmpty()) return;
    callRpcAsync(QStringLiteral("library.delete"), {{QStringLiteral("path"), path}}, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            refreshCurrentLibrary();
            refreshHistory();
            refreshFavorites();
            refreshFolders();
            emit toastMessage(QStringLiteral("已从片库移除"), false);
        }
    });
}

void HubClient::scanFolder(const QString &folderPath) {
    if (folderPath.trimmed().isEmpty()) {
        return;
    }
    m_scanning = true;
    emit scanningChanged();

    callRpcAsync(QStringLiteral("library.scan"), {{QStringLiteral("path"), folderPath.trimmed()}}, 120000,
                 [this](bool ok, const QVariantMap &res) {
                     m_scanning = false;
                     emit scanningChanged();
                     if (ok) {
                         const int idx = res.value(QStringLiteral("indexed")).toInt();
                         const int pruned = res.value(QStringLiteral("pruned")).toInt();
                         const int pendingThumbs = res.value(QStringLiteral("pendingThumbs")).toInt();
                         m_statusMessage = pruned > 0
                                               ? QStringLiteral("已扫描 %1 个文件，清理 %2 条失效记录").arg(idx).arg(pruned)
                                               : QStringLiteral("已扫描入库 %1 个媒体文件").arg(idx);
                         emit statusChanged();
                         emit toastMessage(m_statusMessage, false);
                         refreshCurrentLibrary();
                         refreshFolders();
                         // If thumbnails are generating in background, refresh posters gently when ready
                         if (pendingThumbs > 0) {
                             QTimer::singleShot(1200, this, &HubClient::refreshCurrentLibrary);
                             QTimer::singleShot(3500, this, &HubClient::refreshCurrentLibrary);
                         }
                     } else {
                         emit toastMessage(QStringLiteral("扫描失败：请检查 luma-hub 连接与目录权限"), true);
                     }
                 });
}

void HubClient::browseFolder(const QString &folderPath) {
    const uint64_t seq = ++m_localBrowseSeq;
    const QString target = folderPath.trimmed().isEmpty() ? m_defaultVideosDir : folderPath.trimmed();
    callRpcAsync(QStringLiteral("fs.browse"), {{QStringLiteral("path"), target}}, 8000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (ok && seq == m_localBrowseSeq) {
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
    callRpcAsync(QStringLiteral("folders.add"), {{QStringLiteral("name"), name}, {QStringLiteral("path"), trimmed}}, 5000,
                 [this, trimmed](bool ok, const QVariantMap &) {
                     if (ok) {
                         scanFolder(trimmed);
                         refreshFolders();
                     }
                 });
}

void HubClient::removeFolderBookmark(const QString &path, bool deleteItems) {
    callRpcAsync(QStringLiteral("folders.remove"),
                 {{QStringLiteral("path"), path}, {QStringLiteral("deleteItems"), deleteItems}}, 8000,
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
    callRpcAsync(QStringLiteral("folders.list"), {}, 5000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_folderBookmarks = res.value(QStringLiteral("folders")).toList();
            emit foldersChanged();
        }
    });
}

void HubClient::saveProgress(const QString &path, const QString &title, double position, double duration) {
    const QString cleanPath = UrlSanitizer::redact(path);
    if (cleanPath.isEmpty() || duration <= 1.0) return;
    QVariantMap params;
    params[QStringLiteral("path")] = cleanPath;
    params[QStringLiteral("title")] = title;
    params[QStringLiteral("position")] = position;
    params[QStringLiteral("duration")] = duration;
    // Refreshes history ONLY — NEVER replaces m_libraryItems (prevents GridView scroll jump every 5s!)
    callRpcAsync(QStringLiteral("history.save"), params, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            refreshHistory();
        }
    });
}

void HubClient::refreshHistory() {
    callRpcAsync(QStringLiteral("history.list"), {}, 5000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_historyItems = res.value(QStringLiteral("items")).toList();
            emit historyChanged();
        }
    });
}

void HubClient::removeHistory(const QString &path) {
    callRpcAsync(QStringLiteral("history.remove"), {{QStringLiteral("path"), path}}, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            refreshHistory();
        }
    });
}

void HubClient::clearHistory() {
    callRpcAsync(QStringLiteral("history.clear"), {}, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            refreshHistory();
            emit toastMessage(QStringLiteral("播放记录已清空"), false);
        }
    });
}

void HubClient::toggleFavorite(const QString &path) {
    if (path.isEmpty()) return;
    callRpcAsync(QStringLiteral("favorites.toggle"), {{QStringLiteral("path"), path}}, 5000,
                 [this, path](bool ok, const QVariantMap &res) {
                     if (ok) {
                         const bool fav = res.value(QStringLiteral("isFavorite")).toBool();
                         emit toastMessage(fav ? QStringLiteral("已加入收藏") : QStringLiteral("已取消收藏"), false);
                         // Update matching item in m_libraryItems in-place so posters reflect heart state without refetching
                         bool mutated = false;
                         for (int i = 0; i < m_libraryItems.size(); ++i) {
                             QVariantMap item = m_libraryItems[i].toMap();
                             if (item.value(QStringLiteral("path")).toString() == path) {
                                 item[QStringLiteral("isFavorite")] = fav;
                                 m_libraryItems[i] = item;
                                 mutated = true;
                                 break;
                             }
                         }
                         if (mutated) emit libraryChanged();
                         refreshFavorites();
                     } else {
                         emit toastMessage(QStringLiteral("收藏操作失败：luma-hub 未连接"), true);
                     }
                 });
}

void HubClient::refreshFavorites() {
    callRpcAsync(QStringLiteral("favorites.list"), {}, 5000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_favoriteItems = res.value(QStringLiteral("items")).toList();
            emit favoritesChanged();
        }
    });
}

void HubClient::generateTicket(const QString &path, const QString &title, int rating, const QString &note, const QString &specs) {
    QVariantMap params;
    params[QStringLiteral("path")] = UrlSanitizer::redact(path);
    params[QStringLiteral("title")] = title;
    params[QStringLiteral("rating")] = rating;
    params[QStringLiteral("note")] = note;
    params[QStringLiteral("specs")] = specs;
    // True 25s wall-clock timeout for full-duration 12-point Movie Barcode extraction!
    callRpcAsync(QStringLiteral("tickets.create"), params, 25000, [this](bool ok, const QVariantMap &res) {
        if (ok && res.value(QStringLiteral("ok")).toBool()) {
            refreshTickets();
            emit toastMessage(QStringLiteral("已生成纪念票根并提取全片色彩条形码"), false);
        } else {
            emit toastMessage(QStringLiteral("生成票根失败：luma-hub 未连接或抽帧超时"), true);
        }
    });
}

void HubClient::deleteTicket(int id) {
    callRpcAsync(QStringLiteral("tickets.delete"), {{QStringLiteral("id"), id}}, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            refreshTickets();
        }
    });
}

void HubClient::refreshTickets() {
    callRpcAsync(QStringLiteral("tickets.list"), {}, 5000, [this](bool ok, const QVariantMap &res) {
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
    callRpcAsync(QStringLiteral("sources.add"), params, 15000, [this](bool ok, const QVariantMap &res) {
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
    callRpcAsync(QStringLiteral("sources.test"), {{QStringLiteral("id"), id}}, 15000, [this](bool ok, const QVariantMap &res) {
        refreshSources();
        if (ok && res.value(QStringLiteral("online")).toBool()) {
            emit toastMessage(res.value(QStringLiteral("message")).toString(), false);
        } else {
            emit toastMessage(QStringLiteral("连接失败：") + res.value(QStringLiteral("error")).toString(), true);
        }
    });
}

void HubClient::browseRemoteSource(int id, const QString &subpath) {
    const uint64_t seq = ++m_remoteBrowseSeq;
    if (id != m_remoteBrowseSourceId) {
        m_remoteBrowseStack.clear();
    } else if (!subpath.isEmpty() && subpath != m_remoteBrowseSubpath) {
        m_remoteBrowseStack.append(m_remoteBrowseSubpath);
    } else if (subpath.isEmpty()) {
        m_remoteBrowseStack.clear();
    }
    m_remoteBrowseSourceId = id;
    m_remoteBrowseSubpath = subpath;
    m_remoteBrowseError.clear();
    emit remoteBrowseChanged();

    callRpcAsync(QStringLiteral("sources.browse"), {{QStringLiteral("id"), id}, {QStringLiteral("subpath"), subpath}}, 20000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (seq != m_remoteBrowseSeq) return;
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

void HubClient::browseRemoteParent() {
    if (m_remoteBrowseSourceId <= 0) return;
    QString parentSub;
    if (!m_remoteBrowseStack.isEmpty()) {
        parentSub = m_remoteBrowseStack.takeLast();
    } else if (m_remoteBrowseSubpath.contains(QLatin1Char('/'))) {
        parentSub = m_remoteBrowseSubpath.section(QLatin1Char('/'), 0, -2);
    }
    const uint64_t seq = ++m_remoteBrowseSeq;
    m_remoteBrowseSubpath = parentSub;
    m_remoteBrowseError.clear();
    emit remoteBrowseChanged();

    callRpcAsync(QStringLiteral("sources.browse"),
                 {{QStringLiteral("id"), m_remoteBrowseSourceId}, {QStringLiteral("subpath"), parentSub}}, 20000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (seq != m_remoteBrowseSeq) return;
                     if (ok && res.value(QStringLiteral("ok")).toBool()) {
                         m_remoteBrowseTitle = res.value(QStringLiteral("sourceName")).toString();
                         m_remoteBrowseEntries = res.value(QStringLiteral("entries")).toList();
                         m_remoteBrowseError.clear();
                     } else {
                         m_remoteBrowseEntries.clear();
                         m_remoteBrowseError = res.value(QStringLiteral("error")).toString();
                     }
                     emit remoteBrowseChanged();
                 });
}

void HubClient::closeRemoteBrowser() {
    ++m_remoteBrowseSeq;
    m_remoteBrowseSourceId = 0;
    m_remoteBrowseTitle.clear();
    m_remoteBrowseSubpath.clear();
    m_remoteBrowseStack.clear();
    m_remoteBrowseEntries.clear();
    m_remoteBrowseError.clear();
    emit remoteBrowseChanged();
}

void HubClient::deleteRemoteSource(int id) {
    callRpcAsync(QStringLiteral("sources.delete"), {{QStringLiteral("id"), id}}, 5000, [this, id](bool ok, const QVariantMap &) {
        if (ok) {
            if (m_remoteBrowseSourceId == id) closeRemoteBrowser();
            refreshSources();
        }
    });
}

void HubClient::refreshSources() {
    callRpcAsync(QStringLiteral("sources.list"), {}, 5000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_sources = res.value(QStringLiteral("sources")).toList();
            emit sourcesChanged();
        }
    });
}

void HubClient::importIptv(const QString &sourceOrContent) {
    if (sourceOrContent.trimmed().isEmpty()) return;
    callRpcAsync(QStringLiteral("iptv.import"), {{QStringLiteral("source"), sourceOrContent.trimmed()}}, 20000,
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
    const uint64_t seq = ++m_iptvSeq;
    m_lastIptvGroup = group.trimmed();
    m_lastIptvQuery = query.trimmed();
    QVariantMap params;
    if (!m_lastIptvGroup.isEmpty()) params[QStringLiteral("group")] = m_lastIptvGroup;
    if (!m_lastIptvQuery.isEmpty()) params[QStringLiteral("query")] = m_lastIptvQuery;
    params[QStringLiteral("limit")] = 500;
    callRpcAsync(QStringLiteral("iptv.list"), params, 8000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && seq == m_iptvSeq) {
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
    callRpcAsync(QStringLiteral("iptv.toggle_fav"), {{QStringLiteral("id"), id}}, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) refreshIptv(m_lastIptvGroup, m_lastIptvQuery);
    });
}

void HubClient::clearIptv() {
    callRpcAsync(QStringLiteral("iptv.clear"), {}, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            m_lastIptvGroup.clear();
            refreshIptv();
            emit toastMessage(QStringLiteral("直播频道已清空"), false);
        }
    });
}

void HubClient::refreshSettings() {
    callRpcAsync(QStringLiteral("settings.get"), {}, 5000, [this](bool ok, const QVariantMap &res) {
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
    callRpcAsync(QStringLiteral("settings.set"), {{QStringLiteral("key"), key}, {QStringLiteral("value"), value}}, 5000, nullptr);
}

QString HubClient::getSetting(const QString &key, const QString &fallback) const {
    return m_settings.contains(key) ? m_settings.value(key).toString() : fallback;
}

} // namespace luma
