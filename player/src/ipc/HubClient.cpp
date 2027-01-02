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
#include <limits>

namespace luma {

namespace {
constexpr int kHistoryPageSize = 200;
}

HubClient::HubClient(QObject *parent)
    : QObject(parent),
      m_libraryModel(new MediaLibraryModel(this)),
      m_iptvModel(new IptvChannelModel(this)),
      m_playerIptvModel(new IptvChannelModel(this)),
      m_emitter(std::make_shared<SafeEmitter<HubClient>>(this)) {
    m_libraryModel->setServerOrdered(true);
    m_parsePool.setMaxThreadCount(1);
    bool thresholdOk = false;
    const qsizetype envThreshold = qEnvironmentVariable("LUMA_HUB_ASYNC_PARSE_THRESHOLD").trimmed().toLongLong(&thresholdOk);
    if (thresholdOk && envThreshold > 0) {
        m_asyncParseThresholdBytes = std::min<qsizetype>(envThreshold, 16 * 1024 * 1024);
    }
    m_iptvModel->setFetchCallbacks(
        [this]() { return m_iptvPager.hasMore && !m_iptvPager.loading; },
        [this]() { loadMoreIptv(); });
    m_playerIptvModel->setFetchCallbacks(
        [this]() { return m_playerIptvPager.hasMore && !m_playerIptvPager.loading; },
        [this]() { loadMorePlayerIptv(); });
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
    m_thumbPollTimer->setInterval(m_thumbPollBaseIntervalMs);
    connect(m_thumbPollTimer, &QTimer::timeout, this, &HubClient::pollThumbStatus);

    // Coalesce back-to-back sortBy/sortAsc changes within the same event turn into a single RPC (P2-02)
    m_sortRefreshTimer = new QTimer(this);
    m_sortRefreshTimer->setSingleShot(true);
    m_sortRefreshTimer->setInterval(0);
    connect(m_sortRefreshTimer, &QTimer::timeout, this, [this]() {
        if (!m_connected) return;
        refreshCurrentLibrary();
    });

    m_iptvImportEpgTimer = new QTimer(this);
    m_iptvImportEpgTimer->setSingleShot(true);
    m_iptvImportEpgTimer->setInterval(3000);
    connect(m_iptvImportEpgTimer, &QTimer::timeout, this, [this]() {
        if (m_iptvRequest.isCurrent(m_iptvImportEpgSeq)) {
            refreshIptv(m_iptvPager.group, m_iptvPager.query);
        }
    });

    m_reconnectTimer = new QTimer(this);
    m_reconnectTimer->setSingleShot(true);
    connect(m_reconnectTimer, &QTimer::timeout, this, [this]() {
        if (m_connState != ConnState::Ready) {
            ping();
        }
    });

    m_watchdogTimer = new QTimer(this);
    m_watchdogTimer->setInterval(m_watchdogIntervalMs);
    connect(m_watchdogTimer, &QTimer::timeout, this, [this]() {
        if (m_connState == ConnState::Ready && !m_pingInFlight) {
            sendPing(true);
        }
    });

    m_progressRetryTimer = new QTimer(this);
    m_progressRetryTimer->setInterval(500);
    connect(m_progressRetryTimer, &QTimer::timeout, this, [this]() {
        dispatchDirtyProgress();
    });

    // Server-side sort order must reset the cursor window so every page is drawn from the same ordering.
    connect(m_libraryModel, &MediaLibraryModel::sortChanged, this, [this]() {
        if (!m_connected) return;
        if (m_sortRefreshTimer) {
            m_sortRefreshTimer->start();
        } else {
            refreshCurrentLibrary();
        }
    });
}

HubClient::~HubClient() {
    m_connectionEpoch.fetch_add(1, std::memory_order_acq_rel);
    m_emitter->invalidate();
    m_parsePool.clear();
    m_parsePool.waitForDone();
    m_responseQueue.clear();
    if (m_reconnectTimer) m_reconnectTimer->stop();
    if (m_watchdogTimer) m_watchdogTimer->stop();
    if (m_progressRetryTimer) m_progressRetryTimer->stop();
    if (m_thumbPollTimer) m_thumbPollTimer->stop();
    if (m_sortRefreshTimer) m_sortRefreshTimer->stop();
    if (m_iptvImportEpgTimer) m_iptvImportEpgTimer->stop();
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
    if (m_watchdogTimer) m_watchdogTimer->stop();
    m_reconnectBackoffMs = 1000;
    m_pingInFlight = false;
    m_connState = ConnState::Disconnected;
    if (m_sock) {
        m_sock->disconnect(this);
        m_sock->abort();
        m_sock->deleteLater();
        m_sock = nullptr;
    }
    m_readBuf.clear();
    m_discardingOversizedLine = false;
    failAllPending();
    setConnectedState(false);
}

void HubClient::setWatchdogIntervalForTest(int intervalMs) {
    m_watchdogIntervalMs = std::max(50, intervalMs);
    if (m_watchdogTimer) {
        m_watchdogTimer->setInterval(m_watchdogIntervalMs);
    }
}

void HubClient::setPingTimeoutForTest(int timeoutMs) {
    m_pingTimeoutMs = std::max(50, timeoutMs);
}

bool HubClient::isWatchdogTimerActiveForTest() const {
    return m_watchdogTimer && m_watchdogTimer->isActive();
}

bool HubClient::isThumbPollTimerActiveForTest() const {
    return m_thumbPollTimer && m_thumbPollTimer->isActive();
}

void HubClient::setBackgroundIdle(bool idle) {
    if (m_backgroundIdle == idle) {
        return;
    }
    m_backgroundIdle = idle;
    if (m_backgroundIdle) {
        if (m_watchdogTimer) {
            m_watchdogTimer->stop();
        }
        if (m_thumbPollTimer) {
            m_thumbPollTimer->stop();
        }
        evictAllSecondaryCaches();
    } else if (m_connState == ConnState::Ready) {
        if (m_watchdogTimer) {
            m_watchdogTimer->start(m_watchdogIntervalMs);
        }
        if (!m_pingInFlight) {
            sendPing(true);
        }
        if (m_pendingThumbs > 0) {
            m_thumbPollFailures = 0;
            m_thumbPollResumeOnReconnect = false;
            if (m_thumbPollTimer) {
                m_thumbPollTimer->setInterval(m_thumbPollBaseIntervalMs);
                if (!m_thumbPollTimer->isActive()) {
                    m_thumbPollTimer->start();
                }
            }
            pollThumbStatus();
        }
    }
}

void HubClient::setAsyncParseThresholdForTest(qsizetype bytes) {
    m_asyncParseThresholdBytes = std::max<qsizetype>(1, bytes);
}

void HubClient::bumpLibraryRevision() {
    ++m_libraryRevision;
    emit libraryRevisionChanged();
}

QVariantMap HubClient::lookupLibraryItem(const QString &path) const {
    const QString cleanPath = path.trimmed();
    if (cleanPath.isEmpty()) return {};
    if (m_libraryModel) {
        const QVariantMap item = m_libraryModel->rawItemByPath(cleanPath);
        if (!item.isEmpty()) return item;
    }
    const auto catIt = m_catalogPathIndex.constFind(cleanPath);
    if (catIt != m_catalogPathIndex.constEnd()) {
        const int idx = catIt.value();
        if (idx >= 0 && idx < m_catalogProjection.size()) {
            return m_catalogProjection[idx].toVariantMap();
        }
    }
    for (const QVariant &v : m_historyItems) {
        const QVariantMap item = v.toMap();
        if (item.value(QStringLiteral("path")).toString() == cleanPath) {
            return item;
        }
    }
    for (const QVariant &v : m_favoriteItems) {
        const QVariantMap item = v.toMap();
        if (item.value(QStringLiteral("path")).toString() == cleanPath) {
            return item;
        }
    }
    return {};
}

void HubClient::evictRouteCache(const QString &route) {
    const QString r = route.trimmed().toLower();
    if (r == QStringLiteral("history")) {
        m_historyRequest.invalidate();
        const bool hadData = !m_historyItems.isEmpty() || m_historyTotal != 0
                             || m_historyHasMore || m_historyLoading || !m_historyNextCursor.isEmpty();
        if (hadData) {
            m_historyItems.clear();
            m_historyTotal = 0;
            m_historyHasMore = false;
            m_historyLoading = false;
            m_historyNextCursor.clear();
            emit historyChanged();
        }
    } else if (r == QStringLiteral("favorites")) {
        m_favoritesRequest.invalidate();
        if (!m_favoriteItems.isEmpty()) {
            m_favoriteItems.clear();
            emit favoritesChanged();
        }
    } else if (r == QStringLiteral("tickets")) {
        m_ticketsRequest.invalidate();
        m_scrapbookRequest.invalidate();
        m_dialogueCuesRequest.invalidate();
        if (!m_tickets.isEmpty()) {
            m_tickets.clear();
            emit ticketsChanged();
        }
        if (!m_scrapbookFrames.isEmpty()) {
            m_scrapbookFrames.clear();
            emit scrapbookChanged();
        }
        if (!m_activeDialogueCues.isEmpty()) {
            m_activeDialogueCues.clear();
            emit activeDialogueCuesChanged();
        }
    } else if (r == QStringLiteral("search")) {
        clearSearchResults();
        clearDialogueHits();
    } else if (r == QStringLiteral("player")) {
        m_dialogueCuesRequest.invalidate();
        if (!m_activeDialogueCues.isEmpty()) {
            m_activeDialogueCues.clear();
            emit activeDialogueCuesChanged();
        }
        clearSearchResults();
        clearDialogueHits();
    }
}

void HubClient::evictAllSecondaryCaches() {
    evictRouteCache(QStringLiteral("history"));
    evictRouteCache(QStringLiteral("favorites"));
    evictRouteCache(QStringLiteral("tickets"));
    evictRouteCache(QStringLiteral("search"));
    evictRouteCache(QStringLiteral("player"));
}

void HubClient::setThumbPollIntervalForTest(int intervalMs) {
    m_thumbPollBaseIntervalMs = std::max(20, intervalMs);
    if (m_thumbPollTimer) {
        m_thumbPollTimer->setInterval(m_thumbPollBaseIntervalMs);
    }
}

void HubClient::flushPending(int maxWaitMs) {
    if (!m_sock) return;
    dispatchDirtyProgress();
    flushPendingWrites();
    const int budgetMs = std::clamp(maxWaitMs, 50, 1500);
    QElapsedTimer waitTimer;
    waitTimer.start();
    while (m_sock && m_sock->state() == QLocalSocket::ConnectedState
           && (!m_dirtyProgress.isEmpty() || m_sock->bytesToWrite() > 0)
           && waitTimer.elapsed() < budgetMs) {
        if (m_sock->bytesToWrite() > 0) {
            m_sock->waitForBytesWritten(50);
        }
        if (!m_dirtyProgress.isEmpty()) {
            m_sock->waitForReadyRead(50);
            QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 50);
        }
    }
}

