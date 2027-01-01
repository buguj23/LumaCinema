#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QObject>
#include <QString>
#include <cstdint>
#include <functional>

class QLocalSocket;
class QTimer;

namespace luma {

// Unified asynchronous JSON-IPC transport for stock mpv subprocesses.
// Handles persistent Unix socket lifecycle, ordered command queueing,
// request_id reply correlation, 36-property observation dispatch, and
// mpv lifecycle events (file-loaded, end-file, seek, playback-restart).
class MpvIpcTransport : public QObject {
    Q_OBJECT

public:
    using ReplyCallback = std::function<void(const QJsonValue &data, const QString &error)>;

    explicit MpvIpcTransport(QObject *parent = nullptr);
    ~MpvIpcTransport() override;

    void connectToSocket(const QString &ipcPath);
    void disconnectSocket(bool failPending = true);

    bool isConnected() const;
    bool isActive() const { return m_active; }
    QString socketPath() const { return m_ipcPath; }
    int pendingRequestCount() const { return static_cast<int>(m_pendingReplies.size()); }

    uint64_t sendCommand(const QJsonArray &command, ReplyCallback onReply = {});
    uint64_t getPropertyAsync(const QString &name, ReplyCallback onReply);
    uint64_t setPropertyAsync(const QString &name, const QJsonValue &value, ReplyCallback onReply = {});
    bool queryPropertySync(const QString &name, int timeoutMs, QJsonValue *dataOut);
    void sendRawCommandNoReply(const QByteArray &jsonLine);
    void subscribeObservedProperties();

    // Deterministic entry point for unit tests and socket readyRead processing.
    void processIncomingLine(const QByteArray &line);

signals:
    void connected();
    void disconnected();
    void propertyChanged(int propertyId, const QString &propertyName, const QJsonValue &data);
    void lifecycleEvent(const QString &eventName, const QJsonObject &payload);
    void fileLoaded();
    void endFile(const QString &reason, const QString &fileError);
    void seekStarted();
    void playbackRestarted();

private:
    void ensureConnected();
    void flushQueue();
    void onReadyRead();
    void failAllPending(const QString &reason);

    QLocalSocket *m_socket = nullptr;
    QTimer *m_connectTimer = nullptr;
    QString m_ipcPath;
    QByteArray m_readBuffer;
    QList<QByteArray> m_writeQueue;
    QHash<uint64_t, ReplyCallback> m_pendingReplies;
    uint64_t m_nextRequestId = 1000;
    bool m_active = false;
    bool m_connectedOnce = false;
};

} // namespace luma
