#include "ipc/HubClient.hpp"
#include "core/UrlSanitizer.hpp"

#include <QClipboard>
#include <QColor>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFont>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLinearGradient>
#include <QLocalSocket>
#include <QPainter>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QTimer>
#include <algorithm>
#include <cmath>

namespace luma {

namespace {
constexpr int kLibraryPageSize = 300;
}

HubClient::HubClient(QObject *parent)
    : QObject(parent),
      m_libraryModel(new MediaLibraryModel(this)),
      m_emitter(std::make_shared<SafeEmitter<HubClient>>(this)) {
    const QString envSock = qEnvironmentVariable("LUMA_HUB_SOCKET").trimmed();
    m_socketPath = !envSock.isEmpty()
                       ? envSock
                       : (UrlSanitizer::privateRuntimeDir() + QStringLiteral("/lumacinema-hub.sock"));

    m_defaultVideosDir = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    if (m_defaultVideosDir.isEmpty() || !QDir(m_defaultVideosDir).exists()) {
        const QString home = QDir::homePath();
        if (QDir(home + QStringLiteral("/视频")).exists()) {
            m_defaultVideosDir = home + QStringLiteral("/视频");
        } else if (QDir(home + QStringLiteral("/Videos")).exists()) {
            m_defaultVideosDir = home + QStringLiteral("/Videos");
        } else {
            m_defaultVideosDir = home;
        }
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

    // Server-side sort order must reset the cursor window so every page is drawn from the same ordering.
    connect(m_libraryModel, &MediaLibraryModel::sortChanged, this, [this]() {
        if (!m_connected) return;
        refreshCurrentLibrary();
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
        const bool transportOk = !obj.contains(QStringLiteral("error"));
        const QVariantMap result = transportOk
                                       ? obj.value(QStringLiteral("result")).toObject().toVariantMap()
                                       : QVariantMap{};
        // JSON-RPC transport success is not business success: many hub methods return
        // {"ok":false,"error":...} in `result`. Treat that as a failed operation so no
        // caller shows a success toast or mutates local state on a rejected request.
        bool ok = transportOk;
        if (ok && result.contains(QStringLiteral("ok")) && !result.value(QStringLiteral("ok")).toBool()) {
            ok = false;
        }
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
        m_pendingThumbs = pending;
        emit thumbStatusChanged();

        // Only reload the library window when the thumbnail queue drains. Intermediate polls
        // used to reload the first page every 900 ms, discarding lazy-loaded pages and forcing
        // the grid to rebuild while scanning was still in flight.
        if (pending == 0) {
            m_thumbPollTimer->stop();
            refreshCurrentLibrary();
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
    refreshCatalog();
    refreshHistory();
    refreshFavorites();
    refreshFolders();
    refreshTickets();
    refreshScrapbook();
    refreshSources();
    refreshIptv(m_lastIptvGroup, m_lastIptvQuery);
    refreshCacheStats();
    browseFolder(m_browsePath);
}

void HubClient::refreshCatalog() {
    // Lightweight summary catalog for global search / playback accent / ticket forge, independent
    // of the lazy-paged visible library window so loading more pages never shrinks the catalog.
    const uint64_t allSeq = ++m_allLibSeq;
    callRpcAsync(QStringLiteral("library.list"),
                 {{QStringLiteral("limit"), 2000}, {QStringLiteral("summary"), true}}, 8000,
                 [this, allSeq](bool ok, const QVariantMap &res) {
                     if (ok && allSeq == m_allLibSeq) {
                         m_allLibraryItems = res.value(QStringLiteral("items")).toList();
                         emit allLibraryChanged();
                     }
                 });
}

void HubClient::refreshLibrary(const QString &query, const QString &filter, const QString &folder) {
    const QString nq = query.trimmed();
    const QString nf = filter.trimmed().isEmpty() ? QStringLiteral("all") : filter.trimmed();
    const QString nfolder = folder.trimmed();
    const bool same = nq == m_lastLibQuery && nf == m_lastLibFilter && nfolder == m_lastLibFolder;
    if (same && m_libraryLoaded) {
        // Route revisit with unchanged filter: keep the already loaded page window and scroll position.
        return;
    }
    m_lastLibQuery = nq;
    m_lastLibFilter = nf;
    m_lastLibFolder = nfolder;
    refreshCurrentLibrary();
}

void HubClient::fetchLibraryPage(uint64_t seq, bool append) {
    if (append && (m_libraryLoading || !m_libraryHasMore || m_libraryNextCursor.isEmpty())) return;

    QVariantMap params;
    if (!m_lastLibQuery.isEmpty()) params[QStringLiteral("query")] = m_lastLibQuery;
    if (!m_lastLibFilter.isEmpty()) params[QStringLiteral("filter")] = m_lastLibFilter;
    if (!m_lastLibFolder.isEmpty()) params[QStringLiteral("folder")] = m_lastLibFolder;
    const QString rawSort = m_libraryModel ? m_libraryModel->sortBy() : QStringLiteral("recent");
    const bool spectrumSort = rawSort == QStringLiteral("spectrum");
    params[QStringLiteral("limit")] = kLibraryPageSize;
    params[QStringLiteral("summary")] = true;
    params[QStringLiteral("sort")] = spectrumSort ? QStringLiteral("recent") : rawSort;
    params[QStringLiteral("asc")] = spectrumSort ? false : (m_libraryModel && m_libraryModel->sortAsc());
    if (append) params[QStringLiteral("cursor")] = m_libraryNextCursor;

    m_libraryLoading = true;
    emit libraryPageStateChanged();

    callRpcAsync(QStringLiteral("library.list"), params, 10000,
                 [this, seq, append](bool ok, const QVariantMap &res) {
                     if (seq != m_libSeq) return;
                     m_libraryLoading = false;
                     if (!ok) {
                         emit libraryPageStateChanged();
                         return;
                     }
                     const QVariantList page = res.value(QStringLiteral("items")).toList();
                     const int total = res.value(QStringLiteral("total"), static_cast<int>(m_libraryItems.size() + page.size())).toInt();
                     const bool hasMore = res.value(QStringLiteral("hasMore"), false).toBool();
                     const QVariantMap nextCursor = res.value(QStringLiteral("nextCursor")).toMap();
                     m_libraryTotal = total;
                     m_libraryHasMore = hasMore && !nextCursor.isEmpty() && !page.isEmpty();
                     m_libraryNextCursor = nextCursor;

                     if (append) {
                         if (!page.isEmpty()) {
                             m_libraryItems.append(page);
                             m_libraryModel->appendRawItems(page);
                         }
                     } else {
                         m_libraryItems = page;
                         m_libraryModel->setRawItems(m_libraryItems);
                         m_libraryLoaded = true;
                     }
                     emit libraryPageStateChanged();
                     emit libraryChanged();
                 });
}

void HubClient::refreshCurrentLibrary() {
    const uint64_t seq = ++m_libSeq;
    m_libraryHasMore = false;
    m_libraryNextCursor.clear();
    m_libraryLoading = false;
    m_libraryLoaded = false;
    fetchLibraryPage(seq, false);
}

void HubClient::loadMoreLibrary() {
    if (m_libraryLoading || !m_libraryHasMore || m_libraryNextCursor.isEmpty()) return;
    fetchLibraryPage(m_libSeq, true);
}

void HubClient::fetchMediaDetails(const QString &path) {
    const QString cleanPath = path.trimmed();
    if (cleanPath.isEmpty()) return;
    callRpcAsync(QStringLiteral("library.details"), {{QStringLiteral("path"), cleanPath}}, 5000,
                 [this, cleanPath](bool ok, const QVariantMap &res) {
                     if (!ok) return;
                     QVariantMap item = res.value(QStringLiteral("item")).toMap();
                     if (item.isEmpty()) return;
                     item[QStringLiteral("detailsLoaded")] = true;
                     emit mediaDetailsReady(cleanPath, item);
                 });
}

void HubClient::deleteMediaItem(const QString &path) {
    if (path.isEmpty()) return;
    callRpcAsync(QStringLiteral("library.delete"), {{QStringLiteral("path"), path}}, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            refreshCurrentLibrary();
            refreshCatalog();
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
                         refreshCatalog();
                         refreshFolders();
                         // Real pending-count status polling (replaces blind 1.2s/3.5s timers!)
                         if (pendingThumbs > 0) {
                             startThumbPolling(pendingThumbs);
                         }
                     } else {
                         const int idx = res.value(QStringLiteral("indexed")).toInt();
                         const QString err = res.value(QStringLiteral("error")).toString().trimmed();
                         if (idx > 0) {
                             refreshCurrentLibrary();
                             refreshFolders();
                         }
                         emit toastMessage(err.isEmpty()
                                               ? QStringLiteral("扫描失败：请检查 luma-hub 连接与目录权限")
                                               : QStringLiteral("扫描失败：%1").arg(err),
                                           true);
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
    const uint64_t seq = ++m_foldersSeq;
    callRpcAsync(QStringLiteral("folders.list"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && seq == m_foldersSeq) {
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
                emit thumbStatusChanged();
                if (!m_thumbPollTimer->isActive()) {
                    m_thumbPollTimer->start();
                }
            }
        }
    });
}

void HubClient::refreshHistory() {
    const uint64_t seq = ++m_historySeq;
    callRpcAsync(QStringLiteral("history.list"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && seq == m_historySeq) {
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
    const uint64_t seq = ++m_favoritesSeq;
    callRpcAsync(QStringLiteral("favorites.list"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && seq == m_favoritesSeq) {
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

void HubClient::generateTicketRich(const QString &path,
                                   const QString &title,
                                   int rating,
                                   const QString &note,
                                   const QString &specs,
                                   int sourceId,
                                   double timestampSec,
                                   const QString &materialTheme,
                                   const QString &stillPath,
                                   const QVariantList &extraScrapbookFrames) {
    if (m_generatingTicket) return;
    m_generatingTicket = true;
    emit ticketGenerationChanged();

    QVariantMap params;
    params[QStringLiteral("path")] = UrlSanitizer::redact(path.trimmed());
    params[QStringLiteral("title")] = title;
    params[QStringLiteral("rating")] = rating;
    params[QStringLiteral("note")] = note;
    params[QStringLiteral("specs")] = specs;
    params[QStringLiteral("sourceId")] = sourceId;
    if (timestampSec >= 0.0) {
        params[QStringLiteral("timestampSec")] = timestampSec;
    }
    const QString theme = materialTheme.trimmed().isEmpty() ? QStringLiteral("classic") : materialTheme.trimmed();
    params[QStringLiteral("materialTheme")] = theme;
    if (!stillPath.trimmed().isEmpty()) {
        params[QStringLiteral("stillPath")] = stillPath.trimmed();
    }
    const bool hasExtraScrapbook = !extraScrapbookFrames.isEmpty();
    if (hasExtraScrapbook) {
        params[QStringLiteral("extraScrapbookFrames")] = extraScrapbookFrames;
    }

    const uint64_t sessionId = m_forgeSession;
    callRpcAsync(QStringLiteral("tickets.create"), params, 30000,
                 [this, hasExtraScrapbook, sessionId](bool ok, const QVariantMap &res) {
                     const bool currentSession = (sessionId == m_forgeSession);
                     if (currentSession) {
                         m_generatingTicket = false;
                         emit ticketGenerationChanged();
                     }
                     const bool created = ok && res.value(QStringLiteral("ok")).toBool();
                     const QVariantMap ticketMap = created ? res.value(QStringLiteral("ticket")).toMap() : QVariantMap{};
                     if (created) {
                         refreshTickets();
                         if (hasExtraScrapbook) {
                             refreshScrapbook();
                         }
                         if (currentSession) {
                             emit toastMessage(hasExtraScrapbook
                                                   ? QStringLiteral("纪念票根铸造完成，其余抽卡剧照已收入分镜本")
                                                   : QStringLiteral("纪念票根已铸造典藏"),
                                               false);
                         }
                     } else if (currentSession) {
                         const QString err = res.value(QStringLiteral("error")).toString().trimmed();
                         emit toastMessage(err.isEmpty()
                                               ? QStringLiteral("铸造票根失败：luma-hub 未连接或抽帧超时")
                                               : (QStringLiteral("铸造票根失败：") + err),
                                           true);
                     }
                     emit ticketCreated(created);
                     emit ticketForged(created, ticketMap, sessionId);
                 });
}

void HubClient::updateTicket(int id, const QVariantMap &patch) {
    if (id <= 0) {
        emit ticketUpdated(false, id);
        return;
    }
    QVariantMap params;
    for (auto it = patch.cbegin(); it != patch.cend(); ++it) {
        if (it.key() != QStringLiteral("id")) {
            params.insert(it.key(), it.value());
        }
    }
    params[QStringLiteral("id")] = id;
    callRpcAsync(QStringLiteral("tickets.update"), params, 8000, [this, id](bool ok, const QVariantMap &res) {
        const bool updated = ok && res.value(QStringLiteral("ok")).toBool();
        if (updated) {
            refreshTickets();
            emit toastMessage(QStringLiteral("票根信息已更新"), false);
        } else {
            emit toastMessage(QStringLiteral("更新票根失败：luma-hub 未连接"), true);
        }
        emit ticketUpdated(updated, id);
    });
}

quint64 HubClient::beginForgeSession() {
    ++m_forgeSession;
    if (m_generatingTicket) {
        m_generatingTicket = false;
        emit ticketGenerationChanged();
    }
    if (m_forgingFrames || !m_forgeFrames.isEmpty() || m_forgeDurationSec != 0.0) {
        m_forgingFrames = false;
        m_forgeFrames.clear();
        m_forgeDurationSec = 0.0;
        emit forgeFramesChanged();
    }
    return static_cast<quint64>(m_forgeSession);
}

void HubClient::invalidateForgeSession() {
    (void)beginForgeSession();
}

void HubClient::extractForgeFrames(const QString &path, int count, bool freshDraw) {
    const QString cleanPath = UrlSanitizer::redact(path.trimmed());
    const uint64_t seq = ++m_forgeSeq;
    const uint64_t sessionId = m_forgeSession;
    if (cleanPath.isEmpty()) {
        m_forgingFrames = false;
        m_forgeFrames.clear();
        m_forgeDurationSec = 0.0;
        emit forgeFramesChanged();
        emit forgeFramesReady(false, m_forgeFrames, 0.0, sessionId);
        return;
    }

    m_forgingFrames = true;
    emit forgeFramesChanged();

    qint64 seed = 0;
    if (freshDraw) {
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        seed = (((nowMs & 0xFFFFFFFFFFLL) << 8) ^ static_cast<qint64>(seq & 0xFF)) | 1LL;
    }

    QVariantMap params;
    params[QStringLiteral("path")] = cleanPath;
    params[QStringLiteral("count")] = std::clamp(count, 1, 16);
    params[QStringLiteral("seed")] = seed;

    callRpcAsync(QStringLiteral("media.extract_forge_frames"), params, 30000,
                 [this, seq, sessionId, freshDraw](bool ok, const QVariantMap &res) {
                     if (seq != m_forgeSeq || sessionId != m_forgeSession) return;
                     m_forgingFrames = false;
                     const bool succeeded = ok && res.value(QStringLiteral("ok")).toBool();
                     if (succeeded) {
                         m_forgeFrames = res.value(QStringLiteral("frames")).toList();
                         m_forgeDurationSec = std::max(0.0, res.value(QStringLiteral("durationSec")).toDouble());
                     } else if (!freshDraw) {
                         m_forgeFrames.clear();
                         m_forgeDurationSec = 0.0;
                     }
                     emit forgeFramesChanged();
                     emit forgeFramesReady(succeeded, m_forgeFrames, m_forgeDurationSec, sessionId);
                 });
}

void HubClient::extractSingleFrame(const QString &path, double timestampSec) {
    const QString cleanPath = UrlSanitizer::redact(path.trimmed());
    const double clampedTs = std::max(0.0, timestampSec);
    const uint64_t sessionId = m_forgeSession;
    if (cleanPath.isEmpty()) {
        emit singleFrameReady(false, QString(), clampedTs, QString(), sessionId);
        return;
    }

    const uint64_t seq = ++m_singleFrameSeq;
    QVariantMap params;
    params[QStringLiteral("path")] = cleanPath;
    params[QStringLiteral("timestampSec")] = clampedTs;

    callRpcAsync(QStringLiteral("media.extract_single_frame"), params, 15000,
                 [this, seq, sessionId, clampedTs](bool ok, const QVariantMap &res) {
                     if (seq != m_singleFrameSeq || sessionId != m_forgeSession) return;
                     const bool succeeded = ok && res.value(QStringLiteral("ok")).toBool();
                     const QString imgPath = succeeded ? res.value(QStringLiteral("imagePath")).toString() : QString();
                     const double ts = res.contains(QStringLiteral("timestampSec"))
                                           ? res.value(QStringLiteral("timestampSec")).toDouble()
                                           : clampedTs;
                     const QString accentHex = succeeded ? res.value(QStringLiteral("accentHex")).toString() : QString();
                     emit singleFrameReady(succeeded, imgPath, ts, accentHex, sessionId);
                 });
}

void HubClient::extractTicketAudioClip(int ticketId,
                                       const QString &path,
                                       const QString &title,
                                       double timestampSec,
                                       bool randomMode,
                                       double durationSec) {
    const QString cleanPath = UrlSanitizer::redact(path.trimmed());
    const uint64_t seq = ++m_ticketAudioSeq;
    if (cleanPath.isEmpty()) {
        if (m_extractingTicketAudio) {
            m_extractingTicketAudio = false;
            emit ticketAudioStateChanged();
        }
        const QString err = QStringLiteral("缺少影片路径，无法提取票根原声");
        emit toastMessage(err, true);
        emit ticketAudioClipReady(false, ticketId, title, QString(), 0.0, 0.0, QVariantList{}, err);
        return;
    }

    if (!m_extractingTicketAudio) {
        m_extractingTicketAudio = true;
        emit ticketAudioStateChanged();
    }

    QVariantMap params;
    params[QStringLiteral("path")] = cleanPath;
    params[QStringLiteral("timestampSec")] = timestampSec;
    params[QStringLiteral("randomMode")] = randomMode;
    params[QStringLiteral("durationSec")] = std::clamp(durationSec, 3.0, 60.0);

    callRpcAsync(QStringLiteral("tickets.extract_audio_clip"), params, 25000,
                 [this, seq, ticketId, title](bool ok, const QVariantMap &res) {
                     if (seq != m_ticketAudioSeq) return;
                     m_extractingTicketAudio = false;
                     emit ticketAudioStateChanged();

                     const bool succeeded = ok && res.value(QStringLiteral("ok")).toBool();
                     const QString audioPath = succeeded ? res.value(QStringLiteral("audioPath")).toString() : QString();
                     const double ts = res.value(QStringLiteral("timestampSec")).toDouble();
                     const double clipDur = res.value(QStringLiteral("clipDurationSec")).toDouble();
                     const QVariantList waveform = succeeded ? res.value(QStringLiteral("waveform")).toList() : QVariantList{};
                     QString errMsg = succeeded ? QString() : res.value(QStringLiteral("error")).toString().trimmed();
                     if (!succeeded) {
                         if (errMsg.isEmpty()) {
                             errMsg = ok ? QStringLiteral("无法提取原声片段：影片可能无音轨或文件不可用")
                                         : QStringLiteral("提取原声片段失败：luma-hub 未连接或处理超时");
                         }
                         emit toastMessage(errMsg, true);
                     }
                     emit ticketAudioClipReady(succeeded, ticketId, title, audioPath, ts, clipDur, waveform, errMsg);
                 });
}

void HubClient::fetchDialogueCues(const QString &mediaPath, int limit) {
    const QString cleanPath = UrlSanitizer::redact(mediaPath.trimmed());
    const uint64_t seq = ++m_dialogueCuesSeq;
    if (cleanPath.isEmpty()) {
        if (!m_activeDialogueCues.isEmpty()) {
            m_activeDialogueCues.clear();
            emit activeDialogueCuesChanged();
        }
        return;
    }
    QVariantMap params;
    params[QStringLiteral("mediaPath")] = cleanPath;
    params[QStringLiteral("limit")] = std::clamp(limit, 1, 2000);
    callRpcAsync(QStringLiteral("dialogue.list_for_media"), params, 5000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (seq != m_dialogueCuesSeq) return;
                     m_activeDialogueCues = (ok && res.value(QStringLiteral("ok")).toBool())
                                                ? res.value(QStringLiteral("cues")).toList()
                                                : QVariantList{};
                     emit activeDialogueCuesChanged();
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
    const uint64_t seq = ++m_ticketsSeq;
    callRpcAsync(QStringLiteral("tickets.list"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && seq == m_ticketsSeq) {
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
    const uint64_t seq = ++m_sourcesSeq;
    callRpcAsync(QStringLiteral("sources.list"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && seq == m_sourcesSeq) {
            m_sources = res.value(QStringLiteral("sources")).toList();
            emit sourcesChanged();
        }
    });
}

void HubClient::resolveAndPlay(const QString &path, double resumeSec, const QString &title, int sourceId, bool directHdr) {
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) return;
    const uint64_t seq = ++m_resolveSeq;
    if (!(trimmed.startsWith(QStringLiteral("http://")) || trimmed.startsWith(QStringLiteral("https://")))) {
        emit resolvedStreamReady(trimmed, resumeSec, title, QStringList{}, sourceId, directHdr);
        return;
    }
    callRpcAsync(QStringLiteral("sources.resolve_headers"),
                 {{QStringLiteral("path"), trimmed}, {QStringLiteral("sourceId"), sourceId}}, 4000,
                 [this, seq, trimmed, resumeSec, title, sourceId, directHdr](bool ok, const QVariantMap &res) {
                     if (seq != m_resolveSeq) return;
                     QStringList headers;
                     int sid = sourceId;
                     if (ok) {
                         sid = res.value(QStringLiteral("sourceId"), sourceId).toInt();
                         for (const QVariant &v : res.value(QStringLiteral("httpHeaders")).toList()) {
                             headers << v.toString();
                         }
                     }
                     emit resolvedStreamReady(trimmed, resumeSec, title, headers, sid, directHdr);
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

void HubClient::fetchIptvPage(uint64_t seq, int offset, QVariantList accum) {
    QVariantMap params;
    if (!m_lastIptvGroup.isEmpty()) params[QStringLiteral("group")] = m_lastIptvGroup;
    if (!m_lastIptvQuery.isEmpty()) params[QStringLiteral("query")] = m_lastIptvQuery;
    params[QStringLiteral("limit")] = 2000;
    params[QStringLiteral("offset")] = offset;

    callRpcAsync(QStringLiteral("iptv.list"), params, 10000,
                 [this, seq, offset, accum = std::move(accum)](bool ok, const QVariantMap &res) mutable {
                     if (!ok || seq != m_iptvSeq) return;
                     const QVariantList page = res.value(QStringLiteral("channels")).toList();
                     accum.append(page);
                     if (offset == 0) {
                         m_iptvGroups.clear();
                         for (const QVariant &v : res.value(QStringLiteral("groups")).toList()) {
                             m_iptvGroups.append(v.toString());
                         }
                         if (m_iptvGroups.isEmpty()) m_iptvGroups.append(QStringLiteral("全部"));
                     }
                     const int total = res.value(QStringLiteral("total"), static_cast<int>(accum.size())).toInt();
                     m_iptvTotal = total;
                     const bool hasMore = res.value(QStringLiteral("hasMore"), false).toBool()
                                          || (!page.isEmpty() && accum.size() < total);
                     if (hasMore && !page.isEmpty() && accum.size() < 20000) {
                         if (offset == 0) {
                             m_iptvChannels = accum;
                             emit iptvChanged();
                         }
                         fetchIptvPage(seq, offset + static_cast<int>(page.size()), std::move(accum));
                         return;
                     }
                     m_iptvChannels = std::move(accum);
                     emit iptvChanged();
                 });
}

void HubClient::refreshIptv(const QString &group, const QString &query) {
    const uint64_t seq = ++m_iptvSeq;
    m_lastIptvGroup = group.trimmed();
    m_lastIptvQuery = query.trimmed();
    fetchIptvPage(seq, 0, QVariantList{});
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
    const uint64_t seq = ++m_settingsSeq;
    callRpcAsync(QStringLiteral("settings.get"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && seq == m_settingsSeq) {
            m_settings = res.value(QStringLiteral("settings")).toMap();
            emit settingsChanged();
            emit settingsLoaded();
        }
    });
}

void HubClient::setSetting(const QString &key, const QString &value) {
    if (key.isEmpty()) return;
    if (m_settings.value(key).toString() == value) return;
    const bool hadPrevious = m_settings.contains(key);
    const QString previous = m_settings.value(key).toString();
    m_settings[key] = value;
    // Emit targeted settingUpdated (NOT full settingsLoaded!) so changing 1 toggle NEVER replays 20+ settings!
    emit settingUpdated(key, value);
    callRpcAsync(QStringLiteral("settings.set"), {{QStringLiteral("key"), key}, {QStringLiteral("value"), value}}, 5000,
                 [this, key, value, hadPrevious, previous](bool ok, const QVariantMap &res) {
                     if (ok) {
                         if (key == QStringLiteral("mcp_read_only")) {
                             refreshMcpInfo();
                         }
                         return;
                     }
                     // Only roll back if this failed write is still the current optimistic value.
                     if (m_settings.value(key).toString() != value) return;
                     if (hadPrevious) {
                         m_settings[key] = previous;
                     } else {
                         m_settings.remove(key);
                     }
                     emit settingUpdated(key, hadPrevious ? previous : QString());
                     const QString err = res.value(QStringLiteral("error")).toString().trimmed();
                     emit toastMessage(err.isEmpty()
                                           ? QStringLiteral("设置保存失败：%1").arg(key)
                                           : QStringLiteral("设置保存失败：%1").arg(err),
                                       true);
                 });
}

void HubClient::resetSettings() {
    callRpcAsync(QStringLiteral("settings.reset"), {}, 5000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_settings.clear();
            emit settingsChanged();
            emit settingsLoaded();
            refreshMcpInfo();
            emit toastMessage(QStringLiteral("所有设置已恢复默认值"), false);
        } else {
            const QString err = res.value(QStringLiteral("error")).toString().trimmed();
            emit toastMessage(err.isEmpty()
                                  ? QStringLiteral("恢复默认设置失败")
                                  : QStringLiteral("恢复默认设置失败：%1").arg(err),
                              true);
        }
    });
}

QString HubClient::getSetting(const QString &key, const QString &fallback) const {
    return m_settings.contains(key) ? m_settings.value(key).toString() : fallback;
}

void HubClient::refreshMcpInfo() {
    const uint64_t seq = ++m_mcpInfoSeq;
    callRpcAsync(QStringLiteral("hub.mcp_info"), {}, 4000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && seq == m_mcpInfoSeq) {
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

void HubClient::searchDialogue(const QString &query, int limit) {
    const QString q = query.trimmed();
    const uint64_t seq = ++m_dialogueSeq;
    if (q.size() < 2) {
        if (!m_dialogueHits.isEmpty() || m_dialogueSearching) {
            m_dialogueHits.clear();
            m_dialogueSearching = false;
            emit dialogueHitsChanged();
        }
        return;
    }
    m_dialogueSearching = true;
    emit dialogueHitsChanged();
    callRpcAsync(QStringLiteral("dialogue.search"),
                 {{QStringLiteral("query"), q}, {QStringLiteral("limit"), std::clamp(limit, 1, 60)}},
                 5000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (seq != m_dialogueSeq) return;
                     m_dialogueSearching = false;
                     m_dialogueHits = ok ? res.value(QStringLiteral("hits")).toList() : QVariantList{};
                     emit dialogueHitsChanged();
                 });
}

void HubClient::clearDialogueHits() {
    ++m_dialogueSeq;
    if (!m_dialogueHits.isEmpty() || m_dialogueSearching) {
        m_dialogueHits.clear();
        m_dialogueSearching = false;
        emit dialogueHitsChanged();
    }
}

void HubClient::indexDialogues(const QString &mediaPath) {
    QVariantMap params;
    if (!mediaPath.trimmed().isEmpty()) {
        params[QStringLiteral("mediaPath")] = UrlSanitizer::redact(mediaPath.trimmed());
    }
    params[QStringLiteral("allowEmbedded")] = true;
    callRpcAsync(QStringLiteral("dialogue.index"), params, 60000, [this](bool ok, const QVariantMap &res) {
        if (ok && res.value(QStringLiteral("ok")).toBool()) {
            const int files = res.value(QStringLiteral("indexedFiles")).toInt();
            const int cues = res.value(QStringLiteral("indexedCues")).toInt();
            if (cues > 0) {
                emit toastMessage(QStringLiteral("台词索引完成：%1 部影片 · %2 条对白支持瞬移搜索").arg(files).arg(cues), false);
            } else {
                emit toastMessage(QStringLiteral("未检测到新的外挂或内封文本字幕"), false);
            }
        } else {
            emit toastMessage(QStringLiteral("台词索引失败：luma-hub 未连接"), true);
        }
    });
}

void HubClient::captureScrapbookFrame(const QString &mediaPath,
                                      const QString &title,
                                      double timestampSec,
                                      const QString &subtitleText,
                                      const QString &note) {
    const QString cleanPath = UrlSanitizer::redact(mediaPath.trimmed());
    if (cleanPath.isEmpty() || m_capturingScrapbook) return;
    m_capturingScrapbook = true;
    emit scrapbookChanged();
    QVariantMap params;
    params[QStringLiteral("mediaPath")] = cleanPath;
    params[QStringLiteral("title")] = title.trimmed().isEmpty() ? QStringLiteral("Untitled") : title.trimmed();
    params[QStringLiteral("timestampSec")] = std::max(0.0, timestampSec);
    params[QStringLiteral("subtitleText")] = subtitleText.trimmed();
    params[QStringLiteral("note")] = note.trimmed();
    callRpcAsync(QStringLiteral("scrapbook.capture"), params, 18000, [this](bool ok, const QVariantMap &res) {
        m_capturingScrapbook = false;
        const bool saved = ok && res.value(QStringLiteral("ok")).toBool();
        const QVariantMap frame = res.value(QStringLiteral("frame")).toMap();
        if (saved) {
            refreshScrapbook();
            const QString sub = frame.value(QStringLiteral("subtitleText")).toString().trimmed();
            emit toastMessage(sub.isEmpty()
                                  ? QStringLiteral("已定格名场面静帧与 5 色 Oklab 色卡 · 收入分镜本")
                                  : QStringLiteral("已定格名场面与台词「%1」· 收入分镜本").arg(sub.left(24)),
                              false);
        } else {
            emit toastMessage(QStringLiteral("定格名场面失败：luma-hub 未连接或文件不可读"), true);
        }
        emit scrapbookChanged();
        emit scrapbookCaptured(saved, frame);
    });
}

void HubClient::refreshScrapbook(const QString &mediaPathFilter) {
    QVariantMap params;
    if (!mediaPathFilter.trimmed().isEmpty()) {
        params[QStringLiteral("mediaPath")] = UrlSanitizer::redact(mediaPathFilter.trimmed());
    }
    const uint64_t seq = ++m_scrapbookSeq;
    callRpcAsync(QStringLiteral("scrapbook.list"), params, 6000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && seq == m_scrapbookSeq) {
            m_scrapbookFrames = res.value(QStringLiteral("frames")).toList();
            emit scrapbookChanged();
        }
    });
}

void HubClient::deleteScrapbookFrame(int id) {
    if (id <= 0) return;
    callRpcAsync(QStringLiteral("scrapbook.delete"), {{QStringLiteral("id"), id}}, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            refreshScrapbook();
            emit toastMessage(QStringLiteral("已从分镜本移除该静帧"), false);
        }
    });
}

QString HubClient::stitchScrapbookFrames(const QVariantList &frames, const QString &filmTitle) {
    if (frames.isEmpty()) {
        emit toastMessage(QStringLiteral("请先选择 2～4 张分镜静帧再拼接台词长图"), true);
        return QString();
    }
    struct Panel {
        QImage img;
        QString subtitle;
        double tsSec = 0.0;
        QString title;
        QStringList palette;
    };
    QList<Panel> panels;
    const int maxPanels = std::min<int>(static_cast<int>(frames.size()), 4);
    for (int i = 0; i < maxPanels; ++i) {
        const QVariantMap m = frames[i].toMap();
        const QString imgPath = m.value(QStringLiteral("imagePath")).toString();
        QImage img(imgPath);
        if (img.isNull()) continue;
        Panel p;
        p.img = img.convertToFormat(QImage::Format_ARGB32);
        p.subtitle = m.value(QStringLiteral("subtitleText")).toString().trimmed();
        p.tsSec = m.value(QStringLiteral("timestampSec")).toDouble();
        p.title = m.value(QStringLiteral("title")).toString().trimmed();
        for (const QVariant &c : m.value(QStringLiteral("palette")).toList()) {
            const QString hex = c.toString().trimmed();
            if (hex.startsWith(QLatin1Char('#'))) p.palette << hex;
        }
        panels.push_back(std::move(p));
    }
    if (panels.isEmpty()) {
        emit toastMessage(QStringLiteral("所选分镜静帧图片不存在，无法拼接"), true);
        return QString();
    }

    // Cinema Atelier Multi-Panel Dialogue Strip layout (1280px wide, darkroom border, gold-ivory subtitle engraving)
    const int canvasW = 1280;
    const int margin = 36;
    const int frameW = canvasW - margin * 2;
    const int gap = 14;
    const int headerH = 64;
    const int footerH = 74;

    QList<int> panelHeights;
    int totalPanelsH = 0;
    for (int i = 0; i < panels.size(); ++i) {
        const double aspect = (panels[i].img.width() > 0 && panels[i].img.height() > 0)
                                  ? static_cast<double>(panels[i].img.height()) / panels[i].img.width()
                                  : (9.0 / 16.0);
        // Classic cinema subtitle strip: first panel shows full composition; subsequent panels crop sleek cinema widescreen strip if >= 3 panels
        const double targetRatio = (panels.size() >= 3 && i > 0) ? std::min(aspect, 0.42) : std::clamp(aspect, 0.40, 0.62);
        const int ph = std::max(220, static_cast<int>(std::lround(frameW * targetRatio)));
        panelHeights.push_back(ph);
        totalPanelsH += ph + (i > 0 ? gap : 0);
    }

    const int canvasH = headerH + totalPanelsH + footerH + margin;
    QImage out(canvasW, canvasH, QImage::Format_ARGB32);
    out.fill(QColor(QStringLiteral("#090a0d")));

    QPainter painter(&out);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);

    // Header: film title + subtle gold rule
    const QString displayTitle = !filmTitle.trimmed().isEmpty()
                                     ? filmTitle.trimmed()
                                     : panels.first().title;
    QFont titleFont(QStringLiteral("Noto Sans CJK SC"), 18, QFont::DemiBold);
    painter.setFont(titleFont);
    painter.setPen(QColor(QStringLiteral("#f5f4f0")));
    painter.drawText(QRect(margin, 18, frameW - 220, 34), Qt::AlignLeft | Qt::AlignVCenter, displayTitle);

    QFont monoFont(QStringLiteral("JetBrains Mono"), 11, QFont::Medium);
    painter.setFont(monoFont);
    painter.setPen(QColor(QStringLiteral("#9ca3af")));
    painter.drawText(QRect(canvasW - margin - 220, 20, 220, 30),
                     Qt::AlignRight | Qt::AlignVCenter,
                     QStringLiteral("LUMACINEMA · %1 FRAMES").arg(panels.size()));

    painter.setPen(QColor(255, 255, 255, 28));
    painter.drawLine(margin, headerH - 8, canvasW - margin, headerH - 8);

    // Draw each film panel + bottom cinema subtitle scrim + engraved dialogue
    int curY = headerH;
    QFont subFont(QStringLiteral("Noto Sans CJK SC"), 22, QFont::Medium);
    QFont tcFont(QStringLiteral("JetBrains Mono"), 10, QFont::Normal);

    auto fmtTc = [](double sec) -> QString {
        const int s = std::max(0, static_cast<int>(std::floor(sec)));
        const int hh = s / 3600;
        const int mm = (s % 3600) / 60;
        const int ss = s % 60;
        return hh > 0 ? QStringLiteral("%1:%2:%3")
                            .arg(hh, 2, 10, QLatin1Char('0'))
                            .arg(mm, 2, 10, QLatin1Char('0'))
                            .arg(ss, 2, 10, QLatin1Char('0'))
                      : QStringLiteral("%1:%2")
                            .arg(mm, 2, 10, QLatin1Char('0'))
                            .arg(ss, 2, 10, QLatin1Char('0'));
    };

    for (int i = 0; i < panels.size(); ++i) {
        const Panel &p = panels[i];
        const int ph = panelHeights[i];
        const QRect dst(margin, curY, frameW, ph);

        // Aspect-fill crop centered on lower-middle cinema composition
        const QImage scaled = p.img.scaled(frameW, ph, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
        const int sx = std::max(0, (scaled.width() - frameW) / 2);
        const int sy = std::max(0, static_cast<int>((scaled.height() - ph) * 0.62));
        painter.drawImage(dst, scaled, QRect(sx, sy, frameW, ph));

        // Cinema bottom gradient scrim for effortless subtitle legibility
        const int scrimH = std::min(ph / 2, 120);
        QLinearGradient scrim(0, dst.bottom() - scrimH, 0, dst.bottom());
        scrim.setColorAt(0.0, QColor(8, 9, 12, 0));
        scrim.setColorAt(0.55, QColor(8, 9, 12, 145));
        scrim.setColorAt(1.0, QColor(8, 9, 12, 225));
        painter.fillRect(QRect(dst.left(), dst.bottom() - scrimH, dst.width(), scrimH + 1), scrim);

        // Subtle archival border
        painter.setPen(QColor(255, 255, 255, 34));
        painter.drawRect(dst);

        // Tiny top-right timecode stamp
        painter.setFont(tcFont);
        painter.setPen(QColor(245, 244, 240, 170));
        painter.drawText(QRect(dst.right() - 100, dst.top() + 8, 90, 18),
                         Qt::AlignRight | Qt::AlignVCenter,
                         fmtTc(p.tsSec));

        // Cinema subtitle text (with crisp dark drop shadow)
        if (!p.subtitle.isEmpty()) {
            painter.setFont(subFont);
            const QRect textRect(dst.left() + 36, dst.bottom() - 78, dst.width() - 72, 66);
            painter.setPen(QColor(0, 0, 0, 215));
            painter.drawText(textRect.translated(0, 2), Qt::AlignHCenter | Qt::AlignBottom | Qt::TextWordWrap, p.subtitle);
            painter.setPen(QColor(QStringLiteral("#faf7ee")));
            painter.drawText(textRect, Qt::AlignHCenter | Qt::AlignBottom | Qt::TextWordWrap, p.subtitle);
        }

        curY += ph + gap;
    }

    // Footer: 5-color Oklab palette strip + archival signature
    const int footY = curY + 8;
    QStringList footerPalette = panels.first().palette;
    if (!footerPalette.isEmpty()) {
        const int swW = 34;
        const int swH = 16;
        for (int c = 0; c < footerPalette.size() && c < 5; ++c) {
            const QRect sr(margin + c * (swW + 6), footY + 12, swW, swH);
            painter.fillRect(sr, QColor(footerPalette[c]));
            painter.setPen(QColor(255, 255, 255, 42));
            painter.drawRect(sr);
        }
    }
    painter.setFont(monoFont);
    painter.setPen(QColor(QStringLiteral("#7a8294")));
    painter.drawText(QRect(margin, footY + 8, frameW, 24),
                     Qt::AlignRight | Qt::AlignVCenter,
                     QStringLiteral("CAPTURED BY LUMACINEMA · %1")
                         .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm"))));

    painter.end();

    QString outDir = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (outDir.isEmpty()) outDir = QDir::homePath();
    outDir += QStringLiteral("/LumaCinema");
    QDir().mkpath(outDir);

    QString safeTitle = displayTitle;
    safeTitle.replace(QRegularExpression(QStringLiteral("[^\\w\\p{Han}-]+")), QStringLiteral("_"));
    if (safeTitle.isEmpty()) safeTitle = QStringLiteral("Film");
    const QString outPath = outDir + QStringLiteral("/Scrapbook_%1_%2.png")
                                         .arg(safeTitle.left(32), QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")));

    if (out.save(outPath, "PNG")) {
        if (auto *cb = QGuiApplication::clipboard()) {
            cb->setImage(out);
        }
        emit toastMessage(QStringLiteral("已导出 %1 格高清台词长图并复制至剪贴板：%2").arg(panels.size()).arg(QFileInfo(outPath).fileName()), false);
        return outPath;
    }
    emit toastMessage(QStringLiteral("导出台词长图失败：无法写入目录 %1").arg(outDir), true);
    return QString();
}

void HubClient::saveScrapbookFrame(const QString &mediaPath,
                                   const QString &title,
                                   double timestampSec,
                                   const QString &imagePath,
                                   const QString &subtitleText) {
    Q_UNUSED(imagePath);
    captureScrapbookFrame(mediaPath, title, timestampSec, subtitleText, QString());
}

void HubClient::fetchSimilarColorFilms(const QString &mediaPath, const QString &hex, int limit) {
    const uint64_t seq = ++m_similarSeq;
    QVariantMap params;
    if (!mediaPath.trimmed().isEmpty()) params[QStringLiteral("path")] = mediaPath.trimmed();
    if (!hex.trimmed().isEmpty()) params[QStringLiteral("hex")] = hex.trimmed();
    params[QStringLiteral("limit")] = std::clamp(limit, 1, 16);
    callRpcAsync(QStringLiteral("library.similar_color"), params, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (seq != m_similarSeq) return;
        m_similarColorItems = ok ? res.value(QStringLiteral("items")).toList() : QVariantList{};
        emit similarColorChanged();
    });
}

void HubClient::clearSimilarColorFilms() {
    ++m_similarSeq;
    if (!m_similarColorItems.isEmpty()) {
        m_similarColorItems.clear();
        emit similarColorChanged();
    }
}

void HubClient::searchLibraryFts(const QString &query, int limit) {
    const uint64_t seq = ++m_searchSeq;
    const QString q = query.trimmed();
    if (q.isEmpty()) {
        if (!m_searchResults.isEmpty()) {
            m_searchResults.clear();
            emit searchResultsChanged();
        }
        return;
    }
    QVariantMap params;
    params[QStringLiteral("query")] = q;
    params[QStringLiteral("limit")] = std::clamp(limit, 1, 100);
    callRpcAsync(QStringLiteral("library.list"), params, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (seq != m_searchSeq) return;
        m_searchResults = ok ? res.value(QStringLiteral("items")).toList() : QVariantList{};
        emit searchResultsChanged();
    });
}

void HubClient::clearSearchResults() {
    ++m_searchSeq;
    if (!m_searchResults.isEmpty()) {
        m_searchResults.clear();
        emit searchResultsChanged();
    }
}

void HubClient::refreshCacheStats() {
    const uint64_t seq = ++m_cacheStatsSeq;
    callRpcAsync(QStringLiteral("cache.stats"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && seq == m_cacheStatsSeq && res.value(QStringLiteral("ok")).toBool()) {
            m_cacheStats = res;
            emit cacheStatsChanged();
        }
    });
}

void HubClient::clearCache(const QString &scope) {
    const QString sc = scope.trimmed().isEmpty() ? QStringLiteral("all") : scope.trimmed();
    callRpcAsync(QStringLiteral("cache.clear"), {{QStringLiteral("scope"), sc}}, 15000,
                 [this](bool ok, const QVariantMap &res) {
                     if (ok && res.value(QStringLiteral("ok")).toBool()) {
                         const double freedMb = res.value(QStringLiteral("freedBytes")).toDouble() / (1024.0 * 1024.0);
                         emit toastMessage(QStringLiteral("缓存已清理，释放 %1 MB").arg(freedMb, 0, 'f', 1), false);
                         refreshCacheStats();
                     } else {
                         emit toastMessage(QStringLiteral("清理缓存失败"), true);
                     }
                 });
}

} // namespace luma
