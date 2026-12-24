#include "core/HwDecRouter.hpp"
#include "core/MediaHelpers.hpp"
#include "core/MediaLibraryModel.hpp"
#include "core/SingleInstanceGuard.hpp"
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
#include <QTemporaryDir>
#include <QTimer>
#include <iostream>
#include <thread>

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

    const auto vp9Direct = HwDecRouter::decide(RenderBackendMode::CinemaDirectWaylandVk,
                                               QStringLiteral("vp9"), true, true);
    expect(vp9Direct.hwdecOption.startsWith(QStringLiteral("nvdec")),
           "HwDecRouter routes VP9 on NVIDIA Direct HDR to nvdec (not unsupported Vulkan Video)");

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

void testMediaHelpersShadersAndSubtitles() {
    expect(MediaHelpers::isSafeShaderFilename(QStringLiteral("Anime4K_Restore_CNN_M.glsl")),
           "MediaHelpers allows valid .glsl shader filename");
    expect(MediaHelpers::isSafeShaderFilename(QStringLiteral("FSRCNNX_x2_16-0-4-1.hook")),
           "MediaHelpers allows valid .hook shader filename");
    expect(!MediaHelpers::isSafeShaderFilename(QStringLiteral("../evil.glsl")),
           "MediaHelpers blocks path traversal in shader filename");
    expect(!MediaHelpers::isSafeShaderFilename(QStringLiteral("sub/Anime4K.glsl")),
           "MediaHelpers blocks subdirectories in shader filename");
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
    touch(QStringLiteral("Kaguya_EP01.jpn.srt"));

    const QStringList subs = MediaHelpers::discoverExternalSubtitles(videoPath);
    expect(subs.size() == 3, "MediaHelpers discovers subtitles in both Subs/<stem>/ and parent dir");
    expect(subs.first().endsWith(QStringLiteral("简体双语.ass")),
           "MediaHelpers sorts Simplified Chinese ASS first in discovery results");

    // Synced .lrc lyrics parsing (BOM, offset, multi-timestamp expansion, chronological sort)
    const QString lrcSample = QString::fromUtf8(
        "\xEF\xBB\xBF[ar:Luma]\n"
        "[offset:500]\n"
        "[00:10.50][01:05.00]Chorus Line\n"
        "[00:02.00]Intro Line\n");
    const QVariantList lyrics = MediaHelpers::parseLrcText(lrcSample);
    expect(lyrics.size() == 3, "MediaHelpers::parseLrcText expands multi-timestamp LRC lines");
    expect(lyrics.at(0).toMap().value(QStringLiteral("text")).toString() == QStringLiteral("Intro Line") &&
               qFuzzyCompare(lyrics.at(0).toMap().value(QStringLiteral("timeSec")).toDouble(), 1.5),
           "MediaHelpers::parseLrcText applies [offset:ms] and sorts chronologically");
    expect(lyrics.at(2).toMap().value(QStringLiteral("text")).toString() == QStringLiteral("Chorus Line") &&
               qFuzzyCompare(lyrics.at(2).toMap().value(QStringLiteral("timeSec")).toDouble(), 64.5),
           "MediaHelpers::parseLrcText preserves expanded second chorus timestamp");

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
}

} // namespace

int main(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    testUrlSanitizer();
    testHwDecRouter();
    testDesktopBridgeSanitize();
    testMediaHelpersShadersAndSubtitles();
    testMediaLibraryModel();
    testSingleInstanceGuard();
    testHubClientDelayedResponseAndStaleOrder();
    return g_failures == 0 ? 0 : 1;
}
