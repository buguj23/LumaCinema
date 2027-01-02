#include "audio/PipeWireController.hpp"
#include "backend/MpvPlayerController.hpp"
#include "display/VideoViewportItem.hpp"
#include "gpu/VulkanTelemetry.hpp"
#include "video/ShaderChainManager.hpp"
#include "video/native/NativeVideoBridge.hpp"

#include <mpv/client.h>

#include <QColorSpace>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>

#include <clocale>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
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

QString mpvString(mpv_handle *mpv, const char *prop) {
    if (!mpv) return {};
    char *raw = mpv_get_property_string(mpv, prop);
    if (!raw) return {};
    const QString out = QString::fromUtf8(raw);
    mpv_free(raw);
    return out;
}

int64_t mpvInt(mpv_handle *mpv, const char *prop) {
    if (!mpv) return -1;
    int64_t val = -1;
    if (mpv_get_property(mpv, prop, MPV_FORMAT_INT64, &val) < 0) return -1;
    return val;
}

bool waitForCondition(const std::function<bool()> &pred, int timeoutMs = 6000) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (pred()) return true;
        QThread::msleep(10);
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    return pred();
}

bool writeSilentWav(const QString &path, int durationMs, int sampleRate = 48000, int channels = 2) {
    const uint32_t totalFrames = static_cast<uint32_t>((static_cast<int64_t>(sampleRate) * durationMs) / 1000);
    const uint16_t bitsPerSample = 16;
    const uint16_t blockAlign = static_cast<uint16_t>(channels * (bitsPerSample / 8));
    const uint32_t byteRate = static_cast<uint32_t>(sampleRate) * blockAlign;
    const uint32_t dataSize = totalFrames * blockAlign;
    const uint32_t riffSize = 36 + dataSize;

    QByteArray wav;
    wav.resize(static_cast<int>(44 + dataSize));
    wav.fill(0);
    char *p = wav.data();

    auto writeU32 = [&](int off, uint32_t v) { std::memcpy(p + off, &v, 4); };
    auto writeU16 = [&](int off, uint16_t v) { std::memcpy(p + off, &v, 2); };

    std::memcpy(p + 0, "RIFF", 4);
    writeU32(4, riffSize);
    std::memcpy(p + 8, "WAVE", 4);
    std::memcpy(p + 12, "fmt ", 4);
    writeU32(16, 16); // PCM fmt chunk size
    writeU16(20, 1);  // PCM format
    writeU16(22, static_cast<uint16_t>(channels));
    writeU32(24, static_cast<uint32_t>(sampleRate));
    writeU32(28, byteRate);
    writeU16(32, blockAlign);
    writeU16(34, bitsPerSample);
    std::memcpy(p + 36, "data", 4);
    writeU32(40, dataSize);

    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    return f.write(wav) == wav.size();
}

AudioCapabilitySnapshot makeAlsaAndPipeWireCaps(bool pipewireAvailable) {
    AudioCapabilitySnapshot snap;
    snap.pipewireAvailable = pipewireAvailable;
    snap.alsaAvailable = true;

    if (pipewireAvailable) {
        AudioDeviceDescriptor pw;
        pw.uri = QStringLiteral("pipewire/default-sink");
        pw.nodeName = QStringLiteral("default-sink");
        pw.displayName = QStringLiteral("Default PipeWire Sink");
        pw.backend = AudioBackendKind::PipeWire;
        snap.pipewireSinks.append(pw);
    }

    AudioDeviceDescriptor alsa;
    alsa.uri = QStringLiteral("alsa/hw:1,0");
    alsa.nodeName = QStringLiteral("hw:1,0");
    alsa.displayName = QStringLiteral("USB DAC (ALSA Exclusive)");
    alsa.backend = AudioBackendKind::AlsaExclusive;
    alsa.alsaCardIndex = 1;
    alsa.alsaDeviceIndex = 0;
    alsa.supportsExclusive = true;
    snap.alsaDevices.append(alsa);
    return snap;
}

void testRuntimeAoAndAlsaReleaseSignals() {
    PipeWireController pipewire(nullptr);
    pipewire.outputArbiter()->setSandboxed(false);
    pipewire.outputArbiter()->setCapabilities(makeAlsaAndPipeWireCaps(/*pipewireAvailable=*/false));

    MpvPlayerController ctrl(nullptr, &pipewire, nullptr);
    ctrl.ensureInitialized();
    expect(ctrl.rawHandle() != nullptr, "MpvPlayerController initializes embedded libmpv");

    // 1. Runtime ao switching to ALSA exclusive (async libmpv property writes)
    ctrl.selectAudioDevice(QStringLiteral("alsa/hw:1,0"));
    expect(waitForCondition([&]() { return mpvString(ctrl.rawHandle(), "ao") == QStringLiteral("alsa"); }, 2000),
           "applyPipeWireAudioConfig updates embedded libmpv ao to 'alsa' at runtime");
    expect(waitForCondition([&]() { return mpvString(ctrl.rawHandle(), "audio-device") == QStringLiteral("alsa/hw:1,0"); }, 2000),
           "applyPipeWireAudioConfig applies planned ALSA audio-device");

    // 2. alsaDevicePauseReleased detaches libmpv ALSA handle and setPaused(false) re-attaches it
    emit pipewire.outputArbiter()->alsaDevicePauseReleased(1);
    expect(waitForCondition([&]() { return mpvString(ctrl.rawHandle(), "ao") == QStringLiteral("null"); }, 2000),
           "alsaDevicePauseReleased detaches libmpv by setting ao=null");
    expect(waitForCondition([&]() { return mpvString(ctrl.rawHandle(), "audio-device") == QStringLiteral("null"); }, 2000),
           "alsaDevicePauseReleased detaches libmpv by setting audio-device=null");

    // While paused and detached, an unrelated audio config signal must not prematurely re-open ALSA
    emit pipewire.audioConfigChanged();
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    expect(mpvString(ctrl.rawHandle(), "ao") == QStringLiteral("null"),
           "audioConfigChanged while paused+detached preserves ao=null until resume");

    ctrl.setPaused(false);
    expect(waitForCondition([&]() { return mpvString(ctrl.rawHandle(), "ao") == QStringLiteral("alsa"); }, 2000),
           "setPaused(false) re-applies planned ao='alsa' after pause release");
    expect(waitForCondition([&]() { return mpvString(ctrl.rawHandle(), "audio-device") == QStringLiteral("alsa/hw:1,0"); }, 2000),
           "setPaused(false) re-applies planned audio-device after pause release");

    // 3. alsaDevicePreempted pauses playback, drops ALSA handle, and surfaces an OSD message
    const bool unpausedOk = waitForCondition([&]() { return !ctrl.paused(); }, 2000);
    expect(unpausedOk, "Controller reflects unpaused state before preemption test");

    emit pipewire.outputArbiter()->alsaDevicePreempted(1);
    expect(ctrl.paused(), "alsaDevicePreempted pauses playback immediately");
    expect(waitForCondition([&]() { return mpvString(ctrl.rawHandle(), "ao") == QStringLiteral("null"); }, 2000),
           "alsaDevicePreempted drops ALSA handle (ao=null)");
    expect(waitForCondition([&]() { return mpvString(ctrl.rawHandle(), "audio-device") == QStringLiteral("null"); }, 2000),
           "alsaDevicePreempted drops ALSA handle (audio-device=null)");
    expect(!ctrl.osdText().trimmed().isEmpty(),
           "alsaDevicePreempted notifies user with a concise OSD message");

    // 4. Sandbox gating (blocked-sandbox) falls back cleanly to PipeWire
    pipewire.outputArbiter()->setCapabilities(makeAlsaAndPipeWireCaps(/*pipewireAvailable=*/true));
    pipewire.outputArbiter()->setSandboxed(true, QStringLiteral("flatpak"));
    ctrl.setPaused(false);
    expect(pipewire.reserveDeviceState() == QStringLiteral("blocked-sandbox"),
           "Sandbox gating preserves blocked-sandbox state in AudioOutputArbiter");
    expect(waitForCondition([&]() { return mpvString(ctrl.rawHandle(), "ao") == QStringLiteral("pipewire,pulse"); }, 2000),
           "Sandboxed ALSA selection falls back runtime ao to PipeWire");
    expect(waitForCondition([&]() { return mpvString(ctrl.rawHandle(), "audio-device") == QStringLiteral("auto"); }, 2000),
           "Sandboxed ALSA selection falls back audio-device to auto");
}

