#include "core/HwDecRouter.hpp"
#include "core/UrlSanitizer.hpp"
#include "ipc/HubClient.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QTimer>
#include <iostream>

using namespace luma;

namespace {

int g_failures = 0;

void expect(bool cond, const char *msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    } else {
        std::cout << "[PASS] " << msg << "\n";
    }
}

void testUrlSanitizer() {
    expect(UrlSanitizer::redact(QStringLiteral("https://admin:hunter2@nas.local:5244/dav/a.mkv?api_key=xyz&static=true")) ==
               QStringLiteral("https://nas.local:5244/dav/a.mkv?static=true"),
           "UrlSanitizer strips Basic Auth user:pass and api_key while preserving non-secret params");
    expect(UrlSanitizer::redact(QStringLiteral("/home/user/Movies/Dune.mkv")) ==
               QStringLiteral("/home/user/Movies/Dune.mkv"),
           "UrlSanitizer leaves local filesystem paths untouched");
}

void testHwDecRouter() {
    const auto h264Direct = HwDecRouter::decide(RenderBackendMode::CinemaDirectWaylandVk,
                                                QStringLiteral("h264 (H.264 / AVC)"), true, true);
    expect(h264Direct.hwdecOption.startsWith(QStringLiteral("nvdec")),
           "HwDecRouter routes H.264 on NVIDIA Direct HDR to nvdec chain (anti-corruption)");

    const auto hevcDirect = HwDecRouter::decide(RenderBackendMode::CinemaDirectWaylandVk,
                                                QStringLiteral("hevc"), true, true);
    expect(hevcDirect.hwdecOption.startsWith(QStringLiteral("vulkan")),
           "HwDecRouter routes HEVC on NVIDIA Direct HDR to vulkan chain");

    const auto embeddedNv = HwDecRouter::decide(RenderBackendMode::EmbeddedQtGL,
                                                QStringLiteral("hevc"), true, true);
    expect(embeddedNv.hwdecOption.startsWith(QStringLiteral("nvdec")),
           "HwDecRouter routes Embedded Qt GL on NVIDIA to nvdec zero-copy interop");

    const auto embeddedMesa = HwDecRouter::decide(RenderBackendMode::EmbeddedQtGL,
                                                  QStringLiteral("hevc"), false, true);
    expect(embeddedMesa.hwdecOption.startsWith(QStringLiteral("vaapi")),
           "HwDecRouter routes Embedded Qt GL on non-NVIDIA to vaapi EGL interop");
}

void testHubClientDelayedResponseAndStaleOrder() {
    const QString sockPath = UrlSanitizer::privateRuntimeDir() +
                             QStringLiteral("/luma-ctest-%1.sock").arg(QCoreApplication::applicationPid());
    QLocalServer::removeServer(sockPath);

    QLocalServer srv;
    expect(srv.listen(sockPath), "Mock Unix RPC server listens cleanly");

    QObject::connect(&srv, &QLocalServer::newConnection, &srv, [&srv]() {
        while (QLocalSocket *c = srv.nextPendingConnection()) {
            QObject::connect(c, &QLocalSocket::readyRead, c, [c]() {
                const QByteArray raw = c->readLine();
                const QJsonObject req = QJsonDocument::fromJson(raw).object();
                const QString method = req.value(QStringLiteral("method")).toString();
                const QJsonObject params = req.value(QStringLiteral("params")).toObject();
                const int id = req.value(QStringLiteral("id")).toInt();

                if (method == QStringLiteral("slow.ping")) {
                    // Deliberately delay 1400ms (> 1.0s!) to verify the old 1.0s early-break bug is DEAD!
                    QTimer::singleShot(1400, c, [c, id]() {
                        QByteArray resp = QStringLiteral("{\"jsonrpc\":\"2.0\",\"id\":%1,\"result\":{\"delayed\":true}}\n")
                                              .arg(id)
                                              .toUtf8();
                        c->write(resp);
                        c->flush();
                    });
                } else if (method == QStringLiteral("library.list")) {
                    const QString q = params.value(QStringLiteral("query")).toString();
                    // First query "slow_old" takes 500ms; second query "fast_new" responds in 30ms.
                    // HubClient sequence counter MUST ignore "slow_old" when it arrives late!
                    const int delayMs = (q == QStringLiteral("slow_old")) ? 500 : 30;
                    QTimer::singleShot(delayMs, c, [c, id, q]() {
                        QByteArray resp = QStringLiteral("{\"jsonrpc\":\"2.0\",\"id\":%1,\"result\":{\"items\":[{\"title\":\"%2\"}]}}\n")
                                              .arg(id)
                                              .arg(q)
                                              .toUtf8();
                        c->write(resp);
                        c->flush();
                    });
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    HubClient client;
    client.setSocketPath(sockPath);

    // Test 1: 1.4s delayed RPC with 4.0s timeout MUST succeed!
    bool delayedOk = false;
    bool delayedPayload = false;
    QEventLoop loop1;
    QTimer guard1;
    guard1.setSingleShot(true);
    QObject::connect(&guard1, &QTimer::timeout, &loop1, &QEventLoop::quit);
    guard1.start(4500);

    client.callRpcRawForTest(QStringLiteral("slow.ping"), {}, 4000, [&](bool ok, const QVariantMap &res) {
        delayedOk = ok;
        delayedPayload = res.value(QStringLiteral("delayed")).toBool();
        loop1.quit();
    });
    loop1.exec();
    expect(delayedOk && delayedPayload, "HubClient survives 1.4s delayed response without 1.0s early disconnect");

    // Test 2: Out-of-order response protection (slow old search MUST NOT overwrite newer fast search!)
    client.refreshLibrary(QStringLiteral("slow_old"), QStringLiteral("all"), QString());
    QTimer::singleShot(40, &client, [&client]() {
        client.refreshLibrary(QStringLiteral("fast_new"), QStringLiteral("all"), QString());
    });
    QEventLoop loop2;
    QTimer::singleShot(850, &loop2, &QEventLoop::quit);
    loop2.exec();

    const QVariantList items = client.libraryItems();
    const QString winner = items.isEmpty() ? QString() : items.first().toMap().value(QStringLiteral("title")).toString();
    expect(winner == QStringLiteral("fast_new"),
           "HubClient sequence counter drops stale out-of-order library.list response");

    srv.close();
    QFile::remove(sockPath);
}

} // namespace

int main(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    testUrlSanitizer();
    testHwDecRouter();
    testHubClientDelayedResponseAndStaleOrder();
    return g_failures == 0 ? 0 : 1;
}
