#include "ipc/HubClient.hpp"
#include "core/UrlSanitizer.hpp"

#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QSet>
#include <QStandardPaths>
#include <QTimer>
#include <algorithm>

namespace luma {

HubClient::HubClient(QObject *parent)
    : QObject(parent),
      m_libraryModel(new MediaLibraryModel(this)),
      m_emitter(std::make_shared<SafeEmitter<HubClient>>(this)) {
    m_socketPath = UrlSanitizer::privateRuntimeDir() + QStringLiteral("/lumacinema-hub.sock");

    m_defaultVideosDir = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    if (m_defaultVideosDir.isEmpty() || !QDir(m_defaultVideosDir).exists()) {
        m_defaultVideosDir = QDir::homePath();
    }
    m_browsePath = m_defaultVideosDir;

    m_thumbPollTimer = new QTimer(this);
    m_thumbPollTimer->setInterval(900);
    connect(m_thumbPollTimer, &QTimer::timeout, this, &HubClient::pollThumbStatus);

    m_reconnectTimer = new QTimer(this);
    m_reconnectTimer->setSingleShot(true);
    connect(m_reconnectTimer, &QTimer::timeout, this, [this]() {
        if (!m_connected) {
            ping();
        }
    });
}

HubClient::~HubClient() {
    m_emitter->invalidate();
    if (m_reconnectTimer) m_reconnectTimer->stop();
    if (m_thumbPollTimer) m_thumbPollTimer->stop();
    if (m_sock) {
        m_sock->disconnect(this);
        m_sock->abort();
    }
    for (auto it = m_pending.begin(); it != m_pending.end(); ++it) {
        if (it->timer) {
            it->timer->stop();
            it->timer->deleteLater();
        }
    }
    m_pending.clear();
    m_writeQueue.clear();
}

void HubClient::setSocketPath(const QString &path) {
    if (m_socketPath == path) return;
    m_socketPath = path;
    if (m_reconnectTimer) m_reconnectTimer->stop();
    m_reconnectBackoffMs = 1000;
    if (m_sock) {
        m_sock->disconnect(this);
        m_sock->abort();
        m_sock->deleteLater();
        m_sock = nullptr;
    }
    m_readBuf.clear();
    failAllPending();
    setConnectedState(false);
}

void HubClient::flushPending(int maxWaitMs) {
    if (!m_sock) return;
    flushPendingWrites();
    if (m_sock->state() == QLocalSocket::ConnectedState && m_sock->bytesToWrite() > 0) {
        m_sock->waitForBytesWritten(std::clamp(maxWaitMs, 50, 1500));
    }
}

void HubClient::scheduleReconnect() {
    if (!m_reconnectTimer || m_connected || m_reconnectTimer->isActive()) return;
    m_reconnectTimer->start(m_reconnectBackoffMs);
    m_reconnectBackoffMs = std::min(15000, m_reconnectBackoffMs * 2);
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

void HubClient::ensureSocket() {
    if (!m_sock) {
        m_sock = new QLocalSocket(this);
        connect(m_sock, &QLocalSocket::connected, this, &HubClient::onSocketConnected);
        connect(m_sock, &QLocalSocket::readyRead, this, &HubClient::onSocketReadyRead);
        connect(m_sock, &QLocalSocket::disconnected, this, &HubClient::onSocketDisconnectedOrError);
        connect(m_sock, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) {
            onSocketDisconnectedOrError();
        });
    }
    if (m_sock->state() == QLocalSocket::UnconnectedState) {
        m_sock->connectToServer(m_socketPath);
    }
}

void HubClient::flushPendingWrites() {
    if (!m_sock || m_sock->state() != QLocalSocket::ConnectedState) return;
    while (!m_writeQueue.isEmpty()) {
        const int id = m_writeQueue.takeFirst();
        auto it = m_pending.find(id);
        if (it == m_pending.end() || it->sent) continue;
        it->sent = true;
        m_sock->write(it->payload);
    }
    m_sock->flush();
}

void HubClient::onSocketConnected() {
    const bool reconnected = m_hadConnectedOnce;
    m_hadConnectedOnce = true;
    m_reconnectBackoffMs = 1000;
    if (m_reconnectTimer) m_reconnectTimer->stop();
    setConnectedState(true);
    flushPendingWrites();
    if (reconnected) {
        ping();
    }
}

void HubClient::onSocketReadyRead() {
    if (!m_sock) return;
    constexpr qint64 kMaxHubReadBufBytes = 16 * 1024 * 1024; // 16 MiB cap (QUAL-07)
    m_readBuf.append(m_sock->readAll());
    if (m_readBuf.size() > kMaxHubReadBufBytes) {
        m_readBuf.clear();
        m_sock->abort();
        return;
    }
    while (true) {
        const int nl = m_readBuf.indexOf('\n');
        if (nl < 0) break;
        const QByteArray line = m_readBuf.left(nl).trimmed();
        m_readBuf.remove(0, nl + 1);
        if (line.isEmpty()) continue;

        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) continue;

        const QJsonObject obj = doc.object();
        const int reqId = obj.value(QStringLiteral("id")).toInt(0);
        if (reqId == 0) continue;

        auto it = m_pending.find(reqId);
        if (it == m_pending.end()) continue;
        PendingRpc entry = std::move(*it);
        m_pending.erase(it);
        if (entry.timer) {
            entry.timer->stop();
            entry.timer->deleteLater();
        }
        const bool ok = !obj.contains(QStringLiteral("error"));
        const QVariantMap result = ok ? obj.value(QStringLiteral("result")).toObject().toVariantMap() : QVariantMap{};
        if (entry.cb) {
            entry.cb(ok, result);
        }
    }
}