void testGaplessPreQueueAndClearBehaviors() {
    QTemporaryDir tmp;
    expect(tmp.isValid(), "Temporary directory created for synthetic WAV fixtures");

    const QString t0 = tmp.filePath(QStringLiteral("01_track.wav"));
    const QString t1 = tmp.filePath(QStringLiteral("02_track.wav"));
    const QString t2 = tmp.filePath(QStringLiteral("03_track.wav"));
    expect(writeSilentWav(t0, 600), "Generated 01_track.wav fixture");
    expect(writeSilentWav(t1, 4000), "Generated 02_track.wav fixture");
    expect(writeSilentWav(t2, 4000), "Generated 03_track.wav fixture");

    PipeWireController pipewire(nullptr);
    AudioCapabilitySnapshot nullCaps;
    nullCaps.pipewireAvailable = false;
    nullCaps.alsaAvailable = false;
    pipewire.outputArbiter()->setCapabilities(nullCaps);

    MpvPlayerController ctrl(nullptr, &pipewire, nullptr);
    ctrl.ensureInitialized();

    QStringList finishedPaths;
    QObject::connect(&ctrl, &MpvPlayerController::playbackFinished,
                     [&](const QString &path, double, double, int) {
                         finishedPaths.append(path);
                     });

    // 1. Load a 3-track pure-audio local queue paused first so fast/slow CI runners cannot race past t0
    // before loadfile ... append is observed, then unpause to test natural gapless EOF advance.
    ctrl.setQueue({t0, t1, t2}, {QStringLiteral("Track 1"), QStringLiteral("Track 2"), QStringLiteral("Track 3")}, 0);
    ctrl.loadMedia(t0, 0.0, QStringLiteral("Track 1"));
    ctrl.setPaused(true);

    const bool preQueuedTrack1 = waitForCondition([&]() {
        return ctrl.currentPath() == t0
               && mpvInt(ctrl.rawHandle(), "playlist-count") == 2
               && mpvString(ctrl.rawHandle(), "playlist/1/filename") == t1;
    }, 5000);
    expect(preQueuedTrack1, "Pure-audio queue pre-queues next local track with loadfile ... append");

    // 2. Let track 0 reach natural EOF and verify gapless advance + queueIndex sync without double-advance
    ctrl.setPaused(false);
    const bool advancedToTrack1 = waitForCondition([&]() {
        return ctrl.queueIndex() == 1
               && ctrl.currentPath() == t1
               && ctrl.mediaTitle() == QStringLiteral("Track 2");
    }, 6000);
    expect(advancedToTrack1, "libmpv internal advance synchronizes m_queueIndex, currentPath, and mediaTitle to Track 2");
    expect(finishedPaths.size() == 1 && finishedPaths.first() == t0,
           "playbackFinished emitted exactly once for completed Track 1");

    // Pause Track 2 immediately so manual clear checks are deterministic on loaded CI runners.
    ctrl.setPaused(true);
    waitForCondition([&]() { return ctrl.paused(); }, 2000);

    const bool preQueuedTrack2 = waitForCondition([&]() {
        return mpvInt(ctrl.rawHandle(), "playlist-count") == 2
               && mpvString(ctrl.rawHandle(), "playlist/1/filename") == t2;
    }, 4000);
    expect(preQueuedTrack2, "After gapless advance to Track 2, Track 3 is pre-queued automatically");

    // 3. Loop-one clears pre-queued entry; switching back to 'off' re-queues it
    ctrl.setQueueLoopMode(QStringLiteral("one"));
    expect(mpvInt(ctrl.rawHandle(), "playlist-count") == 1,
           "setQueueLoopMode('one') clears stale pre-queued entry");
    ctrl.setQueueLoopMode(QStringLiteral("off"));
    expect(mpvInt(ctrl.rawHandle(), "playlist-count") == 2,
           "setQueueLoopMode('off') restores pre-queued next entry");

    // 4. Manual seek clears pre-queued entry
    ctrl.seekAbsolute(0.1);
    expect(mpvInt(ctrl.rawHandle(), "playlist-count") == 1,
           "Manual seekAbsolute clears pre-queued entry");

    // Re-arm pre-queue then test manual next/previous without double-advancing
    ctrl.setQueueLoopMode(QStringLiteral("all"));
    ctrl.setQueueLoopMode(QStringLiteral("off"));
    expect(mpvInt(ctrl.rawHandle(), "playlist-count") == 2,
           "Pre-queue re-armed before manual skip checks");

    expect(ctrl.playNextInQueue(), "Manual playNextInQueue succeeds");
    expect(ctrl.queueIndex() == 2, "Manual playNextInQueue advances m_queueIndex from 1 to 2 without double-advancing");
    const bool loadedTrack2 = waitForCondition([&]() {
        return ctrl.currentPath() == t2 && mpvInt(ctrl.rawHandle(), "playlist-count") == 1;
    }, 4000);
    expect(loadedTrack2, "Manual next loads Track 3 with no stale pre-queued entries at end of queue");

    expect(ctrl.playPrevInQueue(), "Manual playPrevInQueue succeeds");
    expect(ctrl.queueIndex() == 1, "Manual playPrevInQueue moves m_queueIndex back to 1");
    const bool loadedTrack1Again = waitForCondition([&]() {
        return ctrl.currentPath() == t1 && mpvInt(ctrl.rawHandle(), "playlist-count") == 2;
    }, 4000);
    expect(loadedTrack1Again, "Manual previous loads Track 2 and pre-queues Track 3 cleanly");

    // 5. stop() clears pre-queued entries cleanly
    ctrl.stop();
    expect(!ctrl.hasMedia(), "stop() clears current media");
    const bool clearedOnStop = waitForCondition([&]() {
        return mpvInt(ctrl.rawHandle(), "playlist-count") <= 0;
    }, 3000);
    expect(clearedOnStop, "stop() clears pre-queued playlist entries");

    // 6. Guardrail: remote item requiring HubClient auth resolution (sourceId > 0, empty headers) is NOT pre-queued
    ctrl.setQueue({t0, QStringLiteral("https://nas.local/album/02.flac")},
                  {QStringLiteral("Local 1"), QStringLiteral("Remote Auth Track")},
                  0,
                  QVariantList{0, 42},
                  QVariantList{QStringList{}, QStringList{}});
    ctrl.loadMedia(t0, 0.0, QStringLiteral("Local 1"));
    ctrl.setPaused(true);
    const bool loadedLocalBeforeRemote = waitForCondition([&]() {
        return ctrl.currentPath() == t0 && mpvInt(ctrl.rawHandle(), "playlist-count") == 1;
    }, 4000);
    expect(loadedLocalBeforeRemote,
           "Remote queue item requiring HubClient auth-header resolution is NOT pre-queued");
    ctrl.stop();

    // 7. Guardrail: video file in next slot is NOT pre-queued
    ctrl.setQueue({t0, tmp.filePath(QStringLiteral("02_video.mkv"))},
                  {QStringLiteral("Local 1"), QStringLiteral("Video Item")},
                  0);
    ctrl.loadMedia(t0, 0.0, QStringLiteral("Local 1"));
    ctrl.setPaused(true);
    const bool loadedLocalBeforeVideo = waitForCondition([&]() {
        return ctrl.currentPath() == t0 && mpvInt(ctrl.rawHandle(), "playlist-count") == 1;
    }, 4000);
    expect(loadedLocalBeforeVideo, "Video queue item is NOT pre-queued via gapless audio append");
    ctrl.stop();

    // 8. stop() clears stale native fallbackReason so prior diagnostics do not linger
    ctrl.setNativeVideoEngineEnabled(true);
    ctrl.loadMedia(t0, 0.0, QStringLiteral("Audio Fallback Check"));
    expect(!ctrl.nativeVideoEngineDiagnostics().value(QStringLiteral("fallbackReason")).toString().isEmpty(),
           "Audio-only load with native engine enabled records a non-empty fallbackReason");
    ctrl.stop();
    expect(ctrl.nativeVideoEngineDiagnostics().value(QStringLiteral("fallbackReason")).toString().isEmpty(),
           "stop() clears stale native fallbackReason");
    ctrl.setNativeVideoEngineEnabled(false);
}