void HubClient::scheduleReconnect(int overrideDelayMs) {
    if (!m_reconnectTimer || m_connState == ConnState::Ready || m_reconnectTimer->isActive()) return;
    const int delay = (overrideDelayMs >= 0) ? overrideDelayMs : m_reconnectBackoffMs;
    m_reconnectTimer->start(delay);
    if (overrideDelayMs < 0) {
        m_reconnectBackoffMs = std::min(15000, m_reconnectBackoffMs * 2);
    }
}

void HubClient::abortSocketAndReconnect(int overrideDelayMs) {
    if (m_watchdogTimer) m_watchdogTimer->stop();
    m_connState = ConnState::Disconnected;
    m_pingInFlight = false;
    setConnectedState(false);
    if (m_sock && m_sock->state() != QLocalSocket::UnconnectedState) {
        m_abortingSocket = true;
        m_sock->abort();
        m_abortingSocket = false;
    }
    m_readBuf.clear();
    m_discardingOversizedLine = false;
    failAllPending();
    scheduleReconnect(overrideDelayMs);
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
    if (m_reconnectTimer) m_reconnectTimer->stop();
    // Three-state handshake (P1-04): stay in TransportConnecting until application-level
    // hub.ping succeeds — never optimistically mark connected=true before verifying RPC health!
    m_connState = ConnState::TransportConnecting;
    if (m_statusMessage != QStringLiteral("正在连接 luma-hub…")) {
        m_statusMessage = QStringLiteral("正在连接 luma-hub…");
        emit statusChanged();
    }
    flushPendingWrites();
    if (reconnected && !m_pingInFlight) {
        sendPing(false);
    }
}

void HubClient::failOversizedRequestFromPrefix(const QByteArray &prefix) {
    static const QRegularExpression idRe(QStringLiteral(R"("id"\s*:\s*(\d+))"));
    const QString sample = QString::fromUtf8(prefix.left(4096));
    const auto match = idRe.match(sample);
    if (!match.hasMatch()) return;
    const int reqId = match.captured(1).toInt();
    if (reqId <= 0) return;
    auto it = m_pending.find(reqId);
    if (it == m_pending.end()) return;
    PendingRpc entry = std::move(*it);
    m_pending.erase(it);
    if (entry.timer) {
        entry.timer->stop();
        entry.timer->deleteLater();
    }
    if (entry.cb) {
        entry.cb(false, {{QStringLiteral("error"), QStringLiteral("Response exceeded 16 MiB limit")}});
    }
}