void HubClient::failAllPending() {
    auto pendingCopy = std::move(m_pending);
    m_pending.clear();
    m_writeQueue.clear();
    for (auto it = pendingCopy.begin(); it != pendingCopy.end(); ++it) {
        if (it->timer) {
            it->timer->stop();
            it->timer->deleteLater();
        }
        if (it->cb) {
            it->cb(false, {});
        }
    }
}

void HubClient::onSocketDisconnectedOrError() {
    m_readBuf.clear();
    setConnectedState(false);
    failAllPending();
    scheduleReconnect();
}

void HubClient::callRpcRawForTest(const QString &method, const QVariantMap &params, int timeoutMs, Callback cb) {
    callRpcAsync(method, params, timeoutMs, std::move(cb));
}

void HubClient::callRpcAsync(const QString &method, const QVariantMap &params, int timeoutMs, Callback cb) {
    const int reqId = m_nextId.fetch_add(1);

    QJsonObject req;
    req[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
    req[QStringLiteral("id")] = reqId;
    req[QStringLiteral("method")] = method;
    req[QStringLiteral("params")] = QJsonObject::fromVariantMap(params);

    QByteArray payload = QJsonDocument(req).toJson(QJsonDocument::Compact);
    payload.append('\n');

    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    connect(timer, &QTimer::timeout, this, [this, reqId]() {
        auto it = m_pending.find(reqId);
        if (it == m_pending.end()) return;
        PendingRpc entry = std::move(*it);
        m_pending.erase(it);
        if (entry.timer) {
            entry.timer->deleteLater();
        }
        if (entry.cb) {
            entry.cb(false, {});
        }
    });
    timer->start(std::max(100, timeoutMs));

    PendingRpc entry;
    entry.id = reqId;
    entry.payload = std::move(payload);
    entry.cb = std::move(cb);
    entry.timer = timer;
    m_pending.insert(reqId, std::move(entry));
    m_writeQueue.append(reqId);

    ensureSocket();
    if (m_sock && m_sock->state() == QLocalSocket::ConnectedState) {
        flushPendingWrites();
    }
}

void HubClient::startThumbPolling(int initialPending) {
    m_pendingThumbs = initialPending;
    m_lastPolledPending = initialPending;
    emit thumbStatusChanged();
    if (initialPending > 0) {
        if (!m_thumbPollTimer->isActive()) {
            m_thumbPollTimer->start();
        }
    } else {
        m_thumbPollTimer->stop();
    }
}

void HubClient::pollThumbStatus() {
    callRpcAsync(QStringLiteral("library.thumb_status"), {}, 3000, [this](bool ok, const QVariantMap &res) {
        if (!ok) {
            m_thumbPollTimer->stop();
            return;
        }
        const int pending = res.value(QStringLiteral("pending")).toInt();
        const bool progressed = (pending < m_lastPolledPending);
        m_pendingThumbs = pending;
        m_lastPolledPending = pending;
        emit thumbStatusChanged();

        if (progressed || pending == 0) {
            refreshCurrentLibrary();
        }
        if (pending == 0) {
            m_thumbPollTimer->stop();
        }
    });
}

void HubClient::patchLibraryProgressInPlace(const QString &path, double resumeSec, double durationSec, bool clearAll, bool completed) {
    bool mutated = false;
    for (int i = 0; i < m_libraryItems.size(); ++i) {
        QVariantMap item = m_libraryItems[i].toMap();
        if (clearAll || item.value(QStringLiteral("path")).toString() == path) {
            const double dur = clearAll ? item.value(QStringLiteral("durationSec")).toDouble() : durationSec;
            const bool finished = (!clearAll && (completed || (dur > 10.0 && (resumeSec >= dur * 0.95 || (dur - resumeSec) <= 2.0))));
            const double storedPos = (clearAll || finished || (dur > 10.0 && (resumeSec >= dur * 0.98 || (dur - resumeSec) <= 2.0)))
                                         ? 0.0
                                         : std::max(0.0, resumeSec);
            item[QStringLiteral("resumeSec")] = storedPos;
            if (!clearAll && dur > 1.0) {
                item[QStringLiteral("durationSec")] = dur;
            }
            item[QStringLiteral("progress")] = (dur > 1.0) ? std::clamp(storedPos / dur, 0.0, 1.0) : 0.0;
            if (finished) {
                item[QStringLiteral("isWatched")] = true;
            }
            m_libraryItems[i] = item;
            mutated = true;
            if (!clearAll) break;
        }
    }
    if (mutated) {
        m_libraryModel->patchProgress(path, resumeSec, durationSec, clearAll, completed);
        emit libraryChanged();
    }
}

void HubClient::ping() {
    callRpcAsync(QStringLiteral("hub.ping"), {}, 3000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_statusMessage = QStringLiteral("luma-hub %1 · %2 部影片")
                                  .arg(res.value(QStringLiteral("version")).toString(),
                                       QString::number(res.value(QStringLiteral("itemCount")).toInt()));
            emit statusChanged();
            const int pending = res.value(QStringLiteral("pendingThumbs")).toInt();
            if (pending > 0) startThumbPolling(pending);
            refreshAll();
        }
    });
}

