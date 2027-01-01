#include "video/native/NativePlaceboRenderer.hpp"
#include "video/native/NativeVideoEngine.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <cmath>
#include <iostream>
#include <limits>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
}

namespace {
int checks = 0;
int failures = 0;
void expect(bool condition, const char *message) {
    ++checks;
    if (!condition) { ++failures; std::cerr << "FAIL: " << message << '\n'; }
}
bool waitUntil(const std::function<bool()> &condition, int timeout = 5000) {
    QElapsedTimer elapsed;
    elapsed.start();
    while (!condition() && elapsed.elapsed() < timeout) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    return condition();
}
void idleWait(int milliseconds) {
    QEventLoop loop;
    QTimer::singleShot(milliseconds, &loop, &QEventLoop::quit);
    loop.exec();
}
int fileDescriptors() { return QDir(QStringLiteral("/proc/self/fd")).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size(); }
bool ffmpeg(const QStringList &arguments) {
    QProcess process;
    QProcessEnvironment environment;
    for (const auto *key : {"PATH", "HOME", "LANG", "LC_ALL"})
        if (qEnvironmentVariableIsSet(key)) environment.insert(QString::fromLatin1(key), qEnvironmentVariable(key));
    process.setProcessEnvironment(environment);
    process.start(QStringLiteral("ffmpeg"), QStringList{QStringLiteral("-hide_banner"), QStringLiteral("-loglevel"), QStringLiteral("error"),
        QStringLiteral("-nostdin"), QStringLiteral("-y"), QStringLiteral("-threads"), QStringLiteral("1"),
        QStringLiteral("-filter_threads"), QStringLiteral("1")} + arguments);
    const bool finished = process.waitForFinished(15000);
    if (!finished || process.exitCode() != 0) std::cerr << process.readAllStandardError().constData();
    return finished && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
}
luma::MediaOpenRequest requestFor(const QString &path, double position = 0.0) {
    luma::MediaOpenRequest request;
    request.targetUri = path;
    request.startPositionSec = position;
    return request;
}
struct SurfaceObserver {
    int fresh = 0;
    int subtitleFrames = 0;
    uint64_t serial = 0;
    bool retain = false;
    bool retainClones = false;
    std::vector<std::shared_ptr<const luma::NativeVideoFrame>> retained;
    std::vector<std::shared_ptr<AVFrame>> clones;
    void attach(luma::NativeVideoEngine &engine) {
        QObject::connect(&engine, &luma::NativeVideoEngine::frameRequested, &engine, [this, &engine] {
            const auto snapshot = engine.bridge()->snapshot();
            if (!snapshot.frame) return;
            const auto &frame = *snapshot.frame;
            expect(frame.frame && frame.frame->data[0] && frame.lease && frame.bytes > 0, "Scheduled frame owns real FFmpeg planes and budget lease");
            expect(frame.generation == snapshot.generation, "Surface accepts only the current scheduling generation");
            if (serial != frame.serial) {
                ++fresh;
                serial = frame.serial;
                if (retain) retained.push_back(snapshot.frame);
                if (retainClones) {
                    auto clone = std::shared_ptr<AVFrame>(av_frame_clone(frame.frame.get()), [](AVFrame *value) { av_frame_free(&value); });
                    expect(clone && clone->opaque_ref, "Real AVFrame clones retain the native lifetime lease");
                    clones.push_back(std::move(clone));
                }
                if (!frame.subtitle.isNull()) ++subtitleFrames;
            }
            engine.bridge()->reportRendered(snapshot.generation, frame.serial, snapshot.settings.revision,
                                            luma::VideoEngineKind::PlaceboOpenGlNative, frame.color());
        });
    }
};
void videoLifecycle(const QString &path) {
    luma::NativeVideoEngine engine;
    SurfaceObserver surface;
    surface.attach(engine);
    int opened = 0;
    int finished = 0;
    int sought = 0;
    QObject::connect(&engine, &luma::NativeVideoEngine::mediaOpened, &engine, [&] { ++opened; });
    QObject::connect(&engine, &luma::NativeVideoEngine::finished, &engine, [&] { ++finished; });
    QObject::connect(&engine, &luma::NativeVideoEngine::seekCompleted, &engine, [&](double) { ++sought; });
    expect(engine.openMedia(requestFor(path)), "Real video opens asynchronously through IVideoEngine");
    expect(waitUntil([&] { return opened == 1 && engine.position() > 0.25; }), "Monotonic scheduler starts after surface acknowledgement");
    expect(engine.currentStreamSpec().width == 160 && engine.currentStreamSpec().height == 90, "Decoder metadata reaches the engine seam");
    expect(!engine.supportsDolbyVisionP7() && engine.supportsLibplacebo() && !engine.supportsVulkanDirectSurface(), "Native capability boundaries remain explicit");
    engine.setPaused(true);
    idleWait(100);
    const auto paused = engine.diagnostics();
    auto pausedFrame = engine.bridge()->snapshot().frame;
    idleWait(350);
    const auto still = engine.diagnostics();
    expect(!still.value(QStringLiteral("schedulerTimerActive")).toBool(), "Paused native engine has no scheduling timer");
    expect(still.value(QStringLiteral("schedulerWakeups")) == paused.value(QStringLiteral("schedulerWakeups")), "Paused native engine does not poll the GUI");
    expect(still.value(QStringLiteral("decodedFrames")) == paused.value(QStringLiteral("decodedFrames")), "Paused worker does not keep decoding");
    expect(engine.bridge()->snapshot().frame == pausedFrame && std::abs(engine.position() - paused.value(QStringLiteral("position")).toDouble()) < 0.001, "Pause retains one real frame and a continuous frozen clock");
    const auto beforeSettings = engine.bridge()->renderSettingsDiagnostics();
    expect(beforeSettings.value(QStringLiteral("sceneGraphEngine")).toString() == QStringLiteral("libplacebo_native_opengl"),
        "Scene graph diagnostics identify the engine that acknowledged the frame");
    luma::NativeRenderSettings settings;
    settings.toneMapping = QStringLiteral("bt2390");
    engine.setRenderSettings(settings);
    const auto afterSettings = engine.bridge()->renderSettingsDiagnostics();
    expect(afterSettings.value(QStringLiteral("requestedToneMapping")).toString() == settings.toneMapping
        && afterSettings.value(QStringLiteral("requestedRevision")).toULongLong()
            == beforeSettings.value(QStringLiteral("requestedRevision")).toULongLong() + 1
        && afterSettings.value(QStringLiteral("sceneGraphRevision"))
            == afterSettings.value(QStringLiteral("requestedRevision")),
        "A settings redraw acknowledges the new revision on a paused frame");
    expect(engine.diagnostics().value(QStringLiteral("presentedFrames"))
            == still.value(QStringLiteral("presentedFrames")),
        "Recoloring a paused frame does not count as a new video frame");
    const auto oldGeneration = engine.bridge()->snapshot().generation;
    engine.seekAbsolute(1.25);
    expect(waitUntil([&] { return sought == 1 && engine.bridge()->renderReady(); }), "Paused seek decodes and acknowledges a real preview");
    auto soughtFrame = engine.bridge()->snapshot().frame;
    expect(soughtFrame && soughtFrame->generation != oldGeneration && soughtFrame->pts + soughtFrame->duration > 1.25, "Seek discards stale and pre-target frames");
    expect(engine.paused() && std::abs(engine.position() - 1.25) < 0.001, "Seek preserves paused position");
    engine.bridge()->reportFailure(oldGeneration, QStringLiteral("stale failure"));
    idleWait(20);
    expect(engine.error().isEmpty(), "Stale render failure cannot kill the new generation");
    for (const double target : {0.2, 0.4, 0.8, 1.1, 1.6}) engine.seekAbsolute(target);
    expect(waitUntil([&] { return sought >= 2 && engine.bridge()->renderReady(); }), "Coalesced seeks complete the latest generation");
    expect(std::abs(engine.position() - 1.6) < 0.001, "Latest seek wins without asynchronous state overwrite");
    expect(!engine.selectAudioTrack(999) && !engine.selectSubtitleTrack(999), "Invalid tracks do not mutate active native playback");
    const auto validGeneration = engine.bridge()->snapshot().generation;
    engine.seekAbsolute(std::numeric_limits<double>::quiet_NaN());
    engine.seekAbsolute(-1);
    expect(engine.bridge()->snapshot().generation == validGeneration, "Invalid seeks leave the current session unchanged");
    engine.setPaused(false);
    expect(waitUntil([&] { return finished == 1 || !engine.error().isEmpty(); }), "Real video reaches deterministic EOF");
    expect(engine.error().isEmpty() && engine.eofReached() && engine.paused() && std::abs(engine.position() - 3.0) < 0.06, "EOF holds the final frame with an honest end position");
    expect(!engine.diagnostics().value(QStringLiteral("schedulerTimerActive")).toBool(), "EOF disarms the scheduler");
    {
        const auto endSnapshot = engine.bridge()->snapshot();
        engine.bridge()->reportInvalidated(endSnapshot.generation);
        const auto invalidatedSettings = engine.bridge()->renderSettingsDiagnostics();
        expect(!invalidatedSettings.contains(QStringLiteral("sceneGraphEngine"))
            && !invalidatedSettings.contains(QStringLiteral("sceneGraphRevision"))
            && !invalidatedSettings.contains(QStringLiteral("sceneGraphFrameColor")),
            "Invalidated surface clears scene graph presentation diagnostics");
        expect(endSnapshot.frame != nullptr, "EOF snapshot retains the final presented frame");
        if (endSnapshot.frame) {
            engine.bridge()->reportRendered(endSnapshot.generation, endSnapshot.frame->serial, endSnapshot.settings.revision,
                                            luma::VideoEngineKind::PlaceboOpenGlNative, endSnapshot.frame->color());
        }
        idleWait(30);
    }
    expect(finished == 1 && !engine.diagnostics().value(QStringLiteral("schedulerTimerActive")).toBool(), "Late surface acknowledgement cannot repeat EOF or rearm its timer");
    engine.seekAbsolute(0);
    engine.setPaused(false);
    expect(waitUntil([&] { return engine.position() > 0.15 && !engine.eofReached(); }), "Replay clears EOF and restarts the real decoder");
    engine.stop();
    expect(!engine.hasMedia() && !engine.bridge()->snapshot().active && !engine.bridge()->snapshot().frame, "Stop clears bridge ownership and active session");
    pausedFrame.reset();
    soughtFrame.reset();
    expect(engine.diagnostics().value(QStringLiteral("ownedFrames")).toULongLong() == 0, "Stop retires all scheduler-owned frames");
    std::cout << "videoLifecycle " << QJsonDocument::fromVariant(engine.diagnostics()).toJson(QJsonDocument::Compact).constData() << '\n';
}
void backpressureAndCancellation(const QString &path) {
    luma::NativeVideoEngine engine;
    SurfaceObserver surface;
    surface.retain = true;
    surface.attach(engine);
    expect(engine.openMedia(requestFor(path)), "Backpressure fixture opens");
    expect(waitUntil([&] { return surface.retained.size() == luma::NativeFrameBudget::defaultFrameLimit; }), "Consumer-held frames fill the real ownership budget");
    const auto full = engine.diagnostics();
    idleWait(120);
    const auto blocked = engine.diagnostics();
    expect(blocked.value(QStringLiteral("decodedFrames")) == full.value(QStringLiteral("decodedFrames")), "Retained consumers block decode instead of bypassing the budget");
    expect(blocked.value(QStringLiteral("ownedFrames")).toULongLong() <= 10
        && blocked.value(QStringLiteral("ownedFrameBytes")).toULongLong() <= luma::NativeFrameBudget::defaultByteLimit, "Queued, pending and consumer-held frames remain bounded");
    expect(blocked.value(QStringLiteral("peakVideoQueueFrames")).toULongLong() <= 6, "The decoded queue has its own bounded admission");
    surface.retain = false;
    surface.retained.clear();
    expect(waitUntil([&] { return engine.diagnostics().value(QStringLiteral("decodedFrames")).toULongLong() > blocked.value(QStringLiteral("decodedFrames")).toULongLong(); }), "Final consumer release wakes a blocked decoder without polling");
    engine.stop();
    const int baseline = fileDescriptors();
    for (int cycle = 0; cycle < 20; ++cycle) {
        surface.serial = 0;
        expect(engine.openMedia(requestFor(path)), "Repeated real open succeeds");
        expect(waitUntil([&] { return engine.bridge()->renderReady(); }), "Repeated real frame arrives");
        engine.setPaused(true);
        engine.stop();
        expect(engine.diagnostics().value(QStringLiteral("ownedFrames")).toULongLong() == 0, "Reload/stop leaves no frame leases");
        expect(fileDescriptors() <= baseline, "Reload/stop leaves no descriptor growth");
    }
    QTcpServer server;
    expect(server.listen(QHostAddress::LocalHost, 0), "Stalled proxy fixture listens");
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        auto *socket = server.nextPendingConnection();
        QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket] {
            socket->readAll();
            socket->write("HTTP/1.1 200 OK\r\nContent-Length: 9999999\r\nContent-Type: video/x-matroska\r\n\r\n");
        });
    });
    auto stalled = requestFor(QStringLiteral("http://127.0.0.1:%1/stream/private-token").arg(server.serverPort()));
    stalled.confinedProxy = true;
    expect(engine.openMedia(stalled), "Confined stalled proxy starts on the worker");
    idleWait(120);
    QElapsedTimer cancellation;
    cancellation.start();
    engine.stop();
    expect(cancellation.elapsed() < 1500, "Cancellation interrupts stalled FFmpeg I/O and joins deterministically");
    server.close();
    for (auto *socket : server.findChildren<QTcpSocket *>()) delete socket;
    idleWait(30);
    expect(fileDescriptors() <= baseline, "Cancelled real proxy leaves no client/socket descriptors");
    std::cout << "backpressure FD " << baseline << " -> " << fileDescriptors() << "; stalled cancel " << cancellation.elapsed() << " ms\n";
}
void clonedConsumerOwnership(const QString &path) {
    luma::NativeVideoEngine engine;
    SurfaceObserver surface;
    surface.retainClones = true;
    surface.attach(engine);
    expect(engine.openMedia(requestFor(path)), "AVFrame clone ownership fixture opens");
    expect(waitUntil([&] { return surface.clones.size() == luma::NativeFrameBudget::defaultFrameLimit; }), "Library-style AVFrame clones fill the same bounded frame budget");
    engine.stop();
    expect(engine.diagnostics().value(QStringLiteral("ownedFrames")).toULongLong() == surface.clones.size(), "Cloned AVFrames remain charged after queue/bridge/engine stop");
    surface.retainClones = false;
    surface.serial = 0;
    expect(engine.openMedia(requestFor(path)), "Reload shares the consumer-pinned budget across generations");
    idleWait(120);
    expect(engine.diagnostics().value(QStringLiteral("decodedFrames")).toULongLong() == 0 && !engine.bridge()->renderReady(), "Reload cannot allocate past stale library-held frames");
    surface.clones.clear();
    expect(waitUntil([&] { return engine.bridge()->renderReady(); }), "Final AVFrame clone release wakes the new generation");
    engine.stop();
    expect(engine.diagnostics().value(QStringLiteral("ownedFrames")).toULongLong() == 0, "All cloned consumers and new decoder ownership retire exactly");
}
void audioAndTracks(const QString &path, const QString &delayed) {
    luma::NativeVideoEngine engine;
    engine.setAudioTarget(qEnvironmentVariable("LUMA_NATIVE_TEST_AUDIO_TARGET", QStringLiteral("auto")));
    SurfaceObserver surface;
    surface.attach(engine);
    int finished = 0;
    int seeks = 0;
    QObject::connect(&engine, &luma::NativeVideoEngine::finished, &engine, [&] { ++finished; });
    QObject::connect(&engine, &luma::NativeVideoEngine::seekCompleted, &engine, [&](double) { ++seeks; });
    expect(engine.openMedia(requestFor(path)), "Real FFmpeg/PCM/ASS media opens");
    expect(waitUntil([&] { return engine.position() > 0.3 || !engine.error().isEmpty(); }), "Actual PipeWire audible estimate drives video scheduling");
    expect(engine.error().isEmpty() && engine.mediaInfo().audioTracks.size() == 2 && engine.mediaInfo().subtitleTracks.size() == 1, "Audio/subtitle metadata and actual PCM reach the engine");
    expect(engine.diagnostics().value(QStringLiteral("audio")).toMap().value(QStringLiteral("ready")).toBool(), "PCM readiness requires real negotiated output");
    expect(surface.subtitleFrames > 0, "Real timed libass bitmaps travel with scheduled frames");
    engine.setPaused(true);
    idleWait(100);
    const auto paused = engine.diagnostics();
    idleWait(250);
    const auto still = engine.diagnostics();
    expect(paused.value(QStringLiteral("schedulerWakeups")) == still.value(QStringLiteral("schedulerWakeups")), "Paused audio-master scheduler has no GUI polling");
    expect(paused.value(QStringLiteral("audio")).toMap().value(QStringLiteral("processCallbacks"))
        == still.value(QStringLiteral("audio")).toMap().value(QStringLiteral("processCallbacks")), "Paused engine deactivates actual PCM processing");
    const int secondAudio = engine.mediaInfo().audioTracks[1].toMap().value(QStringLiteral("id")).toInt();
    expect(engine.selectAudioTrack(secondAudio), "Real audio track change uses a new decoder generation");
    expect(waitUntil([&] { return seeks == 1 && engine.bridge()->renderReady(); }), "Paused track change produces a real preview");
    expect(engine.mediaInfo().audioTrack == secondAudio && engine.paused(), "New audio track preserves paused state");
    expect(!engine.bridge()->snapshot().frame->subtitle.isNull(), "An ongoing cached subtitle survives audio-track seek");
    expect(engine.selectSubtitleTrack(-1), "Subtitle disable is a real worker command");
    expect(waitUntil([&] { return seeks == 2 && engine.bridge()->renderReady(); }), "Subtitle change retires old render generations");
    expect(engine.mediaInfo().subtitleTrack == -1 && engine.bridge()->snapshot().frame->subtitle.isNull(), "Disabled subtitles are actually absent");
    engine.seekAbsolute(2.1);
    expect(waitUntil([&] { return seeks == 3 && engine.bridge()->renderReady(); }), "PCM seek clears old queued and consumed audio");
    engine.setPaused(false);
    expect(waitUntil([&] { return finished == 1 || !engine.error().isEmpty(); }), "A/V playback drains video, resampler and actual PCM to EOF");
    expect(engine.error().isEmpty() && engine.eofReached() && std::abs(engine.position() - 3.0) < 0.08, "Audio-master EOF is continuous and bounded");
    std::cout << "audioLifecycle " << QJsonDocument::fromVariant(engine.diagnostics()).toJson(QJsonDocument::Compact).constData() << '\n';
    engine.stop();
    surface.serial = 0;
    expect(engine.openMedia(requestFor(path, 1.0)), "Initial subtitle resume opens a real decoder");
    engine.setPaused(true);
    expect(waitUntil([&] { return engine.bridge()->renderReady() || !engine.error().isEmpty(); }), "Bounded subtitle history rebuild creates a paused resume preview");
    expect(engine.error().isEmpty() && engine.bridge()->snapshot().frame && !engine.bridge()->snapshot().frame->subtitle.isNull(), "Initial nonzero resume restores an ongoing real subtitle");
    engine.stop();
    surface.serial = 0;
    expect(engine.openMedia(requestFor(delayed)), "Delayed real audio input opens");
    expect(waitUntil([&] { return finished == 2 || !engine.error().isEmpty(); }), "Known leading audio offset uses bounded real PCM silence and drains");
    expect(engine.error().isEmpty() && engine.position() >= 3.25 && engine.position() <= 3.5, "Leading silence preserves the source A/V timeline");
    engine.stop();
}
void failuresAndEarlySeek(const QString &path) {
    luma::NativeVideoEngine engine;
    SurfaceObserver surface;
    surface.attach(engine);
    int errors = 0;
    int seeks = 0;
    QObject::connect(&engine, &luma::NativeVideoEngine::failure, &engine, [&](const QString &) { ++errors; });
    QObject::connect(&engine, &luma::NativeVideoEngine::seekCompleted, &engine, [&](double) { ++seeks; });
    expect(engine.openMedia(requestFor(path)), "Early seek fixture starts");
    engine.seekAbsolute(1.0);
    engine.setPaused(true);
    expect(waitUntil([&] { return seeks == 1 || errors > 0; }), "Seek during open coalesces without cancelling initialization");
    expect(errors == 0 && engine.bridge()->renderReady() && std::abs(engine.position() - 1.0) < 0.001, "Early seek publishes only the requested generation");
    const auto generation = engine.bridge()->snapshot().generation;
    engine.bridge()->reportFailure(generation, QStringLiteral("actual surface failure"));
    engine.bridge()->reportFailure(generation, QStringLiteral("duplicate surface failure"));
    expect(waitUntil([&] { return errors == 1; }), "Render failure cancels playback exactly once");
    expect(!engine.hasMedia() && engine.error() == QLatin1String("actual surface failure"), "Failure leaves deterministic fallback state and reason");
    expect(engine.openMedia(requestFor(QStringLiteral("https://example.invalid/private?secret=value"))), "Unsupported remote request is diagnosed asynchronously");
    expect(waitUntil([&] { return errors == 2; }), "Direct remote media is not silently opened outside confinement");
    expect(!engine.error().contains(QStringLiteral("secret")) && !engine.error().contains(QStringLiteral("example.invalid")), "Native failure diagnostics never expose private input URI");
    expect(engine.openMedia(requestFor(path)) && waitUntil([&] { return engine.bridge()->renderReady(); }), "A new real generation recovers after failure");
    engine.applyHwdecOption(QStringLiteral("no"));
    expect(errors == 2 && engine.hasMedia() && engine.hwdecOption() == QLatin1String("no"),
        "applyHwdecOption(\"no\") preserves software decode without failure");
    {
        const auto diag = engine.diagnostics();
        const auto vd = diag.value(QStringLiteral("videoDecoder")).toMap();
        expect(diag.value(QStringLiteral("cpuDecode")).toBool() && !diag.value(QStringLiteral("zeroCopy")).toBool()
            && vd.value(QStringLiteral("mode")).toString() == QStringLiteral("software")
            && !vd.value(QStringLiteral("zeroCopy")).toBool()
            && !vd.value(QStringLiteral("pixelFormat")).toString().isEmpty(),
            "Software decode diagnostics report real runtime state");
    }
    engine.applyHwdecOption(QStringLiteral("auto"));
    expect(waitUntil([&] { return engine.bridge()->renderReady(); }) && errors == 2 && engine.hasMedia()
        && engine.hwdecOption() == QLatin1String("auto"),
        "applyHwdecOption(\"auto\") is accepted and falls back cleanly without Vulkan DMA-BUF");
    {
        const auto diag = engine.diagnostics();
        const auto vd = diag.value(QStringLiteral("videoDecoder")).toMap();
        expect(diag.value(QStringLiteral("cpuDecode")).toBool() && !diag.value(QStringLiteral("zeroCopy")).toBool()
            && vd.value(QStringLiteral("mode")).toString() == QStringLiteral("software")
            && vd.value(QStringLiteral("requestedOption")).toString() == QStringLiteral("auto"),
            "Headless auto hwdec never claims zero-copy and reports software mode");
    }
    engine.applyHwdecOption(QStringLiteral("vaapi"));
    expect(waitUntil([&] { return engine.bridge()->renderReady(); }) && errors == 2 && engine.hasMedia()
        && engine.hwdecOption() == QLatin1String("vaapi"),
        "applyHwdecOption(\"vaapi\") is accepted and falls back cleanly when Vulkan DMA-BUF is unavailable");
    engine.applyHwdecOption(QStringLiteral("vulkan"));
    expect(waitUntil([&] { return engine.bridge()->renderReady(); }) && errors == 2 && engine.hasMedia()
        && engine.hwdecOption() == QLatin1String("vulkan"),
        "applyHwdecOption(\"vulkan\") is accepted and falls back cleanly when Vulkan Video queues are unavailable");
    {
        const auto diag = engine.diagnostics();
        const auto vd = diag.value(QStringLiteral("videoDecoder")).toMap();
        expect(diag.value(QStringLiteral("cpuDecode")).toBool() && !diag.value(QStringLiteral("zeroCopy")).toBool()
            && vd.value(QStringLiteral("mode")).toString() == QStringLiteral("software")
            && vd.value(QStringLiteral("requestedOption")).toString() == QStringLiteral("vulkan"),
            "Headless vulkan hwdec never claims zero-copy and reports software fallback");
    }
    engine.applyHwdecOption(QStringLiteral("nvdec"));
    expect(errors == 3 && engine.error().contains(QStringLiteral("not implemented")), "Unimplemented nvdec backend explicitly triggers diagnosed fallback");
    expect(engine.openMedia(requestFor(path)) && waitUntil([&] { return engine.bridge()->renderReady(); }), "Engine recovers after unsupported hwdec fallback");
    engine.applyHwdecOption(QStringLiteral("vdpau"));
    expect(errors == 4 && engine.error().contains(QStringLiteral("not implemented")), "Unsupported vdpau backend explicitly triggers diagnosed fallback");
    engine.stop();
}