void testBoundedCueClipPlaybackAndReset() {
    QTemporaryDir tmp;
    expect(tmp.isValid(), "Temporary directory created for bounded CUE clip tests");

    const QString albumWav = tmp.filePath(QStringLiteral("Album.wav"));
    const QString normalWav = tmp.filePath(QStringLiteral("Normal.wav"));
    expect(writeSilentWav(albumWav, 6000), "Generated 6s Album.wav fixture for bounded CUE tests");
    expect(writeSilentWav(normalWav, 4000), "Generated 4s Normal.wav fixture for unbounded reset test");

    PipeWireController pipewire(nullptr);
    AudioCapabilitySnapshot nullCaps;
    nullCaps.pipewireAvailable = false;
    nullCaps.alsaAvailable = false;
    pipewire.outputArbiter()->setCapabilities(nullCaps);

    MpvPlayerController ctrl(nullptr, &pipewire, nullptr);
    ctrl.ensureInitialized();
    expect(ctrl.rawHandle() != nullptr, "MpvPlayerController initialized for bounded CUE clip tests");

    // 1. Load bounded virtual track [2.0, 4.0] with resumeSec=1.2 -> mpv start=3.200000, end=4.000000
    const QString virtualTrack2 = tmp.filePath(QStringLiteral("Album.cue#track=02"));
    ctrl.loadMedia(albumWav, 1.2, QStringLiteral("Track 02"), {}, 0, false, 2.0, 4.0, virtualTrack2);
    ctrl.setPaused(true);

    const bool track2Loaded = waitForCondition([&]() {
        double rawPos = -1.0;
        if (mpv_get_property(ctrl.rawHandle(), "time-pos", MPV_FORMAT_DOUBLE, &rawPos) < 0) return false;
        return ctrl.currentPath() == virtualTrack2
               && ctrl.duration() > 1.9 && ctrl.duration() < 2.1
               && ctrl.paused()
               && std::abs(rawPos - 3.2) < 0.35;
    }, 5000);
    expect(track2Loaded, "Bounded virtual track loads at clipStart+resume (3.2s) with virtual logical path and relative duration (2.0s)");

    const QString mpvStartTrack2 = mpvString(ctrl.rawHandle(), "start");
    const QString mpvEndTrack2 = mpvString(ctrl.rawHandle(), "end");
    expect(std::abs(mpvStartTrack2.toDouble() - 3.2) < 0.01,
           "loadMediaDirectToMpv sets mpv start = clipStartSec + resumeSec (3.2s)");
    expect(std::abs(mpvEndTrack2.toDouble() - 4.0) < 0.01,
           "loadMediaDirectToMpv sets mpv end = clipEndSec (4.0s)");

    // 2. Relative seekAbsolute(0.5) translates to mpv absolute time ~2.5s while keeping position() ~0.5s
    ctrl.seekAbsolute(0.5);
    const bool seekTranslated = waitForCondition([&]() {
        double rawPos = 0.0;
        if (mpv_get_property(ctrl.rawHandle(), "time-pos", MPV_FORMAT_DOUBLE, &rawPos) < 0) return false;
        return std::abs(rawPos - 2.5) < 0.35 && std::abs(ctrl.position() - 0.5) < 0.35;
    }, 4000);
    expect(seekTranslated, "seekAbsolute(0.5) seeks backing file to ~2.5s and reports relative position ~0.5s");

    // 3. Bounded virtual track queue auto-advances at clipEndSec with updated start/end
    const QString v1 = tmp.filePath(QStringLiteral("Album.cue#track=01"));
    const QString v2 = tmp.filePath(QStringLiteral("Album.cue#track=02"));
    QStringList finishedPaths;
    QObject::connect(&ctrl, &MpvPlayerController::playbackFinished,
                     [&](const QString &path, double, double, int) {
                         finishedPaths.append(path);
                     });

    ctrl.setQueue({albumWav, albumWav},
                  {QStringLiteral("CUE Track 1"), QStringLiteral("CUE Track 2")},
                  0,
                  QVariantList{0, 0},
                  QVariantList{QStringList{}, QStringList{}},
                  QVariantList{0.5, 1.5},
                  QVariantList{0.85, 3.0},
                  {v1, v2});
    ctrl.loadMedia(albumWav, 0.0, QStringLiteral("CUE Track 1"), {}, 0, false, 0.5, 0.85, v1);

    const bool autoAdvanced = waitForCondition([&]() {
        return ctrl.queueIndex() == 1 && ctrl.currentPath() == v2;
    }, 6000);
    expect(autoAdvanced, "Reaching clipEndSec triggers queue auto-advance to next bounded virtual track");
    expect(finishedPaths.contains(v1), "playbackFinished emitted with virtual track path on clipEndSec EOF");

    ctrl.setPaused(true);
    waitForCondition([&]() { return ctrl.paused(); }, 2000);
    expect(std::abs(mpvString(ctrl.rawHandle(), "start").toDouble() - 1.5) < 0.01,
           "Auto-advanced virtual track sets mpv start to next track clipStartSec (1.5s)");
    expect(std::abs(mpvString(ctrl.rawHandle(), "end").toDouble() - 3.0) < 0.01,
           "Auto-advanced virtual track sets mpv end to next track clipEndSec (3.0s)");

    // 4. Subsequent normal unbounded media MUST reset mpv start and end to "none"
    ctrl.loadMedia(normalWav, 0.0, QStringLiteral("Normal Track"));
    ctrl.setPaused(true);
    const bool normalLoaded = waitForCondition([&]() {
        return ctrl.currentPath() == normalWav && ctrl.duration() > 3.5;
    }, 5000);
    expect(normalLoaded, "Subsequent unbounded media restores full file duration");
    expect(mpvString(ctrl.rawHandle(), "end") == QStringLiteral("none"),
           "Subsequent unbounded media resets mpv end property to 'none'");
    expect(mpvString(ctrl.rawHandle(), "start") == QStringLiteral("none"),
           "Subsequent unbounded media resets mpv start property to 'none'");

    ctrl.stop();
}

void testExternalPrimaryAndSecondarySubtitles() {
    QTemporaryDir tmp;
    expect(tmp.isValid(), "Temporary directory created for external subtitle fixtures");

    const QString mediaWav = tmp.filePath(QStringLiteral("movie_audio.wav"));
    const QString primarySrt = tmp.filePath(QStringLiteral("primary_en.srt"));
    const QString secondarySrt = tmp.filePath(QStringLiteral("secondary_zh.srt"));
    expect(writeSilentWav(mediaWav, 4000), "Generated WAV fixture for subtitle attachment test");

    auto writeSrt = [](const QString &path, const QByteArray &text) {
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        return f.write(text) == text.size();
    };
    expect(writeSrt(primarySrt, "1\n00:00:00,000 --> 00:00:02,000\nHello primary\n"),
           "Generated primary SRT fixture");
    expect(writeSrt(secondarySrt, "1\n00:00:00,000 --> 00:00:02,000\n你好第二字幕\n"),
           "Generated secondary SRT fixture");

    PipeWireController pipewire(nullptr);
    AudioCapabilitySnapshot nullCaps;
    nullCaps.pipewireAvailable = false;
    nullCaps.alsaAvailable = false;
    pipewire.outputArbiter()->setCapabilities(nullCaps);

    MpvPlayerController ctrl(nullptr, &pipewire, nullptr);
    ctrl.ensureInitialized();
    ctrl.loadMedia(mediaWav, 0.0, QStringLiteral("Subtitle Test Media"));
    ctrl.setPaused(true);

    const bool mediaLoaded = waitForCondition([&]() {
        return ctrl.currentPath() == mediaWav && ctrl.duration() > 3.0;
    }, 5000);
    expect(mediaLoaded, "Subtitle test media loaded in libmpv");

    ctrl.addExternalSubtitle(primarySrt, false);
    const bool primaryAttached = waitForCondition([&]() {
        return ctrl.subtitleTracks().size() == 1 && ctrl.activeSubtitleTrack() > 0;
    }, 4000);
    expect(primaryAttached, "addExternalSubtitle(path, false) attaches primary subtitle track");
    const int primarySid = ctrl.activeSubtitleTrack();

    ctrl.addExternalSubtitle(secondarySrt, true);
    const bool secondaryAttached = waitForCondition([&]() {
        return ctrl.subtitleTracks().size() == 2
               && ctrl.activeSubtitleTrack() == primarySid
               && ctrl.secondarySubtitleTrack() > 0
               && ctrl.secondarySubtitleTrack() != primarySid;
    }, 4000);
    expect(secondaryAttached,
           "addExternalSubtitle(path, true) attaches secondary subtitle without replacing primary track");

    ctrl.stop();
}

