#include "verify/VerificationTransport.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QEventLoop>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <functional>
#include <iostream>
#include <memory>
#include <vector>

namespace {

int failures = 0;
int checks = 0;

void expect(bool condition, const char *message) {
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "[FAIL] " << message << '\n';
    }
}

bool waitUntil(const std::function<bool()> &condition, int timeoutMs = 2000) {
    QElapsedTimer elapsed;
    elapsed.start();
    while (!condition() && elapsed.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QThread::msleep(1);
    }
    return condition();
}

QByteArray request(int identifier = 1) {
    return QJsonDocument(QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                    {QStringLiteral("id"), identifier},
                                    {QStringLiteral("method"), QStringLiteral("echo")},
                                    {QStringLiteral("params"), QJsonObject{{QStringLiteral("value"), identifier}}}})
               .toJson(QJsonDocument::Compact) + '\n';
}

std::unique_ptr<QLocalSocket> connectClient(const QString &path) {
    auto client = std::make_unique<QLocalSocket>();
    client->connectToServer(path);
    expect(waitUntil([&] { return client->state() == QLocalSocket::ConnectedState; }), "client connected");
    return client;
}

QJsonObject response(QLocalSocket &socket) {
    expect(waitUntil([&] { return socket.canReadLine(); }), "response arrived");
    return QJsonDocument::fromJson(socket.readLine()).object();
}

luma::VerificationTransport::Handler echoHandler() {
    return [](const QString &method, const QJsonObject &params) {
        return QJsonObject{{QStringLiteral("method"), method}, {QStringLiteral("params"), params}};
    };
}

void testFramingAndYield(const QString &path) {
    auto limits = luma::VerificationTransport::Limits{};
    limits.requestsPerTurn = 2;
    int dispatched = 0;
    int dispatchedAtYield = -1;
    luma::VerificationTransport server([&](const QString &method, const QJsonObject &params) {
        ++dispatched;
        if (params.value(QStringLiteral("value")).toInt() == 0) {
            QTimer::singleShot(0, [&] { dispatchedAtYield = dispatched; });
        }
        return echoHandler()(method, params);
    }, limits);
    expect(server.listen(path), "framing server listening");
    auto client = connectClient(path);
    const QByteArray first = request(42);
    client->write(first.first(first.size() / 2));
    client->flush();
    QCoreApplication::processEvents();
    expect(!client->canReadLine(), "partial request not dispatched");
    client->write(first.mid(first.size() / 2));
    expect(response(*client).value(QStringLiteral("id")).toInt() == 42, "fragmented request keeps id");
    client->write("invalid-json\n\n");
    expect(response(*client).value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt() == -32700,
           "invalid JSON is reported");
    QByteArray batch;
    for (int index = 0; index < 50; ++index) batch.append(request(index));
    client->write(batch);
    const int beforeBatch = dispatched;
    for (int index = 0; index < 50; ++index) {
        expect(response(*client).value(QStringLiteral("id")).toInt(-1) == index, "batch remains ordered across yields");
    }
    expect(dispatchedAtYield > beforeBatch && dispatchedAtYield <= beforeBatch + limits.requestsPerTurn,
           "batch yields to other events within per-turn request quota");
    expect(server.activeClientCount() == 1, "persistent client retained");
}

void testAdmissionAndCleanup(const QString &path) {
    luma::VerificationTransport server(echoHandler());
    expect(server.listen(path), "admission server listening");
    std::vector<std::unique_ptr<QLocalSocket>> clients;
    for (int index = 0; index < server.limits().clients; ++index) clients.push_back(connectClient(path));
    expect(waitUntil([&] { return server.activeClientCount() == 16; }), "sixteen clients admitted");
    auto overflow = connectClient(path);
    expect(waitUntil([&] { return overflow->state() == QLocalSocket::UnconnectedState; }), "seventeenth client rejected");
    expect(server.activeClientCount() == 16, "connection count bounded");
    clients.front()->abort();
    expect(waitUntil([&] { return server.activeClientCount() == 15; }), "disconnected client releases slot");
    auto replacement = connectClient(path);
    replacement->write(request());
    expect(response(*replacement).value(QStringLiteral("id")).toInt() == 1, "released slot reusable");
    for (auto &client : clients) client->abort();
    replacement->abort();
    expect(waitUntil([&] { return server.activeClientCount() == 0; }), "all client slots reclaimed");
    const qsizetype baseline = QDir(QStringLiteral("/proc/self/fd")).entryList(QDir::NoDotAndDotDot | QDir::AllEntries).size();
    for (int cycle = 0; cycle < 40; ++cycle) {
        auto client = connectClient(path);
        client->write(request());
        response(*client);
        client->abort();
        expect(waitUntil([&] { return server.activeClientCount() == 0; }), "connection-cycle slot reclaimed");
    }
    const qsizetype finalCount = QDir(QStringLiteral("/proc/self/fd")).entryList(QDir::NoDotAndDotDot | QDir::AllEntries).size();
    expect(finalCount == baseline, "forty connection cycles do not leak FDs");
    std::cout << "verification FD cycles=40 before=" << baseline << " after=" << finalCount << '\n';
    auto live = connectClient(path);
    server.close();
    expect(waitUntil([&] { return live->state() == QLocalSocket::UnconnectedState; }), "server close disconnects clients");
    expect(server.activeClientCount() == 0 && !server.isListening(), "server close releases ownership");
    expect(server.listen(path), "server can listen again after close");
}

