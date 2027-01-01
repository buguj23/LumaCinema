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
constexpr int kLibraryPageSize = 300;
constexpr int kHistoryPageSize = 200;
}

HubClient::HubClient(QObject *parent)
    : QObject(parent),
      m_libraryModel(new MediaLibraryModel(this)),
      m_emitter(std::make_shared<SafeEmitter<HubClient>>(this)) {
    m_libraryModel->setServerOrdered(true);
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
    m_emitter->invalidate();
    if (m_reconnectTimer) m_reconnectTimer->stop();
    if (m_watchdogTimer) m_watchdogTimer->stop();
    if (m_progressRetryTimer) m_progressRetryTimer->stop();
    if (m_thumbPollTimer) m_thumbPollTimer->stop();
    if (m_sortRefreshTimer) m_sortRefreshTimer->stop();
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

void HubClient::setBackgroundIdle(bool idle) {
    if (m_backgroundIdle == idle) {
        return;
    }
    m_backgroundIdle = idle;
    if (m_backgroundIdle) {
        if (m_watchdogTimer) {
            m_watchdogTimer->stop();
        }
    } else if (m_connState == ConnState::Ready) {
        if (m_watchdogTimer) {
            m_watchdogTimer->start(m_watchdogIntervalMs);
        }
        if (!m_pingInFlight) {
            sendPing(true);
        }
    }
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
} // namespace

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

        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(lineView, &err);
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
        receivedRpcResponse = true;
        if (entry.isStale && entry.isStale()) {
            ++m_staleDroppedPreParseCount;
            continue;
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
        readyCallbacks.push_back(CompletedRpc{
            std::move(entry.cb),
            ok,
            result,
            ok,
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
    if (initialPending > 0) {
        m_thumbPollTimer->setInterval(m_thumbPollBaseIntervalMs);
        if (!m_thumbPollTimer->isActive()) {
            m_thumbPollTimer->start();
        }
    } else {
        m_thumbPollTimer->stop();
    }
}

void HubClient::refreshLoadedLibraryArtwork() {
    if (m_libraryItems.isEmpty()) {
        refreshCurrentLibrary();
        return;
    }
    QVariantList paths;
    paths.reserve(m_libraryItems.size());
    for (const QVariant &v : m_libraryItems) {
        const QString p = v.toMap().value(QStringLiteral("path")).toString();
        if (!p.isEmpty()) {
            paths.append(p);
        }
    }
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

            bool rawChanged = false;
            for (const QVariant &pv : patches) {
                const QVariantMap pm = pv.toMap();
                const QString p = pm.value(QStringLiteral("path")).toString();
                if (p.isEmpty()) continue;
                const auto idxIt = m_libraryPathIndex.constFind(p);
                if (idxIt == m_libraryPathIndex.constEnd()) continue;
                const int i = idxIt.value();
                if (i < 0 || i >= m_libraryItems.size()) continue;
                QVariantMap item = m_libraryItems[i].toMap();
                bool touched = false;
                for (const QString &k : {QStringLiteral("posterPath"), QStringLiteral("backdropPath"),
                                         QStringLiteral("clearlogoPath"), QStringLiteral("accentColor")}) {
                    const QString val = pm.value(k).toString();
                    if (!val.isEmpty() && item.value(k).toString() != val) {
                        item[k] = val;
                        touched = true;
                    }
                }
                const QVariantList badges = pm.value(QStringLiteral("badges")).toList();
                if (!badges.isEmpty() && item.value(QStringLiteral("badges")).toList() != badges) {
                    item[QStringLiteral("badges")] = badges;
                    touched = true;
                }
                const double dur = pm.value(QStringLiteral("durationSec")).toDouble();
                if (dur > 0.5 && std::abs(item.value(QStringLiteral("durationSec")).toDouble() - dur) > 0.5) {
                    item[QStringLiteral("durationSec")] = dur;
                    touched = true;
                }
                if (touched) {
                    m_libraryItems[i] = item;
                    rawChanged = true;
                }
            }
            const int rowsUpdated = m_libraryModel ? m_libraryModel->patchArtworkBatch(patches) : 0;
            if (rawChanged || rowsUpdated > 0) {
                emit libraryChanged();
            }
        },
        [this, expectedGen]() { return !m_libRequest.isCurrent(expectedGen); });
}

void HubClient::pollThumbStatus() {
    callRpcAsync(QStringLiteral("library.thumb_status"), {}, 3000, [this](bool ok, const QVariantMap &res) {
        if (!ok) {
            // Bounded backoff retry (P2-01): NEVER stop permanently on a single transient timeout
            // leaving m_pendingThumbs stuck non-zero!
            ++m_thumbPollFailures;
            if (m_thumbPollFailures >= 5) {
                m_thumbPollTimer->stop();
                m_thumbPollResumeOnReconnect = true;
            } else {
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

void HubClient::rebuildLibraryPathIndex() {
    m_libraryPathIndex.clear();
    m_libraryPathIndex.reserve(m_libraryItems.size());
    for (int i = 0; i < m_libraryItems.size(); ++i) {
        const QString p = m_libraryItems[i].toMap().value(QStringLiteral("path")).toString();
        if (!p.isEmpty() && !m_libraryPathIndex.contains(p)) {
            m_libraryPathIndex.insert(p, i);
        }
    }
}

bool HubClient::patchLibraryProgressInPlace(const QString &path,
                                            double resumeSec,
                                            double durationSec,
                                            bool clearAll,
                                            bool completed,
                                            bool emitSignal) {
    auto applyOne = [&](int i) {
        QVariantMap item = m_libraryItems[i].toMap();
        const double dur = clearAll ? item.value(QStringLiteral("durationSec")).toDouble() : durationSec;
        const bool finished = (!clearAll && completed);
        const bool nearEof = (!clearAll && dur > 1.0 && resumeSec >= dur * 0.99 && (dur - resumeSec) <= 1.0);
        const double storedPos = (clearAll || finished || nearEof)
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
    };

    bool mutated = false;
    if (clearAll) {
        for (int i = 0; i < m_libraryItems.size(); ++i) {
            applyOne(i);
            mutated = true;
        }
    } else {
        const auto idxIt = m_libraryPathIndex.constFind(path);
        if (idxIt != m_libraryPathIndex.constEnd()) {
            const int i = idxIt.value();
            if (i >= 0 && i < m_libraryItems.size()) {
                applyOne(i);
                mutated = true;
            }
        }
    }
    if (mutated) {
        m_libraryModel->patchProgress(path, resumeSec, durationSec, clearAll, completed);
        if (clearAll) {
            emit libraryChanged();
        } else if (emitSignal) {
            emit progressPatched(path, resumeSec, durationSec, completed);
        }
    }
    return mutated && !clearAll;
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
    // Favorites, scrapbook, remote sources, IPTV, MCP info, cache stats, and folder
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

    QVariantMap item;
    const auto libIt = m_libraryPathIndex.constFind(path);
    if (libIt != m_libraryPathIndex.constEnd()) {
        const int idx = libIt.value();
        if (idx >= 0 && idx < m_libraryItems.size()) {
            item = m_libraryItems[idx].toMap();
        }
    }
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
                                 if (!m_thumbPollTimer->isActive()) {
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
        const auto libIt = m_libraryPathIndex.constFind(path);
        if (libIt != m_libraryPathIndex.constEnd()) {
            const int idx = libIt.value();
            if (idx >= 0 && idx < m_libraryItems.size()) {
                out = m_libraryItems[idx].toMap();
                return true;
            }
        }
        for (const QVariant &v : m_allLibraryItems) {
            const QVariantMap item = v.toMap();
            if (item.value(QStringLiteral("path")).toString() == path) {
                out = item;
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
                         bool mutated = false;
                         const auto idxIt = m_libraryPathIndex.constFind(path);
                         if (idxIt != m_libraryPathIndex.constEnd()) {
                             const int i = idxIt.value();
                             if (i >= 0 && i < m_libraryItems.size()) {
                                 if (!fav && m_lastLibFilter == QStringLiteral("favorites")) {
                                     m_libraryItems.removeAt(i);
                                     rebuildLibraryPathIndex();
                                 } else {
                                     QVariantMap item = m_libraryItems[i].toMap();
                                     item[QStringLiteral("isFavorite")] = fav;
                                     m_libraryItems[i] = item;
                                 }
                                 mutated = true;
                             }
                         }
                         if (mutated) {
                             m_libraryModel->patchFavorite({path}, fav, m_lastLibFilter == QStringLiteral("favorites"));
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
                         QSet<QString> pathSet(paths.begin(), paths.end());
                         bool mutated = false;
                         const bool removeOnUnfav = (!favorite && m_lastLibFilter == QStringLiteral("favorites"));
                         if (removeOnUnfav) {
                             QList<int> toRemove;
                             toRemove.reserve(pathSet.size());
                             for (const QString &p : pathSet) {
                                 const auto idxIt = m_libraryPathIndex.constFind(p);
                                 if (idxIt != m_libraryPathIndex.constEnd()) {
                                     const int i = idxIt.value();
                                     if (i >= 0 && i < m_libraryItems.size()) {
                                         toRemove.append(i);
                                     }
                                 }
                             }
                             if (!toRemove.isEmpty()) {
                                 std::sort(toRemove.begin(), toRemove.end(), std::greater<int>());
                                 for (const int i : toRemove) {
                                     m_libraryItems.removeAt(i);
                                 }
                                 rebuildLibraryPathIndex();
                                 mutated = true;
                             }
                         } else {
                             for (const QString &p : pathSet) {
                                 const auto idxIt = m_libraryPathIndex.constFind(p);
                                 if (idxIt == m_libraryPathIndex.constEnd()) continue;
                                 const int i = idxIt.value();
                                 if (i < 0 || i >= m_libraryItems.size()) continue;
                                 QVariantMap item = m_libraryItems[i].toMap();
                                 item[QStringLiteral("isFavorite")] = favorite;
                                 m_libraryItems[i] = item;
                                 mutated = true;
                             }
                         }
                         if (mutated) {
                             m_libraryModel->patchFavorite(pathSet, favorite, m_lastLibFilter == QStringLiteral("favorites"));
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
                         bool mutated = false;
                         const auto idxIt = m_libraryPathIndex.constFind(path);
                         if (idxIt != m_libraryPathIndex.constEnd()) {
                             const int i = idxIt.value();
                             if (i >= 0 && i < m_libraryItems.size()) {
                                 if (watched && m_lastLibFilter == QStringLiteral("unwatched")) {
                                     m_libraryItems.removeAt(i);
                                     rebuildLibraryPathIndex();
                                 } else {
                                     QVariantMap item = m_libraryItems[i].toMap();
                                     item[QStringLiteral("isWatched")] = watched;
                                     m_libraryItems[i] = item;
                                 }
                                 mutated = true;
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
                         const bool removeOnWatched = (watched && m_lastLibFilter == QStringLiteral("unwatched"));
                         if (removeOnWatched) {
                             QList<int> toRemove;
                             toRemove.reserve(pathSet.size());
                             for (const QString &p : pathSet) {
                                 const auto idxIt = m_libraryPathIndex.constFind(p);
                                 if (idxIt != m_libraryPathIndex.constEnd()) {
                                     const int i = idxIt.value();
                                     if (i >= 0 && i < m_libraryItems.size()) {
                                         toRemove.append(i);
                                     }
                                 }
                             }
                             if (!toRemove.isEmpty()) {
                                 std::sort(toRemove.begin(), toRemove.end(), std::greater<int>());
                                 for (const int i : toRemove) {
                                     m_libraryItems.removeAt(i);
                                 }
                                 rebuildLibraryPathIndex();
                                 mutated = true;
                             }
                         } else {
                             for (const QString &p : pathSet) {
                                 const auto idxIt = m_libraryPathIndex.constFind(p);
                                 if (idxIt == m_libraryPathIndex.constEnd()) continue;
                                 const int i = idxIt.value();
                                 if (i < 0 || i >= m_libraryItems.size()) continue;
                                 QVariantMap item = m_libraryItems[i].toMap();
                                 item[QStringLiteral("isWatched")] = watched;
                                 m_libraryItems[i] = item;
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
    const uint64_t seq = m_favoritesRequest.begin();
    callRpcAsync(QStringLiteral("favorites.list"),
                 {{QStringLiteral("limit"), 500}, {QStringLiteral("summary"), true}},
                 5000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (ok && m_favoritesRequest.isCurrent(seq)) {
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
    callRpcAsync(QStringLiteral("tickets.update"), params, 8000, [this, id, patch](bool ok, const QVariantMap &res) {
        const bool updated = ok && res.value(QStringLiteral("ok")).toBool();
        if (updated) {
            bool mutated = false;
            for (int i = 0; i < m_tickets.size(); ++i) {
                QVariantMap ticket = m_tickets[i].toMap();
                if (ticket.value(QStringLiteral("id")).toInt() != id) continue;

                if (patch.contains(QStringLiteral("title"))) {
                    const QString t = patch.value(QStringLiteral("title")).toString().trimmed();
                    if (!t.isEmpty()) {
                        ticket[QStringLiteral("title")] = t;
                    }
                }
                if (patch.contains(QStringLiteral("note"))) {
                    ticket[QStringLiteral("note")] = patch.value(QStringLiteral("note")).toString();
                }
                if (patch.contains(QStringLiteral("rating"))) {
                    ticket[QStringLiteral("rating")] = std::clamp(patch.value(QStringLiteral("rating")).toInt(), 1, 5);
                }
                if (patch.contains(QStringLiteral("materialTheme"))) {
                    const QString m = patch.value(QStringLiteral("materialTheme")).toString().trimmed();
                    QString normalized = QStringLiteral("classic");
                    if (m == QStringLiteral("classic") || m == QStringLiteral("swiss")
                        || m == QStringLiteral("film") || m == QStringLiteral("hanken")
                        || m == QStringLiteral("holo") || m == QStringLiteral("velvet")) {
                        normalized = m;
                    } else if (m == QStringLiteral("obsidian")) {
                        normalized = QStringLiteral("velvet");
                    }
                    ticket[QStringLiteral("materialTheme")] = normalized;
                }
                if (patch.contains(QStringLiteral("stillPath"))) {
                    const QString sp = patch.value(QStringLiteral("stillPath")).toString().trimmed();
                    if (!sp.isEmpty()) {
                        ticket[QStringLiteral("stillPath")] = sp;
                    }
                }
                if (patch.contains(QStringLiteral("stillTimestampSec"))) {
                    const double ts = patch.value(QStringLiteral("stillTimestampSec")).toDouble();
                    if (std::isfinite(ts) && ts >= 0.0) {
                        ticket[QStringLiteral("stillTimestampSec")] = ts;
                    }
                }
                QString accent = res.value(QStringLiteral("accentColor")).toString().trimmed();
                if (accent.isEmpty() && patch.contains(QStringLiteral("accentColor"))) {
                    accent = patch.value(QStringLiteral("accentColor")).toString().trimmed();
                }
                if (!accent.isEmpty()) {
                    ticket[QStringLiteral("accentColor")] = accent;
                }

                m_tickets[i] = ticket;
                mutated = true;
                break;
            }
            if (mutated) {
                m_ticketsRequest.invalidate();
                emit ticketsChanged();
            }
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
    const uint64_t seq = m_forgeRequest.begin();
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
                     if (!m_forgeRequest.isCurrent(seq) || sessionId != m_forgeSession) return;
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

    const uint64_t seq = m_singleFrameRequest.begin();
    QVariantMap params;
    params[QStringLiteral("path")] = cleanPath;
    params[QStringLiteral("timestampSec")] = clampedTs;

    callRpcAsync(QStringLiteral("media.extract_single_frame"), params, 15000,
                 [this, seq, sessionId, clampedTs](bool ok, const QVariantMap &res) {
                     if (!m_singleFrameRequest.isCurrent(seq) || sessionId != m_forgeSession) return;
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
    const uint64_t seq = m_ticketAudioRequest.begin();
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
                     if (!m_ticketAudioRequest.isCurrent(seq)) return;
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
    const uint64_t seq = m_dialogueCuesRequest.begin();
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
                     if (!m_dialogueCuesRequest.isCurrent(seq)) return;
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
    callRpcAsync(QStringLiteral("media.capture_still"), params, 15000, [this, cleanPath](bool ok, const QVariantMap &res) {
        if (ok && res.value(QStringLiteral("ok")).toBool()) {
            const QString stillPath = res.value(QStringLiteral("stillPath")).toString().trimmed();
            const QString accentColor = res.value(QStringLiteral("accentColor")).toString().trimmed();

            auto applyMediaArtwork = [&](QVariantMap &item) -> bool {
                bool changed = false;
                if (!stillPath.isEmpty()) {
                    if (item.value(QStringLiteral("posterPath")).toString() != stillPath) {
                        item[QStringLiteral("posterPath")] = stillPath;
                        changed = true;
                    }
                    if (item.value(QStringLiteral("backdropPath")).toString() != stillPath) {
                        item[QStringLiteral("backdropPath")] = stillPath;
                        changed = true;
                    }
                }
                if (!accentColor.isEmpty() && item.value(QStringLiteral("accentColor")).toString() != accentColor) {
                    item[QStringLiteral("accentColor")] = accentColor;
                    changed = true;
                }
                return changed;
            };

            bool libMutated = false;
            const auto libIt = m_libraryPathIndex.constFind(cleanPath);
            if (libIt != m_libraryPathIndex.constEnd()) {
                const int idx = libIt.value();
                if (idx >= 0 && idx < m_libraryItems.size()) {
                    QVariantMap item = m_libraryItems[idx].toMap();
                    if (applyMediaArtwork(item)) {
                        m_libraryItems[idx] = item;
                        libMutated = true;
                    }
                }
            }
            int modelUpdated = 0;
            if (m_libraryModel && (!stillPath.isEmpty() || !accentColor.isEmpty())) {
                QVariantMap patch;
                patch[QStringLiteral("path")] = cleanPath;
                if (!stillPath.isEmpty()) {
                    patch[QStringLiteral("posterPath")] = stillPath;
                    patch[QStringLiteral("backdropPath")] = stillPath;
                }
                if (!accentColor.isEmpty()) {
                    patch[QStringLiteral("accentColor")] = accentColor;
                }
                modelUpdated = m_libraryModel->patchArtworkBatch(QVariantList{patch});
            }
            if (libMutated || modelUpdated > 0) {
                emit libraryChanged();
            }

            bool allMutated = false;
            for (int i = 0; i < m_allLibraryItems.size(); ++i) {
                QVariantMap item = m_allLibraryItems[i].toMap();
                if (item.value(QStringLiteral("path")).toString() == cleanPath && applyMediaArtwork(item)) {
                    m_allLibraryItems[i] = item;
                    allMutated = true;
                }
            }
            if (allMutated) {
                emit allLibraryChanged();
            }

            bool histMutated = false;
            for (int i = 0; i < m_historyItems.size(); ++i) {
                QVariantMap item = m_historyItems[i].toMap();
                if (item.value(QStringLiteral("path")).toString() == cleanPath && applyMediaArtwork(item)) {
                    m_historyItems[i] = item;
                    histMutated = true;
                }
            }
            if (histMutated) {
                emit historyChanged();
            }

            bool favMutated = false;
            for (int i = 0; i < m_favoriteItems.size(); ++i) {
                QVariantMap item = m_favoriteItems[i].toMap();
                if (item.value(QStringLiteral("path")).toString() == cleanPath && applyMediaArtwork(item)) {
                    m_favoriteItems[i] = item;
                    favMutated = true;
                }
            }
            if (favMutated) {
                emit favoritesChanged();
            }

            bool ticketsMutated = false;
            for (int i = 0; i < m_tickets.size(); ++i) {
                QVariantMap ticket = m_tickets[i].toMap();
                if (ticket.value(QStringLiteral("path")).toString() != cleanPath) continue;
                bool touched = false;
                if (!stillPath.isEmpty() && ticket.value(QStringLiteral("stillPath")).toString().trimmed().isEmpty()) {
                    ticket[QStringLiteral("stillPath")] = stillPath;
                    touched = true;
                }
                if (!accentColor.isEmpty() && ticket.value(QStringLiteral("accentColor")).toString().trimmed().isEmpty()) {
                    ticket[QStringLiteral("accentColor")] = accentColor;
                    touched = true;
                }
                if (touched) {
                    m_tickets[i] = ticket;
                    ticketsMutated = true;
                }
            }
            if (ticketsMutated) {
                emit ticketsChanged();
            }

            emit toastMessage(QStringLiteral("已截取当前高清静帧设为影片展示封面"), false);
        } else {
            emit toastMessage(QStringLiteral("截取封面静帧失败：仅支持本地视频文件"), true);
        }
    });
}

void HubClient::deleteTicket(int id) {
    callRpcAsync(QStringLiteral("tickets.delete"), {{QStringLiteral("id"), id}}, 5000, [this, id](bool ok, const QVariantMap &) {
        if (ok) {
            bool mutated = false;
            for (int i = m_tickets.size() - 1; i >= 0; --i) {
                if (m_tickets[i].toMap().value(QStringLiteral("id")).toInt() == id) {
                    m_tickets.removeAt(i);
                    mutated = true;
                }
            }
            if (mutated) {
                m_ticketsRequest.invalidate();
                emit ticketsChanged();
            }
        }
    });
}

void HubClient::refreshTickets() {
    const uint64_t seq = m_ticketsRequest.begin();
    callRpcAsync(QStringLiteral("tickets.list"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && m_ticketsRequest.isCurrent(seq)) {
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
            const bool online = res.value(QStringLiteral("probeOk"), res.value(QStringLiteral("online"))).toBool();
            const QString msg = res.value(QStringLiteral("message")).toString();
            const QString warning = res.value(QStringLiteral("warning")).toString().trimmed();
            const QString keyringWarning = res.value(QStringLiteral("keyringWarning")).toString().trimmed();
            QString toast = online
                                ? (QStringLiteral("已保存并连通：") + msg)
                                : (!warning.isEmpty() ? warning : (QStringLiteral("已保存（连接待检查）：") + msg));
            if (!keyringWarning.isEmpty()) {
                toast += QStringLiteral(" · ") + keyringWarning;
            }
            emit toastMessage(toast, !online || !keyringWarning.isEmpty());
        } else {
            const QString err = res.value(QStringLiteral("error")).toString().trimmed();
            emit toastMessage(err.isEmpty() ? QStringLiteral("保存远程源失败") : (QStringLiteral("保存远程源失败：") + err), true);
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
    const uint64_t seq = m_remoteBrowseRequest.begin();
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
                     if (!m_remoteBrowseRequest.isCurrent(seq)) return;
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
    const uint64_t seq = m_remoteBrowseRequest.begin();
    m_remoteBrowseSubpath = parentSub;
    m_remoteBrowseEntries.clear();
    m_remoteBrowseError.clear();
    m_remoteBrowseLoading = true;
    emit remoteBrowseChanged();

    callRpcAsync(QStringLiteral("sources.browse"),
                 {{QStringLiteral("id"), m_remoteBrowseSourceId}, {QStringLiteral("subpath"), parentSub}}, 20000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (!m_remoteBrowseRequest.isCurrent(seq)) return;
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
    m_remoteBrowseRequest.invalidate();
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
    const uint64_t seq = m_sourcesRequest.begin();
    callRpcAsync(QStringLiteral("sources.list"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && m_sourcesRequest.isCurrent(seq)) {
            m_sources = res.value(QStringLiteral("sources")).toList();
            emit sourcesChanged();
        }
    });
}

void HubClient::resolveAndPlay(const QString &path, double resumeSec, const QString &title, int sourceId, bool directHdr) {
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) return;
    const uint64_t seq = m_resolveRequest.begin();
    if (!(trimmed.startsWith(QStringLiteral("http://")) || trimmed.startsWith(QStringLiteral("https://")))) {
        emit resolvedStreamReady(trimmed, resumeSec, title, QStringList{}, sourceId, directHdr);
        return;
    }
    callRpcAsync(QStringLiteral("sources.resolve_headers"),
                 {{QStringLiteral("path"), trimmed}, {QStringLiteral("sourceId"), sourceId}}, 4000,
                 [this, seq, trimmed, resumeSec, title, sourceId, directHdr](bool ok, const QVariantMap &res) {
                     if (!m_resolveRequest.isCurrent(seq)) return;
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

void HubClient::resolveStream(const QString &path,
                              int sourceId,
                              bool preferProxy,
                              bool liveStream,
                              bool isAudio) {
    const uint64_t seq = m_resolveStreamRequest.begin();
    resolveStreamAsync(path, sourceId, preferProxy, liveStream, isAudio,
                       [this, seq](const ResolvedStreamInfo &info) {
                           if (!m_resolveStreamRequest.isCurrent(seq)) return;
                           emit streamProxyResolved(info.toVariantMap());
                       });
}

void HubClient::resolveStreamAsync(const QString &path,
                                   int sourceId,
                                   bool preferProxy,
                                   bool liveStream,
                                   bool isAudio,
                                   std::function<void(const ResolvedStreamInfo &)> cb) {
    if (!cb) return;
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) {
        ResolvedStreamInfo info;
        info.ok = false;
        info.sourceId = sourceId;
        info.error = QStringLiteral("Empty media path");
        cb(info);
        return;
    }

    const bool isHttp = trimmed.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive)
                        || trimmed.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive);
    if (!isHttp) {
        ResolvedStreamInfo info;
        info.ok = true;
        info.proxied = false;
        info.sourceId = sourceId;
        info.originalUrl = trimmed;
        info.playUrl = trimmed;
        info.cacheProfile = QStringLiteral("direct");
        cb(info);
        return;
    }

    const QVariantMap params{
        {QStringLiteral("path"), trimmed},
        {QStringLiteral("sourceId"), sourceId},
        {QStringLiteral("preferProxy"), preferProxy},
        {QStringLiteral("liveStream"), liveStream},
        {QStringLiteral("isAudio"), isAudio},
    };
    callRpcAsync(QStringLiteral("sources.resolve_stream"), params, 8000,
                 [this, trimmed, sourceId, cb = std::move(cb)](bool ok, const QVariantMap &res) mutable {
                     if (ok && res.value(QStringLiteral("ok")).toBool()
                         && !res.value(QStringLiteral("playUrl")).toString().isEmpty()) {
                         ResolvedStreamInfo info;
                         info.ok = true;
                         info.proxied = res.value(QStringLiteral("proxied")).toBool();
                         info.sourceId = res.value(QStringLiteral("sourceId"), sourceId).toInt();
                         info.originalUrl = trimmed;
                         info.playUrl = res.value(QStringLiteral("playUrl")).toString();
                         for (const QVariant &v : res.value(QStringLiteral("httpHeaders")).toList()) {
                             info.httpHeaders << v.toString();
                         }
                         info.cacheProfile = res.value(QStringLiteral("cacheProfile")).toString();
                         info.contentType = res.value(QStringLiteral("contentType")).toString();
                         if (res.contains(QStringLiteral("totalSize")) && !res.value(QStringLiteral("totalSize")).isNull()) {
                             info.totalSize = res.value(QStringLiteral("totalSize")).toLongLong();
                         }
                         info.supportsRanges = res.value(QStringLiteral("supportsRanges")).toBool();
                         info.proxyToken = res.value(QStringLiteral("proxyToken")).toString();
                         cb(info);
                         return;
                     }

                     if (res.value(QStringLiteral("rpcErrorCode")).toInt() != -32601) {
                         ResolvedStreamInfo info;
                         info.sourceId = sourceId;
                         info.originalUrl = trimmed;
                         info.error = res.value(QStringLiteral("error")).toString();
                         if (info.error.isEmpty()) info.error = QStringLiteral("无法解析媒体流：hub 请求失败");
                         cb(info);
                         return;
                     }

                     callRpcAsync(QStringLiteral("sources.resolve_headers"),
                                  {{QStringLiteral("path"), trimmed}, {QStringLiteral("sourceId"), sourceId}}, 4000,
                                  [trimmed, sourceId, cb = std::move(cb)](bool hdrOk, const QVariantMap &hdrRes) {
                                      ResolvedStreamInfo info;
                                      info.ok = hdrOk && hdrRes.value(QStringLiteral("ok")).toBool();
                                      info.proxied = false;
                                      info.sourceId = hdrOk ? hdrRes.value(QStringLiteral("sourceId"), sourceId).toInt() : sourceId;
                                      info.originalUrl = trimmed;
                                      if (info.ok) {
                                          info.playUrl = trimmed;
                                          info.cacheProfile = QStringLiteral("direct-legacy-hub");
                                          for (const QVariant &v : hdrRes.value(QStringLiteral("httpHeaders")).toList()) {
                                              info.httpHeaders << v.toString();
                                          }
                                      } else {
                                          info.error = hdrRes.value(QStringLiteral("error")).toString();
                                          if (info.error.isEmpty()) info.error = QStringLiteral("旧版 hub 无法解析媒体凭据");
                                      }
                                      cb(info);
                                  });
                 });
}

void HubClient::releaseStream(const QString &proxyToken) {
    const QString clean = proxyToken.trimmed();
    if (clean.isEmpty()) return;
    callRpcAsync(QStringLiteral("sources.release_stream"),
                 {{QStringLiteral("proxyToken"), clean}}, 3000,
                 [](bool, const QVariantMap &) {});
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
                         if (res.value(QStringLiteral("epgRefreshTriggered")).toBool()) {
                             QTimer::singleShot(3000, this, [this]() {
                                 refreshIptv(m_lastIptvGroup, m_lastIptvQuery);
                             });
                         }
                     } else {
                         const QString err = res.value(QStringLiteral("error")).toString();
                         emit toastMessage(QStringLiteral("导入失败：") + (err.isEmpty() ? QStringLiteral("请检查链接或 M3U 格式") : err), true);
                     }
                     emit iptvImported(importedOk);
                 });
}

void HubClient::refreshIptvEpg() {
    if (m_iptvEpgRefreshing) return;
    m_iptvEpgRefreshing = true;
    emit iptvEpgRefreshingChanged();
    callRpcAsync(QStringLiteral("iptv.refresh_epg"), {}, 30000,
                 [this](bool ok, const QVariantMap &res) {
                     m_iptvEpgRefreshing = false;
                     emit iptvEpgRefreshingChanged();
                     const bool rpcOk = ok && res.value(QStringLiteral("ok")).toBool();
                     if (rpcOk) {
                         const int attempted = res.value(QStringLiteral("feedsAttempted")).toInt();
                         const int stored = res.value(QStringLiteral("programsStored")).toInt();
                         refreshIptv(m_lastIptvGroup, m_lastIptvQuery);
                         if (attempted == 0) {
                             emit toastMessage(QStringLiteral("当前直播源未包含 EPG 节目单链接"), false);
                         } else {
                             emit toastMessage(QStringLiteral("节目单已更新（%1 条节目）").arg(stored), false);
                         }
                     } else {
                         const QString err = res.value(QStringLiteral("error")).toString();
                         emit toastMessage(QStringLiteral("节目单更新失败：") + (err.isEmpty() ? QStringLiteral("请稍后重试") : err), true);
                     }
                 });
}

void HubClient::fetchIptvPage(uint64_t seq,
                              bool hasCursor,
                              bool afterFav,
                              qint64 afterId,
                              QVariantList accum) {
    QVariantMap params;
    if (!m_lastIptvGroup.isEmpty()) params[QStringLiteral("group")] = m_lastIptvGroup;
    if (!m_lastIptvQuery.isEmpty()) params[QStringLiteral("query")] = m_lastIptvQuery;
    params[QStringLiteral("limit")] = 2000;
    if (hasCursor) {
        params[QStringLiteral("afterFav")] = afterFav;
        params[QStringLiteral("afterId")] = afterId;
        params[QStringLiteral("includeMeta")] = false;
    } else {
        params[QStringLiteral("offset")] = 0;
        params[QStringLiteral("includeMeta")] = true;
    }

    callRpcAsync(QStringLiteral("iptv.list"), params, 10000,
                 [this, seq, hasCursor, accum = std::move(accum)](bool ok, const QVariantMap &res) mutable {
                     if (!ok || !m_iptvRequest.isCurrent(seq)) return;
                     const QVariantList page = res.value(QStringLiteral("channels")).toList();
                     accum.append(page);
                     if (!hasCursor) {
                         m_iptvGroups.clear();
                         for (const QVariant &v : res.value(QStringLiteral("groups")).toList()) {
                             m_iptvGroups.append(v.toString());
                         }
                         if (m_iptvGroups.isEmpty()) m_iptvGroups.append(QStringLiteral("全部"));
                         m_iptvTotal = res.value(QStringLiteral("total"), static_cast<int>(accum.size())).toInt();
                     } else if (res.contains(QStringLiteral("total"))) {
                         m_iptvTotal = res.value(QStringLiteral("total")).toInt();
                     } else if (accum.size() > m_iptvTotal) {
                         m_iptvTotal = static_cast<int>(accum.size());
                     }
                     const bool hasMore = res.value(QStringLiteral("hasMore"), false).toBool();
                     if (hasMore && !page.isEmpty() && accum.size() < 20000) {
                         if (!hasCursor) {
                             m_iptvChannels = accum;
                             emit iptvChanged();
                         }
                         const QVariantMap last = page.constLast().toMap();
                         const bool nextAfterFav = last.value(QStringLiteral("isFavorite")).toBool();
                         const qint64 nextAfterId = last.value(QStringLiteral("id")).toLongLong();
                         fetchIptvPage(seq, true, nextAfterFav, nextAfterId, std::move(accum));
                         return;
                     }
                     m_iptvChannels = std::move(accum);
                     emit iptvChanged();
                 });
}

void HubClient::refreshIptv(const QString &group, const QString &query) {
    const uint64_t seq = m_iptvRequest.begin();
    m_lastIptvGroup = group.trimmed();
    m_lastIptvQuery = query.trimmed();
    fetchIptvPage(seq, false, false, 0, QVariantList{});
}

void HubClient::toggleIptvFavorite(int id) {
    callRpcAsync(QStringLiteral("iptv.toggle_fav"), {{QStringLiteral("id"), id}}, 5000,
                 [this, id](bool ok, const QVariantMap &res) {
                     if (!ok) return;
                     const bool hasServerFav = res.contains(QStringLiteral("isFavorite"));
                     const bool serverFav = res.value(QStringLiteral("isFavorite")).toBool();
                     bool mutated = false;
                     for (int i = 0; i < m_iptvChannels.size(); ++i) {
                         QVariantMap ch = m_iptvChannels[i].toMap();
                         if (ch.value(QStringLiteral("id")).toLongLong() == id) {
                             ch[QStringLiteral("isFavorite")] = hasServerFav
                                                                    ? serverFav
                                                                    : !ch.value(QStringLiteral("isFavorite")).toBool();
                             m_iptvChannels[i] = ch;
                             mutated = true;
                             break;
                         }
                     }
                     if (mutated) {
                         std::stable_sort(m_iptvChannels.begin(), m_iptvChannels.end(),
                                          [](const QVariant &a, const QVariant &b) {
                                              const QVariantMap ma = a.toMap();
                                              const QVariantMap mb = b.toMap();
                                              const bool fa = ma.value(QStringLiteral("isFavorite")).toBool();
                                              const bool fb = mb.value(QStringLiteral("isFavorite")).toBool();
                                              if (fa != fb) return fa > fb;
                                              return ma.value(QStringLiteral("id")).toLongLong() <
                                                     mb.value(QStringLiteral("id")).toLongLong();
                                          });
                         emit iptvChanged();
                     }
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
    const uint64_t seq = m_settingsRequest.begin();
    callRpcAsync(QStringLiteral("settings.get"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && m_settingsRequest.isCurrent(seq)) {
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

void HubClient::applyPlaybackProfile(const QString &profile) {
    callRpcAsync(QStringLiteral("settings.apply_profile"),
        {{QStringLiteral("schemaVersion"), 1}, {QStringLiteral("profile"), profile}}, 5000,
        [this](bool ok, const QVariantMap &result) {
            if (ok) {
                refreshSettings();
            } else {
                emit toastMessage(result.value(QStringLiteral("error")).toString(), true);
            }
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
    const uint64_t seq = m_mcpInfoRequest.begin();
    callRpcAsync(QStringLiteral("hub.mcp_info"), {}, 4000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && m_mcpInfoRequest.isCurrent(seq)) {
            m_mcpInfo = res;
            emit mcpInfoChanged();
        }
    });
}

void HubClient::requestFramePreview(const QString &path, double timestampSec) {
    if (path.isEmpty() || path.contains(QStringLiteral("://"))) return;
    const uint64_t seq = m_previewRequest.begin();
    callRpcAsync(QStringLiteral("player.frame_preview"),
                 {{QStringLiteral("path"), path}, {QStringLiteral("timestamp"), timestampSec}}, 4000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (ok && m_previewRequest.isCurrent(seq) && res.value(QStringLiteral("ok")).toBool()) {
                         emit framePreviewReady(res.value(QStringLiteral("imagePath")).toString(),
                                                res.value(QStringLiteral("timestamp")).toDouble());
                     }
                 });
}

void HubClient::searchDialogue(const QString &query, int limit) {
    const QString q = query.trimmed();
    const uint64_t seq = m_dialogueRequest.begin();
    bool isPureAscii = true;
    for (const QChar &ch : q) {
        if (ch.unicode() > 0x7F) {
            isPureAscii = false;
            break;
        }
    }
    const int minLen = isPureAscii ? 3 : 2;
    if (q.size() < minLen) {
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
                     if (!m_dialogueRequest.isCurrent(seq)) return;
                     m_dialogueSearching = false;
                     m_dialogueHits = ok ? res.value(QStringLiteral("hits")).toList() : QVariantList{};
                     emit dialogueHitsChanged();
                 });
}

void HubClient::clearDialogueHits() {
    m_dialogueRequest.invalidate();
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
    const uint64_t seq = m_scrapbookRequest.begin();
    callRpcAsync(QStringLiteral("scrapbook.list"), params, 6000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && m_scrapbookRequest.isCurrent(seq)) {
            m_scrapbookFrames = res.value(QStringLiteral("frames")).toList();
            emit scrapbookChanged();
        }
    });
}

void HubClient::deleteScrapbookFrame(int id) {
    if (id <= 0) return;
    callRpcAsync(QStringLiteral("scrapbook.delete"), {{QStringLiteral("id"), id}}, 5000, [this, id](bool ok, const QVariantMap &) {
        if (ok) {
            bool mutated = false;
            for (int i = m_scrapbookFrames.size() - 1; i >= 0; --i) {
                if (m_scrapbookFrames[i].toMap().value(QStringLiteral("id")).toInt() == id) {
                    m_scrapbookFrames.removeAt(i);
                    mutated = true;
                }
            }
            if (mutated) {
                m_scrapbookRequest.invalidate();
                emit scrapbookChanged();
            }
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
    const uint64_t seq = m_similarRequest.begin();
    QVariantMap params;
    if (!mediaPath.trimmed().isEmpty()) params[QStringLiteral("path")] = mediaPath.trimmed();
    if (!hex.trimmed().isEmpty()) params[QStringLiteral("hex")] = hex.trimmed();
    params[QStringLiteral("limit")] = std::clamp(limit, 1, 16);
    callRpcAsync(QStringLiteral("library.similar_color"), params, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (!m_similarRequest.isCurrent(seq)) return;
        m_similarColorItems = ok ? res.value(QStringLiteral("items")).toList() : QVariantList{};
        emit similarColorChanged();
    });
}

void HubClient::clearSimilarColorFilms() {
    m_similarRequest.invalidate();
    if (!m_similarColorItems.isEmpty()) {
        m_similarColorItems.clear();
        emit similarColorChanged();
    }
}

void HubClient::searchLibraryFts(const QString &query, int limit) {
    const QString q = query.trimmed();
    if (q.isEmpty()) {
        m_searchRequest.invalidate();
        m_lastSearchKey.clear();
        if (!m_searchResults.isEmpty() || !m_searchResultsQuery.isEmpty()) {
            m_searchResults.clear();
            m_searchResultsQuery.clear();
            emit searchResultsChanged();
        }
        return;
    }
    const int clampedLimit = std::clamp(limit, 1, 100);
    const QString key = QString::number(clampedLimit) + QLatin1Char('\n') + q;
    if (m_lastSearchTimer.isValid() && m_lastSearchTimer.elapsed() < 500 && m_lastSearchKey == key) {
        return;
    }
    m_lastSearchKey = key;
    m_lastSearchTimer.restart();

    const uint64_t seq = m_searchRequest.begin();
    QVariantMap params;
    params[QStringLiteral("query")] = q;
    params[QStringLiteral("limit")] = clampedLimit;
    params[QStringLiteral("summary")] = true;
    callRpcAsync(QStringLiteral("library.list"), params, 5000, [this, seq, q](bool ok, const QVariantMap &res) {
        if (!m_searchRequest.isCurrent(seq)) return;
        m_searchResults = ok ? res.value(QStringLiteral("items")).toList() : QVariantList{};
        m_searchResultsQuery = ok ? q : QString();
        emit searchResultsChanged();
    }, [this, seq]() { return !m_searchRequest.isCurrent(seq); });
}

void HubClient::clearSearchResults() {
    m_searchRequest.invalidate();
    m_lastSearchKey.clear();
    if (!m_searchResults.isEmpty() || !m_searchResultsQuery.isEmpty()) {
        m_searchResults.clear();
        m_searchResultsQuery.clear();
        emit searchResultsChanged();
    }
}

void HubClient::refreshCacheStats() {
    const uint64_t seq = m_cacheStatsRequest.begin();
    callRpcAsync(QStringLiteral("cache.stats"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && m_cacheStatsRequest.isCurrent(seq) && res.value(QStringLiteral("ok")).toBool()) {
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

void HubClient::searchOnlineSubtitles(const QString &query,
                                      const QString &language,
                                      const QString &provider,
                                      const QString &mediaPath,
                                      int sourceId) {
    const uint64_t seq = m_onlineSubtitleSearchRequest.begin();
    m_onlineSubtitleSearching = true;
    m_onlineSubtitleError.clear();
    emit onlineSubtitlesChanged();

    QVariantMap params;
    const QString trimmedQuery = query.trimmed();
    if (!trimmedQuery.isEmpty()) {
        params[QStringLiteral("query")] = trimmedQuery;
    }
    params[QStringLiteral("language")] = language.trimmed().isEmpty() ? QStringLiteral("all") : language.trimmed();
    params[QStringLiteral("provider")] = provider.trimmed().isEmpty() ? QStringLiteral("all") : provider.trimmed();
    if (!mediaPath.trimmed().isEmpty()) {
        params[QStringLiteral("mediaPath")] = UrlSanitizer::redact(mediaPath.trimmed());
    }
    if (sourceId > 0) {
        params[QStringLiteral("sourceId")] = sourceId;
    }
    params[QStringLiteral("limit")] = 25;

    callRpcAsync(
        QStringLiteral("subtitles.search"),
        params,
        20000,
        [this, seq](bool ok, const QVariantMap &res) {
            if (!m_onlineSubtitleSearchRequest.isCurrent(seq)) return;
            m_onlineSubtitleSearching = false;
            if (!ok) {
                m_onlineSubtitleResults.clear();
                m_onlineSubtitleError = QStringLiteral("无法连接到 luma-hub 字幕搜索服务");
                emit onlineSubtitlesChanged();
                return;
            }
            m_onlineSubtitleResults = res.value(QStringLiteral("results")).toList();
            m_onlineSubtitleNeedsSetup = res.value(QStringLiteral("needsSetup")).toBool();
            m_onlineSubtitleSetupMessage = res.value(QStringLiteral("setupMessage")).toString();
            m_onlineSubtitleDerivedQuery = res.value(QStringLiteral("derivedQuery")).toString();
            m_onlineSubtitleError = res.value(QStringLiteral("error")).toString();
            emit onlineSubtitlesChanged();
        },
        [this, seq]() { return !m_onlineSubtitleSearchRequest.isCurrent(seq); });
}

void HubClient::downloadOnlineSubtitle(const QVariantMap &candidate, bool asSecondary) {
    const uint64_t seq = m_onlineSubtitleDownloadRequest.begin();
    m_onlineSubtitleDownloading = true;
    m_onlineSubtitleError.clear();
    emit onlineSubtitlesChanged();

    QVariantMap params;
    params[QStringLiteral("provider")] = candidate.value(QStringLiteral("provider")).toString();
    params[QStringLiteral("subtitleId")] = candidate.value(QStringLiteral("id")).toString();
    params[QStringLiteral("filename")] = candidate.value(QStringLiteral("filename")).toString();
    params[QStringLiteral("format")] = candidate.value(QStringLiteral("format")).toString();
    params[QStringLiteral("language")] = candidate.value(QStringLiteral("language")).toString();
    if (candidate.contains(QStringLiteral("sourceId"))) {
        params[QStringLiteral("sourceId")] = candidate.value(QStringLiteral("sourceId")).toInt();
    }
    if (candidate.contains(QStringLiteral("itemId"))) {
        params[QStringLiteral("itemId")] = candidate.value(QStringLiteral("itemId")).toString();
    }
    if (candidate.contains(QStringLiteral("mediaSourceId"))) {
        params[QStringLiteral("mediaSourceId")] = candidate.value(QStringLiteral("mediaSourceId")).toString();
    }
    if (candidate.contains(QStringLiteral("streamIndex"))) {
        params[QStringLiteral("streamIndex")] = candidate.value(QStringLiteral("streamIndex")).toInt();
    }
    if (candidate.contains(QStringLiteral("remoteSubtitleId"))) {
        params[QStringLiteral("remoteSubtitleId")] = candidate.value(QStringLiteral("remoteSubtitleId")).toString();
    }

    callRpcAsync(
        QStringLiteral("subtitles.download"),
        params,
        25000,
        [this, seq, asSecondary](bool ok, const QVariantMap &res) {
            if (!m_onlineSubtitleDownloadRequest.isCurrent(seq)) return;
            m_onlineSubtitleDownloading = false;
            const bool rpcOk = ok && res.value(QStringLiteral("ok")).toBool();
            const QString localPath = res.value(QStringLiteral("localPath")).toString();
            const QString err = rpcOk
                                    ? QString()
                                    : (res.value(QStringLiteral("error")).toString().isEmpty()
                                           ? QStringLiteral("字幕下载失败")
                                           : res.value(QStringLiteral("error")).toString());
            if (!rpcOk || localPath.isEmpty()) {
                m_onlineSubtitleError = err;
                emit onlineSubtitlesChanged();
                emit onlineSubtitleDownloaded(false, QString(), asSecondary, err);
                emit toastMessage(err, true);
                return;
            }
            emit onlineSubtitlesChanged();
            emit onlineSubtitleDownloaded(true, localPath, asSecondary, QString());
        });
}

void HubClient::clearOnlineSubtitles() {
    m_onlineSubtitleSearchRequest.invalidate();
    if (!m_onlineSubtitleResults.isEmpty() || m_onlineSubtitleSearching || !m_onlineSubtitleError.isEmpty() || m_onlineSubtitleNeedsSetup) {
        m_onlineSubtitleResults.clear();
        m_onlineSubtitleSearching = false;
        m_onlineSubtitleError.clear();
        m_onlineSubtitleNeedsSetup = false;
        m_onlineSubtitleSetupMessage.clear();
        emit onlineSubtitlesChanged();
    }
}

void HubClient::refreshSubtitleProviderConfig() {
    const uint64_t seq = m_subtitleConfigRequest.begin();
    callRpcAsync(QStringLiteral("subtitles.config_get"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (!ok || !m_subtitleConfigRequest.isCurrent(seq) || !res.value(QStringLiteral("ok")).toBool()) return;
        const bool configured = res.value(QStringLiteral("apiKeyConfigured")).toBool();
        if (m_onlineSubtitleApiKeyConfigured != configured) {
            m_onlineSubtitleApiKeyConfigured = configured;
            emit subtitleProviderConfigChanged();
        }
    });
}

void HubClient::savePublicSubtitleApiKey(const QString &apiKey, const QString &baseUrl) {
    QVariantMap params;
    params[QStringLiteral("apiKey")] = apiKey.trimmed();
    if (!baseUrl.trimmed().isEmpty()) {
        params[QStringLiteral("baseUrl")] = baseUrl.trimmed();
    }
    callRpcAsync(QStringLiteral("subtitles.config_set"), params, 8000, [this](bool ok, const QVariantMap &res) {
        if (ok && res.value(QStringLiteral("ok")).toBool()) {
            m_onlineSubtitleApiKeyConfigured = res.value(QStringLiteral("apiKeyConfigured")).toBool();
            if (m_onlineSubtitleApiKeyConfigured) {
                m_onlineSubtitleNeedsSetup = false;
                m_onlineSubtitleSetupMessage.clear();
            }
            emit subtitleProviderConfigChanged();
            emit onlineSubtitlesChanged();
            const QString warn = res.value(QStringLiteral("warning")).toString();
            emit toastMessage(
                warn.isEmpty()
                    ? (m_onlineSubtitleApiKeyConfigured ? QStringLiteral("OpenSubtitles API Key 已安全保存")
                                                        : QStringLiteral("已清除 OpenSubtitles API Key"))
                    : warn,
                false);
        } else {
            const QString err = res.value(QStringLiteral("error")).toString();
            emit toastMessage(err.isEmpty() ? QStringLiteral("保存字幕 API Key 失败") : err, true);
        }
    });
}

} // namespace luma