namespace {
// Lightweight pre-parse JSON-RPC top-level "id" extractor (P2-02):
// Allows dropping superseded large responses BEFORE QJsonDocument::fromJson() / toVariantMap()!
int extractFastJsonRpcId(const QByteArray &line) {
    auto scanSlice = [](const QByteArray &slice) -> int {
        int pos = 0;
        while ((pos = slice.indexOf("\"id\"", pos)) >= 0) {
            // Confirm it's a JSON key followed by ':' and a positive integer (not inside a deeper field)
            int i = pos + 4;
            while (i < slice.size() && (slice[i] == ' ' || slice[i] == '\t')) ++i;
            if (i < slice.size() && slice[i] == ':') {
                ++i;
                while (i < slice.size() && (slice[i] == ' ' || slice[i] == '\t')) ++i;
                int val = 0;
                int digits = 0;
                while (i < slice.size() && slice[i] >= '0' && slice[i] <= '9') {
                    const int digit = slice[i] - '0';
                    if (val > (std::numeric_limits<int>::max() - digit) / 10) return 0;
                    val = val * 10 + digit;
                    ++digits;
                    ++i;
                }
                if (digits > 0 && val > 0 && (i == slice.size() || slice[i] == ',' || slice[i] == '}' || slice[i] == ' ')) {
                    return val;
                }
            }
            pos += 4;
        }
        return 0;
    };
    // Hub always emits {"jsonrpc":"2.0","id":N,"result":{...}}, so top-level id sits in the first 96 bytes
    // before "result". Restrict prefix scan to bytes preceding "\"result\"" / "\"error\"" so nested item ids
    // can NEVER masquerade as the top-level JSON-RPC id!
    const int resPos = line.indexOf("\"result\"");
    const int errPos = line.indexOf("\"error\"");
    int headerEnd = std::min(static_cast<int>(line.size()), 128);
    if (resPos >= 0) headerEnd = std::min(headerEnd, resPos);
    if (errPos >= 0) headerEnd = std::min(headerEnd, errPos);
    if (headerEnd > 0) {
        const int id = scanSlice(line.left(headerEnd));
        if (id > 0) return id;
    }
    return 0;
}
struct ParsedJsonRpcLine {
    bool valid = false;
    int reqId = 0;
    bool ok = false;
    QVariantMap result;
};

ParsedJsonRpcLine parseJsonRpcLine(const QByteArray &line) {
    ParsedJsonRpcLine out;
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return out;
    }
    const QJsonObject obj = doc.object();
    const int reqId = obj.value(QStringLiteral("id")).toInt(0);
    if (reqId == 0) {
        return out;
    }
    const bool transportOk = !obj.contains(QStringLiteral("error"));
    QVariantMap result;
    if (transportOk) {
        result = obj.value(QStringLiteral("result")).toObject().toVariantMap();
    } else {
        const QJsonObject error = obj.value(QStringLiteral("error")).toObject();
        result.insert(QStringLiteral("rpcErrorCode"), error.value(QStringLiteral("code")).toVariant());
        result.insert(QStringLiteral("error"), error.value(QStringLiteral("message")).toString());
    }
    // JSON-RPC transport success is not business success: many hub methods return
    // {"ok":false,"error":...} in `result`. Treat that as a failed operation so no
    // caller shows a success toast or mutates local state on a rejected request.
    bool ok = transportOk;
    if (ok && result.contains(QStringLiteral("ok")) && !result.value(QStringLiteral("ok")).toBool()) {
        ok = false;
    }
    out.valid = true;
    out.reqId = reqId;
    out.ok = ok;
    out.result = std::move(result);
    return out;
}
} // namespace

void HubClient::drainResponseQueue() {
    const uint64_t epoch = m_connectionEpoch.load(std::memory_order_acquire);
    bool receivedAnyResponse = false;

    while (!m_responseQueue.empty()) {
        const auto &front = m_responseQueue.front();
        const int st = front->status.load(std::memory_order_acquire);
        if (st == ResponseSlot::Pending) {
            break;
        }
        std::shared_ptr<ResponseSlot> slot = std::move(m_responseQueue.front());
        m_responseQueue.pop_front();

        if (slot->epoch != epoch) {
            continue;
        }
        if (st == ResponseSlot::DroppedStale) {
            receivedAnyResponse = true;
            continue;
        }
        if (!slot->parsedValid) {
            continue;
        }

        PendingRpc entry;
        if (slot->hasEntry) {
            entry = std::move(slot->entry);
        } else {
            auto it = m_pending.find(slot->parsedReqId);
            if (it == m_pending.end()) {
                continue;
            }
            entry = std::move(*it);
            m_pending.erase(it);
            if (entry.timer) {
                entry.timer->stop();
                entry.timer->deleteLater();
                entry.timer = nullptr;
            }
        }

        receivedAnyResponse = true;
        if (entry.isStale && entry.isStale()) {
            ++m_staleDroppedPreParseCount;
            continue;
        }

        if (slot->promoteReady && m_connState == ConnState::TransportConnecting && !m_pingInFlight) {
            m_connState = ConnState::Ready;
            setConnectedState(true);
        }
        if (entry.cb) {
            entry.cb(slot->ok, slot->result);
        }
        if (m_connectionEpoch.load(std::memory_order_acquire) != epoch) {
            return;
        }
    }

    if (receivedAnyResponse && m_connState == ConnState::Ready && m_watchdogTimer) {
        if (m_backgroundIdle) {
            m_watchdogTimer->stop();
        } else {
            m_watchdogTimer->start(m_watchdogIntervalMs);
        }
    }
}

