#pragma once

#include <QJsonObject>
#include <QLocalServer>
#include <QObject>
#include <QSet>
#include <QString>

#include <functional>

namespace luma {

class VerificationTransport : public QObject {
public:
    struct Limits {
        int clients = 16;
        qint64 requestBytes = 1024 * 1024;
        qint64 pendingWriteBytes = 1024 * 1024;
        int requestsPerTurn = 16;
        int idleMs = 30000;
        int requestMs = 10000;
        int writeMs = 5000;
    };
    using Handler = std::function<QJsonObject(const QString &, const QJsonObject &)>;

    explicit VerificationTransport(Handler handler, QObject *parent = nullptr);
    VerificationTransport(Handler handler, Limits limits, QObject *parent = nullptr);
    ~VerificationTransport() override;

    bool listen(const QString &socketPath);
    void close();
    bool isListening() const { return m_server.isListening(); }
    QString errorString() const { return m_server.errorString(); }
    qsizetype activeClientCount() const { return m_clients.size(); }
    const Limits &limits() const { return m_limits; }

private:
    class Client;
    void acceptConnections();

    QLocalServer m_server;
    QSet<Client *> m_clients;
    Handler m_handler;
    Limits m_limits;
};

}
