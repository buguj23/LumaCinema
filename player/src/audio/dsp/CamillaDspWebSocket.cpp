#include "audio/dsp/CamillaDspManager.hpp"

#include <QCryptographicHash>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QTcpSocket>
#include <cstring>

namespace luma {

// --- Lightweight RFC 6455 WebSocket Client over QTcpSocket ---

QByteArray CamillaDspManager::buildWebSocketTextFrame(const QByteArray &payload, const uint8_t maskKey[4]) {
    QByteArray frame;
    const uint64_t len = static_cast<uint64_t>(payload.size());
    frame.reserve(static_cast<int>(len + 14));
    frame.append(static_cast<char>(0x81)); // FIN=1, opcode=0x1 (text)
    if (len < 126u) {
        frame.append(static_cast<char>(0x80u | static_cast<uint8_t>(len)));
    } else if (len <= 0xFFFFu) {
        frame.append(static_cast<char>(0x80u | 126u));
        frame.append(static_cast<char>((len >> 8) & 0xFFu));
        frame.append(static_cast<char>(len & 0xFFu));
    } else {
        frame.append(static_cast<char>(0x80u | 127u));
        for (int shift = 56; shift >= 0; shift -= 8) {
            frame.append(static_cast<char>((len >> shift) & 0xFFu));
        }
    }
    for (int i = 0; i < 4; ++i) {
        frame.append(static_cast<char>(maskKey[i]));
    }
    for (int i = 0; i < payload.size(); ++i) {
        frame.append(static_cast<char>(static_cast<uint8_t>(payload.at(i)) ^ maskKey[i & 3]));
    }
    return frame;
}

bool CamillaDspManager::tryParseWebSocketFrame(QByteArray &inBuffer, uint8_t *opcodeOut, QByteArray *payloadOut) {
    if (inBuffer.size() < 2) return false;
    const auto *b = reinterpret_cast<const uint8_t *>(inBuffer.constData());
    const uint8_t opcode = b[0] & 0x0Fu;
    const bool masked = (b[1] & 0x80u) != 0;
    uint64_t payloadLen = b[1] & 0x7Fu;
    qsizetype pos = 2;

    if (payloadLen == 126u) {
        if (inBuffer.size() < pos + 2) return false;
        payloadLen = (static_cast<uint64_t>(b[pos]) << 8) | static_cast<uint64_t>(b[pos + 1]);
        pos += 2;
    } else if (payloadLen == 127u) {
        if (inBuffer.size() < pos + 8) return false;
        payloadLen = 0;
        for (int i = 0; i < 8; ++i) {
            payloadLen = (payloadLen << 8) | static_cast<uint64_t>(b[pos + i]);
        }
        pos += 8;
    }
    if (payloadLen > 4u * 1024u * 1024u) {
        inBuffer.clear();
        return false;
    }
    const qsizetype maskBytes = masked ? 4 : 0;
    const qsizetype totalLen = pos + maskBytes + static_cast<qsizetype>(payloadLen);
    if (inBuffer.size() < totalLen) return false;

    uint8_t mask[4]{0, 0, 0, 0};
    if (masked) {
        std::memcpy(mask, b + pos, 4);
        pos += 4;
    }

    QByteArray out = inBuffer.mid(pos, static_cast<qsizetype>(payloadLen));
    if (masked) {
        for (qsizetype i = 0; i < out.size(); ++i) {
            out[i] = static_cast<char>(static_cast<uint8_t>(out[i]) ^ mask[i & 3]);
        }
    }
    inBuffer.remove(0, totalLen);

    if (opcodeOut) *opcodeOut = opcode;
    if (payloadOut) *payloadOut = std::move(out);
    return true;
}

void CamillaDspManager::startWebSocketConnect() {
    if (!m_status.running || m_status.wsPort == 0) {
        m_wsRetryTimer->stop();
        return;
    }
    if (m_ws && (m_ws->state() == QAbstractSocket::ConnectedState
                 || m_ws->state() == QAbstractSocket::ConnectingState)) {
        return;
    }
    resetWebSocket();
    m_ws = new QTcpSocket(this);
    connect(m_ws, &QTcpSocket::connected, this, &CamillaDspManager::onWsConnected);
    connect(m_ws, &QTcpSocket::readyRead, this, &CamillaDspManager::onWsReadyRead);
    connect(m_ws, &QTcpSocket::disconnected, this, [this]() {
        m_status.wsConnected = false;
        m_status.active = false;
        m_wsHandshakeDone = false;
        m_pollTimer->stop();
        if (m_status.running && !m_wsRetryTimer->isActive()) {
            m_wsRetryTimer->start();
        }
        emitStatus();
    });
    m_ws->connectToHost(QHostAddress::LocalHost, m_status.wsPort);
}

void CamillaDspManager::resetWebSocket() {
    m_wsHandshakeDone = false;
    m_wsReadBuf.clear();
    m_wsExpectedAccept.clear();
    if (m_ws) {
        m_ws->disconnect(this);
        m_ws->abort();
        m_ws->deleteLater();
        m_ws = nullptr;
    }
}

void CamillaDspManager::onWsConnected() {
    if (!m_ws) return;
    QByteArray nonce(16, Qt::Uninitialized);
    for (int i = 0; i < 16; ++i) {
        nonce[i] = static_cast<char>(QRandomGenerator::global()->bounded(256));
    }
    const QByteArray keyB64 = nonce.toBase64();
    const QByteArray magic = keyB64 + QByteArrayLiteral("258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    m_wsExpectedAccept = QString::fromLatin1(
        QCryptographicHash::hash(magic, QCryptographicHash::Sha1).toBase64());

    const QByteArray req = QByteArrayLiteral("GET / HTTP/1.1\r\nHost: 127.0.0.1:")
                         + QByteArray::number(m_status.wsPort)
                         + QByteArrayLiteral("\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ")
                         + keyB64
                         + QByteArrayLiteral("\r\nSec-WebSocket-Version: 13\r\n\r\n");
    m_ws->write(req);
    m_ws->flush();
}

void CamillaDspManager::onWsReadyRead() {
    if (!m_ws) return;
    m_wsReadBuf.append(m_ws->readAll());
    if (m_wsReadBuf.size() > 1024 * 1024) {
        resetWebSocket();
        return;
    }

    if (!m_wsHandshakeDone) {
        const int hdrEnd = m_wsReadBuf.indexOf("\r\n\r\n");
        if (hdrEnd < 0) return;
        const QByteArray hdrs = m_wsReadBuf.left(hdrEnd);
        m_wsReadBuf.remove(0, hdrEnd + 4);

        const bool is101 = hdrs.startsWith("HTTP/1.1 101");
        const bool acceptOk = hdrs.contains(m_wsExpectedAccept.toLatin1());
        if (!is101 || !acceptOk) {
            resetWebSocket();
            return;
        }
        m_wsHandshakeDone = true;
        m_status.wsConnected = true;
        m_wsRetryTimer->stop();
        pollTelemetry();
        syncPollTimer(false);
        if (m_status.running && !m_status.active && m_routeTimer && !m_routeTimer->isActive()) {
            m_routeElapsed.restart();
            m_routeTimer->start();
        }
        emitStatus();
    }

    uint8_t opcode = 0;
    QByteArray payload;
    while (tryParseWebSocketFrame(m_wsReadBuf, &opcode, &payload)) {
        if (opcode == 0x1u) { // Text
            handleWsTextMessage(payload);
        } else if (opcode == 0x9u && m_ws) { // Ping -> Pong
            uint8_t mk[4]{0x12, 0x34, 0x56, 0x78};
            QByteArray pong = buildWebSocketTextFrame(payload, mk);
            pong[0] = static_cast<char>(0x8Au);
            m_ws->write(pong);
            m_ws->flush();
        } else if (opcode == 0x8u) { // Close
            resetWebSocket();
            return;
        }
    }
}

namespace {
QByteArray makeMaskedWebSocketTextFrame(const QByteArray &jsonText) {
    uint8_t maskKey[4];
    const quint32 r = QRandomGenerator::global()->generate();
    maskKey[0] = static_cast<uint8_t>((r >> 24) & 0xFFu);
    maskKey[1] = static_cast<uint8_t>((r >> 16) & 0xFFu);
    maskKey[2] = static_cast<uint8_t>((r >> 8) & 0xFFu);
    maskKey[3] = static_cast<uint8_t>(r & 0xFFu);
    return CamillaDspManager::buildWebSocketTextFrame(jsonText, maskKey);
}
} // namespace

void CamillaDspManager::sendWebSocketJson(const QByteArray &jsonText) {
    if (!m_ws || !m_wsHandshakeDone || m_ws->state() != QAbstractSocket::ConnectedState) {
        return;
    }
    m_ws->write(makeMaskedWebSocketTextFrame(jsonText));
    m_ws->flush();
}

void CamillaDspManager::pollTelemetry() {
    if (!m_status.wsConnected || !m_ws || !m_wsHandshakeDone
        || m_ws->state() != QAbstractSocket::ConnectedState) {
        return;
    }
    QByteArray batch;
    batch.reserve(128);
    batch.append(makeMaskedWebSocketTextFrame(QByteArrayLiteral("\"GetState\"")));
    batch.append(makeMaskedWebSocketTextFrame(QByteArrayLiteral("\"GetProcessingLoad\"")));
    batch.append(makeMaskedWebSocketTextFrame(QByteArrayLiteral("\"GetBufferLevel\"")));
    m_ws->write(batch);
    m_ws->flush();
}

QByteArray CamillaDspManager::buildSetConfigCommand(const QString &yaml) {
    return QJsonDocument(QJsonObject{{QStringLiteral("SetConfig"), yaml}})
        .toJson(QJsonDocument::Compact);
}

QByteArray CamillaDspManager::buildSetVolumeCommand(double volumeDb) {
    const double clamped = std::clamp(volumeDb, -150.0, 50.0);
    return QJsonDocument(QJsonObject{{QStringLiteral("SetVolume"), clamped}})
        .toJson(QJsonDocument::Compact);
}

void CamillaDspManager::handleWsTextMessage(const QByteArray &msg) {
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(msg, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return;
    }
    const QJsonObject obj = doc.object();
    bool changed = false;

    if (obj.contains(QStringLiteral("GetState"))) {
        const QJsonObject r = obj.value(QStringLiteral("GetState")).toObject();
        const QString val = r.value(QStringLiteral("value")).toString();
        if (!val.isEmpty() && m_status.stateString != val) {
            m_status.stateString = val;
            changed = true;
        }
    }
    if (obj.contains(QStringLiteral("GetProcessingLoad"))) {
        const QJsonObject r = obj.value(QStringLiteral("GetProcessingLoad")).toObject();
        const double load = r.value(QStringLiteral("value")).toDouble(0.0);
        if (std::abs(load - m_status.processingLoadPct) > 0.1) {
            m_status.processingLoadPct = load;
            changed = true;
        }
    }
    if (obj.contains(QStringLiteral("GetBufferLevel"))) {
        const QJsonObject r = obj.value(QStringLiteral("GetBufferLevel")).toObject();
        const int lvl = r.value(QStringLiteral("value")).toInt(0);
        if (lvl != m_status.bufferLevelFrames) {
            m_status.bufferLevelFrames = lvl;
            changed = true;
        }
    }
    if (obj.contains(QStringLiteral("SetConfig"))) {
        const QJsonObject r = obj.value(QStringLiteral("SetConfig")).toObject();
        const QString res = r.value(QStringLiteral("result")).toString();
        m_pendingLiveReloadAck = false;
        if (res.compare(QStringLiteral("Ok"), Qt::CaseInsensitive) == 0) {
            m_liveReloadFallbackAttempted = false;
            ++m_status.liveReloadCount;
            if (!m_status.lastError.isEmpty()) {
                m_status.lastError.clear();
            }
            changed = true;
        } else {
            QString detail = r.value(QStringLiteral("value")).toString().trimmed();
            if (detail.isEmpty()) {
                detail = r.value(QStringLiteral("error")).toString().trimmed();
            }
            m_status.lastError = detail.isEmpty()
                                     ? QStringLiteral("CamillaDSP rejected live SetConfig reload (%1)")
                                           .arg(res.isEmpty() ? QStringLiteral("Error") : res)
                                     : QStringLiteral("CamillaDSP live SetConfig error: %1").arg(detail);
            emit processError(m_status.lastError);
            changed = true;
            scheduleControlledRestartFallback();
        }
    }
    if (obj.contains(QStringLiteral("SetVolume"))) {
        const QJsonObject r = obj.value(QStringLiteral("SetVolume")).toObject();
        const QString res = r.value(QStringLiteral("result")).toString();
        if (res.compare(QStringLiteral("Ok"), Qt::CaseInsensitive) == 0) {
            if (!m_status.lastError.isEmpty()) {
                m_status.lastError.clear();
                changed = true;
            }
        } else {
            QString detail = r.value(QStringLiteral("value")).toString().trimmed();
            if (detail.isEmpty()) {
                detail = r.value(QStringLiteral("error")).toString().trimmed();
            }
            m_status.lastError = detail.isEmpty()
                                     ? QStringLiteral("CamillaDSP rejected live SetVolume update (%1)")
                                           .arg(res.isEmpty() ? QStringLiteral("Error") : res)
                                     : QStringLiteral("CamillaDSP live SetVolume error: %1").arg(detail);
            emit processError(m_status.lastError);
            changed = true;
            scheduleControlledRestartFallback();
        }
    }
    if (changed) {
        emitStatus();
    }
}


} // namespace luma