void HubClient::onSocketReadyRead() {
    if (!m_sock) return;
    constexpr qsizetype kMaxHubReadBufBytes = 16 * 1024 * 1024; // 16 MiB single-line cap (P1-11)
    if (m_discardingOversizedLine) {
        const QByteArray chunk = m_sock->readAll();
        const qsizetype nl = chunk.indexOf('\n');
        if (nl < 0) {
            return;
        }
        m_discardingOversizedLine = false;
        m_readBuf = chunk.mid(nl + 1);
    } else {
        m_readBuf.append(m_sock->readAll());
    }

    // Drain any already-settled leading slots (e.g. worker-dropped stale responses) before scanning.
    if (!m_responseQueue.empty()) {
        drainResponseQueue();
    }

    // P3-06: O(n) read-cursor scan + single post-loop compaction eliminates O(n^2) per-line
    // remove(0, nl + 1) memmoves and avoids .left()/.trimmed() heap copies. Callbacks are
    // dispatched in FIFO order AFTER compacting m_readBuf so re-entrant handlers stay safe.
    struct CompletedRpc {
        Callback cb;
        bool ok = false;
        QVariantMap result;
        bool promoteReady = false;
    };
    QVector<CompletedRpc> readyCallbacks;
    bool receivedRpcResponse = false;
    bool enqueuedOrderedSlot = false;
    const uint64_t currentEpoch = m_connectionEpoch.load(std::memory_order_acquire);

    auto markPendingWakeOnDrop = [this]() {
        for (const auto &pendingSlot : m_responseQueue) {
            if (pendingSlot->status.load(std::memory_order_acquire) == ResponseSlot::Pending) {
                pendingSlot->wakeOnDrop.store(true, std::memory_order_seq_cst);
            }
        }
    };

    qsizetype readPos = 0;
    while (readPos < m_readBuf.size()) {
        const qsizetype nl = m_readBuf.indexOf('\n', readPos);
        if (nl < 0) {
            const qsizetype remaining = m_readBuf.size() - readPos;
            if (remaining > kMaxHubReadBufBytes) {
                // Drain ONLY the oversized line without aborting the shared socket!
                const QByteArray prefix = m_readBuf.mid(readPos, std::min<qsizetype>(remaining, 4096));
                m_readBuf.clear();
                readPos = 0;
                m_discardingOversizedLine = true;
                failOversizedRequestFromPrefix(prefix);
            }
            break;
        }
        const qsizetype rawLen = nl - readPos;
        if (rawLen > kMaxHubReadBufBytes) {
            const QByteArray prefix = m_readBuf.mid(readPos, 4096);
            readPos = nl + 1;
            failOversizedRequestFromPrefix(prefix);
            if (m_readBuf.isEmpty()) {
                readPos = 0;
                break;
            }
            continue;
        }

        qsizetype lineStart = readPos;
        qsizetype lineEnd = nl;
        while (lineStart < lineEnd
               && (m_readBuf[lineStart] == ' ' || m_readBuf[lineStart] == '\t' || m_readBuf[lineStart] == '\r')) {
            ++lineStart;
        }
        while (lineEnd > lineStart
               && (m_readBuf[lineEnd - 1] == ' ' || m_readBuf[lineEnd - 1] == '\t' || m_readBuf[lineEnd - 1] == '\r')) {
            --lineEnd;
        }
        readPos = nl + 1;
        if (lineStart >= lineEnd) continue;

        // Zero-copy view into m_readBuf (safe: m_readBuf is not mutated until after the loop).
        const QByteArray lineView = QByteArray::fromRawData(m_readBuf.constData() + lineStart, lineEnd - lineStart);

        // Pre-parse stale drop (P2-02): skip full QJsonDocument::fromJson + QVariantMap conversion
        // when the matching pending RPC has already been superseded by a newer generation!
        const int fastId = extractFastJsonRpcId(lineView);
        if (fastId > 0) {
            auto fastIt = m_pending.find(fastId);
            if (fastIt == m_pending.end()) {
                ++m_staleDroppedPreParseCount;
                continue;
            }
            if (fastIt->isStale && fastIt->isStale()) {
                PendingRpc stale = std::move(*fastIt);
                m_pending.erase(fastIt);
                if (stale.timer) {
                    stale.timer->stop();
                    stale.timer->deleteLater();
                }
                receivedRpcResponse = true;
                ++m_staleDroppedPreParseCount;
                continue;
            }
        }

        const bool shouldOffload = (lineView.size() >= m_asyncParseThresholdBytes);
        if (shouldOffload) {
            QByteArray lineCopy(lineView.constData(), lineView.size());
            auto slot = std::make_shared<ResponseSlot>();
            slot->epoch = currentEpoch;
            std::function<bool()> isStaleFn;
            if (fastId > 0) {
                auto it = m_pending.find(fastId);
                if (it != m_pending.end()) {
                    PendingRpc entry = std::move(*it);
                    m_pending.erase(it);
                    if (entry.timer) {
                        entry.timer->stop();
                        entry.timer->deleteLater();
                        entry.timer = nullptr;
                    }
                    isStaleFn = entry.isStale;
                    slot->entry = std::move(entry);
                    slot->hasEntry = true;
                }
            }
            markPendingWakeOnDrop();
            m_responseQueue.push_back(slot);
            enqueuedOrderedSlot = true;

            m_parsePool.start([this,
                               emitter = m_emitter,
                               slot = std::move(slot),
                               lineCopy = std::move(lineCopy),
                               isStaleFn = std::move(isStaleFn),
                               currentEpoch]() {
                if (m_connectionEpoch.load(std::memory_order_acquire) != currentEpoch) {
                    return;
                }
                if (isStaleFn && isStaleFn()) {
                    m_workerStaleDroppedCount.fetch_add(1, std::memory_order_acq_rel);
                    slot->status.store(ResponseSlot::DroppedStale, std::memory_order_seq_cst);
                    if (slot->wakeOnDrop.load(std::memory_order_seq_cst)) {
                        emitter->post([currentEpoch](HubClient *self) {
                            if (self->m_connectionEpoch.load(std::memory_order_acquire) == currentEpoch) {
                                self->drainResponseQueue();
                            }
                        });
                    }
                    return;
                }

                ParsedJsonRpcLine parsed = parseJsonRpcLine(lineCopy);
                if (m_connectionEpoch.load(std::memory_order_acquire) != currentEpoch) {
                    return;
                }
                if (isStaleFn && isStaleFn()) {
                    m_workerStaleDroppedCount.fetch_add(1, std::memory_order_acq_rel);
                    slot->status.store(ResponseSlot::DroppedStale, std::memory_order_seq_cst);
                    if (slot->wakeOnDrop.load(std::memory_order_seq_cst)) {
                        emitter->post([currentEpoch](HubClient *self) {
                            if (self->m_connectionEpoch.load(std::memory_order_acquire) == currentEpoch) {
                                self->drainResponseQueue();
                            }
                        });
                    }
                    return;
                }

                slot->parsedValid = parsed.valid;
                slot->parsedReqId = parsed.reqId;
                slot->ok = parsed.ok;
                slot->result = std::move(parsed.result);
                slot->promoteReady = parsed.ok;
                m_workerParsedCount.fetch_add(1, std::memory_order_acq_rel);
                slot->status.store(ResponseSlot::Ready, std::memory_order_seq_cst);
                emitter->post([currentEpoch](HubClient *self) {
                    if (self->m_connectionEpoch.load(std::memory_order_acquire) == currentEpoch) {
                        self->drainResponseQueue();
                    }
                });
            });
            continue;
        }

        ParsedJsonRpcLine parsed = parseJsonRpcLine(lineView);
        if (!parsed.valid) continue;

        auto it = m_pending.find(parsed.reqId);
        if (it == m_pending.end()) continue;
        PendingRpc entry = std::move(*it);
        m_pending.erase(it);
        if (entry.timer) {
            entry.timer->stop();
            entry.timer->deleteLater();
            entry.timer = nullptr;
        }
        receivedRpcResponse = true;
        if (entry.isStale && entry.isStale()) {
            ++m_staleDroppedPreParseCount;
            continue;
        }

        if (!m_responseQueue.empty()) {
            auto slot = std::make_shared<ResponseSlot>();
            slot->epoch = currentEpoch;
            slot->hasEntry = true;
            slot->entry = std::move(entry);
            slot->parsedValid = true;
            slot->parsedReqId = parsed.reqId;
            slot->ok = parsed.ok;
            slot->result = std::move(parsed.result);
            slot->promoteReady = parsed.ok;
            slot->status.store(ResponseSlot::Ready, std::memory_order_release);
            markPendingWakeOnDrop();
            m_responseQueue.push_back(std::move(slot));
            enqueuedOrderedSlot = true;
            continue;
        }

        readyCallbacks.push_back(CompletedRpc{
            std::move(entry.cb),
            parsed.ok,
            std::move(parsed.result),
            parsed.ok,
        });
    }

    if (readPos > 0) {
        if (readPos >= m_readBuf.size()) {
            m_readBuf.clear();
        } else {
            m_readBuf.remove(0, readPos);
        }
    }

    for (auto &done : readyCallbacks) {
        // Promote TransportConnecting -> Ready when a direct RPC succeeds outside an active probe ping
        if (done.promoteReady && m_connState == ConnState::TransportConnecting && !m_pingInFlight) {
            m_connState = ConnState::Ready;
            setConnectedState(true);
        }
        if (done.cb) {
            done.cb(done.ok, done.result);
        }
        if (m_connectionEpoch.load(std::memory_order_acquire) != currentEpoch) {
            return;
        }
    }

    if (enqueuedOrderedSlot && !m_responseQueue.empty()) {
        drainResponseQueue();
    }

    // Active hub traffic proves liveness: reset the watchdog countdown so we avoid redundant hub.ping wakeups.
    if (receivedRpcResponse && m_connState == ConnState::Ready && m_watchdogTimer) {
        if (m_backgroundIdle) {
            m_watchdogTimer->stop();
        } else {
            m_watchdogTimer->start(m_watchdogIntervalMs);
        }
    }
}

