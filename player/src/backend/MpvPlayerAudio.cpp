#include "backend/MpvPlayerController.hpp"
#include "backend/MpvAsyncHelpers.hpp"
#include "backend/MpvPlayerNative.hpp"
#if LUMA_HAS_NATIVE_PLACEBO
#include "video/native/NativeVideoEngine.hpp"
#endif
#include "core/MediaHelpers.hpp"
#include "core/UrlSanitizer.hpp"
#include "ipc/HubClient.hpp"
#include "video/MpvRenderPolicy.hpp"

#include <mpv/client.h>

#include <QClipboard>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QProcess>
#include <QGuiApplication>
#include <QImage>
#include <QScreen>
#include <QScopedValueRollback>
#include <QSet>
#include <QStandardPaths>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <thread>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <cmath>
#include <numeric>

namespace luma {


StreamAudioSpec MpvPlayerController::buildCurrentStreamAudioSpec() const {
    StreamAudioSpec spec;
    spec.codec = m_mediaInfo.value(QStringLiteral("audioCodec")).toString();
    const int sr = m_mediaInfo.value(QStringLiteral("audioSampleRate")).toInt();
    spec.sampleRateHz = (sr >= 8000) ? static_cast<uint32_t>(sr) : 48000u;
    const int bd = m_mediaInfo.value(QStringLiteral("audioBitDepth")).toInt();
    spec.bitDepth = (bd > 0) ? bd : 16;
    const QString chStr = m_mediaInfo.value(QStringLiteral("audioChannels")).toString().toLower();
    if (chStr.contains(QLatin1String("7.1"))) spec.channels = 8;
    else if (chStr.contains(QLatin1String("5.1"))) spec.channels = 6;
    else if (chStr.contains(QLatin1String("mono")) || chStr == QLatin1String("1")) spec.channels = 1;
    else spec.channels = 2;
    spec.isAudioOnly = m_isAudioOnly;
    spec.isLiveStream = m_isLiveStream;
    spec.isLossless = m_mediaInfo.value(QStringLiteral("isHiResAudio")).toBool();
    spec.isDsd = StreamAudioSpec::isCodecDsd(spec.codec);
    spec.isHbrBitstream = StreamAudioSpec::isCodecHbr(spec.codec);
    const double sizeMB = m_mediaInfo.value(QStringLiteral("fileSizeMB")).toDouble();
    spec.fileSizeBytes = static_cast<qint64>(std::max(0.0, sizeMB) * 1024.0 * 1024.0);
    return spec;
}

void MpvPlayerController::selectAudioDevice(const QString &deviceName) {
    const QString norm = deviceName.trimmed().isEmpty() ? QStringLiteral("auto") : deviceName.trimmed();
    if (m_activeAudioDevice == norm) return;
    if ((norm.startsWith(QLatin1String("alsa")) || norm.startsWith(QLatin1String("pulse")))
        && deferNativeUnsupported(QStringLiteral("non-PipeWire audio device"), [this, deviceName] { selectAudioDevice(deviceName); })) return;
    m_activeAudioDevice = norm;
    if (m_pipewire) {
        m_pipewire->setSelectedSink(norm);
    }
    const QString mpvDev = AudioOutputArbiter::normalizeDeviceUri(m_activeAudioDevice);
#if LUMA_HAS_NATIVE_PLACEBO
    if (nativePlaybackSelected() || nativeTransitionPending()) {
        if (nativePlaybackSelected()) m_native->engine->setAudioTarget(norm.startsWith(QLatin1String("pipewire/")) ? norm.mid(9) : norm);
    } else
#endif
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("audio-device"), mpvDev});
    } else if (m_mpv && !m_pipewire) {
        mpvSetStringAsync("audio-device", mpvDev);
    }
    m_alsaDetachedForPause = false;
    applyPipeWireAudioConfig();
    emit audioStateChanged();
}