void testDeadlines(const QString &path) {
    auto limits = luma::VerificationTransport::Limits{};
    limits.idleMs = 90;
    limits.requestMs = 60;
    luma::VerificationTransport server(echoHandler(), limits);
    expect(server.listen(path), "deadline server listening");
    auto idle = connectClient(path);
    expect(waitUntil([&] { return idle->state() == QLocalSocket::UnconnectedState; }), "idle client expires");
    auto trickle = connectClient(path);
    QElapsedTimer elapsed;
    elapsed.start();
    while (trickle->state() == QLocalSocket::ConnectedState && elapsed.elapsed() < 500) {
        trickle->write(" ");
        trickle->flush();
        const qint64 next = elapsed.elapsed() + 10;
        waitUntil([&] { return elapsed.elapsed() >= next; }, 30);
    }
    expect(trickle->state() == QLocalSocket::UnconnectedState && elapsed.elapsed() < 250,
           "trickle does not renew incomplete-frame deadline");
    auto malformed = connectClient(path);
    elapsed.restart();
    while (malformed->state() == QLocalSocket::ConnectedState && elapsed.elapsed() < 500) {
        malformed->write("invalid-json\n");
        malformed->flush();
        const qint64 next = elapsed.elapsed() + 10;
        waitUntil([&] { return elapsed.elapsed() >= next; }, 30);
        malformed->readAll();
    }
    expect(malformed->state() == QLocalSocket::UnconnectedState && elapsed.elapsed() < 250,
           "malformed complete requests do not renew idle lease");
    auto active = connectClient(path);
    for (int index = 0; index < 5; ++index) {
        active->write(request(index));
        expect(response(*active).value(QStringLiteral("id")).toInt(-1) == index, "valid requests renew idle lease");
        QElapsedTimer interval;
        interval.start();
        waitUntil([&] { return interval.elapsed() >= 40; }, 100);
    }
    expect(active->state() == QLocalSocket::ConnectedState, "valid persistent activity outlives original idle deadline");
}

void testByteLimits(const QString &path) {
    auto limits = luma::VerificationTransport::Limits{};
    limits.requestBytes = 256;
    luma::VerificationTransport server(echoHandler(), limits);
    expect(server.listen(path), "byte-limit server listening");
    auto client = connectClient(path);
    const QByteArray command = request();
    client->write(command.first(command.size() - 1) + QByteArray(256 - command.size() + 1, ' ') + '\n');
    expect(response(*client).value(QStringLiteral("id")).toInt() == 1, "exact request-byte boundary accepted");
    client->write(QByteArray(257, 'x'));
    expect(response(*client).value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt() == -32600,
           "over-limit partial request reports rejection");
    expect(waitUntil([&] { return client->state() == QLocalSocket::UnconnectedState; }), "over-limit client disconnected");
    auto batched = connectClient(path);
    QByteArray batch;
    for (int index = 0; index < 30; ++index) batch.append(request(index));
    expect(batch.size() > limits.requestBytes, "batch exceeds individual-frame quota");
    batched->write(batch);
    for (int index = 0; index < 30; ++index) {
        expect(response(*batched).value(QStringLiteral("id")).toInt(-1) == index, "multiple bounded frames are not mistaken for oversize frame");
    }
}

void testWriteBudgetAndDeadline(const QString &path) {
    auto limits = luma::VerificationTransport::Limits{};
    limits.pendingWriteBytes = 128;
    luma::VerificationTransport budgetServer([](const QString &, const QJsonObject &) {
        return QJsonObject{{QStringLiteral("payload"), QString(256, QLatin1Char('x'))}};
    }, limits);
    expect(budgetServer.listen(path), "write-budget server listening");
    auto overflow = connectClient(path);
    overflow->write(request());
    expect(waitUntil([&] { return overflow->state() == QLocalSocket::UnconnectedState; }), "oversized response cannot accumulate in output queue");
    budgetServer.close();
    limits.pendingWriteBytes = 8 * 1024 * 1024;
    limits.idleMs = 2000;
    limits.writeMs = 250;
    int dispatched = 0;
    luma::VerificationTransport deadlineServer([&](const QString &, const QJsonObject &) {
        ++dispatched;
        return QJsonObject{{QStringLiteral("payload"), QString(65536, QLatin1Char('x'))}};
    }, limits);
    expect(deadlineServer.listen(path), "write-deadline server listening");
    auto slow = connectClient(path);
    slow->setReadBufferSize(1);
    QByteArray batch;
    for (int index = 0; index < 64; ++index) batch.append(request(index));
    slow->write(batch);
    expect(waitUntil([&] { return dispatched == 64; }), "slow-reader test dispatches bounded responses");
    expect(waitUntil([&] { return deadlineServer.activeClientCount() == 0; }, 1500), "undrained output expires before idle lease");
}

void testReentrantClose(const QString &path) {
    luma::VerificationTransport *owner = nullptr;
    luma::VerificationTransport server([&](const QString &, const QJsonObject &) {
        owner->close();
        QCoreApplication::processEvents();
        return QJsonObject{};
    });
    owner = &server;
    expect(server.listen(path), "reentrant-close server listening");
    auto client = connectClient(path);
    client->write(request());
    expect(waitUntil([&] { return client->state() == QLocalSocket::UnconnectedState; }), "callback may close transport without stale-client access");
}

}

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    QTemporaryDir directory;
    expect(directory.isValid(), "private test directory created");
    const QString path = directory.filePath(QStringLiteral("verify.sock"));
    testFramingAndYield(path);
    testAdmissionAndCleanup(path);
    testDeadlines(path);
    testByteLimits(path);
    testWriteBudgetAndDeadline(path);
    testReentrantClose(path);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    std::cout << "verification_transport_tests: " << checks - failures << " passed, " << failures << " failed\n";
    return failures == 0 ? 0 : 1;
}
