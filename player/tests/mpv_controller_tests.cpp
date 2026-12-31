#include "audio/PipeWireController.hpp"
#include "backend/MpvPlayerController.hpp"
#include "gpu/VulkanTelemetry.hpp"

#include <mpv/client.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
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

    // 1. Runtime ao switching to ALSA exclusive
    ctrl.selectAudioDevice(QStringLiteral("alsa/hw:1,0"));
    expect(mpvString(ctrl.rawHandle(), "ao") == QStringLiteral("alsa"),
           "applyPipeWireAudioConfig updates embedded libmpv ao to 'alsa' at runtime");
    expect(mpvString(ctrl.rawHandle(), "audio-device") == QStringLiteral("alsa/hw:1,0"),
           "applyPipeWireAudioConfig applies planned ALSA audio-device");

    // 2. alsaDevicePauseReleased detaches libmpv ALSA handle and setPaused(false) re-attaches it
    emit pipewire.outputArbiter()->alsaDevicePauseReleased(1);
    expect(mpvString(ctrl.rawHandle(), "ao") == QStringLiteral("null"),
           "alsaDevicePauseReleased detaches libmpv by setting ao=null");
    expect(mpvString(ctrl.rawHandle(), "audio-device") == QStringLiteral("null"),
           "alsaDevicePauseReleased detaches libmpv by setting audio-device=null");

    // While paused and detached, an unrelated audio config signal must not prematurely re-open ALSA
    emit pipewire.audioConfigChanged();
    expect(mpvString(ctrl.rawHandle(), "ao") == QStringLiteral("null"),
           "audioConfigChanged while paused+detached preserves ao=null until resume");

    ctrl.setPaused(false);
    expect(mpvString(ctrl.rawHandle(), "ao") == QStringLiteral("alsa"),
           "setPaused(false) re-applies planned ao='alsa' after pause release");
    expect(mpvString(ctrl.rawHandle(), "audio-device") == QStringLiteral("alsa/hw:1,0"),
           "setPaused(false) re-applies planned audio-device after pause release");

    // 3. alsaDevicePreempted pauses playback, drops ALSA handle, and surfaces an OSD message
    const bool unpausedOk = waitForCondition([&]() { return !ctrl.paused(); }, 2000);
    expect(unpausedOk, "Controller reflects unpaused state before preemption test");

    emit pipewire.outputArbiter()->alsaDevicePreempted(1);
    expect(ctrl.paused(), "alsaDevicePreempted pauses playback immediately");
    expect(mpvString(ctrl.rawHandle(), "ao") == QStringLiteral("null"),
           "alsaDevicePreempted drops ALSA handle (ao=null)");
    expect(mpvString(ctrl.rawHandle(), "audio-device") == QStringLiteral("null"),
           "alsaDevicePreempted drops ALSA handle (audio-device=null)");
    expect(!ctrl.osdText().trimmed().isEmpty(),
           "alsaDevicePreempted notifies user with a concise OSD message");

    // 4. Sandbox gating (blocked-sandbox) falls back cleanly to PipeWire
    pipewire.outputArbiter()->setCapabilities(makeAlsaAndPipeWireCaps(/*pipewireAvailable=*/true));
    pipewire.outputArbiter()->setSandboxed(true, QStringLiteral("flatpak"));
    ctrl.setPaused(false);
    expect(pipewire.reserveDeviceState() == QStringLiteral("blocked-sandbox"),
           "Sandbox gating preserves blocked-sandbox state in AudioOutputArbiter");
    expect(mpvString(ctrl.rawHandle(), "ao") == QStringLiteral("pipewire,pulse"),
           "Sandboxed ALSA selection falls back runtime ao to PipeWire");
    expect(mpvString(ctrl.rawHandle(), "audio-device") == QStringLiteral("auto"),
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

} // namespace

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    testRuntimeAoAndAlsaReleaseSignals();
    testGaplessPreQueueAndClearBehaviors();
    testBoundedCueClipPlaybackAndReset();
    testExternalPrimaryAndSecondarySubtitles();
    testSingleFileLoadClearsOldQueue();

    if (g_failures > 0) {
        std::cerr << "\n[SUMMARY] " << g_failures << " test(s) FAILED.\n";
        return 1;
    }
    std::cout << "\n[SUMMARY] All MpvPlayerController audiophile/gapless/CUE/subtitle tests PASSED.\n";
    return 0;
}