void MpvPlayerController::applyPipeWireAudioConfig() {
    if (!m_pipewire) return;
    const StreamAudioSpec audioSpec = buildCurrentStreamAudioSpec();
    m_pipewire->setCurrentStreamSpec(audioSpec);
    if (nativePlaybackSelected() || nativeTransitionPending()) {
        const bool requiresMpvAudio = (m_pipewire->sessionMode() != QLatin1String("standard-pcm")
                                       || m_pipewire->passthroughEnabled()
                                       || m_pipewire->camillaDspEnabled()
                                       || !m_pipewire->buildMpvAudioFilter().isEmpty()
                                       || !m_pipewire->buildMpvResamplerOption().isEmpty());
        if (requiresMpvAudio) {
            deferNativeUnsupported(QStringLiteral("audio DSP/exclusive/passthrough"),
                                   [this] { applyPipeWireAudioConfig(); });
            return;
        }
        m_lastAudioRoute = m_pipewire->planCurrentRoute();
        m_lastDspCompile = m_pipewire->compileCurrentDsp();
        return;
    }
    if (!hasMedia() && !m_mpv && !m_directHdrActive) {
        m_lastAudioRoute = m_pipewire->planCurrentRoute();
        return;
    }
    m_lastAudioRoute = hasMedia() ? m_pipewire->activateCurrentRoute() : m_pipewire->planCurrentRoute();
    m_lastDspCompile = m_pipewire->compileCurrentDsp();

    // Compute deterministic A/V sync decision (forbids display-resample on passthrough/bit-perfect/DoP!)
    const FramePacingStats fp = m_framePacer.stats();
    FramePacingInput syncIn;
    syncIn.displayRefreshHz = fp.presentationRefreshHz;
    syncIn.presentationRefreshNs = fp.hasHardwarePresentation ? static_cast<int64_t>(fp.presentationRefreshNs) : 0;
    syncIn.videoFps = m_mediaInfo.value(QStringLiteral("fps")).toDouble();
    syncIn.displaySyncRequested = (m_interpolationMode == QStringLiteral("oversample"));
    syncIn.vsInterpolationActive = isVsInterpolationActive();
    syncIn.directScanoutActive = fp.zeroCopyScanout || m_directHdrActive;
    syncIn.isAudioOnly = m_isAudioOnly;

    const double extDspMs = m_pipewire->camillaDspActive() ? m_pipewire->camillaDspLatencyMs() : 0.0;
    const bool dspInGraphCompensated = !m_pipewire->camillaDspActive();
    m_lastSyncDecision = m_syncArbiter.decide(syncIn, m_lastAudioRoute, extDspMs,
                                              dspInGraphCompensated, m_audioDelay * 1000.0);

    const QString spdifStr = m_lastAudioRoute.mpvSpdif;
    const QString afStr = m_lastAudioRoute.bypassDsp ? QString() : m_lastDspCompile.mpvAf;
    const QString resampStr = m_lastAudioRoute.bypassDsp ? QString() : m_lastDspCompile.mpvResamplerOpts;
    const QString devStr = m_lastAudioRoute.mpvAudioDevice;

    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("audio-spdif"), spdifStr});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("audio-device"), devStr});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("af"), afStr});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("audio-swresample-o"), resampStr});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("video-sync"), m_lastSyncDecision.mpvVideoSync});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("audio-delay"), m_lastSyncDecision.effectiveAudioDelaySec()});
        return;
    }
    if (!m_mpv) return;

    mpvSetStringAsync("audio-spdif", spdifStr);
    mpvSetStringAsync("af", afStr);
    mpvSetStringAsync("audio-exclusive", m_lastAudioRoute.mpvAudioExclusive ? "yes" : "no");
    mpvSetStringAsync("gapless-audio", m_lastSyncDecision.gaplessActive ? "yes" : "weak");
    if (!m_alsaDetachedForPause || !m_paused) {
        const QString plannedAo = m_lastAudioRoute.mpvAo;
        if (!plannedAo.isEmpty() && plannedAo != m_appliedMpvAo) {
            const QString prevAo = m_appliedMpvAo;
            m_appliedMpvAo = plannedAo;
            mpvSetStringAsync("ao", plannedAo, [this, plannedAo, prevAo](int err) {
                if (err < 0 && m_appliedMpvAo == plannedAo) {
                    m_appliedMpvAo = prevAo;
                }
            });
        }
        if (!devStr.isEmpty()) {
            mpvSetStringAsync("audio-device", devStr);
        }
    }

    // Enforce Atomic Bypass Invariants on Bit-Perfect / Passthrough / DSD
    if (m_lastAudioRoute.lockUnityVolume) {
        double unity = 100.0;
        mpv_set_property_async(m_mpv, 0, "volume", MPV_FORMAT_DOUBLE, &unity);
        mpvSetStringAsync("replaygain", "no");
    }
    if (m_lastAudioRoute.lockSpeedUnity) {
        double spd1 = 1.0;
        mpv_set_property_async(m_mpv, 0, "speed", MPV_FORMAT_DOUBLE, &spd1);
    }
    if (m_lastAudioRoute.forbidDisplayResample) {
        mpvSetStringAsync("video-sync", m_lastSyncDecision.mpvVideoSync);
        mpvSetStringAsync("interpolation", "no");
    }
    if (std::abs(m_lastSyncDecision.effectiveAudioDelaySec() - m_audioDelay) > 0.001) {
        double effDelay = m_lastSyncDecision.effectiveAudioDelaySec();
        mpv_set_property_async(m_mpv, 0, "audio-delay", MPV_FORMAT_DOUBLE, &effDelay);
    }

    const QByteArray rs = resampStr.toUtf8();
    if (!resampStr.isEmpty()) {
        mpvSetStringAsync("audio-swresample-o", rs, [this, resampStr](int err) {
            if (MpvAsyncHelpers::shouldRevertAudioSwresample(resampStr, err) && m_mpv) {
                qWarning().noquote() << "[LumaCinema] Failed to apply audio-swresample-o=" << resampStr
                                     << "; reverting to default resampler.";
                mpvSetStringAsync("audio-swresample-o", "");
            }
        });
    } else {
        mpvSetStringAsync("audio-swresample-o", rs);
    }
    if (hasMedia() && (m_session.phase() == PlaybackSession::Phase::Playing
                       || m_session.phase() == PlaybackSession::Phase::Paused)) {
        syncGaplessPreQueue();
    }
}

