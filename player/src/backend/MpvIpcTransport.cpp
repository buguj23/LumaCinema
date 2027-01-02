#include "backend/MpvIpcTransport.hpp"
#include "backend/MpvIpcProtocol.hpp"

#include <QFileInfo>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QPointer>
#include <QTimer>

namespace luma {

namespace {
constexpr int kMaxQueuedCommands = 512;
constexpr qint64 kMaxReadBufferBytes = 2 * 1024 * 1024;
constexpr int kConnectPollIntervalMs = 120;
} // namespace

MpvIpcTransport::MpvIpcTransport(QObject *parent)
    : QObject(parent) {
    m_connectTimer = new QTimer(this);
    m_connectTimer->setInterval(kConnectPollIntervalMs);
    connect(m_connectTimer, &QTimer::timeout, this, &MpvIpcTransport::ensureConnected);
}

MpvIpcTransport::~MpvIpcTransport() {
    disconnectSocket(true);
}

void MpvIpcTransport::connectToSocket(const QString &ipcPath) {
    disconnectSocket(true);
    m_ipcPath = ipcPath;
    m_active = !ipcPath.isEmpty();
    m_connectedOnce = false;
    if (m_active) {
        m_connectTimer->start();
        ensureConnected();
    }
}

void MpvIpcTransport::disconnectSocket(bool failPending) {
    m_active = false;
    m_connectedOnce = false;
    m_ipcPath.clear();
    m_connectTimer->stop();
    m_writeQueue.clear();
    m_readBuffer.clear();
    if (m_socket) {
        m_socket->disconnect(this);
        m_socket->abort();
        m_socket->deleteLater();
        m_socket = nullptr;
    }
    if (failPending) {
        failAllPending(QStringLiteral("disconnected"));
    } else {
        m_pendingReplies.clear();
    }
}

bool MpvIpcTransport::isConnected() const {
    return m_socket && m_socket->state() == QLocalSocket::ConnectedState;
}

uint64_t MpvIpcTransport::sendCommand(const QJsonArray &command, ReplyCallback onReply) {
    if (!m_active && !isConnected()) {
        if (onReply) {
            onReply(QJsonValue(), QStringLiteral("not_connected"));
        }
        return 0;
    }
    QJsonObject obj;
    obj.insert(QStringLiteral("command"), command);
    uint64_t reqId = 0;
    if (onReply) {
        reqId = ++m_nextRequestId;
        obj.insert(QStringLiteral("request_id"), static_cast<qint64>(reqId));
        m_pendingReplies.insert(reqId, std::move(onReply));
    }
    QByteArray line = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    line.append('\n');

    if (m_writeQueue.size() < kMaxQueuedCommands) {
        m_writeQueue.append(std::move(line));
    }
    ensureConnected();
    flushQueue();
    return reqId;
}

uint64_t MpvIpcTransport::getPropertyAsync(const QString &name, ReplyCallback onReply) {
    return sendCommand(QJsonArray{QStringLiteral("get_property"), name}, std::move(onReply));
}

uint64_t MpvIpcTransport::setPropertyAsync(const QString &name, const QJsonValue &value, ReplyCallback onReply) {
    return sendCommand(QJsonArray{QStringLiteral("set_property"), name, value}, std::move(onReply));
}

bool MpvIpcTransport::queryPropertySync(const QString &name, int timeoutMs, QJsonValue *dataOut) {
    if (!isConnected()) return false;
    const uint64_t reqId = ++m_nextRequestId;
    QJsonObject obj{
        {QStringLiteral("command"), QJsonArray{QStringLiteral("get_property"), name}},
        {QStringLiteral("request_id"), static_cast<qint64>(reqId)},
    };
    QByteArray line = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    line.append('\n');
    m_socket->write(line);
    m_socket->flush();
    if (!m_socket->waitForReadyRead(timeoutMs)) {
        return false;
    }
    while (m_socket->canReadLine()) {
        const QByteArray raw = m_socket->readLine().trimmed();
        if (raw.isEmpty()) continue;
        const QJsonObject reply = QJsonDocument::fromJson(raw).object();
        if (static_cast<uint64_t>(reply.value(QStringLiteral("request_id")).toInteger(0)) == reqId) {
            if (dataOut) {
                *dataOut = reply.value(QStringLiteral("data"));
            }
            return reply.value(QStringLiteral("error")).toString() == QLatin1String("success");
        }
        processIncomingLine(raw);
    }
    return false;
}

void MpvIpcTransport::sendRawCommandNoReply(const QByteArray &jsonLine) {
    if (!isConnected()) return;
    m_socket->write(jsonLine);
    m_socket->flush();
}

void MpvIpcTransport::subscribeObservedProperties() {
    if (!m_active || m_ipcPath.isEmpty()) return;
    ensureConnected();
    if (!isConnected()) return;
    static const QByteArray observations = MpvIpcProtocol::observationBatch();
    m_socket->write(observations);
    m_socket->flush();
}

void MpvIpcTransport::ensureConnected() {
    if (!m_active || m_ipcPath.isEmpty()) {
        m_connectTimer->stop();
        return;
    }
    if (isConnected()) {
        m_connectTimer->stop();
        return;
    }
    if (!QFileInfo::exists(m_ipcPath)) {
        return;
    }
    if (!m_socket) {
        m_socket = new QLocalSocket(this);
        connect(m_socket, &QLocalSocket::connected, this, [this]() {
            m_connectTimer->stop();
            m_connectedOnce = true;
            flushQueue();
            subscribeObservedProperties();
            emit connected();
        });
        connect(m_socket, &QLocalSocket::readyRead, this, &MpvIpcTransport::onReadyRead);
        connect(m_socket, &QLocalSocket::disconnected, this, [this]() {
            m_readBuffer.clear();
            emit disconnected();
            if (m_active && !m_connectTimer->isActive()) {
                m_connectTimer->start();
            }
        });
    }
    if (m_socket->state() == QLocalSocket::UnconnectedState) {
        m_socket->connectToServer(m_ipcPath);
    }
}

void MpvIpcTransport::flushQueue() {
    if (!isConnected()) return;
    while (!m_writeQueue.isEmpty()) {
        m_socket->write(m_writeQueue.takeFirst());
    }
    m_socket->flush();
}

void MpvIpcTransport::onReadyRead() {
    if (!m_socket || !m_active) return;
    m_readBuffer.append(m_socket->readAll());
    if (m_readBuffer.size() > kMaxReadBufferBytes) {
        m_readBuffer.clear();
        return;
    }

    const qsizetype lastNl = m_readBuffer.lastIndexOf('\n');
    if (lastNl < 0) {
        return;
    }

    // Detach complete frames into a local buffer and leave only any trailing
    // incomplete fragment in m_readBuffer before re-entrant dispatch.
    QByteArray batch = std::move(m_readBuffer);
    m_readBuffer.clear();
    const qsizetype trailingStart = lastNl + 1;
    if (trailingStart < batch.size()) {
        m_readBuffer = QByteArray(batch.constData() + trailingStart, batch.size() - trailingStart);
    }

    const char *const data = batch.constData();
    QPointer<MpvIpcTransport> guard(this);
    QLocalSocket *const activeSocket = m_socket;
    qsizetype readPos = 0;
    while (readPos <= lastNl) {
        if (!guard || !m_active || m_socket != activeSocket) {
            break;
        }
        const qsizetype nl = batch.indexOf('\n', readPos);
        if (nl < 0 || nl > lastNl) {
            break;
        }
        qsizetype lineStart = readPos;
        qsizetype lineEnd = nl;
        while (lineStart < lineEnd
               && (data[lineStart] == ' ' || data[lineStart] == '\t' || data[lineStart] == '\r')) {
            ++lineStart;
        }
        while (lineEnd > lineStart
               && (data[lineEnd - 1] == ' ' || data[lineEnd - 1] == '\t' || data[lineEnd - 1] == '\r')) {
            --lineEnd;
        }
        readPos = nl + 1;
        if (lineStart >= lineEnd) {
            continue;
        }

        // Zero-copy view into the detached local batch buffer.
        const QByteArray lineView = QByteArray::fromRawData(data + lineStart, lineEnd - lineStart);
        processIncomingLine(lineView);
    }
}

void MpvIpcTransport::processIncomingLine(const QByteArray &line) {
    QJsonParseError parseErr{};
    const QJsonDocument doc = QJsonDocument::fromJson(line, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        return;
    }
    const QJsonObject obj = doc.object();

    // 1. Correlated request_id reply
    if (obj.contains(QStringLiteral("request_id"))) {
        const uint64_t reqId = static_cast<uint64_t>(obj.value(QStringLiteral("request_id")).toInteger(0));
        auto it = m_pendingReplies.find(reqId);
        if (it != m_pendingReplies.end()) {
            ReplyCallback cb = std::move(it.value());
            m_pendingReplies.erase(it);
            const QString err = obj.value(QStringLiteral("error")).toString();
            const QJsonValue data = obj.value(QStringLiteral("data"));
            if (cb) {
                cb(data, err);
            }
            return;
        }
    }

    // 2. Event dispatch
    const QString eventName = obj.value(QStringLiteral("event")).toString();
    if (eventName.isEmpty()) {
        return;
    }

    if (eventName == QLatin1String("property-change")) {
        const int rid = MpvIpcProtocol::propertyId(obj);
        if (rid > 0) {
            QString propName = obj.value(QStringLiteral("name")).toString();
            if (propName.isEmpty()) {
                propName = MpvIpcProtocol::propertyName(rid);
            }
            emit propertyChanged(rid, propName, obj.value(QStringLiteral("data")));
        }
        return;
    }

    emit lifecycleEvent(eventName, obj);
    if (eventName == QLatin1String("file-loaded")) {
        emit fileLoaded();
    } else if (eventName == QLatin1String("end-file")) {
        emit endFile(obj.value(QStringLiteral("reason")).toString(),
                     obj.value(QStringLiteral("file_error")).toString());
    } else if (eventName == QLatin1String("seek")) {
        emit seekStarted();
    } else if (eventName == QLatin1String("playback-restart")) {
        emit playbackRestarted();
    }
}

void MpvIpcTransport::failAllPending(const QString &reason) {
    if (m_pendingReplies.isEmpty()) return;
    auto pending = std::move(m_pendingReplies);
    m_pendingReplies.clear();
    for (auto it = pending.begin(); it != pending.end(); ++it) {
        if (it.value()) {
            it.value()(QJsonValue(), reason);
        }
    }
}

} // namespace luma
