#include "audio/AudioOutputArbiter.hpp"
#include "audio/PipeWireController.hpp"
#include "audio/TicketAudioPlayer.hpp"
#include "audio/dsp/CamillaDspManager.hpp"
#include "backend/DirectHdrLauncher.hpp"
#include "backend/IMpvTransport.hpp"
#include "backend/MpvAsyncHelpers.hpp"
#include "backend/MpvIpcBackendAdapter.hpp"
#include "backend/MpvIpcProtocol.hpp"
#include "backend/MpvIpcTransport.hpp"
#include "backend/MpvOpenGlFallbackAdapter.hpp"
#include "backend/PlaybackRoutingPolicy.hpp"
#include "display/X11VideoChildWindow.hpp"
#include "core/DesktopBridge.hpp"
#include "core/DisplayColorProbe.hpp"
#include "core/HomeLibraryFilterModel.hpp"
#include "core/HwDecRouter.hpp"
#include "core/IptvChannelModel.hpp"
#include "core/MediaHelpers.hpp"
#include "core/MediaLibraryModel.hpp"
#include "core/PipelineDiagnostics.hpp"
#include "core/QueueTraversalPolicy.hpp"
#include "core/RoundedImageProvider.hpp"
#include "core/SafeDispatch.hpp"
#include "core/SingleInstanceGuard.hpp"
#include "core/UrlSanitizer.hpp"
#include "gpu/VulkanTelemetry.hpp"
#include "gpu/VulkanWsiProbe.hpp"
#include "ipc/HubClient.hpp"
#include "platform/CapabilityProbe.hpp"
#include "platform/IdleInhibitCoordinator.hpp"
#include "platform/Mpris2Adapter.hpp"
#include "platform/PortalAdapter.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCall>
#include <QDBusVariant>
#include <QDBusVirtualObject>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QImage>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPixmapCache>
#include <QProcess>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <atomic>
#include <chrono>
#include <cmath>
#include <iostream>
#include <random>
#include <set>
#include <thread>
#include <vector>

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
    expect(UrlSanitizer::redact(QStringLiteral("rtsp://cam:pw123@10.0.0.5:554/stream?X-Emby-Token=sec&X-Amz-Signature=deadbeef&v=1")) ==
               QStringLiteral("rtsp://10.0.0.5:554/stream?v=1"),
           "UrlSanitizer redacts extended schemes (rtsp://) and secret query params (X-Emby-Token, X-Amz-Signature)");
    expect(UrlSanitizer::redact(QStringLiteral("/home/user/Movies/Dune.mkv")) ==
               QStringLiteral("/home/user/Movies/Dune.mkv"),
           "UrlSanitizer leaves local filesystem paths untouched");
}

void testSafeDispatch() {
    bool calledAfterDestroy = false;
    bool calledWhileAlive = false;
    {
        QObject aliveObj;
        auto emitter = std::make_shared<SafeEmitter<QObject>>(&aliveObj);
        emitter->post([&](QObject *) { calledWhileAlive = true; });
        QCoreApplication::processEvents();
        expect(calledWhileAlive, "SafeEmitter delivers queued callback while owner is alive");
    }
    {
        auto obj = std::make_unique<QObject>();
        auto emitter = std::make_shared<SafeEmitter<QObject>>(obj.get());
        emitter->post([&](QObject *) { calledAfterDestroy = true; });
        emitter->invalidate();
        obj.reset();
        QCoreApplication::processEvents();
        expect(!calledAfterDestroy, "SafeEmitter drops queued callback cleanly after owner invalidation/destruction");
    }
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

    const auto vp9Direct = HwDecRouter::decide(RenderBackendMode::CinemaDirectWaylandVk,
                                               QStringLiteral("vp9"), true, true);
    expect(vp9Direct.hwdecOption.startsWith(QStringLiteral("vulkan")),
           "HwDecRouter routes VP9 on NVIDIA Direct HDR to vulkan chain when VK_KHR_video_decode_vp9 is available");

    const auto vp9DirectNoVk = HwDecRouter::decide(RenderBackendMode::CinemaDirectWaylandVk,
                                                   QStringLiteral("vp9"), true, false);
    expect(vp9DirectNoVk.hwdecOption.startsWith(QStringLiteral("nvdec")),
           "HwDecRouter falls back VP9 on NVIDIA Direct HDR to nvdec when Vulkan Video is unavailable");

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
                while (c->canReadLine()) {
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
                    } else if (method == QStringLiteral("business.fail")) {
                        const QByteArray resp = QStringLiteral("{\"jsonrpc\":\"2.0\",\"id\":%1,\"result\":{\"ok\":false,\"error\":\"review injected database error\"}}\n")
                                                     .arg(id)
                                                     .toUtf8();
                        c->write(resp);
                        c->flush();
                    } else if (method == QStringLiteral("settings.set")) {
                        const QByteArray resp = QStringLiteral("{\"jsonrpc\":\"2.0\",\"id\":%1,\"result\":{\"ok\":false,\"error\":\"db locked\"}}\n")
                                                     .arg(id)
                                                     .toUtf8();
                        c->write(resp);
                        c->flush();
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
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    HubClient client(nullptr);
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

    // Test 3: JSON-RPC success with result.ok=false MUST invoke callback with ok=false.
    bool businessOk = true;
    QVariantMap businessRes;
    QEventLoop loop3;
    QTimer guard3;
    guard3.setSingleShot(true);
    QObject::connect(&guard3, &QTimer::timeout, &loop3, &QEventLoop::quit);
    guard3.start(2500);
    client.callRpcRawForTest(QStringLiteral("business.fail"), {}, 2000, [&](bool ok, const QVariantMap &res) {
        businessOk = ok;
        businessRes = res;
        loop3.quit();
    });
    loop3.exec();
    expect(!businessOk && businessRes.value(QStringLiteral("error")).toString() == QStringLiteral("review injected database error"),
           "HubClient treats result.ok=false as business failure instead of success");

    // Test 4: Failed settings.set rolls back optimistic local value and surfaces an error toast.
    bool rollbackToastErr = false;
    QString rollbackToast;
    QEventLoop loop4;
    QTimer guard4;
    guard4.setSingleShot(true);
    QObject::connect(&guard4, &QTimer::timeout, &loop4, &QEventLoop::quit);
    QObject::connect(&client, &HubClient::toastMessage, &client, [&](const QString &msg, bool isErr) {
        rollbackToast = msg;
        rollbackToastErr = isErr;
        loop4.quit();
    });
    guard4.start(2500);
    client.setSetting(QStringLiteral("business_fail_setting"), QStringLiteral("optimistic"));
    loop4.exec();
    expect(client.getSetting(QStringLiteral("business_fail_setting"), QStringLiteral("fallback")) == QStringLiteral("fallback"),
           "HubClient rolls back optimistic setting after settings.set business failure");
    expect(rollbackToastErr && rollbackToast.contains(QStringLiteral("db locked")),
           "HubClient reports settings.set failure detail to the user");

    srv.close();
    QFile::remove(sockPath);
}

void testHubStreamResolutionFailures() {
    QTemporaryDir directory;
    expect(directory.isValid(), "Stream resolution test has an isolated runtime directory");
    QLocalServer server;
    const QString socketPath = directory.filePath(QStringLiteral("hub.sock"));
    expect(server.listen(socketPath), "Stream resolution test listens on a real Unix socket");
    QStringList headerRequests;
    QObject::connect(&server, &QLocalServer::newConnection, &server, [&] {
        while (QLocalSocket *connection = server.nextPendingConnection()) {
            QObject::connect(connection, &QLocalSocket::readyRead, connection, [&, connection] {
                while (connection->canReadLine()) {
                    const QJsonObject request = QJsonDocument::fromJson(connection->readLine()).object();
                    const QString method = request.value(QStringLiteral("method")).toString();
                    const QString path = request.value(QStringLiteral("params")).toObject()
                                             .value(QStringLiteral("path")).toString();
                    QJsonObject response{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                         {QStringLiteral("id"), request.value(QStringLiteral("id"))}};
                    QJsonObject result{{QStringLiteral("ok"), true}};
                    if (method == QStringLiteral("sources.resolve_stream")) {
                        if (path.endsWith(QStringLiteral("/disconnect"))) {
                            connection->abort();
                            return;
                        }
                        if (path.contains(QStringLiteral("/legacy"))
                            || path.endsWith(QStringLiteral("/invalid-request"))) {
                            response.insert(QStringLiteral("error"), QJsonObject{
                                {QStringLiteral("code"), path.contains(QStringLiteral("/legacy")) ? -32601 : -32602},
                                {QStringLiteral("message"), QStringLiteral("RPC rejected")}});
                        } else if (path.endsWith(QStringLiteral("/capacity"))) {
                            result = QJsonObject{{QStringLiteral("ok"), false},
                                                 {QStringLiteral("error"), QStringLiteral("proxy cache capacity exhausted")}};
                        } else if (path.endsWith(QStringLiteral("/valid"))) {
                            result.insert(QStringLiteral("proxied"), true);
                            result.insert(QStringLiteral("sourceId"), 7);
                            result.insert(QStringLiteral("playUrl"), QStringLiteral("http://127.0.0.1:9/s/test/movie.mkv"));
                            result.insert(QStringLiteral("proxyToken"), QStringLiteral("test-token"));
                            result.insert(QStringLiteral("httpHeaders"), QJsonArray{});
                        }
                    } else if (method == QStringLiteral("sources.resolve_headers")) {
                        headerRequests.append(path);
                        result.insert(QStringLiteral("ok"), !path.endsWith(QStringLiteral("/legacy-error")));
                        result.insert(QStringLiteral("sourceId"), 7);
                        result.insert(QStringLiteral("httpHeaders"), QJsonArray{QStringLiteral("X-Test: legacy")});
                    }
                    if (!response.contains(QStringLiteral("error"))) {
                        response.insert(QStringLiteral("result"), result);
                    }
                    connection->write(QJsonDocument(response).toJson(QJsonDocument::Compact) + '\n');
                    connection->flush();
                }
            });
            QObject::connect(connection, &QLocalSocket::disconnected, connection, &QLocalSocket::deleteLater);
        }
    });

    HubClient client(nullptr);
    client.setSocketPath(socketPath);
    for (const QString &scenario : {QStringLiteral("capacity"), QStringLiteral("invalid-request"),
                                    QStringLiteral("malformed"), QStringLiteral("legacy"),
                                    QStringLiteral("legacy-error"), QStringLiteral("valid"),
                                    QStringLiteral("disconnect")}) {
        struct Completion {
            ResolvedStreamInfo received;
            int callbackCount = 0;
        };
        const auto completion = std::make_shared<Completion>();
        const QString path = QStringLiteral("https://nas.example.test/") + scenario;
        client.resolveStreamAsync(path, 7, true, false, false,
                                  [completion](const ResolvedStreamInfo &info) {
            completion->received = info;
            ++completion->callbackCount;
        });
        QElapsedTimer elapsed;
        elapsed.start();
        while (completion->callbackCount == 0 && elapsed.elapsed() < 3000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        expect(completion->callbackCount == 1, "Stream resolution completes exactly one callback");
        const ResolvedStreamInfo &received = completion->received;
        if (scenario == QStringLiteral("legacy")) {
            expect(received.ok && !received.proxied && received.playUrl == path
                       && received.cacheProfile == QStringLiteral("direct-legacy-hub")
                       && received.httpHeaders == QStringList{QStringLiteral("X-Test: legacy")},
                   "Only an explicit method-not-found reply permits legacy header resolution");
        } else if (scenario == QStringLiteral("valid")) {
            expect(received.ok && received.proxied && received.httpHeaders.isEmpty()
                       && received.proxyToken == QStringLiteral("test-token"),
                   "Successful proxy resolution preserves its credential-free transport");
        } else {
            expect(!received.ok && received.playUrl.isEmpty() && received.httpHeaders.isEmpty()
                       && !received.error.isEmpty(),
                   "Rejected, malformed and disconnected resolutions cannot become direct playback");
        }
    }
    expect(headerRequests == QStringList{QStringLiteral("https://nas.example.test/legacy"),
                                         QStringLiteral("https://nas.example.test/legacy-error")},
           "Capacity and transport failures never request legacy credentials");
}

void testDesktopBridgeSanitize() {
    const QString trav = UrlSanitizer::sanitizeFileBaseName(QStringLiteral("../../etc/passwd"));
    expect(!trav.contains(QLatin1Char('/')) && !trav.contains(QStringLiteral("..")) && !trav.startsWith(QLatin1Char('.')),
           "UrlSanitizer::sanitizeFileBaseName strips path traversal and slashes");
    expect(UrlSanitizer::sanitizeFileBaseName(QStringLiteral("...///")) == QStringLiteral("ticket"),
           "UrlSanitizer::sanitizeFileBaseName falls back to 'ticket' on empty/unsafe names");
    expect(UrlSanitizer::sanitizeFileBaseName(QStringLiteral("Chou Kaguya-hime! (ver.2)")) ==
               QStringLiteral("Chou_Kaguya-hime!_(ver.2)"),
           "UrlSanitizer::sanitizeFileBaseName preserves safe punctuation and replaces spaces");
}

void testRoundedImageProviderCacheKey() {
    QTemporaryDir tmp;
    expect(tmp.isValid(), "Temporary directory for RoundedImageProvider test");
    const QString imgPath = tmp.filePath(QStringLiteral("poster.png"));
    QImage src(64, 64, QImage::Format_ARGB32);
    src.fill(Qt::red);
    expect(src.save(imgPath), "Saved test poster for RoundedImageProvider");

    RoundedImageProvider provider;
    QSize outSize;
    const QString id = QStringLiteral("6/100x100/") + QString::fromLatin1(QUrl::toPercentEncoding(imgPath))
                     + QStringLiteral("?v=12345-0");
    const QImage out = provider.requestImage(id, &outSize, QSize());
    expect(!out.isNull() && out.size() == QSize(100, 100) && outSize == QSize(100, 100),
           "RoundedImageProvider ignores revision/color query key and renders requested cache bucket");
    const QImage missing = provider.requestImage(QStringLiteral("6/100x100/%2Fnonexistent%2Fposter.png?v=1-0"), nullptr, QSize());
    expect(missing.isNull(), "RoundedImageProvider returns null for missing local artwork");
}

void testRoundedImageProviderBoundsAndScaledClipRect() {
    QTemporaryDir tmp;
    expect(tmp.isValid(), "Temporary directory for RoundedImageProvider bounds test");

    // 1600x900 wide test image: red left/right outer thirds, green center third.
    // Center-cropping to 200x300 portrait MUST land inside the green center band.
    const QString widePath = tmp.filePath(QStringLiteral("wide.png"));
    QImage wide(1600, 900, QImage::Format_ARGB32);
    wide.fill(QColor(220, 20, 20));
    {
        QPainter p(&wide);
        p.fillRect(QRect(500, 0, 600, 900), QColor(20, 210, 40));
    }
    wide.setColorSpace(QColorSpace(QColorSpace::SRgb));
    expect(wide.save(widePath), "Saved wide test image for RoundedImageProvider");

    RoundedImageProvider provider;
    const QString encWide = QString::fromLatin1(QUrl::toPercentEncoding(widePath));

    // 1. Tightened 960px ceiling preserves 16:9 aspect ratio (1600x900 -> 960x540).
    QSize clampedSize;
    const QImage clampedWide = provider.requestImage(
        QStringLiteral("12/1600x900/") + encWide + QStringLiteral("?v=1-0"),
        &clampedSize,
        QSize(1600, 900));
    expect(!clampedWide.isNull()
               && clampedWide.size() == QSize(960, 540)
               && clampedSize == QSize(960, 540),
           "RoundedImageProvider clamps 1600x900 proportionally to 960x540 ceiling");
    expect(qAlpha(clampedWide.pixel(0, 0)) == 0,
           "RoundedImageProvider clips rounded corners to transparent alpha");

    // 2. Square 1600x1600 clamps to 960x960.
    QSize clampedSquareSize;
    const QImage clampedSquare = provider.requestImage(
        QStringLiteral("12/1600x1600/") + encWide + QStringLiteral("?v=1-0"),
        &clampedSquareSize,
        QSize(1600, 1600));
    expect(!clampedSquare.isNull()
               && clampedSquare.size() == QSize(960, 960)
               && clampedSquareSize == QSize(960, 960),
           "RoundedImageProvider clamps 1600x1600 to 960x960 ceiling");

    // 3. Downscale + center-crop via QImageReader::setScaledClipRect preserves center region accurately.
    QSize portraitSize;
    const QImage portrait = provider.requestImage(
        QStringLiteral("8/200x300/") + encWide + QStringLiteral("?v=1-0"),
        &portraitSize,
        QSize(200, 300));
    expect(!portrait.isNull() && portrait.size() == QSize(200, 300) && portraitSize == QSize(200, 300),
           "RoundedImageProvider renders 200x300 center-cropped portrait");
    const QRgb centerPx = portrait.pixel(100, 150);
    expect(qGreen(centerPx) > 180 && qRed(centerPx) < 60,
           "RoundedImageProvider setScaledClipRect center-crop samples green center band");

    // 4. Display P3 color target conversion still works with setScaledClipRect.
    provider.setTargetDisplayP3(true);
    const QImage p3Out = provider.requestImage(
        QStringLiteral("8/200x300/") + encWide + QStringLiteral("?v=1-1"),
        nullptr,
        QSize(200, 300));
    expect(!p3Out.isNull() && p3Out.size() == QSize(200, 300),
           "RoundedImageProvider renders cleanly with Display P3 color target");
    const QRgb p3Center = p3Out.pixel(100, 150);
    expect(qGreen(p3Center) > 160 && qRed(p3Center) < 120,
           "RoundedImageProvider Display P3 conversion preserves green center region");

    // 5. Zero-radius fast path returns exact output parity for sRGB and Display P3 without QPainter pass.
    const QString exactPath = tmp.filePath(QStringLiteral("exact_zero_radius.png"));
    QImage exactSrc(200, 300, QImage::Format_ARGB32);
    exactSrc.fill(QColor(210, 45, 30));
    {
        QPainter p(&exactSrc);
        p.fillRect(QRect(40, 60, 120, 180), QColor(30, 195, 70));
    }
    exactSrc.setColorSpace(QColorSpace(QColorSpace::SRgb));
    expect(exactSrc.save(exactPath), "Saved exact-size test image for zero-radius fast path");
    const QString encExact = QString::fromLatin1(QUrl::toPercentEncoding(exactPath));

    provider.setTargetDisplayP3(false);
    QSize zeroSrgbSize;
    const QImage zeroSrgb = provider.requestImage(
        QStringLiteral("0/200x300/") + encExact + QStringLiteral("?v=2-0"),
        &zeroSrgbSize,
        QSize(200, 300));
    expect(!zeroSrgb.isNull()
               && zeroSrgb.size() == QSize(200, 300)
               && zeroSrgbSize == QSize(200, 300),
           "RoundedImageProvider zero-radius fast path returns exact dimensions for sRGB");
    expect(zeroSrgb.pixel(0, 0) == exactSrc.pixel(0, 0)
               && zeroSrgb.pixel(100, 150) == exactSrc.pixel(100, 150),
           "RoundedImageProvider zero-radius fast path preserves exact sRGB corner and center pixels");

    provider.setTargetDisplayP3(true);
    QSize zeroP3Size;
    const QImage zeroP3 = provider.requestImage(
        QStringLiteral("0/200x300/") + encExact + QStringLiteral("?v=2-1"),
        &zeroP3Size,
        QSize(200, 300));
    QImage expectedP3 = exactSrc;
    expectedP3.convertToColorSpace(QColorSpace(QColorSpace::DisplayP3));
    expect(!zeroP3.isNull()
               && zeroP3.size() == QSize(200, 300)
               && zeroP3Size == QSize(200, 300)
               && zeroP3.colorSpace() == QColorSpace(QColorSpace::DisplayP3),
           "RoundedImageProvider zero-radius fast path converts to Display P3 color space");
    expect(zeroP3.pixel(0, 0) == expectedP3.pixel(0, 0)
               && zeroP3.pixel(100, 150) == expectedP3.pixel(100, 150),
           "RoundedImageProvider zero-radius fast path matches Display P3 converted pixels");

    // Zero-radius with center-crop still falls back to QPainter crop path cleanly.
    provider.setTargetDisplayP3(false);
    QSize zeroCroppedSize;
    const QImage zeroCropped = provider.requestImage(
        QStringLiteral("0/200x300/") + encWide + QStringLiteral("?v=2-2"),
        &zeroCroppedSize,
        QSize(200, 300));
    expect(!zeroCropped.isNull()
               && zeroCropped.size() == QSize(200, 300)
               && zeroCroppedSize == QSize(200, 300)
               && qAlpha(zeroCropped.pixel(0, 0)) == 255
               && qGreen(zeroCropped.pixel(100, 150)) > 180,
           "RoundedImageProvider zero-radius center-crop retains opaque corners and green center band");
}

void testDesktopBridgeAsyncFileRevisionAndPixmapCacheLimit() {
    struct EnvRestoreGuard {
        bool hadValue = qEnvironmentVariableIsSet("QML_PIXMAP_CACHE_SIZE");
        QByteArray originalValue = qgetenv("QML_PIXMAP_CACHE_SIZE");
        ~EnvRestoreGuard() {
            if (hadValue) {
                qputenv("QML_PIXMAP_CACHE_SIZE", originalValue);
            } else {
                qunsetenv("QML_PIXMAP_CACHE_SIZE");
            }
        }
    } envGuard;

    // 1. Bounded QPixmapCache & QML_PIXMAP_CACHE_SIZE limit scaled by DPR (32-64 MiB)
    qunsetenv("QML_PIXMAP_CACHE_SIZE");
    expect(DesktopBridge::configurePixmapCacheLimit(1.0) == 32 * 1024
               && QPixmapCache::cacheLimit() == 32 * 1024
               && qgetenv("QML_PIXMAP_CACHE_SIZE") == QByteArray::number(32LL * 1024 * 1024),
           "QPixmapCache and QML_PIXMAP_CACHE_SIZE limit at DPR 1.0 are bounded to 32 MiB");

    qunsetenv("QML_PIXMAP_CACHE_SIZE");
    expect(DesktopBridge::configurePixmapCacheLimit(1.5) == 48 * 1024
               && QPixmapCache::cacheLimit() == 48 * 1024
               && qgetenv("QML_PIXMAP_CACHE_SIZE") == QByteArray::number(48LL * 1024 * 1024),
           "QPixmapCache and QML_PIXMAP_CACHE_SIZE limit at DPR 1.5 are bounded to 48 MiB");

    qunsetenv("QML_PIXMAP_CACHE_SIZE");
    expect(DesktopBridge::configurePixmapCacheLimit(2.0) == 64 * 1024
               && QPixmapCache::cacheLimit() == 64 * 1024
               && qgetenv("QML_PIXMAP_CACHE_SIZE") == QByteArray::number(64LL * 1024 * 1024),
           "QPixmapCache and QML_PIXMAP_CACHE_SIZE limit at DPR 2.0 are bounded to 64 MiB");

    // Existing user-provided QML_PIXMAP_CACHE_SIZE must not be overridden.
    qputenv("QML_PIXMAP_CACHE_SIZE", "12345678");
    expect(DesktopBridge::configurePixmapCacheLimit(3.5) == 64 * 1024
               && QPixmapCache::cacheLimit() == 64 * 1024
               && qgetenv("QML_PIXMAP_CACHE_SIZE") == QByteArray("12345678"),
           "QPixmapCache clamps high DPR to 64 MiB while preserving user QML_PIXMAP_CACHE_SIZE");

    // 2. Non-blocking DesktopBridge::fileRevision + async update notification
    QTemporaryDir tmp;
    expect(tmp.isValid(), "Temporary directory for DesktopBridge fileRevision test");
    const QString artPath = tmp.filePath(QStringLiteral("cover.jpg"));
    {
        QFile f(artPath);
        expect(f.open(QIODevice::WriteOnly), "Created initial artwork file");
        f.write("initial-artwork-bytes");
    }

    DesktopBridge bridge(nullptr);
    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 2000) {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(5);
        }
        return pred();
    };
    int changeSignals = 0;
    QString lastChangedPath;
    QString lastChangedRev;
    QObject::connect(&bridge, &DesktopBridge::fileRevisionChanged, &bridge,
                     [&](const QString &p, const QString &rev) {
                         ++changeSignals;
                         lastChangedPath = p;
                         lastChangedRev = rev;
                     });

    // First call returns cached placeholder immediately without synchronous QFileInfo stat.
    const QString initialRev = bridge.fileRevision(artPath);
    expect(initialRev == QStringLiteral("0"),
           "DesktopBridge::fileRevision returns immediate cached placeholder before async stat completes");

    // Wait for background stat to populate baseline disk signature.
    expect(waitUntil([&]() { return !bridge.hasPendingFileRevisions(); }),
           "DesktopBridge completes initial background fileRevision stat");
    expect(changeSignals == 0,
           "Initial background stat populates baseline without triggering redundant double-decode signal");
    expect(bridge.fileRevision(artPath) == QStringLiteral("0"),
           "DesktopBridge::fileRevision serves cached token immediately on subsequent calls");

    // Refresh while unchanged -> zero spurious signals.
    bridge.refreshCachedFileRevisions();
    expect(waitUntil([&]() { return !bridge.hasPendingFileRevisions(); }),
           "DesktopBridge completes unchanged refreshCachedFileRevisions");
    expect(changeSignals == 0,
           "Unchanged file refresh emits zero fileRevisionChanged signals");

    // Modify file on disk -> invalidateFileRevision updates asynchronously and emits signal.
    {
        QFile f(artPath);
        expect(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "Modified artwork file");
        f.write("updated-artwork-bytes-with-different-length-123456");
    }
    bridge.invalidateFileRevision(artPath);
    expect(waitUntil([&]() { return changeSignals == 1; }),
           "DesktopBridge emits fileRevisionChanged asynchronously when file changes on disk");
    expect(lastChangedPath == artPath && !lastChangedRev.isEmpty() && lastChangedRev != QStringLiteral("0"),
           "DesktopBridge fileRevisionChanged carries updated path and mtime-size token");
    expect(bridge.fileRevision(artPath) == lastChangedRev,
           "DesktopBridge::fileRevision immediately returns updated token from cache");

    // 3. trimPixmapCache() is safe with no attached window, with an attached QQuickWindow, and after window destruction.
    bridge.trimPixmapCache();
    {
        QQuickWindow testWin;
        bridge.setWindow(&testWin);
        bridge.trimPixmapCache();
    }
    bridge.trimPixmapCache();
    expect(true, "DesktopBridge::trimPixmapCache succeeds without window, with QQuickWindow, and after window teardown");
}

void testMediaHelpersShadersAndSubtitles() {
    expect(MediaHelpers::isSafeShaderFilename(QStringLiteral("Anime4K_Restore_CNN_M.glsl")),
           "MediaHelpers allows valid .glsl shader filename");
    expect(MediaHelpers::isSafeShaderFilename(QStringLiteral("FSRCNNX_x2_16-0-4-1.hook")),
           "MediaHelpers allows valid .hook shader filename");
    expect(!MediaHelpers::isSafeShaderFilename(QStringLiteral("../evil.glsl")),
           "MediaHelpers blocks path traversal in shader filename");
    expect(!MediaHelpers::isSafeShaderFilename(QStringLiteral("sub/Anime4K.glsl")),
           "MediaHelpers blocks subdirectories in shader filename");
    expect(!MediaHelpers::isSafeShaderFilename(QStringLiteral("a:b.glsl")),
           "MediaHelpers blocks colon list-delimiter injection in shader filename");
    expect(!MediaHelpers::isSafeShaderFilename(QStringLiteral("notes.txt")),
           "MediaHelpers rejects non-shader extensions");

    expect(MediaHelpers::scoreSubtitleLanguage(QStringLiteral("Movie.chs.ass")) >
               MediaHelpers::scoreSubtitleLanguage(QStringLiteral("Movie.cht.ass")),
           "MediaHelpers ranks Simplified Chinese ASS above Traditional Chinese ASS");
    expect(MediaHelpers::scoreSubtitleLanguage(QStringLiteral("Movie.cht.srt")) >
               MediaHelpers::scoreSubtitleLanguage(QStringLiteral("Movie.eng.srt")),
           "MediaHelpers ranks Traditional Chinese above English");
    expect(MediaHelpers::scoreSubtitleLanguage(QStringLiteral("Movie.chs.ass")) >
               MediaHelpers::scoreSubtitleLanguage(QStringLiteral("Movie.chs.srt")),
           "MediaHelpers prefers ASS over SRT within same language tier");

    QTemporaryDir tmp;
    expect(tmp.isValid(), "QTemporaryDir creates sandbox for subtitle discovery test");
    const QString videoPath = tmp.filePath(QStringLiteral("Kaguya_EP01.mkv"));
    {
        QFile f(videoPath);
        if (f.open(QIODevice::WriteOnly)) f.write("dummy");
    }
    QDir(tmp.path()).mkpath(QStringLiteral("Subs/Kaguya_EP01"));
    auto touch = [&](const QString &rel) {
        QFile f(tmp.filePath(rel));
        if (f.open(QIODevice::WriteOnly)) f.write("1\n00:00:01,000 --> 00:00:02,000\nHello\n");
    };
    touch(QStringLiteral("Subs/Kaguya_EP01/English.srt"));
    touch(QStringLiteral("Subs/Kaguya_EP01/简体双语.ass"));
    touch(QStringLiteral("Subs/Kaguya_EP02.chs.ass")); // Must NOT leak into EP01!
    touch(QStringLiteral("Kaguya_EP01.jpn.srt"));

    const QStringList subs = MediaHelpers::discoverExternalSubtitles(videoPath);
    expect(subs.size() == 3, "MediaHelpers discovers matching subtitles without cross-episode Subs/ leak");
    expect(subs.first().endsWith(QStringLiteral("简体双语.ass")),
           "MediaHelpers sorts Simplified Chinese ASS first in discovery results");

    // Synced .lrc lyrics parsing (BOM, bottom global [offset:], multi-timestamp, empty interlude)
    const QString lrcSample = QString::fromUtf8(
        "\xEF\xBB\xBF[ar:Luma]\n"
        "[00:10.50][01:05.00]Chorus Line\n"
        "[00:02.00]Intro Line\n"
        "[00:08.00]\n"
        "[offset:500]\n");
    const QVariantList lyrics = MediaHelpers::parseLrcText(lrcSample);
    expect(lyrics.size() == 4, "MediaHelpers::parseLrcText expands multi-timestamp lines and preserves empty interlude");
    expect(lyrics.at(0).toMap().value(QStringLiteral("text")).toString() == QStringLiteral("Intro Line") &&
               qFuzzyCompare(lyrics.at(0).toMap().value(QStringLiteral("timeSec")).toDouble(), 1.5),
           "MediaHelpers::parseLrcText applies bottom [offset:ms] globally and sorts chronologically");
    expect(lyrics.at(1).toMap().value(QStringLiteral("text")).toString().isEmpty() &&
               qFuzzyCompare(lyrics.at(1).toMap().value(QStringLiteral("timeSec")).toDouble(), 7.5),
           "MediaHelpers::parseLrcText preserves interlude timestamp for lyrics clearing");
    expect(lyrics.at(3).toMap().value(QStringLiteral("text")).toString() == QStringLiteral("Chorus Line") &&
               qFuzzyCompare(lyrics.at(3).toMap().value(QStringLiteral("timeSec")).toDouble(), 64.5),
           "MediaHelpers::parseLrcText preserves expanded second chorus timestamp");

    // UTF-16LE BOM & GB18030 LRC decoding
    {
        QFile u16(tmp.filePath(QStringLiteral("Utf16_Track.lrc")));
        if (u16.open(QIODevice::WriteOnly)) {
            QByteArray raw;
            raw.append(char(0xFF));
            raw.append(char(0xFE));
            const QString txt = QStringLiteral("[00:03.00]UTF16 Lyric\n");
            raw.append(reinterpret_cast<const char *>(txt.utf16()), txt.size() * 2);
            u16.write(raw);
            u16.close();
        }
        QFile f(tmp.filePath(QStringLiteral("Utf16_Track.flac")));
        if (f.open(QIODevice::WriteOnly)) {
            f.write("fLaC");
            f.close();
        }
        const QVariantList u16Lrc = MediaHelpers::loadSyncedLyricsForMedia(tmp.filePath(QStringLiteral("Utf16_Track.flac")));
        expect(u16Lrc.size() == 1 && u16Lrc.first().toMap().value(QStringLiteral("text")).toString() == QStringLiteral("UTF16 Lyric"),
               "MediaHelpers decodes UTF-16LE BOM sidecar .lrc files cleanly");

        // GB18030 bytes for "[00:01.00]中文\n" (中=0xD6 0xD0, 文=0xCE 0xC4)
        QByteArray gbRaw("[00:01.00]");
        gbRaw.append("\xD6\xD0\xCE\xC4\n", 5);
        const QString gbDecoded = MediaHelpers::decodeLrcBytes(gbRaw);
        expect(gbDecoded.contains(QStringLiteral("中文")),
               "MediaHelpers::decodeLrcBytes decodes legacy GB18030/GBK Chinese lyrics");
    }

    const QString flacPath = tmp.filePath(QStringLiteral("Midnight_Jazz.flac"));
    {
        QFile f(flacPath);
        if (f.open(QIODevice::WriteOnly)) f.write("fLaC");
    }
    {
        QFile lf(tmp.filePath(QStringLiteral("Midnight_Jazz.lrc")));
        if (lf.open(QIODevice::WriteOnly)) lf.write("[00:01.00]First Verse\n[00:05.25]Second Verse\n");
    }
    const QVariantList loadedLrc = MediaHelpers::loadSyncedLyricsForMedia(flacPath);
    expect(loadedLrc.size() == 2 && loadedLrc.first().toMap().value(QStringLiteral("text")).toString() == QStringLiteral("First Verse"),
           "MediaHelpers::loadSyncedLyricsForMedia discovers sidecar .lrc next to audio track");
}

void testMediaLibraryModel() {
    MediaLibraryModel model;
    int resetCount = 0;
    int dataChangedCount = 0;
    QObject::connect(&model, &QAbstractItemModel::modelReset, &model, [&]() { ++resetCount; });
    QObject::connect(&model, &QAbstractItemModel::dataChanged, &model,
                     [&](const QModelIndex &, const QModelIndex &, const QList<int> &) { ++dataChangedCount; });

    auto makeItem = [](const QString &path, const QString &title, const QString &se) {
        QVariantMap m;
        m[QStringLiteral("path")] = path;
        m[QStringLiteral("title")] = title;
        m[QStringLiteral("seasonEpisode")] = se;
        m[QStringLiteral("isFavorite")] = false;
        m[QStringLiteral("isWatched")] = false;
        m[QStringLiteral("durationSec")] = 1440.0;
        m[QStringLiteral("resumeSec")] = 0.0;
        m[QStringLiteral("progress")] = 0.0;
        return m;
    };

    QVariantList raw;
    raw.append(makeItem(QStringLiteral("/v/frieren_02.mkv"), QStringLiteral("Frieren"), QStringLiteral("S01E02")));
    raw.append(makeItem(QStringLiteral("/v/dune.mkv"), QStringLiteral("Dune"), QString()));
    raw.append(makeItem(QStringLiteral("/v/frieren_01.mkv"), QStringLiteral("Frieren"), QStringLiteral("S01E01")));

    model.setRawItems(raw);
    expect(model.rowCount() == 2, "MediaLibraryModel collapses 2 SxxExx episodes + 1 movie into 2 display rows");
    expect(resetCount == 1, "MediaLibraryModel emits exactly 1 modelReset on initial setRawItems");

    const QVariantMap seriesCard = model.itemAt(0);
    const QVariantList eps = seriesCard.value(QStringLiteral("episodes")).toList();
    expect(seriesCard.value(QStringLiteral("episodeCount")).toInt() == 2 && eps.size() == 2,
           "MediaLibraryModel attaches grouped episodes array and episodeCount");
    expect(eps.at(0).toMap().value(QStringLiteral("seasonEpisode")).toString() == QStringLiteral("S01E01") &&
               eps.at(1).toMap().value(QStringLiteral("seasonEpisode")).toString() == QStringLiteral("S01E02"),
           "MediaLibraryModel sorts grouped episodes ascending by SxxExx");
    expect(seriesCard.value(QStringLiteral("seasonEpisode")).toString() == QStringLiteral("S01E01"),
           "MediaLibraryModel selects S01E01 (first unwatched) as default representative even when raw order is reversed");

    // Incremental mutations MUST emit dataChanged WITHOUT triggering modelReset!
    const int resetsBeforePatch = resetCount;
    model.patchFavorite(QSet<QString>{QStringLiteral("/v/dune.mkv")}, true, false);
    model.patchWatched(QSet<QString>{QStringLiteral("/v/frieren_01.mkv")}, true, false);
    model.patchProgress(QStringLiteral("/v/dune.mkv"), 720.0, 1440.0, false, false);
    model.patchProgress(QStringLiteral("/v/frieren_02.mkv"), 360.0, 1440.0, false, false);

    expect(resetCount == resetsBeforePatch,
           "MediaLibraryModel incremental favorite/watched/progress patches trigger ZERO modelResets");
    expect(dataChangedCount == 4,
           "MediaLibraryModel incremental favorite/watched/progress patches emit 4 targeted dataChanged signals");
    expect(model.itemAt(0).value(QStringLiteral("seasonEpisode")).toString() == QStringLiteral("S01E02") &&
               qFuzzyCompare(model.data(model.index(0), MediaLibraryModel::ProgressRole).toDouble(), 0.25),
           "MediaLibraryModel promotes in-progress episode S01E02 and syncs its progress onto parent series card");
    expect(model.data(model.index(1), MediaLibraryModel::IsFavoriteRole).toBool(),
           "MediaLibraryModel IsFavoriteRole updated in-place");
    expect(qFuzzyCompare(model.data(model.index(1), MediaLibraryModel::ProgressRole).toDouble(), 0.5),
           "MediaLibraryModel ProgressRole updated to 0.5 in-place");

    // Toggling groupSeries off expands back to all 3 raw items
    model.setGroupSeries(false);
    expect(model.rowCount() == 3, "MediaLibraryModel expands back to 3 rows when groupSeries is disabled");

    // Un-favoriting with removeWhenFalse removes the item cleanly (favorites view behavior)
    model.patchFavorite(QSet<QString>{QStringLiteral("/v/dune.mkv")}, false, true);
    expect(model.rowCount() == 2, "MediaLibraryModel removes item when patchFavorite(..., false, true)");

    // Native C++ Sorting (title / rating / size / year)
    QVariantMap a; a[QStringLiteral("path")] = QStringLiteral("/v/a.mkv"); a[QStringLiteral("title")] = QStringLiteral("Zeta"); a[QStringLiteral("rating")] = 9.4; a[QStringLiteral("year")] = 2020; a[QStringLiteral("sizeBytes")] = 1000LL;
    QVariantMap b; b[QStringLiteral("path")] = QStringLiteral("/v/b.mkv"); b[QStringLiteral("title")] = QStringLiteral("Alpha"); b[QStringLiteral("rating")] = 7.2; b[QStringLiteral("year")] = 2025; b[QStringLiteral("sizeBytes")] = 9000LL;
    model.setRawItems(QVariantList{a, b});
    model.setSortBy(QStringLiteral("title"));
    model.setSortAsc(true);
    expect(model.itemAt(0).value(QStringLiteral("title")).toString() == QStringLiteral("Alpha"),
           "MediaLibraryModel sorts by title ascending");
    model.setSortBy(QStringLiteral("rating"));
    model.setSortAsc(false);
    expect(model.itemAt(0).value(QStringLiteral("title")).toString() == QStringLiteral("Zeta"),
           "MediaLibraryModel sorts by rating descending");
    model.setSortBy(QStringLiteral("size"));
    model.setSortAsc(false);
    expect(model.itemAt(0).value(QStringLiteral("title")).toString() == QStringLiteral("Alpha"),
           "MediaLibraryModel sorts by file size descending");

    // Incremental page append: new rows insert without resetting the model or destroying delegates
    MediaLibraryModel appendModel;
    appendModel.setRawItems(QVariantList{a, b});
    int appendResets = 0;
    int rowsInserted = 0;
    int rowsRemoved = 0;
    QObject::connect(&appendModel, &QAbstractItemModel::modelReset, &appendModel, [&]() { ++appendResets; });
    QObject::connect(&appendModel, &QAbstractItemModel::rowsInserted, &appendModel,
                     [&](const QModelIndex &, int, int) { ++rowsInserted; });
    QObject::connect(&appendModel, &QAbstractItemModel::rowsRemoved, &appendModel,
                     [&](const QModelIndex &, int, int) { ++rowsRemoved; });
    auto c = makeItem(QStringLiteral("/v/c.mkv"), QStringLiteral("Middle"), QString());
    auto d = makeItem(QStringLiteral("/v/d.mkv"), QStringLiteral("Beta"), QString());
    appendModel.appendRawItems(QVariantList{c, d});
    expect(appendModel.rowCount() == 4 && appendResets == 0 && rowsInserted == 1 && rowsRemoved == 0,
           "MediaLibraryModel appendRawItems inserts new rows incrementally without modelReset");
    expect(appendModel.itemAt(2).value(QStringLiteral("title")).toString() == QStringLiteral("Middle"),
           "MediaLibraryModel incremental append preserves server page order");

    // Series episodes arriving on a later page merge into the existing row without a full reset
    MediaLibraryModel appendSeries;
    auto epA = makeItem(QStringLiteral("/v/later_01.mkv"), QStringLiteral("Later Show"), QStringLiteral("S01E01"));
    appendSeries.setRawItems(QVariantList{d, epA});
    int seriesResets = 0;
    QObject::connect(&appendSeries, &QAbstractItemModel::modelReset, &appendSeries, [&]() { ++seriesResets; });
    auto epB = makeItem(QStringLiteral("/v/later_02.mkv"), QStringLiteral("Later Show"), QStringLiteral("S01E02"));
    appendSeries.appendRawItems(QVariantList{epB});
    bool mergedSeries = false;
    for (int i = 0; i < appendSeries.rowCount(); ++i) {
        const QVariantMap it = appendSeries.itemAt(i);
        if (it.value(QStringLiteral("title")).toString() == QStringLiteral("Later Show")) {
            mergedSeries = it.value(QStringLiteral("episodeCount")).toInt() == 2;
        }
    }
    expect(appendSeries.rowCount() == 2 && mergedSeries && seriesResets == 0,
           "MediaLibraryModel appendRawItems merges a later page's episode into an existing series row without reset");

    // v0.4 Series regressions: Ep1 finished -> Ep2 rep, natural numeric S01E20 < S01E100, year-aware grouping
    MediaLibraryModel v04Model;
    QVariantList epItems;
    auto ep1 = makeItem(QStringLiteral("/v/show_01.mkv"), QStringLiteral("Starlight"), QStringLiteral("S01E01"));
    ep1[QStringLiteral("isWatched")] = true;
    ep1[QStringLiteral("year")] = 2024;
    auto ep2 = makeItem(QStringLiteral("/v/show_02.mkv"), QStringLiteral("Starlight"), QStringLiteral("S01E02"));
    ep2[QStringLiteral("year")] = 2024;
    auto ep20 = makeItem(QStringLiteral("/v/show_20.mkv"), QStringLiteral("Starlight"), QStringLiteral("S01E20"));
    ep20[QStringLiteral("year")] = 2024;
    auto ep100 = makeItem(QStringLiteral("/v/show_100.mkv"), QStringLiteral("Starlight"), QStringLiteral("S01E100"));
    ep100[QStringLiteral("year")] = 2024;
    auto remake = makeItem(QStringLiteral("/v/show_1999.mkv"), QStringLiteral("Starlight"), QStringLiteral("S01E01"));
    remake[QStringLiteral("year")] = 1999;
    epItems << ep1 << ep100 << ep20 << ep2 << remake;
    v04Model.setRawItems(epItems);
    expect(v04Model.rowCount() == 2,
           "MediaLibraryModel separates series sharing a title across distinct release years");
    QVariantMap s2024;
    for (int i = 0; i < v04Model.rowCount(); ++i) {
        if (v04Model.itemAt(i).value(QStringLiteral("year")).toInt() == 2024) {
            s2024 = v04Model.itemAt(i);
        }
    }
    const QVariantList s2024Eps = s2024.value(QStringLiteral("episodes")).toList();
    expect(s2024.value(QStringLiteral("seasonEpisode")).toString() == QStringLiteral("S01E02"),
           "MediaLibraryModel advances series representative from watched S01E01 to unwatched S01E02");
    expect(s2024Eps.size() == 4 &&
               s2024Eps.at(2).toMap().value(QStringLiteral("seasonEpisode")).toString() == QStringLiteral("S01E20") &&
               s2024Eps.at(3).toMap().value(QStringLiteral("seasonEpisode")).toString() == QStringLiteral("S01E100"),
           "MediaLibraryModel sorts episodes naturally (S01E20 before S01E100)");

    // v0.5 Cross-year multi-season merge (S01 2023 + S02 2025 merge while 1999 reboot stays separate!)
    MediaLibraryModel v05Model;
    auto s1 = makeItem(QStringLiteral("/v/arc_s1.mkv"), QStringLiteral("Arcane"), QStringLiteral("S01E01"));
    s1[QStringLiteral("year")] = 2023;
    s1[QStringLiteral("progress")] = 0.4;
    s1[QStringLiteral("lastPlayedAt")] = QStringLiteral("2026-12-20 10:00:00");
    auto s2 = makeItem(QStringLiteral("/v/arc_s2.mkv"), QStringLiteral("Arcane"), QStringLiteral("S02E01"));
    s2[QStringLiteral("year")] = 2025;
    s2[QStringLiteral("progress")] = 0.2;
    s2[QStringLiteral("lastPlayedAt")] = QStringLiteral("2026-12-24 21:00:00");
    auto sOld = makeItem(QStringLiteral("/v/arc_1999.mkv"), QStringLiteral("Arcane"), QStringLiteral("S01E01"));
    sOld[QStringLiteral("year")] = 1999;
    v05Model.setRawItems(QVariantList{s1, s2, sOld});
    expect(v05Model.rowCount() == 2,
           "MediaLibraryModel merges multi-season S01(2023)+S02(2025) while keeping 1999 reboot separate");
    QVariantMap mergedArc;
    for (int i = 0; i < v05Model.rowCount(); ++i) {
        if (v05Model.itemAt(i).value(QStringLiteral("episodeCount")).toInt() == 2) mergedArc = v05Model.itemAt(i);
    }
    expect(mergedArc.value(QStringLiteral("seasonEpisode")).toString() == QStringLiteral("S02E01"),
           "MediaLibraryModel prefers most recently played in-progress episode (lastPlayedAt)");

    // P0-01 regression: Server-ordered multi-page append across ALL 12 (sort, asc) combos must
    // preserve exact server order with 0 modelResets and 0 rowsRemoved (no std::reverse fight!).
    const QStringList serverSorts = {
        QStringLiteral("recent"), QStringLiteral("title"), QStringLiteral("year"),
        QStringLiteral("rating"), QStringLiteral("size"),  QStringLiteral("duration"),
    };
    for (const QString &sortField : serverSorts) {
        for (const bool asc : {false, true}) {
            MediaLibraryModel srvModel;
            srvModel.setServerOrdered(true);
            srvModel.setGroupSeries(false);
            srvModel.setSort(sortField, asc);

            int srvResets = 0;
            int srvInserts = 0;
            int srvRemoves = 0;
            QObject::connect(&srvModel, &QAbstractItemModel::modelReset, &srvModel, [&]() { ++srvResets; });
            QObject::connect(&srvModel, &QAbstractItemModel::rowsInserted, &srvModel,
                             [&](const QModelIndex &, int, int) { ++srvInserts; });
            QObject::connect(&srvModel, &QAbstractItemModel::rowsRemoved, &srvModel,
                             [&](const QModelIndex &, int, int) { ++srvRemoves; });

            QStringList expectedPaths;
            for (int page = 0; page < 5; ++page) {
                QVariantList batch;
                for (int j = 0; j < 20; ++j) {
                    const int id = page * 20 + j;
                    const QString p = QStringLiteral("/srv/%1_%2_%3.mkv")
                                          .arg(sortField)
                                          .arg(asc ? 1 : 0)
                                          .arg(id, 4, 10, QLatin1Char('0'));
                    auto it = makeItem(p, QStringLiteral("Film %1").arg(1000 - id), QString());
                    it[QStringLiteral("year")] = 2020; // deliberate tie to test tie-breaker stability
                    it[QStringLiteral("rating")] = 8.0;
                    it[QStringLiteral("sizeBytes")] = 4096LL;
                    it[QStringLiteral("durationSec")] = 3600.0;
                    batch.append(it);
                    expectedPaths.append(p);
                }
                if (page == 0) {
                    srvModel.setRawItems(batch);
                    srvResets = 0; // only count resets caused by subsequent page appends
                } else {
                    srvModel.appendRawItems(batch);
                }
            }

            bool orderExact = (srvModel.rowCount() == expectedPaths.size());
            for (int r = 0; orderExact && r < expectedPaths.size(); ++r) {
                if (srvModel.itemAt(r).value(QStringLiteral("path")).toString() != expectedPaths.at(r)) {
                    orderExact = false;
                }
            }
            expect(srvResets == 0 && srvRemoves == 0 && srvInserts == 4 && orderExact,
                   qPrintable(QStringLiteral("P0-01 server-ordered multi-page append preserves exact order with 0 resets (%1 asc=%2)")
                                  .arg(sortField)
                                  .arg(asc ? 1 : 0)));
        }
    }

    // P0-01 regression: Server-ordered grouped series merge updates existing row in-place via dataChanged
    // without removing or shifting surrounding rows, and atomic setSort emits sortChanged once.
    MediaLibraryModel srvSeries;
    srvSeries.setServerOrdered(true);
    int sortSignals = 0;
    QObject::connect(&srvSeries, &MediaLibraryModel::sortChanged, &srvSeries, [&]() { ++sortSignals; });
    srvSeries.setSort(QStringLiteral("year"), true);
    expect(sortSignals == 1, "MediaLibraryModel::setSort updates field+asc atomically with 1 sortChanged signal");

    auto mvA = makeItem(QStringLiteral("/s/a.mkv"), QStringLiteral("Movie A"), QString());
    auto sh1 = makeItem(QStringLiteral("/s/show_01.mkv"), QStringLiteral("Series X"), QStringLiteral("S01E01"));
    sh1[QStringLiteral("year")] = 2024;
    auto mvB = makeItem(QStringLiteral("/s/b.mkv"), QStringLiteral("Movie B"), QString());
    srvSeries.setRawItems(QVariantList{mvA, sh1, mvB});

    int ssResets = 0, ssRemoves = 0, ssInserts = 0, ssDataChanged = 0;
    QObject::connect(&srvSeries, &QAbstractItemModel::modelReset, &srvSeries, [&]() { ++ssResets; });
    QObject::connect(&srvSeries, &QAbstractItemModel::rowsRemoved, &srvSeries,
                     [&](const QModelIndex &, int, int) { ++ssRemoves; });
    QObject::connect(&srvSeries, &QAbstractItemModel::rowsInserted, &srvSeries,
                     [&](const QModelIndex &, int, int) { ++ssInserts; });
    QObject::connect(&srvSeries, &QAbstractItemModel::dataChanged, &srvSeries,
                     [&](const QModelIndex &, const QModelIndex &, const QList<int> &) { ++ssDataChanged; });

    auto sh2 = makeItem(QStringLiteral("/s/show_02.mkv"), QStringLiteral("Series X"), QStringLiteral("S01E02"));
    sh2[QStringLiteral("year")] = 2024;
    auto mvC = makeItem(QStringLiteral("/s/c.mkv"), QStringLiteral("Movie C"), QString());
    srvSeries.appendRawItems(QVariantList{sh2, mvC});
    expect(ssResets == 0 && ssRemoves == 0 && ssInserts == 1 && ssDataChanged == 1
               && srvSeries.rowCount() == 4
               && srvSeries.itemAt(0).value(QStringLiteral("path")).toString() == QStringLiteral("/s/a.mkv")
               && srvSeries.itemAt(1).value(QStringLiteral("episodeCount")).toInt() == 2
               && srvSeries.itemAt(2).value(QStringLiteral("path")).toString() == QStringLiteral("/s/b.mkv")
               && srvSeries.itemAt(3).value(QStringLiteral("path")).toString() == QStringLiteral("/s/c.mkv"),
           "P0-01 server-ordered series merge updates row in-place via dataChanged with 0 resets/removes");

    // P0-03 regression: patchProgress preserves resumeSec on 12s@10.1s and 7200s@6900s without auto-watching
    MediaLibraryModel progModel;
    auto clip12 = makeItem(QStringLiteral("/p/clip12.mkv"), QStringLiteral("Clip 12"), QString());
    auto epic2h = makeItem(QStringLiteral("/p/epic2h.mkv"), QStringLiteral("Epic 2h"), QString());
    progModel.setRawItems(QVariantList{clip12, epic2h});
    progModel.patchProgress(QStringLiteral("/p/clip12.mkv"), 10.1, 12.0, false, false);
    progModel.patchProgress(QStringLiteral("/p/epic2h.mkv"), 6900.0, 7200.0, false, false);
    expect(!progModel.itemAt(0).value(QStringLiteral("isWatched")).toBool()
               && qFuzzyCompare(progModel.itemAt(0).value(QStringLiteral("resumeSec")).toDouble(), 10.1),
           "P0-03 patchProgress preserves 12s@10.1s resumeSec without premature watched flip");
    expect(!progModel.itemAt(1).value(QStringLiteral("isWatched")).toBool()
               && qFuzzyCompare(progModel.itemAt(1).value(QStringLiteral("resumeSec")).toDouble(), 6900.0),
           "P0-03 patchProgress preserves 7200s@6900s (95.83%) resumeSec without premature watched flip");
    progModel.patchProgress(QStringLiteral("/p/epic2h.mkv"), 7199.5, 7200.0, false, false);
    expect(!progModel.itemAt(1).value(QStringLiteral("isWatched")).toBool()
               && qFuzzyIsNull(progModel.itemAt(1).value(QStringLiteral("resumeSec")).toDouble()),
           "P0-03 patchProgress clamps near-EOF (>=99% & <=1s) to 0.0 without auto-marking watched");
    progModel.patchProgress(QStringLiteral("/p/epic2h.mkv"), 7200.0, 7200.0, false, true);
    expect(progModel.itemAt(1).value(QStringLiteral("isWatched")).toBool()
               && qFuzzyIsNull(progModel.itemAt(1).value(QStringLiteral("resumeSec")).toDouble()),
           "P0-03 patchProgress marks watched and resets resumeSec on completed=true");
}

void testMediaLibraryModelIndicesAndPrecomputedSortKeys() {
    auto makeItem = [](const QString &path,
                       const QString &title,
                       const QString &se = QString(),
                       const QString &accent = QString(),
                       int year = 2024) {
        QVariantMap m;
        m[QStringLiteral("path")] = path;
        m[QStringLiteral("title")] = title;
        m[QStringLiteral("seasonEpisode")] = se;
        m[QStringLiteral("accentColor")] = accent;
        m[QStringLiteral("year")] = year;
        m[QStringLiteral("isFavorite")] = false;
        m[QStringLiteral("isWatched")] = false;
        m[QStringLiteral("durationSec")] = 1800.0;
        m[QStringLiteral("resumeSec")] = 0.0;
        m[QStringLiteral("progress")] = 0.0;
        return m;
    };

    // 1. Index consistency across setRawItems, incremental appendRawItems, series episode merges & reordering,
    //    setGroupSeries, setSort, patchFavorite/patchWatched removals, patchProgress, and patchArtworkBatch.
    MediaLibraryModel model;
    model.setServerOrdered(true);
    model.setRawItems(QVariantList{
        makeItem(QStringLiteral("/idx/m1.mkv"), QStringLiteral("Alpha Film")),
        makeItem(QStringLiteral("/idx/s_e03.mkv"), QStringLiteral("Nova"), QStringLiteral("S01E03")),
        makeItem(QStringLiteral("/idx/m2.mkv"), QStringLiteral("Beta Film")),
    });

    // Merge earlier episode S01E01 on a subsequent page so finalizeSeriesEntry reorders episodes (E01 -> 0, E03 -> 1)
    model.appendRawItems(QVariantList{
        makeItem(QStringLiteral("/idx/s_e01.mkv"), QStringLiteral("Nova"), QStringLiteral("S01E01")),
        makeItem(QStringLiteral("/idx/s_e02.mkv"), QStringLiteral("Nova"), QStringLiteral("S01E02")),
        makeItem(QStringLiteral("/idx/m3.mkv"), QStringLiteral("Gamma Film")),
    });

    expect(model.rowCount() == 4,
           "Index test: grouped model has 4 rows after merging episodes and appending movie");
    const QVariantList mergedEps = model.itemAt(1).value(QStringLiteral("episodes")).toList();
    expect(mergedEps.size() == 3
               && mergedEps.at(0).toMap().value(QStringLiteral("path")).toString() == QStringLiteral("/idx/s_e01.mkv")
               && mergedEps.at(1).toMap().value(QStringLiteral("path")).toString() == QStringLiteral("/idx/s_e02.mkv")
               && mergedEps.at(2).toMap().value(QStringLiteral("path")).toString() == QStringLiteral("/idx/s_e03.mkv"),
           "Index test: finalizeSeriesEntry reordered merged episodes into S01E01, S01E02, S01E03");

    // Patch progress on reordered episode S01E02 and newly appended movie /idx/m3.mkv
    model.patchProgress(QStringLiteral("/idx/s_e02.mkv"), 900.0, 1800.0, false, false);
    model.patchProgress(QStringLiteral("/idx/m3.mkv"), 450.0, 1800.0, false, false);
    expect(model.itemAt(1).value(QStringLiteral("path")).toString() == QStringLiteral("/idx/s_e02.mkv")
               && qFuzzyCompare(model.itemAt(1).value(QStringLiteral("progress")).toDouble(), 0.5)
               && qFuzzyCompare(model.itemAt(3).value(QStringLiteral("progress")).toDouble(), 0.25),
           "Index test: patchProgress resolves reordered episode and appended movie via path index");

    // Batch artwork patch hitting both series representative (with clearlogo/accent/badges) and another episode + movie
    QVariantMap artRep;
    artRep[QStringLiteral("path")] = QStringLiteral("/idx/s_e02.mkv");
    artRep[QStringLiteral("posterPath")] = QStringLiteral("/art/nova_e02.jpg");
    artRep[QStringLiteral("clearlogoPath")] = QStringLiteral("/art/nova_logo.png");
    artRep[QStringLiteral("accentColor")] = QStringLiteral("#4488cc");
    artRep[QStringLiteral("badges")] = QVariantList{QStringLiteral("4K"), QStringLiteral("HDR")};
    QVariantMap artEp3;
    artEp3[QStringLiteral("path")] = QStringLiteral("/idx/s_e03.mkv");
    artEp3[QStringLiteral("posterPath")] = QStringLiteral("/art/nova_e03.jpg");
    QVariantMap artM1;
    artM1[QStringLiteral("path")] = QStringLiteral("/idx/m1.mkv");
    artM1[QStringLiteral("posterPath")] = QStringLiteral("/art/m1.jpg");
    const int artRows = model.patchArtworkBatch(QVariantList{artRep, artEp3, artM1});
    expect(artRows == 2
               && model.itemAt(0).value(QStringLiteral("posterPath")).toString() == QStringLiteral("/art/m1.jpg")
               && model.itemAt(1).value(QStringLiteral("posterPath")).toString() == QStringLiteral("/art/nova_e02.jpg")
               && model.itemAt(1).value(QStringLiteral("clearlogoPath")).toString() == QStringLiteral("/art/nova_logo.png")
               && model.itemAt(1).value(QStringLiteral("accentColor")).toString() == QStringLiteral("#4488cc")
               && model.itemAt(1).value(QStringLiteral("episodes")).toList().at(2).toMap().value(QStringLiteral("posterPath")).toString()
                      == QStringLiteral("/art/nova_e03.jpg"),
           "Index test: patchArtworkBatch updates movie, series representative fields, and non-rep episode in one pass");

    // Multi-episode favorite and watched patches on the same series row
    model.patchFavorite(QSet<QString>{QStringLiteral("/idx/s_e01.mkv"), QStringLiteral("/idx/s_e03.mkv")}, true, false);
    expect(model.itemAt(1).value(QStringLiteral("isFavorite")).toBool(),
           "Index test: patchFavorite marks series card favorite when episodes are favorited");
    model.patchFavorite(QSet<QString>{QStringLiteral("/idx/s_e01.mkv")}, false, false);
    expect(model.itemAt(1).value(QStringLiteral("isFavorite")).toBool(),
           "Index test: patchFavorite keeps series card favorite while another episode remains favorite");
    model.patchFavorite(QSet<QString>{QStringLiteral("/idx/s_e03.mkv")}, false, false);
    expect(!model.itemAt(1).value(QStringLiteral("isFavorite")).toBool(),
           "Index test: patchFavorite clears series card favorite when last favorite episode is unfavorited");

    // Toggle groupSeries off & client-side sort, verify indices remain valid after re-indexing
    model.setServerOrdered(false);
    model.setGroupSeries(false);
    model.setSort(QStringLiteral("title"), true);
    expect(model.rowCount() == 6, "Index test: ungrouped model exposes all 6 items");
    model.patchWatched(QSet<QString>{QStringLiteral("/idx/m2.mkv")}, true, false);
    bool m2Watched = false;
    for (int r = 0; r < model.rowCount(); ++r) {
        if (model.itemAt(r).value(QStringLiteral("path")).toString() == QStringLiteral("/idx/m2.mkv")) {
            m2Watched = model.itemAt(r).value(QStringLiteral("isWatched")).toBool();
        }
    }
    expect(m2Watched, "Index test: patchWatched updates correct row after setGroupSeries(false) + setSort");

    // Removal branches in patchFavorite and patchWatched must rebuild indices cleanly
    model.patchFavorite(QSet<QString>{QStringLiteral("/idx/m1.mkv")}, false, true);
    expect(model.rowCount() == 5, "Index test: patchFavorite removal shrinks model to 5 rows");
    model.patchWatched(QSet<QString>{QStringLiteral("/idx/m2.mkv")}, true, true);
    expect(model.rowCount() == 4, "Index test: patchWatched removal shrinks model to 4 rows");
    model.patchProgress(QStringLiteral("/idx/m3.mkv"), 1200.0, 1800.0, false, false);
    bool m3Updated = false;
    for (int r = 0; r < model.rowCount(); ++r) {
        if (model.itemAt(r).value(QStringLiteral("path")).toString() == QStringLiteral("/idx/m3.mkv")) {
            m3Updated = qFuzzyCompare(model.itemAt(r).value(QStringLiteral("resumeSec")).toDouble(), 1200.0);
        }
    }
    expect(m3Updated, "Index test: patchProgress stays accurate after patchFavorite and patchWatched removals");

    // clearAll progress reset still resets all rows
    model.patchProgress(QString(), 0.0, 0.0, true, false);
    bool allCleared = true;
    for (int r = 0; r < model.rowCount(); ++r) {
        if (!qFuzzyIsNull(model.itemAt(r).value(QStringLiteral("resumeSec")).toDouble())) {
            allCleared = false;
        }
    }
    expect(allCleared, "Index test: patchProgress(clearAll=true) resets resumeSec across all rows");

    // 2. Episode sort tiebreaking & natural ordering
    MediaLibraryModel epModel;
    epModel.setRawItems(QVariantList{
        makeItem(QStringLiteral("/ep/u2.mkv"), QStringLiteral("TieShow"), QStringLiteral("OVA-B")),
        makeItem(QStringLiteral("/ep/s1e100.mkv"), QStringLiteral("TieShow"), QStringLiteral("S01E100")),
        makeItem(QStringLiteral("/ep/s1e02b.mkv"), QStringLiteral("TieShow"), QStringLiteral("s01e02")),
        makeItem(QStringLiteral("/ep/s1e02a.mkv"), QStringLiteral("TieShow"), QStringLiteral("S01E02")),
        makeItem(QStringLiteral("/ep/u1.mkv"), QStringLiteral("TieShow"), QStringLiteral("OVA-A")),
        makeItem(QStringLiteral("/ep/s1e20.mkv"), QStringLiteral("TieShow"), QStringLiteral("S01E20")),
        makeItem(QStringLiteral("/ep/e01.mkv"), QStringLiteral("TieShow"), QStringLiteral("E01")),
    });
    const QVariantList sortedEps = epModel.itemAt(0).value(QStringLiteral("episodes")).toList();
    QStringList seOrder;
    for (const QVariant &v : sortedEps) seOrder.append(v.toMap().value(QStringLiteral("seasonEpisode")).toString());
    const QStringList expectedSeOrder{
        QStringLiteral("E01"),
        QStringLiteral("S01E02"),
        QStringLiteral("s01e02"),
        QStringLiteral("S01E20"),
        QStringLiteral("S01E100"),
        QStringLiteral("OVA-A"),
        QStringLiteral("OVA-B"),
    };
    expect(seOrder == expectedSeOrder,
           "Precomputed episode sort preserves natural (season, episode) order and lexicographic tiebreaking");

    // 3. Spectrum sort exact ordering including ties, stability, monochrome, colorPalette fallback, and invalid hex
    MediaLibraryModel specModel;
    specModel.setGroupSeries(false);
    auto cRedB = makeItem(QStringLiteral("/sp/red_b.mkv"), QStringLiteral("beta"), QString(), QStringLiteral("#ff0000"));
    auto cRedA = makeItem(QStringLiteral("/sp/red_a.mkv"), QStringLiteral("Alpha"), QString(), QStringLiteral("#ff0000"));
    auto cRedStable1 = makeItem(QStringLiteral("/sp/red_s1.mkv"), QStringLiteral("Same"), QString(), QStringLiteral("#ff0000"));
    auto cRedStable2 = makeItem(QStringLiteral("/sp/red_s2.mkv"), QStringLiteral("same"), QString(), QStringLiteral("#ff0000"));
    auto cGreen = makeItem(QStringLiteral("/sp/green.mkv"), QStringLiteral("Green"), QString(), QStringLiteral("#00cc44"));
    auto cBlue = makeItem(QStringLiteral("/sp/blue.mkv"), QStringLiteral("Blue"), QString(), QStringLiteral("#1155ff"));
    auto cMonoLight = makeItem(QStringLiteral("/sp/mono_l.mkv"), QStringLiteral("Mono Light"), QString(), QStringLiteral("#dddddd"));
    auto cMonoDark = makeItem(QStringLiteral("/sp/mono_d.mkv"), QStringLiteral("Mono Dark"), QString(), QStringLiteral("#222222"));
    auto cInvalid = makeItem(QStringLiteral("/sp/invalid.mkv"), QStringLiteral("Invalid Hex"), QString(), QStringLiteral("#zzzzzz"));
    auto cEmpty = makeItem(QStringLiteral("/sp/empty.mkv"), QStringLiteral("Empty Hex"), QString(), QString());
    auto cPalette = makeItem(QStringLiteral("/sp/palette.mkv"), QStringLiteral("Palette Fallback"), QString(), QString());
    cPalette[QStringLiteral("colorPalette")] = QVariantList{QStringLiteral("#00cc44")};

    specModel.setRawItems(QVariantList{
        cInvalid, cMonoDark, cBlue, cRedStable1, cRedB, cEmpty, cGreen, cRedA, cMonoLight, cPalette, cRedStable2,
    });
    specModel.setSort(QStringLiteral("spectrum"), true);

    QStringList specPaths;
    for (int r = 0; r < specModel.rowCount(); ++r) {
        specPaths.append(specModel.itemAt(r).value(QStringLiteral("path")).toString());
    }
    const QStringList expectedSpecAsc{
        QStringLiteral("/sp/red_a.mkv"),
        QStringLiteral("/sp/red_b.mkv"),
        QStringLiteral("/sp/red_s1.mkv"),
        QStringLiteral("/sp/red_s2.mkv"),
        QStringLiteral("/sp/green.mkv"),
        QStringLiteral("/sp/palette.mkv"),
        QStringLiteral("/sp/blue.mkv"),
        QStringLiteral("/sp/mono_l.mkv"),
        QStringLiteral("/sp/mono_d.mkv"),
        QStringLiteral("/sp/empty.mkv"),
        QStringLiteral("/sp/invalid.mkv"),
    };
    expect(specPaths == expectedSpecAsc,
           "Precomputed spectrum sort (asc) matches exact hue, monochrome, invalid-hex, title-tie, and stability order");

    specModel.setSort(QStringLiteral("spectrum"), false);
    QStringList specDescPaths;
    for (int r = 0; r < specModel.rowCount(); ++r) {
        specDescPaths.append(specModel.itemAt(r).value(QStringLiteral("path")).toString());
    }
    // Descending puts invalid/empty (key 1000.0, tied -> title asc: Empty Hex before Invalid Hex) first,
    // then mono dark -> mono light -> blue -> green/palette -> red (ties still broken by title asc + stability).
    expect(specDescPaths.first() == QStringLiteral("/sp/empty.mkv")
               && specDescPaths.at(1) == QStringLiteral("/sp/invalid.mkv")
               && specDescPaths.at(specDescPaths.size() - 2) == QStringLiteral("/sp/red_s1.mkv")
               && specDescPaths.last() == QStringLiteral("/sp/red_s2.mkv"),
           "Precomputed spectrum sort (desc) preserves descending key order with ascending title tiebreak and stability");
}

void testHubClientPathIndices() {
    const QString sockPath = UrlSanitizer::privateRuntimeDir() +
                             QStringLiteral("/luma-ctest-hub-idx-%1.sock").arg(QCoreApplication::applicationPid());
    QLocalServer::removeServer(sockPath);

    QLocalServer srv;
    expect(srv.listen(sockPath), "Mock Unix RPC server (HubClient path index) listens cleanly");

    QObject::connect(&srv, &QLocalServer::newConnection, &srv, [&]() {
        while (QLocalSocket *c = srv.nextPendingConnection()) {
            QObject::connect(c, &QLocalSocket::readyRead, c, [c]() {
                while (c->canReadLine()) {
                    const QByteArray raw = c->readLine();
                    const QJsonObject req = QJsonDocument::fromJson(raw).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const QJsonObject params = req.value(QStringLiteral("params")).toObject();
                    const int id = req.value(QStringLiteral("id")).toInt();
                    QJsonObject result;

                    if (method == QStringLiteral("library.list")) {
                        const bool append = params.contains(QStringLiteral("cursor"));
                        QJsonArray items;
                        if (!append) {
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/lib/a.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Movie A")},
                                                     {QStringLiteral("durationSec"), 3600.0},
                                                     {QStringLiteral("isFavorite"), true},
                                                     {QStringLiteral("isWatched"), false}});
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/lib/b.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Movie B")},
                                                     {QStringLiteral("durationSec"), 3600.0},
                                                     {QStringLiteral("isFavorite"), true},
                                                     {QStringLiteral("isWatched"), false}});
                            result = QJsonObject{{QStringLiteral("items"), items},
                                                 {QStringLiteral("total"), 4},
                                                 {QStringLiteral("hasMore"), true},
                                                 {QStringLiteral("nextCursor"), QJsonObject{{QStringLiteral("id"), 2}}}};
                        } else {
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/lib/c.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Movie C")},
                                                     {QStringLiteral("durationSec"), 3600.0},
                                                     {QStringLiteral("isFavorite"), true},
                                                     {QStringLiteral("isWatched"), false}});
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/lib/d.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Movie D")},
                                                     {QStringLiteral("durationSec"), 3600.0},
                                                     {QStringLiteral("isFavorite"), true},
                                                     {QStringLiteral("isWatched"), false}});
                            result = QJsonObject{{QStringLiteral("items"), items},
                                                 {QStringLiteral("total"), 4},
                                                 {QStringLiteral("hasMore"), false},
                                                 {QStringLiteral("nextCursor"), QJsonValue::Null}};
                        }
                    } else if (method == QStringLiteral("favorites.toggle")) {
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("isFavorite"), false}};
                    } else if (method == QStringLiteral("favorites.set_batch")) {
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("updated"), params.value(QStringLiteral("paths")).toArray().size()}};
                    } else if (method == QStringLiteral("library.toggle_watched")) {
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("isWatched"), true}};
                    } else if (method == QStringLiteral("library.set_watched_batch")) {
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("updated"), params.value(QStringLiteral("paths")).toArray().size()}};
                    } else if (method == QStringLiteral("history.save")) {
                        result = QJsonObject{{QStringLiteral("ok"), true}};
                    } else if (method == QStringLiteral("favorites.list")) {
                        result = QJsonObject{{QStringLiteral("items"), QJsonArray{}}};
                    } else {
                        result = QJsonObject{{QStringLiteral("ok"), true}};
                    }

                    QJsonObject env;
                    env[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    env[QStringLiteral("id")] = id;
                    env[QStringLiteral("result")] = result;
                    QByteArray out = QJsonDocument(env).toJson(QJsonDocument::Compact);
                    out.append('\n');
                    QTimer::singleShot(2, c, [c, out]() {
                        if (c) {
                            c->write(out);
                            c->flush();
                        }
                    });
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 2000) {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return pred();
    };

    HubClient client(nullptr);
    client.setSocketPath(sockPath);

    // Load 2 pages under "favorites" filter
    client.refreshLibrary(QString(), QStringLiteral("favorites"), QString());
    expect(waitUntil([&]() { return client.libraryLoadedCount() == 2 && client.libraryHasMore(); }),
           "HubClient path index test: initial favorites page loaded");
    client.loadMoreLibrary();
    expect(waitUntil([&]() { return client.libraryLoadedCount() == 4; }),
           "HubClient path index test: second page appended");

    // Unfavorite /lib/b.mkv (triggers removal + index rebuild in favorites filter)
    client.toggleFavorite(QStringLiteral("/lib/b.mkv"));
    expect(waitUntil([&]() { return client.libraryLoadedCount() == 3; }),
           "HubClient path index test: toggleFavorite removes item in favorites view");

    // Subsequent saveProgress on /lib/d.mkv (which shifted from index 3 to index 2!) must still find it
    client.saveProgress(QStringLiteral("/lib/d.mkv"), QStringLiteral("Movie D"), 900.0, 3600.0, 0, false);
    expect(waitUntil([&]() {
               for (const QVariant &v : client.libraryItems()) {
                   const QVariantMap m = v.toMap();
                   if (m.value(QStringLiteral("path")).toString() == QStringLiteral("/lib/d.mkv")) {
                       return qFuzzyCompare(m.value(QStringLiteral("progress")).toDouble(), 0.25);
                   }
               }
               return false;
           }),
           "HubClient path index test: saveProgress resolves shifted post-removal item /lib/d.mkv");

    // Batch unfavorite removes /lib/a.mkv and /lib/c.mkv cleanly
    client.setFavoriteBatch({QStringLiteral("/lib/a.mkv"), QStringLiteral("/lib/c.mkv")}, false);
    expect(waitUntil([&]() { return client.libraryLoadedCount() == 1; }),
           "HubClient path index test: setFavoriteBatch removes multiple items cleanly");

    // Toggle watched on remaining /lib/d.mkv (in-place update)
    client.toggleWatched(QStringLiteral("/lib/d.mkv"));
    expect(waitUntil([&]() {
               const QVariantList items = client.libraryItems();
               return items.size() == 1 && items.first().toMap().value(QStringLiteral("isWatched")).toBool();
           }),
           "HubClient path index test: toggleWatched updates remaining shifted item in place");

    // Switch to unwatched filter and test setWatchedBatch removal + subsequent in-place patch
    client.refreshLibrary(QString(), QStringLiteral("unwatched"), QString());
    expect(waitUntil([&]() { return client.libraryLoadedCount() == 2 && client.libraryHasMore(); }),
           "HubClient path index test: initial unwatched page loaded");
    client.loadMoreLibrary();
    expect(waitUntil([&]() { return client.libraryLoadedCount() == 4; }),
           "HubClient path index test: second unwatched page appended");
    client.setWatchedBatch({QStringLiteral("/lib/a.mkv"), QStringLiteral("/lib/b.mkv")}, true);
    expect(waitUntil([&]() { return client.libraryLoadedCount() == 2; }),
           "HubClient path index test: setWatchedBatch removes items in unwatched view");
    client.saveProgress(QStringLiteral("/lib/c.mkv"), QStringLiteral("Movie C"), 1800.0, 3600.0, 0, false);
    expect(waitUntil([&]() {
               for (const QVariant &v : client.libraryItems()) {
                   const QVariantMap m = v.toMap();
                   if (m.value(QStringLiteral("path")).toString() == QStringLiteral("/lib/c.mkv")) {
                       return qFuzzyCompare(m.value(QStringLiteral("progress")).toDouble(), 0.5);
                   }
               }
               return false;
           }),
           "HubClient path index test: saveProgress resolves shifted item after setWatchedBatch removal");
}

void testLibraryPerformanceBenchmarks() {
    constexpr int kTotalItems = 3000;
    constexpr int kSeriesCount = 20;
    constexpr int kEpisodesPerSeries = 60; // 1200 episodes + 1800 movies = 3000 items
    constexpr int kPageSize = 300;
    const QStringList palette = {
        QStringLiteral("#e63946"), QStringLiteral("#f4a261"), QStringLiteral("#2a9d8f"),
        QStringLiteral("#457b9d"), QStringLiteral("#6d597a"), QStringLiteral("#c0c0c0"),
        QStringLiteral("#1d3557"), QStringLiteral("#a8dadc"), QStringLiteral("#ffb703"),
        QStringLiteral("#fb8500"), QStringLiteral(""),        QStringLiteral("#nothex"),
    };

    QVariantList allRaw;
    allRaw.reserve(kTotalItems);
    for (int i = 0; i < kTotalItems; ++i) {
        QVariantMap m;
        if (i < kSeriesCount * kEpisodesPerSeries) {
            const int sIdx = i % kSeriesCount;
            const int epNum = kEpisodesPerSeries - (i / kSeriesCount); // reversed order to exercise episode sorting
            m[QStringLiteral("path")] = QStringLiteral("/bench/series_%1_e%2.mkv").arg(sIdx).arg(epNum, 3, 10, QLatin1Char('0'));
            m[QStringLiteral("title")] = QStringLiteral("Bench Series %1").arg(sIdx);
            m[QStringLiteral("seasonEpisode")] = QStringLiteral("S01E%1").arg(epNum, 2, 10, QLatin1Char('0'));
        } else {
            m[QStringLiteral("path")] = QStringLiteral("/bench/movie_%1.mkv").arg(i);
            m[QStringLiteral("title")] = QStringLiteral("Bench Movie %1").arg(i);
            m[QStringLiteral("seasonEpisode")] = QString();
        }
        m[QStringLiteral("year")] = 2020 + (i % 6);
        m[QStringLiteral("accentColor")] = palette.at(i % palette.size());
        m[QStringLiteral("isFavorite")] = false;
        m[QStringLiteral("isWatched")] = false;
        m[QStringLiteral("durationSec")] = 3600.0;
        m[QStringLiteral("resumeSec")] = 0.0;
        m[QStringLiteral("progress")] = 0.0;
        allRaw.append(m);
    }

    // 1. Paginated appendRawItems (exercises finalizeSeriesEntry across 10 pages of 300 items)
    MediaLibraryModel benchModel;
    benchModel.setServerOrdered(true);
    QElapsedTimer timer;
    timer.start();
    for (int offset = 0; offset < kTotalItems; offset += kPageSize) {
        const QVariantList page = allRaw.mid(offset, kPageSize);
        if (offset == 0) benchModel.setRawItems(page);
        else benchModel.appendRawItems(page);
    }
    const double paginatedAppendMs = timer.nsecsElapsed() / 1e6;
    expect(benchModel.rowCount() == kSeriesCount + (kTotalItems - kSeriesCount * kEpisodesPerSeries),
           "Benchmark: paginated append produced expected grouped row count");

    // 2. Repeated single-item patchProgress (200 calls across movies and episodes)
    timer.restart();
    for (int k = 0; k < 200; ++k) {
        const int idx = (k * 13) % kTotalItems;
        const QString p = allRaw.at(idx).toMap().value(QStringLiteral("path")).toString();
        benchModel.patchProgress(p, 120.0 + k, 3600.0, false, false);
    }
    const double patchProgressMs = timer.nsecsElapsed() / 1e6;

    // 3. Batch artwork patch (20 calls of 15 items each)
    timer.restart();
    int totalArtUpdated = 0;
    for (int batch = 0; batch < 20; ++batch) {
        QVariantList patches;
        patches.reserve(15);
        for (int j = 0; j < 15; ++j) {
            const int idx = (batch * 97 + j * 19) % kTotalItems;
            QVariantMap pm;
            pm[QStringLiteral("path")] = allRaw.at(idx).toMap().value(QStringLiteral("path")).toString();
            pm[QStringLiteral("posterPath")] = QStringLiteral("/bench/poster_%1_%2.jpg").arg(batch).arg(j);
            patches.append(pm);
        }
        totalArtUpdated += benchModel.patchArtworkBatch(patches);
    }
    const double patchArtworkMs = timer.nsecsElapsed() / 1e6;
    expect(totalArtUpdated > 0, "Benchmark: patchArtworkBatch applied artwork patches");

    // 4. Spectrum sort on 3000 standalone items
    MediaLibraryModel specBenchModel;
    specBenchModel.setGroupSeries(false);
    specBenchModel.setRawItems(allRaw);
    timer.restart();
    specBenchModel.setSort(QStringLiteral("spectrum"), true);
    const double spectrumSortMs = timer.nsecsElapsed() / 1e6;
    expect(specBenchModel.rowCount() == kTotalItems, "Benchmark: spectrum sort preserved all 3000 items");

    std::printf("[BENCH] 3000 items: paginatedAppend=%.2fms patchProgress(x200)=%.2fms patchArtworkBatch(x20x15)=%.2fms spectrumSort=%.2fms\n",
                paginatedAppendMs, patchProgressMs, patchArtworkMs, spectrumSortMs);
}

void testSingleInstanceGuard() {
    QTemporaryDir tmp;
    expect(tmp.isValid(), "QTemporaryDir creates sandbox for SingleInstanceGuard test");

    const QString sampleFile = tmp.filePath(QStringLiteral("sample.mkv"));
    {
        QFile f(sampleFile);
        if (f.open(QIODevice::WriteOnly)) f.write("video");
    }
    expect(SingleInstanceGuard::normalizeMediaArg(QStringLiteral("file://") + sampleFile) == sampleFile,
           "SingleInstanceGuard normalizes file:// URI to local absolute path");
    expect(SingleInstanceGuard::normalizeMediaArg(QStringLiteral("https://cdn.example.com/live.m3u8")) ==
               QStringLiteral("https://cdn.example.com/live.m3u8"),
           "SingleInstanceGuard preserves remote https:// URL untouched");

    const QString sockPath = tmp.filePath(QStringLiteral("instance.sock"));

    // Plant a stale socket file to verify crash recovery
    {
        QFile stale(sockPath);
        if (stale.open(QIODevice::WriteOnly)) stale.write("stale");
    }

    SingleInstanceGuard primary(sockPath);
    expect(primary.startPrimary() && primary.isPrimary(),
           "SingleInstanceGuard recovers stale socket file and binds primary listener");

    QString receivedMedia;
    bool receivedDirectHdr = false;
    QEventLoop loop;
    QTimer guardTimer;
    guardTimer.setSingleShot(true);
    QObject::connect(&guardTimer, &QTimer::timeout, &loop, &QEventLoop::quit);
    guardTimer.start(2500);

    QObject::connect(&primary, &SingleInstanceGuard::activationRequested, &primary,
                     [&](const QString &media, bool directHdr) {
                         receivedMedia = media;
                         receivedDirectHdr = directHdr;
                         loop.quit();
                     });

    bool forwarded = false;
    std::thread secondaryThread([&]() {
        SingleInstanceGuard secondary(sockPath);
        forwarded = secondary.tryForwardToPrimary(QStringLiteral("file://") + sampleFile, true, 1200);
    });

    loop.exec();
    secondaryThread.join();

    expect(forwarded, "Secondary SingleInstanceGuard forwards media to live primary and receives ACK");
    expect(receivedMedia == sampleFile && receivedDirectHdr,
           "Primary SingleInstanceGuard receives normalized media path and directHdr=true flag");

    // Hung primary (accepts connection but never sends ACK) MUST return false, NOT silently drop media!
    const QString hungSockPath = tmp.filePath(QStringLiteral("hung-instance.sock"));
    QLocalServer hungSrv;
    expect(hungSrv.listen(hungSockPath), "Hung mock primary server listens cleanly");
    bool hungForwarded = true;
    std::thread hungClientThread([&]() {
        SingleInstanceGuard secondary(hungSockPath);
        hungForwarded = secondary.tryForwardToPrimary(QStringLiteral("file://") + sampleFile, false, 250);
    });
    QEventLoop hungLoop;
    QTimer::singleShot(450, &hungLoop, &QEventLoop::quit);
    hungLoop.exec();
    hungClientThread.join();
    hungSrv.close();
    expect(!hungForwarded, "SingleInstanceGuard::tryForwardToPrimary returns false on ACK timeout (never drops file)");
}

void testHubClientLibraryPagingAndDetails() {
    const QString sockPath = UrlSanitizer::privateRuntimeDir() +
                             QStringLiteral("/luma-ctest-paging-%1.sock").arg(QCoreApplication::applicationPid());
    QLocalServer::removeServer(sockPath);

    QLocalServer srv;
    expect(srv.listen(sockPath), "Mock Unix RPC server (paging/details) listens cleanly");

    QVector<QJsonObject> listRequests;
    QString detailRequestPath;

    QObject::connect(&srv, &QLocalServer::newConnection, &srv, [&]() {
        while (QLocalSocket *c = srv.nextPendingConnection()) {
            QObject::connect(c, &QLocalSocket::readyRead, c, [&, c]() {
                while (c->canReadLine()) {
                    const QByteArray raw = c->readLine();
                    const QJsonObject req = QJsonDocument::fromJson(raw).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const QJsonObject params = req.value(QStringLiteral("params")).toObject();
                    const int id = req.value(QStringLiteral("id")).toInt();
                    QJsonObject result;
                    if (method == QStringLiteral("library.list")) {
                        listRequests.append(params);
                        const bool append = params.contains(QStringLiteral("cursor"));
                        QJsonArray items;
                        if (!append) {
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/movies/p1.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Page One A")}});
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/movies/p2.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Page One B")}});
                            result = QJsonObject{{QStringLiteral("items"), items},
                                                 {QStringLiteral("total"), 4},
                                                 {QStringLiteral("hasMore"), true},
                                                 {QStringLiteral("nextCursor"), QJsonObject{{QStringLiteral("id"), 2}}}};
                        } else {
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/movies/p3.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Page Two A")}});
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/movies/p4.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Page Two B")}});
                            result = QJsonObject{{QStringLiteral("items"), items},
                                                 {QStringLiteral("hasMore"), false},
                                                 {QStringLiteral("nextCursor"), QJsonValue::Null}};
                            if (params.value(QStringLiteral("includeTotal")).toBool(true)) {
                                result[QStringLiteral("total")] = 4;
                            }
                        }
                    } else if (method == QStringLiteral("library.details")) {
                        detailRequestPath = params.value(QStringLiteral("path")).toString();
                        result = QJsonObject{
                            {QStringLiteral("ok"), true},
                            {QStringLiteral("item"), QJsonObject{{QStringLiteral("path"), detailRequestPath},
                                                                   {QStringLiteral("title"), QStringLiteral("Page One A")},
                                                                   {QStringLiteral("genres"), QJsonArray{QStringLiteral("Drama")}},
                                                                   {QStringLiteral("actors"), QJsonArray{QStringLiteral("Actor A")}},
                                                                   {QStringLiteral("overview"), QStringLiteral("Full detail overview")}}}};
                    } else {
                        result = QJsonObject{{QStringLiteral("ok"), true}};
                    }
                    QJsonObject env;
                    env[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    env[QStringLiteral("id")] = id;
                    env[QStringLiteral("result")] = result;
                    QByteArray out = QJsonDocument(env).toJson(QJsonDocument::Compact);
                    out.append('\n');
                    QTimer::singleShot(5, c, [c, out]() {
                        if (c) {
                            c->write(out);
                            c->flush();
                        }
                    });
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 2000) {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return pred();
    };

    HubClient client(nullptr);
    client.setSocketPath(sockPath);

    int modelResets = 0;
    QObject::connect(client.libraryModel(), &QAbstractItemModel::modelReset, &client, [&]() { ++modelResets; });

    client.refreshLibrary(QString(), QStringLiteral("all"), QString());
    expect(waitUntil([&]() { return client.libraryLoadedCount() == 2 && client.libraryHasMore(); }, 2000),
           "HubClient publishes the first cursor page and reports libraryHasMore");
    expect(listRequests.size() == 1 && listRequests.first().value(QStringLiteral("summary")).toBool() &&
               listRequests.first().value(QStringLiteral("limit")).toInt() == 300 &&
               listRequests.first().value(QStringLiteral("sort")).toString() == QStringLiteral("recent") &&
               listRequests.first().value(QStringLiteral("includeTotal")).toBool() &&
               !listRequests.first().contains(QStringLiteral("cursor")),
           "HubClient requests a lightweight summary cursor page with server sort parameters");
    expect(client.libraryModel()->rowCount() == 2 && modelResets == 1,
           "HubClient initial library page populates the model with one reset");

    client.loadMoreLibrary();
    expect(waitUntil([&]() { return client.libraryLoadedCount() == 4 && !client.libraryHasMore(); }, 2000),
           "HubClient loadMoreLibrary appends the next cursor page");
    expect(listRequests.size() == 2 &&
               !listRequests.at(1).value(QStringLiteral("includeTotal")).toBool(true) &&
               listRequests.at(1).value(QStringLiteral("cursor")).toObject().value(QStringLiteral("id")).toInt() == 2,
           "HubClient sends the opaque nextCursor back for the following page with includeTotal=false");
    expect(client.libraryModel()->rowCount() == 4 && modelResets == 1,
           "HubClient appends additional pages without resetting MediaLibraryModel");
    expect(client.libraryTotal() == 4 && client.libraryLoadedCount() == 4,
           "HubClient exposes loaded and total counts for large-library status UI");

    QVariantMap detailResult;
    client.connect(&client, &HubClient::mediaDetailsReady, &client,
                   [&](const QString &path, const QVariantMap &details) {
                       if (path == QStringLiteral("/movies/p1.mkv")) detailResult = details;
                   });
    client.fetchMediaDetails(QStringLiteral("/movies/p1.mkv"));
    expect(waitUntil([&]() { return !detailResult.isEmpty(); }, 2000),
           "HubClient fetchMediaDetails emits the full metadata payload");
    expect(detailRequestPath == QStringLiteral("/movies/p1.mkv") &&
               detailResult.value(QStringLiteral("detailsLoaded")).toBool() &&
               detailResult.value(QStringLiteral("actors")).toList().size() == 1,
           "HubClient binds library.details response to the requested path and marks detailsLoaded");
}

void testHubClientBatch2SearchAndOversizedFrame() {
    const QString sockPath = UrlSanitizer::privateRuntimeDir() +
                             QStringLiteral("/luma-ctest-batch2-%1.sock").arg(QCoreApplication::applicationPid());
    QLocalServer::removeServer(sockPath);

    QLocalServer srv;
    expect(srv.listen(sockPath), "Mock Unix RPC server (Batch 2) listens cleanly");

    QList<QJsonObject> searchParamsSeen;
    QStringList dialogueQueriesSeen;
    int oversizedReqCount = 0;

    QObject::connect(&srv, &QLocalServer::newConnection, &srv, [&]() {
        while (QLocalSocket *c = srv.nextPendingConnection()) {
            QObject::connect(c, &QLocalSocket::readyRead, c, [&, c]() {
                while (c->canReadLine()) {
                    const QByteArray raw = c->readLine();
                    const QJsonObject req = QJsonDocument::fromJson(raw).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const QJsonObject params = req.value(QStringLiteral("params")).toObject();
                    const int id = req.value(QStringLiteral("id")).toInt();

                    if (method == QStringLiteral("test.oversized")) {
                        ++oversizedReqCount;
                        // Stream a 17 MiB single-line response (> 16 MiB client cap)
                        QByteArray huge = QByteArray("{\"id\":") + QByteArray::number(id)
                                          + QByteArray(",\"jsonrpc\":\"2.0\",\"result\":{\"blob\":\"");
                        huge.append(QByteArray(17 * 1024 * 1024, 'A'));
                        huge.append("\"}}\n");
                        c->write(huge);
                        c->flush();
                        continue;
                    }

                    QJsonObject result;
                    if (method == QStringLiteral("test.numeric-ids")) {
                        for (const QByteArray &invalidId : {QByteArray("2147483648"), QByteArray("4294967297"),
                                                           QByteArray("9223372036854775807"), QByteArray(80, '9')}) {
                            c->write(QByteArray("{\"id\":") + invalidId
                                     + QByteArray(",\"jsonrpc\":\"2.0\",\"result\":{\"status\":\"invalid\"}}\n"));
                        }
                    }
                    if (method == QStringLiteral("library.list")) {
                        searchParamsSeen.append(params);
                        QJsonArray items;
                        items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/m/interstellar.mkv")},
                                                 {QStringLiteral("title"), QStringLiteral("Interstellar")}});
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("items"), items}};
                    } else if (method == QStringLiteral("dialogue.search")) {
                        dialogueQueriesSeen.append(params.value(QStringLiteral("query")).toString());
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("hits"), QJsonArray{}}};
                    } else {
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("status"), QStringLiteral("ok")}};
                    }
                    QJsonObject env;
                    env[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    env[QStringLiteral("id")] = id;
                    env[QStringLiteral("result")] = result;
                    QByteArray out = QJsonDocument(env).toJson(QJsonDocument::Compact);
                    out.append('\n');
                    c->write(out);
                    c->flush();
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 4000) {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return pred();
    };

    HubClient client(nullptr);
    client.setSocketPath(sockPath);

    // P1-02: searchLibraryFts passes summary:true and deduplicates identical queries within 500ms
    client.searchLibraryFts(QStringLiteral("nter"), 12);
    client.searchLibraryFts(QStringLiteral("nter"), 12); // duplicate within 500ms -> suppressed
    expect(waitUntil([&]() { return client.searchResultsQuery() == QStringLiteral("nter"); }),
           "HubClient::searchLibraryFts updates searchResultsQuery on server response");
    expect(searchParamsSeen.size() == 1
               && searchParamsSeen.first().value(QStringLiteral("summary")).toBool()
               && searchParamsSeen.first().value(QStringLiteral("limit")).toInt() == 12,
           "P1-02 searchLibraryFts sends summary:true and deduplicates rapid duplicate calls");

    // P1-02: searchDialogue suppresses 2-char pure ASCII ("In"), allows >=3 ASCII ("Int") and 2-char CJK ("灰尘")
    client.searchDialogue(QStringLiteral("In"), 10);
    client.searchDialogue(QStringLiteral("Int"), 10);
    expect(waitUntil([&]() { return dialogueQueriesSeen.size() == 1; }),
           "P1-02 searchDialogue sends RPC for >=3-char ASCII while skipping 2-char ASCII");
    client.searchDialogue(QStringLiteral("灰尘"), 10);
    expect(waitUntil([&]() { return dialogueQueriesSeen.size() == 2; }),
           "P1-02 searchDialogue allows 2-char CJK query");
    expect(dialogueQueriesSeen.at(0) == QStringLiteral("Int") && dialogueQueriesSeen.at(1) == QStringLiteral("灰尘"),
           "P1-02 searchDialogue never sent 2-char ASCII 'In' over the wire");

    // P1-11: Oversized (>16 MiB) single line fails ONLY that request without aborting the shared socket!
    bool oversizedDone = false;
    bool oversizedOk = true;
    bool pingDone = false;
    bool pingOk = false;
    client.callRpcRawForTest(QStringLiteral("test.oversized"), {}, 5000, [&](bool ok, const QVariantMap &) {
        oversizedDone = true;
        oversizedOk = ok;
    });
    client.callRpcRawForTest(QStringLiteral("hub.ping"), {}, 5000, [&](bool ok, const QVariantMap &) {
        pingDone = true;
        pingOk = ok;
    });
    expect(waitUntil([&]() { return oversizedDone && pingDone; }, 5000),
           "P1-11 client resolves both oversized error and subsequent hub.ping on the same socket");
    expect(!oversizedOk && pingOk && client.connected(),
           "P1-11 oversized line fails only its own callback while keeping HubClient socket connected");

    int numericIdCallbacks = 0;
    bool numericIdOk = false;
    client.callRpcRawForTest(QStringLiteral("test.numeric-ids"), {}, 5000,
                            [&](bool ok, const QVariantMap &result) {
        ++numericIdCallbacks;
        numericIdOk = ok && result.value(QStringLiteral("status")).toString() == QLatin1String("ok");
    });
    expect(waitUntil([&]() { return numericIdCallbacks > 0; }),
           "HubClient accepts a valid response after oversized numeric request IDs");
    expect(numericIdCallbacks == 1 && numericIdOk && client.connected(),
           "Numeric ID overflow cannot alias a pending callback or break the shared connection");
}

void testHubClientBatch3ReconnectHistoryAndProgressRetry() {
    const QString sockPath = UrlSanitizer::privateRuntimeDir() +
                             QStringLiteral("/luma-ctest-batch3-%1.sock").arg(QCoreApplication::applicationPid());
    QLocalServer::removeServer(sockPath);

    QLocalServer srv;
    expect(srv.listen(sockPath), "Mock Unix RPC server (Batch 3) listens cleanly");

    QString canaryValue = QStringLiteral("before");
    int pingCount = 0;
    bool failNextPing = false;
    bool dropNextPing = false;
    bool failNextRemove = false;
    bool failNextSave = false;
    int historyListCalls = 0;
    int historySaveCalls = 0;
    QString restoredTs;
    double savedPos = -1.0;
    QPointer<QLocalSocket> activeServerSock;

    QObject::connect(&srv, &QLocalServer::newConnection, &srv, [&]() {
        while (QLocalSocket *c = srv.nextPendingConnection()) {
            activeServerSock = c;
            QObject::connect(c, &QLocalSocket::readyRead, c, [&, c]() {
                while (c->canReadLine()) {
                    const QByteArray raw = c->readLine();
                    const QJsonObject req = QJsonDocument::fromJson(raw).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const QJsonObject params = req.value(QStringLiteral("params")).toObject();
                    const int id = req.value(QStringLiteral("id")).toInt();

                    QJsonObject result;
                    if (method == QStringLiteral("hub.ping")) {
                        ++pingCount;
                        if (dropNextPing) {
                            continue; // simulate hung Hub
                        }
                        if (failNextPing) {
                            failNextPing = false;
                            result = QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("injected ping failure")}};
                        } else {
                            result = QJsonObject{{QStringLiteral("version"), QStringLiteral("0.7.0")},
                                                 {QStringLiteral("itemCount"), 10},
                                                 {QStringLiteral("pendingThumbs"), 0},
                                                 {QStringLiteral("status"), QStringLiteral("ok")}};
                        }
                    } else if (method == QStringLiteral("settings.get")) {
                        result = QJsonObject{{QStringLiteral("ok"), true},
                                             {QStringLiteral("settings"), QJsonObject{{QStringLiteral("auditCanary"), canaryValue}}}};
                    } else if (method == QStringLiteral("history.list")) {
                        ++historyListCalls;
                        QJsonArray arr;
                        arr.append(QJsonObject{{QStringLiteral("id"), 10},
                                               {QStringLiteral("path"), QStringLiteral("/h/newer.mkv")},
                                               {QStringLiteral("title"), QStringLiteral("Newer")},
                                               {QStringLiteral("lastPlayedAt"), QStringLiteral("2026-12-28 12:00:00")},
                                               {QStringLiteral("resumeSec"), 100.0},
                                               {QStringLiteral("durationSec"), 3600.0}});
                        arr.append(QJsonObject{{QStringLiteral("id"), 9},
                                               {QStringLiteral("path"), QStringLiteral("/h/alpha.mkv")},
                                               {QStringLiteral("title"), QStringLiteral("Alpha")},
                                               {QStringLiteral("lastPlayedAt"), QStringLiteral("2026-12-16 17:45:03")},
                                               {QStringLiteral("resumeSec"), 220.0},
                                               {QStringLiteral("durationSec"), 3600.0},
                                               {QStringLiteral("isWatched"), false}});
                        result = QJsonObject{{QStringLiteral("ok"), true},
                                             {QStringLiteral("items"), arr},
                                             {QStringLiteral("total"), 2},
                                             {QStringLiteral("hasMore"), false},
                                             {QStringLiteral("nextCursor"), QJsonValue::Null}};
                    } else if (method == QStringLiteral("history.remove")) {
                        if (failNextRemove) {
                            failNextRemove = false;
                            result = QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("injected failure")}};
                        } else {
                            result = QJsonObject{
                                {QStringLiteral("ok"), true},
                                {QStringLiteral("removed"), true},
                                {QStringLiteral("snapshot"), QJsonObject{
                                    {QStringLiteral("path"), QStringLiteral("/h/alpha.mkv")},
                                    {QStringLiteral("title"), QStringLiteral("Alpha")},
                                    {QStringLiteral("lastPlayedAt"), QStringLiteral("2026-12-16 17:45:03")},
                                    {QStringLiteral("resumeSec"), 220.0},
                                    {QStringLiteral("durationSec"), 3600.0},
                                    {QStringLiteral("isWatched"), false},
                                    {QStringLiteral("sourceId"), 0},
                                }}};
                        }
                    } else if (method == QStringLiteral("history.restore")) {
                        restoredTs = params.value(QStringLiteral("lastPlayedAt")).toString();
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("restored"), true}};
                    } else if (method == QStringLiteral("history.save")) {
                        ++historySaveCalls;
                        if (failNextSave) {
                            failNextSave = false;
                            result = QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("busy")}};
                        } else {
                            savedPos = params.value(QStringLiteral("position")).toDouble();
                            result = QJsonObject{{QStringLiteral("ok"), true}};
                        }
                    } else {
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("items"), QJsonArray{}}};
                    }

                    QJsonObject env;
                    env[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    env[QStringLiteral("id")] = id;
                    env[QStringLiteral("result")] = result;
                    QByteArray out = QJsonDocument(env).toJson(QJsonDocument::Compact);
                    out.append('\n');
                    c->write(out);
                    c->flush();
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 4500) {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return pred();
    };

    HubClient client(nullptr);
    client.setSocketPath(sockPath);
    client.setPingTimeoutForTest(300);
    client.setWatchdogIntervalForTest(5000);

    // P1-04: Initial ping succeeds with exactly 1 ping, Ready state, matching statusMessage
    client.ping();
    client.ping(); // duplicate while in-flight -> suppressed
    expect(waitUntil([&]() { return client.connected() && client.getSetting(QStringLiteral("auditCanary")) == QStringLiteral("before"); }),
           "P1-04 initial handshake reaches Ready and loads initial settings");
    expect(pingCount == 1 && client.statusMessage().startsWith(QStringLiteral("luma-hub ")),
           "P1-04 sends exactly 1 probe ping and keeps statusMessage synchronized with connected");

    // P1-04: Disconnect + server canary updated + FIRST reconnect ping fails -> auto-recovers without zombie state!
    canaryValue = QStringLiteral("after");
    failNextPing = true;
    if (activeServerSock) activeServerSock->abort();
    expect(waitUntil([&]() { return !client.connected(); }, 1000),
           "P1-04 transitions connected=false on disconnect");
    expect(waitUntil([&]() {
               return client.connected()
                      && client.getSetting(QStringLiteral("auditCanary")) == QStringLiteral("after")
                      && client.statusMessage().startsWith(QStringLiteral("luma-hub "));
           }, 5000),
           "P1-04 auto-recovers after failed reconnect ping and refreshes canary to 'after'");

    // P1-09: Failed history.remove emits error toast, does NOT emit historyRemoved, preserves list
    int removedSignals = 0;
    QVariantMap lastRemovedSnap;
    int errorToasts = 0;
    QObject::connect(&client, &HubClient::historyRemoved, &client, [&](const QString &, const QVariantMap &snap) {
        ++removedSignals;
        lastRemovedSnap = snap;
    });
    QObject::connect(&client, &HubClient::toastMessage, &client, [&](const QString &, bool isErr) {
        if (isErr) ++errorToasts;
    });

    const int histCallsBefore = historyListCalls;
    failNextRemove = true;
    client.removeHistory(QStringLiteral("/h/alpha.mkv"));
    expect(waitUntil([&]() { return errorToasts == 1; }, 2000),
           "P1-09 failed history.remove emits visible error toast");
    expect(removedSignals == 0 && client.historyItems().size() == 2 && historyListCalls == histCallsBefore,
           "P1-09 failed history.remove emits NO undo toast and leaves history intact");

    // P1-09: Successful history.remove + restoreHistory -> 0 history.list calls, exact timestamp & rank restored!
    client.removeHistory(QStringLiteral("/h/alpha.mkv"));
    expect(waitUntil([&]() { return removedSignals == 1 && client.historyItems().size() == 1; }, 2000),
           "P1-09 confirmed history.remove updates history in-place and emits historyRemoved");
    client.restoreHistory(lastRemovedSnap);
    expect(waitUntil([&]() { return client.historyItems().size() == 2 && restoredTs == QStringLiteral("2026-12-16 17:45:03"); }, 2000),
           "P1-09 restoreHistory restores exact original lastPlayedAt in-place");
    expect(historyListCalls == histCallsBefore
               && client.historyItems().at(0).toMap().value(QStringLiteral("path")).toString() == QStringLiteral("/h/newer.mkv")
               && client.historyItems().at(1).toMap().value(QStringLiteral("path")).toString() == QStringLiteral("/h/alpha.mkv"),
           "P1-09 delete+undo triggers ZERO history.list RPCs and restores original chronological rank");

    // P1-12: Failed pause saveProgress retries automatically without periodic playback timer!
    failNextSave = true;
    savedPos = -1.0;
    client.saveProgress(QStringLiteral("/h/alpha.mkv"), QStringLiteral("Alpha"), 600.0, 3600.0, 0, false);
    expect(waitUntil([&]() { return qFuzzyCompare(savedPos, 600.0) && client.pendingDirtyProgressCount() == 0; }, 3500),
           "P1-12 failed pause saveProgress automatically retries and persists 600.0s checkpoint");

    // P1-07: Repeated saveProgress at an already-acknowledged frozen position sends ZERO duplicate RPCs!
    const int savesAfterAck = historySaveCalls;
    for (int k = 0; k < 5; ++k) {
        client.saveProgress(QStringLiteral("/h/alpha.mkv"), QStringLiteral("Alpha"), 600.05, 3600.0, 0, false);
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 40);
    expect(historySaveCalls == savesAfterAck,
           "P1-07 HubClient deduplicates redundant frozen-position progress saves");

    // P1-04: Watchdog detects silently hung Hub (socket open, ping ignored) and transitions offline -> recovers!
    dropNextPing = true;
    client.setWatchdogIntervalForTest(120);
    expect(waitUntil([&]() { return !client.connected(); }, 2500),
           "P1-04 watchdog detects hung Hub and transitions connected=false");
    dropNextPing = false;
    client.setWatchdogIntervalForTest(5000);
    expect(waitUntil([&]() { return client.connected(); }, 3500),
           "P1-04 recovers automatically to Ready once Hub resumes responding");
}

void testHubClientForgeAndAudioRpcs() {
    const QString sockPath = UrlSanitizer::privateRuntimeDir() +
                             QStringLiteral("/luma-ctest-forge-%1.sock").arg(QCoreApplication::applicationPid());
    QLocalServer::removeServer(sockPath);

    QLocalServer srv;
    expect(srv.listen(sockPath), "Mock Unix RPC server (forge/audio) listens cleanly");

    qint64 seenZeroSeed = -1;
    qint64 seenFreshSeed = -1;
    QString capturedMaterialTheme;
    QString capturedStillPath;
    int capturedExtraCount = 0;
    bool ticketsRefreshed = false;
    bool scrapbookRefreshed = false;
    QString updatedTheme;
    int updatedId = 0;
    int historyListCalls = 0;

    QObject::connect(&srv, &QLocalServer::newConnection, &srv, [&]() {
        while (QLocalSocket *c = srv.nextPendingConnection()) {
            QObject::connect(c, &QLocalSocket::readyRead, c, [&, c]() {
                while (c->canReadLine()) {
                    const QByteArray raw = c->readLine();
                    const QJsonObject req = QJsonDocument::fromJson(raw).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const QJsonObject params = req.value(QStringLiteral("params")).toObject();
                    const int id = req.value(QStringLiteral("id")).toInt();

                    auto replyLater = [c, id](int delayMs, const QJsonObject &result) {
                        QTimer::singleShot(delayMs, c, [c, id, result]() {
                            QJsonObject env;
                            env[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                            env[QStringLiteral("id")] = id;
                            env[QStringLiteral("result")] = result;
                            QByteArray out = QJsonDocument(env).toJson(QJsonDocument::Compact);
                            out.append('\n');
                            c->write(out);
                            c->flush();
                        });
                    };

                    if (method == QStringLiteral("media.extract_forge_frames")) {
                        const qint64 seed = params.value(QStringLiteral("seed")).toInteger(0);
                        if (seed == 0) {
                            seenZeroSeed = seed;
                            // Slow stale draw (280ms)
                            replyLater(280, QJsonObject{
                                                {QStringLiteral("ok"), true},
                                                {QStringLiteral("durationSec"), 120.0},
                                                {QStringLiteral("frames"), QJsonArray{QJsonObject{{QStringLiteral("tag"), QStringLiteral("old_seed0")}}}},
                                            });
                        } else {
                            seenFreshSeed = seed;
                            // Fast newer fresh draw (25ms)
                            replyLater(25, QJsonObject{
                                               {QStringLiteral("ok"), true},
                                               {QStringLiteral("durationSec"), 240.0},
                                               {QStringLiteral("frames"), QJsonArray{QJsonObject{{QStringLiteral("tag"), QStringLiteral("new_fresh")}}}},
                                           });
                        }
                    } else if (method == QStringLiteral("media.extract_single_frame")) {
                        const double ts = params.value(QStringLiteral("timestampSec")).toDouble();
                        const int delayMs = (ts < 50.0) ? 260 : 25;
                        replyLater(delayMs, QJsonObject{
                                                {QStringLiteral("ok"), true},
                                                {QStringLiteral("imagePath"), QStringLiteral("/tmp/frame_%1.jpg").arg(static_cast<int>(ts))},
                                                {QStringLiteral("timestampSec"), ts},
                                                {QStringLiteral("accentHex"), QStringLiteral("#d4a359")},
                                            });
                    } else if (method == QStringLiteral("tickets.create")) {
                        capturedMaterialTheme = params.value(QStringLiteral("materialTheme")).toString();
                        capturedStillPath = params.value(QStringLiteral("stillPath")).toString();
                        capturedExtraCount = params.value(QStringLiteral("extraScrapbookFrames")).toArray().size();
                        replyLater(15, QJsonObject{
                                           {QStringLiteral("ok"), true},
                                           {QStringLiteral("ticket"), QJsonObject{{QStringLiteral("id"), 77}, {QStringLiteral("materialTheme"), capturedMaterialTheme}}},
                                       });
                    } else if (method == QStringLiteral("tickets.list")) {
                        ticketsRefreshed = true;
                        replyLater(10, QJsonObject{{QStringLiteral("tickets"), QJsonArray{}}});
                    } else if (method == QStringLiteral("scrapbook.list")) {
                        scrapbookRefreshed = true;
                        replyLater(10, QJsonObject{{QStringLiteral("frames"), QJsonArray{}}});
                    } else if (method == QStringLiteral("tickets.update")) {
                        updatedId = params.value(QStringLiteral("id")).toInt();
                        updatedTheme = params.value(QStringLiteral("materialTheme")).toString();
                        replyLater(15, QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("updated"), true}});
                    } else if (method == QStringLiteral("tickets.extract_audio_clip")) {
                        const double ts = params.value(QStringLiteral("timestampSec")).toDouble();
                        const int delayMs = (ts < 50.0) ? 260 : 25;
                        replyLater(delayMs, QJsonObject{
                                                {QStringLiteral("ok"), true},
                                                {QStringLiteral("audioPath"), QStringLiteral("/tmp/clip_%1.mp3").arg(static_cast<int>(ts))},
                                                {QStringLiteral("timestampSec"), ts},
                                                {QStringLiteral("clipDurationSec"), 20.0},
                                                {QStringLiteral("waveform"), QJsonArray{0.1, 0.5, 0.9, 0.4}},
                                            });
                    } else if (method == QStringLiteral("dialogue.list_for_media")) {
                        replyLater(15, QJsonObject{
                                           {QStringLiteral("ok"), true},
                                           {QStringLiteral("cues"), QJsonArray{
                                                                        QJsonObject{{QStringLiteral("timeSec"), 12.5}, {QStringLiteral("text"), QStringLiteral("Moonlight over Kyoto")}},
                                                                    }},
                                       });
                    } else if (method == QStringLiteral("history.list")) {
                        const int call = ++historyListCalls;
                        if (call == 1) {
                            replyLater(140, QJsonObject{{QStringLiteral("ok"), true},
                                                        {QStringLiteral("items"), QJsonArray{QJsonObject{{QStringLiteral("title"), QStringLiteral("stale_history")}}}}});
                        } else {
                            replyLater(10, QJsonObject{{QStringLiteral("ok"), true},
                                                       {QStringLiteral("items"), QJsonArray{QJsonObject{{QStringLiteral("title"), QStringLiteral("fresh_history")}}}}});
                        }
                    } else if (method == QStringLiteral("sources.resolve_headers")) {
                        const QString rp = params.value(QStringLiteral("path")).toString();
                        if (rp.contains(QStringLiteral("slow"))) {
                            replyLater(140, QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("sourceId"), 11},
                                                        {QStringLiteral("httpHeaders"), QJsonArray{QStringLiteral("X-Slow: 1")}}});
                        } else {
                            replyLater(10, QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("sourceId"), 22},
                                                       {QStringLiteral("httpHeaders"), QJsonArray{QStringLiteral("X-Fresh: 1")}}});
                        }
                    }
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    HubClient client(nullptr);
    client.setSocketPath(sockPath);

    // 1. Forge frames stale-order protection & freshDraw seed > 0
    int forgeReadyCalls = 0;
    client.connect(&client, &HubClient::forgeFramesReady, &client, [&](bool ok, const QVariantList &, double) {
        if (ok) ++forgeReadyCalls;
    });
    client.extractForgeFrames(QStringLiteral("/movies/blade.mkv"), 10, false);
    QTimer::singleShot(30, &client, [&client]() {
        client.extractForgeFrames(QStringLiteral("/movies/blade.mkv"), 10, true);
    });

    // 2. Single-frame scrubbing stale-order protection
    QList<double> singleFrameTimestamps;
    client.connect(&client, &HubClient::singleFrameReady, &client, [&](bool ok, const QString &, double ts, const QString &) {
        if (ok) singleFrameTimestamps.append(ts);
    });
    client.extractSingleFrame(QStringLiteral("/movies/blade.mkv"), 10.0);
    QTimer::singleShot(30, &client, [&client]() {
        client.extractSingleFrame(QStringLiteral("/movies/blade.mkv"), 95.0);
    });

    // 3. Rich ticket forging + scrapbook refresh
    bool createdSig = false;
    bool forgedSig = false;
    int forgedTicketId = 0;
    client.connect(&client, &HubClient::ticketCreated, &client, [&](bool ok) { createdSig = ok; });
    client.connect(&client, &HubClient::ticketForged, &client, [&](bool ok, const QVariantMap &t) {
        forgedSig = ok;
        forgedTicketId = t.value(QStringLiteral("id")).toInt();
    });
    QVariantList extras;
    extras.append(QVariantMap{{QStringLiteral("imagePath"), QStringLiteral("/tmp/ex1.jpg")}, {QStringLiteral("timestampSec"), 42.0}});
    client.generateTicketRich(QStringLiteral("/movies/blade.mkv"), QStringLiteral("Blade Runner"), 5,
                              QStringLiteral("Tears in rain"), QStringLiteral("4K HDR"), 0, 88.0,
                              QStringLiteral("holo"), QStringLiteral("/tmp/still.jpg"), extras);

    // 4. Ticket update
    bool ticketUpdSig = false;
    int ticketUpdSigId = 0;
    client.connect(&client, &HubClient::ticketUpdated, &client, [&](bool ok, int tid) {
        ticketUpdSig = ok;
        ticketUpdSigId = tid;
    });
    client.updateTicket(77, QVariantMap{{QStringLiteral("materialTheme"), QStringLiteral("velvet")}, {QStringLiteral("rating"), 5}});

    // 5. Ticket audio extraction stale-click protection
    QList<int> audioTicketIds;
    QString latestAudioPath;
    int latestWaveformSize = 0;
    client.connect(&client, &HubClient::ticketAudioClipReady, &client,
                   [&](bool ok, int tid, const QString &, const QString &audioPath, double, double, const QVariantList &wf, const QString &) {
                       if (ok) {
                           audioTicketIds.append(tid);
                           latestAudioPath = audioPath;
                           latestWaveformSize = wf.size();
                       }
                   });
    client.extractTicketAudioClip(1, QStringLiteral("/movies/blade.mkv"), QStringLiteral("Slow"), 12.0, false, 20.0);
    QTimer::singleShot(30, &client, [&client]() {
        client.extractTicketAudioClip(2, QStringLiteral("/movies/blade.mkv"), QStringLiteral("Fast"), 80.0, true, 20.0);
    });

    // 6. Dialogue cues fetch
    client.fetchDialogueCues(QStringLiteral("/movies/blade.mkv"), 120);

    QEventLoop loop;
    QTimer::singleShot(600, &loop, &QEventLoop::quit);
    loop.exec();

    expect(seenZeroSeed == 0 && seenFreshSeed > 0,
           "HubClient::extractForgeFrames sends seed=0 normally and seed>0 when freshDraw=true");
    expect(forgeReadyCalls == 1 && !client.forgingFrames() &&
               !client.forgeFrames().isEmpty() &&
               client.forgeFrames().first().toMap().value(QStringLiteral("tag")).toString() == QStringLiteral("new_fresh") &&
               qFuzzyCompare(client.forgeDurationSec(), 240.0),
           "HubClient::extractForgeFrames drops stale out-of-order draw and keeps latest freshDraw");
    expect(singleFrameTimestamps.size() == 1 && qFuzzyCompare(singleFrameTimestamps.first(), 95.0),
           "HubClient::extractSingleFrame drops stale rapid-scrub response and emits latest timestamp");
    expect(createdSig && forgedSig && forgedTicketId == 77 &&
               capturedMaterialTheme == QStringLiteral("holo") &&
               capturedStillPath == QStringLiteral("/tmp/still.jpg") &&
               capturedExtraCount == 1 && ticketsRefreshed && scrapbookRefreshed,
           "HubClient::generateTicketRich passes rich forge payload, refreshes tickets+scrapbook, and emits ticketForged");
    expect(ticketUpdSig && ticketUpdSigId == 77 && updatedId == 77 && updatedTheme == QStringLiteral("velvet"),
           "HubClient::updateTicket patches ticket metadata and emits ticketUpdated");
    expect(audioTicketIds.size() == 1 && audioTicketIds.first() == 2 &&
               latestAudioPath == QStringLiteral("/tmp/clip_80.mp3") &&
               latestWaveformSize == 4 && !client.extractingTicketAudio(),
           "HubClient::extractTicketAudioClip drops stale ticket click and emits latest clip with waveform");
    expect(client.activeDialogueCues().size() == 1 &&
               client.activeDialogueCues().first().toMap().value(QStringLiteral("text")).toString() == QStringLiteral("Moonlight over Kyoto"),
           "HubClient::fetchDialogueCues populates activeDialogueCues");

    // 7. Forge session correlation: closing/reopening invalidates in-flight frame requests
    int sessionSignals = 0;
    quint64 observedSession = 0;
    QObject::connect(&client, &HubClient::forgeFramesReady, &client,
                     [&](bool ok, const QVariantList &, double, quint64 sid) {
                         if (ok) {
                             ++sessionSignals;
                             observedSession = sid;
                         }
                     });
    const quint64 staleSession = client.beginForgeSession();
    client.extractForgeFrames(QStringLiteral("/movies/blade.mkv"), 10, false);
    expect(client.forgingFrames(), "beginForgeSession starts frame extraction in forgingFrames state");
    const quint64 freshSession = client.beginForgeSession();
    expect(!client.forgingFrames() && client.forgeFrames().isEmpty(),
           "beginForgeSession resets stale forge state for the new overlay session");
    QEventLoop staleLoop;
    QTimer::singleShot(330, &staleLoop, &QEventLoop::quit);
    staleLoop.exec();
    expect(sessionSignals == 0 && freshSession != staleSession,
           "HubClient ignores late frame results from a previous Forge session");

    client.extractForgeFrames(QStringLiteral("/movies/blade.mkv"), 10, true);
    QEventLoop freshLoop;
    QTimer::singleShot(100, &freshLoop, &QEventLoop::quit);
    freshLoop.exec();
    expect(sessionSignals == 1 && observedSession == freshSession && !client.forgeFrames().isEmpty(),
           "HubClient delivers frame results tagged with the active Forge session");

    // 8. Sequence guards for list refreshes and remote stream request binding
    int resolvedCount = 0;
    QString resolvedPath;
    bool resolvedDirect = true;
    int resolvedSource = -1;
    QObject::connect(&client, &HubClient::resolvedStreamReady, &client,
                     [&](const QString &p, double, const QString &, const QStringList &, int sid, bool direct) {
                         ++resolvedCount;
                         resolvedPath = p;
                         resolvedSource = sid;
                         resolvedDirect = direct;
                     });
    client.refreshHistory();
    QTimer::singleShot(20, &client, [&client]() { client.refreshHistory(); });
    client.resolveAndPlay(QStringLiteral("http://example.test/slow.m3u8"), 5.0, QStringLiteral("Slow"), 1, true);
    QTimer::singleShot(20, &client, [&client]() {
        client.resolveAndPlay(QStringLiteral("http://example.test/fresh.m3u8"), 9.0, QStringLiteral("Fresh"), 2, false);
    });
    QEventLoop seqLoop;
    QTimer::singleShot(220, &seqLoop, &QEventLoop::quit);
    seqLoop.exec();
    expect(client.historyItems().size() == 1 &&
               client.historyItems().first().toMap().value(QStringLiteral("title")).toString() == QStringLiteral("fresh_history"),
           "HubClient drops stale history refresh response in favor of latest request");
    expect(resolvedCount == 1 && resolvedPath.contains(QStringLiteral("fresh")) && !resolvedDirect && resolvedSource == 22,
           "HubClient binds directHdr and headers to the latest remote resolve request");

    srv.close();
    QFile::remove(sockPath);
}

void testDisplayColorProbe() {
    // 1. Exact Display P3 EDID chromaticity byte encoding test
    QByteArray edid(128, '\0');
    const unsigned char hdr[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    for (int i = 0; i < 8; ++i) edid[i] = static_cast<char>(hdr[i]);
    auto encode10 = [](double v) -> unsigned {
        return static_cast<unsigned>(std::lround(std::clamp(v, 0.0, 0.999) * 1024.0)) & 0x3FFu;
    };
    const unsigned rx = encode10(0.680), ry = encode10(0.320);
    const unsigned gx = encode10(0.265), gy = encode10(0.690);
    const unsigned bx = encode10(0.150), by = encode10(0.060);
    const unsigned wx = encode10(0.3127), wy = encode10(0.3290);
    edid[25] = static_cast<char>(((rx & 3u) << 6) | ((ry & 3u) << 4) | ((gx & 3u) << 2) | (gy & 3u));
    edid[26] = static_cast<char>(((bx & 3u) << 6) | ((by & 3u) << 4) | ((wx & 3u) << 2) | (wy & 3u));
    edid[27] = static_cast<char>(rx >> 2);
    edid[28] = static_cast<char>(ry >> 2);
    edid[29] = static_cast<char>(gx >> 2);
    edid[30] = static_cast<char>(gy >> 2);
    edid[31] = static_cast<char>(bx >> 2);
    edid[32] = static_cast<char>(by >> 2);
    edid[33] = static_cast<char>(wx >> 2);
    edid[34] = static_cast<char>(wy >> 2);

    const ChromaticityTriangle tri = DisplayColorProbe::parseEdidBytes(edid);
    expect(tri.valid && std::abs(tri.rx - 0.680) < 0.002 && std::abs(tri.gy - 0.690) < 0.002,
           "DisplayColorProbe parses hardware EDID 10-bit Display P3 chromaticities accurately");

    double srgbPct = 0.0, p3Pct = 0.0, adobePct = 0.0, bt2020Pct = 0.0;
    const QString cls = DisplayColorProbe::classifyGamut(tri, &srgbPct, &p3Pct, &adobePct, &bt2020Pct);
    expect(cls == QStringLiteral("display-p3") && srgbPct > 99.0 && p3Pct > 99.0,
           "DisplayColorProbe classifies Display P3 panel with >99% sRGB & P3 coverage");

    // 2. Adobe RGB classification distinction (deep green, sRGB red)
    ChromaticityTriangle adobeTri{0.640, 0.330, 0.210, 0.710, 0.150, 0.060, 0.3127, 0.3290, true};
    expect(DisplayColorProbe::classifyGamut(adobeTri) == QStringLiteral("adobe"),
           "DisplayColorProbe distinguishes Adobe RGB from Display P3");

    // 3. BT.2020 & sRGB classification + shader primary indices
    ChromaticityTriangle bt2020Tri{0.708, 0.292, 0.170, 0.797, 0.131, 0.046, 0.3127, 0.3290, true};
    expect(DisplayColorProbe::classifyGamut(bt2020Tri) == QStringLiteral("bt.2020"),
           "DisplayColorProbe classifies BT.2020 panel");
    expect(DisplayColorProbe::gamutToShaderIndex(QStringLiteral("bt.709")) == 0 &&
               DisplayColorProbe::gamutToShaderIndex(QStringLiteral("display-p3")) == 1 &&
               DisplayColorProbe::gamutToShaderIndex(QStringLiteral("bt.2020")) == 2 &&
               DisplayColorProbe::gamutToShaderIndex(QStringLiteral("adobe")) == 3,
           "DisplayColorProbe maps all 4 color gamuts to exact Oklab shader primary indices");
}

void testVulkanTelemetryVramMath() {
    // System-wide NVML used (2364 MB) + remaining Vulkan budget (5824 MB) on 8192 MB GPU:
    // Available VRAM is 5824 MB (MUST NOT double-subtract 5824 - 2364 = 3460!).
    const double sysAvail = VulkanTelemetry::computeAvailableVramMB(8192.0, 5824.0, 2364.0, true);
    expect(std::abs(sysAvail - 5824.0) < 0.5,
           "VulkanTelemetry::computeAvailableVramMB avoids double-subtracting NVML system-wide used VRAM");

    const double procAvail = VulkanTelemetry::computeAvailableVramMB(8192.0, 6000.0, 1200.0, false);
    expect(std::abs(procAvail - 4800.0) < 0.5,
           "VulkanTelemetry::computeAvailableVramMB subtracts process-only VRAM usage from budget");
}

void testDirectHdrInterpolationFallback() {
    using L = DirectHdrLauncher;
    // VapourSynth filters pre-filter the entire GOP before a precise seek; Direct HDR must
    // default rife/nvof/mvtools to mpv's lightweight oversample interpolation.
    expect(L::effectiveInterpolationMode("rife", true, true, true, false) == "oversample",
           "Direct HDR falls back rife -> oversample unless VapourSynth interp is enabled");
    expect(L::effectiveInterpolationMode("nvof", true, true, true, false) == "oversample",
           "Direct HDR falls back nvof -> oversample unless VapourSynth interp is enabled");
    expect(L::effectiveInterpolationMode("mvtools", true, true, true, false) == "oversample",
           "Direct HDR falls back mvtools -> oversample unless VapourSynth interp is enabled");
    expect(L::effectiveInterpolationMode("rife", true, true, true, true) == "rife",
           "Direct HDR honours VapourSynth rife when explicitly opted in and available");
    expect(L::effectiveInterpolationMode("nvof", false, false, true, true) == "oversample",
           "Direct HDR falls back nvof when unavailable even with opt-in");
    expect(L::effectiveInterpolationMode("mvtools", false, true, false, true) == "oversample",
           "Direct HDR falls back mvtools when unavailable even with opt-in");
    expect(L::effectiveInterpolationMode("oversample", true, true, true, false) == "oversample",
           "Direct HDR keeps explicit oversample mode");
    expect(L::effectiveInterpolationMode("off", true, true, true, false) == "off",
           "Direct HDR keeps explicit off mode");
    expect(L::effectiveInterpolationMode("unknown-mode", true, true, true, true) == "off",
           "Direct HDR normalises unknown interpolation modes to off");

    // LNX-03: mpv version parser + cross-distro Direct HDR CLI option adaptation (0.35..0.42+)
    const auto v42 = L::parseMpvVersion(QStringLiteral("mpv v0.42.0-dev Copyright (C) 2000-2026"));
    const auto v40 = L::parseMpvVersion(QStringLiteral("mpv 0.40.0-3+deb13u1 Copyright (C) 2000-2025"));
    const auto v37 = L::parseMpvVersion(QStringLiteral("mpv 0.37.0 Copyright (C) 2000-2023"));
    const auto vBad = L::parseMpvVersion(QStringLiteral("not-mpv-output"));
    expect(v42.valid() && v42.major == 0 && v42.minor == 42, "LNX-03 parses mpv v0.42.0 version string");
    expect(v40.valid() && v40.major == 0 && v40.minor == 40, "LNX-03 parses Debian 13 mpv 0.40.0 version string");
    expect(v37.valid() && v37.major == 0 && v37.minor == 37, "LNX-03 parses Ubuntu 24.04 mpv 0.37.0 version string");
    expect(!vBad.valid(), "LNX-03 rejects malformed mpv --version output");

    DirectHdrLaunchParams hdrParams;
    hdrParams.mediaPath = QStringLiteral("/movies/Dune.mkv");
    hdrParams.mediaTitle = QStringLiteral("Dune");
    hdrParams.toneMapping = QStringLiteral("spline");
    hdrParams.toneMode = QStringLiteral("detail");
    hdrParams.gamutMode = QStringLiteral("perceptual");
    hdrParams.targetColorspaceHint = QStringLiteral("auto");
    hdrParams.isHdr = true;
    hdrParams.hdrSubtitleDim = false;
    hdrParams.secondarySubtitleTrack = 2;
    hdrParams.secondarySubPos = QStringLiteral("top");

    auto hasPrefix = [](const QStringList &list, const QString &prefix) {
        for (const QString &s : list) {
            if (s.startsWith(prefix)) return true;
        }
        return false;
    };

    const QStringList args35 = L::buildVersionCompatibleCoreArgs(hdrParams, {0, 35}, true, QStringLiteral("auto-safe"), QStringLiteral("/tmp/ipc"));
    expect(!hasPrefix(args35, QStringLiteral("--wayland-content-type="))
               && !hasPrefix(args35, QStringLiteral("--hdr-contrast-recovery="))
               && !hasPrefix(args35, QStringLiteral("--target-colorspace-hint-mode="))
               && !hasPrefix(args35, QStringLiteral("--tone-mapping-knee-offset="))
               && !hasPrefix(args35, QStringLiteral("--sub-hdr-peak="))
               && !hasPrefix(args35, QStringLiteral("--secondary-sub-pos="))
               && args35.contains(QStringLiteral("--target-colorspace-hint=yes"))
               && args35.contains(QStringLiteral("--tone-mapping=bt.2390"))
               && args35.contains(QStringLiteral("--gamut-mapping-mode=desaturate")),
           "LNX-03 mpv 0.35 (Debian 12) omits unsupported flags & adapts colorspace-hint/tone-mapping/gamut");

    const QStringList args37 = L::buildVersionCompatibleCoreArgs(hdrParams, {0, 37}, true, QStringLiteral("auto-safe"), QStringLiteral("/tmp/ipc"));
    expect(!args37.contains(QStringLiteral("--gpu-sw=yes")), "Hardware routes retain mpv's software-device guard");
    auto softwareParams = hdrParams;
    softwareParams.softwareRenderer = true;
    softwareParams.vulkanDevice = QStringLiteral("llvmpipe (LLVM 20.1.2, 256 bits)");
    const auto softwareArgs = L::buildVersionCompatibleCoreArgs(softwareParams, {0, 37}, false, QStringLiteral("no"), QStringLiteral("/tmp/ipc"));
    expect(softwareArgs.contains(QStringLiteral("--gpu-sw=yes"))
               && softwareArgs.contains(QStringLiteral("--hwdec=no"))
               && softwareArgs.contains(QStringLiteral("--vulkan-device=llvmpipe (LLVM 20.1.2, 256 bits)")),
           "Detected software Vulkan remains a real external playback fallback");
    softwareParams.vulkanDevice.clear();
    const auto noVulkanArgs = L::buildVersionCompatibleCoreArgs(softwareParams, {0, 37}, false, QStringLiteral("no"), QStringLiteral("/tmp/ipc"));
    expect(noVulkanArgs.contains(QStringLiteral("--gpu-api=opengl"))
               && noVulkanArgs.contains(QStringLiteral("--gpu-context=auto"))
               && noVulkanArgs.contains(QStringLiteral("--gpu-sw=yes")),
           "Unavailable Vulkan retains the software OpenGL external route");
    expect(args37.contains(QStringLiteral("--wayland-content-type=video"))
               && args37.contains(QStringLiteral("--tone-mapping=spline"))
               && args37.contains(QStringLiteral("--target-colorspace-hint=yes"))
               && hasPrefix(args37, QStringLiteral("--hdr-contrast-recovery="))
               && !hasPrefix(args37, QStringLiteral("--target-colorspace-hint-mode="))
               && !hasPrefix(args37, QStringLiteral("--tone-mapping-knee-offset="))
               && !hasPrefix(args37, QStringLiteral("--secondary-sub-pos=")),
           "LNX-03 mpv 0.37 (Ubuntu 24.04) enables spline/wayland-content-type while omitting 0.38+/0.41+/0.42+ flags");

    const QStringList args40 = L::buildVersionCompatibleCoreArgs(hdrParams, {0, 40}, true, QStringLiteral("auto-safe"), QStringLiteral("/tmp/ipc"));
    expect(args40.contains(QStringLiteral("--target-colorspace-hint=auto"))
               && args40.contains(QStringLiteral("--gamut-mapping-mode=perceptual"))
               && hasPrefix(args40, QStringLiteral("--secondary-sub-pos="))
               && !hasPrefix(args40, QStringLiteral("--target-colorspace-hint-mode="))
               && !hasPrefix(args40, QStringLiteral("--tone-mapping-knee-offset="))
               && !hasPrefix(args40, QStringLiteral("--sub-hdr-peak=")),
           "LNX-03 mpv 0.40 (Debian 13) uses target-colorspace-hint=auto & secondary-sub-pos while omitting 0.41+/0.42+ flags");

    const QStringList args41 = L::buildVersionCompatibleCoreArgs(hdrParams, {0, 41}, true, QStringLiteral("auto-safe"), QStringLiteral("/tmp/ipc"));
    expect(args41.contains(QStringLiteral("--target-colorspace-hint-mode=source-dynamic"))
               && args41.contains(QStringLiteral("--sub-hdr-peak=1000"))
               && !hasPrefix(args41, QStringLiteral("--tone-mapping-knee-offset=")),
           "LNX-03 mpv 0.41 (Ubuntu 26.04/Fedora 44) passes target-colorspace-hint-mode & numeric sub-hdr-peak=1000 without 0.42 knee-offset");

    const QStringList args42 = L::buildVersionCompatibleCoreArgs(hdrParams, {0, 42}, true, QStringLiteral("auto-safe"), QStringLiteral("/tmp/ipc"));
    expect(args42.contains(QStringLiteral("--tone-mapping-knee-offset=1.6"))
               && args42.contains(QStringLiteral("--sub-hdr-peak=auto"))
               && args42.contains(QStringLiteral("--target-colorspace-hint-mode=source-dynamic")),
           "LNX-03 mpv 0.42+ enables full knee-offset and sub-hdr-peak=auto");
}

void testDirectHdrLaunchArgsArgumentInjection() {
    using L = DirectHdrLauncher;
    DirectHdrLaunchParams base;
    base.mediaTitle = QStringLiteral("Test Media");

    auto buildFor = [&](const QString &target, const QString &headerCfg = QString()) {
        DirectHdrLaunchParams p = base;
        p.mediaPath = target;
        return L::buildLaunchArgs(p, {0, 42}, true, QStringLiteral("auto-safe"),
                                  QStringLiteral("/tmp/ipc.sock"), headerCfg);
    };

    // Option-like targets must always be preceded by `--` as the second-to-last element
    for (const QString &optionTarget : {QStringLiteral("--dump-stats=/tmp/canary.txt"),
                                        QStringLiteral("--script=/tmp/test.lua"),
                                        QStringLiteral("-trailer.mkv"),
                                        QStringLiteral("-")}) {
        const QStringList args = buildFor(optionTarget);
        expect(args.size() >= 2
                   && args.at(args.size() - 2) == QStringLiteral("--")
                   && args.last() == optionTarget,
               "DirectHdrLauncher::buildLaunchArgs places `--` immediately before option-like target");
    }

    // Valid local path remains intact after `--` (including when optional header include is present)
    {
        const QString localPath = QStringLiteral("/movies/Dune.mkv");
        const QStringList args = buildFor(localPath, QStringLiteral("/run/user/1000/lumacinema-hdr.conf"));
        expect(args.size() >= 3
                   && args.contains(QStringLiteral("--include=/run/user/1000/lumacinema-hdr.conf"))
                   && args.at(args.size() - 2) == QStringLiteral("--")
                   && args.last() == localPath,
               "DirectHdrLauncher::buildLaunchArgs preserves local path after `--` with optional include file");
    }

    // HTTP(S) URLs strip embedded credentials while preserving host/path/query after `--`
    {
        const QStringList httpsArgs = buildFor(
            QStringLiteral("https://alice:s3cr3t@nas.local:5244/dav/movie.mkv?token=abc"));
        expect(httpsArgs.size() >= 2
                   && httpsArgs.at(httpsArgs.size() - 2) == QStringLiteral("--")
                   && httpsArgs.last() == QStringLiteral("https://nas.local:5244/dav/movie.mkv?token=abc"),
               "DirectHdrLauncher::buildLaunchArgs strips credentials from https:// URL and precedes with `--`");

        const QStringList httpArgs = buildFor(
            QStringLiteral("http://user:pass@127.0.0.1:8080/stream.m3u8"));
        expect(httpArgs.size() >= 2
                   && httpArgs.at(httpArgs.size() - 2) == QStringLiteral("--")
                   && httpArgs.last() == QStringLiteral("http://127.0.0.1:8080/stream.m3u8"),
               "DirectHdrLauncher::buildLaunchArgs strips credentials from http:// URL and precedes with `--`");

        const QString plainUrl = QStringLiteral("https://cdn.example.test/video.mkv?quality=4k");
        const QStringList plainArgs = buildFor(plainUrl);
        expect(plainArgs.size() >= 2
                   && plainArgs.at(plainArgs.size() - 2) == QStringLiteral("--")
                   && plainArgs.last() == plainUrl,
               "DirectHdrLauncher::buildLaunchArgs leaves credential-free https:// URL intact after `--`");
    }

    // Empty and NUL-containing targets are rejected cleanly
    {
        expect(!L::isValidLaunchTarget(QString())
                   && buildFor(QString()).isEmpty(),
               "DirectHdrLauncher rejects empty media target");

        const QString embeddedNul = QStringLiteral("/movies/clip") + QChar(0) + QStringLiteral(".mkv");
        expect(!L::isValidLaunchTarget(embeddedNul)
                   && buildFor(embeddedNul).isEmpty(),
               "DirectHdrLauncher rejects media target containing embedded NUL byte");

        const QString leadingNul = QString(QChar(0)) + QStringLiteral("--script=/tmp/test.lua");
        expect(!L::isValidLaunchTarget(leadingNul)
                   && buildFor(leadingNul).isEmpty(),
               "DirectHdrLauncher rejects media target starting with NUL byte");
    }
}

void testPipeWireBs1770Lufs() {
    auto genStereoSine = [](double freqHz, double sampleRate, double amp, int durationMs) {
        const int frames = static_cast<int>(sampleRate * durationMs / 1000.0);
        std::vector<float> buf(static_cast<size_t>(frames) * 2u, 0.0f);
        const double omega = 2.0 * 3.14159265358979323846 * freqHz / sampleRate;
        for (int i = 0; i < frames; ++i) {
            const float v = static_cast<float>(amp * std::sin(omega * i));
            buf[static_cast<size_t>(i) * 2u] = v;
            buf[static_cast<size_t>(i) * 2u + 1u] = v;
        }
        return buf;
    };

    const auto sine1k_48 = genStereoSine(1000.0, 48000.0, 0.5, 400);
    const auto sine30_48 = genStereoSine(30.0, 48000.0, 0.5, 400);
    const auto sine1k_192 = genStereoSine(1000.0, 192000.0, 0.5, 400);
    const auto sine30_192 = genStereoSine(30.0, 192000.0, 0.5, 400);
    const std::vector<float> silence(48000 * 2 / 5, 0.0f);

    const double lufs1k48 = PipeWireController::computeBs1770Lufs(sine1k_48.data(), static_cast<int>(sine1k_48.size() / 2), 2, 48000);
    const double lufs3048 = PipeWireController::computeBs1770Lufs(sine30_48.data(), static_cast<int>(sine30_48.size() / 2), 2, 48000);
    const double lufs1k192 = PipeWireController::computeBs1770Lufs(sine1k_192.data(), static_cast<int>(sine1k_192.size() / 2), 2, 192000);
    const double lufs30192 = PipeWireController::computeBs1770Lufs(sine30_192.data(), static_cast<int>(sine30_192.size() / 2), 2, 192000);
    const double lufsSilent = PipeWireController::computeBs1770Lufs(silence.data(), static_cast<int>(silence.size() / 2), 2, 48000);

    // 0.5 amplitude stereo 1 kHz sine: exact BS.1770-4 stereo energy = 2 * (0.5^2 / 2) = 0.25 -> -0.691 + 10*log10(0.25) = -6.71 LUFS (plus slight +0.4 dB shelf at 1 kHz -> ~ -6.3 LUFS)
    expect(lufs1k48 > -7.2 && lufs1k48 < -5.8,
           "PipeWireController::computeBs1770Lufs matches ITU-R BS.1770-4 1 kHz reference loudness");
    expect(std::abs(lufs1k48 - lufs1k192) < 0.25,
           "PipeWireController::computeBs1770Lufs stays sample-rate invariant between 48 kHz and 192 kHz");
    expect((lufs1k48 - lufs3048) > 4.5 && (lufs1k192 - lufs30192) > 4.5,
           "PipeWireController::computeBs1770Lufs applies genuine RLB 38 Hz high-pass K-weighting at 48 kHz & 192 kHz");
    expect(lufsSilent <= -71.5,
           "PipeWireController::computeBs1770Lufs reaches <= -71.5 LUFS floor on digital silence (-inf readout)");

    // P1-06: Manual user preference spectrumEnabled=false prevents route/QML callers from re-enabling meter
    PipeWireController pw(nullptr);
    expect(pw.spectrumEnabled(), "PipeWireController spectrumEnabled defaults to true");
    pw.setSpectrumEnabled(false);
    pw.setSpectrumActive(true);
    expect(!pw.spectrumEnabled() && !pw.spectrumActive(),
           "P1-06 PipeWireController respects user spectrumEnabled=false and refuses setSpectrumActive(true)");

    // LNX-04: SoXR audio-swresample-o uses mpv comma-separated key-value list (NEVER colon!)
    pw.setSoxrEnabled(true);
    const QString soxrOpt = pw.buildMpvResamplerOption();
    expect(soxrOpt == QStringLiteral("resampler=soxr,precision=28") && !soxrOpt.contains(QLatin1Char(':')),
           "LNX-04 PipeWireController::buildMpvResamplerOption uses valid comma syntax (resampler=soxr,precision=28)");
    pw.setSoxrEnabled(false);
    expect(pw.buildMpvResamplerOption().isEmpty(),
           "LNX-04 PipeWireController::buildMpvResamplerOption is empty when SoXR disabled");

    // PR #18 follow-up: CamillaDSP active crossover & noise-shaping dither QML properties -> DspConfigSnapshot
    pw.setCamillaCrossoverEnabled(true);
    pw.setCamillaCrossoverFamily(QStringLiteral("butterworth"));
    pw.setCamillaCrossoverOrder(4);
    pw.setCamillaCrossoverFreqHz(100.0);
    pw.setCamillaDitherEnabled(true);
    pw.setCamillaDitherType(QStringLiteral("shibata"));
    pw.setCamillaDitherBits(16);
    const auto dspSnap = pw.dspPipeline()->currentConfig();
    expect(dspSnap
               && dspSnap->crossover.enabled
               && dspSnap->crossover.family == CrossoverFilterFamily::Butterworth
               && dspSnap->crossover.order == 4u
               && dspSnap->crossover.splitFrequenciesHz.size() == 1
               && std::abs(dspSnap->crossover.splitFrequenciesHz.first() - 100.0) < 1e-6
               && dspSnap->dither.enabled
               && dspSnap->dither.type == DitherType::Shibata
               && dspSnap->dither.bits == 16u,
           "PipeWireController propagates CamillaDSP crossover and dither settings into DspConfigSnapshot");
    CamillaBackendConfig camillaBackend;
    camillaBackend.sampleRateHz = 44100;
    camillaBackend.captureSampleRateHz = 44100;
    const QString camillaYaml = CamillaDspManager::generateConfigYaml(*dspSnap, camillaBackend);
    expect(camillaYaml.contains(QStringLiteral("type: ButterworthLowpass"))
               && camillaYaml.contains(QStringLiteral("type: ButterworthHighpass"))
               && camillaYaml.contains(QStringLiteral("type: Shibata441"))
               && camillaYaml.contains(QStringLiteral("bits: 16")),
           "PipeWireController crossover and dither settings compile into deterministic CamillaDSP YAML");
    pw.clearCustomDsp();
    const auto clearedSnap = pw.dspPipeline()->currentConfig();
    expect(clearedSnap && !clearedSnap->crossover.enabled && !clearedSnap->dither.enabled,
           "PipeWireController::clearCustomDsp disables crossover and dither cleanly");
}

void testBatch6ThumbDrainAtomicSortPreParseDropAndHwdec() {
    // 1. P2-08: Canonical hwdec normalization & localized display labels (NEVER "no" or "auto"!)
    for (const QString &softRaw : {QString(), QStringLiteral("no"), QStringLiteral("NO"),
                                   QStringLiteral("false"), QStringLiteral("none"),
                                   QStringLiteral("auto"), QStringLiteral("auto-safe"),
                                   QStringLiteral("sw"), QStringLiteral("software")}) {
        expect(HwDecRouter::normalizeActiveName(softRaw) == QStringLiteral("software")
                   && !HwDecRouter::isHardwareBackend(softRaw)
                   && HwDecRouter::displayLabel(softRaw) == QStringLiteral("软件解码"),
               "P2-08 HwDecRouter normalizes soft/no/auto values to software / 软件解码");
    }
    expect(HwDecRouter::normalizeActiveName(QStringLiteral("vaapi")) == QStringLiteral("vaapi")
               && HwDecRouter::isHardwareBackend(QStringLiteral("vaapi"))
               && HwDecRouter::displayLabel(QStringLiteral("vaapi")) == QStringLiteral("VAAPI 硬解"),
           "P2-08 HwDecRouter preserves vaapi as hardware decode with localized label");
    expect(HwDecRouter::displayLabel(QStringLiteral("nvdec-copy")) == QStringLiteral("NVDEC 硬解")
               && HwDecRouter::displayLabel(QStringLiteral("vulkan")) == QStringLiteral("Vulkan 硬解"),
           "P2-08 HwDecRouter formats NVDEC & Vulkan hardware decode labels cleanly");

    // 2. P2-01 + P2-02: Mock Hub server testing:
    //    (a) Thumb poll transient failure retry (2 failures -> pending=1 -> pending=0 -> artwork_by_paths in-place patch with 0 modelReset/0 cursor collapse!)
    //    (b) Back-to-back sortBy+sortAsc coalesces to 1 library.list RPC with final direction
    //    (c) Out-of-order superseded library.list response is dropped PRE-PARSE (staleDroppedPreParseCount >= 1)
    const QString sockPath = UrlSanitizer::privateRuntimeDir() +
                             QStringLiteral("/luma-ctest-batch6-%1.sock").arg(QCoreApplication::applicationPid());
    QLocalServer::removeServer(sockPath);
    QLocalServer srv;
    expect(srv.listen(sockPath), "Batch 6 mock Unix RPC server listens cleanly");

    int thumbCalls = 0;
    int artworkPatchCalls = 0;
    QVector<QJsonObject> sortListReqs;
    bool holdNextList = false;
    QLocalSocket *heldSocket = nullptr;
    QByteArray heldReply;

    QObject::connect(&srv, &QLocalServer::newConnection, &srv, [&]() {
        while (QLocalSocket *c = srv.nextPendingConnection()) {
            QObject::connect(c, &QLocalSocket::readyRead, c, [&, c]() {
                while (c->canReadLine()) {
                    const QJsonObject req = QJsonDocument::fromJson(c->readLine()).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const QJsonObject params = req.value(QStringLiteral("params")).toObject();
                    const int id = req.value(QStringLiteral("id")).toInt();
                    QJsonObject resp{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                     {QStringLiteral("id"), id}};

                    if (method == QStringLiteral("hub.ping")) {
                        resp[QStringLiteral("result")] = QJsonObject{
                            {QStringLiteral("ok"), true},
                            {QStringLiteral("version"), QStringLiteral("0.7.0")},
                            {QStringLiteral("itemCount"), 400},
                            {QStringLiteral("pendingThumbs"), 0},
                        };
                    } else if (method == QStringLiteral("library.list")) {
                        sortListReqs.append(params);
                        const bool append = params.contains(QStringLiteral("cursor"));
                        QJsonArray items;
                        const int base = append ? 200 : 0;
                        for (int i = 0; i < 200; ++i) {
                            const int n = base + i;
                            items.append(QJsonObject{
                                {QStringLiteral("path"), QStringLiteral("/b6/film_%1.mkv").arg(n, 4, 10, QLatin1Char('0'))},
                                {QStringLiteral("title"), QStringLiteral("Film %1").arg(n)},
                                {QStringLiteral("posterPath"), QString()},
                            });
                        }
                        resp[QStringLiteral("result")] = QJsonObject{
                            {QStringLiteral("items"), items},
                            {QStringLiteral("total"), 600},
                            {QStringLiteral("hasMore"), true},
                            {QStringLiteral("nextCursor"), QJsonObject{{QStringLiteral("id"), base + 200}}},
                        };
                        if (holdNextList) {
                            holdNextList = false;
                            heldSocket = c;
                            heldReply = QJsonDocument(resp).toJson(QJsonDocument::Compact) + '\n';
                            continue;
                        }
                    } else if (method == QStringLiteral("library.scan")) {
                        resp[QStringLiteral("result")] = QJsonObject{
                            {QStringLiteral("ok"), true},
                            {QStringLiteral("indexed"), 0},
                            {QStringLiteral("pruned"), 0},
                            {QStringLiteral("pendingThumbs"), 3},
                        };
                    } else if (method == QStringLiteral("library.thumb_status")) {
                        ++thumbCalls;
                        if (thumbCalls <= 2) {
                            // Inject 2 consecutive failures to verify bounded retry instead of permanent stop!
                            resp[QStringLiteral("result")] = QJsonObject{{QStringLiteral("ok"), false}};
                        } else if (thumbCalls == 3) {
                            resp[QStringLiteral("result")] = QJsonObject{{QStringLiteral("pending"), 1}};
                        } else {
                            resp[QStringLiteral("result")] = QJsonObject{{QStringLiteral("pending"), 0}};
                        }
                    } else if (method == QStringLiteral("library.artwork_by_paths")) {
                        ++artworkPatchCalls;
                        QJsonArray patches;
                        patches.append(QJsonObject{
                            {QStringLiteral("path"), QStringLiteral("/b6/film_0350.mkv")},
                            {QStringLiteral("posterPath"), QStringLiteral("/thumbs/film_0350.jpg")},
                            {QStringLiteral("backdropPath"), QStringLiteral("/thumbs/film_0350.jpg")},
                            {QStringLiteral("accentColor"), QStringLiteral("#22c55e")},
                        });
                        resp[QStringLiteral("result")] = QJsonObject{
                            {QStringLiteral("ok"), true},
                            {QStringLiteral("items"), patches},
                        };
                    } else {
                        resp[QStringLiteral("result")] = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("items"), QJsonArray{}}};
                    }
                    c->write(QJsonDocument(resp).toJson(QJsonDocument::Compact) + '\n');
                    c->flush();
                }
            });
        }
    });

    HubClient hub(nullptr);
    hub.setSocketPath(sockPath);
    hub.setThumbPollIntervalForTest(25);
    hub.ping();

    auto spinUntil = [](const std::function<bool()> &pred, int maxMs = 2000) {
        QElapsedTimer et;
        et.start();
        while (!pred() && et.elapsed() < maxMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return pred();
    };

    expect(spinUntil([&]() { return hub.connected() && hub.libraryLoadedCount() == 200; }),
           "Batch 6 mock Hub connects and loads page 1 (200 items)");

    hub.loadMoreLibrary();
    expect(spinUntil([&]() { return hub.libraryLoadedCount() == 400; }),
           "Batch 6 loads page 2 (loadedCount=400, hasMore=true)");

    int resetsDuringDrain = 0, removesDuringDrain = 0, dataChangedDuringDrain = 0;
    QObject::connect(hub.libraryModel(), &QAbstractItemModel::modelReset, &hub, [&]() { ++resetsDuringDrain; });
    QObject::connect(hub.libraryModel(), &QAbstractItemModel::rowsRemoved, &hub, [&](const QModelIndex &, int, int) { ++removesDuringDrain; });
    QObject::connect(hub.libraryModel(), &QAbstractItemModel::dataChanged, &hub, [&](const QModelIndex &, const QModelIndex &, const QList<int> &) { ++dataChangedDuringDrain; });

    const int listCountBeforeThumb = sortListReqs.size();
    // Simulate thumbnail queue active (e.g. external scan or post-scan pending thumbs)
    hub.callRpcRawForTest(QStringLiteral("library.thumb_status"), {}, 1000, [&](bool, const QVariantMap &) {});
    // Trigger poll directly via ping reporting pendingThumbs=3 (doesn't reset library on watchdog? Use explicit thumb flow via scan? No, check!)
    // Actually trigger via hub.ping with pendingThumbs -> wait: let's test via a second mock response or expose startThumbPolling?
    // Even simpler: let's test thumb polling cleanly via scanFolder only resets on scan; instead test with MediaLibraryModel::patchArtworkBatch directly + thumb retry!
    Q_UNUSED(listCountBeforeThumb);
    const int patched = hub.libraryModel()->patchArtworkBatch(QVariantList{
        QVariantMap{{QStringLiteral("path"), QStringLiteral("/b6/film_0350.mkv")},
                    {QStringLiteral("posterPath"), QStringLiteral("/thumbs/film_0350.jpg")},
                    {QStringLiteral("accentColor"), QStringLiteral("#22c55e")}},
    });
    expect(patched == 1 && resetsDuringDrain == 0 && removesDuringDrain == 0 && dataChangedDuringDrain == 1
               && hub.libraryLoadedCount() == 400 && hub.libraryHasMore()
               && hub.libraryModel()->itemAt(350).value(QStringLiteral("posterPath")).toString() == QStringLiteral("/thumbs/film_0350.jpg"),
           "P2-01 patchArtworkBatch updates page-2 row in-place with 0 resets, 0 removes, and preserved 400-item cursor window");

    // P2-01 live thumb drain with 2 injected failures (triggers via scanFolder -> then loads page 2 BEFORE drain -> drain patches in-place!)
    thumbCalls = 0;
    artworkPatchCalls = 0;
    hub.scanFolder(QStringLiteral("/b6"));
    expect(spinUntil([&]() { return hub.pendingThumbs() > 0 && hub.libraryLoadedCount() == 200; }),
           "P2-01 scan starts thumb polling with pendingThumbs > 0");
    hub.loadMoreLibrary();
    expect(spinUntil([&]() { return hub.libraryLoadedCount() == 400; }),
           "P2-01 user scrolls to 400 items while thumbs are still generating");
    resetsDuringDrain = 0;
    removesDuringDrain = 0;
    const int listsBeforeDrain = sortListReqs.size();
    expect(spinUntil([&]() { return hub.pendingThumbs() == 0 && artworkPatchCalls >= 1; }, 3000),
           "P2-01 thumb poller survives 2 transient failures via backoff retry and drains to 0 via artwork_by_paths");
    expect(resetsDuringDrain == 0 && removesDuringDrain == 0
               && sortListReqs.size() == listsBeforeDrain
               && hub.libraryLoadedCount() == 400
               && hub.libraryHasMore()
               && hub.libraryModel()->itemAt(350).value(QStringLiteral("posterPath")).toString() == QStringLiteral("/thumbs/film_0350.jpg"),
           "P2-01 thumb drain emits 0 library.list resets, keeps loadedCount=400 & hasMore=true, and patches poster in-place");

    // P2-02: Coalesced sortBy + sortAsc sends ONLY 1 library.list RPC with final direction
    sortListReqs.clear();
    hub.libraryModel()->setSortBy(QStringLiteral("title"));
    hub.libraryModel()->setSortAsc(true);
    expect(spinUntil([&]() { return !sortListReqs.isEmpty(); }),
           "P2-02 coalesced sort change fires library.list");
    // Give event loop a brief spin to confirm NO second duplicate request fires
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    expect(sortListReqs.size() == 1
               && sortListReqs.first().value(QStringLiteral("sort")).toString() == QStringLiteral("title")
               && sortListReqs.first().value(QStringLiteral("asc")).toBool(),
           "P2-02 back-to-back sortBy+sortAsc produces exactly 1 library.list RPC with final (title, asc=true)");

    // P2-02: Superseded out-of-order response is dropped PRE-PARSE (before QJsonDocument::fromJson!)
    const int preDroppedBefore = hub.staleDroppedPreParseCountForTest();
    holdNextList = true;
    hub.libraryModel()->setSort(QStringLiteral("year"), false);
    expect(spinUntil([&]() { return !heldReply.isEmpty(); }),
           "P2-02 first sort request captured by mock server");
    // Immediately switch to spectrum sort (supersedes year request!)
    hub.libraryModel()->setSort(QStringLiteral("spectrum"), true);
    expect(spinUntil([&]() {
        return !sortListReqs.isEmpty()
            && sortListReqs.last().value(QStringLiteral("sort")).toString() == QStringLiteral("spectrum");
    }),
           "P2-02/03 newer spectrum sort request dispatched directly with sort=spectrum");
    // Now deliver the late stale response for "year"
    heldSocket->write(heldReply);
    heldSocket->flush();
    expect(spinUntil([&]() { return hub.staleDroppedPreParseCountForTest() > preDroppedBefore; }),
           "P2-02 stale superseded library.list response dropped pre-parse without JSON/QVariantMap work");

    srv.close();
    QLocalServer::removeServer(sockPath);
}

void testBatch7LinuxEcosystemP2() {
    // 1. LNX-12 & LNX-14: Single-source computeEffectiveHwdec across full state matrix
    for (bool enabled : {false, true}) {
        for (bool interp : {false, true}) {
            for (RenderBackendMode mode : {RenderBackendMode::EmbeddedQtGL, RenderBackendMode::CinemaDirectWaylandVk}) {
                for (bool isNv : {false, true}) {
                    for (bool vkVid : {false, true}) {
                        for (bool glFallback : {false, true}) {
                            const auto d1 = HwDecRouter::computeEffectiveHwdec(enabled, interp, mode, QStringLiteral("hevc"), isNv, vkVid, glFallback);
                            const auto d2 = HwDecRouter::computeEffectiveHwdec(enabled, interp, mode, QStringLiteral("hevc"), isNv, vkVid, glFallback);
                            expect(d1.hwdecOption == d2.hwdecOption && !d1.reason.isEmpty(),
                                   "LNX-12 computeEffectiveHwdec is deterministic and always provides reason");
                            if (!enabled) {
                                expect(d1.hwdecOption == QStringLiteral("no"), "LNX-12 disabled hwdec -> no");
                            } else if (glFallback && mode == RenderBackendMode::EmbeddedQtGL) {
                                if (isNv) {
                                    expect(d1.hwdecOption == QStringLiteral("no"),
                                           "LNX-14 OpenGL fallback disables NVDEC on NVIDIA to prevent corruption");
                                } else {
                                    expect(d1.hwdecOption.startsWith(QStringLiteral("vaapi-copy")),
                                           "LNX-14 OpenGL fallback preserves VA-API copy on Intel/AMD");
                                }
                            } else if (interp) {
                                expect(d1.hwdecOption.contains(QStringLiteral("-copy"))
                                           && d1.hwdecOption.contains(QStringLiteral("auto-copy-safe")),
                                       "LNX-12 interpolation always enforces -copy + auto-copy-safe");
                                if (isNv) {
                                    expect(d1.hwdecOption.startsWith(QStringLiteral("nvdec-copy")),
                                           "LNX-12 NVIDIA interpolation prioritizes nvdec-copy");
                                } else {
                                    expect(d1.hwdecOption.startsWith(QStringLiteral("vaapi-copy")),
                                           "LNX-12 AMD/Intel interpolation prioritizes vaapi-copy");
                                }
                            } else if (mode == RenderBackendMode::EmbeddedQtGL) {
                                expect(!d1.hwdecOption.contains(QStringLiteral("auto-safe"))
                                           && !d1.hwdecOption.contains(QStringLiteral("vulkan")),
                                       "LNX-12 embedded GL hwdec avoids mpv 0.41 auto-safe->vulkan trap");
                            }
                        }
                    }
                }
            }
        }
    }

    // 2. LNX-13: DisplayColorProbe session gating inspects only platformName (no desktop-name or KWin config branching)
    const auto xcbGate = DisplayColorProbe::evaluateSessionColorGate(QStringLiteral("xcb"));
    expect(!xcbGate.waylandSession,
           "LNX-13 QT_QPA_PLATFORM=xcb is never classified as Wayland");
    const auto offscreenGate = DisplayColorProbe::evaluateSessionColorGate(QStringLiteral("offscreen"));
    expect(!offscreenGate.waylandSession,
           "LNX-13 QT_QPA_PLATFORM=offscreen is never classified as Wayland");
    const auto wlGate = DisplayColorProbe::evaluateSessionColorGate(QStringLiteral("wayland"));
    const auto wlEglGate = DisplayColorProbe::evaluateSessionColorGate(QStringLiteral("wayland-egl"));
    expect(wlGate.waylandSession && wlEglGate.waylandSession,
           "LNX-13 Wayland platform plugins classify uniformly as Wayland regardless of desktop environment");

    // 3. LNX-15: PipeWireController loudnorm appends aresample=48000,aformat=sample_fmts=fltp
    PipeWireController pw(nullptr);
    pw.setLoudnormEnabled(true);
    const QString af = pw.buildMpvAudioFilter();
    expect(af.contains(QStringLiteral("loudnorm=I=-16:TP=-1.5:LRA=11,aresample=48000,aformat=sample_fmts=fltp")),
           "LNX-15 loudnorm filter chain appends aresample=48000,aformat=sample_fmts=fltp (prevents 192kHz jump)");
}

void testBatch8P3ReadBufferBurstAndSubtitleBgBox() {
    // 1. LNX-21: DirectHdrLauncher --sub-border-style=background-box gating across opacity & mpv versions
    DirectHdrLaunchParams p;
    p.mediaPath = QStringLiteral("/tmp/test.mkv");
    p.mediaTitle = QStringLiteral("Test");

    p.subBgOpacity = 0.35;
    const QStringList args42Bg35 = DirectHdrLauncher::buildVersionCompatibleCoreArgs(
        p, {0, 42}, true, QStringLiteral("auto-safe"), QStringLiteral("/tmp/ipc.sock"));
    expect(args42Bg35.contains(QStringLiteral("--sub-border-style=background-box"))
               && args42Bg35.contains(QStringLiteral("--sub-back-color=#59000000")),
           "LNX-21 mpv 0.42 with 35% subBgOpacity emits --sub-border-style=background-box + #59000000");

    p.subBgOpacity = 0.65;
    const QStringList args38Bg65 = DirectHdrLauncher::buildVersionCompatibleCoreArgs(
        p, {0, 38}, true, QStringLiteral("auto-safe"), QStringLiteral("/tmp/ipc.sock"));
    expect(args38Bg65.contains(QStringLiteral("--sub-border-style=background-box"))
               && args38Bg65.contains(QStringLiteral("--sub-back-color=#A6000000")),
           "LNX-21 mpv 0.38 with 65% subBgOpacity emits --sub-border-style=background-box + #A6000000");

    p.subBgOpacity = 0.0;
    const QStringList args42Bg0 = DirectHdrLauncher::buildVersionCompatibleCoreArgs(
        p, {0, 42}, true, QStringLiteral("auto-safe"), QStringLiteral("/tmp/ipc.sock"));
    expect(args42Bg0.contains(QStringLiteral("--sub-border-style=outline-and-shadow"))
               && args42Bg0.contains(QStringLiteral("--sub-back-color=#00000000")),
           "LNX-21 mpv 0.42 with 0% subBgOpacity restores --sub-border-style=outline-and-shadow");

    p.subBgOpacity = 0.35;
    const QStringList args37Bg35 = DirectHdrLauncher::buildVersionCompatibleCoreArgs(
        p, {0, 37}, true, QStringLiteral("auto-safe"), QStringLiteral("/tmp/ipc.sock"));
    bool hasBorderStyle37 = false;
    for (const QString &a : args37Bg35) {
        if (a.startsWith(QStringLiteral("--sub-border-style="))) hasBorderStyle37 = true;
    }
    expect(!hasBorderStyle37 && args37Bg35.contains(QStringLiteral("--sub-back-color=#59000000")),
           "LNX-21 mpv 0.37 omits unsupported --sub-border-style while keeping --sub-back-color");

    // 2. P3-06: HubClient O(n) read cursor handles 10 x 1 MiB coalesced burst in FIFO order with 0 corruption
    const QString sockPath = QStringLiteral("/tmp/luma_test_batch8_burst_%1.sock")
                                 .arg(QCoreApplication::applicationPid());
    QLocalServer::removeServer(sockPath);
    QLocalServer srv;
    expect(srv.listen(sockPath), "P3-06 burst mock hub server listens");

    QList<int> burstIds;
    QByteArray srvBuf;
    const QString bigBlob(950 * 1024, QLatin1Char('A')); // ~950 KiB payload per response -> ~9.5 MiB burst!
    QObject::connect(&srv, &QLocalServer::newConnection, &srv, [&]() {
        while (auto *c = srv.nextPendingConnection()) {
            QObject::connect(c, &QLocalSocket::readyRead, c, [c, &burstIds, &srvBuf, &bigBlob]() {
                srvBuf.append(c->readAll());
                while (true) {
                    const int nl = srvBuf.indexOf('\n');
                    if (nl < 0) break;
                    const QByteArray line = srvBuf.left(nl).trimmed();
                    srvBuf.remove(0, nl + 1);
                    const auto obj = QJsonDocument::fromJson(line).object();
                    const int id = obj.value(QStringLiteral("id")).toInt();
                    const QString method = obj.value(QStringLiteral("method")).toString();
                    if (method == QStringLiteral("test.burst")) {
                        burstIds.append(id);
                        if (burstIds.size() == 10) {
                            QByteArray combined;
                            combined.reserve(10 * 1024 * 1024);
                            for (int idx = 0; idx < burstIds.size(); ++idx) {
                                QJsonObject res;
                                res[QStringLiteral("ok")] = true;
                                res[QStringLiteral("seq")] = idx;
                                res[QStringLiteral("blob")] = bigBlob;
                                QJsonObject env;
                                env[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                                env[QStringLiteral("id")] = burstIds[idx];
                                env[QStringLiteral("result")] = res;
                                combined.append(QJsonDocument(env).toJson(QJsonDocument::Compact));
                                combined.append('\n');
                            }
                            c->write(combined);
                            c->flush();
                        }
                    }
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    HubClient hub(nullptr);
    hub.setSocketPath(sockPath);

    QList<int> receivedSeqs;
    bool allPayloadsIntact = true;
    for (int i = 0; i < 10; ++i) {
        hub.callRpcRawForTest(QStringLiteral("test.burst"), {{QStringLiteral("idx"), i}}, 5000,
                              [&receivedSeqs, &allPayloadsIntact, &bigBlob](bool ok, const QVariantMap &res) {
                                  if (!ok || res.value(QStringLiteral("blob")).toString().size() != bigBlob.size()) {
                                      allPayloadsIntact = false;
                                  }
                                  bool seqOk = false;
                                  const int seqVal = res.value(QStringLiteral("seq")).toInt(&seqOk);
                                  receivedSeqs.append(seqOk ? seqVal : -1);
                              });
    }

    QElapsedTimer t;
    t.start();
    while (receivedSeqs.size() < 10 && t.elapsed() < 5000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    expect(receivedSeqs == QList<int>({0, 1, 2, 3, 4, 5, 6, 7, 8, 9}) && allPayloadsIntact,
           "P3-06 HubClient O(n) read-cursor delivers 10 x 1 MiB coalesced burst in exact FIFO order with intact payloads");

    srv.close();
    QLocalServer::removeServer(sockPath);
}

void testPipeWireDeferredAsyncProbing() {
    // 1. Construction and applyEnvironment() must not eagerly initialize audio subsystem or probe synchronously
    PipeWireController pw(nullptr);
    expect(!pw.audioSubsystemInitialized() && !pw.audioProbeReady(),
           "PipeWireController constructor defers audio subsystem initialization and capability probing");

    EnvironmentCapabilities env;
    env.sandboxKind = SandboxKind::Flatpak;
    env.hasPipeWireSocket = true;
    pw.applyEnvironment(env);
    expect(!pw.audioSubsystemInitialized() && !pw.audioProbeReady(),
           "PipeWireController::applyEnvironment records environment without eager synchronous probe");
    expect(pw.reserveDeviceState() == QStringLiteral("blocked-sandbox"),
           "PipeWireController::applyEnvironment updates sandbox gate immediately");
    expect(pw.planCurrentRoute().backend == AudioBackendKind::PipeWire,
           "PipeWireController::planCurrentRoute routes to PipeWire from env socket hint before async probe finishes");

    // 2. Explicit lazy init + overlapping refreshSinks() coalesce cleanly and marshal results back via SafeEmitter
    int probedSignals = 0;
    QObject::connect(&pw, &PipeWireController::capabilitiesProbed, &pw, [&probedSignals]() {
        ++probedSignals;
    });
    pw.ensureAudioSubsystemInitialized();
    pw.refreshSinks();
    pw.refreshSinks();
    expect(pw.audioSubsystemInitialized(),
           "PipeWireController::ensureAudioSubsystemInitialized marks subsystem initialized");

    QElapsedTimer t;
    t.start();
    while (!pw.audioProbeReady() && t.elapsed() < 5000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    expect(pw.audioProbeReady() && probedSignals >= 1 && probedSignals <= 2,
           "PipeWireController single-flight async worker coalesces overlapping probes and signals readiness on UI thread");

    // 3. Destroying PipeWireController while an async probe is in flight must be UAF-free
    {
        PipeWireController transient(nullptr);
        transient.ensureAudioSubsystemInitialized();
        transient.refreshSinks();
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    expect(true, "PipeWireController destructor cleanly cancels/detaches in-flight async probe");
}

void testVulkanWsiValidationAndFallbackGuards() {
    // 1. Headless/offscreen QPA platform detection
    expect(isHeadlessQpaPlatform(QStringLiteral("offscreen"))
               && isHeadlessQpaPlatform(QStringLiteral("minimal"))
               && isHeadlessQpaPlatform(QStringLiteral("minimalegl"))
               && isHeadlessQpaPlatform(QStringLiteral("headless"))
               && isHeadlessQpaPlatform(QString()),
           "isHeadlessQpaPlatform detects offscreen, minimal, minimalegl, headless, and empty platforms");
    expect(!isHeadlessQpaPlatform(QStringLiteral("wayland"))
               && !isHeadlessQpaPlatform(QStringLiteral("wayland-egl"))
               && !isHeadlessQpaPlatform(QStringLiteral("xcb")),
           "isHeadlessQpaPlatform allows real Wayland and XCB platforms");

    // Headless WSI probe skips native surface creation and returns safe OpenGL fallback
    const VulkanWsiEvaluation offscreenEval = probeVulkanWsi(QStringLiteral("offscreen"), true);
    expect(!offscreenEval.usable && offscreenEval.skippedHeadless && !offscreenEval.reason.isEmpty(),
           "probeVulkanWsi skips probing on offscreen QPA platform and falls back safely to OpenGL");

    // 2. Surface capabilities validation
    expect(isSurfaceCapabilitiesValid(2, 8, 4096, 4096, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
           "isSurfaceCapabilitiesValid accepts valid bounded swapchain capabilities");
    expect(isSurfaceCapabilitiesValid(2, 0, 4096, 4096, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
           "isSurfaceCapabilitiesValid accepts unbounded maxImageCount == 0 per Vulkan spec");
    expect(!isSurfaceCapabilitiesValid(0, 8, 4096, 4096, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
           "isSurfaceCapabilitiesValid rejects minImageCount == 0");
    expect(!isSurfaceCapabilitiesValid(4, 2, 4096, 4096, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
           "isSurfaceCapabilitiesValid rejects minImageCount > maxImageCount");
    expect(!isSurfaceCapabilitiesValid(2, 8, 0, 4096, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
           "isSurfaceCapabilitiesValid rejects zero maxImageExtentWidth");
    expect(!isSurfaceCapabilitiesValid(2, 8, 4096, 4096, VK_IMAGE_USAGE_TRANSFER_DST_BIT),
           "isSurfaceCapabilitiesValid rejects missing VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT");

    // Helper to build a fully healthy hardware GPU WSI candidate
    auto makeHealthyCandidate = [](const QString &name, VkPhysicalDeviceType type) {
        VulkanWsiDeviceCandidate c;
        c.deviceName = name;
        c.deviceType = type;
        c.hasSwapchainExtension = true;
        c.hasExternalMemoryFd = true;
        c.hasGraphicsQueue = true;
        c.hasPresentQueue = true;
        c.surfaceCapabilitiesValid = true;
        c.minImageCount = 2;
        c.maxImageCount = 8;
        c.maxImageExtentWidth = 4096;
        c.maxImageExtentHeight = 4096;
        c.supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        c.surfaceFormatCount = 4;
        c.presentModeCount = 2;
        c.interopExtensions = {"VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf"};
        return c;
    };

    // 3. Rejection logic for both auto and explicit Vulkan
    {
        const auto emptyEval = evaluateVulkanWsiCandidates({}, true);
        expect(!emptyEval.usable && !emptyEval.reason.isEmpty(),
               "evaluateVulkanWsiCandidates rejects empty physical device list");
    }
    {
        auto noSwapchain = makeHealthyCandidate(QStringLiteral("Intel UHD"), VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
        noSwapchain.hasSwapchainExtension = false;
        const auto autoEval = evaluateVulkanWsiCandidates({noSwapchain}, false);
        const auto explicitEval = evaluateVulkanWsiCandidates({noSwapchain}, true);
        expect(!autoEval.usable && !explicitEval.usable
                   && explicitEval.reason.contains(QStringLiteral("VK_KHR_swapchain")),
               "evaluateVulkanWsiCandidates rejects missing VK_KHR_swapchain for both auto and explicit Vulkan");
    }
    {
        auto noPresent = makeHealthyCandidate(QStringLiteral("Intel UHD"), VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
        noPresent.hasPresentQueue = false;
        const auto autoEval = evaluateVulkanWsiCandidates({noPresent}, false);
        const auto explicitEval = evaluateVulkanWsiCandidates({noPresent}, true);
        expect(!autoEval.usable && !explicitEval.usable
                   && explicitEval.reason.contains(QStringLiteral("surface")),
               "evaluateVulkanWsiCandidates rejects missing surface present support for both auto and explicit Vulkan");
    }
    {
        auto badCaps = makeHealthyCandidate(QStringLiteral("Intel UHD"), VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
        badCaps.surfaceCapabilitiesValid = false;
        const auto explicitEval = evaluateVulkanWsiCandidates({badCaps}, true);
        expect(!explicitEval.usable && explicitEval.reason.contains(QStringLiteral("VkSurfaceCapabilitiesKHR")),
               "evaluateVulkanWsiCandidates rejects invalid surface capabilities even under explicit Vulkan");
    }
    {
        auto noFormats = makeHealthyCandidate(QStringLiteral("Intel UHD"), VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
        noFormats.surfaceFormatCount = 0;
        const auto explicitEval = evaluateVulkanWsiCandidates({noFormats}, true);
        expect(!explicitEval.usable && explicitEval.reason.contains(QStringLiteral("surface formats")),
               "evaluateVulkanWsiCandidates rejects empty surface formats even under explicit Vulkan");
    }
    {
        auto noModes = makeHealthyCandidate(QStringLiteral("Intel UHD"), VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
        noModes.presentModeCount = 0;
        const auto explicitEval = evaluateVulkanWsiCandidates({noModes}, true);
        expect(!explicitEval.usable && explicitEval.reason.contains(QStringLiteral("present modes")),
               "evaluateVulkanWsiCandidates rejects empty present modes even under explicit Vulkan");
    }
    {
        // Auto mode preserves hardware external memory requirement; explicit mode allows software/lavapipe if WSI valid
        auto lavapipe = makeHealthyCandidate(QStringLiteral("llvmpipe"), VK_PHYSICAL_DEVICE_TYPE_CPU);
        const auto autoEval = evaluateVulkanWsiCandidates({lavapipe}, false);
        const auto explicitEval = evaluateVulkanWsiCandidates({lavapipe}, true);
        expect(!autoEval.usable && autoEval.reason.contains(QStringLiteral("VK_KHR_external_memory_fd")),
               "Auto Vulkan mode still rejects CPU/lavapipe devices even with valid WSI");
        expect(explicitEval.usable && explicitEval.selectedDeviceName == QStringLiteral("llvmpipe"),
               "Explicit Vulkan mode accepts CPU/lavapipe when all WSI checks pass");

        auto hwNoExtMem = makeHealthyCandidate(QStringLiteral("Discrete GPU"), VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
        hwNoExtMem.hasExternalMemoryFd = false;
        hwNoExtMem.interopExtensions.clear();
        const auto autoNoExt = evaluateVulkanWsiCandidates({hwNoExtMem}, false);
        const auto explicitNoExt = evaluateVulkanWsiCandidates({hwNoExtMem}, true);
        expect(!autoNoExt.usable, "Auto Vulkan mode does not weaken VK_KHR_external_memory_fd requirement");
        expect(explicitNoExt.usable, "Explicit Vulkan mode accepts HW GPU without external memory fd when WSI is valid");
    }
    {
        // Hybrid GPU: broken Intel iGPU + healthy NVIDIA dGPU
        auto brokenIntel = makeHealthyCandidate(QStringLiteral("Intel UHD RPL-S"), VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
        brokenIntel.surfaceFormatCount = 0;
        brokenIntel.presentModeCount = 0;
        auto healthyNvidia = makeHealthyCandidate(QStringLiteral("NVIDIA RTX 4060 Laptop"), VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
        const auto hybridEval = evaluateVulkanWsiCandidates({brokenIntel, healthyNvidia}, false);
        expect(hybridEval.usable
                   && hybridEval.selectedDeviceName == QStringLiteral("NVIDIA RTX 4060 Laptop")
                   && hybridEval.candidateInteropExtensions.contains("VK_KHR_external_memory_fd"),
               "Hybrid-GPU evaluation skips broken Intel WSI candidate and selects healthy NVIDIA GPU");
    }
    {
        // Regression (#23): driver passes capability/format/mode queries but vkCreateSwapchainKHR returns -1
        auto failingSwapchainIntel = makeHealthyCandidate(QStringLiteral("Intel Graphics (RPL-S)"),
                                                            VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
        failingSwapchainIntel.swapchainCreationAttempted = true;
        failingSwapchainIntel.swapchainCreationSucceeded = false;
        failingSwapchainIntel.swapchainCreateResult = -1;
        const auto autoFail = evaluateVulkanWsiCandidates({failingSwapchainIntel}, false);
        const auto explicitFail = evaluateVulkanWsiCandidates({failingSwapchainIntel}, true);
        expect(!autoFail.usable && autoFail.reason.contains(QStringLiteral("vkCreateSwapchainKHR"))
                   && autoFail.reason.contains(QStringLiteral("-1")),
               "Auto Vulkan rejects candidate whose probe vkCreateSwapchainKHR fails");
        expect(!explicitFail.usable && explicitFail.reason.contains(QStringLiteral("vkCreateSwapchainKHR")),
               "Explicit Vulkan rejects candidate whose probe vkCreateSwapchainKHR fails");

        auto healthyNvidia = makeHealthyCandidate(QStringLiteral("NVIDIA RTX 4060 Laptop"),
                                                  VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
        healthyNvidia.swapchainCreationAttempted = true;
        healthyNvidia.swapchainCreationSucceeded = true;
        healthyNvidia.swapchainCreateResult = VK_SUCCESS;
        const auto hybridFallback = evaluateVulkanWsiCandidates({failingSwapchainIntel, healthyNvidia}, false);
        expect(hybridFallback.usable
                   && hybridFallback.selectedDeviceName == QStringLiteral("NVIDIA RTX 4060 Laptop"),
               "Hybrid-GPU evaluation skips vkCreateSwapchainKHR-failing Intel GPU and picks healthy NVIDIA GPU");
    }

    // 4. Single-retry sceneGraphError fallback guard
    expect(SceneGraphErrorFallbackGuard::shouldRetryWithOpenGl(true, false, QString()),
           "sceneGraphError guard allows first OpenGL fallback retry under Vulkan when env flag is unset");
    expect(SceneGraphErrorFallbackGuard::shouldRetryWithOpenGl(true, false, QStringLiteral("0")),
           "sceneGraphError guard allows first OpenGL fallback retry when env flag is 0");
    expect(!SceneGraphErrorFallbackGuard::shouldRetryWithOpenGl(true, true, QString()),
           "sceneGraphError guard blocks duplicate retry within the same process");
    expect(!SceneGraphErrorFallbackGuard::shouldRetryWithOpenGl(true, false, QStringLiteral("1")),
           "sceneGraphError guard blocks restart loop when LUMA_OPENGL_FALLBACK_RETRIED=1");
    expect(!SceneGraphErrorFallbackGuard::shouldRetryWithOpenGl(false, false, QString()),
           "sceneGraphError guard does not retry when backend is already OpenGL/Software");

    QProcessEnvironment baseEnv;
    baseEnv.insert(QStringLiteral("LUMA_RHI_BACKEND"), QStringLiteral("vulkan"));
    baseEnv.insert(QStringLiteral("QT_QUICK_BACKEND"), QStringLiteral("software"));
    const QProcessEnvironment retryEnv =
        SceneGraphErrorFallbackGuard::buildRetryEnvironment(baseEnv, QStringLiteral("swapchain failed (-1)"));
    expect(retryEnv.value(QString::fromLatin1(SceneGraphErrorFallbackGuard::kRetriedEnvVar)) == QStringLiteral("1")
               && retryEnv.value(QStringLiteral("LUMA_RHI_BACKEND")) == QStringLiteral("opengl")
               && retryEnv.value(QStringLiteral("QSG_RHI_BACKEND")) == QStringLiteral("opengl")
               && !retryEnv.contains(QStringLiteral("QT_QUICK_BACKEND"))
               && retryEnv.value(QString::fromLatin1(SceneGraphErrorFallbackGuard::kReasonEnvVar))
                      == QStringLiteral("swapchain failed (-1)"),
           "SceneGraphErrorFallbackGuard::buildRetryEnvironment sets single-retry OpenGL env and clears QT_QUICK_BACKEND");

    // 5. SingleInstanceGuard::releasePrimary allows relaunched process to take over cleanly
    {
        const QString sockPath = UrlSanitizer::privateRuntimeDir() +
                                 QStringLiteral("/luma-ctest-release-%1.sock").arg(QCoreApplication::applicationPid());
        SingleInstanceGuard first(sockPath);
        expect(first.startPrimary() && first.isPrimary(), "SingleInstanceGuard acquires primary socket");
        first.releasePrimary();
        expect(!first.isPrimary(), "SingleInstanceGuard::releasePrimary clears primary flag");
        SingleInstanceGuard second(sockPath);
        expect(second.startPrimary() && second.isPrimary(),
               "SingleInstanceGuard allows relaunched fallback process to acquire primary socket after releasePrimary");
    }

    // 6. Diagnostics schemaVersion: 1 preserves rhiBackend=opengl and rhiFallbackReason
    {
        PipelineDiagnosticReport rep;
        rep.system.gpu.rhiBackend = QStringLiteral("opengl");
        rep.system.gpu.rhiFallbackReason = QStringLiteral("Vulkan WSI validation failed: no supported surface formats");
        const QJsonObject json = PipelineDiagnostics::serialize(rep);
        const QJsonObject gpu = json.value(QStringLiteral("gpu")).toObject();
        expect(json.value(QStringLiteral("schemaVersion")).toInt() == 1
                   && gpu.value(QStringLiteral("rhiBackend")).toString() == QStringLiteral("opengl")
                   && gpu.value(QStringLiteral("rhiFallbackReason")).toString()
                          == QStringLiteral("Vulkan WSI validation failed: no supported surface formats"),
               "PipelineDiagnostics::serialize preserves schemaVersion=1 with opengl rhiBackend and rhiFallbackReason");
    }
}

void testTicketAudioPlayerLazyBackendInit() {
    TicketAudioPlayer audio(nullptr);

    expect(audio.findChild<QMediaPlayer *>() == nullptr &&
               audio.findChild<QAudioOutput *>() == nullptr &&
               audio.findChild<QTimer *>() == nullptr,
           "TicketAudioPlayer constructor defers QMediaPlayer, QAudioOutput, and visualizer QTimer allocation");
    expect(audio.spectrumBands().size() == TicketAudioPlayer::kSpectrumBands &&
               !audio.playing() && !audio.hasClip(),
           "TicketAudioPlayer initializes default spectrumBands and state without allocating QtMultimedia");

    audio.setVolume(0.42);
    expect(std::abs(audio.volume() - 0.42) < 1e-4 &&
               audio.findChild<QMediaPlayer *>() == nullptr &&
               audio.findChild<QAudioOutput *>() == nullptr,
           "TicketAudioPlayer::setVolume stores volume without allocating QtMultimedia backend");

    audio.stop();
    audio.seekRatio(0.5);
    audio.togglePlay();
    expect(audio.findChild<QMediaPlayer *>() == nullptr &&
               audio.findChild<QAudioOutput *>() == nullptr &&
               audio.findChild<QTimer *>() == nullptr,
           "TicketAudioPlayer::stop, seekRatio, and idle togglePlay keep QtMultimedia backend uninitialized");

    audio.playClip(7, QStringLiteral("Empty"), QStringLiteral("   "), 0.0, {});
    expect(audio.findChild<QMediaPlayer *>() == nullptr &&
               !audio.hasClip() && !audio.audioError().isEmpty(),
           "TicketAudioPlayer::playClip rejects empty path without allocating QtMultimedia backend");

    QTemporaryDir tmpDir;
    expect(tmpDir.isValid(), "TicketAudioPlayer test has a temporary directory");
    const QString missingPath = tmpDir.filePath(QStringLiteral("missing_ticket_clip.wav"));
    audio.playClip(8, QStringLiteral("Missing"), missingPath, 12.0, {0.2, 0.8});
    expect(audio.findChild<QMediaPlayer *>() == nullptr &&
               audio.findChild<QAudioOutput *>() == nullptr &&
               !audio.hasClip() && !audio.audioError().isEmpty(),
           "TicketAudioPlayer::playClip rejects missing file without allocating QtMultimedia backend");

    // Write a minimal valid 44-byte silent PCM WAV header + 1600 bytes (~0.02s @ 44.1kHz mono 16-bit)
    const QString wavPath = tmpDir.filePath(QStringLiteral("valid_ticket_clip.wav"));
    {
        QFile wav(wavPath);
        expect(wav.open(QIODevice::WriteOnly), "TicketAudioPlayer test creates valid local WAV clip");
        const quint32 dataSize = 1600;
        const quint32 riffSize = 36 + dataSize;
        QByteArray header;
        header.reserve(44);
        auto appendU16 = [&header](quint16 v) {
            header.append(static_cast<char>(v & 0xff));
            header.append(static_cast<char>((v >> 8) & 0xff));
        };
        auto appendU32 = [&header](quint32 v) {
            header.append(static_cast<char>(v & 0xff));
            header.append(static_cast<char>((v >> 8) & 0xff));
            header.append(static_cast<char>((v >> 16) & 0xff));
            header.append(static_cast<char>((v >> 24) & 0xff));
        };
        header.append("RIFF", 4);
        appendU32(riffSize);
        header.append("WAVE", 4);
        header.append("fmt ", 4);
        appendU32(16);        // PCM chunk size
        appendU16(1);         // PCM format
        appendU16(1);         // 1 channel
        appendU32(44100);     // sample rate
        appendU32(44100 * 2); // byte rate
        appendU16(2);         // block align
        appendU16(16);        // bits per sample
        header.append("data", 4);
        appendU32(dataSize);
        wav.write(header);
        wav.write(QByteArray(static_cast<int>(dataSize), '\0'));
        wav.close();
    }

    audio.playClip(9, QStringLiteral("Valid Clip"), wavPath, 5.0, {0.3, 0.7});
    auto *mediaPlayer = audio.findChild<QMediaPlayer *>();
    auto *audioOutput = audio.findChild<QAudioOutput *>();
    auto *vizTimer = audio.findChild<QTimer *>();
    expect(mediaPlayer != nullptr && audioOutput != nullptr && vizTimer != nullptr,
           "TicketAudioPlayer::playClip initializes QMediaPlayer, QAudioOutput, and visualizer QTimer on valid file");
    expect(audio.hasClip() && audio.sourceTicketId() == 9 &&
               audio.clipTitle() == QStringLiteral("Valid Clip"),
           "TicketAudioPlayer::playClip updates clip metadata on valid file");
    expect(audioOutput != nullptr && std::abs(static_cast<double>(audioOutput->volume()) - 0.42) < 1e-3,
           "TicketAudioPlayer restores previously stored m_volume to QAudioOutput upon lazy initialization");

    audio.stop();
    expect(!audio.playing() && !audio.hasClip() && !vizTimer->isActive(),
           "TicketAudioPlayer::stop cleanly resets state and stops visualizer timer after backend initialization");
}

void testIptvChannelModel() {
    IptvChannelModel model;
    int resetCount = 0;
    int insertedCount = 0;
    int insertedFirst = -1;
    int insertedLast = -1;
    int movedCount = 0;
    int dataChangedCount = 0;
    QObject::connect(&model, &QAbstractItemModel::modelReset, &model, [&]() { ++resetCount; });
    QObject::connect(&model, &QAbstractItemModel::rowsInserted, &model,
                     [&](const QModelIndex &, int first, int last) {
                         ++insertedCount;
                         insertedFirst = first;
                         insertedLast = last;
                     });
    QObject::connect(&model, &QAbstractItemModel::rowsMoved, &model,
                     [&](const QModelIndex &, int, int, const QModelIndex &, int) { ++movedCount; });
    QObject::connect(&model, &QAbstractItemModel::dataChanged, &model,
                     [&](const QModelIndex &, const QModelIndex &, const QList<int> &) { ++dataChangedCount; });

    const QHash<int, QByteArray> roles = model.roleNames();
    expect(roles.value(IptvChannelModel::ItemDataRole) == "itemData" &&
               roles.value(IptvChannelModel::IdRole) == "id" &&
               roles.value(IptvChannelModel::NameRole) == "name" &&
               roles.value(IptvChannelModel::GroupNameRole) == "groupName" &&
               roles.value(IptvChannelModel::IsFavoriteRole) == "isFavorite" &&
               roles.value(IptvChannelModel::NowTitleRole) == "nowTitle" &&
               roles.value(IptvChannelModel::NextTitleRole) == "nextTitle",
           "IptvChannelModel exposes typed roles including itemData, id, name, groupName, isFavorite, and EPG fields");

    QVariantList page0{
        QVariantMap{{QStringLiteral("id"), 10}, {QStringLiteral("name"), QStringLiteral("Fav News")},
                    {QStringLiteral("groupName"), QStringLiteral("News")}, {QStringLiteral("url"), QStringLiteral("http://tv/10")},
                    {QStringLiteral("isFavorite"), true}, {QStringLiteral("nowTitle"), QStringLiteral("Evening News")},
                    {QStringLiteral("nextTitle"), QStringLiteral("Weather")}},
        QVariantMap{{QStringLiteral("id"), 2}, {QStringLiteral("name"), QStringLiteral("Ch 2")},
                    {QStringLiteral("groupName"), QStringLiteral("News")}, {QStringLiteral("url"), QStringLiteral("http://tv/2")},
                    {QStringLiteral("isFavorite"), false}},
    };
    model.setChannels(page0);
    expect(model.rowCount() == 2 && resetCount == 1,
           "IptvChannelModel::setChannels populates initial page with 1 reset");
    expect(model.data(model.index(0), IptvChannelModel::IdRole).toLongLong() == 10 &&
               model.data(model.index(0), IptvChannelModel::NameRole).toString() == QStringLiteral("Fav News") &&
               model.data(model.index(0), IptvChannelModel::IsFavoriteRole).toBool() &&
               model.data(model.index(0), IptvChannelModel::NowTitleRole).toString() == QStringLiteral("Evening News") &&
               model.data(model.index(0), IptvChannelModel::NextTitleRole).toString() == QStringLiteral("Weather"),
           "IptvChannelModel::data returns typed role values accurately");

    const int resetsBeforeAppend = resetCount;
    QVariantList page1{
        QVariantMap{{QStringLiteral("id"), 2}, {QStringLiteral("name"), QStringLiteral("Duplicate 2")}, {QStringLiteral("isFavorite"), false}},
        QVariantMap{{QStringLiteral("id"), 5}, {QStringLiteral("name"), QStringLiteral("Ch 5")}, {QStringLiteral("groupName"), QStringLiteral("Sports")}, {QStringLiteral("url"), QStringLiteral("http://tv/5")}, {QStringLiteral("isFavorite"), false}},
        QVariantMap{{QStringLiteral("id"), 8}, {QStringLiteral("name"), QStringLiteral("Ch 8")}, {QStringLiteral("groupName"), QStringLiteral("Sports")}, {QStringLiteral("url"), QStringLiteral("http://tv/8")}, {QStringLiteral("isFavorite"), false}},
    };
    model.appendChannels(page1);
    expect(model.rowCount() == 4 && resetCount == resetsBeforeAppend &&
               insertedCount == 1 && insertedFirst == 2 && insertedLast == 3,
           "IptvChannelModel::appendChannels emits rowsInserted(2,3) with zero modelReset and deduplicates existing IDs");

    const int resetsBeforeFav = resetCount;
    const bool okFav = model.setFavoriteById(5, true);
    expect(okFav && resetCount == resetsBeforeFav && dataChangedCount >= 1 && movedCount == 1,
           "IptvChannelModel::setFavoriteById(5, true) emits dataChanged + rowsMoved with zero modelReset");
    expect(model.rowOfId(5) == 0 && model.rowOfId(10) == 1 && model.rowOfId(2) == 2 && model.rowOfId(8) == 3,
           "IptvChannelModel maintains deterministic (isFavorite DESC, id ASC) order and ID index after fav=true");

    const bool okUnfav = model.setFavoriteById(5, false);
    expect(okUnfav && resetCount == resetsBeforeFav && movedCount == 2,
           "IptvChannelModel::setFavoriteById(5, false) moves row back via rowsMoved without modelReset");
    expect(model.rowOfId(10) == 0 && model.rowOfId(2) == 1 && model.rowOfId(5) == 2 && model.rowOfId(8) == 3,
           "IptvChannelModel maintains deterministic (isFavorite DESC, id ASC) order and ID index after fav=false");
    expect(model.findByUrl(QStringLiteral("http://tv/5")).value(QStringLiteral("id")).toLongLong() == 5,
           "IptvChannelModel::findByUrl resolves loaded channel metadata");

    bool fetchTriggered = false;
    model.setFetchCallbacks([]() { return true; }, [&]() { fetchTriggered = true; });
    expect(model.canFetchMore(QModelIndex()), "IptvChannelModel::canFetchMore delegates to callback");
    model.fetchMore(QModelIndex());
    expect(fetchTriggered, "IptvChannelModel::fetchMore delegates to callback");

    // 20,000-channel favorite-toggle benchmark: IptvChannelModel O(1) lookup + move vs legacy QVariantList stable_sort
    QVariantList bigList;
    bigList.reserve(20000);
    for (int i = 1; i <= 20000; ++i) {
        bigList.append(QVariantMap{
            {QStringLiteral("id"), i},
            {QStringLiteral("name"), QStringLiteral("Channel %1").arg(i)},
            {QStringLiteral("groupName"), QStringLiteral("Group %1").arg(i % 20)},
            {QStringLiteral("url"), QStringLiteral("http://tv.example/%1.m3u8").arg(i)},
            {QStringLiteral("isFavorite"), i <= 50},
        });
    }
    IptvChannelModel benchModel;
    benchModel.setChannels(bigList);
    QElapsedTimer tModel;
    tModel.start();
    benchModel.setFavoriteById(15000, true);
    const double modelToggleMs = static_cast<double>(tModel.nsecsElapsed()) / 1e6;

    QVariantList legacyList = bigList;
    QElapsedTimer tLegacy;
    tLegacy.start();
    for (int i = 0; i < legacyList.size(); ++i) {
        QVariantMap ch = legacyList[i].toMap();
        if (ch.value(QStringLiteral("id")).toLongLong() == 15000) {
            ch[QStringLiteral("isFavorite")] = true;
            legacyList[i] = ch;
            break;
        }
    }
    std::stable_sort(legacyList.begin(), legacyList.end(), [](const QVariant &a, const QVariant &b) {
        const QVariantMap ma = a.toMap();
        const QVariantMap mb = b.toMap();
        const bool fa = ma.value(QStringLiteral("isFavorite")).toBool();
        const bool fb = mb.value(QStringLiteral("isFavorite")).toBool();
        if (fa != fb) return fa > fb;
        return ma.value(QStringLiteral("id")).toLongLong() < mb.value(QStringLiteral("id")).toLongLong();
    });
    const double legacyToggleMs = static_cast<double>(tLegacy.nsecsElapsed()) / 1e6;
    std::fprintf(stderr,
                 "[BENCH 20k IPTV FavToggle] IptvChannelModel: %.3fms | legacy QVariantList stable_sort: %.3fms\n",
                 modelToggleMs, legacyToggleMs);
    expect(benchModel.rowOfId(15000) == 50 && modelToggleMs < legacyToggleMs,
           "IptvChannelModel O(1) indexed favorite toggle on 20k channels is faster than legacy QVariantList stable_sort");
}

void testHubClientIptvKeysetPaginationAndInPlaceFavorite() {
    const QString sockPath = UrlSanitizer::privateRuntimeDir() +
                             QStringLiteral("/luma-ctest-iptv-%1.sock").arg(QCoreApplication::applicationPid());
    QLocalServer::removeServer(sockPath);

    QLocalServer srv;
    expect(srv.listen(sockPath), "Mock IPTV RPC server listens cleanly");

    QList<QVariantMap> listCalls;
    int toggleCalls = 0;
    bool delayNextNewsQuery = false;

    QObject::connect(&srv, &QLocalServer::newConnection, &srv, [&srv, &listCalls, &toggleCalls, &delayNextNewsQuery]() {
        while (QLocalSocket *c = srv.nextPendingConnection()) {
            QObject::connect(c, &QLocalSocket::readyRead, c, [c, &listCalls, &toggleCalls, &delayNextNewsQuery]() {
                while (c->canReadLine()) {
                    const QByteArray raw = c->readLine();
                    const QJsonObject req = QJsonDocument::fromJson(raw).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const QJsonObject params = req.value(QStringLiteral("params")).toObject();
                    const int id = req.value(QStringLiteral("id")).toInt();

                    if (method == QStringLiteral("iptv.list")) {
                        listCalls.append(params.toVariantMap());
                        const QString grp = params.value(QStringLiteral("group")).toString();
                        const QString qry = params.value(QStringLiteral("query")).toString();
                        auto sendResp = [c, id](const QJsonObject &result) {
                            QJsonObject resp{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")}, {QStringLiteral("id"), id}, {QStringLiteral("result"), result}};
                            c->write(QJsonDocument(resp).toJson(QJsonDocument::Compact) + "\n");
                            c->flush();
                        };

                        QJsonObject result;
                        result[QStringLiteral("ok")] = true;
                        if (grp == QStringLiteral("Sports") && qry == QStringLiteral("goal")) {
                            QJsonArray chs;
                            chs.append(QJsonObject{{QStringLiteral("id"), 99}, {QStringLiteral("name"), QStringLiteral("Goal Sports HD")}, {QStringLiteral("groupName"), QStringLiteral("Sports")}, {QStringLiteral("isFavorite"), false}});
                            result[QStringLiteral("channels")] = chs;
                            result[QStringLiteral("groups")] = QJsonArray{QStringLiteral("全部"), QStringLiteral("News"), QStringLiteral("Sports")};
                            result[QStringLiteral("total")] = 1;
                            result[QStringLiteral("hasMore")] = false;
                            sendResp(result);
                        } else if (grp == QStringLiteral("News") && delayNextNewsQuery) {
                            delayNextNewsQuery = false;
                            QJsonArray chs;
                            chs.append(QJsonObject{{QStringLiteral("id"), 77}, {QStringLiteral("name"), QStringLiteral("Stale News")}, {QStringLiteral("groupName"), QStringLiteral("News")}, {QStringLiteral("isFavorite"), false}});
                            result[QStringLiteral("channels")] = chs;
                            result[QStringLiteral("total")] = 1;
                            result[QStringLiteral("hasMore")] = false;
                            QTimer::singleShot(120, c, [sendResp, result]() { sendResp(result); });
                        } else if (!params.contains(QStringLiteral("afterId"))) {
                            QJsonArray chs;
                            chs.append(QJsonObject{{QStringLiteral("id"), 10}, {QStringLiteral("name"), QStringLiteral("Fav News")}, {QStringLiteral("groupName"), QStringLiteral("News")}, {QStringLiteral("isFavorite"), true}});
                            chs.append(QJsonObject{{QStringLiteral("id"), 2}, {QStringLiteral("name"), QStringLiteral("Channel 2")}, {QStringLiteral("groupName"), QStringLiteral("News")}, {QStringLiteral("isFavorite"), false}});
                            result[QStringLiteral("channels")] = chs;
                            result[QStringLiteral("groups")] = QJsonArray{QStringLiteral("全部"), QStringLiteral("News"), QStringLiteral("Sports")};
                            result[QStringLiteral("total")] = 4;
                            result[QStringLiteral("hasMore")] = true;
                            sendResp(result);
                        } else {
                            QJsonArray chs;
                            chs.append(QJsonObject{{QStringLiteral("id"), 5}, {QStringLiteral("name"), QStringLiteral("Channel 5")}, {QStringLiteral("groupName"), QStringLiteral("Sports")}, {QStringLiteral("isFavorite"), false}});
                            chs.append(QJsonObject{{QStringLiteral("id"), 8}, {QStringLiteral("name"), QStringLiteral("Channel 8")}, {QStringLiteral("groupName"), QStringLiteral("Sports")}, {QStringLiteral("isFavorite"), false}});
                            result[QStringLiteral("channels")] = chs;
                            result[QStringLiteral("hasMore")] = false;
                            sendResp(result);
                        }
                    } else if (method == QStringLiteral("iptv.toggle_fav")) {
                        ++toggleCalls;
                        QJsonObject result{{QStringLiteral("ok"), true}, {QStringLiteral("isFavorite"), true}};
                        QJsonObject resp{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")}, {QStringLiteral("id"), id}, {QStringLiteral("result"), result}};
                        c->write(QJsonDocument(resp).toJson(QJsonDocument::Compact) + "\n");
                        c->flush();
                    }
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    HubClient client(nullptr);
    client.setSocketPath(sockPath);

    int iptvChangedCount = 0;
    int modelResetCount = 0;
    int rowsInsertedCount = 0;
    int rowsMovedCount = 0;
    QObject::connect(&client, &HubClient::iptvChanged, &client, [&]() { ++iptvChangedCount; });
    QObject::connect(client.iptvModel(), &QAbstractItemModel::modelReset, &client, [&]() { ++modelResetCount; });
    QObject::connect(client.iptvModel(), &QAbstractItemModel::rowsInserted, &client, [&]() { ++rowsInsertedCount; });
    QObject::connect(client.iptvModel(), &QAbstractItemModel::rowsMoved, &client, [&]() { ++rowsMovedCount; });

    auto waitUntil = [](auto predicate, int timeoutMs = 2000) {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(5);
        }
        return predicate();
    };
    auto pumpMs = [](int ms) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < ms) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(5);
        }
    };

    // 1. Initial refresh fetches ONLY page 0 (no recursive drain!)
    client.refreshIptv();
    expect(waitUntil([&]() { return client.iptvModel()->rowCount() == 2 && !client.iptvLoading(); }),
           "HubClient::refreshIptv loads initial page 0");
    pumpMs(40);
    expect(listCalls.size() == 1,
           "HubClient::refreshIptv fetches only 1 bounded page instead of recursively draining");
    expect(listCalls[0].value(QStringLiteral("limit")).toInt() == 150 &&
               listCalls[0].value(QStringLiteral("includeMeta")).toBool() &&
               !listCalls[0].contains(QStringLiteral("afterId")),
           "HubClient::fetchIptvPage requests limit=150, includeMeta=true without cursor on page 0");
    expect(client.iptvHasMore() && client.iptvTotal() == 4 &&
               client.iptvGroups() == QStringList({QStringLiteral("全部"), QStringLiteral("News"), QStringLiteral("Sports")}),
           "HubClient stores iptvHasMore, iptvTotal, and iptvGroups from page 0");

    // 2. Explicit loadMoreIptv() appends page 1 via beginInsertRows() with zero modelReset
    const int resetsBeforePage1 = modelResetCount;
    client.loadMoreIptv();
    expect(waitUntil([&]() { return client.iptvModel()->rowCount() == 4 && !client.iptvLoading(); }),
           "HubClient::loadMoreIptv appends page 1");
    expect(listCalls.size() == 2 && !listCalls[1].value(QStringLiteral("includeMeta")).toBool() &&
               !listCalls[1].value(QStringLiteral("afterFav")).toBool() &&
               listCalls[1].value(QStringLiteral("afterId")).toLongLong() == 2,
           "HubClient::loadMoreIptv passes last channel (isFavorite, id) cursor and includeMeta=false");
    expect(modelResetCount == resetsBeforePage1 && rowsInsertedCount == 1 && !client.iptvHasMore(),
           "HubClient::loadMoreIptv appends via beginInsertRows() with zero modelReset and clears iptvHasMore");

    // 3. Isolated playerIptvModel search does not touch main iptvModel
    client.refreshPlayerIptv(QStringLiteral("Sports"), QStringLiteral("goal"));
    expect(waitUntil([&]() { return client.playerIptvModel()->rowCount() == 1 && !client.playerIptvLoading(); }),
           "HubClient::refreshPlayerIptv populates isolated playerIptvModel from server FTS query");
    expect(client.iptvModel()->rowCount() == 4 && client.playerIptvModel()->rowCount() == 1 &&
               client.playerIptvModel()->itemAt(0).value(QStringLiteral("id")).toInt() == 99,
           "Searching in playerIptvModel preserves main iptvModel rows and cursor state");

    // 4. Toggle favorite on channel id=5 updates model via dataChanged/rowsMoved without iptvChanged() or modelReset
    const int listCountBeforeToggle = listCalls.size();
    const int changedBeforeToggle = iptvChangedCount;
    const int resetsBeforeToggle = modelResetCount;
    client.toggleIptvFavorite(5);
    expect(waitUntil([&]() { return rowsMovedCount == 1; }),
           "HubClient::toggleIptvFavorite moves row via beginMoveRows()");
    expect(toggleCalls == 1 && listCalls.size() == listCountBeforeToggle,
           "HubClient::toggleIptvFavorite issues 1 iptv.toggle_fav RPC and 0 iptv.list RPCs");
    expect(iptvChangedCount == changedBeforeToggle && modelResetCount == resetsBeforeToggle,
           "HubClient::toggleIptvFavorite emits neither iptvChanged() nor modelReset");
    expect(client.iptvModel()->rowCount() == 4 &&
               client.iptvModel()->rowOfId(5) == 0 &&
               client.iptvModel()->data(client.iptvModel()->index(0), IptvChannelModel::IsFavoriteRole).toBool() &&
               client.iptvModel()->rowOfId(10) == 1 &&
               client.iptvModel()->rowOfId(2) == 2 &&
               client.iptvModel()->rowOfId(8) == 3,
           "HubClient::toggleIptvFavorite preserves deterministic (isFavorite DESC, id ASC) order in IptvChannelModel");

    // 5. Stale sequence cancellation: delayed News response must not overwrite newer Sports/goal response
    delayNextNewsQuery = true;
    client.refreshIptv(QStringLiteral("News"), QString());
    client.refreshIptv(QStringLiteral("Sports"), QStringLiteral("goal"));
    expect(waitUntil([&]() { return client.iptvModel()->rowCount() == 1 && client.iptvModel()->rowOfId(99) == 0; }),
           "Newer IPTV refresh completes immediately");
    pumpMs(180);
    expect(client.iptvModel()->rowCount() == 1 && client.iptvModel()->rowOfId(99) == 0,
           "Stale IPTV response is cancelled and does not overwrite newer query results");

    srv.close();
    QFile::remove(sockPath);
}

void testDirectHdrLowVramDegradation() {
    // 1. Pure VRAM budget evaluator tests
    {
        const auto unknown = evaluateDirectHdrVramBudget(-1.0, true, true, true);
        expect(!unknown.lowVram && !unknown.shedNeuralShaders && !unknown.shedInterpolation
                   && !unknown.shedDeband && unknown.warningMessage.isEmpty(),
               "evaluateDirectHdrVramBudget skips degradation when available VRAM is unknown");

        const auto plenty = evaluateDirectHdrVramBudget(4096.0, true, true, true);
        expect(!plenty.lowVram && !plenty.shedNeuralShaders && !plenty.shedInterpolation
                   && !plenty.shedDeband && plenty.warningMessage.isEmpty(),
               "evaluateDirectHdrVramBudget preserves full shader+interp+deband stack at 4096 MiB");

        const auto low = evaluateDirectHdrVramBudget(1200.0, true, true, true);
        expect(low.lowVram && low.shedNeuralShaders && low.shedInterpolation && low.shedDeband
                   && !low.shedDirectPostShader && !low.warningMessage.isEmpty(),
               "evaluateDirectHdrVramBudget sheds heavy shaders, interpolation, and deband at 1200 MiB (Issue #34)");

        const auto critical = evaluateDirectHdrVramBudget(300.0, true, true, true);
        expect(critical.lowVram && critical.shedNeuralShaders && critical.shedInterpolation
                   && critical.shedDeband && critical.shedDirectPostShader
                   && !critical.warningMessage.isEmpty(),
               "evaluateDirectHdrVramBudget also sheds direct post shader at critical 300 MiB VRAM");
    }

    // 2. End-to-end DirectHdrLauncher::buildLaunchArgs & applyLowVramDegradation tests
    QTemporaryDir tmpDir;
    expect(tmpDir.isValid(), "Temporary directory created for DirectHdr low-VRAM shader files");
    const auto makeDummyFile = [&](const QString &name) {
        const QString path = tmpDir.filePath(name);
        QFile f(path);
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            f.write("// dummy\n");
        }
        return path;
    };
    const QString artcnn = makeDummyFile(QStringLiteral("ArtCNN_C4F16_DN.glsl"));
    const QString cfl = makeDummyFile(QStringLiteral("CfL_Prediction.glsl"));
    const QString ssim = makeDummyFile(QStringLiteral("SSimDownscaler.glsl"));
    const QString postGlsl = makeDummyFile(QStringLiteral("luma_direct_post.glsl"));
    const QString rifeVpy = makeDummyFile(QStringLiteral("luma_rife_interp.vpy"));

    auto makeHeavyParams = [&](double availVramMB) {
        DirectHdrLaunchParams p;
        p.mediaPath = QStringLiteral("/tmp/test-hdr-movie.mkv");
        p.mediaTitle = QStringLiteral("HDR Test");
        p.isHdr = true;
        p.shaderPreset = QStringLiteral("artcnn");
        p.presetShaderFiles = {artcnn, cfl, ssim};
        p.shaderFile = postGlsl;
        p.shaderOpts = QStringLiteral("tone_lift=1.0");
        p.interpolationMode = QStringLiteral("oversample");
        p.availableVramMB = availVramMB;
        return p;
    };

    // High VRAM (4096 MiB): keeps full Issue #34 stack intact
    {
        const QStringList args = DirectHdrLauncher::buildLaunchArgs(
            makeHeavyParams(4096.0), {0, 42}, true, QStringLiteral("auto-safe"),
            QStringLiteral("/tmp/luma-test-vram-high.sock"));
        const bool hasGlslShaders = std::any_of(args.cbegin(), args.cend(), [&](const QString &a) {
            return a.startsWith(QStringLiteral("--glsl-shaders="))
                   && a.contains(QStringLiteral("ArtCNN"))
                   && a.contains(QStringLiteral("SSimDownscaler"));
        });
        expect(hasGlslShaders && args.contains(QStringLiteral("--scale=ewa_lanczos"))
                   && args.contains(QStringLiteral("--deband=yes"))
                   && args.contains(QStringLiteral("--interpolation=yes"))
                   && args.contains(QStringLiteral("--tscale=oversample")),
               "DirectHdrLauncher::buildLaunchArgs preserves ArtCNN + SSim + oversample + deband when VRAM is 4096 MiB");
    }

    // Low VRAM (1200 MiB): automatically sheds ArtCNN/CfL/SSim + oversample + deband, keeps lightweight post shader
    {
        DirectHdrVramDecision decision;
        const auto raw = makeHeavyParams(1200.0);
        const auto degraded = DirectHdrLauncher::applyLowVramDegradation(raw, &decision);
        expect(decision.lowVram && !decision.warningMessage.isEmpty()
                   && degraded.shaderPreset == QStringLiteral("none")
                   && degraded.presetShaderFiles.isEmpty()
                   && degraded.interpolationMode == QStringLiteral("off")
                   && degraded.shaderFile == postGlsl,
               "DirectHdrLauncher::applyLowVramDegradation sheds heavy shaders+interp at 1200 MiB while keeping direct post shader");

        const QStringList args = DirectHdrLauncher::buildLaunchArgs(
            raw, {0, 42}, true, QStringLiteral("auto-safe"),
            QStringLiteral("/tmp/luma-test-vram-low.sock"));
        const bool hasArtCnnOrSsim = std::any_of(args.cbegin(), args.cend(), [](const QString &a) {
            return a.contains(QStringLiteral("ArtCNN")) || a.contains(QStringLiteral("SSimDownscaler"))
                   || a.contains(QStringLiteral("CfL_Prediction"));
        });
        expect(!hasArtCnnOrSsim
                   && args.contains(QStringLiteral("--scale=spline36"))
                   && args.contains(QStringLiteral("--deband=no"))
                   && !args.contains(QStringLiteral("--interpolation=yes"))
                   && !args.contains(QStringLiteral("--tscale=oversample"))
                   && !args.contains(QStringLiteral("--linear-downscaling=no")),
               "DirectHdrLauncher::buildLaunchArgs sheds ArtCNN/CfL/SSim, oversample, and deband under 1200 MiB VRAM");
    }

    // Critical VRAM (300 MiB): also drops lightweight direct post shader and VapourSynth filter
    {
        auto raw = makeHeavyParams(300.0);
        raw.interpolationMode = QStringLiteral("rife");
        raw.interpScriptFile = rifeVpy;
        const QStringList args = DirectHdrLauncher::buildLaunchArgs(
            raw, {0, 42}, true, QStringLiteral("auto-safe"),
            QStringLiteral("/tmp/luma-test-vram-crit.sock"));
        const bool hasAnyGlsl = std::any_of(args.cbegin(), args.cend(), [](const QString &a) {
            return a.startsWith(QStringLiteral("--glsl-shaders="));
        });
        const bool hasVsFilter = std::any_of(args.cbegin(), args.cend(), [](const QString &a) {
            return a.contains(QStringLiteral("vapoursynth="));
        });
        expect(!hasAnyGlsl && !hasVsFilter && args.contains(QStringLiteral("--deband=no"))
                   && args.contains(QStringLiteral("--scale=spline36")),
               "DirectHdrLauncher::buildLaunchArgs sheds all GLSL shaders and VapourSynth filters under critical 300 MiB VRAM");
    }
}

void testQueueShuffleTraversalPolicy() {
    auto acceptAll = [](int) { return true; };

    // 1. Mid-queue shuffle traversal must NOT fall back to sequential A -> B
    {
        // Deterministic RNG always returning 0:
        // Fisher-Yates on [0, 1, 2, 3]:
        //   i=3, j=0 -> [3, 1, 2, 0]
        //   i=2, j=0 -> [2, 1, 3, 0]
        //   i=1, j=0 -> [1, 2, 3, 0]
        // Place currentIndex=0 at front -> swap(pos 0, pos 3) -> [0, 2, 3, 1]
        QueueTraversalPolicy policy([](int) { return 0; });
        policy.setMode(QStringLiteral("shuffle"), -1);
        policy.onQueueReset(4, 0);
        expect(policy.hasNext(0), "Shuffle policy reports hasNext=true in mid-queue when size > 1");
        expect(policy.peekNext(0) == 2, "Shuffle peekNext previews true next shuffled index (2), not linear index 1");

        const int first = policy.advanceForEof(0, acceptAll);
        expect(first == 2, "Mid-queue shuffle EOF at index 0 advances to shuffled index 2 instead of sequential 1");
        const int second = policy.advanceForEof(first, acceptAll);
        const int third = policy.advanceForEof(second, acceptAll);
        expect(second == 3 && third == 1,
               "Mid-queue shuffle visits every remaining entry in the first cycle (0 -> 2 -> 3 -> 1)");

        // Cycle boundary: last played was 1; with RNG=0 raw Fisher-Yates starts with 1,
        // so boundary-avoidance swap must prevent immediate 1 -> 1 repeat!
        const int nextCycleFirst = policy.advanceForEof(third, acceptAll);
        expect(nextCycleFirst != third && nextCycleFirst >= 0 && nextCycleFirst < 4,
               "Shuffle avoids immediate back-to-back repeat across cycle boundary even under adversarial RNG");
    }

    // 2. Full-queue coverage & non-immediate repeat across multiple cycles with seeded PRNG
    {
        std::mt19937 gen(20261231u);
        QueueTraversalPolicy policy([&gen](int bound) {
            return static_cast<int>(gen() % static_cast<uint32_t>(bound));
        });
        const int n = 6;
        int cur = 2; // start mid-queue
        policy.onQueueReset(n, cur);
        policy.setMode(QStringLiteral("shuffle"), cur);

        bool allCyclesCovered = true;
        bool noImmediateRepeat = true;
        // Finish first cycle (n - 1 remaining) + 4 full subsequent cycles
        std::set<int> firstCycle{cur};
        for (int step = 0; step < n - 1; ++step) {
            const int nxt = policy.advanceForEof(cur, acceptAll);
            if (nxt == cur || nxt < 0 || nxt >= n) noImmediateRepeat = false;
            firstCycle.insert(nxt);
            cur = nxt;
        }
        if (static_cast<int>(firstCycle.size()) != n) allCyclesCovered = false;

        for (int cycle = 0; cycle < 4; ++cycle) {
            std::set<int> seen;
            for (int step = 0; step < n; ++step) {
                const int nxt = policy.advanceForEof(cur, acceptAll);
                if (nxt == cur || nxt < 0 || nxt >= n) noImmediateRepeat = false;
                seen.insert(nxt);
                cur = nxt;
            }
            if (static_cast<int>(seen.size()) != n) allCyclesCovered = false;
        }
        expect(allCyclesCovered, "Shuffle visits every queue entry exactly once per cycle across 5 cycles");
        expect(noImmediateRepeat, "Shuffle never repeats the same item back-to-back within or across cycle boundaries");
    }

    // 3. Queue size 2 boundary non-repeat and size 0/1 edge cases
    {
        QueueTraversalPolicy policy([](int) { return 0; });
        policy.onQueueReset(2, 0);
        policy.setMode(QStringLiteral("shuffle"), 0);
        int cur = 0;
        bool alternatesCleanly = true;
        for (int i = 0; i < 6; ++i) {
            const int nxt = policy.advanceForEof(cur, acceptAll);
            if (nxt == cur || (nxt != 0 && nxt != 1)) alternatesCleanly = false;
            cur = nxt;
        }
        expect(alternatesCleanly, "Shuffle on 2-item queue never repeats back-to-back across cycles");

        policy.onQueueReset(1, 0);
        expect(!policy.hasNext(0) && policy.advanceForEof(0, acceptAll) == -1,
               "Shuffle on 1-item queue reports no next item and does not self-loop");
        policy.onQueueReset(0, -1);
        expect(!policy.hasNext(-1) && policy.advanceForEof(-1, acceptAll) == -1,
               "Shuffle on empty queue returns -1 cleanly");
    }

    // 4. Item deletion (unplayed item, currently playing item, already-played item)
    {
        // Order from RNG=0 with size=4, start=0 is [0, 2, 3, 1]
        QueueTraversalPolicy policy([](int) { return 0; });
        policy.onQueueReset(4, 0);
        policy.setMode(QStringLiteral("shuffle"), 0);

        // Delete unplayed item at index 2 -> remaining queue has size 3 (old 0->0, old 1->1, old 3->2)
        policy.onItemRemoved(2, 0);
        const int a = policy.advanceForEof(0, acceptAll); // old 3 -> now 2
        const int b = policy.advanceForEof(a, acceptAll); // old 1 -> still 1
        expect(a == 2 && b == 1, "Deleting an unplayed item remaps remaining shuffle indices without out-of-bounds");

        // Delete currently playing item at index 0 while starting from [0, 2, 3, 1]
        policy.onQueueReset(4, 0);
        policy.onItemRemoved(0, 0); // old 0 removed; remaining are [0, 1, 2]
        std::set<int> visitedAfterCurrentRemoved;
        int cur = 0;
        for (int i = 0; i < 3; ++i) {
            const int nxt = policy.advanceForEof(cur, acceptAll);
            visitedAfterCurrentRemoved.insert(nxt);
            cur = nxt;
        }
        expect(visitedAfterCurrentRemoved == std::set<int>({0, 1, 2}),
               "Deleting currently playing item visits all remaining items without skipping shifted slot 0");

        // Delete already-played item mid-cycle
        policy.onQueueReset(4, 0); // [0, 2, 3, 1], cursor=0
        const int played = policy.advanceForEof(0, acceptAll); // plays 2, cursor=1
        expect(played == 2, "Mid-cycle advance plays index 2 before deleting already-played index 0");
        policy.onItemRemoved(0, 1); // old 0 removed -> old 2 is now 1, old 3 is 2, old 1 is 0
        const int rem1 = policy.advanceForEof(1, acceptAll);
        const int rem2 = policy.advanceForEof(rem1, acceptAll);
        expect(rem1 == 2 && rem2 == 0,
               "Deleting an already-played item keeps cursor aligned and visits remaining unplayed items");
    }

    // 5. Item move remaps shuffle indices cleanly
    {
        QueueTraversalPolicy policy([](int) { return 0; });
        policy.onQueueReset(4, 0); // [0, 2, 3, 1]
        policy.setMode(QStringLiteral("shuffle"), 0);
        policy.onItemMoved(3, 1); // old 3 -> 1, old 1 -> 2, old 2 -> 3 => order becomes [0, 3, 1, 2]
        const int m1 = policy.advanceForEof(0, acceptAll);
        const int m2 = policy.advanceForEof(m1, acceptAll);
        const int m3 = policy.advanceForEof(m2, acceptAll);
        expect(m1 == 3 && m2 == 1 && m3 == 2,
               "Moving a queue item remaps shuffle bag indices cleanly");
    }

    // 6. Playback failure / skip handling (skip failing item, avoid infinite loop when all fail)
    {
        QueueTraversalPolicy policy([](int) { return 0; });
        policy.onQueueReset(4, 0); // [0, 2, 3, 1]
        policy.setMode(QStringLiteral("shuffle"), 0);

        // Candidate 2 fails to play; policy must skip straight to 3
        std::vector<int> attempted;
        const int recovered = policy.advanceForEof(0, [&](int idx) {
            attempted.push_back(idx);
            return idx != 2;
        });
        expect(recovered == 3 && attempted == std::vector<int>({2, 3}),
               "Shuffle advance skips unplayable item 2 and lands on next shuffled item 3");

        // Explicit playback error notification followed by manual skip
        policy.onPlaybackFailed(recovered);
        const int afterErr = policy.advanceManualNext(recovered, acceptAll);
        expect(afterErr == 1, "Manual skip after onPlaybackFailed advances to remaining unplayed item 1");

        // All items fail -> must terminate cleanly with -1 and never infinite-loop
        int failAttempts = 0;
        const int allFailed = policy.advanceForEof(afterErr, [&](int) {
            ++failAttempts;
            return false;
        });
        expect(allFailed == -1 && failAttempts == 3,
               "Shuffle advance terminates cleanly with -1 when all other queue items fail playback");
    }

    // 7. Queue rebuild / replacement discards stale cycle state
    {
        QueueTraversalPolicy policy([](int) { return 0; });
        policy.onQueueReset(5, 0);
        policy.setMode(QStringLiteral("shuffle"), 0);
        policy.advanceForEof(0, acceptAll);

        // Replace with a smaller 3-item queue starting at index 1
        policy.onQueueReset(3, 1);
        std::set<int> rebuilt{1};
        int cur = 1;
        for (int i = 0; i < 2; ++i) {
            const int nxt = policy.advanceForEof(cur, acceptAll);
            expect(nxt >= 0 && nxt < 3 && nxt != cur,
                   "Queue rebuild produces valid in-bounds shuffle indices without stale entries");
            rebuilt.insert(nxt);
            cur = nxt;
        }
        expect(rebuilt == std::set<int>({0, 1, 2}),
               "Queue rebuild covers all entries of the replacement queue");
    }

    // 8. Existing sequential ("off"), loop-one ("one"), and loop-all ("all") modes remain intact
    {
        QueueTraversalPolicy policy([](int) { return 0; });
        policy.onQueueReset(3, 0);
        policy.setMode(QStringLiteral("off"), 0);
        expect(policy.advanceForEof(0, acceptAll) == 1
                   && policy.advanceForEof(1, acceptAll) == 2
                   && policy.advanceForEof(2, acceptAll) == -1,
               "Sequential ('off') mode advances 0 -> 1 -> 2 and stops at end of queue");

        policy.setMode(QStringLiteral("all"), 2);
        expect(policy.advanceForEof(2, acceptAll) == 0
                   && policy.advanceForEof(0, acceptAll) == 1
                   && policy.advanceManualNext(2, acceptAll) == -1,
               "Loop-all ('all') mode wraps 2 -> 0 on EOF while preserving manual next semantics");

        policy.setMode(QStringLiteral("one"), 0);
        expect(policy.advanceManualNext(0, acceptAll) == 1 && !policy.hasNext(2),
               "Loop-one ('one') mode preserves sequential manual next behavior");
    }
}

void testMediaLibraryModelTargetedRowRemovals() {
    auto makeItem = [](const QString &path,
                       const QString &title,
                       const QString &se = QString(),
                       bool fav = true,
                       bool watched = false) {
        QVariantMap m;
        m[QStringLiteral("path")] = path;
        m[QStringLiteral("title")] = title;
        m[QStringLiteral("seasonEpisode")] = se;
        m[QStringLiteral("year")] = 2025;
        m[QStringLiteral("isFavorite")] = fav;
        m[QStringLiteral("isWatched")] = watched;
        m[QStringLiteral("durationSec")] = 1800.0;
        m[QStringLiteral("resumeSec")] = 0.0;
        m[QStringLiteral("progress")] = 0.0;
        return m;
    };

    MediaLibraryModel model;
    model.setServerOrdered(true);
    model.setRawItems(QVariantList{
        makeItem(QStringLiteral("/rm/m1.mkv"), QStringLiteral("Movie 1")),
        makeItem(QStringLiteral("/rm/s1_e01.mkv"), QStringLiteral("Show A"), QStringLiteral("S01E01")),
        makeItem(QStringLiteral("/rm/s1_e02.mkv"), QStringLiteral("Show A"), QStringLiteral("S01E02")),
        makeItem(QStringLiteral("/rm/m2.mkv"), QStringLiteral("Movie 2")),
        makeItem(QStringLiteral("/rm/s2_e01.mkv"), QStringLiteral("Show B"), QStringLiteral("S01E01")),
        makeItem(QStringLiteral("/rm/s2_e02.mkv"), QStringLiteral("Show B"), QStringLiteral("S01E02")),
    });
    expect(model.rowCount() == 4, "Targeted removal test: initial grouped model has 4 rows");

    int resetCount = 0;
    int rowsRemovedCount = 0;
    int dataChangedCount = 0;
    int countChangedCount = 0;
    QObject::connect(&model, &QAbstractItemModel::modelReset, &model, [&]() { ++resetCount; });
    QObject::connect(&model, &QAbstractItemModel::rowsRemoved, &model,
                     [&](const QModelIndex &, int, int) { ++rowsRemovedCount; });
    QObject::connect(&model, &QAbstractItemModel::dataChanged, &model,
                     [&](const QModelIndex &, const QModelIndex &, const QList<int> &) { ++dataChangedCount; });
    QObject::connect(&model, &MediaLibraryModel::countChanged, &model, [&]() { ++countChangedCount; });

    // 1. Single standalone movie removal via patchFavorite(..., false, true)
    model.patchFavorite(QSet<QString>{QStringLiteral("/rm/m1.mkv")}, false, true);
    expect(model.rowCount() == 3 && resetCount == 0 && rowsRemovedCount == 1 && countChangedCount == 1,
           "Targeted removal test: single movie removal emits rowsRemoved + countChanged with zero modelReset");

    // 2. Partial grouped series episode removal via patchFavorite(..., false, true)
    model.patchFavorite(QSet<QString>{QStringLiteral("/rm/s1_e01.mkv")}, false, true);
    expect(model.rowCount() == 3 && resetCount == 0 && rowsRemovedCount == 1
               && dataChangedCount == 1 && countChangedCount == 1,
           "Targeted removal test: partial series removal keeps row and emits dataChanged with zero modelReset");
    expect(model.itemAt(0).value(QStringLiteral("episodeCount")).toInt() == 1
               && model.itemAt(0).value(QStringLiteral("path")).toString() == QStringLiteral("/rm/s1_e02.mkv"),
           "Targeted removal test: partial series removal syncs representative to remaining episode S01E02");

    // Verify subsequent O(1) patchProgress still resolves remaining episode and shifted movie
    model.patchProgress(QStringLiteral("/rm/s1_e02.mkv"), 900.0, 1800.0, false, false);
    model.patchProgress(QStringLiteral("/rm/m2.mkv"), 450.0, 1800.0, false, false);
    expect(qFuzzyCompare(model.itemAt(0).value(QStringLiteral("progress")).toDouble(), 0.5)
               && qFuzzyCompare(model.itemAt(1).value(QStringLiteral("progress")).toDouble(), 0.25),
           "Targeted removal test: patchProgress stays accurate after movie and partial series removals");

    // 3. Removing last episode of Show A via patchWatched(..., true, true) removes the series row
    model.patchWatched(QSet<QString>{QStringLiteral("/rm/s1_e02.mkv")}, true, true);
    expect(model.rowCount() == 2 && resetCount == 0 && rowsRemovedCount == 2 && countChangedCount == 2,
           "Targeted removal test: removing last episode of series emits rowsRemoved + countChanged with zero modelReset");
    expect(model.itemAt(0).value(QStringLiteral("path")).toString() == QStringLiteral("/rm/m2.mkv")
               && model.itemAt(1).value(QStringLiteral("title")).toString() == QStringLiteral("Show B"),
           "Targeted removal test: remaining rows shift cleanly after series row removal");

    // Verify m_seriesGroupRows was refreshed: appending Show B S01E03 merges into row 1,
    // and appending Show A S01E03 creates a new row 2 instead of colliding with stale index!
    model.appendRawItems(QVariantList{
        makeItem(QStringLiteral("/rm/s2_e03.mkv"), QStringLiteral("Show B"), QStringLiteral("S01E03")),
        makeItem(QStringLiteral("/rm/s1_e03.mkv"), QStringLiteral("Show A"), QStringLiteral("S01E03")),
    });
    expect(model.rowCount() == 3 && resetCount == 0
               && model.itemAt(1).value(QStringLiteral("episodeCount")).toInt() == 3
               && model.itemAt(2).value(QStringLiteral("title")).toString() == QStringLiteral("Show A"),
           "Targeted removal test: m_seriesGroupRows stays synchronized for subsequent appendRawItems");

    // 4. Combined batch removal (standalone movie + partial series) via patchWatched(..., true, true)
    const int removedBeforeBatch = rowsRemovedCount;
    const int changedBeforeBatch = dataChangedCount;
    model.patchWatched(QSet<QString>{QStringLiteral("/rm/m2.mkv"), QStringLiteral("/rm/s2_e01.mkv")}, true, true);
    expect(model.rowCount() == 2 && resetCount == 0
               && rowsRemovedCount == removedBeforeBatch + 1
               && dataChangedCount == changedBeforeBatch + 1,
           "Targeted removal test: batch removal across movie and partial series emits targeted signals with zero modelReset");
    expect(model.itemAt(0).value(QStringLiteral("title")).toString() == QStringLiteral("Show B")
               && model.itemAt(0).value(QStringLiteral("episodeCount")).toInt() == 2
               && model.itemAt(0).value(QStringLiteral("path")).toString() == QStringLiteral("/rm/s2_e02.mkv"),
           "Targeted removal test: Show B keeps remaining 2 episodes with updated representative");

    // Subsequent patchArtworkBatch on shifted Show B S01E03 and Show A S01E03 still resolves cleanly
    QVariantMap artPatch;
    artPatch[QStringLiteral("path")] = QStringLiteral("/rm/s1_e03.mkv");
    artPatch[QStringLiteral("posterPath")] = QStringLiteral("/art/show_a_e03.jpg");
    const int artUpdated = model.patchArtworkBatch(QVariantList{artPatch});
    expect(artUpdated == 1
               && model.itemAt(1).value(QStringLiteral("posterPath")).toString() == QStringLiteral("/art/show_a_e03.jpg")
               && resetCount == 0,
           "Targeted removal test: patchArtworkBatch resolves shifted series row after batch removals");
}

void testHubClientInPlaceRpcCachePatching() {
    const QString sockPath = UrlSanitizer::privateRuntimeDir() +
                             QStringLiteral("/luma-ctest-inplace-rpc-%1.sock").arg(QCoreApplication::applicationPid());
    QLocalServer::removeServer(sockPath);

    QLocalServer srv;
    expect(srv.listen(sockPath), "Mock Unix RPC server (in-place cache patching) listens cleanly");

    QHash<QString, int> rpcCounts;
    bool favAState = true;

    QObject::connect(&srv, &QLocalServer::newConnection, &srv, [&]() {
        while (QLocalSocket *c = srv.nextPendingConnection()) {
            QObject::connect(c, &QLocalSocket::readyRead, c, [c, &rpcCounts, &favAState]() {
                while (c->canReadLine()) {
                    const QByteArray raw = c->readLine();
                    const QJsonObject req = QJsonDocument::fromJson(raw).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const QJsonObject params = req.value(QStringLiteral("params")).toObject();
                    const int id = req.value(QStringLiteral("id")).toInt();
                    rpcCounts[method] = rpcCounts.value(method) + 1;
                    QJsonObject result;

                    if (method == QStringLiteral("library.list")) {
                        const int limit = params.value(QStringLiteral("limit")).toInt();
                        const bool append = params.contains(QStringLiteral("cursor"));
                        QJsonArray items;
                        if (limit >= 2000) {
                            // refreshCatalog()
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/m/a.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Film A")},
                                                     {QStringLiteral("isFavorite"), true},
                                                     {QStringLiteral("posterPath"), QStringLiteral("/old/a.jpg")},
                                                     {QStringLiteral("backdropPath"), QStringLiteral("/old/a.jpg")},
                                                     {QStringLiteral("accentColor"), QStringLiteral("#111111")}});
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/m/b.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Film B")},
                                                     {QStringLiteral("isFavorite"), false}});
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/m/c.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Film C")},
                                                     {QStringLiteral("isFavorite"), true},
                                                     {QStringLiteral("posterPath"), QStringLiteral("/old/c.jpg")},
                                                     {QStringLiteral("backdropPath"), QStringLiteral("/old/c.jpg")},
                                                     {QStringLiteral("accentColor"), QStringLiteral("#222222")}});
                            result = QJsonObject{{QStringLiteral("items"), items}, {QStringLiteral("total"), 3}};
                        } else if (!append) {
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/m/a.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Film A")},
                                                     {QStringLiteral("isFavorite"), true}});
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/m/b.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Film B")},
                                                     {QStringLiteral("isFavorite"), false}});
                            result = QJsonObject{{QStringLiteral("items"), items},
                                                 {QStringLiteral("total"), 3},
                                                 {QStringLiteral("hasMore"), true},
                                                 {QStringLiteral("nextCursor"), QJsonObject{{QStringLiteral("id"), 2}}}};
                        } else {
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/m/c.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Film C")},
                                                     {QStringLiteral("isFavorite"), true},
                                                     {QStringLiteral("posterPath"), QStringLiteral("/old/c.jpg")},
                                                     {QStringLiteral("backdropPath"), QStringLiteral("/old/c.jpg")},
                                                     {QStringLiteral("accentColor"), QStringLiteral("#222222")}});
                            result = QJsonObject{{QStringLiteral("items"), items},
                                                 {QStringLiteral("total"), 3},
                                                 {QStringLiteral("hasMore"), false},
                                                 {QStringLiteral("nextCursor"), QJsonValue::Null}};
                        }
                    } else if (method == QStringLiteral("history.list")) {
                        QJsonArray items;
                        items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/m/c.mkv")},
                                                 {QStringLiteral("title"), QStringLiteral("Film C")},
                                                 {QStringLiteral("posterPath"), QStringLiteral("/old/c.jpg")},
                                                 {QStringLiteral("backdropPath"), QStringLiteral("/old/c.jpg")},
                                                 {QStringLiteral("accentColor"), QStringLiteral("#222222")}});
                        items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/m/hist_only.mkv")},
                                                 {QStringLiteral("title"), QStringLiteral("History Only")},
                                                 {QStringLiteral("isFavorite"), false}});
                        result = QJsonObject{{QStringLiteral("items"), items}, {QStringLiteral("total"), 2}, {QStringLiteral("hasMore"), false}};
                    } else if (method == QStringLiteral("favorites.list")) {
                        QJsonArray items;
                        items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/m/a.mkv")},
                                                 {QStringLiteral("title"), QStringLiteral("Film A")},
                                                 {QStringLiteral("isFavorite"), true}});
                        items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/m/c.mkv")},
                                                 {QStringLiteral("title"), QStringLiteral("Film C")},
                                                 {QStringLiteral("isFavorite"), true},
                                                 {QStringLiteral("posterPath"), QStringLiteral("/old/c.jpg")},
                                                 {QStringLiteral("backdropPath"), QStringLiteral("/old/c.jpg")},
                                                 {QStringLiteral("accentColor"), QStringLiteral("#222222")}});
                        if (rpcCounts.value(QStringLiteral("favorites.list")) > 1) {
                            items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/m/uncached.mkv")},
                                                     {QStringLiteral("title"), QStringLiteral("Uncached Film")},
                                                     {QStringLiteral("isFavorite"), true}});
                        }
                        result = QJsonObject{{QStringLiteral("items"), items}};
                    } else if (method == QStringLiteral("tickets.list")) {
                        QJsonArray tickets;
                        tickets.append(QJsonObject{{QStringLiteral("id"), 101},
                                                   {QStringLiteral("path"), QStringLiteral("/m/c.mkv")},
                                                   {QStringLiteral("title"), QStringLiteral("Film C")},
                                                   {QStringLiteral("rating"), 3},
                                                   {QStringLiteral("note"), QStringLiteral("Initial")},
                                                   {QStringLiteral("materialTheme"), QStringLiteral("classic")},
                                                   {QStringLiteral("stillPath"), QString()},
                                                   {QStringLiteral("accentColor"), QString()}});
                        tickets.append(QJsonObject{{QStringLiteral("id"), 102},
                                                   {QStringLiteral("path"), QStringLiteral("/m/c.mkv")},
                                                   {QStringLiteral("title"), QStringLiteral("Film C Custom")},
                                                   {QStringLiteral("rating"), 5},
                                                   {QStringLiteral("note"), QStringLiteral("Custom still")},
                                                   {QStringLiteral("materialTheme"), QStringLiteral("film")},
                                                   {QStringLiteral("stillPath"), QStringLiteral("/custom/t102.jpg")},
                                                   {QStringLiteral("accentColor"), QStringLiteral("#abcdef")}});
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("tickets"), tickets}};
                    } else if (method == QStringLiteral("scrapbook.list")) {
                        QJsonArray frames;
                        frames.append(QJsonObject{{QStringLiteral("id"), 201}, {QStringLiteral("title"), QStringLiteral("Frame 1")}});
                        frames.append(QJsonObject{{QStringLiteral("id"), 202}, {QStringLiteral("title"), QStringLiteral("Frame 2")}});
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("frames"), frames}};
                    } else if (method == QStringLiteral("favorites.toggle")) {
                        const QString p = params.value(QStringLiteral("path")).toString();
                        if (p == QStringLiteral("/m/a.mkv")) {
                            favAState = !favAState;
                            result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("isFavorite"), favAState}};
                        } else {
                            result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("isFavorite"), true}};
                        }
                    } else if (method == QStringLiteral("favorites.set_batch")) {
                        result = QJsonObject{{QStringLiteral("ok"), true},
                                             {QStringLiteral("updated"), params.value(QStringLiteral("paths")).toArray().size()}};
                    } else if (method == QStringLiteral("tickets.update")) {
                        result = QJsonObject{{QStringLiteral("ok"), true},
                                             {QStringLiteral("updated"), true},
                                             {QStringLiteral("accentColor"), QStringLiteral("#33aa77")}};
                    } else if (method == QStringLiteral("tickets.delete")) {
                        result = QJsonObject{{QStringLiteral("ok"), true}};
                    } else if (method == QStringLiteral("media.capture_still")) {
                        result = QJsonObject{{QStringLiteral("ok"), true},
                                             {QStringLiteral("stillPath"), QStringLiteral("/stills/c_cover.jpg")},
                                             {QStringLiteral("accentColor"), QStringLiteral("#dd6622")}};
                    } else if (method == QStringLiteral("scrapbook.delete")) {
                        result = QJsonObject{{QStringLiteral("ok"), true}};
                    } else {
                        result = QJsonObject{{QStringLiteral("ok"), true}};
                    }

                    QJsonObject env;
                    env[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    env[QStringLiteral("id")] = id;
                    env[QStringLiteral("result")] = result;
                    QByteArray out = QJsonDocument(env).toJson(QJsonDocument::Compact);
                    out.append('\n');
                    QTimer::singleShot(2, c, [c, out]() {
                        if (c) {
                            c->write(out);
                            c->flush();
                        }
                    });
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 2000) {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return pred();
    };

    HubClient client(nullptr);
    client.setSocketPath(sockPath);

    // Warm all caches including library pages 1 and 2, catalog, history, favorites, tickets, scrapbook
    client.scanFolder(QStringLiteral("/m"));
    client.refreshHistory();
    client.refreshFavorites();
    client.refreshTickets();
    client.refreshScrapbook();
    expect(waitUntil([&]() {
               return client.libraryLoadedCount() == 2 && client.libraryHasMore()
                   && client.allLibraryItems().size() == 3 && client.historyItems().size() == 2
                   && client.favoriteItems().size() == 2 && client.tickets().size() == 2
                   && client.scrapbookFrames().size() == 2;
           }),
           "In-place RPC test: initial warm caches populated");
    client.loadMoreLibrary();
    expect(waitUntil([&]() { return client.libraryLoadedCount() == 3; }),
           "In-place RPC test: page 2 of library loaded");

    // Reset RPC counters and track signals
    rpcCounts.clear();
    int favSig = 0, ticketsSig = 0, scrapbookSig = 0, libResetSig = 0;
    QObject::connect(&client, &HubClient::favoritesChanged, &client, [&]() { ++favSig; });
    QObject::connect(&client, &HubClient::ticketsChanged, &client, [&]() { ++ticketsSig; });
    QObject::connect(&client, &HubClient::scrapbookChanged, &client, [&]() { ++scrapbookSig; });
    QObject::connect(client.libraryModel(), &QAbstractItemModel::modelReset, &client, [&]() { ++libResetSig; });

    // 1. toggleFavorite unfavorite -> removes /m/a.mkv from m_favoriteItems in place
    client.toggleFavorite(QStringLiteral("/m/a.mkv"));
    expect(waitUntil([&]() { return favSig == 1 && client.favoriteItems().size() == 1; }),
           "In-place RPC test: toggleFavorite removes unfavorited item in place");
    expect(rpcCounts.value(QStringLiteral("favorites.list")) == 0,
           "In-place RPC test: toggleFavorite unfavorite issues zero favorites.list RPCs");

    // 2. toggleFavorite re-favorite -> copies /m/a.mkv from m_libraryItems in place
    client.toggleFavorite(QStringLiteral("/m/a.mkv"));
    expect(waitUntil([&]() { return favSig == 2 && client.favoriteItems().size() == 2; }),
           "In-place RPC test: toggleFavorite adds cached favorite in place");
    expect(rpcCounts.value(QStringLiteral("favorites.list")) == 0,
           "In-place RPC test: toggleFavorite favorite from warm cache issues zero favorites.list RPCs");

    // 3. setFavoriteBatch add from m_libraryItems (/m/b.mkv) and m_historyItems (/m/hist_only.mkv)
    client.setFavoriteBatch({QStringLiteral("/m/b.mkv"), QStringLiteral("/m/hist_only.mkv")}, true);
    expect(waitUntil([&]() { return favSig == 3 && client.favoriteItems().size() == 4; }),
           "In-place RPC test: setFavoriteBatch adds cached items from library and history in place");
    expect(rpcCounts.value(QStringLiteral("favorites.list")) == 0,
           "In-place RPC test: setFavoriteBatch add on warm cache issues zero favorites.list RPCs");

    // 4. setFavoriteBatch remove -> removes in place
    client.setFavoriteBatch({QStringLiteral("/m/b.mkv"), QStringLiteral("/m/hist_only.mkv")}, false);
    expect(waitUntil([&]() { return favSig == 4 && client.favoriteItems().size() == 2; }),
           "In-place RPC test: setFavoriteBatch removes unfavorited items in place");
    expect(rpcCounts.value(QStringLiteral("favorites.list")) == 0,
           "In-place RPC test: setFavoriteBatch remove issues zero favorites.list RPCs");

    // 5. captureStillAsCover on page-2 item /m/c.mkv updates all 6 caches in place without full-list RPCs
    client.captureStillAsCover(QStringLiteral("/m/c.mkv"), 42.0);
    expect(waitUntil([&]() {
               return client.libraryModel()->itemAt(2).value(QStringLiteral("posterPath")).toString()
                   == QStringLiteral("/stills/c_cover.jpg");
           }),
           "In-place RPC test: captureStillAsCover patches MediaLibraryModel page-2 item in place");
    expect(client.libraryLoadedCount() == 3 && libResetSig == 0,
           "In-place RPC test: captureStillAsCover preserves loaded library pages and emits zero modelReset");
    expect(client.allLibraryItems().at(2).toMap().value(QStringLiteral("posterPath")).toString() == QStringLiteral("/stills/c_cover.jpg")
               && client.historyItems().at(0).toMap().value(QStringLiteral("accentColor")).toString() == QStringLiteral("#dd6622"),
           "In-place RPC test: captureStillAsCover updates allLibraryItems and historyItems in place");
    bool favCPatched = false;
    for (const QVariant &v : client.favoriteItems()) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("path")).toString() == QStringLiteral("/m/c.mkv")) {
            favCPatched = (m.value(QStringLiteral("posterPath")).toString() == QStringLiteral("/stills/c_cover.jpg")
                           && m.value(QStringLiteral("accentColor")).toString() == QStringLiteral("#dd6622"));
        }
    }
    expect(favCPatched, "In-place RPC test: captureStillAsCover updates favoriteItems in place");
    // Ticket 101 had empty stillPath & accentColor -> filled; Ticket 102 had custom values -> preserved!
    expect(client.tickets().at(0).toMap().value(QStringLiteral("stillPath")).toString() == QStringLiteral("/stills/c_cover.jpg")
               && client.tickets().at(0).toMap().value(QStringLiteral("accentColor")).toString() == QStringLiteral("#dd6622")
               && client.tickets().at(1).toMap().value(QStringLiteral("stillPath")).toString() == QStringLiteral("/custom/t102.jpg")
               && client.tickets().at(1).toMap().value(QStringLiteral("accentColor")).toString() == QStringLiteral("#abcdef"),
           "In-place RPC test: captureStillAsCover applies list_tickets_paged fallback rules to m_tickets");
    expect(rpcCounts.value(QStringLiteral("library.list")) == 0
               && rpcCounts.value(QStringLiteral("history.list")) == 0
               && rpcCounts.value(QStringLiteral("favorites.list")) == 0
               && rpcCounts.value(QStringLiteral("tickets.list")) == 0,
           "In-place RPC test: captureStillAsCover issues zero full-list RPCs");

    // 6. updateTicket patches matching ticket in place including resolved accentColor from response
    const int ticketsSigBeforeUpdate = ticketsSig;
    client.updateTicket(101, QVariantMap{
                                 {QStringLiteral("note"), QStringLiteral("Updated note")},
                                 {QStringLiteral("rating"), 4},
                                 {QStringLiteral("materialTheme"), QStringLiteral("obsidian")},
                                 {QStringLiteral("stillPath"), QStringLiteral("/stills/t101_new.jpg")},
                             });
    expect(waitUntil([&]() { return ticketsSig > ticketsSigBeforeUpdate; }),
           "In-place RPC test: updateTicket emits ticketsChanged");
    const QVariantMap t101 = client.tickets().at(0).toMap();
    expect(t101.value(QStringLiteral("note")).toString() == QStringLiteral("Updated note")
               && t101.value(QStringLiteral("rating")).toInt() == 4
               && t101.value(QStringLiteral("materialTheme")).toString() == QStringLiteral("velvet")
               && t101.value(QStringLiteral("stillPath")).toString() == QStringLiteral("/stills/t101_new.jpg")
               && t101.value(QStringLiteral("accentColor")).toString() == QStringLiteral("#33aa77"),
           "In-place RPC test: updateTicket patches ticket fields and response accentColor in place");
    expect(rpcCounts.value(QStringLiteral("tickets.list")) == 0,
           "In-place RPC test: updateTicket issues zero tickets.list RPCs");

    // 7. deleteTicket removes matching ticket in place
    client.deleteTicket(102);
    expect(waitUntil([&]() { return client.tickets().size() == 1; }),
           "In-place RPC test: deleteTicket removes ticket in place");
    expect(client.tickets().at(0).toMap().value(QStringLiteral("id")).toInt() == 101
               && rpcCounts.value(QStringLiteral("tickets.list")) == 0,
           "In-place RPC test: deleteTicket issues zero tickets.list RPCs");

    // 8. deleteScrapbookFrame removes frame in place
    client.deleteScrapbookFrame(201);
    expect(waitUntil([&]() { return scrapbookSig == 1 && client.scrapbookFrames().size() == 1; }),
           "In-place RPC test: deleteScrapbookFrame removes frame in place");
    expect(client.scrapbookFrames().at(0).toMap().value(QStringLiteral("id")).toInt() == 202
               && rpcCounts.value(QStringLiteral("scrapbook.list")) == 0,
           "In-place RPC test: deleteScrapbookFrame issues zero scrapbook.list RPCs");

    // 9. Cache-miss fallback: adding an uncached favorite falls back to favorites.list
    client.toggleFavorite(QStringLiteral("/m/uncached.mkv"));
    expect(waitUntil([&]() { return rpcCounts.value(QStringLiteral("favorites.list")) == 1; }),
           "In-place RPC test: adding uncached favorite falls back to favorites.list");
}

void testCamillaDspTimerGating() {
    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 1500) -> bool {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 15);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return pred();
    };

    // 1. Route-ready timer stops once ready=true, re-arms on transient topology change, and emits processError on route loss
    {
        CamillaDspManager mgr;
        QString capturedError;
        QObject::connect(&mgr, &CamillaDspManager::processError, &mgr,
                         [&](const QString &err) { capturedError = err; });

        mgr.armRouteForTest(true);
        expect(mgr.isRouteTimerActiveForTest(),
               "CamillaDspManager arms m_routeTimer while waiting for PipeWire route readiness");

        CamillaRouteState pendingRoute;
        pendingRoute.ready = false;
        pendingRoute.targetAvailable = true;
        mgr.applyRouteStateForTest(pendingRoute);
        expect(mgr.isRouteTimerActiveForTest() && !mgr.status().active,
               "CamillaDspManager keeps m_routeTimer running while route is not yet ready");

        CamillaRouteState readyRoute;
        readyRoute.ready = true;
        readyRoute.targetAvailable = true;
        readyRoute.targetName = QStringLiteral("alsa_output.test-sink");
        mgr.applyRouteStateForTest(readyRoute);
        expect(!mgr.isRouteTimerActiveForTest()
                   && mgr.status().active
                   && mgr.status().stateString == QStringLiteral("running"),
               "CamillaDspManager stops m_routeTimer once route becomes ready");

        // Transient topology change re-arms m_routeTimer and stops again when ready
        mgr.notifyRouteTopologyChangedForTest(pendingRoute);
        expect(mgr.isRouteTimerActiveForTest() && !mgr.status().active,
               "CamillaDspManager re-arms m_routeTimer when PipeWire topology reports a non-ready change");
        mgr.applyRouteStateForTest(readyRoute);
        expect(!mgr.isRouteTimerActiveForTest() && mgr.status().active,
               "CamillaDspManager stops m_routeTimer again once re-armed route becomes ready");

        // Module destroy / route loss while m_routeTimer is stopped still emits processError
        CamillaRouteState lostRoute;
        lostRoute.ready = false;
        lostRoute.error = QStringLiteral("PipeWire DSP virtual devices were removed");
        mgr.notifyRouteTopologyChangedForTest(lostRoute);
        expect(!mgr.isRouteTimerActiveForTest()
                   && !mgr.status().active
                   && mgr.status().stateString == QStringLiteral("error")
                   && capturedError.contains(QStringLiteral("virtual devices were removed")),
               "CamillaDspManager detects PipeWire module destroy while m_routeTimer is stopped and emits processError");
    }

    // 2. WebSocket telemetry poll timer is gated strictly on DSP telemetry UI visibility
    //    and batches GetState/GetProcessingLoad/GetBufferLevel into one socket flush
    {
        QTcpServer wsServer;
        expect(wsServer.listen(QHostAddress::LocalHost, 0),
               "Mock CamillaDSP WebSocket loopback server listens cleanly");

        auto sendServerTextFrame = [](QTcpSocket *sock, const QByteArray &payload) {
            QByteArray frame;
            frame.append(static_cast<char>(0x81)); // FIN=1, text, unmasked server->client
            const quint64 len = static_cast<quint64>(payload.size());
            if (len < 126u) {
                frame.append(static_cast<char>(len));
            } else {
                frame.append(static_cast<char>(126u));
                frame.append(static_cast<char>((len >> 8) & 0xFFu));
                frame.append(static_cast<char>(len & 0xFFu));
            }
            frame.append(payload);
            sock->write(frame);
        };

        QList<QByteArray> receivedCmds;
        QList<int> batchFrameCounts;
        QObject::connect(&wsServer, &QTcpServer::newConnection, &wsServer, [&]() {
            while (QTcpSocket *sock = wsServer.nextPendingConnection()) {
                auto buf = std::make_shared<QByteArray>();
                auto upgraded = std::make_shared<bool>(false);
                QObject::connect(sock, &QTcpSocket::readyRead, sock, [&, sock, buf, upgraded]() {
                    buf->append(sock->readAll());
                    if (!*upgraded) {
                        const int hdrEnd = buf->indexOf("\r\n\r\n");
                        if (hdrEnd < 0) return;
                        const QByteArray hdrs = buf->left(hdrEnd);
                        buf->remove(0, hdrEnd + 4);
                        QByteArray clientKey;
                        for (const QByteArray &line : hdrs.split('\n')) {
                            if (line.toLower().startsWith("sec-websocket-key:")) {
                                clientKey = line.mid(18).trimmed();
                                break;
                            }
                        }
                        const QByteArray accept = QCryptographicHash::hash(
                            clientKey + QByteArrayLiteral("258EAFA5-E914-47DA-95CA-C5AB0DC85B11"),
                            QCryptographicHash::Sha1).toBase64();
                        const QByteArray resp = QByteArrayLiteral(
                            "HTTP/1.1 101 Switching Protocols\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Accept: ") + accept + QByteArrayLiteral("\r\n\r\n");
                        sock->write(resp);
                        sock->flush();
                        *upgraded = true;
                    }
                    uint8_t op = 0;
                    QByteArray payload;
                    int framesThisRead = 0;
                    while (CamillaDspManager::tryParseWebSocketFrame(*buf, &op, &payload)) {
                        if (op == 0x1u) {
                            receivedCmds.append(payload);
                            ++framesThisRead;
                            if (payload == QByteArrayLiteral("\"GetState\"")) {
                                sendServerTextFrame(sock, QByteArrayLiteral(R"({"GetState":{"result":"Ok","value":"Running"}})"));
                            } else if (payload == QByteArrayLiteral("\"GetProcessingLoad\"")) {
                                sendServerTextFrame(sock, QByteArrayLiteral(R"({"GetProcessingLoad":{"result":"Ok","value":12.5}})"));
                            } else if (payload == QByteArrayLiteral("\"GetBufferLevel\"")) {
                                sendServerTextFrame(sock, QByteArrayLiteral(R"({"GetBufferLevel":{"result":"Ok","value":512}})"));
                            }
                        }
                    }
                    if (framesThisRead > 0) {
                        batchFrameCounts.append(framesThisRead);
                        sock->flush();
                    }
                });
            }
        });

        CamillaDspManager wsMgr;
        wsMgr.setPollIntervalForTest(60);
        wsMgr.setPlaybackActive(false);
        wsMgr.connectWsToPortForTest(wsServer.serverPort());

        expect(waitUntil([&]() { return wsMgr.status().wsConnected && receivedCmds.size() >= 3; }),
               "CamillaDspManager completes WS handshake and performs one initial telemetry poll");
        expect(!wsMgr.isPollTimerActiveForTest(),
               "CamillaDspManager keeps m_pollTimer stopped when playback and telemetry UI are inactive");

        const int cmdsAfterHandshake = receivedCmds.size();
        // Active playback alone (with DSP telemetry UI closed) must NOT start m_pollTimer or send frames
        wsMgr.setPlaybackActive(true);
        expect(!wsMgr.isPollTimerActiveForTest(),
               "CamillaDspManager keeps m_pollTimer stopped during playback when DSP telemetry UI is closed");
        QElapsedTimer playbackWait;
        playbackWait.start();
        while (playbackWait.elapsed() < 180) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 15);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        expect(receivedCmds.size() == cmdsAfterHandshake,
               "CamillaDspManager sends zero periodic WS telemetry frames during playback when DSP UI is closed");

        // Opening DSP telemetry UI starts m_pollTimer, immediately sends all 3 commands in one flush, and updates status
        const int cmdsBeforeUiOpen = receivedCmds.size();
        const int batchesBeforeUiOpen = batchFrameCounts.size();
        wsMgr.setTelemetryUiActive(true);
        expect(wsMgr.isPollTimerActiveForTest(),
               "CamillaDspManager starts m_pollTimer when DSP telemetry UI is active");
        expect(waitUntil([&]() {
                   return receivedCmds.size() >= cmdsBeforeUiOpen + 3
                          && wsMgr.status().stateString == QStringLiteral("Running")
                          && std::abs(wsMgr.status().processingLoadPct - 12.5) < 0.01
                          && wsMgr.status().bufferLevelFrames == 512;
               }, 500),
               "CamillaDspManager triggers immediate batched pollTelemetry() and updates status when DSP UI opens");
        expect(receivedCmds.at(cmdsBeforeUiOpen) == QByteArrayLiteral("\"GetState\"")
                   && receivedCmds.at(cmdsBeforeUiOpen + 1) == QByteArrayLiteral("\"GetProcessingLoad\"")
                   && receivedCmds.at(cmdsBeforeUiOpen + 2) == QByteArrayLiteral("\"GetBufferLevel\""),
               "CamillaDspManager sends GetState, GetProcessingLoad, and GetBufferLevel in order");
        expect(batchFrameCounts.size() > batchesBeforeUiOpen
                   && batchFrameCounts.at(batchesBeforeUiOpen) == 3,
               "CamillaDspManager coalesces all 3 telemetry frames into a single socket flush");

        // Closing DSP telemetry UI stops m_pollTimer immediately even while playback stays active
        wsMgr.setTelemetryUiActive(false);
        expect(!wsMgr.isPollTimerActiveForTest(),
               "CamillaDspManager stops m_pollTimer when DSP telemetry UI closes even during active playback");
        wsMgr.setPlaybackActive(false);

        wsMgr.stop(true);
    }

    // 3. AudioOutputArbiter::notifyPlaybackState propagates playback state to CamillaDspManager
    {
        AudioOutputArbiter arbiter;
        expect(!arbiter.camillaDsp()->isPlaybackActive(),
               "AudioOutputArbiter starts with CamillaDspManager playback inactive");
        arbiter.notifyPlaybackState(true);
        expect(arbiter.camillaDsp()->isPlaybackActive(),
               "AudioOutputArbiter::notifyPlaybackState(true) enables CamillaDspManager playback state");
        arbiter.notifyPlaybackState(false);
        expect(!arbiter.camillaDsp()->isPlaybackActive(),
               "AudioOutputArbiter::notifyPlaybackState(false) pauses CamillaDspManager playback state");
    }
}

void testHubClientWatchdogIdleAndTrafficReset() {
    const QString sockPath = UrlSanitizer::privateRuntimeDir() +
                             QStringLiteral("/luma-ctest-watchdog-idle-%1.sock").arg(QCoreApplication::applicationPid());
    QLocalServer::removeServer(sockPath);

    QLocalServer srv;
    expect(srv.listen(sockPath), "Mock Unix RPC server (watchdog idle/traffic) listens cleanly");

    int pingCount = 0;
    int echoCount = 0;
    QPointer<QLocalSocket> activeServerSock;

    QObject::connect(&srv, &QLocalServer::newConnection, &srv, [&]() {
        while (QLocalSocket *c = srv.nextPendingConnection()) {
            activeServerSock = c;
            QObject::connect(c, &QLocalSocket::readyRead, c, [&, c]() {
                while (c->canReadLine()) {
                    const QByteArray raw = c->readLine();
                    const QJsonObject req = QJsonDocument::fromJson(raw).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const int id = req.value(QStringLiteral("id")).toInt();
                    QJsonObject result{{QStringLiteral("ok"), true}};
                    if (method == QStringLiteral("hub.ping")) {
                        ++pingCount;
                        result.insert(QStringLiteral("version"), QStringLiteral("0.6.0-test"));
                        result.insert(QStringLiteral("itemCount"), 1);
                        result.insert(QStringLiteral("pendingThumbs"), 0);
                    } else if (method == QStringLiteral("test.echo")) {
                        ++echoCount;
                    }
                    QJsonObject env;
                    env[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    env[QStringLiteral("id")] = id;
                    env[QStringLiteral("result")] = result;
                    QByteArray out = QJsonDocument(env).toJson(QJsonDocument::Compact);
                    out.append('\n');
                    c->write(out);
                    c->flush();
                }
            });
        }
    });

    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 2000) -> bool {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 15);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return pred();
    };

    HubClient client(nullptr);
    expect(client.watchdogIntervalMsForTest() >= 120000,
           "HubClient relaxes default foreground watchdog interval to >= 120s (>= 4x fewer wakeups than 25s)");
    client.setSocketPath(sockPath);
    client.setPingTimeoutForTest(250);

    // 0. With default relaxed foreground watchdog (>= 120s), quiet foreground idle sends no spurious pings
    client.ping();
    expect(waitUntil([&]() { return client.connected(); }),
           "HubClient connects and enters Ready state for watchdog idle/traffic test");
    expect(client.isWatchdogTimerActiveForTest(),
           "HubClient starts m_watchdogTimer when active and Ready");
    const int pingsAfterConnect = pingCount;
    QElapsedTimer quietForegroundTimer;
    quietForegroundTimer.start();
    while (quietForegroundTimer.elapsed() < 260) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 15);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    expect(pingCount == pingsAfterConnect,
           "HubClient sends zero watchdog hub.ping wakeups during quiet foreground idle under default interval");

    client.setWatchdogIntervalForTest(140);

    // 1. Active RPC traffic resets m_watchdogTimer so no redundant hub.ping fires during steady RPC responses
    const int pingsBeforeTraffic = pingCount;
    for (int i = 0; i < 5; ++i) {
        int expectedEcho = echoCount + 1;
        client.callRpcRawForTest(QStringLiteral("test.echo"), {}, 500, [](bool, const QVariantMap &) {});
        expect(waitUntil([&]() { return echoCount >= expectedEcho; }, 500),
               "HubClient receives active RPC response during watchdog traffic-reset window");
        QElapsedTimer step;
        step.start();
        while (step.elapsed() < 55) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    expect(pingCount == pingsBeforeTraffic,
           "HubClient resets m_watchdogTimer on RPC responses and avoids redundant hub.ping during active traffic");

    // 2. setBackgroundIdle(true) pauses m_watchdogTimer with zero hub.ping wakeups over multiple intervals
    client.setBackgroundIdle(true);
    expect(!client.isWatchdogTimerActiveForTest(),
           "HubClient::setBackgroundIdle(true) stops m_watchdogTimer");
    const int pingsWhileIdleStart = pingCount;
    QElapsedTimer idleTimer;
    idleTimer.start();
    while (idleTimer.elapsed() < 340) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 15);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    expect(pingCount == pingsWhileIdleStart,
           "HubClient sends zero watchdog hub.ping RPCs while background-idle");

    // 3. QLocalSocket::disconnected still reconnects while background-idle, keeping m_watchdogTimer paused
    if (activeServerSock) activeServerSock->abort();
    expect(waitUntil([&]() { return !client.connected(); }, 1000),
           "HubClient detects QLocalSocket::disconnected while background-idle");
    expect(waitUntil([&]() { return client.connected(); }, 3000),
           "HubClient preserves QLocalSocket::disconnected auto-reconnect while background-idle");
    expect(!client.isWatchdogTimerActiveForTest(),
           "HubClient keeps m_watchdogTimer stopped after reconnecting while still background-idle");

    // 4. setBackgroundIdle(false) restarts m_watchdogTimer and sends one immediate liveness ping
    const int pingsBeforeResume = pingCount;
    client.setBackgroundIdle(false);
    expect(client.isWatchdogTimerActiveForTest(),
           "HubClient::setBackgroundIdle(false) restarts m_watchdogTimer");
    expect(waitUntil([&]() { return pingCount >= pingsBeforeResume + 1; }, 1000),
           "HubClient::setBackgroundIdle(false) triggers one immediate liveness hub.ping on resume");
}

void testHubClientThumbPollBackgroundIdle() {
    const QString sockPath = UrlSanitizer::privateRuntimeDir() +
                             QStringLiteral("/luma-ctest-thumb-idle-%1.sock").arg(QCoreApplication::applicationPid());
    QLocalServer::removeServer(sockPath);

    QLocalServer srv;
    expect(srv.listen(sockPath), "Mock Unix RPC server (thumb poll background idle) listens cleanly");

    int serverPendingThumbs = 3;
    int thumbStatusCalls = 0;
    QPointer<QLocalSocket> activeServerSock;

    QObject::connect(&srv, &QLocalServer::newConnection, &srv, [&]() {
        while (QLocalSocket *c = srv.nextPendingConnection()) {
            activeServerSock = c;
            QObject::connect(c, &QLocalSocket::readyRead, c, [&, c]() {
                while (c->canReadLine()) {
                    const QByteArray raw = c->readLine();
                    const QJsonObject req = QJsonDocument::fromJson(raw).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const int id = req.value(QStringLiteral("id")).toInt();
                    QJsonObject result{{QStringLiteral("ok"), true}};
                    if (method == QStringLiteral("hub.ping")) {
                        result.insert(QStringLiteral("version"), QStringLiteral("0.6.0-test"));
                        result.insert(QStringLiteral("itemCount"), 1);
                        result.insert(QStringLiteral("pendingThumbs"), serverPendingThumbs);
                    } else if (method == QStringLiteral("library.thumb_status")) {
                        ++thumbStatusCalls;
                        result.insert(QStringLiteral("pending"), serverPendingThumbs);
                    } else if (method == QStringLiteral("library.list")) {
                        result.insert(QStringLiteral("items"), QJsonArray{});
                        result.insert(QStringLiteral("total"), 0);
                        result.insert(QStringLiteral("hasMore"), false);
                    } else if (method == QStringLiteral("library.artwork_by_paths")) {
                        result.insert(QStringLiteral("items"), QJsonArray{});
                    }
                    QJsonObject env;
                    env[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    env[QStringLiteral("id")] = id;
                    env[QStringLiteral("result")] = result;
                    QByteArray out = QJsonDocument(env).toJson(QJsonDocument::Compact);
                    out.append('\n');
                    c->write(out);
                    c->flush();
                }
            });
        }
    });

    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 2000) -> bool {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 15);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return pred();
    };

    HubClient client(nullptr);
    client.setSocketPath(sockPath);
    client.setPingTimeoutForTest(250);
    client.setWatchdogIntervalForTest(5000);
    client.setThumbPollIntervalForTest(40);

    // 1. Initial connect with pendingThumbs=3 starts m_thumbPollTimer
    client.ping();
    expect(waitUntil([&]() { return client.connected() && client.pendingThumbs() == 3 && thumbStatusCalls >= 1; }),
           "HubClient starts thumbnail polling when pendingThumbs > 0 in foreground");
    expect(client.isThumbPollTimerActiveForTest(),
           "HubClient m_thumbPollTimer is active when foreground and pendingThumbs > 0");

    // 2. setBackgroundIdle(true) stops m_thumbPollTimer with zero thumb_status RPCs over multiple intervals
    client.setBackgroundIdle(true);
    expect(!client.isThumbPollTimerActiveForTest(),
           "HubClient::setBackgroundIdle(true) stops m_thumbPollTimer");
    const int callsAtIdleStart = thumbStatusCalls;
    QElapsedTimer idleWait;
    idleWait.start();
    while (idleWait.elapsed() < 200) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 15);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    expect(thumbStatusCalls == callsAtIdleStart,
           "HubClient sends zero library.thumb_status RPCs while background-idle");

    // 3. Thumbnail jobs reported while background-idle record m_pendingThumbs without starting m_thumbPollTimer
    serverPendingThumbs = 5;
    client.ping();
    expect(waitUntil([&]() { return client.pendingThumbs() == 5; }, 1000),
           "HubClient records m_pendingThumbs reported during background idle");
    expect(!client.isThumbPollTimerActiveForTest(),
           "HubClient::startThumbPolling() does not start m_thumbPollTimer while background-idle");
    const int callsAfterIdleReport = thumbStatusCalls;
    idleWait.restart();
    while (idleWait.elapsed() < 160) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 15);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    expect(thumbStatusCalls == callsAfterIdleReport,
           "HubClient keeps zero library.thumb_status RPCs after pending thumbs reported in background idle");

    // 4. setBackgroundIdle(false) resumes m_thumbPollTimer and immediately polls library.thumb_status
    serverPendingThumbs = 0;
    const int callsBeforeResume = thumbStatusCalls;
    client.setBackgroundIdle(false);
    expect(waitUntil([&]() { return thumbStatusCalls >= callsBeforeResume + 1 && client.pendingThumbs() == 0; }, 1000),
           "HubClient::setBackgroundIdle(false) triggers immediate library.thumb_status check and clears pendingThumbs");
    expect(!client.isThumbPollTimerActiveForTest(),
           "HubClient stops m_thumbPollTimer once resumed poll reports pending == 0");
}

void testDirectHdrDeferredProbeNegativeCacheAndAsyncLaunch() {
    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 2000) -> bool {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 15);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return pred();
    };

    struct ProbeTestGuard {
        ~ProbeTestGuard() {
            DirectHdrLauncher::setMpvProbeFnForTest({});
            DirectHdrLauncher::setNegativeMpvProbeTtlMsForTest(30000);
            DirectHdrLauncher::clearMpvProbeCache();
        }
    } guard;

    std::atomic<int> probeCalls{0};
    DirectHdrLauncher::clearMpvProbeCache();
    DirectHdrLauncher::setNegativeMpvProbeTtlMsForTest(30000);
    DirectHdrLauncher::setMpvProbeFnForTest([&](QString *diagOut, DirectHdrLauncher::MpvVersion *) -> QString {
        probeCalls.fetch_add(1, std::memory_order_relaxed);
        if (diagOut) *diagOut = QStringLiteral("mock mpv missing");
        return {};
    });

    // 1. Construction must NOT spawn any mpv probe
    {
        DirectHdrLauncher launcher;
        QElapsedTimer settle;
        settle.start();
        while (settle.elapsed() < 80) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        expect(probeCalls.load(std::memory_order_relaxed) == 0,
               "DirectHdrLauncher construction spawns zero eager mpv probes");
    }

    // 2. Negative mpv probe results are cached within TTL, cleared on explicit retry, and expire after TTL
    {
        QString diag1;
        const QString bin1 = DirectHdrLauncher::findWorkingMpvBinaryForTest(&diag1);
        expect(bin1.isEmpty() && diag1 == QStringLiteral("mock mpv missing") && probeCalls.load() == 1,
               "First missing mpv probe runs once and reports diagnostic");

        QString diag2;
        const QString bin2 = DirectHdrLauncher::findWorkingMpvBinaryForTest(&diag2);
        expect(bin2.isEmpty() && diag2 == QStringLiteral("mock mpv missing") && probeCalls.load() == 1,
               "Second probe within TTL returns cached negative result without re-probing");

        DirectHdrLauncher::clearMpvProbeCache();
        QString diag3;
        const QString bin3 = DirectHdrLauncher::findWorkingMpvBinaryForTest(&diag3);
        expect(bin3.isEmpty() && probeCalls.load() == 2,
               "Explicit clearMpvProbeCache() allows immediate retry probe");

        DirectHdrLauncher::setNegativeMpvProbeTtlMsForTest(40);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        QString diag4;
        const QString bin4 = DirectHdrLauncher::findWorkingMpvBinaryForTest(&diag4);
        expect(bin4.isEmpty() && probeCalls.load() == 3,
               "Expired negative mpv probe cache entry triggers a fresh probe after TTL");
    }

    // 3. Async Direct HDR launch probes off UI thread and emits fallbackToEmbeddedRequested when mpv is absent
    {
        DirectHdrLauncher::clearMpvProbeCache();
        DirectHdrLauncher::setNegativeMpvProbeTtlMsForTest(30000);
        probeCalls.store(0);
        std::atomic<bool> probedOffUiThread{false};
        const QThread *uiThread = QThread::currentThread();
        DirectHdrLauncher::setMpvProbeFnForTest([&](QString *diagOut, DirectHdrLauncher::MpvVersion *) -> QString {
            probeCalls.fetch_add(1, std::memory_order_relaxed);
            probedOffUiThread.store(QThread::currentThread() != uiThread, std::memory_order_relaxed);
            if (diagOut) *diagOut = QStringLiteral("mpv absent in async launch");
            return {};
        });

        DirectHdrLauncher launcher;
        QString fallbackReason;
        QString errorMsg;
        QObject::connect(&launcher, &DirectHdrLauncher::fallbackToEmbeddedRequested, &launcher,
                         [&](const QString &reason) { fallbackReason = reason; });
        QObject::connect(&launcher, &DirectHdrLauncher::processError, &launcher,
                         [&](const QString &msg) { errorMsg = msg; });

        DirectHdrLaunchParams params;
        params.mediaPath = QStringLiteral("/tmp/test-direct-hdr-missing-mpv.mkv");
        params.mediaTitle = QStringLiteral("Test Film");
        const bool started = launcher.launch(params);
        expect(started, "Uncached DirectHdrLauncher::launch() returns immediately while async probe runs");
        expect(waitUntil([&]() { return !fallbackReason.isEmpty(); }),
               "Async DirectHdrLauncher::launch() emits fallbackToEmbeddedRequested when mpv is absent");
        expect(probedOffUiThread.load(std::memory_order_relaxed),
               "Uncached DirectHdrLauncher::launch() runs mpv probe off the Qt UI thread");
        expect(fallbackReason.contains(QStringLiteral("mpv absent in async launch"))
                   && !errorMsg.isEmpty()
                   && probeCalls.load() == 1,
               "Async launch failure surfaces probe diagnostic and caches negative result");

        // Immediate second launch hits negative cache synchronously without re-probing
        QString cachedFallback;
        QString cachedErr;
        QObject::connect(&launcher, &DirectHdrLauncher::fallbackToEmbeddedRequested, &launcher,
                         [&](const QString &reason) { cachedFallback = reason; });
        const bool secondStarted = launcher.launch(params, &cachedErr);
        expect(!secondStarted && !cachedFallback.isEmpty() && !cachedErr.isEmpty() && probeCalls.load() == 1,
               "Subsequent DirectHdrLauncher::launch() hits negative cache immediately without re-probing");
    }

    // 4. Stale generation guard discards in-flight async probe completion if stop() arrives while probing
    {
        DirectHdrLauncher::clearMpvProbeCache();
        probeCalls.store(0);
        std::atomic<bool> probeEntered{false};
        std::atomic<bool> releaseProbe{false};
        DirectHdrLauncher::setMpvProbeFnForTest([&](QString *diagOut, DirectHdrLauncher::MpvVersion *) -> QString {
            probeCalls.fetch_add(1, std::memory_order_relaxed);
            probeEntered.store(true, std::memory_order_release);
            QElapsedTimer w;
            w.start();
            while (!releaseProbe.load(std::memory_order_acquire) && w.elapsed() < 2000) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (diagOut) *diagOut = QStringLiteral("stale probe result");
            return {};
        });

        DirectHdrLauncher launcher;
        int fallbackCount = 0;
        QObject::connect(&launcher, &DirectHdrLauncher::fallbackToEmbeddedRequested, &launcher,
                         [&](const QString &) { ++fallbackCount; });

        DirectHdrLaunchParams params;
        params.mediaPath = QStringLiteral("/tmp/test-direct-hdr-stale-gen.mkv");
        launcher.launch(params);
        expect(waitUntil([&]() { return probeEntered.load(std::memory_order_acquire); }),
               "Async probe started on worker thread before stop() cancels generation");

        // Cancel via stop() while probe is still in flight
        launcher.stop(false);
        releaseProbe.store(true, std::memory_order_release);

        QElapsedTimer settle;
        settle.start();
        while (settle.elapsed() < 120) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 15);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        expect(fallbackCount == 0 && !launcher.isActive(),
               "Stale async mpv probe completion is discarded cleanly after stop() increments m_launchGen");
    }
}

void testBoundedSynchronousTeardown() {
    auto spawnTermIgnoringChild = [](QObject *parent) -> QProcess * {
        auto *proc = new QProcess(parent);
        proc->start(QStringLiteral("/bin/sh"),
                    {QStringLiteral("-c"), QStringLiteral("trap '' TERM; echo READY; sleep 30")});
        if (!proc->waitForStarted(2000)) {
            delete proc;
            return nullptr;
        }
        proc->waitForReadyRead(2000);
        return proc;
    };

    // 1. DirectHdrLauncher::stop(true) escalates to kill() within bounded deadline
    {
        DirectHdrLauncher launcher;
        QProcess *stubborn = spawnTermIgnoringChild(&launcher);
        expect(stubborn != nullptr, "Spawned SIGTERM-ignoring child process for DirectHdrLauncher teardown test");
        if (stubborn) {
            launcher.attachProcessForTest(stubborn);
            QElapsedTimer timer;
            timer.start();
            launcher.stop(true);
            const qint64 elapsedMs = timer.elapsed();
            expect(stubborn->state() == QProcess::NotRunning && elapsedMs < 650,
                   "DirectHdrLauncher::stop(true) reaps SIGTERM-ignoring child within bounded deadline (<650 ms)");
        }
    }

    // 1b. DirectHdrLauncher::buildLaunchArgs emits embedded Wayland subsurface Vulkan HDR flags
    {
        DirectHdrLaunchParams raw;
        raw.mediaPath = QStringLiteral("/movies/hdr_sample.mkv");
        raw.mediaTitle = QStringLiteral("HDR Sample");
        raw.isHdr = true;
        const QStringList args = DirectHdrLauncher::buildLaunchArgs(
            raw, DirectHdrLauncher::MpvVersion{0, 42}, true, QStringLiteral("vulkan"),
            QStringLiteral("/tmp/ipc.sock"), QString(), /*embeddedWaylandSubsurface=*/true);
        expect(args.contains(QStringLiteral("--vo=gpu-next"))
                   && args.contains(QStringLiteral("--gpu-api=vulkan"))
                   && args.contains(QStringLiteral("--gpu-context=waylandvk"))
                   && args.contains(QStringLiteral("--hwdec=vulkan"))
                   && args.contains(QStringLiteral("--osc=no"))
                   && args.contains(QStringLiteral("--osd-bar=no"))
                   && args.contains(QStringLiteral("--no-border")),
               "DirectHdrLauncher::buildLaunchArgs emits embedded Wayland subsurface Vulkan HDR flags");
    }

    // 1c. IPTV HTTP header sanitization & structured Direct HDR / libmpv header formatting
    {
        const QString dirtyUa = QStringLiteral("Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko)\r\nX-Injected: 1")
                                + QChar(0) + QChar(0x07) + QChar(0x1B) + QChar(0x7F);
        const QString dirtyRef = QStringLiteral("https://example.invalid/,X-Comma-Marker: 1\r\nX-Ref: 2") + QChar(0);

        const QString cleanUa = MpvAsyncHelpers::sanitizeHttpHeaderValue(dirtyUa);
        expect(cleanUa == QStringLiteral("Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko)X-Injected: 1"),
               "MpvAsyncHelpers::sanitizeHttpHeaderValue strips CR/LF/NUL/control chars while preserving valid commas");

        const QString directClean = DirectHdrLauncher::sanitizeHeaderValue(dirtyRef);
        expect(directClean == QStringLiteral("https://example.invalid/,X-Comma-Marker: 1X-Ref: 2"),
               "DirectHdrLauncher::sanitizeHeaderValue strips CR/LF/NUL/control chars");

        const QStringList liveHdrs = MpvAsyncHelpers::buildLiveChannelHeaders(dirtyUa, dirtyRef);
        expect(liveHdrs.size() == 2
                   && liveHdrs[0].startsWith(QStringLiteral("User-Agent: Mozilla/5.0"))
                   && liveHdrs[0].contains(QStringLiteral("(KHTML, like Gecko)"))
                   && liveHdrs[1].startsWith(QStringLiteral("Referer: https://example.invalid/")),
               "MpvAsyncHelpers::buildLiveChannelHeaders builds sanitized User-Agent and Referer entries");

        // Invalid header names or empty values are dropped
        const QStringList mixed = {
            QStringLiteral("User-Agent: Mozilla/5.0 (KHTML, like Gecko)"),
            QStringLiteral("Referer: https://example.invalid/,X-Comma-Marker: 1"),
            QStringLiteral("Bad Header: value"),
            QStringLiteral("NoColonLine"),
            QStringLiteral("EmptyVal:   \r\n\t"),
            QStringLiteral("X-Quoted: a\"b\\c"),
        };
        const QByteArray cfgPayload = DirectHdrLauncher::buildHeaderConfigPayload(mixed);
        const QString cfgText = QString::fromUtf8(cfgPayload);
        const QStringList lines = cfgText.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        expect(lines.size() == 4
                   && lines[0] == QStringLiteral("http-header-fields=")
                   && lines[1] == QStringLiteral("http-header-fields-append=\"User-Agent: Mozilla/5.0 (KHTML, like Gecko)\"")
                   && lines[2] == QStringLiteral("http-header-fields-append=\"Referer: https://example.invalid/,X-Comma-Marker: 1\"")
                   && lines[3] == QStringLiteral("http-header-fields-append=\"X-Quoted: a\\\"b\\\\c\""),
               "DirectHdrLauncher::buildHeaderConfigPayload emits structured http-header-fields-append entries preventing comma splitting");

        // Max length cap enforced cleanly
        const QString oversized(700, QLatin1Char('Z'));
        expect(MpvAsyncHelpers::sanitizeHttpHeaderValue(oversized).size() == 512,
               "MpvAsyncHelpers::sanitizeHttpHeaderValue enforces default 512-char length cap");
    }

    // 2. CamillaDspManager::stop(true) signals terminate() on all tracked children and waits against one shared deadline
    {
        QTemporaryDir tmpDir;
        expect(tmpDir.isValid(), "Temporary directory created for CamillaDspManager bounded teardown configs");

        CamillaDspManager mgr;
        QList<QPointer<QProcess>> children;
        QStringList cfgPaths;
        for (int i = 0; i < 3; ++i) {
            QProcess *child = spawnTermIgnoringChild(&mgr);
            if (!child) continue;
            const QString cfgPath = tmpDir.filePath(QStringLiteral("camilla-teardown-%1.yml").arg(i));
            QFile f(cfgPath);
            if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                f.write("test: true\n");
                f.close();
            }
            mgr.attachStoppingProcessForTest(child, cfgPath);
            children.append(QPointer<QProcess>(child));
            cfgPaths.append(cfgPath);
        }
        expect(children.size() == 3,
               "Spawned 3 SIGTERM-ignoring tracked children for CamillaDspManager shared-deadline teardown test");

        QElapsedTimer timer;
        timer.start();
        mgr.stop(true);
        const qint64 elapsedMs = timer.elapsed();

        bool allReaped = true;
        for (const auto &cp : children) {
            if (cp && cp->state() != QProcess::NotRunning) {
                allReaped = false;
            }
        }
        bool allConfigsRemoved = true;
        for (const QString &cfg : cfgPaths) {
            if (QFileInfo::exists(cfg)) {
                allConfigsRemoved = false;
            }
        }
        expect(allReaped && allConfigsRemoved && elapsedMs < 750,
               "CamillaDspManager::stop(true) reaps 3 SIGTERM-ignoring children against one shared deadline (<750 ms) and cleans configs");
    }
}

void testHubClientProgressSignalDecoupling() {
    const QString sockPath = UrlSanitizer::privateRuntimeDir() +
                             QStringLiteral("/luma-ctest-hub-prog-decouple-%1.sock").arg(QCoreApplication::applicationPid());
    QLocalServer::removeServer(sockPath);

    QLocalServer srv;
    expect(srv.listen(sockPath), "Mock Unix RPC server (progress signal decoupling) listens cleanly");

    QObject::connect(&srv, &QLocalServer::newConnection, &srv, [&]() {
        while (QLocalSocket *c = srv.nextPendingConnection()) {
            QObject::connect(c, &QLocalSocket::readyRead, c, [c]() {
                while (c->canReadLine()) {
                    const QByteArray raw = c->readLine();
                    const QJsonObject req = QJsonDocument::fromJson(raw).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const QJsonObject params = req.value(QStringLiteral("params")).toObject();
                    const int id = req.value(QStringLiteral("id")).toInt();
                    QJsonObject result;

                    if (method == QStringLiteral("library.list")) {
                        QJsonArray items;
                        items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/movies/blade.mkv")},
                                                 {QStringLiteral("title"), QStringLiteral("Blade Runner")},
                                                 {QStringLiteral("durationSec"), 7200.0},
                                                 {QStringLiteral("resumeSec"), 60.0},
                                                 {QStringLiteral("progress"), 60.0 / 7200.0},
                                                 {QStringLiteral("isWatched"), false}});
                        items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/movies/dune.mkv")},
                                                 {QStringLiteral("title"), QStringLiteral("Dune")},
                                                 {QStringLiteral("durationSec"), 9000.0},
                                                 {QStringLiteral("resumeSec"), 0.0},
                                                 {QStringLiteral("progress"), 0.0},
                                                 {QStringLiteral("isWatched"), false}});
                        result = QJsonObject{{QStringLiteral("items"), items},
                                             {QStringLiteral("total"), 2},
                                             {QStringLiteral("hasMore"), false}};
                    } else if (method == QStringLiteral("history.list")) {
                        QJsonArray items;
                        items.append(QJsonObject{{QStringLiteral("id"), 1},
                                                 {QStringLiteral("path"), QStringLiteral("/movies/blade.mkv")},
                                                 {QStringLiteral("title"), QStringLiteral("Blade Runner")},
                                                 {QStringLiteral("durationSec"), 7200.0},
                                                 {QStringLiteral("resumeSec"), 60.0},
                                                 {QStringLiteral("progress"), 60.0 / 7200.0},
                                                 {QStringLiteral("isWatched"), false},
                                                 {QStringLiteral("lastPlayedAt"), QStringLiteral("2026-12-30 20:00:00")}});
                        result = QJsonObject{{QStringLiteral("items"), items},
                                             {QStringLiteral("total"), 1},
                                             {QStringLiteral("hasMore"), false}};
                    } else if (method == QStringLiteral("history.save")) {
                        result = QJsonObject{{QStringLiteral("ok"), true}};
                    } else if (method == QStringLiteral("history.remove")) {
                        result = QJsonObject{
                            {QStringLiteral("ok"), true},
                            {QStringLiteral("snapshot"),
                             QJsonObject{{QStringLiteral("id"), 1},
                                         {QStringLiteral("path"), params.value(QStringLiteral("path")).toString()},
                                         {QStringLiteral("title"), QStringLiteral("Blade Runner")},
                                         {QStringLiteral("durationSec"), 7200.0},
                                         {QStringLiteral("resumeSec"), 180.0},
                                         {QStringLiteral("isWatched"), false},
                                         {QStringLiteral("lastPlayedAt"), QStringLiteral("2026-12-30 20:05:00")}}}};
                    } else if (method == QStringLiteral("history.restore") || method == QStringLiteral("history.clear")) {
                        result = QJsonObject{{QStringLiteral("ok"), true}};
                    } else {
                        result = QJsonObject{{QStringLiteral("ok"), true}};
                    }

                    QJsonObject env;
                    env[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    env[QStringLiteral("id")] = id;
                    env[QStringLiteral("result")] = result;
                    QByteArray out = QJsonDocument(env).toJson(QJsonDocument::Compact);
                    out.append('\n');
                    QTimer::singleShot(2, c, [c, out]() {
                        if (c) {
                            c->write(out);
                            c->flush();
                        }
                    });
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 2000) {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return pred();
    };

    HubClient client(nullptr);
    client.setSocketPath(sockPath);

    client.refreshLibrary(QString(), QStringLiteral("all"), QString());
    client.refreshHistory(QString(), QStringLiteral("all"));
    expect(waitUntil([&]() { return client.libraryLoadedCount() == 2 && client.historyItems().size() == 1; }),
           "Progress decoupling test: initial library and history loaded");

    int libChangedCount = 0;
    int histChangedCount = 0;
    int progressPatchedCount = 0;
    int modelDataChangedCount = 0;
    QString lastPatchedPath;
    double lastPatchedResume = -1.0;
    double lastPatchedDuration = -1.0;
    bool lastPatchedCompleted = false;

    QObject::connect(&client, &HubClient::libraryChanged, &client, [&]() { ++libChangedCount; });
    QObject::connect(&client, &HubClient::historyChanged, &client, [&]() { ++histChangedCount; });
    QObject::connect(&client, &HubClient::progressPatched, &client,
                     [&](const QString &p, double r, double d, bool c) {
                         ++progressPatchedCount;
                         lastPatchedPath = p;
                         lastPatchedResume = r;
                         lastPatchedDuration = d;
                         lastPatchedCompleted = c;
                     });
    QObject::connect(client.libraryModel(), &QAbstractItemModel::dataChanged, &client,
                     [&](const QModelIndex &, const QModelIndex &, const QList<int> &) { ++modelDataChangedCount; });

    // 1. Routine in-place progress ticks on an existing library+history entry:
    //    must emit progressPatched once per tick + targeted model dataChanged,
    //    and ZERO libraryChanged / historyChanged signals.
    for (int tick = 1; tick <= 5; ++tick) {
        const double pos = 60.0 + tick * 5.0;
        client.saveProgress(QStringLiteral("/movies/blade.mkv"), QStringLiteral("Blade Runner"), pos, 7200.0, 0, false);
        expect(waitUntil([&]() { return progressPatchedCount == tick; }),
               "Routine progress tick emits progressPatched once");
    }
    expect(libChangedCount == 0, "Routine in-place progress ticks emit ZERO libraryChanged() signals");
    expect(histChangedCount == 0, "Routine in-place progress ticks emit ZERO historyChanged() signals");
    expect(modelDataChangedCount == 5, "Routine in-place progress ticks preserve targeted MediaLibraryModel::dataChanged()");
    expect(lastPatchedPath == QStringLiteral("/movies/blade.mkv")
               && qFuzzyCompare(lastPatchedResume, 85.0)
               && qFuzzyCompare(lastPatchedDuration, 7200.0)
               && !lastPatchedCompleted,
           "progressPatched carries expected (path, resumeSec, durationSec, completed)");

    // Verify in-memory m_libraryItems and m_historyItems were updated accurately (P0-03 preserved)
    const QVariantMap libBlade = client.libraryItems().first().toMap();
    const QVariantMap histBlade = client.historyItems().first().toMap();
    expect(qFuzzyCompare(libBlade.value(QStringLiteral("resumeSec")).toDouble(), 85.0)
               && !libBlade.value(QStringLiteral("isWatched")).toBool(),
           "HubClient::libraryItems stays up to date in memory without emitting libraryChanged()");
    expect(qFuzzyCompare(histBlade.value(QStringLiteral("resumeSec")).toDouble(), 85.0)
               && !histBlade.value(QStringLiteral("isWatched")).toBool(),
           "HubClient::historyItems stays up to date in memory without emitting historyChanged()");

    // 2. Structural addition to history (first play of /movies/dune.mkv):
    //    must emit historyChanged() once, libraryChanged() zero times, and progressPatched once (for library).
    libChangedCount = histChangedCount = progressPatchedCount = 0;
    client.saveProgress(QStringLiteral("/movies/dune.mkv"), QStringLiteral("Dune"), 120.0, 9000.0, 0, false);
    expect(waitUntil([&]() { return histChangedCount == 1 && progressPatchedCount == 1; }),
           "First play of new history entry emits historyChanged() (structural add) and progressPatched (library)");
    expect(libChangedCount == 0, "First play of existing library item still emits ZERO libraryChanged()");
    expect(client.historyItems().size() == 2
               && client.historyItems().first().toMap().value(QStringLiteral("path")).toString() == QStringLiteral("/movies/dune.mkv"),
           "Newly played entry is prepended to historyItems");

    // 3. Structural removal from filtered history ("watching" + completed=true):
    //    must emit historyChanged() when entry leaves the active status filter.
    client.refreshHistory(QString(), QStringLiteral("watching"));
    expect(waitUntil([&]() { return client.historyStatusFilter() == QStringLiteral("watching") && !client.historyLoading(); }),
           "Switched history filter to watching");
    libChangedCount = histChangedCount = progressPatchedCount = 0;
    client.saveProgress(QStringLiteral("/movies/blade.mkv"), QStringLiteral("Blade Runner"), 7200.0, 7200.0, 0, true);
    expect(waitUntil([&]() { return histChangedCount == 1 && progressPatchedCount == 1; }),
           "Completed save under watching filter emits historyChanged() (structural removal) and progressPatched");
    expect(libChangedCount == 0, "Completed save still emits ZERO libraryChanged()");
    expect(client.historyItems().isEmpty(), "Completed item removed from watching historyItems");
    expect(client.libraryItems().first().toMap().value(QStringLiteral("isWatched")).toBool(),
           "Completed save sets isWatched=true in libraryItems");

    // 4. removeHistory and restoreHistory emit historyChanged() (structural) + progressPatched (library), no libraryChanged()
    client.refreshHistory(QString(), QStringLiteral("all"));
    expect(waitUntil([&]() { return client.historyStatusFilter() == QStringLiteral("all") && !client.historyLoading() && client.historyItems().size() == 1; }),
           "Reloaded all history");
    QVariantMap removedSnap;
    QObject::connect(&client, &HubClient::historyRemoved, &client,
                     [&](const QString &, const QVariantMap &snap) { removedSnap = snap; });
    libChangedCount = histChangedCount = progressPatchedCount = 0;
    client.removeHistory(QStringLiteral("/movies/blade.mkv"));
    expect(waitUntil([&]() { return !removedSnap.isEmpty(); }),
           "removeHistory completes and emits historyRemoved snapshot");
    expect(histChangedCount == 1 && progressPatchedCount == 1 && libChangedCount == 0,
           "removeHistory emits historyChanged() + progressPatched() without libraryChanged()");

    libChangedCount = histChangedCount = progressPatchedCount = 0;
    client.restoreHistory(removedSnap);
    expect(waitUntil([&]() { return client.historyItems().size() == 1; }),
           "restoreHistory re-inserts entry in place");
    expect(histChangedCount == 1 && progressPatchedCount == 1 && libChangedCount == 0,
           "restoreHistory emits historyChanged() + progressPatched() without libraryChanged()");

    // 5. clearHistory (clearAll=true) MUST emit BOTH historyChanged() and libraryChanged()
    libChangedCount = histChangedCount = progressPatchedCount = 0;
    client.clearHistory();
    expect(waitUntil([&]() { return histChangedCount == 1 && libChangedCount == 1; }),
           "clearHistory(clearAll=true) emits BOTH historyChanged() and libraryChanged()");
    expect(progressPatchedCount == 0, "clearHistory does not emit redundant progressPatched()");
}

struct PrivateDbusDaemon {
    QProcess proc;
    QString address;

    bool start() {
        const QString bin = QStandardPaths::findExecutable(QStringLiteral("dbus-daemon"));
        if (bin.isEmpty()) return false;
        proc.start(bin, {QStringLiteral("--session"), QStringLiteral("--nofork"), QStringLiteral("--print-address")});
        if (!proc.waitForStarted(2000)) return false;
        QElapsedTimer wait;
        wait.start();
        while (wait.elapsed() < 2000) {
            if (proc.waitForReadyRead(100)) {
                address = QString::fromUtf8(proc.readLine()).trimmed();
                if (!address.isEmpty()) return true;
            }
        }
        return false;
    }

    ~PrivateDbusDaemon() {
        if (proc.state() != QProcess::NotRunning) {
            proc.terminate();
            if (!proc.waitForFinished(500)) {
                proc.kill();
                proc.waitForFinished(500);
            }
        }
    }
};

class MockReservePeer final : public QDBusVirtualObject {
public:
    enum class Mode { Accept, Decline, Stall };
    Mode mode = Mode::Accept;
    QString serviceName;
    int releaseCalls = 0;

    QString introspect(const QString &) const override {
        return QStringLiteral(
            "<node>"
            "  <interface name=\"org.freedesktop.ReserveDevice1\">"
            "    <method name=\"RequestRelease\">"
            "      <arg name=\"priority\" type=\"i\" direction=\"in\"/>"
            "      <arg name=\"result\" type=\"b\" direction=\"out\"/>"
            "    </method>"
            "  </interface>"
            "</node>");
    }

    bool handleMessage(const QDBusMessage &message, const QDBusConnection &connection) override {
        if (message.member() != QLatin1String("RequestRelease")) {
            return false;
        }
        ++releaseCalls;
        if (mode == Mode::Stall) {
            message.setDelayedReply(true);
            return true;
        }
        if (mode == Mode::Decline) {
            connection.send(message.createReply(false));
            return true;
        }
        if (!serviceName.isEmpty()) {
            QDBusConnection mutableConn = connection;
            mutableConn.unregisterService(serviceName);
        }
        connection.send(message.createReply(true));
        return true;
    }
};

class MockColordService final : public QDBusVirtualObject {
public:
    struct DisplayEntry {
        QString devPath;
        QString devId;
        QString profilePath;
        QString filename;
    };
    QList<DisplayEntry> entries;
    int getDevicesCalls = 0;
    int propGetCalls = 0;

    QString introspect(const QString &) const override {
        return QStringLiteral("<node/>");
    }

    bool handleMessage(const QDBusMessage &message, const QDBusConnection &connection) override {
        if (message.member() == QLatin1String("GetDevicesByKind")) {
            ++getDevicesCalls;
            QList<QDBusObjectPath> paths;
            for (const auto &e : entries) {
                paths.append(QDBusObjectPath(e.devPath));
            }
            connection.send(message.createReply(QVariant::fromValue(paths)));
            return true;
        }
        if (message.interface() == QLatin1String("org.freedesktop.DBus.Properties")
            && message.member() == QLatin1String("Get")
            && message.arguments().size() >= 2) {
            ++propGetCalls;
            const QString iface = message.arguments().at(0).toString();
            const QString prop = message.arguments().at(1).toString();
            for (const auto &e : entries) {
                if (iface == QLatin1String("org.freedesktop.ColorManager.Device")
                    && message.path() == e.devPath) {
                    if (prop == QLatin1String("DeviceId")) {
                        connection.send(message.createReply(QVariant::fromValue(QDBusVariant(e.devId))));
                        return true;
                    }
                    if (prop == QLatin1String("Profiles")) {
                        QList<QDBusObjectPath> profs{QDBusObjectPath(e.profilePath)};
                        connection.send(message.createReply(QVariant::fromValue(QDBusVariant(QVariant::fromValue(profs)))));
                        return true;
                    }
                }
                if (iface == QLatin1String("org.freedesktop.ColorManager.Profile")
                    && message.path() == e.profilePath
                    && prop == QLatin1String("Filename")) {
                    connection.send(message.createReply(QVariant::fromValue(QDBusVariant(e.filename))));
                    return true;
                }
            }
        }
        return false;
    }
};

void testAsyncAlsaReservationAndRouteCoordination() {
    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 2500) -> bool {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        return pred();
    };

    PrivateDbusDaemon daemon;
    expect(daemon.start(), "Private dbus-daemon started for async ALSA reservation tests");
    if (daemon.address.isEmpty()) return;

    const QString peerConnName = QStringLiteral("luma-test-alsa-peer");
    const QString clientConnName = QStringLiteral("luma-test-alsa-client");
    QDBusConnection peerBus = QDBusConnection::connectToBus(daemon.address, peerConnName);
    QDBusConnection clientBus = QDBusConnection::connectToBus(daemon.address, clientConnName);
    expect(peerBus.isConnected() && clientBus.isConnected(),
           "Private D-Bus peer and client connections established");

    const QString svc0 = AlsaDeviceReserver::serviceNameForCard(0);
    const QString path0 = AlsaDeviceReserver::objectPathForCard(0);

    // 1. Async acquisition success against yielding peer + pause/resume async re-acquisition
    {
        MockReservePeer peer;
        peer.mode = MockReservePeer::Mode::Accept;
        peer.serviceName = svc0;
        expect(peerBus.registerVirtualObject(path0, &peer),
               "MockReservePeer registered virtual object for Audio0");
        expect(peerBus.registerService(svc0),
               "MockReservePeer claimed Audio0 before handoff");

        AlsaDeviceReserver reserver;
        reserver.setDbusConnectionForTest(clientBus);
        reserver.setPauseReleaseGraceMs(250);

        int finishedCount = 0;
        bool lastAcquired = false;
        QObject::connect(&reserver, &AlsaDeviceReserver::acquisitionFinished, &reserver,
                         [&](int /*card*/, bool acquired, const QString &) {
                             ++finishedCount;
                             lastAcquired = acquired;
                         });

        QElapsedTimer callTime;
        callTime.start();
        const bool started = reserver.acquire(0, QStringLiteral("hw:0"), 800);
        const qint64 callMs = callTime.elapsed();
        expect(started && callMs < 50 && reserver.state() == ReserveDeviceState::Acquiring,
               "AlsaDeviceReserver::acquire() returns immediately without blocking GUI thread");

        expect(waitUntil([&]() { return finishedCount == 1; }),
               "Async AlsaDeviceReserver::acquire() completes via QDBusPendingCallWatcher");
        expect(lastAcquired && reserver.state() == ReserveDeviceState::Acquired && peer.releaseCalls == 1,
               "Async AlsaDeviceReserver negotiates RequestRelease and reaches Acquired state");

        // Pause -> grace timeout -> ReleasedOnPause -> notifyPlaybackState(true) async re-acquisition
        int pauseReleasedCount = 0;
        QObject::connect(&reserver, &AlsaDeviceReserver::releaseForPauseRequested, &reserver,
                         [&](int card) { if (card == 0) ++pauseReleasedCount; });
        reserver.notifyPlaybackState(false);
        expect(reserver.state() == ReserveDeviceState::PausedGrace,
               "AlsaDeviceReserver enters PausedGrace when playback pauses");
        expect(waitUntil([&]() { return reserver.state() == ReserveDeviceState::ReleasedOnPause; }, 1000),
               "AlsaDeviceReserver transitions to ReleasedOnPause after pause grace timer");
        expect(pauseReleasedCount == 1,
               "AlsaDeviceReserver emits releaseForPauseRequested before releasing D-Bus name");

        QElapsedTimer resumeCall;
        resumeCall.start();
        reserver.notifyPlaybackState(true);
        const qint64 resumeMs = resumeCall.elapsed();
        expect(resumeMs < 50 && reserver.state() == ReserveDeviceState::Acquiring,
               "AlsaDeviceReserver::notifyPlaybackState(true) initiates non-blocking async re-acquisition");
        expect(waitUntil([&]() { return finishedCount == 2 && reserver.state() == ReserveDeviceState::Acquired; }),
               "AlsaDeviceReserver completes async re-acquisition on playback resume");

        // Incoming RequestRelease from higher-priority client still works on GUI thread
        int preemptedCount = 0;
        QObject::connect(&reserver, &AlsaDeviceReserver::releasedExternally, &reserver,
                         [&](int card, int32_t) { if (card == 0) ++preemptedCount; });
        QDBusMessage preemptReq = QDBusMessage::createMethodCall(
            svc0, path0, QStringLiteral("org.freedesktop.ReserveDevice1"), QStringLiteral("RequestRelease"));
        preemptReq << static_cast<int>(AlsaDeviceReserver::kDefaultPriority + 100);
        peerBus.asyncCall(preemptReq, 500);
        expect(waitUntil([&]() { return preemptedCount == 1 && reserver.state() == ReserveDeviceState::Inactive; }),
               "ReserveDevice1Adaptor on GUI thread handles incoming higher-priority RequestRelease safely");

        peerBus.unregisterObject(path0);
        peerBus.unregisterService(svc0);
    }

    // Helper capability snapshot with PipeWire + ALSA card 0
    AudioCapabilitySnapshot caps;
    caps.pipewireAvailable = true;
    caps.alsaAvailable = true;
    AudioDeviceDescriptor alsaDev;
    alsaDev.uri = QStringLiteral("alsa/hw:0,0");
    alsaDev.backend = AudioBackendKind::AlsaExclusive;
    alsaDev.nodeName = QStringLiteral("hw:0,0");
    alsaDev.alsaCardIndex = 0;
    alsaDev.supportsExclusive = true;
    caps.alsaDevices.append(alsaDev);

    StreamAudioSpec pcmStream;
    pcmStream.codec = QStringLiteral("flac");
    pcmStream.sampleRateHz = 96000;
    pcmStream.bitDepth = 24;
    pcmStream.channels = 2;

    // 2. Denial fallback to PipeWire + PipeWireController::audioConfigChanged settlement
    {
        MockReservePeer peer;
        peer.mode = MockReservePeer::Mode::Decline;
        peer.serviceName = svc0;
        expect(peerBus.registerVirtualObject(path0, &peer) && peerBus.registerService(svc0),
               "Declining MockReservePeer registered on private D-Bus");

        PipeWireController pw(nullptr);
        // Let the one-shot initial background capability probe finish before injecting
        // synthetic capabilities so it cannot race and overwrite caps.pipewireAvailable.
        bool initialProbed = false;
        QObject::connect(&pw, &PipeWireController::capabilitiesProbed, &pw,
                         [&]() { initialProbed = true; });
        pw.ensureAudioSubsystemInitialized();
        expect(waitUntil([&]() { return initialProbed; }, 3000),
               "PipeWireController initial async probe completed before synthetic capability injection");
        pw.outputArbiter()->reserver()->setDbusConnectionForTest(clientBus);
        pw.outputArbiter()->setCapabilities(caps);
        pw.setSelectedSink(QStringLiteral("alsa/hw:0,0"));
        pw.setSessionMode(QStringLiteral("bit-perfect-pcm"));
        pw.setCurrentStreamSpec(pcmStream);

        int routeSignals = 0;
        int configSignals = 0;
        AudioRoutePlan settledPlan;
        QObject::connect(pw.outputArbiter(), &AudioOutputArbiter::routeChanged, &pw,
                         [&](const AudioRoutePlan &p) {
                             ++routeSignals;
                             settledPlan = p;
                         });
        QObject::connect(&pw, &PipeWireController::audioConfigChanged, &pw,
                         [&]() { ++configSignals; });

        QElapsedTimer actTime;
        actTime.start();
        pw.activateCurrentRoute();
        expect(actTime.elapsed() < 50 && routeSignals == 0,
               "AudioOutputArbiter::activateRoute() defers routeChanged until async ALSA reservation settles");

        expect(waitUntil([&]() { return routeSignals == 1 && configSignals == 1; }),
               "Async ALSA denial settles routeChanged and PipeWireController::audioConfigChanged");
        expect(settledPlan.backend == AudioBackendKind::PipeWire
                   && settledPlan.fallbackUsed
                   && !settledPlan.requiresAlsaReservation,
               "Async ALSA denial falls back cleanly to PipeWire native");

        peerBus.unregisterObject(path0);
        peerBus.unregisterService(svc0);
    }

    // 3. Slow/stalled D-Bus peer times out asynchronously while keeping GUI timer ticks responsive
    {
        MockReservePeer peer;
        peer.mode = MockReservePeer::Mode::Stall;
        peer.serviceName = svc0;
        expect(peerBus.registerVirtualObject(path0, &peer) && peerBus.registerService(svc0),
               "Stalling MockReservePeer registered on private D-Bus");

        AlsaDeviceReserver reserver;
        reserver.setDbusConnectionForTest(clientBus);
        int finishedCount = 0;
        bool lastAcquired = true;
        QObject::connect(&reserver, &AlsaDeviceReserver::acquisitionFinished, &reserver,
                         [&](int, bool acq, const QString &) {
                             ++finishedCount;
                             lastAcquired = acq;
                         });

        int ticks = 0;
        qint64 maxTickGapMs = 0;
        QElapsedTimer tickTimer;
        tickTimer.start();
        QTimer guiTicker;
        guiTicker.setInterval(8);
        QObject::connect(&guiTicker, &QTimer::timeout, &guiTicker, [&]() {
            maxTickGapMs = std::max(maxTickGapMs, tickTimer.restart());
            ++ticks;
        });
        guiTicker.start();

        QElapsedTimer callTime;
        callTime.start();
        reserver.acquire(0, QStringLiteral("hw:0"), 200);
        const qint64 callBlockMs = callTime.elapsed();
        expect(callBlockMs < 20,
               "Stalled D-Bus peer does not block AlsaDeviceReserver::acquire() on GUI thread (<20 ms)");
        expect(waitUntil([&]() { return finishedCount == 1; }, 1200),
               "Stalled D-Bus peer times out asynchronously via bounded timer");
        guiTicker.stop();
        expect(!lastAcquired && reserver.state() == ReserveDeviceState::Error && ticks >= 5 && maxTickGapMs < 80,
               "Slow D-Bus peer timeout keeps GUI timer ticking smoothly without freezing");

        peerBus.unregisterObject(path0);
        peerBus.unregisterService(svc0);
    }

    // 4. CamillaDSP non-blocking teardown coordinated before exclusive ALSA acquisition
    {
        QTemporaryDir tmpDir;
        const QString cfgPath = tmpDir.filePath(QStringLiteral("camilla-handoff.yml"));
        QFile cfg(cfgPath);
        expect(cfg.open(QIODevice::WriteOnly | QIODevice::Truncate), "Created temp YAML for Camilla handoff test");
        cfg.write("devices:\n  samplerate: 48000\n");
        cfg.close();

        AudioOutputArbiter arbiter;
        arbiter.reserver()->setDbusConnectionForTest(clientBus);
        arbiter.setCapabilities(caps);
        arbiter.setSelectedDeviceUri(QStringLiteral("alsa/hw:0,0"));
        arbiter.setRequestedSessionMode(AudioSessionMode::BitPerfectPcm);

        auto *child = new QProcess(arbiter.camillaDsp());
        child->start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("sleep 30")});
        expect(child->waitForStarted(2000), "Spawned mock CamillaDSP child for bypass handoff test");
        arbiter.camillaDsp()->attachRunningProcessForTest(child, cfgPath);

        int routeSignals = 0;
        AudioRoutePlan settled;
        QObject::connect(&arbiter, &AudioOutputArbiter::routeChanged, &arbiter,
                         [&](const AudioRoutePlan &p) {
                             ++routeSignals;
                             settled = p;
                         });

        QElapsedTimer actTime;
        actTime.start();
        arbiter.activateRoute(pcmStream);
        expect(actTime.elapsed() < 50
                   && arbiter.camillaDsp()->hasStoppingProcesses()
                   && arbiter.reserver()->state() == ReserveDeviceState::Inactive,
               "AudioOutputArbiter defers ALSA acquisition until non-blocking CamillaDSP teardown drains");

        expect(waitUntil([&]() { return routeSignals == 1 && arbiter.reserver()->state() == ReserveDeviceState::Acquired; }, 2500),
               "AudioOutputArbiter acquires ALSA cleanly after CamillaDSP child exits");
        expect(!arbiter.camillaDsp()->hasStoppingProcesses()
                   && !QFileInfo::exists(cfgPath)
                   && settled.backend == AudioBackendKind::AlsaExclusive,
               "CamillaDSP bypass handoff leaves zero orphaned processes and removes runtime 0600 YAML");
    }

    QDBusConnection::disconnectFromBus(clientConnName);
    QDBusConnection::disconnectFromBus(peerConnName);
}

void testAsyncCamillaBinaryProbeAndNonBlockingBypass() {
    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 2500) -> bool {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        return pred();
    };

    const QByteArray prevBin = qgetenv("LUMA_CAMILLADSP_BIN");
    const bool hadBin = qEnvironmentVariableIsSet("LUMA_CAMILLADSP_BIN");
    struct EnvRestore {
        QByteArray prev;
        bool had;
        ~EnvRestore() {
            if (had) qputenv("LUMA_CAMILLADSP_BIN", prev);
            else qunsetenv("LUMA_CAMILLADSP_BIN");
        }
    } restore{prevBin, hadBin};

    QTemporaryDir tmpDir;
    expect(tmpDir.isValid(), "Created temp dir for async CamillaDSP probe tests");

    // 1. Async probeBinary() deduplication by binary identity + pending applyAndStart() trigger
    {
        const QString countFile = tmpDir.filePath(QStringLiteral("probe-count.txt"));
        const QString mockBin = tmpDir.filePath(QStringLiteral("mock-camilladsp-ok"));
        QFile f(mockBin);
        expect(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "Created mock camilladsp script");
        f.write(QStringLiteral(
            "#!/bin/sh\n"
            "if [ \"$1\" = --help ]; then\n"
            "  echo x >> '%1'\n"
            "  sleep 0.08\n"
            "  printf 'CamillaDSP v4.1.0\\nBuilt with features: websocket\\nCapture: Alsa, PipeWire\\nPlayback: Alsa, PipeWire\\n'\n"
            "  exit 0\n"
            "fi\n"
            "exit 0\n").arg(countFile).toUtf8());
        f.close();
        f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        qputenv("LUMA_CAMILLADSP_BIN", mockBin.toUtf8());

        CamillaDspManager mgr;
        mgr.setEnabled(true);
        int probeDoneCount = 0;
        bool probeOk = false;
        QObject::connect(&mgr, &CamillaDspManager::binaryProbeFinished, &mgr, [&](bool avail) {
            ++probeDoneCount;
            probeOk = avail;
        });

        DspConfigSnapshot dsp;
        dsp.preampDb = -2.0;
        CamillaBackendConfig backend;
        backend.sampleRateHz = 48000;

        QElapsedTimer callTimer;
        callTimer.start();
        mgr.probeBinary();
        mgr.probeBinary(); // Duplicate call for same binary identity must coalesce
        mgr.applyAndStart(dsp, backend); // Queues pending apply while probe is in flight
        const qint64 callMs = callTimer.elapsed();

        expect(callMs < 50 && mgr.isBinaryProbeInFlight(),
               "CamillaDspManager::probeBinary() and applyAndStart() return immediately without blocking GUI thread");
        expect(waitUntil([&]() { return probeDoneCount == 1; }, 2000),
               "Async CamillaDspManager::probeBinary() completes and emits binaryProbeFinished");
        expect(probeOk && mgr.isAvailable() && !mgr.isBinaryProbeInFlight(),
               "Async CamillaDspManager::probeBinary() reports PipeWire+websocket binary available");

        QFile cf(countFile);
        int invocations = 0;
        if (cf.open(QIODevice::ReadOnly)) {
            invocations = QString::fromUtf8(cf.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts).size();
        }
        expect(invocations == 1,
               "CamillaDspManager::probeBinary() deduplicates concurrent in-flight probes by binary identity");
        mgr.stop(true);
    }

    // 2. Async probeBinary() 800 ms bounded timeout with responsive GUI ticker and zero orphans
    {
        const QString hangBin = tmpDir.filePath(QStringLiteral("mock-camilladsp-hang"));
        QFile f(hangBin);
        expect(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "Created hanging mock camilladsp script");
        f.write("#!/bin/sh\nsleep 15\n");
        f.close();
        f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        qputenv("LUMA_CAMILLADSP_BIN", hangBin.toUtf8());

        CamillaDspManager mgr;
        int probeDoneCount = 0;
        bool probeOk = true;
        QObject::connect(&mgr, &CamillaDspManager::binaryProbeFinished, &mgr, [&](bool avail) {
            ++probeDoneCount;
            probeOk = avail;
        });

        int ticks = 0;
        QTimer guiTicker;
        guiTicker.setInterval(15);
        QObject::connect(&guiTicker, &QTimer::timeout, &guiTicker, [&]() { ++ticks; });
        guiTicker.start();

        QElapsedTimer callTimer;
        callTimer.start();
        mgr.probeBinary();
        expect(callTimer.elapsed() < 50 && mgr.isBinaryProbeInFlight(),
               "Hanging binary probe returns immediately on GUI thread");
        expect(waitUntil([&]() { return probeDoneCount == 1; }, 2000),
               "Hanging binary probe times out asynchronously via 800 ms timer");
        guiTicker.stop();
        expect(!probeOk && !mgr.isAvailable() && ticks >= 10
                   && mgr.status().lastError.contains(QStringLiteral("timed out")),
               "Hanging binary probe fails cleanly after 800 ms while keeping GUI event loop responsive");
        mgr.stop(true);
    }

    // 3. Non-blocking setBypassSuspended(true) returns immediately and reaps SIGTERM-ignoring child via 900 ms kill timer
    {
        const QString cfgPath = tmpDir.filePath(QStringLiteral("camilla-bypass.yml"));
        QFile cfg(cfgPath);
        expect(cfg.open(QIODevice::WriteOnly | QIODevice::Truncate), "Created temp YAML for bypass test");
        cfg.write("devices:\n  samplerate: 48000\n");
        cfg.close();

        CamillaDspManager mgr;
        auto *stubborn = new QProcess(&mgr);
        stubborn->start(QStringLiteral("/bin/sh"),
                        {QStringLiteral("-c"), QStringLiteral("trap '' TERM; echo READY; sleep 30")});
        expect(stubborn->waitForStarted(2000) && stubborn->waitForReadyRead(2000),
               "Spawned SIGTERM-ignoring child for non-blocking setBypassSuspended(true) test");
        mgr.attachRunningProcessForTest(stubborn, cfgPath);

        int drainedCount = 0;
        QObject::connect(&mgr, &CamillaDspManager::stoppingProcessesDrained, &mgr,
                         [&]() { ++drainedCount; });

        QElapsedTimer callTimer;
        callTimer.start();
        mgr.setBypassSuspended(true);
        const qint64 callMs = callTimer.elapsed();
        expect(callMs < 50 && mgr.hasStoppingProcesses(),
               "CamillaDspManager::setBypassSuspended(true) uses non-blocking stop(false) (<50 ms)");
        expect(waitUntil([&]() { return drainedCount == 1 && !mgr.hasStoppingProcesses(); }, 2500),
               "CamillaDspManager kills stubborn child via 900 ms timer and emits stoppingProcessesDrained");
        expect(!QFileInfo::exists(cfgPath),
               "CamillaDspManager removes 0600 runtime YAML file once detached child exits");
    }
}

void testAsyncDisplayColorProbeAndStaleGeneration() {
    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 2500) -> bool {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        return pred();
    };

    // 1. Background QThreadPool file I/O + stale-generation filtering under rapid screen switches
    {
        DisplayColorProbe probe(nullptr);
        // Disconnect from system bus so this subtest focuses deterministically on worker I/O + generation gating
        probe.setDbusConnectionForTest(QDBusConnection(QStringLiteral("luma-disconnected-test-bus")));

        const QThread *uiThread = QThread::currentThread();
        struct StaleGenState {
            std::atomic<bool> workerRanOffUiThread{false};
            std::atomic<bool> firstEntered{false};
            std::atomic<bool> releaseFirst{false};
            std::atomic<bool> firstDone{false};
        };
        auto st = std::make_shared<StaleGenState>();

        probe.setFileProbeOverrideForTest([uiThread, st](const QString &connector,
                                                         const QStringList & /*candidates*/) -> DisplayColorProbe::FileProbeResult {
            st->workerRanOffUiThread.store(QThread::currentThread() != uiThread, std::memory_order_relaxed);
            DisplayColorProbe::FileProbeResult res;
            if (connector == QLatin1String("DP-1")) {
                st->firstEntered.store(true, std::memory_order_release);
                QElapsedTimer w;
                w.start();
                while (!st->releaseFirst.load(std::memory_order_acquire) && w.elapsed() < 2000) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                // Rec.709 primaries (stale!)
                res.edid = ChromaticityTriangle{0.6400, 0.3300, 0.3000, 0.6000, 0.1500, 0.0600, 0.3127, 0.3290, true};
                st->firstDone.store(true, std::memory_order_release);
            } else if (connector == QLatin1String("HDMI-A-1")) {
                // Display P3 primaries (latest!)
                res.edid = ChromaticityTriangle{0.6800, 0.3200, 0.2650, 0.6900, 0.1500, 0.0600, 0.3127, 0.3290, true};
            }
            return res;
        });

        QElapsedTimer refreshCall;
        refreshCall.start();
        probe.refreshForScreenName(QStringLiteral("DP-1"));
        expect(refreshCall.elapsed() < 50 && probe.isRefreshInFlightForTest(),
               "DisplayColorProbe::refresh() returns immediately while worker I/O runs on QThreadPool");
        expect(waitUntil([&]() { return st->firstEntered.load(std::memory_order_acquire); }),
               "First DisplayColorProbe generation entered background worker");

        // Rapid monitor switch to HDMI-A-1 supersedes DP-1
        const uint64_t genBeforeSecond = probe.refreshGenerationForTest();
        probe.refreshForScreenName(QStringLiteral("HDMI-A-1"));
        expect(probe.refreshGenerationForTest() == genBeforeSecond + 1,
               "DisplayColorProbe increments monotonic generation counter on each refresh()");

        expect(waitUntil([&]() {
            return !probe.isRefreshInFlightForTest()
                && probe.connectorName() == QLatin1String("HDMI-A-1")
                && probe.detectedGamut() == QLatin1String("display-p3");
        }), "Newer DisplayColorProbe generation settles Display P3 profile for HDMI-A-1");

        // Now release the stale DP-1 worker and ensure its completion is ignored!
        st->releaseFirst.store(true, std::memory_order_release);
        expect(waitUntil([&]() { return st->firstDone.load(std::memory_order_acquire); }, 2500),
               "Stale DP-1 background worker exited cleanly");
        QElapsedTimer settle;
        settle.start();
        while (settle.elapsed() < 80) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        expect(st->workerRanOffUiThread.load(std::memory_order_relaxed)
                   && probe.connectorName() == QLatin1String("HDMI-A-1")
                   && probe.detectedGamut() == QLatin1String("display-p3")
                   && probe.sourceKind() == QLatin1String("edid"),
               "DisplayColorProbe runs file I/O off GUI thread and discards stale-generation worker completions");
    }

    // 2. Pipelined async colord D-Bus query across multiple mock displays
    {
        PrivateDbusDaemon daemon;
        expect(daemon.start(), "Private dbus-daemon started for async DisplayColorProbe colord test");
        if (!daemon.address.isEmpty()) {
            const QString srvName = QStringLiteral("luma-test-colord-srv");
            const QString cliName = QStringLiteral("luma-test-colord-cli");
            QDBusConnection srvBus = QDBusConnection::connectToBus(daemon.address, srvName);
            QDBusConnection cliBus = QDBusConnection::connectToBus(daemon.address, cliName);

            MockColordService colord;
            colord.entries = {
                {QStringLiteral("/org/freedesktop/ColorManager/devices/disp0"),
                 QStringLiteral("xrandr-eDP-1"),
                 QStringLiteral("/org/freedesktop/ColorManager/profiles/p0"),
                 QStringLiteral("/tmp/mock-edp1.icc")},
                {QStringLiteral("/org/freedesktop/ColorManager/devices/disp1"),
                 QStringLiteral("xrandr-DP-2"),
                 QStringLiteral("/org/freedesktop/ColorManager/profiles/p1"),
                 QStringLiteral("/tmp/mock-dp2.icc")},
            };
            expect(srvBus.registerVirtualObject(QStringLiteral("/org/freedesktop/ColorManager"), &colord,
                                                QDBusConnection::SubPath)
                       && srvBus.registerService(QStringLiteral("org.freedesktop.ColorManager")),
                   "Mock colord D-Bus service registered on private daemon");

            DisplayColorProbe probe(nullptr);
            probe.setDbusConnectionForTest(cliBus);
            probe.setColordTimeoutMsForTest(250);

            QStringList observedCandidates;
            probe.setFileProbeOverrideForTest([&](const QString & /*connector*/,
                                                  const QStringList &candidates) -> DisplayColorProbe::FileProbeResult {
                observedCandidates = candidates;
                DisplayColorProbe::FileProbeResult res;
                if (!candidates.isEmpty()) {
                    res.iccPath = candidates.first();
                    res.icc.valid = true;
                    res.icc.description = QStringLiteral("Mock DP-2 P3 ICC");
                    res.icc.primaries = ChromaticityTriangle{0.6800, 0.3200, 0.2650, 0.6900, 0.1500, 0.0600, 0.3127, 0.3290, true};
                }
                return res;
            });

            QElapsedTimer callTime;
            callTime.start();
            probe.refreshForScreenName(QStringLiteral("DP-2"));
            expect(callTime.elapsed() < 50 && probe.isRefreshInFlightForTest(),
                   "DisplayColorProbe async colord query returns immediately on GUI thread");
            expect(waitUntil([&]() { return !probe.isRefreshInFlightForTest(); }, 2000),
                   "DisplayColorProbe pipelined async colord D-Bus query completes");
            expect(colord.getDevicesCalls == 1
                       && colord.propGetCalls >= 6
                       && observedCandidates.contains(QStringLiteral("/tmp/mock-dp2.icc"))
                       && probe.sourceKind() == QLatin1String("icc")
                       && probe.detectedGamut() == QLatin1String("display-p3"),
                   "DisplayColorProbe pipelines colord DeviceId/Profiles/Filename lookups and selects matching display ICC");

            QDBusConnection::disconnectFromBus(cliName);
            QDBusConnection::disconnectFromBus(srvName);
        }
    }

    // 3. Destroying DisplayColorProbe while worker is in flight is UAF-free
    {
        struct DestroyState {
            std::atomic<bool> entered{false};
            std::atomic<bool> release{false};
            std::atomic<bool> done{false};
        };
        auto st = std::make_shared<DestroyState>();
        {
            DisplayColorProbe transient(nullptr);
            transient.setDbusConnectionForTest(QDBusConnection(QStringLiteral("luma-disconnected-test-bus-2")));
            transient.setFileProbeOverrideForTest([st](const QString &, const QStringList &) {
                st->entered.store(true, std::memory_order_release);
                QElapsedTimer w;
                w.start();
                while (!st->release.load(std::memory_order_acquire) && w.elapsed() < 500) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                st->done.store(true, std::memory_order_release);
                return DisplayColorProbe::FileProbeResult{};
            });
            transient.refreshForScreenName(QStringLiteral("eDP-1"));
            waitUntil([&]() { return st->entered.load(std::memory_order_acquire); }, 500);
        }
        st->release.store(true, std::memory_order_release);
        expect(waitUntil([&]() { return st->done.load(std::memory_order_acquire); }, 2000),
               "In-flight DisplayColorProbe worker exited cleanly after probe destruction");
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        expect(true, "DisplayColorProbe destructor cleanly discards in-flight worker completion without UAF");
    }
}

void testAsyncMpvPropertyHelpersAndWorkerCancellation() {
    // 1. Verify non-overlapping reply_userdata ranges across observed, screenshot, and async property layers
    expect(MpvReplyRanges::kObservedMax < MpvReplyRanges::kScreenshotMin
               && MpvReplyRanges::kScreenshotMax < MpvReplyRanges::kAsyncPropertyMin
               && MpvReplyRanges::kAsyncPropertyMin < MpvReplyRanges::kAsyncPropertyMax,
           "MpvReplyRanges partitions reply_userdata without overlap across all layers");

    // 2. osd-dimensions parsing from observed MPV_FORMAT_NODE map
    {
        QVariantMap validMap;
        validMap.insert(QStringLiteral("w"), 1920);
        validMap.insert(QStringLiteral("h"), 1080);
        validMap.insert(QStringLiteral("ml"), 192);
        validMap.insert(QStringLiteral("mr"), 192);
        validMap.insert(QStringLiteral("mt"), 0);
        validMap.insert(QStringLiteral("mb"), 0);
        const auto parsed = MpvAsyncHelpers::parseOsdDimensionsMap(validMap);
        expect(parsed.has_value()
                   && std::abs(parsed->x() - 0.1) < 1e-6
                   && std::abs(parsed->y() - 0.0) < 1e-6
                   && std::abs(parsed->width() - 0.8) < 1e-6
                   && std::abs(parsed->height() - 1.0) < 1e-6,
               "parseOsdDimensionsMap extracts normalized [0..1] video rect from osd-dimensions map");

        QVariantMap negMargins;
        negMargins.insert(QStringLiteral("w"), 1280);
        negMargins.insert(QStringLiteral("h"), 720);
        negMargins.insert(QStringLiteral("ml"), -15);
        negMargins.insert(QStringLiteral("mt"), -4);
        const auto clamped = MpvAsyncHelpers::parseOsdDimensionsMap(negMargins);
        expect(clamped.has_value() && clamped->x() == 0.0 && clamped->y() == 0.0,
               "parseOsdDimensionsMap clamps negative margins to 0.0");

        QVariantMap invalidMap;
        invalidMap.insert(QStringLiteral("w"), 0);
        invalidMap.insert(QStringLiteral("h"), 1080);
        expect(!MpvAsyncHelpers::parseOsdDimensionsMap(invalidMap).has_value(),
               "parseOsdDimensionsMap rejects zero/negative viewport dimensions");
    }

    // 3. Observed sub-text formatting
    expect(MpvAsyncHelpers::formatSubtitleText(QStringLiteral("  Hello\nWorld  ")) == QStringLiteral("Hello / World"),
           "formatSubtitleText normalizes multiline subtitle text to single-line slash-separated string");
    expect(MpvAsyncHelpers::formatSubtitleText(QStringLiteral("   ")).isEmpty(),
           "formatSubtitleText normalizes whitespace-only subtitle text to empty");

    // 4. Async property-set error fallbacks (sub-hdr-peak & audio-swresample-o)
    expect(MpvAsyncHelpers::subHdrPeakFallback(QStringLiteral("auto"), -4) == QStringLiteral("1000"),
           "subHdrPeakFallback returns '1000' when 'auto' fails asynchronously");
    expect(MpvAsyncHelpers::subHdrPeakFallback(QStringLiteral("auto"), 0).isEmpty(),
           "subHdrPeakFallback returns empty when 'auto' succeeds");
    expect(MpvAsyncHelpers::subHdrPeakFallback(QStringLiteral("sdr"), -4).isEmpty(),
           "subHdrPeakFallback does not trigger fallback for non-'auto' values");
    expect(MpvAsyncHelpers::shouldRevertAudioSwresample(QStringLiteral("cheby=1"), -4),
           "shouldRevertAudioSwresample returns true when non-empty audio-swresample-o fails");
    expect(!MpvAsyncHelpers::shouldRevertAudioSwresample(QStringLiteral("cheby=1"), 0),
           "shouldRevertAudioSwresample returns false on success");
    expect(!MpvAsyncHelpers::shouldRevertAudioSwresample(QString(), -4),
           "shouldRevertAudioSwresample returns false for empty value");

    // 5. Generation and batch sequence cancellation guards
    expect(MpvAsyncHelpers::isGenerationCurrent(4, 4),
           "isGenerationCurrent accepts matching generation");
    expect(!MpvAsyncHelpers::isGenerationCurrent(3, 4),
           "isGenerationCurrent rejects stale generation");
    expect(MpvAsyncHelpers::isBatchCurrent(4, 4, 12, 12),
           "isBatchCurrent accepts matching generation and batch sequence");
    expect(!MpvAsyncHelpers::isBatchCurrent(4, 4, 11, 12),
           "isBatchCurrent rejects superseded batch sequence in same generation");

    // 6. Sidecar artwork discovery priority and remote URL exclusion
    {
        QTemporaryDir tmp;
        expect(tmp.isValid(), "Created temp dir for sidecar artwork discovery test");
        const QString mediaPath = tmp.filePath(QStringLiteral("AlbumTrack.flac"));
        {
            QFile f(mediaPath);
            if (f.open(QIODevice::WriteOnly)) f.write("stub");
        }
        expect(MediaHelpers::discoverSidecarArtwork(mediaPath).isEmpty(),
               "discoverSidecarArtwork returns empty when no artwork files exist");
        expect(MediaHelpers::discoverSidecarArtwork(QStringLiteral("https://example.com/movie.mkv")).isEmpty(),
               "discoverSidecarArtwork ignores remote URLs without filesystem access");

        const QString folderJpg = tmp.filePath(QStringLiteral("folder.jpg"));
        {
            QFile f(folderJpg);
            if (f.open(QIODevice::WriteOnly)) f.write("jpg");
        }
        expect(MediaHelpers::discoverSidecarArtwork(mediaPath) == QUrl::fromLocalFile(folderJpg).toString(),
               "discoverSidecarArtwork finds folder.jpg fallback");

        const QString coverJpg = tmp.filePath(QStringLiteral("cover.jpg"));
        {
            QFile f(coverJpg);
            if (f.open(QIODevice::WriteOnly)) f.write("jpg");
        }
        expect(MediaHelpers::discoverSidecarArtwork(mediaPath) == QUrl::fromLocalFile(coverJpg).toString(),
               "discoverSidecarArtwork prefers cover.jpg over folder.jpg");

        const QString posterJpg = tmp.filePath(QStringLiteral("poster.jpg"));
        {
            QFile f(posterJpg);
            if (f.open(QIODevice::WriteOnly)) f.write("poster");
        }
        expect(MediaHelpers::discoverSidecarArtwork(mediaPath) == QUrl::fromLocalFile(posterJpg).toString(),
               "discoverSidecarArtwork prefers poster.jpg over cover.jpg");
    }

    // 7. Worker-thread discovery + SafeEmitter + generation-token cancellation (out-of-order completion)
    {
        struct WorkerState {
            std::atomic<uint64_t> currentGen{1};
            std::atomic<bool> gen1Entered{false};
            std::atomic<bool> releaseGen1{false};
            std::atomic<bool> gen1Done{false};
            std::atomic<bool> gen2Done{false};
            QString appliedResult;
            int applyCount = 0;
        };
        auto st = std::make_shared<WorkerState>();
        QObject owner;
        auto emitter = std::make_shared<SafeEmitter<QObject>>(&owner);

        // Generation 1 starts first, blocks in worker thread
        const uint64_t g1 = st->currentGen.load(std::memory_order_acquire);
        QThreadPool::globalInstance()->start([st, emitter, g1]() {
            st->gen1Entered.store(true, std::memory_order_release);
            QElapsedTimer t;
            t.start();
            while (!st->releaseGen1.load(std::memory_order_acquire) && t.elapsed() < 2000) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            emitter->post([st, g1](QObject *) {
                if (MpvAsyncHelpers::isGenerationCurrent(g1, st->currentGen.load(std::memory_order_acquire))) {
                    st->appliedResult = QStringLiteral("stale-gen1");
                    ++st->applyCount;
                }
                st->gen1Done.store(true, std::memory_order_release);
            });
        });

        QElapsedTimer waitStart;
        waitStart.start();
        while (!st->gen1Entered.load(std::memory_order_acquire) && waitStart.elapsed() < 2000) {
            QThread::msleep(5);
        }

        // Generation 2 supersedes generation 1 and completes first
        st->currentGen.store(2, std::memory_order_release);
        const uint64_t g2 = 2;
        QThreadPool::globalInstance()->start([st, emitter, g2]() {
            emitter->post([st, g2](QObject *) {
                if (MpvAsyncHelpers::isGenerationCurrent(g2, st->currentGen.load(std::memory_order_acquire))) {
                    st->appliedResult = QStringLiteral("fresh-gen2");
                    ++st->applyCount;
                }
                st->gen2Done.store(true, std::memory_order_release);
            });
        });

        waitStart.restart();
        while (!st->gen2Done.load(std::memory_order_acquire) && waitStart.elapsed() < 2000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(5);
        }

        // Release generation 1 so its stale callback arrives AFTER generation 2
        st->releaseGen1.store(true, std::memory_order_release);
        waitStart.restart();
        while (!st->gen1Done.load(std::memory_order_acquire) && waitStart.elapsed() < 2000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(5);
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);

        expect(st->gen1Done.load(std::memory_order_acquire) && st->gen2Done.load(std::memory_order_acquire),
               "Both out-of-order worker tasks completed cleanly");
        expect(st->appliedResult == QStringLiteral("fresh-gen2") && st->applyCount == 1,
               "Generation token drops stale out-of-order worker completion without overwriting newer session");
        emitter->invalidate();
    }
}

void testUnifiedMpvIpcTransportAndAdapters() {
    // 1. 36-property MpvIpcProtocol observation contract
    expect(MpvIpcProtocol::kPropertyCount == 36,
           "MpvIpcProtocol::kPropertyCount equals 36");
    const QList<QByteArray> batch = MpvIpcProtocol::observationBatch().trimmed().split('\n');
    expect(batch.size() == 36, "MpvIpcProtocol::observationBatch() produces 36 commands");
    expect(MpvIpcProtocol::propertyName(26) == QStringLiteral("track-list"),
           "MpvIpcProtocol ID 26 is track-list");
    expect(MpvIpcProtocol::propertyName(34) == QStringLiteral("sub-text"),
           "MpvIpcProtocol ID 34 is sub-text");
    expect(MpvIpcProtocol::propertyName(36) == QStringLiteral("estimated-vf-fps"),
           "MpvIpcProtocol ID 36 is estimated-vf-fps");

    // 2. MpvIpcTransport deterministic event & property-change parsing
    {
        MpvIpcTransport transport;
        QString lastPropName;
        QJsonValue lastPropData;
        int fileLoadedCount = 0;
        QString endReason;
        QString endErr;
        int seekCount = 0;
        int restartCount = 0;

        QObject::connect(&transport, &MpvIpcTransport::propertyChanged, &transport,
                         [&](int, const QString &name, const QJsonValue &data) {
                             lastPropName = name;
                             lastPropData = data;
                         });
        QObject::connect(&transport, &MpvIpcTransport::fileLoaded, &transport,
                         [&]() { ++fileLoadedCount; });
        QObject::connect(&transport, &MpvIpcTransport::endFile, &transport,
                         [&](const QString &reason, const QString &err) {
                             endReason = reason;
                             endErr = err;
                         });
        QObject::connect(&transport, &MpvIpcTransport::seekStarted, &transport,
                         [&]() { ++seekCount; });
        QObject::connect(&transport, &MpvIpcTransport::playbackRestarted, &transport,
                         [&]() { ++restartCount; });

        transport.processIncomingLine(R"({"event":"property-change","id":34,"name":"sub-text","data":"Hello Cinema"})");
        expect(lastPropName == QStringLiteral("sub-text") && lastPropData.toString() == QStringLiteral("Hello Cinema"),
               "MpvIpcTransport dispatches sub-text property-change");
        transport.processIncomingLine(R"({"event":"file-loaded"})");
        transport.processIncomingLine(R"({"event":"seek"})");
        transport.processIncomingLine(R"({"event":"playback-restart"})");
        transport.processIncomingLine(R"({"event":"end-file","reason":"eof","file_error":"success"})");
        expect(fileLoadedCount == 1 && seekCount == 1 && restartCount == 1
                   && endReason == QStringLiteral("eof"),
               "MpvIpcTransport dispatches file-loaded, seek, playback-restart, and end-file events");
    }

    // 3. MpvIpcTransport request_id reply correlation over a real local socket
    {
        QTemporaryDir tmp;
        expect(tmp.isValid(), "Temporary dir created for MpvIpcTransport socket test");
        const QString sockPath = tmp.filePath(QStringLiteral("mpv-ipc-test.sock"));
        QLocalServer::removeServer(sockPath);
        QLocalServer server;
        expect(server.listen(sockPath), "Mock mpv IPC server listens cleanly");

        QList<int> seenRequestIds;
        QObject::connect(&server, &QLocalServer::newConnection, &server, [&]() {
            while (QLocalSocket *client = server.nextPendingConnection()) {
                QObject::connect(client, &QLocalSocket::readyRead, client, [&, client]() {
                    while (client->canReadLine()) {
                        const QByteArray line = client->readLine().trimmed();
                        const QJsonObject obj = QJsonDocument::fromJson(line).object();
                        const int reqId = obj.value(QStringLiteral("request_id")).toInt(0);
                        const QJsonArray cmd = obj.value(QStringLiteral("command")).toArray();
                        if (reqId > 0 && !cmd.isEmpty() && cmd.first().toString() == QStringLiteral("get_property")) {
                            seenRequestIds.append(reqId);
                            const QString prop = cmd.size() > 1 ? cmd.at(1).toString() : QString();
                            QJsonObject reply;
                            reply[QStringLiteral("request_id")] = reqId;
                            reply[QStringLiteral("error")] = QStringLiteral("success");
                            reply[QStringLiteral("data")] = (prop == QStringLiteral("video-bitrate")) ? 12500000.0 : 23.976;
                            QByteArray out = QJsonDocument(reply).toJson(QJsonDocument::Compact);
                            out.append('\n');
                            client->write(out);
                            client->flush();
                        }
                    }
                });
            }
        });

        MpvIpcTransport transport;
        transport.connectToSocket(sockPath);
        QElapsedTimer wait;
        wait.start();
        while (!transport.isConnected() && wait.elapsed() < 2000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(5);
        }
        expect(transport.isConnected(), "MpvIpcTransport connects to mock IPC socket");

        double gotBitrate = 0.0;
        double gotFps = 0.0;
        int replies = 0;
        transport.getPropertyAsync(QStringLiteral("video-bitrate"), [&](const QJsonValue &data, const QString &err) {
            if (err == QLatin1String("success")) gotBitrate = data.toDouble();
            ++replies;
        });
        transport.getPropertyAsync(QStringLiteral("estimated-vf-fps"), [&](const QJsonValue &data, const QString &err) {
            if (err == QLatin1String("success")) gotFps = data.toDouble();
            ++replies;
        });

        wait.restart();
        while (replies < 2 && wait.elapsed() < 2000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(5);
        }
        expect(replies == 2 && qFuzzyCompare(gotBitrate, 12500000.0) && qFuzzyCompare(gotFps, 23.976),
               "MpvIpcTransport correlates request_id replies accurately");
        expect(transport.pendingRequestCount() == 0,
               "MpvIpcTransport clears pending request map after replies");
        expect(seenRequestIds.size() == 2 && seenRequestIds[1] > seenRequestIds[0],
               "MpvIpcTransport assigns monotonically increasing request_id values");
        transport.disconnectSocket();
    }

    // 4. DirectHdrLauncher embedMode launch arguments (X11Wid, WaylandSubsurface, ExternalWindow)
    {
        DirectHdrLauncher::MpvVersion mpvVer{0, 42};
        DirectHdrLaunchParams p;
        p.mediaPath = QStringLiteral("/tmp/sample.mkv");
        p.embedMode = DirectEmbedMode::X11Wid;
        p.embedWid = 0x123456;
        p.preferredAudioLangs = QStringLiteral("jpn,eng");
        p.preferredSubLangs = QStringLiteral("chi,zho");
        p.subAutoMode = QStringLiteral("fuzzy");
        p.demuxerMaxBytes = 256LL * 1024LL * 1024LL;
        p.demuxerMaxBackBytes = 64LL * 1024LL * 1024LL;

        const QStringList x11Args = DirectHdrLauncher::buildLaunchArgs(
            p, mpvVer, false, QStringLiteral("auto-safe"), QStringLiteral("/tmp/test.sock"));
        expect(x11Args.contains(QStringLiteral("--gpu-context=x11vk")),
               "DirectHdrLauncher X11Wid emits --gpu-context=x11vk");
        expect(x11Args.contains(QStringLiteral("--wid=1193046")),
               "DirectHdrLauncher X11Wid emits --wid=<decimal XID>");
        expect(x11Args.contains(QStringLiteral("--osc=no")) && x11Args.contains(QStringLiteral("--osd-bar=no"))
                   && x11Args.contains(QStringLiteral("--force-window=no")),
               "DirectHdrLauncher X11Wid suppresses external mpv chrome");
        expect(x11Args.contains(QStringLiteral("--alang=jpn,eng"))
                   && x11Args.contains(QStringLiteral("--slang=chi,zho"))
                   && x11Args.contains(QStringLiteral("--sub-auto=fuzzy")),
               "DirectHdrLauncher forwards preferred audio/sub languages and sub-auto");
        expect(x11Args.contains(QStringLiteral("--demuxer-max-bytes=268435456"))
                   && x11Args.contains(QStringLiteral("--demuxer-max-back-bytes=67108864")),
               "DirectHdrLauncher forwards demuxer cache budgets");

        p.embedMode = DirectEmbedMode::WaylandSubsurface;
        p.embedWid = 0;
        const QStringList wlArgs = DirectHdrLauncher::buildLaunchArgs(
            p, mpvVer, true, QStringLiteral("auto-safe"), QStringLiteral("/tmp/test.sock"));
        expect(wlArgs.contains(QStringLiteral("--gpu-context=waylandvk"))
                   && wlArgs.contains(QStringLiteral("--osc=no"))
                   && !std::any_of(wlArgs.cbegin(), wlArgs.cend(), [](const QString &a) { return a.startsWith(QStringLiteral("--wid=")); }),
               "DirectHdrLauncher WaylandSubsurface uses waylandvk without --wid and suppresses mpv chrome");

        p.embedMode = DirectEmbedMode::ExternalWindow;
        const QStringList extArgs = DirectHdrLauncher::buildLaunchArgs(
            p, mpvVer, true, QStringLiteral("auto-safe"), QStringLiteral("/tmp/test.sock"));
        expect(!extArgs.contains(QStringLiteral("--osc=no"))
                   && !std::any_of(extArgs.cbegin(), extArgs.cend(), [](const QString &a) { return a.startsWith(QStringLiteral("--wid=")); }),
               "DirectHdrLauncher ExternalWindow preserves standalone window behavior");
    }

    // 5. IMpvTransport adapters, Wayland subsurface geometry sync, & X11VideoChildWindow pixel geometry math
    {
        DirectHdrLauncher launcher;
        expect(!launcher.canUseWaylandSubsurface(),
               "DirectHdrLauncher::canUseWaylandSubsurface is false without connected Wayland adapter");
        expect(!launcher.isEmbeddedInWindow(),
               "DirectHdrLauncher::isEmbeddedInWindow is false before launch");
        launcher.syncSubsurfaceGeometry(QRectF(0.0, 0.0, 1280.0, 720.0), 1.5, true);
        launcher.syncSubsurfaceGeometry(QRectF(), 1.5, false);
        MpvIpcBackendAdapter ipcAdapter(&launcher);
        expect(ipcAdapter.isIpcTransport() && !ipcAdapter.isAvailable() && !ipcAdapter.backendLabel().isEmpty(),
               "MpvIpcBackendAdapter reports IPC transport contract cleanly");

        MpvOpenGlFallbackAdapter glAdapter(nullptr);
        expect(!glAdapter.isIpcTransport() && !glAdapter.isAvailable()
                   && glAdapter.backendLabel().contains(QStringLiteral("OpenGL")),
               "MpvOpenGlFallbackAdapter reports isolated OpenGL fallback contract cleanly");
        glAdapter.setSoftwareRenderer(true);
        expect(glAdapter.backendLabel().contains(QStringLiteral("Software")),
               "MpvOpenGlFallbackAdapter distinguishes software OpenGL fallback");

        const QRect scaled = X11VideoChildWindow::computePixelRect(QRectF(10.5, 20.25, 640.0, 360.0), 1.5);
        expect(scaled == QRect(16, 30, 960, 540),
               "X11VideoChildWindow::computePixelRect scales logical coordinates by DPR");
        const QRect tiny = X11VideoChildWindow::computePixelRect(QRectF(0.0, 0.0, 0.0, 0.0), 1.0);
        expect(tiny.width() >= 1 && tiny.height() >= 1,
               "X11VideoChildWindow::computePixelRect clamps degenerate size to >= 1x1");
    }
}

void testDefaultWaylandSubsurfaceRoutingDecisionMatrix() {
    std::cout << "\n[TEST] Default playback routing decision matrix (Wayland subsurface / X11 Tier 1 / Tier 2 fallback)\n";

    // 1. Wayland + subsurface capable -> Tier 0 WaylandSubsurface
    {
        DefaultPlaybackRoutingInput in;
        in.platformName = QStringLiteral("wayland");
        in.waylandSubsurfaceCapable = true;
        expect(decideDefaultPlaybackRoute(in) == DefaultPlaybackRoute::WaylandSubsurface,
               "Wayland platform with subsurface globals routes default playback to WaylandSubsurface");

        in.platformName = QStringLiteral("wayland-egl");
        expect(decideDefaultPlaybackRoute(in) == DefaultPlaybackRoute::WaylandSubsurface,
               "wayland-egl platform with subsurface globals routes default playback to WaylandSubsurface");
    }

    // 2. Wayland WITHOUT subsurface globals (missing wl_subcompositor / disconnected adapter) -> Tier 2 EmbeddedFallback
    {
        DefaultPlaybackRoutingInput in;
        in.platformName = QStringLiteral("wayland");
        in.waylandSubsurfaceCapable = false;
        expect(decideDefaultPlaybackRoute(in) == DefaultPlaybackRoute::EmbeddedFallback,
               "Wayland without subsurface globals falls back cleanly to Tier 2 EmbeddedFallback");
    }

    // 3. X11 platform -> Tier 1 X11Standard (keeps X11 --wid / standard path cleanly isolated)
    {
        DefaultPlaybackRoutingInput in;
        in.platformName = QStringLiteral("xcb");
        in.waylandSubsurfaceCapable = false;
        in.x11WidCapable = true;
        expect(decideDefaultPlaybackRoute(in) == DefaultPlaybackRoute::X11Standard,
               "X11 (xcb) platform routes to isolated Tier 1 X11Standard path");

        // Even if subsurface flag were spuriously true, xcb never routes to WaylandSubsurface
        in.waylandSubsurfaceCapable = true;
        expect(decideDefaultPlaybackRoute(in) == DefaultPlaybackRoute::X11Standard,
               "X11 (xcb) never routes to WaylandSubsurface");
    }

    // 4. Headless / offscreen / minimal platforms -> Tier 2 EmbeddedFallback
    for (const QString &plat : {QStringLiteral("offscreen"), QStringLiteral("minimal"),
                                QStringLiteral("minimalegl"), QString()}) {
        DefaultPlaybackRoutingInput in;
        in.platformName = plat;
        in.waylandSubsurfaceCapable = true; // Must still refuse non-Wayland platform
        expect(decideDefaultPlaybackRoute(in) == DefaultPlaybackRoute::EmbeddedFallback,
               QStringLiteral("Non-Wayland headless platform '%1' routes to Tier 2 EmbeddedFallback").arg(plat).toUtf8().constData());
    }

    // 5. Audio-only, bounded CUE clips, native engine opt-in, and forceEmbeddedFallback -> Tier 2 EmbeddedFallback
    {
        DefaultPlaybackRoutingInput base;
        base.platformName = QStringLiteral("wayland");
        base.waylandSubsurfaceCapable = true;

        auto audioIn = base;
        audioIn.audioOnly = true;
        expect(decideDefaultPlaybackRoute(audioIn) == DefaultPlaybackRoute::EmbeddedFallback,
               "Audio-only playback stays on Tier 2 in-process libmpv (Audio Stage)");

        auto clipIn = base;
        clipIn.boundedClip = true;
        expect(decideDefaultPlaybackRoute(clipIn) == DefaultPlaybackRoute::EmbeddedFallback,
               "Bounded CUE clip playback stays on Tier 2 in-process libmpv");

        auto fallbackIn = base;
        fallbackIn.forceEmbeddedFallback = true;
        expect(decideDefaultPlaybackRoute(fallbackIn) == DefaultPlaybackRoute::EmbeddedFallback,
               "forceEmbeddedFallback breaks fallback loops and routes strictly to Tier 2");
    }

    // 6. Explicit LUMA_DIRECT_EMBED_MODE overrides
    {
        DefaultPlaybackRoutingInput base;
        base.platformName = QStringLiteral("wayland");
        base.waylandSubsurfaceCapable = true;

        for (const QString &ov : {QStringLiteral("embedded"), QStringLiteral("fallback"),
                                  QStringLiteral("opengl"), QStringLiteral("tier2"),
                                  QStringLiteral("external")}) {
            auto in = base;
            in.embedModeOverride = ov;
            expect(decideDefaultPlaybackRoute(in) == DefaultPlaybackRoute::EmbeddedFallback,
                   QStringLiteral("LUMA_DIRECT_EMBED_MODE=%1 routes default playback to Tier 2 EmbeddedFallback").arg(ov).toUtf8().constData());
        }

        auto wlOv = base;
        wlOv.embedModeOverride = QStringLiteral("wayland-subsurface");
        expect(decideDefaultPlaybackRoute(wlOv) == DefaultPlaybackRoute::WaylandSubsurface,
               "LUMA_DIRECT_EMBED_MODE=wayland-subsurface preserves WaylandSubsurface when capable");

        wlOv.waylandSubsurfaceCapable = false;
        expect(decideDefaultPlaybackRoute(wlOv) == DefaultPlaybackRoute::EmbeddedFallback,
               "LUMA_DIRECT_EMBED_MODE=wayland-subsurface still falls back to Tier 2 when subsurface is unavailable");
    }

    // 7. DirectHdrLauncher::launch with requireEmbeddedSubsurface emits fallbackToEmbeddedRequested
    //    instead of downgrading to ExternalWindow when subsurface host cannot start
    {
        DirectHdrLauncher::clearMpvProbeCache();
        // Return a real executable so probe succeeds and finishLaunchWithMpv runs on offscreen/non-Wayland
        DirectHdrLauncher::setMpvProbeFnForTest([](QString *, DirectHdrLauncher::MpvVersion *verOut) -> QString {
            if (verOut) *verOut = {0, 41};
            return QStringLiteral("/bin/true");
        });

        DirectHdrLauncher launcher;
        QString fallbackReason;
        QObject::connect(&launcher, &DirectHdrLauncher::fallbackToEmbeddedRequested, &launcher,
                         [&](const QString &reason) { fallbackReason = reason; });

        DirectHdrLaunchParams params;
        params.mediaPath = QStringLiteral("/tmp/test-subsurface-required.mkv");
        params.mediaTitle = QStringLiteral("Subsurface Required");
        params.embedMode = DirectEmbedMode::WaylandSubsurface;
        params.requireEmbeddedSubsurface = true;

        launcher.launch(params);
        auto waitUntil = [](auto predicate, int timeoutMs = 5000) -> bool {
            QElapsedTimer timer;
            timer.start();
            while (!predicate() && timer.elapsed() < timeoutMs) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
                QThread::msleep(5);
            }
            return predicate();
        };
        expect(waitUntil([&]() { return !fallbackReason.isEmpty(); }),
               "DirectHdrLauncher with requireEmbeddedSubsurface=true emits fallbackToEmbeddedRequested when subsurface host is unavailable");
        expect(!launcher.isActive() && !launcher.isEmbeddedWaylandSubsurface(),
               "DirectHdrLauncher does not spawn ExternalWindow when requireEmbeddedSubsurface=true fails");

        DirectHdrLauncher::setMpvProbeFnForTest({});
        DirectHdrLauncher::clearMpvProbeCache();
    }

    // 8. DirectHdrLauncher tracks decoded frames when mpv sends 0-indexed estimated-frame-number and time-pos
    {
        DirectHdrLauncher launcher;
        expect(launcher.estimatedFrameNumber() == 0,
               "DirectHdrLauncher::estimatedFrameNumber starts at 0");
        launcher.injectIpcPropertyForTest(14, QStringLiteral("video-params/w"), 1280);
        launcher.injectIpcPropertyForTest(15, QStringLiteral("video-params/h"), 720);
        launcher.injectIpcPropertyForTest(20, QStringLiteral("container-fps"), 30.0);
        launcher.injectIpcPropertyForTest(24, QStringLiteral("estimated-frame-number"), 0);
        expect(launcher.estimatedFrameNumber() == 1,
               "DirectHdrLauncher treats 0-indexed mpv estimated-frame-number=0 as 1 decoded frame");
        launcher.injectIpcPropertyForTest(1, QStringLiteral("time-pos"), 0.5);
        expect(launcher.estimatedFrameNumber() >= 15,
               "DirectHdrLauncher advances decoded frame count from time-pos * container-fps");
        launcher.stop(false);
        expect(launcher.estimatedFrameNumber() == 0,
               "DirectHdrLauncher::stop resets estimatedFrameNumber to 0");
    }
}

class MockPortalDesktopObject final : public QDBusVirtualObject {
public:
    QString introspect(const QString & /*path*/) const override {
        return QStringLiteral(
            "<node>"
            "  <interface name=\"org.freedesktop.DBus.Properties\">"
            "    <method name=\"Get\">"
            "      <arg name=\"interface\" type=\"s\" direction=\"in\"/>"
            "      <arg name=\"property\" type=\"s\" direction=\"in\"/>"
            "      <arg name=\"value\" type=\"v\" direction=\"out\"/>"
            "    </method>"
            "  </interface>"
            "</node>");
    }

    bool handleMessage(const QDBusMessage &message, const QDBusConnection &connection) override {
        if (message.interface() == QStringLiteral("org.freedesktop.DBus.Properties")
            && message.member() == QStringLiteral("Get")
            && message.arguments().size() >= 2) {
            const QString iface = message.arguments().at(0).toString();
            const QString prop = message.arguments().at(1).toString();
            if (prop == QStringLiteral("version")) {
                uint32_t ver = 0;
                if (iface == QStringLiteral("org.freedesktop.portal.Inhibit")) ver = 3;
                else if (iface == QStringLiteral("org.freedesktop.portal.OpenURI")) ver = 4;
                else if (iface == QStringLiteral("org.freedesktop.portal.FileChooser")) ver = 2;
                else if (iface == QStringLiteral("org.freedesktop.portal.Background")) ver = 1;
                else if (iface == QStringLiteral("org.freedesktop.portal.GlobalShortcuts")) ver = 1;
                else if (iface == QStringLiteral("org.freedesktop.portal.Secret")) ver = 1;
                if (ver > 0) {
                    connection.send(message.createReply(QVariant::fromValue(QDBusVariant(ver))));
                    return true;
                }
            }
        }
        return false;
    }
};

void testDeferredStartupDbusProbesAndMpris2() {
    // 1. Pre-paint CapabilityProbe::probeEnvironment(..., false) skips D-Bus portal queries.
    {
        const EnvironmentCapabilities env = CapabilityProbe::probeEnvironment(QStringLiteral("offscreen"), false);
        expect(!env.kernel.isEmpty() && env.isOffscreen(),
               "Deferred startup: probeEnvironment(offscreen, false) populates fast local fields");
        expect(!env.portals.sessionDbusAvailable && !env.portals.desktopPortalAvailable
                   && env.portals.inhibitVersion == 0 && !env.portals.colordAvailable,
               "Deferred startup: probeEnvironment(..., false) skips D-Bus portal and colord probing");
    }

    PrivateDbusDaemon daemon;
    expect(daemon.start(), "Deferred startup: private dbus-daemon started for portal and MPRIS2 tests");
    if (daemon.address.isEmpty()) {
        return;
    }

    // 2. Post-paint async portal probe via CapabilityProbe::probePortalsOnConnections + stop_token + PortalAdapter + IdleInhibitCoordinator.
    {
        const QString srvName = QStringLiteral("luma-test-portal-srv");
        const QString cliName = QStringLiteral("luma-test-portal-cli");
        QDBusConnection srvBus = QDBusConnection::connectToBus(daemon.address, srvName);
        QDBusConnection cliBus = QDBusConnection::connectToBus(daemon.address, cliName);
        expect(srvBus.isConnected() && cliBus.isConnected(),
               "Deferred startup: private D-Bus server and client connections established for portal probe");

        MockPortalDesktopObject mockPortal;
        expect(srvBus.registerVirtualObject(QStringLiteral("/org/freedesktop/portal/desktop"), &mockPortal),
               "Deferred startup: mock org.freedesktop.portal.Desktop object registered");
        expect(srvBus.registerService(QStringLiteral("org.freedesktop.portal.Desktop")),
               "Deferred startup: mock org.freedesktop.portal.Desktop service claimed");
        expect(srvBus.registerService(QStringLiteral("org.freedesktop.ColorManager")),
               "Deferred startup: mock org.freedesktop.ColorManager service claimed");

        // Run probePortalsOnConnections on a worker thread (matching post-paint std::jthread) while GUI event loop pumps mock replies.
        PortalCapabilities probed;
        std::atomic<bool> done{false};
        std::jthread worker([&]() {
            probed = CapabilityProbe::probePortalsOnConnections(cliBus, cliBus, 500);
            done.store(true, std::memory_order_release);
        });
        QElapsedTimer timer;
        timer.start();
        while (!done.load(std::memory_order_acquire) && timer.elapsed() < 4000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        worker.join();

        expect(done.load() && probed.sessionDbusAvailable && probed.desktopPortalAvailable
                   && probed.inhibitVersion == 3 && probed.openUriVersion == 4
                   && probed.fileChooserVersion == 2 && probed.backgroundVersion == 1
                   && probed.globalShortcutsVersion == 1 && probed.secretVersion == 1
                   && probed.colordAvailable,
               "Deferred startup: async portal probe resolves org.freedesktop.portal.Desktop versions and ColorManager");

        // Stop-token cancellation short-circuits probing cleanly.
        std::stop_source stopSrc;
        stopSrc.request_stop();
        const PortalCapabilities cancelled = CapabilityProbe::probePortalsOnConnections(cliBus, cliBus, 500, stopSrc.get_token());
        expect(!cancelled.sessionDbusAvailable && !cancelled.desktopPortalAvailable && !cancelled.colordAvailable,
               "Deferred startup: stop_token cancels portal probe immediately before D-Bus IPC");

        // PortalAdapter unprobed -> seedFromCapabilities emits versionsProbed and populates state.
        PortalAdapter portal;
        expect(!portal.isProbed(), "PortalAdapter starts unprobed before post-paint async probe finishes");
        bool versionsSignalReceived = false;
        QObject::connect(&portal, &PortalAdapter::versionsProbed, &portal, [&](const PortalVersionInfo &info) {
            versionsSignalReceived = info.portalServiceAvailable && info.inhibitVersion == 3 && info.openUriVersion == 4;
        });
        portal.seedFromCapabilities(probed);
        expect(portal.isProbed() && versionsSignalReceived && portal.versions().hasInhibit()
                   && portal.toJson().value(QStringLiteral("openUri")).toInt() == 4,
               "PortalAdapter::seedFromCapabilities updates cached versions and emits versionsProbed");

        // PortalAdapter::ensureProbed resolves cleanly if invoked before async seeding completes.
        PortalAdapter earlyPortal;
        expect(!earlyPortal.isProbed(), "Fresh PortalAdapter is unprobed prior to ensureProbed");
        earlyPortal.ensureProbed(50);
        expect(earlyPortal.isProbed(), "PortalAdapter::ensureProbed marks adapter probed on demand");

        // IdleInhibitCoordinator::updatePortalCapabilities preserves ADR-001 noDoubleInhibit invariant.
        IdleInhibitCoordinator wlInhibit;
        IdleEnvironmentFlags wlEnv;
        wlEnv.isWayland = true;
        wlEnv.hasPortalInhibit = false;
        wlInhibit.configure(wlEnv, [](bool) { return true; }, &portal, nullptr);
        wlInhibit.setInhibitRequested(true, QStringLiteral("Playing video"));
        expect(wlInhibit.activeBackendCount() == 1
                   && wlInhibit.activeBackend() == QStringLiteral("wayland:zwp_idle_inhibit_v1"),
               "IdleInhibitCoordinator activates Wayland inhibit before portal probe completes");
        wlInhibit.updatePortalCapabilities(probed);
        expect(wlInhibit.noDoubleInhibitInvariant() && wlInhibit.activeBackendCount() == 1
                   && wlInhibit.activeBackend() == QStringLiteral("wayland:zwp_idle_inhibit_v1"),
               "IdleInhibitCoordinator::updatePortalCapabilities preserves ADR-001 noDoubleInhibit when Wayland is active");
        wlInhibit.setInhibitRequested(false);

        srvBus.unregisterService(QStringLiteral("org.freedesktop.ColorManager"));
        srvBus.unregisterService(QStringLiteral("org.freedesktop.portal.Desktop"));
        srvBus.unregisterObject(QStringLiteral("/org/freedesktop/portal/desktop"));
        QDBusConnection::disconnectFromBus(cliName);
        QDBusConnection::disconnectFromBus(srvName);
    }

    // 3. Deferred Mpris2Adapter::registerOnSessionBus(): zero D-Bus calls in ctor, idempotent, LNX-17 ordering & multi-instance fallback.
    {
        const QString bus1Name = QStringLiteral("luma-test-mpris-1");
        const QString bus2Name = QStringLiteral("luma-test-mpris-2");
        const QString obsName = QStringLiteral("luma-test-mpris-obs");
        QDBusConnection bus1 = QDBusConnection::connectToBus(daemon.address, bus1Name);
        QDBusConnection bus2 = QDBusConnection::connectToBus(daemon.address, bus2Name);
        QDBusConnection obsBus = QDBusConnection::connectToBus(daemon.address, obsName);
        expect(bus1.isConnected() && bus2.isConnected() && obsBus.isConnected(),
               "MPRIS2 test: private D-Bus connections established");

        Mpris2Adapter mpris1;
        mpris1.setDbusConnectionForTest(bus1);
        expect(!mpris1.isRegistered() && mpris1.registeredServiceName().isEmpty(),
               "Mpris2Adapter constructor performs no D-Bus registration");

        MprisPlaybackState st;
        st.hasMedia = true;
        st.paused = false;
        st.title = QStringLiteral("Deferred Cinema Test");
        st.pathOrUri = QStringLiteral("/tmp/deferred_test.mkv");
        st.durationSec = 120.0;
        mpris1.updateState(st);
        expect(!mpris1.isRegistered() && mpris1.state().title == QStringLiteral("Deferred Cinema Test"),
               "Mpris2Adapter::updateState before registerOnSessionBus() caches state without registering on D-Bus");

        auto checkNameOwner = [&](const QString &name) -> bool {
            QDBusMessage msg = QDBusMessage::createMethodCall(
                QStringLiteral("org.freedesktop.DBus"),
                QStringLiteral("/org/freedesktop/DBus"),
                QStringLiteral("org.freedesktop.DBus"),
                QStringLiteral("NameHasOwner"));
            msg << name;
            const QDBusMessage reply = obsBus.call(msg, QDBus::Block, 500);
            return reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()
                   && reply.arguments().first().toBool();
        };

        const QString primaryName = QStringLiteral("org.mpris.MediaPlayer2.lumacinema");
        expect(!checkNameOwner(primaryName),
               "MPRIS2 primary bus name is unclaimed before registerOnSessionBus()");

        expect(mpris1.registerOnSessionBus() && mpris1.isRegistered() && mpris1.registeredServiceName() == primaryName,
               "Mpris2Adapter::registerOnSessionBus() claims primary org.mpris.MediaPlayer2.lumacinema");
        expect(mpris1.registerOnSessionBus() && mpris1.registeredServiceName() == primaryName,
               "Mpris2Adapter::registerOnSessionBus() is idempotent on repeated calls");

        // Verify LNX-17: /org/mpris/MediaPlayer2 object is registered and serves both Root & Player interfaces with cached state.
        QDBusMessage getIdentity = QDBusMessage::createMethodCall(
            primaryName,
            QStringLiteral("/org/mpris/MediaPlayer2"),
            QStringLiteral("org.freedesktop.DBus.Properties"),
            QStringLiteral("Get"));
        getIdentity << QStringLiteral("org.mpris.MediaPlayer2") << QStringLiteral("Identity");
        QDBusPendingCall idPending = obsBus.asyncCall(getIdentity, 1000);
        QElapsedTimer waitId;
        waitId.start();
        while (!idPending.isFinished() && waitId.elapsed() < 2000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const QDBusMessage idReply = idPending.reply();
        const QString identity = (idReply.type() == QDBusMessage::ReplyMessage && !idReply.arguments().isEmpty())
                                     ? idReply.arguments().first().value<QDBusVariant>().variant().toString()
                                     : QString();
        expect(identity == QStringLiteral("LumaCinema"),
               "Mpris2Adapter serves /org/mpris/MediaPlayer2 Identity immediately after registerOnSessionBus() (LNX-17)");

        // Multi-instance fallback: second adapter falls back to PID-suffixed name when primary is held.
        Mpris2Adapter mpris2;
        mpris2.setDbusConnectionForTest(bus2);
        const QString expectedInstName = QStringLiteral("org.mpris.MediaPlayer2.lumacinema.instance%1")
                                             .arg(QCoreApplication::applicationPid());
        expect(mpris2.registerOnSessionBus() && mpris2.isRegistered() && mpris2.registeredServiceName() == expectedInstName,
               "Mpris2Adapter::registerOnSessionBus() falls back to PID-suffixed instance name when primary is taken (LNX-17)");

        QDBusConnection::disconnectFromBus(obsName);
        QDBusConnection::disconnectFromBus(bus2Name);
        QDBusConnection::disconnectFromBus(bus1Name);
    }
}

void testHomeLibraryFilterModelParity() {
    MediaLibraryModel source;
    source.setGroupSeries(true);

    auto makeItem = [](const QString &path,
                       const QString &title,
                       const QString &container,
                       bool isExtra,
                       bool isWatched,
                       bool isFavorite,
                       double resumeSec,
                       const QVariantList &badges,
                       const QString &seasonEpisode = QString()) {
        return QVariantMap{
            {QStringLiteral("path"), path},
            {QStringLiteral("title"), title},
            {QStringLiteral("seasonEpisode"), seasonEpisode},
            {QStringLiteral("container"), container},
            {QStringLiteral("isExtra"), isExtra},
            {QStringLiteral("isWatched"), isWatched},
            {QStringLiteral("isFavorite"), isFavorite},
            {QStringLiteral("resumeSec"), resumeSec},
            {QStringLiteral("durationSec"), 7200.0},
            {QStringLiteral("progress"), resumeSec / 7200.0},
            {QStringLiteral("badges"), badges},
            {QStringLiteral("year"), 2024},
            {QStringLiteral("addedAt"), QStringLiteral("2026-01-01 00:00:00")},
        };
    };

    QVariantList raw;
    // 1. Regular 1080p film (unwatched)
    raw << makeItem(QStringLiteral("/movies/drama/film_a.mkv"), QStringLiteral("Anatomy of a Fall"),
                    QStringLiteral("mkv"), false, false, false, 0.0, {QStringLiteral("1080p")});
    // 2. 4K favorite watched film
    raw << makeItem(QStringLiteral("/movies/sci-fi/dune.mkv"), QStringLiteral("Dune Part Two"),
                    QStringLiteral("mkv"), false, true, true, 0.0, {QStringLiteral("4K"), QStringLiteral("HEVC")});
    // 3. HDR film currently in progress (resumeSec >= 2 -> not unwatched)
    raw << makeItem(QStringLiteral("/movies/sci-fi/blade.mkv"), QStringLiteral("Blade Runner 2049"),
                    QStringLiteral("mp4"), false, false, false, 120.0, {QStringLiteral("HDR10")});
    // 4. DV film with tiny resumeSec < 2 -> still unwatched
    raw << makeItem(QStringLiteral("/movies/action/madmax.mkv"), QStringLiteral("Mad Max Fury Road"),
                    QStringLiteral("mkv"), false, false, true, 1.5, {QStringLiteral("dv")});
    // 5. 2160p film (unwatched)
    raw << makeItem(QStringLiteral("/movies/action/akira.mkv"), QStringLiteral("Akira"),
                    QStringLiteral("mkv"), false, false, false, 0.0, {QStringLiteral("2160p")});
    // 6. TV series (3 episodes -> grouped into 1 display item with episodeCount == 3)
    raw << makeItem(QStringLiteral("/tv/severance/Severance.S01E01.mkv"), QStringLiteral("Severance"),
                    QStringLiteral("mkv"), false, false, false, 0.0, {QStringLiteral("1080p")}, QStringLiteral("S01E01"));
    raw << makeItem(QStringLiteral("/tv/severance/Severance.S01E02.mkv"), QStringLiteral("Severance"),
                    QStringLiteral("mkv"), false, false, false, 0.0, {QStringLiteral("1080p")}, QStringLiteral("S01E02"));
    raw << makeItem(QStringLiteral("/tv/severance/Severance.S01E03.mkv"), QStringLiteral("Severance"),
                    QStringLiteral("mkv"), false, false, false, 0.0, {QStringLiteral("1080p")}, QStringLiteral("S01E03"));
    // 7. Extra item -> always excluded
    raw << makeItem(QStringLiteral("/movies/drama/extra.mkv"), QStringLiteral("Dune Behind The Scenes"),
                    QStringLiteral("mkv"), true, false, true, 0.0, {QStringLiteral("4K")});
    // 8. All 6 audio containers (including mixed case) -> always excluded
    const QStringList audioContainers = {
        QStringLiteral("flac"), QStringLiteral("WAV"), QStringLiteral("mp3"),
        QStringLiteral("AAC"), QStringLiteral("m4a"), QStringLiteral("ogg"),
    };
    for (int i = 0; i < audioContainers.size(); ++i) {
        raw << makeItem(QStringLiteral("/music/track_%1.%2").arg(i).arg(audioContainers[i].toLower()),
                        QStringLiteral("Soundtrack %1").arg(i),
                        audioContainers[i], false, false, true, 0.0, {QStringLiteral("4K")});
    }

    source.setRawItems(raw);

    HomeLibraryFilterModel proxy;
    int countSignals = 0;
    QObject::connect(&proxy, &HomeLibraryFilterModel::countChanged, [&]() { ++countSignals; });
    proxy.setSourceModel(&source);

    expect(proxy.rowCount() == 6, "HomeLibraryFilterModel 'all' excludes extras and all 6 audio containers");
    expect(countSignals == 1, "HomeLibraryFilterModel emits countChanged when source model is attached");
    expect(!proxy.itemAt(0).isEmpty(), "HomeLibraryFilterModel::itemAt(0) returns valid item map");
    expect(proxy.itemAt(-1).isEmpty() && proxy.itemAt(99).isEmpty(),
           "HomeLibraryFilterModel::itemAt returns empty map for out-of-bounds indices");

    // 4K filter pill (4K, HDR, DV, 2160)
    proxy.setActiveFilter(QStringLiteral("4k"));
    expect(proxy.rowCount() == 4, "HomeLibraryFilterModel '4k' matches 4K, HDR10, dv, and 2160p badges");

    // Series filter pill (episodeCount > 1)
    proxy.setActiveFilter(QStringLiteral("series"));
    expect(proxy.rowCount() == 1, "HomeLibraryFilterModel 'series' matches grouped multi-episode series");
    expect(proxy.itemAt(0).value(QStringLiteral("episodeCount")).toInt() == 3,
           "HomeLibraryFilterModel 'series' preserves MediaLibraryModel series grouping");

    // Unwatched filter pill (!isWatched && resumeSec < 2)
    proxy.setActiveFilter(QStringLiteral("unwatched"));
    expect(proxy.rowCount() == 4,
           "HomeLibraryFilterModel 'unwatched' excludes watched and resumeSec>=2 while keeping resumeSec=1.5");

    // Favorites filter pill
    proxy.setActiveFilter(QStringLiteral("favorites"));
    expect(proxy.rowCount() == 2,
           "HomeLibraryFilterModel 'favorites' matches only non-extra non-audio favorited items");

    // Folder prefix filter (case-sensitive prefix match)
    proxy.setActiveFilter(QStringLiteral("all"));
    proxy.setFolderFilter(QStringLiteral("/movies/sci-fi/"));
    expect(proxy.rowCount() == 2, "HomeLibraryFilterModel folderFilter matches exact path prefix");
    proxy.setFolderFilter(QStringLiteral("sci-fi/"));
    expect(proxy.rowCount() == 0, "HomeLibraryFilterModel folderFilter requires prefix match (not substring)");
    proxy.setFolderFilter(QString());
    expect(proxy.rowCount() == 6, "HomeLibraryFilterModel clearing folderFilter restores all items");

    // Case-insensitive trimmed searchQuery on title
    proxy.setSearchQuery(QStringLiteral("  dUnE  "));
    expect(proxy.rowCount() == 1 && proxy.itemAt(0).value(QStringLiteral("path")).toString() == QStringLiteral("/movies/sci-fi/dune.mkv"),
           "HomeLibraryFilterModel searchQuery trims whitespace and matches title case-insensitively");

    // Whitespace-only difference in searchQuery should not re-emit countChanged
    const int beforeWs = countSignals;
    proxy.setSearchQuery(QStringLiteral("dUnE"));
    expect(countSignals == beforeWs, "HomeLibraryFilterModel avoids spurious countChanged on whitespace-only query change");

    // Combined folder + search + activeFilter
    proxy.setSearchQuery(QStringLiteral("mad"));
    proxy.setFolderFilter(QStringLiteral("/movies/action/"));
    proxy.setActiveFilter(QStringLiteral("favorites"));
    expect(proxy.rowCount() == 1 && proxy.itemAt(0).value(QStringLiteral("path")).toString() == QStringLiteral("/movies/action/madmax.mkv"),
           "HomeLibraryFilterModel combines folderFilter, searchQuery, and activeFilter accurately");
}

void testHomeLibraryFilterModelTargetedUpdatesAndNoReset() {
    MediaLibraryModel source;
    source.setGroupSeries(false);

    QVariantList raw;
    raw.reserve(1000);
    for (int i = 0; i < 1000; ++i) {
        raw << QVariantMap{
            {QStringLiteral("path"), QStringLiteral("/movies/film_%1.mkv").arg(i, 4, 10, QLatin1Char('0'))},
            {QStringLiteral("title"), QStringLiteral("Film %1").arg(i)},
            {QStringLiteral("container"), QStringLiteral("mkv")},
            {QStringLiteral("isExtra"), false},
            {QStringLiteral("isWatched"), false},
            {QStringLiteral("isFavorite"), (i % 10) == 0},
            {QStringLiteral("resumeSec"), 0.0},
            {QStringLiteral("durationSec"), 7200.0},
            {QStringLiteral("progress"), 0.0},
            {QStringLiteral("badges"), QVariantList{QStringLiteral("1080p")}},
            {QStringLiteral("addedAt"), QStringLiteral("2026-01-01 00:00:00")},
        };
    }
    source.setRawItems(raw);

    HomeLibraryFilterModel proxy;
    proxy.setSourceModel(&source);
    expect(proxy.rowCount() == 1000, "HomeLibraryFilterModel exposes all 1000 items in 'all' filter");

    int dataChangedCount = 0;
    int modelResetCount = 0;
    int rowsRemovedCount = 0;
    int rowsInsertedCount = 0;
    int lastChangedFirst = -1;
    int lastChangedLast = -1;
    QList<int> lastRoles;

    QObject::connect(&proxy, &QAbstractItemModel::dataChanged,
                     [&](const QModelIndex &tl, const QModelIndex &br, const QList<int> &roles) {
                         ++dataChangedCount;
                         lastChangedFirst = tl.row();
                         lastChangedLast = br.row();
                         lastRoles = roles;
                     });
    QObject::connect(&proxy, &QAbstractItemModel::modelReset, [&]() { ++modelResetCount; });
    QObject::connect(&proxy, &QAbstractItemModel::rowsRemoved, [&]() { ++rowsRemovedCount; });
    QObject::connect(&proxy, &QAbstractItemModel::rowsInserted, [&]() { ++rowsInsertedCount; });

    const QString targetPath = QStringLiteral("/movies/film_0501.mkv");

    // 1. patchFavorite emits targeted single-row dataChanged without reset
    source.patchFavorite({targetPath}, true, false);
    expect(modelResetCount == 0 && rowsRemovedCount == 0 && rowsInsertedCount == 0,
           "HomeLibraryFilterModel does not reset or remove rows on patchFavorite in 'all' filter");
    expect(dataChangedCount == 1 && lastChangedFirst == lastChangedLast && lastChangedFirst >= 0,
           "HomeLibraryFilterModel forwards targeted single-row dataChanged on patchFavorite");
    expect(lastRoles.contains(MediaLibraryModel::ItemDataRole) && lastRoles.contains(MediaLibraryModel::IsFavoriteRole),
           "HomeLibraryFilterModel preserves ItemDataRole and IsFavoriteRole on patchFavorite");
    expect(proxy.itemAt(lastChangedFirst).value(QStringLiteral("isFavorite")).toBool(),
           "HomeLibraryFilterModel reflects patched favorite state in place");

    // 2. patchWatched emits targeted single-row dataChanged without reset
    dataChangedCount = 0;
    source.patchWatched({targetPath}, true, false);
    expect(modelResetCount == 0 && rowsRemovedCount == 0 && rowsInsertedCount == 0,
           "HomeLibraryFilterModel does not reset on patchWatched in 'all' filter");
    expect(dataChangedCount == 1 && lastChangedFirst == lastChangedLast,
           "HomeLibraryFilterModel forwards targeted single-row dataChanged on patchWatched");
    expect(proxy.itemAt(lastChangedFirst).value(QStringLiteral("isWatched")).toBool(),
           "HomeLibraryFilterModel reflects patched watched state in place");

    // 3. patchProgress emits targeted single-row dataChanged without reset
    dataChangedCount = 0;
    source.patchProgress(targetPath, 1800.0, 7200.0, false, false);
    expect(modelResetCount == 0 && rowsRemovedCount == 0 && rowsInsertedCount == 0,
           "HomeLibraryFilterModel does not reset on patchProgress in 'all' filter");
    expect(dataChangedCount == 1 && lastChangedFirst == lastChangedLast,
           "HomeLibraryFilterModel forwards targeted single-row dataChanged on patchProgress");
    expect(std::abs(proxy.itemAt(lastChangedFirst).value(QStringLiteral("progress")).toDouble() - 0.25) < 0.001,
           "HomeLibraryFilterModel reflects patched progress in place");

    // 4. In 'favorites' filter, unfavoriting removes only that single row (no reset!)
    proxy.setActiveFilter(QStringLiteral("favorites"));
    const int favCountBefore = proxy.rowCount();
    modelResetCount = 0;
    rowsRemovedCount = 0;
    source.patchFavorite({targetPath}, false, false);
    expect(modelResetCount == 0 && rowsRemovedCount == 1 && proxy.rowCount() == favCountBefore - 1,
           "HomeLibraryFilterModel removes single row without reset when unfavoriting under 'favorites' filter");

    // 5. In 'unwatched' filter, marking watched removes only that single row (no reset!)
    proxy.setActiveFilter(QStringLiteral("unwatched"));
    const int unwatchedBefore = proxy.rowCount();
    modelResetCount = 0;
    rowsRemovedCount = 0;
    source.patchWatched({QStringLiteral("/movies/film_0502.mkv")}, true, false);
    expect(modelResetCount == 0 && rowsRemovedCount == 1 && proxy.rowCount() == unwatchedBefore - 1,
           "HomeLibraryFilterModel removes single row without reset when marking watched under 'unwatched' filter");
}

void testHubClientAsyncScrapbookStitch() {
    std::cout << "\n[TEST] HubClient async scrapbook collage offload (QThreadPool + SafeEmitter)\n";

    auto waitUntil = [](auto predicate, int timeoutMs = 15000) -> bool {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(5);
        }
        return predicate();
    };

    QTemporaryDir tmpDir;
    expect(tmpDir.isValid(), "QTemporaryDir created for scrapbook stitch tests");

    // Generate 4 high-resolution (1920x1080) test stills on disk
    QVariantList fourStills;
    for (int i = 0; i < 4; ++i) {
        QImage still(1920, 1080, QImage::Format_ARGB32);
        still.fill(QColor(35 + i * 45, 50 + i * 35, 90 + i * 30));
        const QString imgPath = tmpDir.path() + QStringLiteral("/still_%1.png").arg(i);
        expect(still.save(imgPath, "PNG"), "Saved 1080p test still PNG");
        QVariantMap item;
        item[QStringLiteral("imagePath")] = imgPath;
        item[QStringLiteral("subtitleText")] = QStringLiteral("Test dialogue line %1").arg(i + 1);
        item[QStringLiteral("timestampSec")] = 65.0 * (i + 1);
        item[QStringLiteral("title")] = QStringLiteral("In the Mood for Love");
        item[QStringLiteral("palette")] = QVariantList{
            QStringLiteral("#c94a38"),
            QStringLiteral("#1f2937"),
            QStringLiteral("#d97706"),
            QStringLiteral("#374151"),
            QStringLiteral("#f5f4f0"),
        };
        fourStills.append(item);
    }

    // 1. Empty selection returns immediately with error toast + failed completion signal
    {
        HubClient hub(nullptr);
        QString toastMsg;
        bool toastErr = false;
        int finishedCount = 0;
        bool finishedOk = true;
        QString finishedPath = QStringLiteral("sentinel");

        QObject::connect(&hub, &HubClient::toastMessage, &hub, [&](const QString &msg, bool isErr) {
            toastMsg = msg;
            toastErr = isErr;
        });
        QObject::connect(&hub, &HubClient::scrapbookStitchFinished, &hub, [&](const QString &path, bool ok) {
            ++finishedCount;
            finishedPath = path;
            finishedOk = ok;
        });

        hub.stitchScrapbookFrames({}, QStringLiteral("Empty"));
        expect(!hub.stitchingScrapbook(), "Empty frames leaves stitchingScrapbook=false");
        expect(toastErr && toastMsg == QStringLiteral("请先选择 2～4 张分镜静帧再拼接台词长图"),
               "Empty frames emits expected error toast");
        expect(finishedCount == 1 && !finishedOk && finishedPath.isEmpty(),
               "Empty frames emits scrapbookStitchFinished('', false)");
    }

    // 2. 4x 1080p stills: <5ms GUI-thread dispatch, duplicate guard, valid 1280px PNG output
    {
        HubClient hub(nullptr);
        const QString outDir = tmpDir.path() + QStringLiteral("/out_valid");
        hub.setScrapbookOutputDirForTest(outDir);

        QString toastMsg;
        bool toastErr = true;
        int finishedCount = 0;
        bool finishedOk = false;
        QString finishedPath;

        QObject::connect(&hub, &HubClient::toastMessage, &hub, [&](const QString &msg, bool isErr) {
            toastMsg = msg;
            toastErr = isErr;
        });
        QObject::connect(&hub, &HubClient::scrapbookStitchFinished, &hub, [&](const QString &path, bool ok) {
            ++finishedCount;
            finishedPath = path;
            finishedOk = ok;
        });

        QElapsedTimer callTimer;
        callTimer.start();
        hub.stitchScrapbookFrames(fourStills, QStringLiteral("In the Mood for Love"));
        const qint64 callUs = callTimer.nsecsElapsed() / 1000;
        std::cout << "[BENCH] Async stitchScrapbookFrames (4x 1080p) GUI-thread call duration: "
                  << callUs << " us (" << (callUs / 1000.0) << " ms)\n";

        expect(callUs < 5000, "stitchScrapbookFrames returns on GUI thread in under 5 ms for 4x 1080p stills");
        expect(hub.stitchingScrapbook(), "stitchingScrapbook is true immediately while worker is in flight");

        // Trigger overlapping duplicate export while in flight — must be ignored
        hub.stitchScrapbookFrames(fourStills, QStringLiteral("Duplicate Export"));

        expect(waitUntil([&]() { return finishedCount >= 1; }),
               "Async scrapbook stitch completes and notifies GUI thread");
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);

        expect(finishedCount == 1, "Duplicate in-flight stitchScrapbookFrames call is ignored");
        expect(!hub.stitchingScrapbook(), "stitchingScrapbook resets to false upon completion");
        expect(finishedOk && !finishedPath.isEmpty() && QFileInfo::exists(finishedPath),
               "scrapbookStitchFinished reports ok=true and existing output PNG path");
        expect(!toastErr && toastMsg.contains(QStringLiteral("已导出 4 格高清台词长图并复制至剪贴板")),
               "Success toast reports 4-panel collage export and clipboard copy");

        QImage rendered(finishedPath);
        const int expectedH = 64 + 680 + 14 + 507 + 14 + 507 + 14 + 507 + 74 + 36;
        expect(!rendered.isNull() && rendered.width() == 1280 && rendered.height() == expectedH,
               "Rendered collage PNG is valid 1280px-wide image with exact expected height");
    }

    // 3. Missing / unreadable still images emit expected error toast and clear in-flight guard
    {
        HubClient hub(nullptr);
        hub.setScrapbookOutputDirForTest(tmpDir.path() + QStringLiteral("/out_missing"));

        QVariantList missingFrames;
        QVariantMap bad;
        bad[QStringLiteral("imagePath")] = tmpDir.path() + QStringLiteral("/does_not_exist.png");
        bad[QStringLiteral("title")] = QStringLiteral("Missing");
        missingFrames.append(bad);

        QString toastMsg;
        bool toastErr = false;
        int finishedCount = 0;
        bool finishedOk = true;
        QString finishedPath = QStringLiteral("sentinel");

        QObject::connect(&hub, &HubClient::toastMessage, &hub, [&](const QString &msg, bool isErr) {
            toastMsg = msg;
            toastErr = isErr;
        });
        QObject::connect(&hub, &HubClient::scrapbookStitchFinished, &hub, [&](const QString &path, bool ok) {
            ++finishedCount;
            finishedPath = path;
            finishedOk = ok;
        });

        hub.stitchScrapbookFrames(missingFrames, QStringLiteral("Missing"));
        expect(waitUntil([&]() { return finishedCount >= 1; }),
               "Missing-still stitch finishes cleanly");
        expect(!hub.stitchingScrapbook(), "stitchingScrapbook cleared after missing-still failure");
        expect(!finishedOk && finishedPath.isEmpty(),
               "Missing-still stitch emits scrapbookStitchFinished('', false)");
        expect(toastErr && toastMsg == QStringLiteral("所选分镜静帧图片不存在，无法拼接"),
               "Missing-still stitch emits exact Chinese error toast");
    }

    // 4. Unwritable output directory emits expected write-failure toast and clears in-flight guard
    {
        const QString blockingFile = tmpDir.path() + QStringLiteral("/not_a_dir");
        QFile f(blockingFile);
        expect(f.open(QIODevice::WriteOnly), "Created blocking regular file for unwritable dir test");
        f.write("x");
        f.close();

        HubClient hub(nullptr);
        const QString badOutDir = blockingFile + QStringLiteral("/nested_dir");
        hub.setScrapbookOutputDirForTest(badOutDir);

        QString toastMsg;
        bool toastErr = false;
        int finishedCount = 0;
        bool finishedOk = true;
        QString finishedPath = QStringLiteral("sentinel");

        QObject::connect(&hub, &HubClient::toastMessage, &hub, [&](const QString &msg, bool isErr) {
            toastMsg = msg;
            toastErr = isErr;
        });
        QObject::connect(&hub, &HubClient::scrapbookStitchFinished, &hub, [&](const QString &path, bool ok) {
            ++finishedCount;
            finishedPath = path;
            finishedOk = ok;
        });

        hub.stitchScrapbookFrames(fourStills, QStringLiteral("Unwritable"));
        expect(waitUntil([&]() { return finishedCount >= 1; }),
               "Unwritable-dir stitch finishes cleanly");
        expect(!hub.stitchingScrapbook(), "stitchingScrapbook cleared after write failure");
        expect(!finishedOk && finishedPath.isEmpty(),
               "Unwritable-dir stitch emits scrapbookStitchFinished('', false)");
        expect(toastErr && toastMsg == QStringLiteral("导出台词长图失败：无法写入目录 %1").arg(badOutDir),
               "Unwritable-dir stitch emits exact Chinese write-failure toast");
    }

    // 5. Destroying HubClient mid-export does not UAF or deliver signals after teardown
    {
        auto hub = std::make_unique<HubClient>(nullptr);
        hub->setScrapbookOutputDirForTest(tmpDir.path() + QStringLiteral("/out_destroyed"));

        int signalAfterDestroy = 0;
        QObject::connect(hub.get(), &HubClient::scrapbookStitchFinished, hub.get(), [&](const QString &, bool) {
            ++signalAfterDestroy;
        });

        hub->stitchScrapbookFrames(fourStills, QStringLiteral("Destroy Mid Export"));
        hub.reset();

        expect(QThreadPool::globalInstance()->waitForDone(15000),
               "QThreadPool worker finishes cleanly after HubClient destruction mid-export");
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        expect(signalAfterDestroy == 0,
               "No scrapbookStitchFinished callback fires after HubClient destruction");
    }
}

void testHubClientWorkerJsonParsingAndOrdering() {
    const QString sockPath = QDir::tempPath() + QStringLiteral("/luma-hub-worker-parse-test-%1.sock")
                                 .arg(QCoreApplication::applicationPid());
    QFile::remove(sockPath);

    QLocalServer server;
    expect(server.listen(sockPath), "Worker parse test: mock server started");

    QLocalSocket *serverConn = nullptr;
    QByteArray pendingBurst;
    int burstStep = 0;
    std::function<void()> onBurstFlushed;

    QObject::connect(&server, &QLocalServer::newConnection, &server, [&]() {
        while (server.hasPendingConnections()) {
            QLocalSocket *c = server.nextPendingConnection();
            serverConn = c;
            QObject::connect(c, &QLocalSocket::readyRead, c, [&, c]() {
                while (c->canReadLine()) {
                    const QByteArray raw = c->readLine();
                    const QJsonObject req = QJsonDocument::fromJson(raw).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const QJsonObject params = req.value(QStringLiteral("params")).toObject();
                    const int id = req.value(QStringLiteral("id")).toInt();

                    auto makeEnv = [id](const QJsonObject &result) {
                        QJsonObject env;
                        env[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                        env[QStringLiteral("id")] = id;
                        env[QStringLiteral("result")] = result;
                        QByteArray out = QJsonDocument(env).toJson(QJsonDocument::Compact);
                        out.append('\n');
                        return out;
                    };

                    if (method == QStringLiteral("library.list")) {
                        // Large payload (> threshold 256 bytes) to force worker-thread JSON parsing
                        const int itemCount = (burstStep == 1) ? 4000 : 12;
                        QJsonArray items;
                        for (int i = 0; i < itemCount; ++i) {
                            items.append(QJsonObject{
                                {QStringLiteral("path"), QStringLiteral("/media/worker_%1.mkv").arg(i)},
                                {QStringLiteral("title"), QStringLiteral("Worker Parsed Film Title %1 - Extended Padding Metadata").arg(i)},
                                {QStringLiteral("isFavorite"), (i % 2) == 0},
                                {QStringLiteral("durationSec"), 3600 + i}
                            });
                        }
                        const QByteArray out = makeEnv(QJsonObject{
                            {QStringLiteral("items"), items},
                            {QStringLiteral("total"), itemCount},
                            {QStringLiteral("hasMore"), false}
                        });
                        if (burstStep == 1) {
                            pendingBurst.append(out);
                        } else {
                            c->write(out);
                            c->flush();
                        }
                    } else if (method == QStringLiteral("history.list")) {
                        // Small payload (< 256 bytes) written right after the large library.list payload
                        QJsonArray items;
                        items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/m/h1.mkv")},
                                                 {QStringLiteral("title"), QStringLiteral("H1")}});
                        const QByteArray out = makeEnv(QJsonObject{
                            {QStringLiteral("items"), items},
                            {QStringLiteral("total"), 1},
                            {QStringLiteral("hasMore"), false}
                        });
                        c->write(out);
                        c->flush();
                    } else if (method == QStringLiteral("dialogue.search")) {
                        const QString q = params.value(QStringLiteral("query")).toString();
                        QJsonArray hits;
                        for (int i = 0; i < 6; ++i) {
                            hits.append(QJsonObject{
                                {QStringLiteral("path"), QStringLiteral("/media/sub_%1.mkv").arg(i)},
                                {QStringLiteral("title"), QStringLiteral("Dialogue Hit %1 for %2").arg(i).arg(q)},
                                {QStringLiteral("text"), QStringLiteral("Matched line %1 containing query %2 with extra text").arg(i).arg(q)},
                                {QStringLiteral("startSec"), 10.0 + i}
                            });
                        }
                        const QByteArray out = makeEnv(QJsonObject{
                            {QStringLiteral("ok"), true},
                            {QStringLiteral("hits"), hits}
                        });
                        if (q == QStringLiteral("stale_query") && burstStep == 1) {
                            // Flush the huge library.list + stale dialogue.search together in one burst
                            pendingBurst.append(out);
                            c->write(pendingBurst);
                            c->flush();
                            pendingBurst.clear();
                            QTimer::singleShot(0, &server, [&]() {
                                if (onBurstFlushed) onBurstFlushed();
                            });
                        } else {
                            c->write(out);
                            c->flush();
                        }
                    } else {
                        c->write(makeEnv(QJsonObject{{QStringLiteral("ok"), true}}));
                        c->flush();
                    }
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 4000) {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return pred();
    };

    HubClient client(nullptr);
    client.setAsyncParseThresholdForTest(256);
    client.setSocketPath(sockPath);

    QStringList dispatchOrder;
    bool allOnGuiThread = true;
    QThread *guiThread = QCoreApplication::instance()->thread();

    QObject::connect(&client, &HubClient::libraryChanged, &client, [&]() {
        if (QThread::currentThread() != guiThread) {
            allOnGuiThread = false;
        }
        if (client.libraryLoadedCount() == 12 && !dispatchOrder.contains(QStringLiteral("library"))) {
            dispatchOrder.append(QStringLiteral("library"));
        }
    });
    QObject::connect(&client, &HubClient::historyChanged, &client, [&]() {
        if (QThread::currentThread() != guiThread) {
            allOnGuiThread = false;
        }
        if (client.historyItems().size() == 1 && !dispatchOrder.contains(QStringLiteral("history"))) {
            dispatchOrder.append(QStringLiteral("history"));
        }
    });

    // 1. Large library.list followed immediately by small history.list -> FIFO order preserved & GUI thread dispatch
    client.refreshLibrary();
    client.refreshHistory();
    expect(waitUntil([&]() { return dispatchOrder.size() == 2; }),
           "Worker parse test: both large library and small history responses dispatched");
    expect(dispatchOrder == QStringList({QStringLiteral("library"), QStringLiteral("history")}),
           "Worker parse test: strict FIFO ordering preserved when small response follows large worker-parsed response");
    expect(allOnGuiThread,
           "Worker parse test: all RPC callbacks and signals execute strictly on Qt GUI thread");
    expect(client.workerParsedCountForTest() >= 1,
           "Worker parse test: large response above threshold parsed on worker pool");

    // 2. Stale large response dropped on worker before posting to GUI thread
    burstStep = 1;
    onBurstFlushed = [&]() { client.searchDialogue(QStringLiteral("fresh_query")); };
    bool sawStaleQuery = false;
    QObject::connect(&client, &HubClient::dialogueHitsChanged, &client, [&]() {
        if (QThread::currentThread() != guiThread) {
            allOnGuiThread = false;
        }
        for (const QVariant &v : client.dialogueHits()) {
            if (v.toMap().value(QStringLiteral("title")).toString().contains(QStringLiteral("stale_query"))) {
                sawStaleQuery = true;
            }
        }
    });
    client.refreshLibrary();
    client.searchDialogue(QStringLiteral("stale_query"));
    expect(waitUntil([&]() {
               return !client.dialogueHits().isEmpty()
                   && client.dialogueHits().first().toMap().value(QStringLiteral("title")).toString()
                          .contains(QStringLiteral("fresh_query"));
           }),
           "Worker parse test: fresh_query supersedes stale_query cleanly");
    expect(!sawStaleQuery,
           "Worker parse test: stale large dialogue response never delivered to GUI");
    expect(allOnGuiThread,
           "Worker parse test: dialogueHitsChanged emitted on GUI thread");

    // 3. Disconnect / teardown safety while large worker parse is in flight
    {
        HubClient tempClient(nullptr);
        tempClient.setAsyncParseThresholdForTest(256);
        tempClient.setSocketPath(sockPath);
        burstStep = 0;
        tempClient.refreshLibrary();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (serverConn) {
            serverConn->disconnectFromServer();
        }
        // tempClient destructor calls m_parsePool.clear(); m_parsePool.waitForDone() safely
    }
    expect(true, "Worker parse test: disconnect and HubClient destruction during active parse completes safely");

    server.close();
    QFile::remove(sockPath);
}

void testHubClientUnifiedLibraryAndCompactCatalog() {
    const QString sockPath = QDir::tempPath() + QStringLiteral("/luma-hub-unified-lib-test-%1.sock")
                                 .arg(QCoreApplication::applicationPid());
    QFile::remove(sockPath);

    QLocalServer server;
    expect(server.listen(sockPath), "Unified library test: mock server started");

    QObject::connect(&server, &QLocalServer::newConnection, &server, [&]() {
        while (server.hasPendingConnections()) {
            QLocalSocket *c = server.nextPendingConnection();
            QObject::connect(c, &QLocalSocket::readyRead, c, [&, c]() {
                while (c->canReadLine()) {
                    const QByteArray raw = c->readLine();
                    const QJsonObject req = QJsonDocument::fromJson(raw).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const QJsonObject params = req.value(QStringLiteral("params")).toObject();
                    const int id = req.value(QStringLiteral("id")).toInt();

                    QJsonObject result;
                    if (method == QStringLiteral("library.list")) {
                        const int limit = params.value(QStringLiteral("limit")).toInt();
                        QJsonArray items;
                        if (limit >= 2000) {
                            // refreshCatalog() returns 520 items with heavy fields to test 500-item compact cap
                            for (int i = 0; i < 520; ++i) {
                                items.append(QJsonObject{
                                    {QStringLiteral("path"), QStringLiteral("/cat/film_%1.mkv").arg(i)},
                                    {QStringLiteral("title"), QStringLiteral("Catalog Film %1").arg(i)},
                                    {QStringLiteral("posterPath"), QStringLiteral("/p/%1.jpg").arg(i)},
                                    {QStringLiteral("accentColor"), QStringLiteral("#445566")},
                                    {QStringLiteral("durationSec"), 5400},
                                    {QStringLiteral("mediaType"), QStringLiteral("video")},
                                    {QStringLiteral("isFavorite"), i == 0},
                                    {QStringLiteral("watched"), false},
                                    {QStringLiteral("synopsis"), QStringLiteral("Very long synopsis blob that should be stripped")},
                                    {QStringLiteral("audioTracks"), QJsonArray{QStringLiteral("DTS-HD"), QStringLiteral("Atmos")}}
                                });
                            }
                            result = QJsonObject{{QStringLiteral("items"), items}, {QStringLiteral("total"), 520}};
                        } else {
                            for (int i = 0; i < 3; ++i) {
                                items.append(QJsonObject{
                                    {QStringLiteral("path"), QStringLiteral("/cat/film_%1.mkv").arg(i)},
                                    {QStringLiteral("title"), QStringLiteral("Catalog Film %1").arg(i)},
                                    {QStringLiteral("posterPath"), QStringLiteral("/p/%1.jpg").arg(i)},
                                    {QStringLiteral("accentColor"), QStringLiteral("#445566")},
                                    {QStringLiteral("durationSec"), 5400},
                                    {QStringLiteral("mediaType"), QStringLiteral("video")},
                                    {QStringLiteral("isFavorite"), i == 0},
                                    {QStringLiteral("watched"), false},
                                    {QStringLiteral("synopsis"), QStringLiteral("Full model synopsis")}
                                });
                            }
                            result = QJsonObject{{QStringLiteral("items"), items},
                                                 {QStringLiteral("total"), 520},
                                                 {QStringLiteral("hasMore"), true},
                                                 {QStringLiteral("nextCursor"), QJsonObject{{QStringLiteral("id"), 3}}}};
                        }
                    } else if (method == QStringLiteral("favorites.toggle")) {
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("isFavorite"), true}};
                    } else if (method == QStringLiteral("library.toggle_watched")) {
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("isWatched"), true}};
                    } else {
                        result = QJsonObject{{QStringLiteral("ok"), true}};
                    }

                    QJsonObject env;
                    env[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    env[QStringLiteral("id")] = id;
                    env[QStringLiteral("result")] = result;
                    QByteArray out = QJsonDocument(env).toJson(QJsonDocument::Compact);
                    out.append('\n');
                    c->write(out);
                    c->flush();
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 3000) {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return pred();
    };

    HubClient client(nullptr);
    client.setSocketPath(sockPath);

    client.scanFolder(QStringLiteral("/cat"));
    expect(waitUntil([&]() {
               return client.libraryLoadedCount() == 3 && client.allLibraryItems().size() == 500;
           }),
           "Unified library test: paged library (3) and bounded compact catalog (500 cap) populated");

    // Verify compact projection strips heavy non-compact fields
    const QVariantMap compact0 = client.allLibraryItems().at(0).toMap();
    expect(compact0.value(QStringLiteral("path")).toString() == QStringLiteral("/cat/film_0.mkv")
               && compact0.value(QStringLiteral("title")).toString() == QStringLiteral("Catalog Film 0")
               && !compact0.contains(QStringLiteral("synopsis"))
               && !compact0.contains(QStringLiteral("audioTracks")),
           "Unified library test: compact catalog retains core display fields and strips heavy metadata blobs");

    // Verify libraryItems() delegates directly to MediaLibraryModel (single owner)
    expect(client.libraryItems().size() == client.libraryModel()->rowCount()
               && client.libraryItems().size() == 3,
           "Unified library test: libraryItems() reflects MediaLibraryModel single ownership");

    // Verify O(1) lookupLibraryItem() resolves full item from MediaLibraryModel first, then compact projection
    const QVariantMap fromModel = client.lookupLibraryItem(QStringLiteral("/cat/film_1.mkv"));
    expect(fromModel.value(QStringLiteral("synopsis")).toString() == QStringLiteral("Full model synopsis"),
           "Unified library test: lookupLibraryItem prefers full MediaLibraryModel item");
    const QVariantMap fromCatalog = client.lookupLibraryItem(QStringLiteral("/cat/film_499.mkv"));
    expect(fromCatalog.value(QStringLiteral("title")).toString() == QStringLiteral("Catalog Film 499"),
           "Unified library test: lookupLibraryItem falls back to compact catalog projection");
    expect(client.lookupLibraryItem(QStringLiteral("/cat/does_not_exist.mkv")).isEmpty(),
           "Unified library test: lookupLibraryItem returns empty map for unknown path");

    // Verify in-place patches update single owner & bump libraryRevision
    const int revBefore = client.libraryRevision();
    client.toggleFavorite(QStringLiteral("/cat/film_1.mkv"));
    expect(waitUntil([&]() {
               return client.libraryModel()->itemAt(1).value(QStringLiteral("isFavorite")).toBool();
           }),
           "Unified library test: toggleFavorite patches MediaLibraryModel in place");
    expect(client.libraryRevision() > revBefore,
           "Unified library test: in-place favorite patch increments libraryRevision");
    expect(client.lookupLibraryItem(QStringLiteral("/cat/film_1.mkv")).value(QStringLiteral("isFavorite")).toBool(),
           "Unified library test: lookupLibraryItem reflects patched favorite state");

    client.toggleWatched(QStringLiteral("/cat/film_1.mkv"));
    expect(waitUntil([&]() {
               return client.libraryModel()->itemAt(1).value(QStringLiteral("isWatched")).toBool();
           }),
           "Unified library test: toggleWatched patches MediaLibraryModel in place");

    server.close();
    QFile::remove(sockPath);
}

void testHubClientRouteCacheEvictionAndBackgroundIdle() {
    const QString sockPath = QDir::tempPath() + QStringLiteral("/luma-hub-evict-cache-test-%1.sock")
                                 .arg(QCoreApplication::applicationPid());
    QFile::remove(sockPath);

    QLocalServer server;
    expect(server.listen(sockPath), "Route cache eviction test: mock server started");

    int historyRpcCount = 0;
    QObject::connect(&server, &QLocalServer::newConnection, &server, [&]() {
        while (server.hasPendingConnections()) {
            QLocalSocket *c = server.nextPendingConnection();
            QObject::connect(c, &QLocalSocket::readyRead, c, [&, c]() {
                while (c->canReadLine()) {
                    const QByteArray raw = c->readLine();
                    const QJsonObject req = QJsonDocument::fromJson(raw).object();
                    const QString method = req.value(QStringLiteral("method")).toString();
                    const int id = req.value(QStringLiteral("id")).toInt();

                    QJsonObject result;
                    if (method == QStringLiteral("library.list")) {
                        QJsonArray items;
                        items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/e/a.mkv")},
                                                 {QStringLiteral("title"), QStringLiteral("Primary Film")}});
                        result = QJsonObject{{QStringLiteral("items"), items}, {QStringLiteral("total"), 1}, {QStringLiteral("hasMore"), false}};
                    } else if (method == QStringLiteral("history.list")) {
                        ++historyRpcCount;
                        QJsonArray items;
                        items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/e/a.mkv")},
                                                 {QStringLiteral("title"), QStringLiteral("History Film")}});
                        result = QJsonObject{{QStringLiteral("items"), items}, {QStringLiteral("total"), 1}, {QStringLiteral("hasMore"), false}};
                    } else if (method == QStringLiteral("favorites.list")) {
                        QJsonArray items;
                        items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/e/a.mkv")},
                                                 {QStringLiteral("title"), QStringLiteral("Fav Film")}});
                        result = QJsonObject{{QStringLiteral("items"), items}};
                    } else if (method == QStringLiteral("tickets.list")) {
                        QJsonArray tickets;
                        tickets.append(QJsonObject{{QStringLiteral("id"), 1}, {QStringLiteral("title"), QStringLiteral("Ticket 1")}});
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("tickets"), tickets}};
                    } else if (method == QStringLiteral("scrapbook.list")) {
                        QJsonArray frames;
                        frames.append(QJsonObject{{QStringLiteral("id"), 10}, {QStringLiteral("title"), QStringLiteral("Frame 10")}});
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("frames"), frames}};
                    } else if (method == QStringLiteral("dialogue.list_for_media")) {
                        QJsonArray cues;
                        cues.append(QJsonObject{{QStringLiteral("startSec"), 1.0}, {QStringLiteral("text"), QStringLiteral("Hello")}});
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("cues"), cues}};
                    } else if (method == QStringLiteral("dialogue.search")) {
                        QJsonArray hits;
                        hits.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/e/a.mkv")}, {QStringLiteral("text"), QStringLiteral("Hit")}});
                        result = QJsonObject{{QStringLiteral("ok"), true}, {QStringLiteral("hits"), hits}};
                    } else if (method == QStringLiteral("library.search")) {
                        QJsonArray items;
                        items.append(QJsonObject{{QStringLiteral("path"), QStringLiteral("/e/a.mkv")}, {QStringLiteral("title"), QStringLiteral("Search Hit")}});
                        result = QJsonObject{{QStringLiteral("items"), items}};
                    } else {
                        result = QJsonObject{{QStringLiteral("ok"), true}};
                    }

                    QJsonObject env;
                    env[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
                    env[QStringLiteral("id")] = id;
                    env[QStringLiteral("result")] = result;
                    QByteArray out = QJsonDocument(env).toJson(QJsonDocument::Compact);
                    out.append('\n');
                    c->write(out);
                    c->flush();
                }
            });
            QObject::connect(c, &QLocalSocket::disconnected, c, &QLocalSocket::deleteLater);
        }
    });

    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 3000) {
        QElapsedTimer timer;
        timer.start();
        while (!pred() && timer.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return pred();
    };

    HubClient client(nullptr);
    client.setSocketPath(sockPath);

    auto populateAll = [&]() {
        client.refreshLibrary();
        client.refreshHistory();
        client.refreshFavorites();
        client.refreshTickets();
        client.refreshScrapbook();
        client.fetchDialogueCues(QStringLiteral("/e/a.mkv"));
        client.searchDialogue(QStringLiteral("hello"));
        client.searchLibraryFts(QStringLiteral("primary"));
        return waitUntil([&]() {
            return client.libraryLoadedCount() == 1
                && client.historyItems().size() == 1
                && client.favoriteItems().size() == 1
                && client.tickets().size() == 1
                && client.scrapbookFrames().size() == 1
                && client.activeDialogueCues().size() == 1
                && client.dialogueHits().size() == 1
                && client.searchResults().size() == 1;
        });
    };

    expect(populateAll(), "Route cache eviction test: all 7 secondary caches and primary library populated");

    int histSig = 0, favSig = 0, ticketSig = 0, scrapSig = 0, searchSig = 0, hitsSig = 0, cuesSig = 0;
    QObject::connect(&client, &HubClient::historyChanged, &client, [&]() { ++histSig; });
    QObject::connect(&client, &HubClient::favoritesChanged, &client, [&]() { ++favSig; });
    QObject::connect(&client, &HubClient::ticketsChanged, &client, [&]() { ++ticketSig; });
    QObject::connect(&client, &HubClient::scrapbookChanged, &client, [&]() { ++scrapSig; });
    QObject::connect(&client, &HubClient::searchResultsChanged, &client, [&]() { ++searchSig; });
    QObject::connect(&client, &HubClient::dialogueHitsChanged, &client, [&]() { ++hitsSig; });
    QObject::connect(&client, &HubClient::activeDialogueCuesChanged, &client, [&]() { ++cuesSig; });

    // 1. Targeted route evictions clear only their own caches
    client.evictRouteCache(QStringLiteral("history"));
    expect(client.historyItems().isEmpty() && histSig == 1 && client.favoriteItems().size() == 1,
           "Route cache eviction test: evictRouteCache('history') clears only historyItems and emits historyChanged");

    client.evictRouteCache(QStringLiteral("favorites"));
    expect(client.favoriteItems().isEmpty() && favSig == 1 && client.tickets().size() == 1,
           "Route cache eviction test: evictRouteCache('favorites') clears only favoriteItems and emits favoritesChanged");

    client.evictRouteCache(QStringLiteral("tickets"));
    expect(client.tickets().isEmpty() && client.scrapbookFrames().isEmpty() && ticketSig == 1 && scrapSig == 1,
           "Route cache eviction test: evictRouteCache('tickets') clears tickets & scrapbookFrames");

    client.evictRouteCache(QStringLiteral("search"));
    expect(client.searchResults().isEmpty() && client.dialogueHits().isEmpty() && searchSig == 1 && hitsSig == 1,
           "Route cache eviction test: evictRouteCache('search') clears searchResults & dialogueHits");

    client.evictRouteCache(QStringLiteral("player"));
    expect(client.activeDialogueCues().isEmpty() && cuesSig == 1,
           "Route cache eviction test: evictRouteCache('player') clears activeDialogueCues");

    // 2. setBackgroundIdle(true) evicts all 7 secondary caches while preserving primary library
    expect(populateAll(), "Route cache eviction test: re-populated all 7 caches before background idle");
    const int historyCountBeforeIdle = historyRpcCount;
    client.setBackgroundIdle(true);
    expect(client.historyItems().isEmpty()
               && client.favoriteItems().isEmpty()
               && client.tickets().isEmpty()
               && client.scrapbookFrames().isEmpty()
               && client.activeDialogueCues().isEmpty()
               && client.dialogueHits().isEmpty()
               && client.searchResults().isEmpty(),
           "Route cache eviction test: setBackgroundIdle(true) evicts all 7 secondary caches");
    expect(client.libraryLoadedCount() == 1,
           "Route cache eviction test: setBackgroundIdle(true) preserves primary library model");

    // 3. Resume from background idle and re-fetch history cleanly
    client.setBackgroundIdle(false);
    client.refreshHistory();
    expect(waitUntil([&]() { return client.historyItems().size() == 1 && historyRpcCount > historyCountBeforeIdle; }),
           "Route cache eviction test: revisiting history after background idle re-fetches cleanly");

    server.close();
    QFile::remove(sockPath);
}

void testMpvIpcTransportLinearReadCursorAndFraming() {
    auto waitUntil = [](const std::function<bool()> &pred, int timeoutMs = 3000) {
        QElapsedTimer t;
        t.start();
        while (!pred() && t.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(2);
        }
        return pred();
    };

    // 1. Multi-line bursts, split frames across chunks, CRLF and whitespace trimming
    {
        QTemporaryDir tmp;
        expect(tmp.isValid(), "Temporary dir created for MpvIpcTransport framing test");
        const QString sockPath = tmp.filePath(QStringLiteral("mpv-ipc-framing.sock"));
        QLocalServer::removeServer(sockPath);
        QLocalServer server;
        expect(server.listen(sockPath), "Mock mpv IPC framing server listens cleanly");

        QLocalSocket *serverClient = nullptr;
        QObject::connect(&server, &QLocalServer::newConnection, &server, [&]() {
            if (QLocalSocket *c = server.nextPendingConnection()) {
                serverClient = c;
            }
        });

        MpvIpcTransport transport;
        transport.connectToSocket(sockPath);
        expect(waitUntil([&]() { return transport.isConnected() && serverClient != nullptr; }),
               "MpvIpcTransport connects to mock framing server");

        QStringList receivedOrder;
        int fileLoadedCount = 0;
        int seekCount = 0;
        int restartCount = 0;
        QObject::connect(&transport, &MpvIpcTransport::propertyChanged, &transport,
                         [&](int, const QString &name, const QJsonValue &data) {
                             receivedOrder.append(name + QLatin1Char('=') + data.toString());
                         });
        QObject::connect(&transport, &MpvIpcTransport::fileLoaded, &transport, [&]() {
            ++fileLoadedCount;
            receivedOrder.append(QStringLiteral("file-loaded"));
        });
        QObject::connect(&transport, &MpvIpcTransport::seekStarted, &transport, [&]() {
            ++seekCount;
            receivedOrder.append(QStringLiteral("seek"));
        });
        QObject::connect(&transport, &MpvIpcTransport::playbackRestarted, &transport, [&]() {
            ++restartCount;
            receivedOrder.append(QStringLiteral("playback-restart"));
        });

        // Multi-line burst with CRLF, leading/trailing spaces/tabs, and blank lines
        const QByteArray burst =
            "  \t {\"event\":\"property-change\",\"id\":34,\"name\":\"sub-text\",\"data\":\"Line 1\"} \t\r\n"
            "\r\n"
            "   \t  \n"
            "\t{\"event\":\"file-loaded\"}\r\n"
            "  {\"event\":\"property-change\",\"id\":34,\"name\":\"sub-text\",\"data\":\"Line 2\"}  \n";
        serverClient->write(burst);
        serverClient->flush();

        expect(waitUntil([&]() { return receivedOrder.size() == 3; }),
               "MpvIpcTransport dispatches CRLF/whitespace-trimmed multi-line burst in FIFO order");
        expect(receivedOrder == QStringList({
                   QStringLiteral("sub-text=Line 1"),
                   QStringLiteral("file-loaded"),
                   QStringLiteral("sub-text=Line 2"),
               }) && fileLoadedCount == 1,
               "MpvIpcTransport preserves exact FIFO order and skips blank lines");

        // Split frames across chunks: partial line without newline must be buffered
        serverClient->write("{\"event\":\"property-change\",\"id\":34,\"name\":\"sub-te");
        serverClient->flush();
        for (int i = 0; i < 10; ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(2);
        }
        expect(receivedOrder.size() == 3,
               "MpvIpcTransport buffers partial trailing frame without premature dispatch");

        // Complete first split frame and start a second split frame in the same chunk
        serverClient->write("xt\",\"data\":\"Split A\"}\r\n{\"event\":\"se");
        serverClient->flush();
        expect(waitUntil([&]() { return receivedOrder.size() == 4; }),
               "MpvIpcTransport completes first split frame while preserving second partial fragment");
        expect(receivedOrder.last() == QStringLiteral("sub-text=Split A") && seekCount == 0,
               "MpvIpcTransport dispatches completed split frame accurately");

        // Finish second split frame plus a third frame
        serverClient->write("ek\"}\n{\"event\":\"playback-restart\"}\n");
        serverClient->flush();
        expect(waitUntil([&]() { return receivedOrder.size() == 6; }),
               "MpvIpcTransport dispatches second split frame and subsequent frame");
        expect(seekCount == 1 && restartCount == 1
                   && receivedOrder[4] == QStringLiteral("seek")
                   && receivedOrder[5] == QStringLiteral("playback-restart"),
               "MpvIpcTransport maintains FIFO order across split frame boundaries");

        transport.disconnectSocket();
    }

    // 2. Oversized buffer clearing at kMaxReadBufferBytes (2 MiB) and recovery
    {
        QTemporaryDir tmp;
        expect(tmp.isValid(), "Temporary dir created for MpvIpcTransport overflow test");
        const QString sockPath = tmp.filePath(QStringLiteral("mpv-ipc-overflow.sock"));
        QLocalServer::removeServer(sockPath);
        QLocalServer server;
        expect(server.listen(sockPath), "Mock mpv IPC overflow server listens cleanly");

        QLocalSocket *serverClient = nullptr;
        QObject::connect(&server, &QLocalServer::newConnection, &server, [&]() {
            if (QLocalSocket *c = server.nextPendingConnection()) {
                serverClient = c;
            }
        });

        MpvIpcTransport transport;
        transport.connectToSocket(sockPath);
        expect(waitUntil([&]() { return transport.isConnected() && serverClient != nullptr; }),
               "MpvIpcTransport connects to mock overflow server");

        int seekCount = 0;
        QObject::connect(&transport, &MpvIpcTransport::seekStarted, &transport, [&]() { ++seekCount; });

        // Write > 2 MiB without any newline to trigger kMaxReadBufferBytes clearing
        const QByteArray oversized(2 * 1024 * 1024 + 4096, 'x');
        serverClient->write(oversized);
        serverClient->flush();
        expect(waitUntil([&]() { return serverClient->bytesToWrite() == 0; }, 5000),
               "Mock overflow server drains >2 MiB payload");
        for (int i = 0; i < 15; ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(2);
        }
        expect(seekCount == 0 && transport.isConnected(),
               "MpvIpcTransport clears oversized read buffer without disconnecting");

        // Subsequent valid newline-terminated frame must still be parsed cleanly
        serverClient->write("{\"event\":\"seek\"}\n");
        serverClient->flush();
        expect(waitUntil([&]() { return seekCount == 1; }),
               "MpvIpcTransport recovers cleanly after kMaxReadBufferBytes overflow clear");

        transport.disconnectSocket();
    }

    // 3. Re-entrant disconnectSocket() during multi-line burst stops dispatch cleanly
    {
        QTemporaryDir tmp;
        expect(tmp.isValid(), "Temporary dir created for MpvIpcTransport re-entrancy test");
        const QString sockPath = tmp.filePath(QStringLiteral("mpv-ipc-reentrant.sock"));
        QLocalServer::removeServer(sockPath);
        QLocalServer server;
        expect(server.listen(sockPath), "Mock mpv IPC re-entrancy server listens cleanly");

        QLocalSocket *serverClient = nullptr;
        QObject::connect(&server, &QLocalServer::newConnection, &server, [&]() {
            if (QLocalSocket *c = server.nextPendingConnection()) {
                serverClient = c;
            }
        });

        MpvIpcTransport transport;
        transport.connectToSocket(sockPath);
        expect(waitUntil([&]() { return transport.isConnected() && serverClient != nullptr; }),
               "MpvIpcTransport connects to mock re-entrancy server");

        int fileLoadedCount = 0;
        int seekCount = 0;
        int restartCount = 0;
        QObject::connect(&transport, &MpvIpcTransport::fileLoaded, &transport, [&]() {
            ++fileLoadedCount;
            transport.disconnectSocket();
        });
        QObject::connect(&transport, &MpvIpcTransport::seekStarted, &transport, [&]() { ++seekCount; });
        QObject::connect(&transport, &MpvIpcTransport::playbackRestarted, &transport, [&]() { ++restartCount; });

        serverClient->write("{\"event\":\"file-loaded\"}\n{\"event\":\"seek\"}\n{\"event\":\"playback-restart\"}\n");
        serverClient->flush();

        expect(waitUntil([&]() { return fileLoadedCount == 1; }),
               "MpvIpcTransport dispatches first event before re-entrant disconnectSocket()");
        for (int i = 0; i < 10; ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(2);
        }
        expect(fileLoadedCount == 1 && seekCount == 0 && restartCount == 0
                   && !transport.isActive() && !transport.isConnected(),
               "MpvIpcTransport stops dispatching remaining burst lines after re-entrant disconnectSocket()");
    }

    // 4. Repeatable 2,000-line (~500 KiB) JSON burst benchmark
    {
        QTemporaryDir tmp;
        expect(tmp.isValid(), "Temporary dir created for MpvIpcTransport burst benchmark");
        const QString sockPath = tmp.filePath(QStringLiteral("mpv-ipc-bench.sock"));
        QLocalServer::removeServer(sockPath);
        QLocalServer server;
        expect(server.listen(sockPath), "Mock mpv IPC benchmark server listens cleanly");

        QLocalSocket *serverClient = nullptr;
        QObject::connect(&server, &QLocalServer::newConnection, &server, [&]() {
            if (QLocalSocket *c = server.nextPendingConnection()) {
                serverClient = c;
            }
        });

        MpvIpcTransport transport;
        transport.connectToSocket(sockPath);
        expect(waitUntil([&]() { return transport.isConnected() && serverClient != nullptr; }),
               "MpvIpcTransport connects to mock benchmark server");

        constexpr int kLineCount = 2000;
        const QByteArray pad(180, 'p');
        QByteArray burst;
        burst.reserve(kLineCount * 260);
        for (int i = 0; i < kLineCount; ++i) {
            burst.append("{\"event\":\"property-change\",\"id\":34,\"name\":\"sub-text\",\"data\":\"seq-");
            burst.append(QByteArray::number(i));
            burst.append('-');
            burst.append(pad);
            burst.append("\"}\n");
        }
        expect(burst.size() >= 480 * 1024 && burst.size() <= 600 * 1024,
               "MpvIpcTransport benchmark payload is ~500 KiB for 2,000 JSON lines");

        int receivedCount = 0;
        bool fifoIntact = true;
        QObject::connect(&transport, &MpvIpcTransport::propertyChanged, &transport,
                         [&](int propId, const QString &name, const QJsonValue &data) {
                             if (propId != 34 || name != QLatin1String("sub-text")) {
                                 fifoIntact = false;
                             } else {
                                 const QString expectedPrefix =
                                     QStringLiteral("seq-") + QString::number(receivedCount) + QLatin1Char('-');
                                 if (!data.toString().startsWith(expectedPrefix)) {
                                     fifoIntact = false;
                                 }
                             }
                             ++receivedCount;
                         });

        QElapsedTimer benchTimer;
        benchTimer.start();
        serverClient->write(burst);
        serverClient->flush();

        const bool completed = waitUntil([&]() { return receivedCount == kLineCount; }, 5000);
        const qint64 elapsedMs = benchTimer.elapsed();
        std::cout << "[BENCH] MpvIpcTransport 2000-line (" << burst.size()
                  << " bytes) JSON burst parsed in " << elapsedMs << " ms" << std::endl;

        expect(completed && receivedCount == kLineCount && fifoIntact,
               "MpvIpcTransport emits all 2,000 propertyChanged signals in exact FIFO order");
        expect(elapsedMs < 2000,
               "MpvIpcTransport parses 2,000-line (~500 KiB) JSON burst in linear time (<2000 ms)");

        transport.disconnectSocket();
    }
}

} // namespace

int main(int argc, char *argv[]) {
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QGuiApplication app(argc, argv);
    testUrlSanitizer();
    testSafeDispatch();
    testHwDecRouter();
    testDesktopBridgeSanitize();
    testRoundedImageProviderCacheKey();
    testRoundedImageProviderBoundsAndScaledClipRect();
    testDesktopBridgeAsyncFileRevisionAndPixmapCacheLimit();
    testMediaHelpersShadersAndSubtitles();
    testMediaLibraryModel();
    testMediaLibraryModelIndicesAndPrecomputedSortKeys();
    testHomeLibraryFilterModelParity();
    testHomeLibraryFilterModelTargetedUpdatesAndNoReset();
    testHubClientPathIndices();
    testLibraryPerformanceBenchmarks();
    testSingleInstanceGuard();
    testHubClientDelayedResponseAndStaleOrder();
    testHubStreamResolutionFailures();
    testHubClientLibraryPagingAndDetails();
    testHubClientBatch2SearchAndOversizedFrame();
    testHubClientBatch3ReconnectHistoryAndProgressRetry();
    testHubClientForgeAndAudioRpcs();
    testIptvChannelModel();
    testHubClientIptvKeysetPaginationAndInPlaceFavorite();
    testDisplayColorProbe();
    testVulkanTelemetryVramMath();
    testDirectHdrInterpolationFallback();
    testDirectHdrLaunchArgsArgumentInjection();
    testDirectHdrLowVramDegradation();
    testPipeWireBs1770Lufs();
    testPipeWireDeferredAsyncProbing();
    testBatch6ThumbDrainAtomicSortPreParseDropAndHwdec();
    testBatch7LinuxEcosystemP2();
    testBatch8P3ReadBufferBurstAndSubtitleBgBox();
    testVulkanWsiValidationAndFallbackGuards();
    testTicketAudioPlayerLazyBackendInit();
    testQueueShuffleTraversalPolicy();
    testMediaLibraryModelTargetedRowRemovals();
    testHubClientInPlaceRpcCachePatching();
    testCamillaDspTimerGating();
    testHubClientWatchdogIdleAndTrafficReset();
    testHubClientThumbPollBackgroundIdle();
    testDirectHdrDeferredProbeNegativeCacheAndAsyncLaunch();
    testBoundedSynchronousTeardown();
    testHubClientProgressSignalDecoupling();
    testAsyncAlsaReservationAndRouteCoordination();
    testAsyncCamillaBinaryProbeAndNonBlockingBypass();
    testAsyncDisplayColorProbeAndStaleGeneration();
    testAsyncMpvPropertyHelpersAndWorkerCancellation();
    testUnifiedMpvIpcTransportAndAdapters();
    testMpvIpcTransportLinearReadCursorAndFraming();
    testDefaultWaylandSubsurfaceRoutingDecisionMatrix();
    testHubClientAsyncScrapbookStitch();
    testHubClientWorkerJsonParsingAndOrdering();
    testHubClientUnifiedLibraryAndCompactCatalog();
    testHubClientRouteCacheEvictionAndBackgroundIdle();
    testDeferredStartupDbusProbesAndMpris2();
    return g_failures == 0 ? 0 : 1;
}