void HubClient::failAllPending() {
    m_connectionEpoch.fetch_add(1, std::memory_order_acq_rel);
    m_parsePool.clear();
    auto queuedCopy = std::move(m_responseQueue);
    m_responseQueue.clear();
    auto pendingCopy = std::move(m_pending);
    m_pending.clear();
    m_writeQueue.clear();
    for (auto &slot : queuedCopy) {
        if (!slot || !slot->hasEntry) continue;
        if (slot->status.load(std::memory_order_acquire) == ResponseSlot::DroppedStale) continue;
        if (slot->entry.cb) {
            slot->entry.cb(false, {});
        }
    }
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
    if (m_abortingSocket) return;
    if (m_watchdogTimer) m_watchdogTimer->stop();
    m_connState = ConnState::Disconnected;
    m_pingInFlight = false;
    m_readBuf.clear();
    m_discardingOversizedLine = false;
    setConnectedState(false);
    failAllPending();
    scheduleReconnect();
}

void HubClient::callRpcRawForTest(const QString &method, const QVariantMap &params, int timeoutMs, Callback cb) {
    callRpcAsync(method, params, timeoutMs, std::move(cb));
}

void HubClient::callRpcAsync(const QString &method,
                             const QVariantMap &params,
                             int timeoutMs,
                             Callback cb,
                             std::function<bool()> isStale) {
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
    entry.isStale = std::move(isStale);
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
    m_thumbPollFailures = 0;
    m_thumbPollResumeOnReconnect = false;
    emit thumbStatusChanged();
    if (initialPending > 0 && !m_backgroundIdle) {
        m_thumbPollTimer->setInterval(m_thumbPollBaseIntervalMs);
        if (!m_thumbPollTimer->isActive()) {
            m_thumbPollTimer->start();
        }
    } else {
        m_thumbPollTimer->stop();
    }
}

void HubClient::refreshLoadedLibraryArtwork() {
    if (!m_libraryModel || m_libraryModel->rawCount() == 0) {
        refreshCurrentLibrary();
        return;
    }
    const QVariantList paths = m_libraryModel->rawPaths();
    if (paths.isEmpty()) return;

    const uint64_t expectedGen = m_libRequest.token();
    callRpcAsync(
        QStringLiteral("library.artwork_by_paths"),
        {{QStringLiteral("paths"), paths}},
        8000,
        [this, expectedGen](bool ok, const QVariantMap &res) {
            if (!ok || !m_libRequest.isCurrent(expectedGen)) return;
            const QVariantList patches = res.value(QStringLiteral("items")).toList();
            if (patches.isEmpty()) return;

            const int rowsUpdated = m_libraryModel ? m_libraryModel->patchArtworkBatch(patches) : 0;
            if (rowsUpdated > 0) {
                bumpLibraryRevision();
                emit libraryChanged();
            }
        },
        [this, expectedGen]() { return !m_libRequest.isCurrent(expectedGen); });
}

void HubClient::pollThumbStatus() {
    if (m_backgroundIdle) {
        if (m_thumbPollTimer) {
            m_thumbPollTimer->stop();
        }
        return;
    }
    callRpcAsync(QStringLiteral("library.thumb_status"), {}, 3000, [this](bool ok, const QVariantMap &res) {
        if (!ok) {
            // Bounded backoff retry (P2-01): NEVER stop permanently on a single transient timeout
            // leaving m_pendingThumbs stuck non-zero!
            ++m_thumbPollFailures;
            if (m_thumbPollFailures >= 5) {
                m_thumbPollTimer->stop();
                m_thumbPollResumeOnReconnect = true;
            } else if (!m_backgroundIdle) {
                const int backoff = std::min(10000, m_thumbPollBaseIntervalMs * (1 << std::min(m_thumbPollFailures, 4)));
                m_thumbPollTimer->setInterval(backoff);
                if (!m_thumbPollTimer->isActive()) {
                    m_thumbPollTimer->start();
                }
            }
            return;
        }
        m_thumbPollFailures = 0;
        m_thumbPollResumeOnReconnect = false;
        if (m_thumbPollTimer->interval() != m_thumbPollBaseIntervalMs) {
            m_thumbPollTimer->setInterval(m_thumbPollBaseIntervalMs);
        }
        const int pending = res.value(QStringLiteral("pending")).toInt();
        m_pendingThumbs = pending;
        emit thumbStatusChanged();

        // P2-01: Patch artwork IN-PLACE on loaded rows when thumbnail queue drains!
        // Never call refreshCurrentLibrary() here, which would discard pages 2..N and collapse scroll!
        if (pending == 0) {
            m_thumbPollTimer->stop();
            refreshLoadedLibraryArtwork();
        }
    });
}

void HubClient::ping() {
    sendPing(false);
}

void HubClient::sendPing(bool isWatchdog) {
    if (m_pingInFlight) return;
    m_pingInFlight = true;
    callRpcAsync(QStringLiteral("hub.ping"), {}, m_pingTimeoutMs, [this, isWatchdog](bool ok, const QVariantMap &res) {
        m_pingInFlight = false;
        if (ok) {
            const bool wasReady = (m_connState == ConnState::Ready);
            m_connState = ConnState::Ready;
            m_reconnectBackoffMs = 1000;
            if (m_reconnectTimer) m_reconnectTimer->stop();
            setConnectedState(true);
            m_statusMessage = QStringLiteral("luma-hub %1 · %2 部影片")
                                  .arg(res.value(QStringLiteral("version")).toString(),
                                       QString::number(res.value(QStringLiteral("itemCount")).toInt()));
            emit statusChanged();
            if (m_watchdogTimer) {
                if (m_backgroundIdle) {
                    m_watchdogTimer->stop();
                } else {
                    m_watchdogTimer->start(m_watchdogIntervalMs);
                }
            }
            const int pending = res.value(QStringLiteral("pendingThumbs")).toInt();
            if (pending > 0) {
                startThumbPolling(pending);
            } else if (m_pendingThumbs > 0 || m_thumbPollResumeOnReconnect) {
                m_pendingThumbs = 0;
                m_thumbPollFailures = 0;
                m_thumbPollResumeOnReconnect = false;
                if (m_thumbPollTimer) m_thumbPollTimer->stop();
                emit thumbStatusChanged();
                refreshLoadedLibraryArtwork();
            }
            // Flush any offline/failed checkpoints immediately upon entering Ready
            dispatchDirtyProgress();
            // Refresh full home state on initial connect, reconnect, or explicit manual ping()
            if (!isWatchdog || !wasReady) {
                refreshAll();
            }
        } else {
            // Application-level probe or watchdog ping failed/timed out (P1-04):
            // NEVER stay in a zombie connected=true state — abort socket & schedule fast retry!
            abortSocketAndReconnect(1000);
        }
    });
}

void HubClient::refreshAll() {
    // Startup lazy loading (P1-11): fetch only what the initial home view needs.
    // Favorites, scrapbook, remote sources, IPTV, cache stats, and folder
    // browser load on demand when the user navigates to those routes via syncRouteData().
    refreshSettings();
    refreshCurrentLibrary();
    refreshFolders();
    refreshHistory(m_lastHistQuery, m_lastHistStatus);
    refreshTickets();
}