void frameBudgetAndPlaceboCache(const QString &videoPath) {
    // 1. 384 MiB default byte budget accommodates 8K 10-bit software queues + 0-byte hardware leases
    {
        luma::NativeFrameBudget budget;
        expect(budget.snapshot().byteLimit == 384 * 1024 * 1024,
            "NativeFrameBudget::defaultByteLimit is 384 MiB");
        constexpr size_t k8k10BitFrameBytes = 99532800; // 7680x4320 yuv420p10le (~95 MiB)
        constexpr size_t kPendingSoftwareReservation = luma::NativeMediaDecoder::maxFrameBytes + 16 * 1024 * 1024;
        auto f1 = budget.reserve(kPendingSoftwareReservation);
        expect(f1 && f1->shrinkTo(k8k10BitFrameBytes), "First 8K 10-bit software frame reserves and shrinks cleanly");
        auto f2 = budget.reserve(kPendingSoftwareReservation);
        expect(f2 && f2->shrinkTo(k8k10BitFrameBytes), "Second 8K 10-bit software frame reserves and shrinks cleanly");
        auto f3Pending = budget.reserve(kPendingSoftwareReservation);
        expect(f3Pending != nullptr, "Third in-flight 8K software reservation does not stall 384 MiB budget");
        f3Pending.reset();
        f2.reset();
        f1.reset();
        expect(budget.snapshot().bytes == 0 && budget.snapshot().frames == 0, "8K software leases retire cleanly");

        std::vector<std::shared_ptr<luma::NativeFrameBudget::Lease>> hwLeases;
        for (size_t i = 0; i < luma::NativeFrameBudget::defaultFrameLimit; ++i) {
            auto lease = budget.reserve(0);
            expect(lease != nullptr, "Zero-byte hardware lease succeeds up to defaultFrameLimit");
            hwLeases.push_back(std::move(lease));
        }
        expect(budget.snapshot().bytes == 0 && budget.snapshot().frames == luma::NativeFrameBudget::defaultFrameLimit,
            "Hardware leases occupy frame slots with 0 CPU budget bytes");
        expect(!budget.reserve(0), "Zero-byte hardware leases still enforce defaultFrameLimit");
        hwLeases.clear();
        expect(budget.snapshot().bytes == 0 && budget.snapshot().frames == 0, "Zero-byte hardware leases retire cleanly");
    }

    // 2. Persistent pl_cache save, reload, corrupt fallback, and unwritable fallback
    QTemporaryDir cacheRoot;
    expect(cacheRoot.isValid(), "Isolated XDG_CACHE_HOME temporary directory created for pl_cache tests");
    const bool hadXdgCache = qEnvironmentVariableIsSet("XDG_CACHE_HOME");
    const QByteArray prevXdgCache = qgetenv("XDG_CACHE_HOME");
    const auto restoreXdg = qScopeGuard([&] {
        if (hadXdgCache) qputenv("XDG_CACHE_HOME", prevXdgCache);
        else qunsetenv("XDG_CACHE_HOME");
    });

    std::atomic<bool> cancelled{false};
    luma::NativeMediaDecoder decoder(cancelled);
    expect(decoder.open(requestFor(videoPath)), "pl_cache test decodes real video fixture");
    auto frame = std::make_shared<luma::NativeVideoFrame>();
    luma::NativeAudioChunk audio;
    expect(decoder.next(*frame, audio) == luma::NativeMediaDecoder::Result::Video && frame->frame,
        "pl_cache test produces real AVFrame");
    frame->generation = 1;
    luma::NativeRenderSnapshot snapshot;
    snapshot.active = true;
    snapshot.generation = 1;
    snapshot.frame = frame;

    const QString goodCacheRoot = cacheRoot.filePath(QStringLiteral("xdg"));
    qputenv("XDG_CACHE_HOME", goodCacheRoot.toUtf8());
    const QString expectedCacheFile = luma::NativePlaceboRenderer::resolveCachePath();
    expect(expectedCacheFile == QDir(goodCacheRoot).filePath(QStringLiteral("luma-cinema/pl_cache")),
        "NativePlaceboRenderer::resolveCachePath honors XDG_CACHE_HOME");

    bool vulkanAvailable = false;
    {
        luma::NativePlaceboRenderer renderer;
        vulkanAvailable = renderer.initializeOffscreenVulkan(true);
        expect(vulkanAvailable, "Offscreen Vulkan renderer initializes for persistent pl_cache test");
        if (vulkanAvailable) {
            QImage out;
            expect(renderer.renderToImage(snapshot, QSize(96, 64), out) && !out.isNull(),
                "Cold renderer renders frame and populates pl_cache");
            expect(renderer.diagnostics().value(QStringLiteral("plCacheObjects")).toInt() > 0,
                "Cold render populates libplacebo shader cache objects");
        }
    }
    if (vulkanAvailable) {
        expect(QFile::exists(expectedCacheFile) && QFileInfo(expectedCacheFile).size() > 0,
            "Renderer teardown atomically saves non-empty pl_cache to disk");

        // Reload saved cache in a fresh renderer instance
        {
            luma::NativePlaceboRenderer warmRenderer;
            expect(warmRenderer.initializeOffscreenVulkan(true), "Warm renderer initializes with persisted pl_cache");
            expect(warmRenderer.diagnostics().value(QStringLiteral("plCacheLoadedObjects")).toInt() > 0,
                "Warm renderer reloads persisted pl_cache objects from disk");
            QImage out;
            expect(warmRenderer.renderToImage(snapshot, QSize(96, 64), out) && !out.isNull(),
                "Warm renderer renders cleanly using reloaded pl_cache");
        }

        // Corrupt cache file must warn and recover cleanly
        {
            QFile corrupt(expectedCacheFile);
            expect(corrupt.open(QIODevice::WriteOnly | QIODevice::Truncate), "Corrupt pl_cache fixture writable");
            corrupt.write("CORRUPT_PL_CACHE_HEADER_BYTES");
            corrupt.close();

            luma::NativePlaceboRenderer corruptRenderer;
            expect(corruptRenderer.initializeOffscreenVulkan(true),
                "Renderer recovers cleanly from corrupt pl_cache file");
            expect(corruptRenderer.diagnostics().value(QStringLiteral("plCacheLoadedObjects")).toInt() == 0,
                "Corrupt pl_cache yields 0 loaded objects after reset");
            QImage out;
            expect(corruptRenderer.renderToImage(snapshot, QSize(96, 64), out) && !out.isNull(),
                "Renderer continues rendering cleanly after ignoring corrupt pl_cache");
        }

        // Unwritable cache directory (regular file blocking directory creation) must warn and render cleanly
        {
            const QString blockingFile = cacheRoot.filePath(QStringLiteral("unwritable-cache-root"));
            QFile blocker(blockingFile);
            expect(blocker.open(QIODevice::WriteOnly), "Blocker file created for unwritable pl_cache test");
            blocker.write("block");
            blocker.close();
            qputenv("XDG_CACHE_HOME", blockingFile.toUtf8());

            luma::NativePlaceboRenderer unwritableRenderer;
            expect(unwritableRenderer.initializeOffscreenVulkan(true),
                "Renderer initializes cleanly when pl_cache path is unwritable");
            QImage out;
            expect(unwritableRenderer.renderToImage(snapshot, QSize(96, 64), out) && !out.isNull(),
                "Renderer renders and tears down cleanly when pl_cache cannot be saved");
        }
    }
}
}

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    QTemporaryDir directory;
    expect(directory.isValid(), "Fixture directory is private and valid");
    const QString video = directory.filePath(QStringLiteral("video.mkv"));
    const QString media = directory.filePath(QStringLiteral("media.mkv"));
    const QString delayed = directory.filePath(QStringLiteral("delayed.mkv"));
    const QString subtitles = directory.filePath(QStringLiteral("subtitle.ass"));
    QFile subtitleFile(subtitles);
    expect(subtitleFile.open(QIODevice::WriteOnly), "ASS fixture can be written");
    subtitleFile.write("[Script Info]\nScriptType: v4.00+\nPlayResX: 160\nPlayResY: 90\n[V4+ Styles]\nFormat: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\nStyle: Default,DejaVu Sans,16,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,1,0,2,5,5,5,1\n[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\nDialogue: 0,0:00:00.00,0:00:03.00,Default,,0,0,0,,Native real subtitle\n");
    subtitleFile.close();
    const QStringList videoSource{QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("testsrc2=size=160x90:rate=24:duration=3")};
    expect(ffmpeg(videoSource + QStringList{QStringLiteral("-an"), QStringLiteral("-c:v"), QStringLiteral("ffv1"), QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"), video}), "Real video fixture encodes");
    expect(ffmpeg(videoSource + QStringList{QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("sine=frequency=1000:sample_rate=44100:duration=3"),
        QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("sine=frequency=880:sample_rate=48000:duration=3"),
        QStringLiteral("-i"), subtitles, QStringLiteral("-map"), QStringLiteral("0:v"), QStringLiteral("-map"), QStringLiteral("1:a"),
        QStringLiteral("-map"), QStringLiteral("2:a"), QStringLiteral("-map"), QStringLiteral("3:s"), QStringLiteral("-c:v"), QStringLiteral("ffv1"),
        QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"), QStringLiteral("-c:a"), QStringLiteral("pcm_s16le"), QStringLiteral("-c:s"),
        QStringLiteral("ass"), QStringLiteral("-disposition:s:0"), QStringLiteral("default"), media}), "Real A/V/two-audio/ASS fixture encodes");
    expect(ffmpeg(videoSource + QStringList{QStringLiteral("-itsoffset"), QStringLiteral("0.35"), QStringLiteral("-f"), QStringLiteral("lavfi"),
        QStringLiteral("-i"), QStringLiteral("sine=frequency=1000:sample_rate=48000:duration=3"), QStringLiteral("-map"), QStringLiteral("0:v"),
        QStringLiteral("-map"), QStringLiteral("1:a"), QStringLiteral("-c:v"), QStringLiteral("ffv1"), QStringLiteral("-pix_fmt"),
        QStringLiteral("yuv420p"), QStringLiteral("-c:a"), QStringLiteral("pcm_s16le"), delayed}), "Real delayed-audio fixture encodes");
    if (failures == 0) {
        videoLifecycle(video);
        backpressureAndCancellation(video);
        clonedConsumerOwnership(video);
        audioAndTracks(media, delayed);
        failuresAndEarlySeek(video);
        frameBudgetAndPlaceboCache(video);
    }
    std::cout << checks - failures << '/' << checks << " native engine checks passed\n";
    return failures == 0 ? 0 : 1;
}