void MpvPlayerController::detachAlsaAudioOutput() {
    if (!m_mpv || m_directHdrActive) return;
    mpvSetStringAsync("audio-device", "null");
    mpvSetStringAsync("ao", "null");
    m_appliedMpvAo = QStringLiteral("null");
}

void MpvPlayerController::reattachAudioAfterPauseRelease() {
    m_alsaDetachedForPause = false;
    if (m_pipewire) {
        m_pipewire->setPlaybackActive(true);
    }
    applyPipeWireAudioConfig();
}

void MpvPlayerController::onAlsaDevicePauseReleased(int /*cardIndex*/) {
    m_alsaDetachedForPause = true;
    detachAlsaAudioOutput();
}

void MpvPlayerController::onAlsaDevicePreempted(int /*cardIndex*/) {
    m_alsaDetachedForPause = true;
    if (m_mpv && !m_directHdrActive && !nativePlaybackSelected() && !nativeTransitionPending()) {
        flushProgress();
        int pauseFlag = 1;
        mpv_set_property_async(m_mpv, 0, "pause", MPV_FORMAT_FLAG, &pauseFlag);
        m_paused = true;
        if (m_session.phase() == PlaybackSession::Phase::Playing) {
            m_session.setPhase(PlaybackSession::Phase::Paused);
        }
        syncTimers();
        emit playbackStateChanged();
    } else if (!paused()) {
        setPaused(true);
    }
    detachAlsaAudioOutput();
    showOsd(QStringLiteral("ALSA 独占设备已被其他应用接管，已暂停播放"));
}

int MpvPlayerController::resolveNextPreQueueIndex() const {
    if (m_queueIndex < 0 || m_queuePaths.isEmpty()) return -1;
    if (m_queueIndex + 1 < m_queuePaths.size()) {
        return m_queueIndex + 1;
    }
    if (m_queueLoopMode == QStringLiteral("all") && m_queuePaths.size() > 1) {
        return 0;
    }
    return -1;
}

bool MpvPlayerController::canPreQueueIndex(int index,
                                           QString *targetOut,
                                           QString *safePathOut,
                                           QString *titleOut,
                                           int *sourceIdOut,
                                           QStringList *headersOut) const {
    if (index < 0 || index >= m_queuePaths.size()) return false;
    // Bounded virtual tracks (CUE sheets) require explicit start/end reconfiguration per track,
    // so they advance cleanly via MPV_EVENT_END_FILE -> playNextInQueue instead of mpv append.
    if (isBoundedClipActive()) return false;
    const double nextClipStart = (index < m_queueClipStarts.size()) ? m_queueClipStarts[index] : 0.0;
    const double nextClipEnd = (index < m_queueClipEnds.size()) ? m_queueClipEnds[index] : 0.0;
    if (nextClipStart > 0.0 || nextClipEnd > 0.0) return false;
    QString target = m_queuePaths[index].trimmed();
    if (target.isEmpty()) return false;
    if (target.startsWith(QStringLiteral("file://"))) {
        target = QUrl(target).toLocalFile();
    }
    const QString safePath = UrlSanitizer::redact(target);
    if (!isAudioPath(safePath) || detectLiveUrl(safePath)) return false;

    const int sid = (index < m_queueSourceIds.size()) ? m_queueSourceIds[index] : 0;
    const QStringList hdrs = (index < m_queueHeaders.size()) ? m_queueHeaders[index] : QStringList{};
    // Remote items needing async HubClient auth-header resolution stay on playNextInQueue -> loadfile replace.
    if (sid > 0 && hdrs.isEmpty()) return false;

    const QUrl url(target);
    const bool isHttp = url.scheme().compare(QStringLiteral("http"), Qt::CaseInsensitive) == 0
                        || url.scheme().compare(QStringLiteral("https"), Qt::CaseInsensitive) == 0;
    if (isHttp && m_hubClient && m_hubClient->connected()) return false;
    if (!hdrs.isEmpty() && hdrs != m_session.request().httpHeaders) return false;

    const QString rawTitle = (index < m_queueTitles.size()) ? m_queueTitles[index].trimmed() : QString();
    QString title = rawTitle.isEmpty() ? QFileInfo(safePath).completeBaseName() : rawTitle;
    if (title.isEmpty()) title = safePath;

    if (targetOut) *targetOut = target;
    if (safePathOut) *safePathOut = safePath;
    if (titleOut) *titleOut = title;
    if (sourceIdOut) *sourceIdOut = sid;
    if (headersOut) *headersOut = hdrs;
    return true;
}

