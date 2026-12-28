#include "audio/PipeWireController.hpp"
#include "backend/DirectHdrLauncher.hpp"
#include "core/DisplayColorProbe.hpp"
#include "core/HwDecRouter.hpp"
#include "core/MediaHelpers.hpp"
#include "core/MediaLibraryModel.hpp"
#include "core/RoundedImageProvider.hpp"
#include "core/SafeDispatch.hpp"
#include "core/SingleInstanceGuard.hpp"
#include "core/UrlSanitizer.hpp"
#include "gpu/VulkanTelemetry.hpp"
#include "ipc/HubClient.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QImage>
#include <QLocalServer>
#include <QLocalSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <chrono>
#include <cmath>
#include <iostream>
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
                                                 {QStringLiteral("total"), 4},
                                                 {QStringLiteral("hasMore"), false},
                                                 {QStringLiteral("nextCursor"), QJsonValue::Null}};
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
               !listRequests.first().contains(QStringLiteral("cursor")),
           "HubClient requests a lightweight summary cursor page with server sort parameters");
    expect(client.libraryModel()->rowCount() == 2 && modelResets == 1,
           "HubClient initial library page populates the model with one reset");

    client.loadMoreLibrary();
    expect(waitUntil([&]() { return client.libraryLoadedCount() == 4 && !client.libraryHasMore(); }, 2000),
           "HubClient loadMoreLibrary appends the next cursor page");
    expect(listRequests.size() == 2 &&
               listRequests.at(1).value(QStringLiteral("cursor")).toObject().value(QStringLiteral("id")).toInt() == 2,
           "HubClient sends the opaque nextCursor back for the following page");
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
}

} // namespace

int main(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    testUrlSanitizer();
    testSafeDispatch();
    testHwDecRouter();
    testDesktopBridgeSanitize();
    testRoundedImageProviderCacheKey();
    testMediaHelpersShadersAndSubtitles();
    testMediaLibraryModel();
    testSingleInstanceGuard();
    testHubClientDelayedResponseAndStaleOrder();
    testHubClientLibraryPagingAndDetails();
    testHubClientForgeAndAudioRpcs();
    testDisplayColorProbe();
    testVulkanTelemetryVramMath();
    testDirectHdrInterpolationFallback();
    testPipeWireBs1770Lufs();
    return g_failures == 0 ? 0 : 1;
}