bool HubClient::patchHistoryProgressInPlace(const QString &path,
                                            const QString &title,
                                            double resumeSec,
                                            double durationSec,
                                            int sourceId,
                                            bool completed,
                                            bool emitSignal) {
    const bool finished = completed;
    const bool nearEof = (durationSec > 1.0 && resumeSec >= durationSec * 0.99 && (durationSec - resumeSec) <= 1.0);
    const double storedPos = (finished || nearEof) ? 0.0 : std::max(0.0, resumeSec);
    const double prog = (durationSec > 1.0) ? std::clamp(storedPos / durationSec, 0.0, 1.0) : 0.0;
    const QString nowStr = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));

    int foundIdx = -1;
    for (int i = 0; i < m_historyItems.size(); ++i) {
        if (m_historyItems[i].toMap().value(QStringLiteral("path")).toString() == path) {
            foundIdx = i;
            break;
        }
    }

    if (foundIdx >= 0) {
        QVariantMap item = m_historyItems[foundIdx].toMap();
        item[QStringLiteral("resumeSec")] = storedPos;
        if (durationSec > 1.0) item[QStringLiteral("durationSec")] = durationSec;
        item[QStringLiteral("progress")] = prog;
        item[QStringLiteral("lastPlayedAt")] = nowStr;
        if (finished) item[QStringLiteral("isWatched")] = true;
        if (sourceId > 0) item[QStringLiteral("sourceId")] = sourceId;
        if (!title.isEmpty() && item.value(QStringLiteral("title")).toString().isEmpty()) {
            item[QStringLiteral("title")] = title;
        }
        const bool matchesStatus = (m_lastHistStatus == QStringLiteral("all"))
                                   || (m_lastHistStatus == QStringLiteral("watching") && !item.value(QStringLiteral("isWatched")).toBool())
                                   || (m_lastHistStatus == QStringLiteral("finished") && item.value(QStringLiteral("isWatched")).toBool());
        if (!matchesStatus) {
            m_historyItems.removeAt(foundIdx);
            m_historyTotal = std::max(0, m_historyTotal - 1);
            emit historyChanged();
            return false;
        }
        if (foundIdx == 0) {
            m_historyItems[0] = item;
        } else {
            m_historyItems.removeAt(foundIdx);
            m_historyItems.prepend(item);
        }
        if (emitSignal) {
            emit progressPatched(path, resumeSec, durationSec, completed);
        }
        return true;
    }

    // Only prepend a newly played entry when the active history filter matches it
    if (!m_lastHistQuery.isEmpty()) return false;
    if (m_lastHistStatus == QStringLiteral("watching") && finished) return false;
    if (m_lastHistStatus == QStringLiteral("finished") && !finished) return false;

    QVariantMap item = m_libraryModel ? m_libraryModel->rawItemByPath(path) : QVariantMap{};
    item[QStringLiteral("path")] = path;
    if (!title.isEmpty()) item[QStringLiteral("title")] = title;
    else if (item.value(QStringLiteral("title")).toString().isEmpty()) {
        item[QStringLiteral("title")] = QFileInfo(path).completeBaseName();
    }
    item[QStringLiteral("resumeSec")] = storedPos;
    item[QStringLiteral("durationSec")] = durationSec;
    item[QStringLiteral("progress")] = prog;
    item[QStringLiteral("isWatched")] = finished;
    item[QStringLiteral("lastPlayedAt")] = nowStr;
    item[QStringLiteral("sourceId")] = sourceId;
    m_historyItems.prepend(item);
    ++m_historyTotal;
    emit historyChanged();
    return false;
}

void HubClient::saveProgress(const QString &path, const QString &title, double position, double duration, int sourceId, bool completed) {
    const QString cleanPath = UrlSanitizer::redact(path);
    if (cleanPath.isEmpty() || duration <= 1.0) return;

    // P1-07: Skip redundant writes when the same position was already acknowledged by Hub
    if (!completed && cleanPath == m_lastAckProgressPath && !m_lastAckProgressCompleted
        && std::abs(position - m_lastAckProgressPos) < 0.25
        && !m_dirtyProgress.contains(cleanPath)) {
        return;
    }

    // Write-behind coalescing cache (P1-12): always retain the latest checkpoint per path
    // until Hub acknowledges persistence; failed/timed-out saves retry with bounded backoff
    // even after Player.setPaused(true) stops the periodic 5s timer!
    auto &entry = m_dirtyProgress[cleanPath];
    entry.path = cleanPath;
    entry.title = title;
    entry.position = position;
    entry.duration = duration;
    entry.sourceId = sourceId;
    entry.completed = completed;
    entry.generation = ++m_progressGen;
    entry.retryCount = 0;
    entry.nextRetryAtMs = 0;

    dispatchDirtyProgress();
}

void HubClient::dispatchDirtyProgress() {
    if (m_dirtyProgress.isEmpty()) {
        if (m_progressRetryTimer && m_progressRetryTimer->isActive()) {
            m_progressRetryTimer->stop();
        }
        return;
    }
    if (m_progressRetryTimer && !m_progressRetryTimer->isActive()) {
        m_progressRetryTimer->start();
    }

    // If we know a reconnect is already scheduled while disconnected, wait until Ready!
    if (m_connState == ConnState::Disconnected && m_reconnectTimer && m_reconnectTimer->isActive()) {
        return;
    }

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const QList<QString> keys = m_dirtyProgress.keys();
    for (const QString &cleanPath : keys) {
        auto it = m_dirtyProgress.find(cleanPath);
        if (it == m_dirtyProgress.end() || it->inFlight || nowMs < it->nextRetryAtMs) {
            continue;
        }
        it->inFlight = true;
        const uint64_t sentGen = it->generation;
        const QString title = it->title;
        const double position = it->position;
        const double duration = it->duration;
        const int sourceId = it->sourceId;
        const bool completed = it->completed;

        QVariantMap params;
        params[QStringLiteral("path")] = cleanPath;
        params[QStringLiteral("title")] = title;
        params[QStringLiteral("position")] = position;
        params[QStringLiteral("duration")] = duration;
        params[QStringLiteral("sourceId")] = sourceId;
        params[QStringLiteral("completed")] = completed;

        callRpcAsync(QStringLiteral("history.save"), params, 5000,
                     [this, cleanPath, sentGen, title, position, duration, sourceId, completed](bool ok, const QVariantMap &res) {
                         auto dit = m_dirtyProgress.find(cleanPath);
                         if (ok) {
                             m_lastAckProgressPath = cleanPath;
                             m_lastAckProgressPos = position;
                             m_lastAckProgressCompleted = completed;
                             const bool libPatched = patchLibraryProgressInPlace(cleanPath, position, duration, false, completed, false);
                             const bool histPatchedInPlace = patchHistoryProgressInPlace(cleanPath, title, position, duration, sourceId, completed, false);
                             if (libPatched || histPatchedInPlace) {
                                 emit progressPatched(cleanPath, position, duration, completed);
                             }
                             if (res.value(QStringLiteral("enrichmentStarted")).toBool()) {
                                 m_pendingThumbs = std::max(m_pendingThumbs, 1);
                                 emit thumbStatusChanged();
                                 if (!m_backgroundIdle && !m_thumbPollTimer->isActive()) {
                                     m_thumbPollTimer->start();
                                 }
                             }
                             if (dit != m_dirtyProgress.end()) {
                                 if (dit->generation == sentGen) {
                                     m_dirtyProgress.erase(dit);
                                     emit progressFlushed(cleanPath, true);
                                 } else {
                                     // Newer position arrived while this RPC was in-flight -> flush immediately!
                                     dit->inFlight = false;
                                     dit->retryCount = 0;
                                     dit->nextRetryAtMs = 0;
                                 }
                             }
                             if (m_dirtyProgress.isEmpty()) {
                                 if (m_progressRetryTimer && m_progressRetryTimer->isActive()) {
                                     m_progressRetryTimer->stop();
                                 }
                             } else {
                                 dispatchDirtyProgress();
                             }
                         } else {
                             if (dit != m_dirtyProgress.end()) {
                                 dit->inFlight = false;
                                 dit->retryCount = std::min(dit->retryCount + 1, 10);
                                 const int backoffMs = std::min(15000, 1000 * (1 << std::min(dit->retryCount - 1, 4)));
                                 dit->nextRetryAtMs = QDateTime::currentMSecsSinceEpoch() + backoffMs;
                                 if (dit->retryCount == 3) {
                                     emit toastMessage(QStringLiteral("观看进度同步暂缓，将在连接恢复后自动补写"), true);
                                 }
                             }
                             if (m_progressRetryTimer && !m_progressRetryTimer->isActive()) {
                                 m_progressRetryTimer->start();
                             }
                             emit progressFlushed(cleanPath, false);
                         }
                     });
    }
}