void MpvPlayerController::clearPreQueuedEntries(bool clearMpvPlaylist) {
    if (clearMpvPlaylist && m_mpv && !m_directHdrActive
        && (m_preQueuedQueueIndex >= 0 || m_preQueuedTransitionPending)) {
        const char *cmd[] = {"playlist-clear", nullptr};
        mpv_command(m_mpv, cmd);
    }
    m_preQueuedQueueIndex = -1;
    m_preQueuedTarget.clear();
    m_preQueuedSafePath.clear();
    m_preQueuedTitle.clear();
    m_preQueuedSourceId = 0;
    m_preQueuedHeaders.clear();
    m_preQueuedTransitionPending = false;
}

void MpvPlayerController::syncGaplessPreQueue() {
    if (m_preQueuedTransitionPending) return;
    const bool eligibleMode = m_mpv && !m_directHdrActive
                              && !nativePlaybackSelected() && !nativeTransitionPending()
                              && hasMedia() && m_isAudioOnly && !m_isLiveStream
                              && m_lastSyncDecision.usePlaylistPreQueue
                              && m_autoPlayNext && !m_autoPlaySuppressedForCurrent
                              && m_endAction != QStringLiteral("loop")
                              && m_endAction != QStringLiteral("close")
                              && m_queueLoopMode != QStringLiteral("one")
                              && m_queueLoopMode != QStringLiteral("shuffle");
    if (!eligibleMode) {
        clearPreQueuedEntries(true);
        return;
    }

    const int nextIndex = resolveNextPreQueueIndex();
    QString target;
    QString safePath;
    QString title;
    int sid = 0;
    QStringList hdrs;
    if (!canPreQueueIndex(nextIndex, &target, &safePath, &title, &sid, &hdrs)) {
        clearPreQueuedEntries(true);
        return;
    }

    if (m_preQueuedQueueIndex == nextIndex && m_preQueuedTarget == target) {
        return;
    }

    clearPreQueuedEntries(true);
    const QByteArray utf8 = target.toUtf8();
    const char *cmd[] = {"loadfile", utf8.constData(), "append", nullptr};
    if (mpv_command(m_mpv, cmd) >= 0) {
        m_preQueuedQueueIndex = nextIndex;
        m_preQueuedTarget = target;
        m_preQueuedSafePath = safePath;
        m_preQueuedTitle = title;
        m_preQueuedSourceId = sid;
        m_preQueuedHeaders = hdrs;
    }
}

void MpvPlayerController::commitPreQueuedTransition() {
    if (m_preQueuedQueueIndex < 0) return;

    const int nextIdx = m_preQueuedQueueIndex;
    const QString target = m_preQueuedTarget;
    const QString title = m_preQueuedTitle;
    const int sid = m_preQueuedSourceId;
    const QStringList hdrs = m_preQueuedHeaders;

    m_preQueuedQueueIndex = -1;
    m_preQueuedTarget.clear();
    m_preQueuedSafePath.clear();
    m_preQueuedTitle.clear();
    m_preQueuedSourceId = 0;
    m_preQueuedHeaders.clear();
    m_preQueuedTransitionPending = false;

    if (m_mpv) {
        // Drop the finished previous entry from mpv's playlist while keeping the newly playing file intact.
        const char *cmd[] = {"playlist-clear", nullptr};
        mpv_command(m_mpv, cmd);
    }

    const PlaybackSession::Request req = makeSessionRequest(target, 0.0, title, hdrs, sid, false);
    resetSessionMetadata(true);
    m_session.beginLoad(req, true, 0.0);
    emit resumeHintChanged();
    loadSyncedLyrics(req.target);
    m_queueIndex = nextIdx;
    m_queuePolicy.onCurrentIndexSelected(m_queueIndex);
    m_currentPath = req.safePath;
    m_currentSourceId = req.sourceId;
    m_mediaTitle = req.title;
    m_isAudioOnly = req.audioOnly;
    m_isLiveStream = false;
    emit queueChanged();
}


} // namespace luma