void testSingleFileLoadClearsOldQueue() {
    QTemporaryDir dir;
    expect(dir.isValid(), "Temporary directory created for queue isolation test");
    const QString a = dir.filePath(QStringLiteral("A.wav"));
    const QString b = dir.filePath(QStringLiteral("B.wav"));
    const QString c = dir.filePath(QStringLiteral("C.wav"));
    const QString d = dir.filePath(QStringLiteral("D.wav"));
    expect(writeSilentWav(a, 1000) && writeSilentWav(b, 1000)
               && writeSilentWav(c, 1000) && writeSilentWav(d, 400),
           "Generated synthetic WAV fixtures for queue isolation test");

    PipeWireController pipewire(nullptr);
    AudioCapabilitySnapshot nullCaps;
    nullCaps.pipewireAvailable = false;
    nullCaps.alsaAvailable = false;
    pipewire.outputArbiter()->setCapabilities(nullCaps);

    MpvPlayerController ctrl(nullptr, &pipewire, nullptr);
    ctrl.ensureInitialized();
    mpv_set_property_string(ctrl.rawHandle(), "ao", "null");
    // 1. Seed queue [A, B, C] and load A (matches pending queue head -> keeps queue)
    ctrl.setQueue({a, b, c}, {QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C")}, 0);
    ctrl.loadMedia(a, 0.0, QStringLiteral("A"));
    ctrl.setPaused(true);
    const bool loadedA = waitForCondition([&]() { return ctrl.currentPath() == a; }, 4000);
    expect(loadedA && ctrl.queueCount() == 3 && ctrl.queueIndex() == 0,
           "Queued loadMedia(A) matching setQueue preserves [A, B, C]");

    // 2. Standalone loadMedia(D) MUST clear old queue so EOF never jumps into old item B
    ctrl.loadMedia(d, 0.0, QStringLiteral("D"));
    expect(ctrl.queueCount() == 0 && ctrl.queueIndex() == -1,
           "Standalone loadMedia(D) clears prior queue state immediately");
    ctrl.setPaused(false);
    const bool dReachedEof = waitForCondition([&]() {
        return ctrl.eofReached() || ctrl.currentPath() == b;
    }, 5000);
    expect(dReachedEof && ctrl.currentPath() == d && ctrl.currentPath() != b,
           "Standalone D reaching EOF does NOT advance to old queue item B");
    ctrl.stop();

    // 3. After queued load consumes the one-shot match, re-opening the same path standalone clears the queue
    ctrl.setQueue({a, b}, {QStringLiteral("A"), QStringLiteral("B")}, 0);
    ctrl.loadMedia(a, 0.0, QStringLiteral("A"));
    expect(ctrl.queueCount() == 2, "Initial queued loadMedia(A) keeps 2-item queue");
    ctrl.loadMedia(a, 0.0, QStringLiteral("A Standalone"));
    expect(ctrl.queueCount() == 0 && ctrl.queueIndex() == -1,
           "Subsequent standalone loadMedia(A) clears prior queue");
    ctrl.stop();
}

void testNativeSdrIccAndDebandContract() {
    // 1. ShaderChainManager preset deband flags
    for (const char *preset : {"artcnn", "artcnn-lite", "cunny", "chroma"}) {
        ShaderChainRequest req;
        req.preset = QString::fromLatin1(preset);
        const ResolvedShaderChain chain = ShaderChainManager::resolve(req);
        expect(chain.deband, "ShaderChainManager enables deband for neural/chroma presets");
    }
    for (const char *preset : {"fsrcnnx", "ssim", "none"}) {
        ShaderChainRequest req;
        req.preset = QString::fromLatin1(preset);
        const ResolvedShaderChain chain = ShaderChainManager::resolve(req);
        expect(!chain.deband, "ShaderChainManager leaves deband disabled for fsrcnnx/ssim/none presets");
    }

    // 2. NativeVideoBridge renderSettingsDiagnostics exposes deband, dither, ICC, and LUT fields
    {
        NativeVideoBridge bridge;
        const auto defaults = bridge.renderSettingsDiagnostics();
        expect(!defaults.value(QStringLiteral("requestedDeband")).toBool()
               && defaults.value(QStringLiteral("requestedDitherMethod")).toString() == QStringLiteral("fruit")
               && defaults.value(QStringLiteral("requestedDitherDepth")).toInt() == 8
               && !defaults.value(QStringLiteral("requestedIccActive")).toBool()
               && !defaults.value(QStringLiteral("requestedLutActive")).toBool(),
               "NativeVideoBridge defaults expose 8-bit fruit dithering and inactive deband/ICC/LUT");

        NativeRenderSettings updated;
        updated.deband = true;
        updated.ditherMethod = QStringLiteral("ordered");
        updated.ditherDepth = 10;
        updated.iccProfile = QByteArray("icc");
        updated.lutCubePath = QStringLiteral("/tmp/test.cube");
        bridge.setSettings(updated);
        const auto after = bridge.renderSettingsDiagnostics();
        expect(after.value(QStringLiteral("requestedDeband")).toBool()
               && after.value(QStringLiteral("requestedDitherMethod")).toString() == QStringLiteral("ordered")
               && after.value(QStringLiteral("requestedDitherDepth")).toInt() == 10
               && after.value(QStringLiteral("requestedIccActive")).toBool()
               && after.value(QStringLiteral("requestedLutActive")).toBool()
               && after.value(QStringLiteral("requestedLutPath")).toString() == QStringLiteral("/tmp/test.cube"),
               "NativeVideoBridge renderSettingsDiagnostics reflects updated deband, dither, ICC, and LUT settings");
    }

    // 3. MpvPlayerController custom SDR .icc admission vs HDR/display override rejection
    QTemporaryDir tmp;
    expect(tmp.isValid(), "Temporary directory created for SDR ICC admission test");
    const QString iccPath = tmp.filePath(QStringLiteral("srgb.icc"));
    {
        QFile f(iccPath);
        const QByteArray iccBytes = QColorSpace(QColorSpace::SRgb).iccProfile();
        expect(f.open(QIODevice::WriteOnly) && !iccBytes.isEmpty() && f.write(iccBytes) == iccBytes.size(),
               "Valid sRGB ICC fixture written");
    }
    const QString dummyVideo = tmp.filePath(QStringLiteral("sample.mkv"));
    {
        QFile f(dummyVideo);
        expect(f.open(QIODevice::WriteOnly), "Dummy video path created for compatibility gate checks");
    }

    PipeWireController pipewire(nullptr);
    AudioCapabilitySnapshot nullCaps;
    nullCaps.pipewireAvailable = false;
    nullCaps.alsaAvailable = false;
    pipewire.outputArbiter()->setCapabilities(nullCaps);

    MpvPlayerController ctrl(nullptr, &pipewire, nullptr);
    ctrl.ensureInitialized();
    mpv_set_property_string(ctrl.rawHandle(), "ao", "null");
    ctrl.setNativeVideoEngineEnabled(true);

    ctrl.setDisplayColorMode(QStringLiteral("icc"));
    ctrl.setCustomIccPath(iccPath);
    expect(ctrl.displayColorMode() == QStringLiteral("icc") && ctrl.customIccPath() == iccPath,
           "Controller accepts displayColorMode='icc' and customIccPath");
    ctrl.loadMedia(dummyVideo, 0.0, QStringLiteral("SDR ICC Admission"));
#if LUMA_HAS_NATIVE_PLACEBO
    expect(ctrl.nativeVideoEngineDiagnostics().value(QStringLiteral("fallbackReason")).toString().isEmpty(),
           "Custom SDR .icc profile + displayColorMode='icc' is admitted on native path");
#else
    expect(!ctrl.nativeVideoEngineDiagnostics().value(QStringLiteral("compiled")).toBool(),
           "Native-OFF build reports compiled=false cleanly");
#endif
    ctrl.stop();

    // Unsupported display overrides must still route to mpv
    ctrl.setDisplayColorMode(QStringLiteral("manual"));
    ctrl.loadMedia(dummyVideo, 0.0, QStringLiteral("Manual Mode Rejection"));
    expect(!ctrl.nativeVideoEngineDiagnostics().value(QStringLiteral("fallbackReason")).toString().isEmpty(),
           "displayColorMode='manual' is rejected by native compatibility gate");
    ctrl.stop();

    ctrl.setDisplayColorMode(QStringLiteral("auto"));
    ctrl.setDisplayPrimaries(QStringLiteral("display-p3"));
    ctrl.loadMedia(dummyVideo, 0.0, QStringLiteral("Non-Rec709 Primaries Rejection"));
    expect(!ctrl.nativeVideoEngineDiagnostics().value(QStringLiteral("fallbackReason")).toString().isEmpty(),
           "Non-Rec.709 displayPrimaries override is rejected by native compatibility gate");
    ctrl.stop();

    ctrl.setDisplayPrimaries(QStringLiteral("auto"));
    ctrl.setDisplayTrc(QStringLiteral("pq"));
    ctrl.loadMedia(dummyVideo, 0.0, QStringLiteral("Non-BT1886 TRC Rejection"));
    expect(!ctrl.nativeVideoEngineDiagnostics().value(QStringLiteral("fallbackReason")).toString().isEmpty(),
           "Non-BT.1886 displayTrc override is rejected by native compatibility gate");
    ctrl.stop();

    ctrl.setDisplayTrc(QStringLiteral("auto"));
    ctrl.setSdrToHdrEnabled(true);
    ctrl.loadMedia(dummyVideo, 0.0, QStringLiteral("SDR-to-HDR Rejection"));
    expect(!ctrl.nativeVideoEngineDiagnostics().value(QStringLiteral("fallbackReason")).toString().isEmpty(),
           "SDR-to-HDR override is rejected by native compatibility gate");
    ctrl.stop();

    ctrl.setSdrToHdrEnabled(false);
    ctrl.setCustomIccPath(QString());
    ctrl.setNativeVideoEngineEnabled(false);
}

void testMidQueueShuffleEofTraversal() {
    QTemporaryDir tmp;
    expect(tmp.isValid(), "Created temporary directory for shuffle EOF test");

    const QString t0 = tmp.filePath(QStringLiteral("01_alpha.wav"));
    const QString t1 = tmp.filePath(QStringLiteral("02_beta.wav"));
    const QString t2 = tmp.filePath(QStringLiteral("03_gamma.wav"));
    const QString t3 = tmp.filePath(QStringLiteral("04_delta.wav"));
    expect(writeSilentWav(t0, 350) && writeSilentWav(t1, 350)
               && writeSilentWav(t2, 350) && writeSilentWav(t3, 350),
           "Generated four short silent WAV fixtures for shuffle EOF traversal");

    PipeWireController pipewire(nullptr);
    AudioCapabilitySnapshot nullCaps;
    nullCaps.pipewireAvailable = false;
    nullCaps.alsaAvailable = false;
    pipewire.outputArbiter()->setCapabilities(nullCaps);

    MpvPlayerController ctrl(nullptr, &pipewire, nullptr);
    ctrl.ensureInitialized();
    expect(ctrl.rawHandle() != nullptr, "MpvPlayerController initialized for shuffle EOF test");
    mpv_set_option_string(ctrl.rawHandle(), "ao", "null");
    mpv_set_option_string(ctrl.rawHandle(), "audio-display", "no");

    // Deterministic RNG=0 produces shuffle bag [0, 2, 3, 1] when starting at mid-queue index 0.
    ctrl.setQueueShuffleRng([](int) { return 0; });
    ctrl.setAutoPlayNext(true);
    ctrl.setQueueLoopMode(QStringLiteral("shuffle"));
    ctrl.setQueue({t0, t1, t2, t3},
                  {QStringLiteral("Alpha"), QStringLiteral("Beta"), QStringLiteral("Gamma"), QStringLiteral("Delta")},
                  0);
    expect(ctrl.hasNextInQueue(), "Shuffle mode reports hasNextInQueue() == true");
    expect(ctrl.nextQueueTitle() == QStringLiteral("Gamma"),
           "Shuffle mode nextQueueTitle() previews shuffled next track (Gamma), not linear track (Beta)");

    ctrl.loadMedia(t0, 0.0, QStringLiteral("Alpha"));

    // Mid-queue EOF on index 0 must advance to index 2 (Gamma), NOT sequential index 1 (Beta)
    const bool shuffledToGamma = waitForCondition([&]() {
        return ctrl.queueIndex() == 2 && ctrl.currentPath() == t2;
    }, 6000);
    expect(shuffledToGamma,
           "Mid-queue EOF in shuffle mode advances 0 -> 2 (Gamma) instead of falling back to sequential 0 -> 1");

    const bool shuffledToDelta = waitForCondition([&]() {
        return ctrl.queueIndex() == 3 && ctrl.currentPath() == t3;
    }, 6000);
    expect(shuffledToDelta, "Shuffle EOF continues full-cycle traversal to index 3 (Delta)");

    const bool shuffledToBeta = waitForCondition([&]() {
        return ctrl.queueIndex() == 1 && ctrl.currentPath() == t1;
    }, 6000);
    expect(shuffledToBeta, "Shuffle EOF completes full-cycle coverage at index 1 (Beta)");

    // Next EOF crosses cycle boundary: must NOT repeat index 1 (Beta)
    const bool crossedCycleWithoutRepeat = waitForCondition([&]() {
        return ctrl.queueIndex() != 1 && ctrl.currentPath() != t1;
    }, 6000);
    expect(crossedCycleWithoutRepeat,
           "Shuffle EOF crosses cycle boundary without immediate back-to-back repeat");

    ctrl.stop();
}

void testDeferredVapourSynthProbeAndNvofCache() {
    MpvPlayerController::clearNvofPluginPathCacheForTest();
    PipeWireController pw(nullptr);
    VulkanTelemetry vk(nullptr);
    MpvPlayerController ctrl(&vk, &pw, nullptr, nullptr);

    expect(ctrl.vapourSynthProbeStateForTest() == 0,
           "MpvPlayerController construction does not eagerly trigger VapourSynth mpv/python3 probes");

    // Calling resolveNvofPluginPath repeatedly only performs one filesystem scan
    const QString firstPath = MpvPlayerController::resolveNvofPluginPathForTest();
    const int scansAfterFirst = MpvPlayerController::nvofResolveScanCountForTest();
    const QString secondPath = MpvPlayerController::resolveNvofPluginPathForTest();
    const QString thirdPath = MpvPlayerController::resolveNvofPluginPathForTest();
    expect(firstPath == secondPath && secondPath == thirdPath
               && scansAfterFirst == 1
               && MpvPlayerController::nvofResolveScanCountForTest() == 1,
           "MpvPlayerController::resolveNvofPluginPath() caches result and scans filesystem once");

    // Non-VapourSynth interpolation modes must NOT trigger probing
    ctrl.setInterpolationMode(QStringLiteral("off"));
    ctrl.setInterpolationMode(QStringLiteral("oversample"));
    expect(ctrl.vapourSynthProbeStateForTest() == 0,
           "Setting interpolation mode to 'off' or 'oversample' keeps VapourSynth probe deferred");

    // Requesting a VapourSynth interpolation mode triggers the lazy probe and transitions state out of Idle
    ctrl.setInterpolationMode(QStringLiteral("mvtools"));
    expect(waitForCondition([&]() { return ctrl.vapourSynthProbeStateForTest() == 2; }, 5000),
           "Requesting VapourSynth interpolation lazily runs probe once and reaches Done state");

    // Repeated ensureVapourSynthProbed() calls remain idempotent (Done)
    ctrl.ensureVapourSynthProbed();
    expect(ctrl.vapourSynthProbeStateForTest() == 2,
           "Repeated ensureVapourSynthProbed() calls do not re-trigger completed probe");
}

void testAsyncPropertyReadsWritesAndWorkerOffload() {
    QTemporaryDir tmp;
    expect(tmp.isValid(), "Created temporary directory for async property & worker I/O tests");

    const QString mediaA = tmp.filePath(QStringLiteral("alpha.wav"));
    const QString mediaB = tmp.filePath(QStringLiteral("beta.wav"));
    expect(writeSilentWav(mediaA, 4000), "Generated alpha.wav fixture");
    expect(writeSilentWav(mediaB, 4000), "Generated beta.wav fixture");

    // Sidecar subtitle, synced lyrics, and cover artwork for beta.wav
    const QString betaSub = tmp.filePath(QStringLiteral("beta.srt"));
    {
        QFile f(betaSub);
        expect(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "Created beta.srt fixture");
        f.write("1\n00:00:00,000 --> 00:00:03,000\nAsync Subtitle Line\n");
    }
    const QString betaLrc = tmp.filePath(QStringLiteral("beta.lrc"));
    {
        QFile f(betaLrc);
        expect(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "Created beta.lrc fixture");
        f.write("[00:00.10]First async lyric line\n[00:01.50]Second async lyric line\n");
    }
    const QString betaArt = tmp.filePath(QStringLiteral("cover.jpg"));
    {
        QFile f(betaArt);
        expect(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "Created cover.jpg sidecar artwork fixture");
        f.write("fake-jpeg-bytes");
    }

    PipeWireController pipewire(nullptr);
    AudioCapabilitySnapshot nullCaps;
    nullCaps.pipewireAvailable = false;
    nullCaps.alsaAvailable = false;
    pipewire.outputArbiter()->setCapabilities(nullCaps);

    MpvPlayerController ctrl(nullptr, &pipewire, nullptr);
    ctrl.ensureInitialized();

    // 1. Rapid session switch (alpha -> beta) verifies generation cancellation and background worker offload of synced lyrics
    ctrl.loadMedia(mediaA, 0.0, QStringLiteral("Alpha"));
    ctrl.loadMedia(mediaB, 0.0, QStringLiteral("Beta"));
    ctrl.setPaused(true);

    const bool settledOnBeta = waitForCondition([&]() {
        return ctrl.currentPath() == mediaB
               && ctrl.hasLyrics()
               && ctrl.lyricsLines().size() == 2;
    }, 6000);
    expect(settledOnBeta,
           "Background worker offloads synced lyrics discovery for current audio session without stale overwrite");

    // 1b. Video fixture verifies background worker offload of external subtitle discovery and sidecar artwork
    const QString videoPath = tmp.filePath(QStringLiteral("gamma.mkv"));
    const QString gammaSub = tmp.filePath(QStringLiteral("gamma.srt"));
    {
        QFile f(gammaSub);
        expect(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "Created gamma.srt fixture");
        f.write("1\n00:00:00,000 --> 00:00:02,000\nAsync Video Subtitle\n");
    }
    QProcess ffmpeg;
    ffmpeg.start(QStringLiteral("ffmpeg"),
                 {QStringLiteral("-y"), QStringLiteral("-loglevel"), QStringLiteral("error"),
                  QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("color=c=black:s=64x64:d=2"),
                  QStringLiteral("-c:v"), QStringLiteral("mpeg4"), videoPath});
    if (ffmpeg.waitForFinished(5000) && ffmpeg.exitCode() == 0 && QFile::exists(videoPath)) {
        ctrl.setNativeVideoEngineEnabled(false);
        mpv_set_property_string(ctrl.rawHandle(), "vo", "null");
        ctrl.setRenderContextReady(true);
        ctrl.loadMedia(videoPath, 0.0, QStringLiteral("Gamma"));
        ctrl.setPaused(true);
        const bool settledOnGamma = waitForCondition([&]() {
            return ctrl.currentPath() == videoPath
                   && ctrl.mediaInfo().value(QStringLiteral("artUrl")).toString().endsWith(QStringLiteral("cover.jpg"))
                   && !ctrl.subtitleTracks().isEmpty();
        }, 6000);
        expect(settledOnGamma,
               "Background worker offloads external subtitle discovery and sidecar artwork for video session");
    }

    // 2. Async live stats overlay activation & GUI-thread latency benchmark (< 1 ms per call)
    QElapsedTimer statsTimer;
    statsTimer.start();
    ctrl.setStatsOverlayActive(true);
    const double statsCallMs = static_cast<double>(statsTimer.nsecsElapsed()) / 1e6;
    std::cout << "[BENCH] setStatsOverlayActive(true) GUI-thread latency: " << statsCallMs << " ms\n";
    expect(statsCallMs < 5.0, "setStatsOverlayActive(true) returns without blocking GUI thread");

    // 3. Rapid picture & playback slider drags (25 async property writes) latency benchmark
    QElapsedTimer dragTimer;
    dragTimer.start();
    for (int i = 0; i < 25; ++i) {
        ctrl.setBrightness((i % 10) - 5);
        ctrl.setContrast((i % 8) - 4);
        ctrl.setSaturation((i % 6) - 3);
        ctrl.setHue((i % 4) - 2);
        ctrl.setGammaAdjust((i % 5) - 2);
    }
    const double totalDragMs = static_cast<double>(dragTimer.nsecsElapsed()) / 1e6;
    const double avgCallMs = totalDragMs / 125.0;
    std::cout << "[BENCH] 125 picture-control async property writes: total=" << totalDragMs
              << " ms, avg=" << avgCallMs << " ms/call\n";
    expect(avgCallMs < 1.0, "Rapid picture slider drags average < 1 ms per GUI-thread call");

    // Verify the final slider values propagated asynchronously into libmpv
    expect(waitForCondition([&]() { return mpvInt(ctrl.rawHandle(), "brightness") == -1; }, 2000),
           "Final async brightness value propagated cleanly to libmpv");
    expect(waitForCondition([&]() { return mpvInt(ctrl.rawHandle(), "contrast") == -4; }, 2000),
           "Final async contrast value propagated cleanly to libmpv");

    // 4. dumpFrameTimings() and collectDiagnosticsReport() succeed using cached async/observed state
    ctrl.dumpFrameTimings();
    const auto report = ctrl.collectDiagnosticsReport();
    expect(!PipelineDiagnostics::serialize(report).isEmpty(),
           "collectDiagnosticsReport succeeds with cached observed/async state");

    ctrl.setStatsOverlayActive(false);
    ctrl.stop();
}

void testHwdecCommaChainWhitelistValidation() {
    std::cout << "\n[TEST] applyHwdecOption accepts comma-separated HW decode fallback chains and rejects malformed tokens\n";
    MpvPlayerController ctrl(nullptr, nullptr, nullptr);
    ctrl.ensureInitialized();
    expect(ctrl.rawHandle() != nullptr, "libmpv initialized for hwdec whitelist test");

    ctrl.applyHwdecOption(QStringLiteral("nvdec,nvdec-copy,vulkan-copy"));
    expect(waitForCondition([&]() {
               return mpvString(ctrl.rawHandle(), "hwdec") == QStringLiteral("nvdec,nvdec-copy,vulkan-copy");
           }, 2000),
           "Comma-separated hwdec fallback chain propagated cleanly to libmpv");

    ctrl.applyHwdecOption(QStringLiteral("vaapi, vaapi-copy"));
    expect(waitForCondition([&]() {
               return mpvString(ctrl.rawHandle(), "hwdec") == QStringLiteral("vaapi,vaapi-copy");
           }, 2000),
           "Trimmed comma-separated hwdec chain accepted");

    // Malformed / injected options MUST be rejected without mutating libmpv's hwdec property
    ctrl.applyHwdecOption(QString());
    ctrl.applyHwdecOption(QStringLiteral("nvdec,"));
    ctrl.applyHwdecOption(QStringLiteral("nvdec,bogus-backend"));
    ctrl.applyHwdecOption(QStringLiteral("nvdec;rm -rf /"));
    QCoreApplication::processEvents();
    expect(mpvString(ctrl.rawHandle(), "hwdec") == QStringLiteral("vaapi,vaapi-copy"),
           "Invalid/injected hwdec tokens rejected without clobbering active hwdec chain");

    ctrl.stop();
}

void testVideoHoleViewportAndControllerTransportUnification() {
    std::cout << "\n[TEST] VideoViewportItem video-hole mode & MpvPlayerController transport unification\n";
    VideoViewportItem viewport;
    int holeCallbackCount = 0;
    QRectF lastHoleRect;
    bool lastHoleVisible = false;
    viewport.setVideoHoleGeometryCallback([&](const QRectF &rect, qreal, bool vis) {
        ++holeCallbackCount;
        lastHoleRect = rect;
        lastHoleVisible = vis;
    });

    expect(!viewport.videoHoleMode(), "VideoViewportItem starts with videoHoleMode=false");
    viewport.setSize(QSizeF(1280.0, 720.0));
    viewport.setVideoHoleMode(true);
    expect(viewport.videoHoleMode(), "VideoViewportItem toggles videoHoleMode=true");
    expect(viewport.stats().hostKind == SurfaceHostKind::WaylandSubsurface,
           "VideoViewportItem reports WaylandSubsurface hostKind in video-hole mode");
    expect(holeCallbackCount >= 1 && qFuzzyCompare(lastHoleRect.width(), 1280.0)
               && qFuzzyCompare(lastHoleRect.height(), 720.0),
           "VideoViewportItem invokes video-hole geometry callback on mode/size update");

    viewport.setSize(QSizeF(1920.0, 1080.0));
    expect(qFuzzyCompare(lastHoleRect.width(), 1920.0) && qFuzzyCompare(lastHoleRect.height(), 1080.0),
           "VideoViewportItem updates video-hole geometry on resize");
    expect(lastHoleVisible == viewport.isVisible(),
           "VideoViewportItem reports accurate visibility state to hole callback");

    MpvPlayerController controller(nullptr, nullptr, nullptr);
    controller.attachViewport(&viewport);
    expect(!controller.videoHoleActive(), "MpvPlayerController videoHoleActive is false before Direct HDR");
    expect(!controller.externalDirectWindowActive(),
           "MpvPlayerController externalDirectWindowActive is false before Direct HDR");
    expect(!viewport.videoHoleMode(),
           "MpvPlayerController::attachViewport synchronizes viewport videoHoleMode to active state");
    expect(controller.currentSubtitleText().isEmpty(),
           "MpvPlayerController::currentSubtitleText is empty with no loaded media");
    controller.attachViewport(nullptr);
}

void testDefaultWaylandSubsurfaceGracefulFallbackAndLifecycle() {
    std::cout << "\n[TEST] MpvPlayerController default WaylandSubsurface routing graceful fallback to Tier 2\n";
    QTemporaryDir tmp;
    expect(tmp.isValid(), "Created temporary directory for default Wayland subsurface fallback test");

    const QString videoPath = tmp.filePath(QStringLiteral("route_test.mkv"));
    QProcess ffmpeg;
    ffmpeg.start(QStringLiteral("ffmpeg"),
                 {QStringLiteral("-y"), QStringLiteral("-loglevel"), QStringLiteral("error"),
                  QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("color=c=blue:s=64x64:d=2"),
                  QStringLiteral("-c:v"), QStringLiteral("mpeg4"), videoPath});
    const bool createdVideo = ffmpeg.waitForFinished(5000) && ffmpeg.exitCode() == 0 && QFile::exists(videoPath);
    expect(createdVideo, "Generated synthetic MKV fixture for default Wayland subsurface fallback test");
    if (!createdVideo) {
        return;
    }

    // 1. Force default routing to WaylandSubsurface while stock `mpv` probe fails (simulates headless CI without mpv CLI)
    DirectHdrLauncher::clearMpvProbeCache();
    int probeCount = 0;
    DirectHdrLauncher::setMpvProbeFnForTest([&](QString *diagOut, DirectHdrLauncher::MpvVersion *) -> QString {
        ++probeCount;
        if (diagOut) *diagOut = QStringLiteral("stock mpv binary unavailable in headless CI");
        return {};
    });

    MpvPlayerController ctrl(nullptr, nullptr, nullptr);
    ctrl.ensureInitialized();
    mpv_set_property_string(ctrl.rawHandle(), "vo", "null");
    ctrl.setRenderContextReady(true);
    ctrl.setDefaultPlaybackRouteOverrideForTest(DefaultPlaybackRoute::WaylandSubsurface);

    int errorSignalCount = 0;
    QObject::connect(&ctrl, &MpvPlayerController::errorOccurred, &ctrl, [&](const QString &msg) {
        if (!msg.isEmpty()) ++errorSignalCount;
    });

    ctrl.loadMedia(videoPath, 0.0, QStringLiteral("Route Fallback Test"));
    const bool fellBackToEmbedded = waitForCondition([&]() {
        return probeCount >= 1
               && !ctrl.directHdrActive()
               && ctrl.hasMedia()
               && ctrl.currentPath() == videoPath
               && ctrl.activeTransport() != nullptr
               && !ctrl.activeTransport()->isIpcTransport();
    }, 4000);
    expect(fellBackToEmbedded,
           "Default WaylandSubsurface launch failure falls back cleanly to Tier 2 in-process libmpv without looping");
    expect(errorSignalCount == 0 && ctrl.lastError().isEmpty(),
           "Graceful Tier 2 fallback from default WaylandSubsurface does not emit errorOccurred or pollute lastError");
    expect(probeCount == 1,
           "Default WaylandSubsurface fallback does not re-trigger infinite mpv probe loops");

    // 2. Audio-only media bypasses WaylandSubsurface completely (never invokes mpv probe)
    const QString audioPath = tmp.filePath(QStringLiteral("route_audio.flac"));
    QProcess ffmpegAudio;
    ffmpegAudio.start(QStringLiteral("ffmpeg"),
                      {QStringLiteral("-y"), QStringLiteral("-loglevel"), QStringLiteral("error"),
                       QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("sine=frequency=440:duration=1"),
                       audioPath});
    if (ffmpegAudio.waitForFinished(5000) && ffmpegAudio.exitCode() == 0 && QFile::exists(audioPath)) {
        const int probesBeforeAudio = probeCount;
        ctrl.loadMedia(audioPath, 0.0, QStringLiteral("Audio Bypass"));
        QCoreApplication::processEvents();
        expect(ctrl.isAudioOnly() && !ctrl.directHdrActive() && probeCount == probesBeforeAudio,
               "Audio-only playback bypasses default WaylandSubsurface routing and stays on in-process libmpv");
    }

    // 3. Clean stop tears down state cleanly
    ctrl.stop();
    expect(!ctrl.hasMedia() && !ctrl.directHdrActive() && !ctrl.videoHoleActive(),
           "stop() cleanly resets media, Direct HDR, and video-hole state");

    ctrl.setDefaultPlaybackRouteOverrideForTest(std::nullopt);
    DirectHdrLauncher::setMpvProbeFnForTest({});
    DirectHdrLauncher::clearMpvProbeCache();
}

void testLazyMpvInitAsyncProbesAndNoEagerViewportAlloc() {
    std::cout << "\n[TEST] Lazy libmpv/Vulkan init, consolidated async VS/shader probes, and Route A zero-eager-alloc\n";
    MpvPlayerController::clearNvofPluginPathCacheForTest();
    MpvPlayerController::resetVapourSynthFsScanCountForTest();
    MpvPlayerController::resetCustomShaderScanCountForTest();

    VulkanTelemetry vk(nullptr);
    PipeWireController pw(nullptr);
    MpvPlayerController ctrl(&vk, &pw, nullptr, nullptr);

    expect(ctrl.rawHandle() == nullptr && !ctrl.engineActive(),
           "MpvPlayerController constructor does not eagerly initialize libmpv");
    expect(MpvPlayerController::vapourSynthFsScanCountForTest() == 0,
           "MpvPlayerController constructor performs zero synchronous VapourSynth filesystem scans");
    expect(MpvPlayerController::customShaderScanCountForTest() == 0,
           "MpvPlayerController constructor performs zero synchronous custom shader directory scans");

    VideoViewportItem vp;
    ctrl.attachViewport(&vp);
    expect(ctrl.rawHandle() == nullptr && !ctrl.engineActive(),
           "attachViewport() does not eagerly initialize embedded libmpv");
    expect(vp.bridge() != nullptr && vp.bridge()->mpv.load(std::memory_order_acquire) == nullptr,
           "attachViewport() leaves VideoViewportItem bridge mpv handle null until embedded playback starts");
    expect(!vp.renderReady(),
           "attachViewport() does not eagerly initialize Tier-2 render context or VulkanRingInterop");

    // Consolidated async VapourSynth + custom shader probes run off the constructor path.
    ctrl.ensureVapourSynthProbed();
    const bool asyncProbesDone = waitForCondition([&]() {
        return ctrl.vapourSynthProbeStateForTest() == 2
               && MpvPlayerController::customShaderScanCountForTest() >= 1;
    }, 5000);
    expect(asyncProbesDone,
           "ensureVapourSynthProbed() completes async VapourSynth and custom shader discovery");
    expect(MpvPlayerController::vapourSynthFsScanCountForTest() == 1,
           "ensureVapourSynthProbed() consolidates VapourSynth filesystem enumeration into a single scan");

    // Route A WaylandSubsurface launch attempt does not allocate libmpv prior to Tier-2 fallback;
    // when fallback triggers, libmpv is lazily initialized and attached to the viewport bridge.
    QTemporaryDir tmp;
    const QString videoPath = tmp.filePath(QStringLiteral("lazy_route_test.mkv"));
    QProcess ffmpeg;
    ffmpeg.start(QStringLiteral("ffmpeg"),
                 {QStringLiteral("-y"), QStringLiteral("-loglevel"), QStringLiteral("error"),
                  QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), QStringLiteral("color=c=green:s=64x64:d=1"),
                  QStringLiteral("-c:v"), QStringLiteral("mpeg4"), videoPath});
    if (tmp.isValid() && ffmpeg.waitForFinished(5000) && ffmpeg.exitCode() == 0 && QFile::exists(videoPath)) {
        DirectHdrLauncher::clearMpvProbeCache();
        bool mpvNullAtRouteAProbe = false;
        DirectHdrLauncher::setMpvProbeFnForTest([&](QString *diagOut, DirectHdrLauncher::MpvVersion *) -> QString {
            mpvNullAtRouteAProbe = (ctrl.rawHandle() == nullptr);
            if (diagOut) *diagOut = QStringLiteral("stock mpv unavailable for lazy fallback test");
            return {};
        });

        ctrl.setDefaultPlaybackRouteOverrideForTest(DefaultPlaybackRoute::WaylandSubsurface);
        ctrl.setRenderContextReady(true);
        ctrl.loadMedia(videoPath, 0.0, QStringLiteral("Lazy Route Fallback"));

        const bool lazyFallbackReady = waitForCondition([&]() {
            return ctrl.rawHandle() != nullptr
                   && ctrl.engineActive()
                   && ctrl.hasMedia()
                   && vp.bridge()->mpv.load(std::memory_order_acquire) == ctrl.rawHandle();
        }, 4000);
        expect(mpvNullAtRouteAProbe,
               "WaylandSubsurface Route A attempt does not allocate embedded libmpv prior to fallback");
        expect(lazyFallbackReady,
               "Tier-2 fallback lazily initializes libmpv and attaches handle to VideoViewportItem bridge");

        ctrl.stop();
        ctrl.setDefaultPlaybackRouteOverrideForTest(std::nullopt);
        DirectHdrLauncher::setMpvProbeFnForTest({});
        DirectHdrLauncher::clearMpvProbeCache();
    }

    ctrl.attachViewport(nullptr);
}

void testDirectHdrWaylandDecodedFramesAndFirstFrameTiming() {
    std::cout << "\n[TEST] DirectHDR / Wayland Route A decodedFrameCount, HDR10 video-params race guard, and firstFrameRendered on playback-restart\n";
    MpvPlayerController ctrl(nullptr, nullptr, nullptr);
    VideoViewportItem vp;
    ctrl.attachViewport(&vp);

    expect(ctrl.rawHandle() == nullptr && !ctrl.engineActive(),
           "Controller starts with zero eager embedded libmpv allocation");

    int firstFrameSignals = 0;
    QString hdrFormatAtFirstFrame;
    QString primariesAtFirstFrame;
    int bitDepthAtFirstFrame = 0;
    uint64_t decodedAtFirstFrame = 0;
    QObject::connect(&ctrl, &MpvPlayerController::firstFrameRendered, &ctrl, [&]() {
        ++firstFrameSignals;
        hdrFormatAtFirstFrame = ctrl.mediaInfo().value(QStringLiteral("hdrFormatTag")).toString();
        primariesAtFirstFrame = ctrl.mediaInfo().value(QStringLiteral("primaries")).toString();
        bitDepthAtFirstFrame = ctrl.mediaInfo().value(QStringLiteral("bitDepth")).toInt();
        decodedAtFirstFrame = ctrl.decodedFrameCount();
    });

    DirectHdrLauncher *launcher = ctrl.directLauncherForTest();
    expect(launcher != nullptr && launcher->ipcTransport() != nullptr,
           "DirectHdrLauncher and MpvIpcTransport are available");
    if (!launcher || !launcher->ipcTransport()) {
        ctrl.attachViewport(nullptr);
        return;
    }

    // Part 1: Direct IPC line dispatch when video-params/gamma arrives before playback-restart.
    launcher->setActiveForTest(true);
    expect(ctrl.directHdrActive(), "Controller enters DirectHDR active state");
    expect(ctrl.rawHandle() == nullptr && !ctrl.engineActive(),
           "Activating DirectHDR / Wayland Route A keeps embedded libmpv unallocated");
    expect(ctrl.decodedFrameCount() == 0,
           "DirectHDR decodedFrameCount starts at 0 before playback-restart");

    MpvIpcTransport *ipc = launcher->ipcTransport();
    ipc->processIncomingLine(R"({"event":"property-change","id":14,"name":"video-params/w","data":1920})");
    ipc->processIncomingLine(R"({"event":"property-change","id":15,"name":"video-params/h","data":1080})");
    expect(ctrl.hasVideoFrame(),
           "DirectHDR video-params/w+h marks hasVideoFrame=true");
    expect(firstFrameSignals == 0,
           "DirectHDR video-params/w+h does not emit firstFrameRendered before playback-restart");

    ipc->processIncomingLine(R"({"event":"property-change","id":16,"name":"video-params/gamma","data":"pq"})");
    expect(ctrl.mediaInfo().value(QStringLiteral("hdrFormatTag")).toString() == QStringLiteral("HDR10"),
           "DirectHDR video-params/gamma=pq populates HDR10 hdrFormatTag before firstFrameRendered");
    expect(firstFrameSignals == 0,
           "DirectHDR gamma update alone does not emit firstFrameRendered");

    ipc->processIncomingLine(R"({"event":"playback-restart"})");
    expect(firstFrameSignals == 1,
           "DirectHDR playback-restart emits firstFrameRendered");
    expect(ctrl.decodedFrameCount() == 1,
           "DirectHDR decodedFrameCount reports >= 1 after playback-restart even when 0-indexed estimated-frame-number is 0");
    expect(ctrl.rawHandle() == nullptr && !ctrl.engineActive(),
           "DirectHDR playback-restart preserves lazy embedded libmpv invariant (rawHandle stays null)");

    ipc->processIncomingLine(R"({"event":"property-change","id":24,"name":"estimated-frame-number","data":7})");
    expect(ctrl.decodedFrameCount() == 7,
           "DirectHDR decodedFrameCount tracks estimated-frame-number once > 0");

    ipc->processIncomingLine(R"({"event":"playback-restart"})");
    expect(firstFrameSignals == 1,
           "Repeated playback-restart does not duplicate firstFrameRendered within the same load");

    launcher->setActiveForTest(false);
    expect(!ctrl.directHdrActive() && ctrl.decodedFrameCount() == 0,
           "Deactivating DirectHDR resets decodedFrameCount to 0");

    // Part 2: IPC race over a real local socket where playback-restart arrives BEFORE video-params/gamma.
    {
        auto pumpUntil = [](const std::function<bool()> &pred, int timeoutMs) -> bool {
            QElapsedTimer t;
            t.start();
            while (t.elapsed() < timeoutMs) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                if (pred()) return true;
                QThread::msleep(5);
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            return pred();
        };
        QTemporaryDir sockDir;
        const QString sockPath = sockDir.path() + QStringLiteral("/direct_hdr_race.sock");
        QLocalServer server;
        QLocalServer::removeServer(sockPath);
        expect(server.listen(sockPath), "Mock mpv IPC server listens for HDR10 race test");

        QLocalSocket *serverConn = nullptr;
        QByteArray serverBuf;
        qint64 videoParamsReqId = 0;
        qint64 frameNumReqId = 0;
        QObject::connect(&server, &QLocalServer::newConnection, &server, [&]() {
            serverConn = server.nextPendingConnection();
            QObject::connect(serverConn, &QLocalSocket::readyRead, serverConn, [&]() {
                serverBuf.append(serverConn->readAll());
                while (true) {
                    const int nl = serverBuf.indexOf('\n');
                    if (nl < 0) break;
                    const QByteArray line = serverBuf.left(nl).trimmed();
                    serverBuf.remove(0, nl + 1);
                    const QJsonObject req = QJsonDocument::fromJson(line).object();
                    const QJsonArray cmd = req.value(QStringLiteral("command")).toArray();
                    if (cmd.size() >= 2 && cmd.at(0).toString() == QLatin1String("get_property")) {
                        const QString prop = cmd.at(1).toString();
                        const qint64 reqId = req.value(QStringLiteral("request_id")).toInteger(0);
                        if (prop == QLatin1String("video-params")) {
                            videoParamsReqId = reqId;
                        } else if (prop == QLatin1String("estimated-frame-number")) {
                            frameNumReqId = reqId;
                        }
                    }
                }
            });
        });

        MpvPlayerController raceCtrl(nullptr, nullptr, nullptr);
        VideoViewportItem raceVp;
        raceCtrl.attachViewport(&raceVp);
        int raceFirstFrames = 0;
        QString raceHdrAtFirstFrame;
        QString racePrimariesAtFirstFrame;
        int raceBitDepthAtFirstFrame = 0;
        uint64_t raceDecodedAtFirstFrame = 0;
        QObject::connect(&raceCtrl, &MpvPlayerController::firstFrameRendered, &raceCtrl, [&]() {
            ++raceFirstFrames;
            raceHdrAtFirstFrame = raceCtrl.mediaInfo().value(QStringLiteral("hdrFormatTag")).toString();
            racePrimariesAtFirstFrame = raceCtrl.mediaInfo().value(QStringLiteral("primaries")).toString();
            raceBitDepthAtFirstFrame = raceCtrl.mediaInfo().value(QStringLiteral("bitDepth")).toInt();
            raceDecodedAtFirstFrame = raceCtrl.decodedFrameCount();
        });

        DirectHdrLauncher *raceLauncher = raceCtrl.directLauncherForTest();
        raceLauncher->setActiveForTest(true);
        raceLauncher->ipcTransport()->connectToSocket(sockPath);

        const bool connected = pumpUntil([&]() {
            return serverConn != nullptr && raceLauncher->ipcTransport()->isConnected();
        }, 2000);
        expect(connected, "MpvIpcTransport connects to mock mpv IPC server");

        if (connected) {
            // Emit playback-restart BEFORE any video-params/gamma property-change.
            serverConn->write("{\"event\":\"playback-restart\"}\n");
            serverConn->flush();

            const bool queriedVideoParams = pumpUntil([&]() {
                return videoParamsReqId > 0 && frameNumReqId > 0;
            }, 2000);
            expect(queriedVideoParams,
                   "playback-restart with empty gamma queries video-params and estimated-frame-number");
            expect(raceFirstFrames == 0,
                   "firstFrameRendered is deferred until video-params reply returns");

            // Reply with HDR10 video-params and 0-indexed frame number.
            const QByteArray frameReply =
                QStringLiteral("{\"request_id\":%1,\"error\":\"success\",\"data\":0}\n").arg(frameNumReqId).toUtf8();
            const QByteArray vpReply =
                QStringLiteral("{\"request_id\":%1,\"error\":\"success\",\"data\":{\"gamma\":\"pq\",\"primaries\":\"bt.2020\",\"pixelformat\":\"yuv420p10\",\"w\":1920,\"h\":1080}}\n")
                    .arg(videoParamsReqId)
                    .toUtf8();
            serverConn->write(frameReply);
            serverConn->write(vpReply);
            serverConn->flush();

            const bool gotFirstFrame = pumpUntil([&]() { return raceFirstFrames == 1; }, 2000);
            expect(gotFirstFrame, "firstFrameRendered fires once after video-params reply");
            expect(raceHdrAtFirstFrame == QStringLiteral("HDR10"),
                   "hdrFormatTag is HDR10 at the exact moment firstFrameRendered fires");
            expect(racePrimariesAtFirstFrame == QStringLiteral("bt.2020") && raceBitDepthAtFirstFrame == 10,
                   "primaries (bt.2020) and bitDepth (10) are synced before firstFrameRendered");
            expect(raceDecodedAtFirstFrame == 1,
                   "decodedFrameCount is >= 1 at firstFrameRendered even when estimated-frame-number=0");
            expect(raceCtrl.rawHandle() == nullptr && !raceCtrl.engineActive(),
                   "HDR10 IPC race guard preserves lazy embedded libmpv invariant");

            // Part 3: Audio-only / unavailable video-params fallback must still emit playbackRestarted.
            raceLauncher->setActiveForTest(false);
            raceLauncher->setActiveForTest(true);
            int launcherRestartCount = 0;
            QObject::connect(raceLauncher, &DirectHdrLauncher::playbackRestarted, raceLauncher, [&]() {
                ++launcherRestartCount;
            });
            videoParamsReqId = 0;
            serverConn->write("{\"event\":\"playback-restart\"}\n");
            serverConn->flush();
            const bool queriedAgain = pumpUntil([&]() { return videoParamsReqId > 0; }, 2000);
            expect(queriedAgain, "Audio-only playback-restart with empty gamma queries video-params");
            const QByteArray unavailableReply =
                QStringLiteral("{\"request_id\":%1,\"error\":\"property unavailable\",\"data\":null}\n")
                    .arg(videoParamsReqId)
                    .toUtf8();
            serverConn->write(unavailableReply);
            serverConn->flush();
            const bool fallbackEmitted = pumpUntil([&]() { return launcherRestartCount == 1; }, 2000);
            expect(fallbackEmitted,
                   "Unavailable/null video-params reply falls back cleanly and emits playbackRestarted");
        }

        raceLauncher->ipcTransport()->disconnectSocket(true);
        raceLauncher->setActiveForTest(false);
        raceCtrl.attachViewport(nullptr);
    }

    ctrl.attachViewport(nullptr);
}

} // namespace

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    testLazyMpvInitAsyncProbesAndNoEagerViewportAlloc();
    testDirectHdrWaylandDecodedFramesAndFirstFrameTiming();
    testRuntimeAoAndAlsaReleaseSignals();
    testGaplessPreQueueAndClearBehaviors();
    testBoundedCueClipPlaybackAndReset();
    testExternalPrimaryAndSecondarySubtitles();
    testSingleFileLoadClearsOldQueue();
    testNativeSdrIccAndDebandContract();
    testMidQueueShuffleEofTraversal();
    testDeferredVapourSynthProbeAndNvofCache();
    testAsyncPropertyReadsWritesAndWorkerOffload();
    testHwdecCommaChainWhitelistValidation();
    testVideoHoleViewportAndControllerTransportUnification();
    testDefaultWaylandSubsurfaceGracefulFallbackAndLifecycle();

    if (g_failures > 0) {
        std::cerr << "\n[SUMMARY] " << g_failures << " test(s) FAILED.\n";
        return 1;
    }
    std::cout << "\n[SUMMARY] All MpvPlayerController audiophile/gapless/CUE/subtitle tests PASSED.\n";
    return 0;
}