void HubClient::refreshAll() {
    refreshSettings();
    refreshMcpInfo();
    refreshCurrentLibrary();
    // Ensure global search / audio-stage catalog has the full unfiltered library even if a filter is active
    if (!m_lastLibQuery.isEmpty() || m_lastLibFilter != QStringLiteral("all") || !m_lastLibFolder.isEmpty()) {
        callRpcAsync(QStringLiteral("library.list"), {}, 8000, [this](bool ok, const QVariantMap &res) {
            if (ok) {
                m_allLibraryItems = res.value(QStringLiteral("items")).toList();
                emit allLibraryChanged();
            }
        });
    }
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
    const bool isUnfiltered = m_lastLibQuery.isEmpty() && m_lastLibFilter == QStringLiteral("all") && m_lastLibFolder.isEmpty();
    QVariantMap params;
    if (!m_lastLibQuery.isEmpty()) params[QStringLiteral("query")] = m_lastLibQuery;
    if (!m_lastLibFilter.isEmpty()) params[QStringLiteral("filter")] = m_lastLibFilter;
    if (!m_lastLibFolder.isEmpty()) params[QStringLiteral("folder")] = m_lastLibFolder;
    callRpcAsync(QStringLiteral("library.list"), params, 8000, [this, seq, isUnfiltered](bool ok, const QVariantMap &res) {
        if (ok && seq == m_libSeq) {
            m_libraryItems = res.value(QStringLiteral("items")).toList();
            m_libraryModel->setRawItems(m_libraryItems);
            emit libraryChanged();
            if (isUnfiltered) {
                m_allLibraryItems = m_libraryItems;
                emit allLibraryChanged();
            }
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
                         // Real pending-count status polling (replaces blind 1.2s/3.5s timers!)
                         if (pendingThumbs > 0) {
                             startThumbPolling(pendingThumbs);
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

void HubClient::saveProgress(const QString &path, const QString &title, double position, double duration, int sourceId, bool completed) {
    const QString cleanPath = UrlSanitizer::redact(path);
    if (cleanPath.isEmpty() || duration <= 1.0) return;
    QVariantMap params;
    params[QStringLiteral("path")] = cleanPath;
    params[QStringLiteral("title")] = title;
    params[QStringLiteral("position")] = position;
    params[QStringLiteral("duration")] = duration;
    params[QStringLiteral("sourceId")] = sourceId;
    params[QStringLiteral("completed")] = completed;
    callRpcAsync(QStringLiteral("history.save"), params, 5000, [this, cleanPath, position, duration, completed](bool ok, const QVariantMap &res) {
        if (ok) {
            patchLibraryProgressInPlace(cleanPath, position, duration, false, completed);
            refreshHistory();
            if (res.value(QStringLiteral("enrichmentStarted")).toBool()) {
                m_pendingThumbs = std::max(m_pendingThumbs, 1);
                m_lastPolledPending = std::max(m_lastPolledPending, 1);
                emit thumbStatusChanged();
                if (!m_thumbPollTimer->isActive()) {
                    m_thumbPollTimer->start();
                }
            }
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
    callRpcAsync(QStringLiteral("history.remove"), {{QStringLiteral("path"), path}}, 5000, [this, path](bool ok, const QVariantMap &) {
        if (ok) {
            patchLibraryProgressInPlace(path, 0.0, 0.0, false);
            refreshHistory();
        }
    });
}

void HubClient::clearHistory() {
    callRpcAsync(QStringLiteral("history.clear"), {}, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            patchLibraryProgressInPlace(QString(), 0.0, 0.0, true);
            refreshHistory();
            emit toastMessage(QStringLiteral("播放记录已清空"), false);
        }
    });
}

void HubClient::patchHistoryFavoritesInPlace(const QSet<QString> &paths, bool favorite) {
    bool histMutated = false;
    for (int i = 0; i < m_historyItems.size(); ++i) {
        QVariantMap item = m_historyItems[i].toMap();
        if (paths.contains(item.value(QStringLiteral("path")).toString())) {
            item[QStringLiteral("isFavorite")] = favorite;
            m_historyItems[i] = item;
            histMutated = true;
        }
    }
    if (histMutated) {
        emit historyChanged();
    }
    bool allMutated = false;
    for (int i = 0; i < m_allLibraryItems.size(); ++i) {
        QVariantMap item = m_allLibraryItems[i].toMap();
        if (paths.contains(item.value(QStringLiteral("path")).toString())) {
            item[QStringLiteral("isFavorite")] = favorite;
            m_allLibraryItems[i] = item;
            allMutated = true;
        }
    }
    if (allMutated) {
        emit allLibraryChanged();
    }
}

void HubClient::toggleFavorite(const QString &path, int sourceId) {
    if (path.isEmpty()) return;
    callRpcAsync(QStringLiteral("favorites.toggle"),
                 {{QStringLiteral("path"), path}, {QStringLiteral("sourceId"), sourceId}}, 5000,
                 [this, path](bool ok, const QVariantMap &res) {
                     if (ok) {
                         const bool fav = res.value(QStringLiteral("isFavorite")).toBool();
                         emit toastMessage(fav ? QStringLiteral("已加入收藏") : QStringLiteral("已取消收藏"), false);
                         bool mutated = false;
                         for (int i = 0; i < m_libraryItems.size(); ++i) {
                             QVariantMap item = m_libraryItems[i].toMap();
                             if (item.value(QStringLiteral("path")).toString() == path) {
                                 if (!fav && m_lastLibFilter == QStringLiteral("favorites")) {
                                     m_libraryItems.removeAt(i);
                                 } else {
                                     item[QStringLiteral("isFavorite")] = fav;
                                     m_libraryItems[i] = item;
                                 }
                                 mutated = true;
                                 break;
                             }
                         }
                         if (mutated) {
                             m_libraryModel->patchFavorite({path}, fav, m_lastLibFilter == QStringLiteral("favorites"));
                             emit libraryChanged();
                         }
                         patchHistoryFavoritesInPlace({path}, fav);
                         refreshFavorites();
                     } else {
                         emit toastMessage(QStringLiteral("收藏操作失败：luma-hub 未连接"), true);
                     }
                 });
}

void HubClient::setFavoriteBatch(const QStringList &paths, bool favorite, int sourceId) {
    if (paths.isEmpty()) return;
    QVariantList pathList;
    pathList.reserve(paths.size());
    for (const QString &p : paths) pathList.append(p);
    callRpcAsync(QStringLiteral("favorites.set_batch"),
                 {{QStringLiteral("paths"), pathList},
                  {QStringLiteral("favorite"), favorite},
                  {QStringLiteral("sourceId"), sourceId}},
                 5000,
                 [this, paths, favorite](bool ok, const QVariantMap &res) {
                     if (ok) {
                         const int count = res.value(QStringLiteral("updated")).toInt();
                         const int n = count > 0 ? count : static_cast<int>(paths.size());
                         emit toastMessage(favorite ? QStringLiteral("已收藏全部 %1 集").arg(n)
                                                    : QStringLiteral("已取消全部 %1 集收藏").arg(n),
                                           false);
                         QSet<QString> pathSet(paths.begin(), paths.end());
                         bool mutated = false;
                         for (int i = m_libraryItems.size() - 1; i >= 0; --i) {
                             QVariantMap item = m_libraryItems[i].toMap();
                             if (pathSet.contains(item.value(QStringLiteral("path")).toString())) {
                                 if (!favorite && m_lastLibFilter == QStringLiteral("favorites")) {
                                     m_libraryItems.removeAt(i);
                                 } else {
                                     item[QStringLiteral("isFavorite")] = favorite;
                                     m_libraryItems[i] = item;
                                 }
                                 mutated = true;
                             }
                         }
                         if (mutated) {
                             m_libraryModel->patchFavorite(pathSet, favorite, m_lastLibFilter == QStringLiteral("favorites"));
                             emit libraryChanged();
                         }
                         patchHistoryFavoritesInPlace(pathSet, favorite);
                         refreshFavorites();
                     } else {
                         emit toastMessage(QStringLiteral("批量收藏操作失败：luma-hub 未连接"), true);
                     }
                 });
}

void HubClient::toggleWatched(const QString &path) {
    if (path.isEmpty()) return;
    callRpcAsync(QStringLiteral("library.toggle_watched"), {{QStringLiteral("path"), path}}, 5000,
                 [this, path](bool ok, const QVariantMap &res) {
                     if (ok) {
                         const bool watched = res.value(QStringLiteral("isWatched")).toBool();
                         emit toastMessage(watched ? QStringLiteral("已标记为已看") : QStringLiteral("已标记为未看"), false);
                         bool mutated = false;
                         for (int i = 0; i < m_libraryItems.size(); ++i) {
                             QVariantMap item = m_libraryItems[i].toMap();
                             if (item.value(QStringLiteral("path")).toString() == path) {
                                 if (watched && m_lastLibFilter == QStringLiteral("unwatched")) {
                                     m_libraryItems.removeAt(i);
                                 } else {
                                     item[QStringLiteral("isWatched")] = watched;
                                     m_libraryItems[i] = item;
                                 }
                                 mutated = true;
                                 break;
                             }
                         }
                         if (mutated) {
                             m_libraryModel->patchWatched({path}, watched, m_lastLibFilter == QStringLiteral("unwatched"));
                             emit libraryChanged();
                         }
                     }
                 });
}

void HubClient::setWatchedBatch(const QStringList &paths, bool watched) {
    if (paths.isEmpty()) return;
    QVariantList pathList;
    pathList.reserve(paths.size());
    for (const QString &p : paths) pathList.append(p);
    callRpcAsync(QStringLiteral("library.set_watched_batch"),
                 {{QStringLiteral("paths"), pathList}, {QStringLiteral("watched"), watched}},
                 5000,
                 [this, paths, watched](bool ok, const QVariantMap &res) {
                     if (ok) {
                         const int count = res.value(QStringLiteral("updated")).toInt();
                         const int n = count > 0 ? count : static_cast<int>(paths.size());
                         emit toastMessage(watched ? QStringLiteral("已将全部 %1 集标为已看").arg(n)
                                                   : QStringLiteral("已将全部 %1 集标为未看").arg(n),
                                           false);
                         QSet<QString> pathSet(paths.begin(), paths.end());
                         bool mutated = false;
                         for (int i = m_libraryItems.size() - 1; i >= 0; --i) {
                             QVariantMap item = m_libraryItems[i].toMap();
                             if (pathSet.contains(item.value(QStringLiteral("path")).toString())) {
                                 if (watched && m_lastLibFilter == QStringLiteral("unwatched")) {
                                     m_libraryItems.removeAt(i);
                                 } else {
                                     item[QStringLiteral("isWatched")] = watched;
                                     m_libraryItems[i] = item;
                                 }
                                 mutated = true;
                             }
                         }
                         if (mutated) {
                             m_libraryModel->patchWatched(pathSet, watched, m_lastLibFilter == QStringLiteral("unwatched"));
                             emit libraryChanged();
                         }
                     } else {
                         emit toastMessage(QStringLiteral("批量已看操作失败：luma-hub 未连接"), true);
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

void HubClient::generateTicket(const QString &path, const QString &title, int rating, const QString &note, const QString &specs, int sourceId, double timestampSec) {
    if (m_generatingTicket) return;
    m_generatingTicket = true;
    emit ticketGenerationChanged();
    QVariantMap params;
    params[QStringLiteral("path")] = UrlSanitizer::redact(path);
    params[QStringLiteral("title")] = title;
    params[QStringLiteral("rating")] = rating;
    params[QStringLiteral("note")] = note;
    params[QStringLiteral("specs")] = specs;
    params[QStringLiteral("sourceId")] = sourceId;
    if (timestampSec >= 0.0) {
        params[QStringLiteral("timestampSec")] = timestampSec;
    }
    callRpcAsync(QStringLiteral("tickets.create"), params, 25000, [this](bool ok, const QVariantMap &res) {
        m_generatingTicket = false;
        emit ticketGenerationChanged();
        const bool created = ok && res.value(QStringLiteral("ok")).toBool();
        if (created) {
            refreshTickets();
            emit toastMessage(QStringLiteral("已生成纪念票根并截取影片剧照与色带"), false);
        } else {
            emit toastMessage(QStringLiteral("生成票根失败：luma-hub 未连接或抽帧超时"), true);
        }
        emit ticketCreated(created);
    });
}

void HubClient::captureStillAsCover(const QString &path, double timestampSec) {
    const QString cleanPath = UrlSanitizer::redact(path);
    if (cleanPath.isEmpty()) return;
    QVariantMap params;
    params[QStringLiteral("path")] = cleanPath;
    params[QStringLiteral("timestamp")] = timestampSec;
    callRpcAsync(QStringLiteral("media.capture_still"), params, 15000, [this](bool ok, const QVariantMap &res) {
        if (ok && res.value(QStringLiteral("ok")).toBool()) {
            refreshCurrentLibrary();
            refreshHistory();
            refreshFavorites();
            refreshTickets();
            emit toastMessage(QStringLiteral("已截取当前高清静帧设为影片展示封面"), false);
        } else {
            emit toastMessage(QStringLiteral("截取封面静帧失败：仅支持本地视频文件"), true);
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
        const bool saved = ok && res.value(QStringLiteral("ok")).toBool();
        if (saved) {
            refreshSources();
            const bool online = res.value(QStringLiteral("online")).toBool();
            const QString msg = res.value(QStringLiteral("message")).toString();
            emit toastMessage(online ? (QStringLiteral("已保存并连通：") + msg) : (QStringLiteral("已保存（连接待检查）：") + msg), !online);
        } else {
            emit toastMessage(QStringLiteral("保存远程源失败"), true);
        }
        emit sourceAdded(saved);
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
    m_remoteBrowseEntries.clear();
    m_remoteBrowseError.clear();
    m_remoteBrowseLoading = true;
    emit remoteBrowseChanged();

    callRpcAsync(QStringLiteral("sources.browse"), {{QStringLiteral("id"), id}, {QStringLiteral("subpath"), subpath}}, 20000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (seq != m_remoteBrowseSeq) return;
                     m_remoteBrowseLoading = false;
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
    m_remoteBrowseEntries.clear();
    m_remoteBrowseError.clear();
    m_remoteBrowseLoading = true;
    emit remoteBrowseChanged();

    callRpcAsync(QStringLiteral("sources.browse"),
                 {{QStringLiteral("id"), m_remoteBrowseSourceId}, {QStringLiteral("subpath"), parentSub}}, 20000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (seq != m_remoteBrowseSeq) return;
                     m_remoteBrowseLoading = false;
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
    m_remoteBrowseLoading = false;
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

void HubClient::resolveAndPlay(const QString &path, double resumeSec, const QString &title, int sourceId) {
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) return;
    if (!(trimmed.startsWith(QStringLiteral("http://")) || trimmed.startsWith(QStringLiteral("https://")))) {
        emit resolvedStreamReady(trimmed, resumeSec, title, QStringList{}, sourceId);
        return;
    }
    callRpcAsync(QStringLiteral("sources.resolve_headers"),
                 {{QStringLiteral("path"), trimmed}, {QStringLiteral("sourceId"), sourceId}}, 4000,
                 [this, trimmed, resumeSec, title, sourceId](bool ok, const QVariantMap &res) {
                     QStringList headers;
                     int sid = sourceId;
                     if (ok) {
                         sid = res.value(QStringLiteral("sourceId"), sourceId).toInt();
                         for (const QVariant &v : res.value(QStringLiteral("httpHeaders")).toList()) {
                             headers << v.toString();
                         }
                     }
                     emit resolvedStreamReady(trimmed, resumeSec, title, headers, sid);
                 });
}

void HubClient::importIptv(const QString &sourceOrContent) {
    if (sourceOrContent.trimmed().isEmpty()) return;
    callRpcAsync(QStringLiteral("iptv.import"), {{QStringLiteral("source"), sourceOrContent.trimmed()}}, 20000,
                 [this](bool ok, const QVariantMap &res) {
                     const bool importedOk = ok && res.value(QStringLiteral("ok")).toBool();
                     if (importedOk) {
                         const int n = res.value(QStringLiteral("imported")).toInt();
                         emit toastMessage(QStringLiteral("已导入 %1 个直播频道").arg(n), false);
                         refreshIptv(m_lastIptvGroup, m_lastIptvQuery);
                     } else {
                         const QString err = res.value(QStringLiteral("error")).toString();
                         emit toastMessage(QStringLiteral("导入失败：") + (err.isEmpty() ? QStringLiteral("请检查链接或 M3U 格式") : err), true);
                     }
                     emit iptvImported(importedOk);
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
            emit settingsLoaded();
        }
    });
}

void HubClient::setSetting(const QString &key, const QString &value) {
    if (key.isEmpty()) return;
    if (m_settings.value(key).toString() == value) return;
    m_settings[key] = value;
    // Emit targeted settingUpdated (NOT full settingsLoaded!) so changing 1 toggle NEVER replays 20+ settings!
    emit settingUpdated(key, value);
    callRpcAsync(QStringLiteral("settings.set"), {{QStringLiteral("key"), key}, {QStringLiteral("value"), value}}, 5000,
                 [this, key](bool ok, const QVariantMap &) {
                     if (ok && key == QStringLiteral("mcp_read_only")) {
                         refreshMcpInfo();
                     }
                 });
}

void HubClient::resetSettings() {
    callRpcAsync(QStringLiteral("settings.reset"), {}, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            m_settings.clear();
            emit settingsChanged();
            emit settingsLoaded();
            refreshMcpInfo();
            emit toastMessage(QStringLiteral("所有设置已恢复默认值"), false);
        }
    });
}

QString HubClient::getSetting(const QString &key, const QString &fallback) const {
    return m_settings.contains(key) ? m_settings.value(key).toString() : fallback;
}

void HubClient::refreshMcpInfo() {
    callRpcAsync(QStringLiteral("hub.mcp_info"), {}, 4000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_mcpInfo = res;
            emit mcpInfoChanged();
        }
    });
}

void HubClient::requestFramePreview(const QString &path, double timestampSec) {
    if (path.isEmpty() || path.contains(QStringLiteral("://"))) return;
    const uint64_t seq = ++m_previewSeq;
    callRpcAsync(QStringLiteral("player.frame_preview"),
                 {{QStringLiteral("path"), path}, {QStringLiteral("timestamp"), timestampSec}}, 4000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (ok && seq == m_previewSeq && res.value(QStringLiteral("ok")).toBool()) {
                         emit framePreviewReady(res.value(QStringLiteral("imagePath")).toString(),
                                                res.value(QStringLiteral("timestamp")).toDouble());
                     }
                 });
}

} // namespace luma