void HubClient::fetchHistoryPage(uint64_t seq, bool append) {
    if (append && (m_historyLoading || !m_historyHasMore || m_historyNextCursor.isEmpty())) return;

    QVariantMap params;
    params[QStringLiteral("limit")] = kHistoryPageSize;
    params[QStringLiteral("summary")] = true;
    if (!m_lastHistQuery.isEmpty()) params[QStringLiteral("query")] = m_lastHistQuery;
    if (!m_lastHistStatus.isEmpty() && m_lastHistStatus != QStringLiteral("all")) {
        params[QStringLiteral("status")] = m_lastHistStatus;
    }
    params[QStringLiteral("includeTotal")] = !append;
    if (append) params[QStringLiteral("cursor")] = m_historyNextCursor;

    m_historyLoading = true;
    emit historyChanged();

    callRpcAsync(QStringLiteral("history.list"), params, 5000, [this, seq, append](bool ok, const QVariantMap &res) {
        if (!m_historyRequest.isCurrent(seq)) return;
        m_historyLoading = false;
        if (!ok) {
            emit historyChanged();
            return;
        }
        const QVariantList page = res.value(QStringLiteral("items")).toList();
        if (res.contains(QStringLiteral("total"))) {
            m_historyTotal = res.value(QStringLiteral("total")).toInt();
        } else if (!append) {
            m_historyTotal = static_cast<int>(page.size());
        }
        const QVariantMap nextCur = res.value(QStringLiteral("nextCursor")).toMap();
        m_historyHasMore = res.value(QStringLiteral("hasMore"), false).toBool() && !nextCur.isEmpty() && !page.isEmpty();
        m_historyNextCursor = nextCur;
        if (append) {
            m_historyItems.append(page);
        } else {
            m_historyItems = page;
        }
        emit historyChanged();
    }, [this, seq]() { return !m_historyRequest.isCurrent(seq); });
}

void HubClient::refreshHistory(const QString &query, const QString &statusFilter) {
    m_lastHistQuery = query.trimmed();
    m_lastHistStatus = statusFilter.trimmed().isEmpty() ? QStringLiteral("all") : statusFilter.trimmed();
    const uint64_t seq = m_historyRequest.begin();
    m_historyHasMore = false;
    m_historyNextCursor.clear();
    m_historyLoading = false;
    fetchHistoryPage(seq, false);
}

void HubClient::loadMoreHistory() {
    if (m_historyLoading || !m_historyHasMore || m_historyNextCursor.isEmpty()) return;
    fetchHistoryPage(m_historyRequest.token(), true);
}

void HubClient::removeHistory(const QString &path) {
    const QString cleanPath = UrlSanitizer::redact(path);
    if (cleanPath.isEmpty()) return;

    QVariantMap localSnap;
    for (const QVariant &v : m_historyItems) {
        const QVariantMap it = v.toMap();
        if (it.value(QStringLiteral("path")).toString() == cleanPath) {
            localSnap = it;
            break;
        }
    }

    callRpcAsync(QStringLiteral("history.remove"), {{QStringLiteral("path"), cleanPath}}, 5000,
                 [this, cleanPath, localSnap](bool ok, const QVariantMap &res) {
                     if (!ok) {
                         // Never show a fake success toast or enable ghost undo on failure (P1-09)!
                         emit toastMessage(QStringLiteral("删除观看记录失败：luma-hub 未响应，记录已保留"), true);
                         return;
                     }
                     QVariantMap mergedSnap = localSnap;
                     const QVariantMap serverSnap = res.value(QStringLiteral("snapshot")).toMap();
                     for (auto it = serverSnap.constBegin(); it != serverSnap.constEnd(); ++it) {
                         mergedSnap[it.key()] = it.value();
                     }
                     if (mergedSnap.value(QStringLiteral("path")).toString().isEmpty()) {
                         mergedSnap[QStringLiteral("path")] = cleanPath;
                     }

                     // Remove in-place without triggering a 500-row history.list amplification!
                     bool removedLocal = false;
                     for (int i = m_historyItems.size() - 1; i >= 0; --i) {
                         if (m_historyItems[i].toMap().value(QStringLiteral("path")).toString() == cleanPath) {
                             m_historyItems.removeAt(i);
                             removedLocal = true;
                         }
                     }
                     if (removedLocal) {
                         m_historyTotal = std::max(0, m_historyTotal - 1);
                         emit historyChanged();
                     }
                     if (m_lastAckProgressPath == cleanPath) {
                         m_lastAckProgressPath.clear();
                     }
                     patchLibraryProgressInPlace(cleanPath, 0.0, 0.0, false);
                     emit historyRemoved(cleanPath, mergedSnap);
                 });
}

