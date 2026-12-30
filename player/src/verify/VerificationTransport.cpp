#include "verify/VerificationTransport.hpp"

#include <QJsonDocument>
#include <QLocalSocket>
#include <QPointer>
#include <QTimer>
#include <algorithm>
#include <utility>

namespace luma {

class VerificationTransport::Client : public QObject {
public:
    Client(QLocalSocket *socket, Handler handler, Limits limits, QObject *parent)
        : QObject(parent), m_socket(socket), m_handler(std::move(handler)), m_limits(limits) {
        m_socket->setParent(this);
        m_socket->setReadBufferSize(std::min<qint64>(65536, m_limits.requestBytes + 1));
        for (QTimer *timer : {&m_idle, &m_request, &m_write}) {
            timer->setSingleShot(true);
            timer->setTimerType(Qt::PreciseTimer);
            connect(timer, &QTimer::timeout, this, [this] { m_socket->abort(); });
        }
        connect(m_socket, &QLocalSocket::readyRead, this, [this] { drain(); });
        connect(m_socket, &QLocalSocket::bytesWritten, this, [this] {
            if (m_socket->bytesToWrite() == 0) m_write.stop();
        });
        m_idle.start(m_limits.idleMs);
    }

    void scheduleDrain() {
        if (m_scheduled || m_closing) return;
        m_scheduled = true;
        QTimer::singleShot(0, this, [this] {
            m_scheduled = false;
            drain();
        });
    }

private:
    bool send(const QJsonObject &response) {
        QByteArray bytes = QJsonDocument(response).toJson(QJsonDocument::Compact);
        bytes.append('\n');
        if (bytes.size() > m_limits.pendingWriteBytes
            || m_socket->bytesToWrite() > m_limits.pendingWriteBytes - bytes.size()) {
            m_closing = true;
            m_socket->abort();
            return false;
        }
        if (!m_write.isActive()) m_write.start(m_limits.writeMs);
        if (m_socket->write(bytes) != bytes.size()) {
            m_closing = true;
            m_socket->abort();
            return false;
        }
        return true;
    }

    void rejectOversize() {
        m_closing = true;
        m_idle.stop();
        m_request.stop();
        m_buffer.clear();
        send(QJsonObject{
            {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
            {QStringLiteral("id"), QJsonValue::Null},
            {QStringLiteral("error"), QJsonObject{
                {QStringLiteral("code"), -32600},
                {QStringLiteral("message"), QStringLiteral("Request exceeds byte limit")}}}});
        m_socket->disconnectFromServer();
    }

    void drain() {
        if (m_draining || m_closing || m_socket->state() != QLocalSocket::ConnectedState) return;
        m_draining = true;
        QPointer<Client> guard(this);
        int processed = 0;
        while (processed < m_limits.requestsPerTurn) {
            const qsizetype newline = m_buffer.indexOf('\n');
            if (newline < 0) {
                if (m_buffer.size() > m_limits.requestBytes) {
                    rejectOversize();
                    break;
                }
                if (m_socket->bytesAvailable() == 0) break;
                const qint64 remaining = m_limits.requestBytes + 1 - m_buffer.size();
                const QByteArray bytes = m_socket->read(std::min<qint64>(65536, remaining));
                if (bytes.isEmpty()) break;
                m_buffer.append(bytes);
                if (!m_request.isActive()) m_request.start(m_limits.requestMs);
                continue;
            }
            if (newline > m_limits.requestBytes) {
                rejectOversize();
                break;
            }
            const QByteArray line = m_buffer.left(newline).trimmed();
            m_buffer.remove(0, newline + 1);
            m_request.stop();
            ++processed;
            if (line.isEmpty()) continue;
            QJsonParseError error{};
            const QJsonDocument document = QJsonDocument::fromJson(line, &error);
            QJsonObject response{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")}};
            if (error.error != QJsonParseError::NoError || !document.isObject()) {
                response.insert(QStringLiteral("error"), QJsonObject{
                    {QStringLiteral("code"), -32700},
                    {QStringLiteral("message"), QStringLiteral("Invalid JSON")}});
            } else {
                const QJsonObject request = document.object();
                response.insert(QStringLiteral("id"), request.value(QStringLiteral("id")));
                const Handler handler = m_handler;
                const QJsonObject result = handler(request.value(QStringLiteral("method")).toString(),
                                                  request.value(QStringLiteral("params")).toObject());
                if (!guard) return;
                if (m_socket->state() != QLocalSocket::ConnectedState) break;
                response.insert(QStringLiteral("result"), result);
            }
            if (error.error == QJsonParseError::NoError && document.isObject()) {
                m_idle.start(m_limits.idleMs);
            }
            if (!send(response)) break;
        }
        m_draining = false;
        if (!m_closing && m_socket->state() == QLocalSocket::ConnectedState) {
            if (!m_buffer.isEmpty() && !m_request.isActive()) m_request.start(m_limits.requestMs);
            if (m_socket->bytesAvailable() > 0 || m_buffer.contains('\n')) scheduleDrain();
        }
    }

    QLocalSocket *m_socket;
    Handler m_handler;
    Limits m_limits;
    QByteArray m_buffer;
    QTimer m_idle;
    QTimer m_request;
    QTimer m_write;
    bool m_scheduled = false;
    bool m_draining = false;
    bool m_closing = false;
};

VerificationTransport::VerificationTransport(Handler handler, QObject *parent)
    : VerificationTransport(std::move(handler), Limits{}, parent) {}

VerificationTransport::VerificationTransport(Handler handler, Limits limits, QObject *parent)
    : QObject(parent), m_handler(std::move(handler)), m_limits(limits) {
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    m_server.setMaxPendingConnections(m_limits.clients);
    m_server.setListenBacklogSize(m_limits.clients);
    connect(&m_server, &QLocalServer::newConnection, this, [this] { acceptConnections(); });
}

VerificationTransport::~VerificationTransport() {
    close();
}

bool VerificationTransport::listen(const QString &socketPath) {
    return m_server.listen(socketPath);
}

void VerificationTransport::close() {
    m_server.close();
    const auto clients = std::exchange(m_clients, {});
    for (Client *client : clients) delete client;
}

void VerificationTransport::acceptConnections() {
    while (QLocalSocket *socket = m_server.nextPendingConnection()) {
        if (m_clients.size() >= m_limits.clients) {
            socket->abort();
            delete socket;
            continue;
        }
        auto *client = new Client(socket, m_handler, m_limits, this);
        m_clients.insert(client);
        connect(socket, &QLocalSocket::disconnected, this, [this, client] {
            m_clients.remove(client);
            client->deleteLater();
        });
        client->scheduleDrain();
    }
}

}