void HubClient::restoreHistory(const QVariantMap &snapshot) {
    const QString cleanPath = UrlSanitizer::redact(snapshot.value(QStringLiteral("path")).toString());
    const QString lastPlayedAt = snapshot.value(QStringLiteral("lastPlayedAt")).toString().trimmed();
    if (cleanPath.isEmpty() || lastPlayedAt.isEmpty()) {
        emit toastMessage(QStringLiteral("恢复观看记录失败：缺少原始时间快照"), true);
        return;
    }
    const double resumeSec = snapshot.value(QStringLiteral("resumeSec")).toDouble();
    const double durationSec = snapshot.value(QStringLiteral("durationSec")).toDouble();
    const bool isWatched = snapshot.value(QStringLiteral("isWatched")).toBool();
    const int sourceId = snapshot.value(QStringLiteral("sourceId")).toInt();

    QVariantMap params;
    params[QStringLiteral("path")] = cleanPath;
    params[QStringLiteral("lastPlayedAt")] = lastPlayedAt;
    params[QStringLiteral("resumeSec")] = resumeSec;
    params[QStringLiteral("durationSec")] = durationSec;
    params[QStringLiteral("isWatched")] = isWatched;
    params[QStringLiteral("sourceId")] = sourceId;

    callRpcAsync(QStringLiteral("history.restore"), params, 5000,
                 [this, snapshot, cleanPath, lastPlayedAt, resumeSec, durationSec, isWatched](bool ok, const QVariantMap &) {
                     if (!ok) {
                         emit toastMessage(QStringLiteral("恢复观看记录失败：luma-hub 未响应"), true);
                         return;
                     }
                     // Re-insert in-place at its exact chronological (lastPlayedAt DESC, id DESC) position
                     // with ZERO history.list RPCs!
                     bool alreadyPresent = false;
                     for (const QVariant &v : m_historyItems) {
                         if (v.toMap().value(QStringLiteral("path")).toString() == cleanPath) {
                             alreadyPresent = true;
                             break;
                         }
                     }
                     if (!alreadyPresent) {
                         const qlonglong snapId = snapshot.value(QStringLiteral("id")).toLongLong();
                         int insertAt = static_cast<int>(m_historyItems.size());
                         for (int i = 0; i < m_historyItems.size(); ++i) {
                             const QVariantMap cur = m_historyItems[i].toMap();
                             const QString curTs = cur.value(QStringLiteral("lastPlayedAt")).toString();
                             const qlonglong curId = cur.value(QStringLiteral("id")).toLongLong();
                             if (lastPlayedAt > curTs || (lastPlayedAt == curTs && snapId > curId)) {
                                 insertAt = i;
                                 break;
                             }
                         }
                         m_historyItems.insert(insertAt, snapshot);
                         ++m_historyTotal;
                         emit historyChanged();
                     }
                     patchLibraryProgressInPlace(cleanPath, resumeSec, durationSec, false, isWatched);
                     const QString title = snapshot.value(QStringLiteral("title")).toString();
                     emit toastMessage(QStringLiteral("已恢复「%1」的观看记录")
                                           .arg(title.isEmpty() ? QStringLiteral("该条记录") : title),
                                       false);
                 });
}

void HubClient::clearHistory() {
    callRpcAsync(QStringLiteral("history.clear"), {}, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            m_historyItems.clear();
            m_historyTotal = 0;
            m_historyHasMore = false;
            m_historyNextCursor.clear();
            m_lastAckProgressPath.clear();
            emit historyChanged();
            patchLibraryProgressInPlace(QString(), 0.0, 0.0, true);
            emit toastMessage(QStringLiteral("播放记录已清空"), false);
        } else {
            emit toastMessage(QStringLiteral("清空播放记录失败：luma-hub 未响应"), true);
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
    for (const QString &p : paths) {
        const auto catIt = m_catalogPathIndex.constFind(p);
        if (catIt == m_catalogPathIndex.constEnd()) continue;
        const int idx = catIt.value();
        if (idx >= 0 && idx < m_catalogProjection.size()) {
            if (m_catalogProjection[idx].isFavorite != favorite) {
                m_catalogProjection[idx].isFavorite = favorite;
                allMutated = true;
            }
        }
    }
    if (allMutated) {
        bumpLibraryRevision();
        emit allLibraryChanged();
    }
}

void HubClient::patchFavoritesInPlace(const QStringList &paths, bool favorite) {
    if (paths.isEmpty()) return;

    if (!favorite) {
        const QSet<QString> pathSet(paths.begin(), paths.end());
        bool mutated = false;
        for (int i = m_favoriteItems.size() - 1; i >= 0; --i) {
            const QString itemPath = m_favoriteItems[i].toMap().value(QStringLiteral("path")).toString();
            if (pathSet.contains(itemPath)) {
                m_favoriteItems.removeAt(i);
                mutated = true;
            }
        }
        if (mutated) {
            m_favoritesRequest.invalidate();
            emit favoritesChanged();
        }
        return;
    }

    QSet<QString> existingPaths;
    existingPaths.reserve(m_favoriteItems.size());
    for (const QVariant &v : m_favoriteItems) {
        const QString p = v.toMap().value(QStringLiteral("path")).toString();
        if (!p.isEmpty()) existingPaths.insert(p);
    }

    auto findCachedItem = [this](const QString &path, QVariantMap &out) -> bool {
        if (m_libraryModel) {
            const QVariantMap libItem = m_libraryModel->rawItemByPath(path);
            if (!libItem.isEmpty()) {
                out = libItem;
                return true;
            }
        }
        const auto catIt = m_catalogPathIndex.constFind(path);
        if (catIt != m_catalogPathIndex.constEnd()) {
            const int idx = catIt.value();
            if (idx >= 0 && idx < m_catalogProjection.size()) {
                out = m_catalogProjection[idx].toVariantMap();
                return true;
            }
        }
        for (const QVariant &v : m_historyItems) {
            const QVariantMap item = v.toMap();
            if (item.value(QStringLiteral("path")).toString() == path) {
                out = item;
                return true;
            }
        }
        return false;
    };

    bool mutated = false;
    bool cacheMiss = false;
    for (int i = static_cast<int>(paths.size()) - 1; i >= 0; --i) {
        const QString &p = paths[i];
        if (p.isEmpty() || existingPaths.contains(p)) continue;
        QVariantMap cached;
        if (findCachedItem(p, cached)) {
            cached[QStringLiteral("isFavorite")] = true;
            m_favoriteItems.prepend(cached);
            existingPaths.insert(p);
            mutated = true;
        } else {
            cacheMiss = true;
        }
    }

    if (mutated) {
        m_favoritesRequest.invalidate();
        emit favoritesChanged();
    }
    if (cacheMiss) {
        refreshFavorites();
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
                         const bool mutated = m_libraryModel
                                                  && m_libraryModel->patchFavorite({path}, fav, m_lastLibFilter == QStringLiteral("favorites"));
                         if (mutated) {
                             bumpLibraryRevision();
                             emit libraryChanged();
                         }
                         patchHistoryFavoritesInPlace({path}, fav);
                         patchFavoritesInPlace({path}, fav);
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
                         const QSet<QString> pathSet(paths.begin(), paths.end());
                         const bool mutated = m_libraryModel
                                                  && m_libraryModel->patchFavorite(pathSet, favorite, m_lastLibFilter == QStringLiteral("favorites"));
                         if (mutated) {
                             bumpLibraryRevision();
                             emit libraryChanged();
                         }
                         patchHistoryFavoritesInPlace(pathSet, favorite);
                         patchFavoritesInPlace(paths, favorite);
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
                         const bool mutated = m_libraryModel
                                                  && m_libraryModel->patchWatched({path}, watched, m_lastLibFilter == QStringLiteral("unwatched"));
                         if (mutated) {
                             bumpLibraryRevision();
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
                         const QSet<QString> pathSet(paths.begin(), paths.end());
                         const bool mutated = m_libraryModel
                                                  && m_libraryModel->patchWatched(pathSet, watched, m_lastLibFilter == QStringLiteral("unwatched"));
                         if (mutated) {
                             bumpLibraryRevision();
                             emit libraryChanged();
                         }
                     } else {
                         emit toastMessage(QStringLiteral("批量已看操作失败：luma-hub 未连接"), true);
                     }
                 });
}

void HubClient::refreshFavorites() {
    const uint64_t seq = m_favoritesRequest.begin();
    callRpcAsync(QStringLiteral("favorites.list"),
                 {{QStringLiteral("limit"), 500}, {QStringLiteral("summary"), true}},
                 5000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (ok && m_favoritesRequest.isCurrent(seq)) {
                         m_favoriteItems = res.value(QStringLiteral("items")).toList();
                         emit favoritesChanged();
                     }
                 },
                 [this, seq]() { return !m_favoritesRequest.isCurrent(seq); });
}

} // namespace luma
