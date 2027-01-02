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


PlaybackSession::Request MpvPlayerController::makeSessionRequest(const QString &pathOrUrl,
                                                                double resumeSec,
                                                                const QString &displayTitle,
                                                                const QStringList &httpHeaders,
                                                                int sourceId,
                                                                bool liveStream,
                                                                double clipStartSec,
                                                                double clipEndSec,
                                                                const QString &logicalPath) const {
    PlaybackSession::Request req;
    QString target = pathOrUrl.trimmed();
    if (target.startsWith(QStringLiteral("file://"))) {
        target = QUrl(target).toLocalFile();
    }
    const QString trimmedLogical = logicalPath.trimmed();
    req.target = target;
    req.originalTarget = target;
    req.safePath = trimmedLogical.isEmpty() ? UrlSanitizer::redact(target)
                                            : UrlSanitizer::redact(trimmedLogical);
    req.httpHeaders = httpHeaders;
    req.sourceId = sourceId;
    req.resumeSec = (std::isfinite(resumeSec) && resumeSec > 0.0) ? resumeSec : 0.0;
    const double cleanStart = (std::isfinite(clipStartSec) && clipStartSec > 0.0) ? clipStartSec : 0.0;
    const double cleanEnd = (std::isfinite(clipEndSec) && clipEndSec > cleanStart) ? clipEndSec : 0.0;
    req.clipStartSec = cleanStart;
    req.clipEndSec = cleanEnd;
    const QString trimmedTitle = displayTitle.trimmed();
    req.explicitTitle = !trimmedTitle.isEmpty();
    req.title = req.explicitTitle ? trimmedTitle : QFileInfo(req.safePath).completeBaseName();
    if (req.title.isEmpty()) req.title = req.safePath;
    req.audioOnly = isAudioPath(req.target) || isAudioPath(req.safePath);
    req.liveStream = liveStream || detectLiveUrl(req.safePath);
    return req;
}

double MpvPlayerController::activeClipStartSec() const {
    if (m_isLiveStream) return 0.0;
    const double s = m_session.request().clipStartSec;
    return (std::isfinite(s) && s > 0.0) ? s : 0.0;
}

double MpvPlayerController::activeClipEndSec() const {
    if (m_isLiveStream) return 0.0;
    const double s = activeClipStartSec();
    const double e = m_session.request().clipEndSec;
    return (std::isfinite(e) && e > s) ? e : 0.0;
}

bool MpvPlayerController::isBoundedClipActive() const {
    return !m_isLiveStream && m_session.request().isBoundedClip();
}

void MpvPlayerController::resetSessionMetadata(bool embedded) {
    // Shared reset contract for embedded and Direct HDR loads so no stale title, track,
    // chapter, color or EOF state leaks from the previous session.
    m_lastError.clear();
    resetAbLoopSilent();
    resetPositionState(0.0, /*emitSignals=*/false);
    m_duration = 0.0;
    m_rawDuration = 0.0;
    m_videoBitrateKbps = 0.0;
    m_bitrateHistory.clear();
    m_liveStats.clear();
    m_eofReached = false;
    m_eofReported = false;
    m_autoPlaySuppressedForCurrent = false;
    m_hdrFormatTag.clear();
    m_directOutGamma.clear();
    m_directOutPrimaries.clear();
    m_directOutMaxLuma = 0.0;
    m_mediaInfo.clear();
    m_rawTrackList.clear();
    m_audioTracks.clear();
    m_subtitleTracks.clear();
    m_chapters.clear();
    m_currentSubtitleText.clear();
    m_autoDiscoveredSubPaths.clear();
    m_cachedSidecarArtUrl.clear();
    m_embeddedOutGamma.clear();
    m_estimatedFrameNumber.store(0, std::memory_order_relaxed);
    m_cachedFrameDropCount = 0;
    m_cachedEstimatedVfFps = 0.0;
    m_statsBatchInFlight = false;
    ++m_mediaInfoBatchSeq;
    m_hdrSplashEmittedForSession = false;
    m_sidecarArtProbedForSession = false;
    m_activeAudioTrack = 0;
    m_activeSubtitleTrack = 0;
    m_secondarySubtitleTrack = 0;
    m_chapterIndex = -1;
    m_chapterTitle.clear();
    if (embedded) {
        m_timingBuf->reset();
        m_framePacer.reset();
        m_presentedFrames.store(0, std::memory_order_relaxed);
        m_firstFrameEmittedForLoad = false;
    }
}

void MpvPlayerController::loadMediaDirectHdr(const QString &pathOrUrl,
                                             double resumeSec,
                                             const QString &displayTitle,
                                             const QStringList &httpHeaders,
                                             int sourceId,
                                             bool liveStream,
                                             double clipStartSec,
                                             double clipEndSec,
                                             const QString &logicalPath) {
    if (pathOrUrl.trimmed().isEmpty()) {
        return;
    }
    if (!consumeQueueLoadMatch(pathOrUrl, sourceId, clipStartSec, clipEndSec, logicalPath)) {
        resetQueueState();
    }
    flushProgress();
    clearPreQueuedEntries(true);
    cancelNativePlayback();
    m_autoSubsurfaceLaunchPending = false;
    if (m_directHdrActive) {
        stopDirectPlayback();
    }

    const PlaybackSession::Request req = makeSessionRequest(
        pathOrUrl, resumeSec, displayTitle, httpHeaders, sourceId, liveStream,
        clipStartSec, clipEndSec, logicalPath);
    resetSessionMetadata(false);
    resetPositionState(std::max(0.0, req.resumeSec), /*emitSignals=*/false);
    if (req.clipEndSec > req.clipStartSec) {
        m_duration = req.clipEndSec - req.clipStartSec;
    }
    m_session.beginLoad(req, false, 0.0);
    loadSyncedLyrics(req.target);
    m_currentPath = req.safePath;
    m_currentSourceId = req.sourceId;
    m_mediaTitle = req.title;
    m_isAudioOnly = req.audioOnly;
    m_isLiveStream = req.liveStream;

    if (m_mpv) {
        const char *stopCmd[] = {"stop", nullptr};
        mpv_command_async(m_mpv, 0, stopCmd);
    }

    emit mediaStateChanged();
    emit mediaInfoChanged();
    emit tracksChanged();
    emit bitrateChanged();
    if (!resolveSessionStream(req, true)) launchCinemaDirectHdr();
}

void MpvPlayerController::loadLiveChannel(const QString &url,
                                          const QString &channelName,
                                          const QString &userAgent,
                                          const QString &referrer) {
    QStringList hdrs;
    if (!userAgent.trimmed().isEmpty()) {
        hdrs << QStringLiteral("User-Agent: %1").arg(userAgent.trimmed());
    }
    if (!referrer.trimmed().isEmpty()) {
        hdrs << QStringLiteral("Referer: %1").arg(referrer.trimmed());
    }
    loadMedia(url, 0.0, channelName, hdrs, 0, true);
}

void MpvPlayerController::loadMedia(const QString &pathOrUrl,
                                    double resumeSec,
                                    const QString &displayTitle,
                                    const QStringList &httpHeaders,
                                    int sourceId,
                                    bool liveStream,
                                    double clipStartSec,
                                    double clipEndSec,
                                    const QString &logicalPath) {
    loadMediaInternal(pathOrUrl, resumeSec, displayTitle, httpHeaders, sourceId,
                      liveStream, clipStartSec, clipEndSec, logicalPath,
                      /*forceEmbeddedFallback=*/false);
}

void MpvPlayerController::loadMediaInternal(const QString &pathOrUrl,
                                            double resumeSec,
                                            const QString &displayTitle,
                                            const QStringList &httpHeaders,
                                            int sourceId,
                                            bool liveStream,
                                            double clipStartSec,
                                            double clipEndSec,
                                            const QString &logicalPath,
                                            bool forceEmbeddedFallback) {
    if (pathOrUrl.trimmed().isEmpty()) {
        return;
    }

    if (!consumeQueueLoadMatch(pathOrUrl, sourceId, clipStartSec, clipEndSec, logicalPath)) {
        resetQueueState();
    }
    flushProgress();
    clearPreQueuedEntries(false);
    cancelNativePlayback();
    m_autoSubsurfaceLaunchPending = false;
    m_native->fallbackAudio = m_native->fallbackSubtitle = -2;
    if (m_directHdrActive) {
        stopDirectPlayback();
    }

    const PlaybackSession::Request req = makeSessionRequest(
        pathOrUrl, resumeSec, displayTitle, httpHeaders, sourceId, liveStream,
        clipStartSec, clipEndSec, logicalPath);
    resetSessionMetadata(true);
    if (req.clipEndSec > req.clipStartSec) {
        m_duration = req.clipEndSec - req.clipStartSec;
    }
    if (m_hasVideoFrame) {
        m_hasVideoFrame = false;
        emit videoFrameChanged();
    }
    const double resumedFromSec = (req.resumeSec > 5.0) ? req.resumeSec : 0.0;
    m_session.beginLoad(req, true, resumedFromSec);
    emit resumeHintChanged();
    loadSyncedLyrics(req.target);
    m_currentPath = req.safePath;
    m_currentSourceId = req.sourceId;
    m_mediaTitle = req.title;
    m_isAudioOnly = req.audioOnly;
    m_isLiveStream = req.liveStream;

    if (nativeVideoEngineEnabled()) {
        if (resolveSessionStream(req, false) || tryNativePlayback(req)) {
            emit mediaStateChanged();
            emit mediaInfoChanged();
            emit tracksChanged();
            return;
        }
    }

    // Tier 0: Default Wayland single-window subsurface routing when Wayland + wl_subcompositor
    // are available (strictly capability-based; falls back cleanly to Tier 2 on failure).
    if (evaluateDefaultPlaybackRoute(req, forceEmbeddedFallback) == DefaultPlaybackRoute::WaylandSubsurface) {
        resetPositionState(std::max(0.0, req.resumeSec), /*emitSignals=*/false);
        m_session.setEmbeddedLoadedForCurrent(false);
        m_autoSubsurfaceLaunchPending = true;
        if (m_idleTrimTimer) m_idleTrimTimer->stop();
        if (m_seekPendingGuardTimer) m_seekPendingGuardTimer->stop();
        if (m_seekPending) {
            m_seekPending = false;
            m_seekTarget = -1.0;
            emit seekPendingChanged();
        }
        emit mediaStateChanged();
        emit mediaInfoChanged();
        emit tracksChanged();
        emit bitrateChanged();
        if (!resolveSessionStream(req, true)) {
            launchCinemaDirectHdrInternal(/*autoRoutedSubsurface=*/true);
        }
        return;
    }

    ensureInitialized();
    if (!m_mpv) return;

    if (!m_renderContextReady && !m_isAudioOnly) {
        m_session.deferUntilRenderContextReady(req);
        if (m_renderReadyGuardTimer) {
            m_renderReadyGuardTimer->start();
        }
        emit mediaStateChanged();
        emit mediaInfoChanged();
        emit tracksChanged();
        return;
    }

    if (m_idleTrimTimer) m_idleTrimTimer->stop();
    if (m_seekPendingGuardTimer) m_seekPendingGuardTimer->stop();
    if (m_seekPending) {
        m_seekPending = false;
        m_seekTarget = -1.0;
        emit seekPendingChanged();
    }

    if (resolveSessionStream(req, false)) {
        emit mediaStateChanged();
        emit mediaInfoChanged();
        emit tracksChanged();
        return;
    }
    loadMediaDirectToMpv(req);
}

bool MpvPlayerController::resolveSessionStream(const PlaybackSession::Request &req, bool directHdr) {
    if (!m_activeProxyToken.isEmpty() && m_hubClient) {
        m_hubClient->releaseStream(m_activeProxyToken);
        m_activeProxyToken.clear();
    }
    const QUrl url(req.target);
    const bool isHttp = url.scheme().compare(QStringLiteral("http"), Qt::CaseInsensitive) == 0
                        || url.scheme().compare(QStringLiteral("https"), Qt::CaseInsensitive) == 0;
    if (!isHttp || req.liveStream || !m_hubClient || !m_hubClient->connected()) return false;

    // Both cold Direct HDR and embedded playback use the same admission and
    // lease ownership. A loopback NAS is still an upstream source, not implicitly
    // one of our proxies. Return-to-embedded uses originalTarget to reacquire.
    const uint64_t loadGen = m_session.generation();
    const QPointer<MpvPlayerController> owner(this);
    const QPointer<HubClient> hub(m_hubClient);
    m_session.setPhase(PlaybackSession::Phase::Resolving);
    m_hubClient->resolveStreamAsync(
        req.target, req.sourceId, /*preferProxy=*/true, req.liveStream, req.audioOnly,
        [this, owner, hub, loadGen, req, directHdr](const ResolvedStreamInfo &resolved) {
            if (!owner || m_session.generation() != loadGen) {
                if (resolved.proxied && !resolved.proxyToken.isEmpty() && hub) {
                    hub->releaseStream(resolved.proxyToken);
                }
                return;
            }
            if (!resolved.ok || resolved.playUrl.isEmpty()) {
                stop();
                // stop() clears the old decoder/lease, then restore only the
                // failed request so the existing retry control remains useful.
                m_session.beginLoad(req, false, req.resumeSec);
                m_session.setPhase(PlaybackSession::Phase::Error);
                m_currentPath = req.safePath;
                m_currentSourceId = req.sourceId;
                m_mediaTitle = req.title;
                m_isAudioOnly = req.audioOnly;
                m_isLiveStream = req.liveStream;
                resetPositionState(std::max(0.0, req.resumeSec), /*emitSignals=*/false);
                m_lastError = resolved.error.isEmpty() ? QStringLiteral("无法解析远程媒体流") : resolved.error;
                emit mediaStateChanged();
                flushPositionSignals(/*forceEmitPosition=*/true, /*forceEmitSeconds=*/true);
                emit errorOccurred(m_lastError);
                showOsd(m_lastError);
                return;
            }
            PlaybackSession::Request effective = req;
            effective.target = resolved.playUrl;
            effective.sourceId = resolved.sourceId;
            effective.httpHeaders = resolved.proxied ? QStringList{} : resolved.httpHeaders;
            effective.confinedProxy = resolved.proxied;
            if (resolved.proxied && !resolved.proxyToken.isEmpty()) {
                m_activeProxyToken = resolved.proxyToken;
                ++m_proxyRevision;
            }
            m_session.request() = effective;
            m_session.setPhase(PlaybackSession::Phase::Loading);
            m_currentSourceId = effective.sourceId;
            if (directHdr) launchCinemaDirectHdrInternal(m_autoSubsurfaceLaunchPending);
            else if (!tryNativePlayback(effective)) loadMediaDirectToMpv(effective);
        });
    return true;
}

void MpvPlayerController::loadMediaDirectToMpv(const PlaybackSession::Request &req, bool preciseResume, std::optional<bool> paused) {
    ensureInitialized();
    if (!m_mpv) return;
    if (m_native) {
        m_native->pauseAfterFallbackSeek = false;
        m_native->pauseAfterFallbackSeekGeneration = 0;
    }
    if (m_native->suppressMpv && !m_native->startingMpv) {
        m_native->generation = m_session.generation();
        m_native->pendingNative.reset();
        m_native->pendingMpv = req;
        m_native->desiredPaused = paused.value_or(false);
        m_native->deadline.start();
        continueNativeTransition();
        return;
    }
    const bool isRemote = req.target.contains(QStringLiteral("://"));
    CacheBudgetRequest cacheReq;
    if (req.liveStream) {
        cacheReq.profile = MediaCacheProfile::LiveStream;
    } else if (req.audioOnly) {
        cacheReq.profile = isRemote ? MediaCacheProfile::PureAudioRemote : MediaCacheProfile::PureAudioLocal;
    } else {
        cacheReq.profile = isRemote ? MediaCacheProfile::RemoteVideo : MediaCacheProfile::LocalVideo;
    }
    cacheReq.userLocalVideoMB = m_localCacheMB;
    cacheReq.userRemoteVideoMB = m_remoteCacheMB;
    const CacheBudgetDecision cacheDec = CacheBudgetPolicy::compute(cacheReq);
    m_lastCacheBudgetMB = cacheDec.demuxerMaxBytesMB;

    mpvSetStringAsync("demuxer-max-bytes",
                      QStringLiteral("%1MiB").arg(cacheDec.demuxerMaxBytesMB));
    mpvSetStringAsync("demuxer-max-back-bytes",
                      QStringLiteral("%1MiB").arg(cacheDec.demuxerMaxBackBytesMB));

    if (!req.httpHeaders.isEmpty()) {
        const QByteArray joined = req.httpHeaders.join(QLatin1Char(',')).toUtf8();
        mpvSetStringAsync("http-header-fields", joined);
    } else {
        mpvSetStringAsync("http-header-fields", "");
    }

    const double clipStart = (!m_isLiveStream && std::isfinite(req.clipStartSec) && req.clipStartSec > 0.0)
                                 ? req.clipStartSec
                                 : 0.0;
    const double clipEnd = (!m_isLiveStream && std::isfinite(req.clipEndSec) && req.clipEndSec > clipStart)
                               ? req.clipEndSec
                               : 0.0;
    const bool bounded = !m_isLiveStream && (clipStart > 0.0 || clipEnd > 0.0);

    if (bounded) {
        double relResume = (std::isfinite(req.resumeSec) && req.resumeSec > (preciseResume ? 0.0 : 1.0))
                               ? req.resumeSec
                               : 0.0;
        if (clipEnd > clipStart && relResume > 0.0) {
            const double maxResume = std::max(0.0, clipEnd - clipStart - 0.5);
            relResume = std::min(relResume, maxResume);
        }
        const double effectiveStart = clipStart + relResume;
        if (effectiveStart > 0.0) {
            const QByteArray startOpt = QByteArray::number(effectiveStart, 'f', 6);
            mpvSetStringAsync("start", startOpt);
        } else {
            mpvSetStringAsync("start", "none");
        }
    } else if (req.resumeSec > (preciseResume ? 0.0 : 1.0) && !m_isLiveStream) {
        const QByteArray startOpt = QByteArray::number(req.resumeSec, 'f', preciseResume ? 6 : 2);
        mpvSetStringAsync("start", startOpt);
    } else {
        mpvSetStringAsync("start", "none");
    }

    if (bounded && clipEnd > 0.0) {
        const QByteArray endOpt = QByteArray::number(clipEnd, 'f', 6);
        mpvSetStringAsync("end", endOpt);
    } else {
        mpvSetStringAsync("end", "none");
    }

    if (m_alsaDetachedForPause && !paused.value_or(false)) {
        reattachAudioAfterPauseRelease();
    }

    const QByteArray utf8 = req.target.toUtf8();
    const char *cmd[] = {"loadfile", utf8.constData(), "replace", nullptr};
    mpv_command_async(m_mpv, m_native->startingMpv ? m_native->loadReply : 0, cmd);

    int pauseFlag = paused.value_or(false) ? 1 : 0;
    if (paused) m_paused = *paused;
    mpv_set_property_async(m_mpv, 0, "pause", MPV_FORMAT_FLAG, &pauseFlag);

    emit mediaStateChanged();
    emit mediaInfoChanged();
    emit tracksChanged();
    flushPositionSignals(/*forceEmitPosition=*/true, /*forceEmitSeconds=*/true);
    emit bitrateChanged();
    emit playbackStateChanged();
}

void MpvPlayerController::setQueue(const QStringList &paths,
                                   const QStringList &titles,
                                   int startIndex,
                                   const QVariantList &sourceIds,
                                   const QVariantList &headersList,
                                   const QVariantList &clipStarts,
                                   const QVariantList &clipEnds,
                                   const QStringList &logicalPaths) {
    m_queuePaths = paths;
    m_queueTitles = titles;
    m_queueSourceIds.clear();
    m_queueHeaders.clear();
    m_queueClipStarts.clear();
    m_queueClipEnds.clear();
    m_queueLogicalPaths.clear();
    for (int i = 0; i < paths.size(); ++i) {
        m_queueSourceIds.append(i < sourceIds.size() ? sourceIds[i].toInt() : 0);
        m_queueHeaders.append(i < headersList.size() ? headersList[i].toStringList() : QStringList{});
        const double cs = (i < clipStarts.size()) ? clipStarts[i].toDouble() : 0.0;
        const double ce = (i < clipEnds.size()) ? clipEnds[i].toDouble() : 0.0;
        m_queueClipStarts.append((std::isfinite(cs) && cs > 0.0) ? cs : 0.0);
        m_queueClipEnds.append((std::isfinite(ce) && ce > 0.0) ? ce : 0.0);
        m_queueLogicalPaths.append(i < logicalPaths.size() ? logicalPaths[i] : QString());
    }
    m_queueIndex = std::clamp(startIndex, -1, static_cast<int>(paths.size()) - 1);
    m_queuePolicy.onQueueReset(static_cast<int>(m_queuePaths.size()), m_queueIndex);
    m_queueLoadPending = (m_queueIndex >= 0 && !m_queuePaths.isEmpty());
    clearPreQueuedEntries(true);
    if (hasMedia() && (m_session.phase() == PlaybackSession::Phase::Playing
                       || m_session.phase() == PlaybackSession::Phase::Paused)) {
        syncGaplessPreQueue();
    }
    emit queueChanged();
}

void MpvPlayerController::resetQueueState() {
    m_queueLoadPending = false;
    const bool hadQueue = !m_queuePaths.isEmpty() || m_queueIndex != -1;
    m_queuePaths.clear();
    m_queueTitles.clear();
    m_queueSourceIds.clear();
    m_queueHeaders.clear();
    m_queueClipStarts.clear();
    m_queueClipEnds.clear();
    m_queueLogicalPaths.clear();
    m_queueIndex = -1;
    m_queuePolicy.onQueueReset(0, -1);
    if (hadQueue) {
        emit queueChanged();
    }
}

bool MpvPlayerController::consumeQueueLoadMatch(const QString &pathOrUrl,
                                                int sourceId,
                                                double clipStartSec,
                                                double clipEndSec,
                                                const QString &logicalPath) {
    if (m_preservingQueue) {
        return true;
    }
    if (!m_queueLoadPending || m_queueIndex < 0 || m_queueIndex >= m_queuePaths.size()) {
        return false;
    }
    const QString incoming = pathOrUrl.trimmed();
    const QString expected = m_queuePaths[m_queueIndex].trimmed();
    const QString expectedLogical = (m_queueIndex < m_queueLogicalPaths.size())
                                        ? m_queueLogicalPaths[m_queueIndex].trimmed()
                                        : QString();
    const int expectedSid = (m_queueIndex < m_queueSourceIds.size()) ? m_queueSourceIds[m_queueIndex] : 0;
    const double expectedStart = (m_queueIndex < m_queueClipStarts.size()) ? m_queueClipStarts[m_queueIndex] : 0.0;
    const double expectedEnd = (m_queueIndex < m_queueClipEnds.size()) ? m_queueClipEnds[m_queueIndex] : 0.0;
    const double normStart = (std::isfinite(clipStartSec) && clipStartSec > 0.0) ? clipStartSec : 0.0;
    const double normEnd = (std::isfinite(clipEndSec) && clipEndSec > 0.0) ? clipEndSec : 0.0;
    const bool pathMatches = (incoming == expected)
                             || (!logicalPath.trimmed().isEmpty() && logicalPath.trimmed() == expectedLogical);
    const bool clipMatches = (std::abs(normStart - expectedStart) < 1e-3)
                             && (std::abs(normEnd - expectedEnd) < 1e-3);
    if (pathMatches && sourceId == expectedSid && clipMatches) {
        m_queueLoadPending = false;
        return true;
    }
    return false;
}

void MpvPlayerController::setQueueShuffleRng(QueueTraversalPolicy::BoundedRng rng) {
    m_queuePolicy.setRng(std::move(rng));
}

bool MpvPlayerController::playQueueIndexInternal(int index, bool fromPolicy, const QString &osdPrefix) {
    if (index < 0 || index >= m_queuePaths.size()) {
        return false;
    }
    const QString path = m_queuePaths[index];
    if (path.trimmed().isEmpty()) {
        return false;
    }
    clearPreQueuedEntries(true);
    m_queueIndex = index;
    if (!fromPolicy) {
        m_queuePolicy.onCurrentIndexSelected(m_queueIndex);
    }
    const QString title = (m_queueIndex < m_queueTitles.size()) ? m_queueTitles[m_queueIndex] : QString();
    const int sid = (m_queueIndex < m_queueSourceIds.size()) ? m_queueSourceIds[m_queueIndex] : 0;
    const QStringList hdrs = (m_queueIndex < m_queueHeaders.size()) ? m_queueHeaders[m_queueIndex] : QStringList{};
    const double cs = (m_queueIndex < m_queueClipStarts.size()) ? m_queueClipStarts[m_queueIndex] : 0.0;
    const double ce = (m_queueIndex < m_queueClipEnds.size()) ? m_queueClipEnds[m_queueIndex] : 0.0;
    const QString lpath = (m_queueIndex < m_queueLogicalPaths.size()) ? m_queueLogicalPaths[m_queueIndex] : QString();
    m_queueLoadPending = true;
    emit queueChanged();
    if (sid > 0 && hdrs.isEmpty() && !m_isLiveStream) {
        // Remote episode needs live auth header resolution via HubClient before loadMedia!
        emit queueRemoteItemRequested(path, title, sid);
        const QString prefix = osdPrefix.isEmpty() ? QStringLiteral("切换：%1") : osdPrefix;
        showOsd(prefix.arg(title.isEmpty() ? QFileInfo(path).completeBaseName() : title));
        return true;
    }
    loadMedia(path, 0.0, title, hdrs, sid, m_isLiveStream, cs, ce, lpath);
    const QString prefix = osdPrefix.isEmpty() ? QStringLiteral("播放：%1") : osdPrefix;
    showOsd(prefix.arg(m_mediaTitle));
    return true;
}

void MpvPlayerController::handleEndOfFileQueuePolicy() {
    if (m_endAction == QStringLiteral("loop") || m_queueLoopMode == QStringLiteral("one")) {
        replayFromStart();
        return;
    }
    if (m_endAction == QStringLiteral("close")) {
        emit closePlayerRequested();
        return;
    }
    if (!m_autoPlayNext || m_autoPlaySuppressedForCurrent) {
        return;
    }
    m_queuePolicy.advanceForEof(m_queueIndex, [this](int idx) {
        return playQueueIndexInternal(idx, true, QStringLiteral("下一项：%1"));
    });
}

bool MpvPlayerController::playNextInQueue() {
    return m_queuePolicy.advanceManualNext(m_queueIndex, [this](int idx) {
        return playQueueIndexInternal(idx, true, QStringLiteral("下一项：%1"));
    }) >= 0;
}

bool MpvPlayerController::playPrevInQueue() {
    if (m_queueIndex > 0 && m_queueIndex - 1 < m_queuePaths.size()) {
        return playQueueIndex(m_queueIndex - 1);
    }
    return false;
}

bool MpvPlayerController::playQueueIndex(int index) {
    return playQueueIndexInternal(index, false);
}

void MpvPlayerController::togglePause() {
    if (m_eofReached && !externalDirectWindowActive()) {
        replayFromStart();
        return;
    }
    setPaused(!paused());
}

void MpvPlayerController::setPaused(bool pause) {
    if (m_native && !pause) {
        m_native->desiredPaused = false;
        m_native->pauseAfterFallbackSeek = false;
        m_native->pauseAfterFallbackSeekGeneration = 0;
    }
    if (nativePlaybackSelected() || nativeTransitionPending()) {
        if (pause) flushProgress();
        m_native->desiredPaused = m_paused = pause;
#if LUMA_HAS_NATIVE_PLACEBO
        if (nativePlaybackSelected()) m_native->engine->setPaused(pause);
#endif
        syncTimers();
        emit playbackStateChanged();
        return;
    }
    auto *tx = activeTransport();
    if (!tx || !tx->isAvailable()) return;
    if (!tx->isIpcTransport()) {
        if (pause) {
            flushProgress();
        } else if (m_alsaDetachedForPause) {
            reattachAudioAfterPauseRelease();
        }
    } else if (pause) {
        flushProgress();
    }
    tx->setPropertyBool("pause", pause);
}

void MpvPlayerController::replayFromStart() {
    m_eofReached = false;
    m_eofReported = false;
    seekAbsolute(0.0);
    setPaused(false);
    emit playbackStateChanged();
    showOsd(QStringLiteral("从头播放"));
}

QString MpvPlayerController::hwdecDisplayLabel() const {
    return HwDecRouter::displayLabel(m_hwdecActive);
}

bool MpvPlayerController::hwdecUsingHardware() const {
    return HwDecRouter::isHardwareBackend(m_hwdecActive);
}

void MpvPlayerController::stop() {
    flushProgress();
    clearPreQueuedEntries(true);
    m_alsaDetachedForPause = false;
    m_autoSubsurfaceLaunchPending = false;
    cancelNativePlayback();
    stopDirectPlayback();

    // Clear ANY pending deferred load so closing before renderContextReady NEVER causes zombie playback!
    m_session.clearPending();
    m_session.clearPendingDirectReturnPos();
    if (m_renderReadyGuardTimer) m_renderReadyGuardTimer->stop();
    if (m_seekPendingGuardTimer) m_seekPendingGuardTimer->stop();
    if (m_seekPending) {
        m_seekPending = false;
        m_seekTarget = -1.0;
        emit seekPendingChanged();
    }

    if (!m_activeProxyToken.isEmpty() && m_hubClient) {
        m_hubClient->releaseStream(m_activeProxyToken);
        m_activeProxyToken.clear();
    }
    if (m_pipewire) {
        m_pipewire->setPlaybackActive(false);
        m_pipewire->outputArbiter()->notifyPlaybackState(false);
    }

    if (m_mpv) {
        const char *cmd[] = {"stop", nullptr};
        mpv_command_async(m_mpv, 0, cmd);
        mpvSetStringAsync("start", "none");
        mpvSetStringAsync("end", "none");
        // P2-05: Shrink demuxer cache ceilings while idle via CacheBudgetPolicy
        CacheBudgetRequest idleReq;
        idleReq.profile = MediaCacheProfile::Idle;
        const CacheBudgetDecision idleDec = CacheBudgetPolicy::compute(idleReq);
        m_lastCacheBudgetMB = idleDec.demuxerMaxBytesMB;
        mpvSetStringAsync("demuxer-max-bytes",
                          QStringLiteral("%1MiB").arg(idleDec.demuxerMaxBytesMB));
        mpvSetStringAsync("demuxer-max-back-bytes",
                          QStringLiteral("%1MiB").arg(idleDec.demuxerMaxBackBytesMB));
    }
    m_session.reset();
    m_currentPath.clear();
    m_currentSourceId = 0;
    m_mediaTitle.clear();
    m_hwdecActive = QStringLiteral("software");
    m_paused = true;
    m_eofReached = false;
    m_eofReported = false;
    m_autoPlaySuppressedForCurrent = false;
    m_isAudioOnly = false;
    m_isLiveStream = false;
    if (!m_lyricsLines.isEmpty() || m_currentLyricIndex != -1) {
        m_lyricsLines.clear();
        m_currentLyricIndex = -1;
        emit lyricsChanged();
        emit currentLyricIndexChanged();
    }
    if (m_hasVideoFrame) {
        m_hasVideoFrame = false;
        emit videoFrameChanged();
    }
    m_hdrFormatTag.clear();
    resetAbLoopSilent();
    emit resumeHintChanged();
    resetPositionState(0.0, /*emitSignals=*/false);
    m_duration = 0.0;
    m_rawDuration = 0.0;
    m_videoBitrateKbps = 0.0;
    m_bitrateHistory.clear();
    m_liveStats.clear();
    m_mediaInfo.clear();
    m_rawTrackList.clear();
    m_audioTracks.clear();
    m_subtitleTracks.clear();
    m_chapters.clear();
    m_currentSubtitleText.clear();
    m_autoDiscoveredSubPaths.clear();
    m_cachedSidecarArtUrl.clear();
    m_embeddedOutGamma.clear();
    m_estimatedFrameNumber.store(0, std::memory_order_relaxed);
    m_cachedFrameDropCount = 0;
    m_cachedEstimatedVfFps = 0.0;
    m_statsBatchInFlight = false;
    ++m_mediaInfoBatchSeq;
    m_hdrSplashEmittedForSession = false;
    m_sidecarArtProbedForSession = false;
    syncTimers();
    emit mediaStateChanged();
    emit playbackStateChanged();
    emit mediaInfoChanged();
    emit tracksChanged();
    flushPositionSignals(/*forceEmitPosition=*/true, /*forceEmitSeconds=*/true);
    emit bitrateChanged();
#ifdef __GLIBC__
    // libmpv tears down decode/filter threads asynchronously after the stop command.
    // Trim once quickly and once more after 6s idle to return freed arena pages to the OS.
    QTimer::singleShot(700, this, []() { ::malloc_trim(0); });
    if (m_idleTrimTimer) m_idleTrimTimer->start();
#endif
}

void MpvPlayerController::seekAbsolute(double seconds) {
    if (!std::isfinite(seconds)) return;
    double clamped = std::max(0.0, seconds);
    const double clipStart = activeClipStartSec();
    const bool bounded = isBoundedClipActive();
    if (bounded && m_duration > 0.0) {
        clamped = std::min(clamped, std::max(0.0, m_duration - 0.05));
    }
    const double mpvTarget = bounded ? (clipStart + clamped) : clamped;
    const bool wasEof = m_eofReached;
    m_eofReached = false;
    m_eofReported = false;
    if (wasEof) {
        emit playbackStateChanged();
    }
    if (nativePlaybackSelected() || nativeTransitionPending()) {
        m_seekTarget = clamped;
        m_seekPending = true;
#if LUMA_HAS_NATIVE_PLACEBO
        if (nativePlaybackSelected()) m_native->engine->seekAbsolute(clamped);
#endif
        if (m_native->pendingNative) m_native->pendingNative->resumeSec = clamped;
        if (m_native->pendingMpv) m_native->pendingMpv->resumeSec = clamped;
        if (m_native->startingMpv) deferNativeUnsupported(QStringLiteral("seek during fallback"), [this, clamped] { seekAbsolute(clamped); });
        emit seekPendingChanged();
        applyPositionUpdate(clamped, /*forceEmitPosition=*/true, /*forceEmitSeconds=*/true);
        return;
    }
    auto *tx = activeTransport();
    if (!tx || !tx->isAvailable()) return;
    if (!tx->isIpcTransport()) {
        clearPreQueuedEntries(true);
    }
    m_seekTarget = clamped;
    m_seekPending = true;
    m_forceNextPositionEmit = true;
    emit seekPendingChanged();
    if (m_seekPendingGuardTimer) {
        m_seekPendingGuardTimer->start();
    }
    tx->command({QStringLiteral("seek"), QString::number(mpvTarget, 'f', 3), QStringLiteral("absolute")});
    if (tx->isIpcTransport()) {
        applyPositionUpdate(clamped, /*forceEmitPosition=*/true, /*forceEmitSeconds=*/true);
    }
}

void MpvPlayerController::seekRelative(double deltaSeconds) {
    if (!std::isfinite(deltaSeconds)) return;
    if (nativePlaybackSelected() || nativeTransitionPending()) { seekAbsolute(m_position + deltaSeconds); return; }
    if (isBoundedClipActive()) {
        seekAbsolute(m_position + deltaSeconds);
        showOsd(deltaSeconds >= 0 ? QStringLiteral("快进 %1 秒").arg(static_cast<int>(std::round(deltaSeconds)))
                                  : QStringLiteral("后退 %1 秒").arg(static_cast<int>(std::round(-deltaSeconds))));
        return;
    }
    const bool wasEof = m_eofReached;
    m_eofReached = false;
    m_eofReported = false;
    if (wasEof) {
        emit playbackStateChanged();
    }
    auto *tx = activeTransport();
    if (!tx || !tx->isAvailable()) return;
    if (!tx->isIpcTransport()) {
        clearPreQueuedEntries(true);
    }
    m_forceNextPositionEmit = true;
    tx->command({QStringLiteral("seek"), QString::number(deltaSeconds, 'f', 3), QStringLiteral("relative")});
    showOsd(deltaSeconds >= 0 ? QStringLiteral("快进 %1 秒").arg(static_cast<int>(std::round(deltaSeconds)))
                              : QStringLiteral("后退 %1 秒").arg(static_cast<int>(std::round(-deltaSeconds))));
}

void MpvPlayerController::seekFraction(double frac) {
    if (m_duration <= 1.0 || m_isLiveStream) return;
    const double clamped = std::clamp(frac, 0.0, 0.99);
    seekAbsolute(m_duration * clamped);
    showOsd(QStringLiteral("跳转至 %1%").arg(static_cast<int>(std::round(clamped * 100.0))));
}

void MpvPlayerController::frameStep() {
    if (deferNativeUnsupported(QStringLiteral("frame step"), [this] { frameStep(); })) return;
    auto *tx = activeTransport();
    if (!tx || !tx->isAvailable()) return;
    tx->command({QStringLiteral("frame-step")});
    showOsd(QStringLiteral("下一帧"));
}

void MpvPlayerController::frameBackStep() {
    if (deferNativeUnsupported(QStringLiteral("reverse frame step"), [this] { frameBackStep(); })) return;
    auto *tx = activeTransport();
    if (!tx || !tx->isAvailable()) return;
    tx->command({QStringLiteral("frame-back-step")});
    showOsd(QStringLiteral("上一帧"));
}

void MpvPlayerController::setVolume(double vol) {
    if (!std::isfinite(vol)) return;
    vol = std::clamp(vol, 0.0, 150.0);
    if (qFuzzyCompare(m_volume + 1.0, vol + 1.0) && !m_muted) return;
    m_volume = vol;
#if LUMA_HAS_NATIVE_PLACEBO
    if (nativePlaybackSelected() || nativeTransitionPending()) {
        if (m_muted && vol > 0.0) m_muted = false;
        if (nativePlaybackSelected()) { m_native->engine->setVolume(vol); m_native->engine->setMuted(m_muted); }
    } else
#endif
    if (auto *tx = activeTransport(); tx && tx->isAvailable()) {
        if (m_muted && vol > 0.0) {
            m_muted = false;
            tx->setPropertyBool("mute", false);
        }
        tx->setPropertyDouble("volume", vol);
    }
    emit audioStateChanged();
    showOsd(QStringLiteral("音量 %1%").arg(static_cast<int>(std::round(vol))));
}

void MpvPlayerController::setMuted(bool mute) {
    if (m_muted == mute) return;
    m_muted = mute;
#if LUMA_HAS_NATIVE_PLACEBO
    if (nativePlaybackSelected() || nativeTransitionPending()) {
        if (nativePlaybackSelected()) m_native->engine->setMuted(mute);
    } else
#endif
    if (auto *tx = activeTransport(); tx && tx->isAvailable()) {
        tx->setPropertyBool("mute", mute);
    }
    emit audioStateChanged();
    showOsd(mute ? QStringLiteral("已静音") : QStringLiteral("取消静音"));
}

void MpvPlayerController::setReplayGainMode(const QString &mode) {
    const QString norm = (mode == QStringLiteral("track") || mode == QStringLiteral("album"))
                             ? mode
                             : QStringLiteral("no");
    if (m_replayGainMode == norm) return;
    if (deferNativeUnsupported(QStringLiteral("ReplayGain"), [this, mode] { setReplayGainMode(mode); })) return;
    m_replayGainMode = norm;
    if (auto *tx = activeTransport(); tx && tx->isAvailable()) {
        tx->setPropertyString("replaygain", m_replayGainMode);
    }
    emit audioStateChanged();
    if (norm == QStringLiteral("track")) showOsd(QStringLiteral("ReplayGain：单曲响度均衡"));
    else if (norm == QStringLiteral("album")) showOsd(QStringLiteral("ReplayGain：专辑响度均衡"));
    else showOsd(QStringLiteral("ReplayGain：已关闭"));
}

void MpvPlayerController::setSpeed(double spd) {
    if (!std::isfinite(spd)) return;
    spd = std::clamp(spd, 0.25, 4.0);
    if (qFuzzyCompare(m_speed, spd)) return;
    if (deferNativeUnsupported(QStringLiteral("playback speed"), [this, spd] { setSpeed(spd); })) return;
    m_speed = spd;
    if (auto *tx = activeTransport(); tx && tx->isAvailable()) {
        tx->setPropertyDouble("speed", spd);
    }
    emit playbackStateChanged();
    showOsd(QStringLiteral("倍速 %1×").arg(spd, 0, 'g', 3));
}

void MpvPlayerController::setHwdecEnabled(bool enabled) {
    if (m_hwdecEnabled == enabled) return;
    m_hwdecEnabled = enabled;
    if (nativePlaybackSelected()) {
#if LUMA_HAS_NATIVE_PLACEBO
        if (m_native->engine) {
            m_native->engine->applyHwdecOption(enabled ? QStringLiteral("auto") : QStringLiteral("no"));
            refreshNativeMetadata();
        }
#endif
        emit mediaInfoChanged();
        showOsd(enabled ? QStringLiteral("已开启硬件解码") : QStringLiteral("已切换为 CPU 软解"));
        return;
    }
    applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
    emit mediaInfoChanged();
    showOsd(enabled ? QStringLiteral("已开启硬件解码") : QStringLiteral("已切换为 CPU 软解"));
}

void MpvPlayerController::setEndAction(const QString &action) {
    if (m_endAction == action) return;
    m_endAction = action;
    clearPreQueuedEntries(true);
    if (hasMedia() && (m_session.phase() == PlaybackSession::Phase::Playing
                       || m_session.phase() == PlaybackSession::Phase::Paused)) {
        syncGaplessPreQueue();
    }
    emit playbackStateChanged();
}

void MpvPlayerController::setScreenshotMode(const QString &mode) {
    if (m_screenshotMode == mode) return;
    m_screenshotMode = mode;
    emit playbackStateChanged();
}

void MpvPlayerController::setQueueLoopMode(const QString &mode) {
    const QString norm = QueueTraversalPolicy::normalizeMode(mode);
    if (m_queueLoopMode == norm) return;
    m_queueLoopMode = norm;
    m_queuePolicy.setMode(norm, m_queueIndex);
    clearPreQueuedEntries(true);
    if (hasMedia() && (m_session.phase() == PlaybackSession::Phase::Playing
                       || m_session.phase() == PlaybackSession::Phase::Paused)) {
        syncGaplessPreQueue();
    }
    emit queueChanged();
}

void MpvPlayerController::removeQueueIndex(int index) {
    if (index < 0 || index >= m_queuePaths.size()) return;
    m_queuePaths.removeAt(index);
    if (index < m_queueTitles.size()) m_queueTitles.removeAt(index);
    if (index < m_queueSourceIds.size()) m_queueSourceIds.removeAt(index);
    if (index < m_queueHeaders.size()) m_queueHeaders.removeAt(index);
    if (index < m_queueClipStarts.size()) m_queueClipStarts.removeAt(index);
    if (index < m_queueClipEnds.size()) m_queueClipEnds.removeAt(index);
    if (index < m_queueLogicalPaths.size()) m_queueLogicalPaths.removeAt(index);
    if (m_queuePaths.isEmpty()) {
        m_queueIndex = -1;
    } else if (index < m_queueIndex) {
        --m_queueIndex;
    } else if (index == m_queueIndex) {
        m_queueIndex = std::min(m_queueIndex, static_cast<int>(m_queuePaths.size()) - 1);
    }
    m_queuePolicy.onItemRemoved(index, m_queueIndex);
    clearPreQueuedEntries(true);
    if (hasMedia() && (m_session.phase() == PlaybackSession::Phase::Playing
                       || m_session.phase() == PlaybackSession::Phase::Paused)) {
        syncGaplessPreQueue();
    }
    emit queueChanged();
}

void MpvPlayerController::moveQueueItem(int fromIndex, int toIndex) {
    const int n = static_cast<int>(m_queuePaths.size());
    if (fromIndex < 0 || fromIndex >= n || toIndex < 0 || toIndex >= n || fromIndex == toIndex) return;
    m_queuePaths.move(fromIndex, toIndex);
    if (fromIndex < m_queueTitles.size() && toIndex < m_queueTitles.size()) m_queueTitles.move(fromIndex, toIndex);
    if (fromIndex < m_queueSourceIds.size() && toIndex < m_queueSourceIds.size()) m_queueSourceIds.move(fromIndex, toIndex);
    if (fromIndex < m_queueHeaders.size() && toIndex < m_queueHeaders.size()) m_queueHeaders.move(fromIndex, toIndex);
    if (fromIndex < m_queueClipStarts.size() && toIndex < m_queueClipStarts.size()) m_queueClipStarts.move(fromIndex, toIndex);
    if (fromIndex < m_queueClipEnds.size() && toIndex < m_queueClipEnds.size()) m_queueClipEnds.move(fromIndex, toIndex);
    if (fromIndex < m_queueLogicalPaths.size() && toIndex < m_queueLogicalPaths.size()) m_queueLogicalPaths.move(fromIndex, toIndex);
    if (m_queueIndex == fromIndex) {
        m_queueIndex = toIndex;
    } else if (fromIndex < m_queueIndex && toIndex >= m_queueIndex) {
        --m_queueIndex;
    } else if (fromIndex > m_queueIndex && toIndex <= m_queueIndex) {
        ++m_queueIndex;
    }
    m_queuePolicy.onItemMoved(fromIndex, toIndex);
    clearPreQueuedEntries(true);
    if (hasMedia() && (m_session.phase() == PlaybackSession::Phase::Playing
                       || m_session.phase() == PlaybackSession::Phase::Paused)) {
        syncGaplessPreQueue();
    }
    emit queueChanged();
}

void MpvPlayerController::setAutoPlayNext(bool enabled) {
    if (m_autoPlayNext == enabled) return;
    m_autoPlayNext = enabled;
    clearPreQueuedEntries(true);
    if (hasMedia() && (m_session.phase() == PlaybackSession::Phase::Playing
                       || m_session.phase() == PlaybackSession::Phase::Paused)) {
        syncGaplessPreQueue();
    }
    emit queueChanged();
}

void MpvPlayerController::suppressAutoPlayForCurrent() {
    m_autoPlaySuppressedForCurrent = true;
    clearPreQueuedEntries(true);
    showOsd(QStringLiteral("已取消自动连播下一集"));
}

void MpvPlayerController::showOsd(const QString &text) {
    if (m_suppressOsd) return;
    m_osdText = text;
    emit osdChanged();
    m_osdTimer->start();
}

void MpvPlayerController::clearError() {
    m_lastError.clear();
    emit errorOccurred(QString());
}

void MpvPlayerController::clearResumeHint() {
    if (m_session.resumedFromSec() > 0.0) {
        m_session.setResumedFromSec(0.0);
        emit resumeHintChanged();
    }
}

void MpvPlayerController::flushProgress() {
    if (hasMedia() && m_duration > 1.0 && !m_isLiveStream) {
        m_lastProgressSnapshotPath = m_currentPath;
        m_lastProgressSnapshotPos = m_position;
        m_lastProgressSnapshotTimer.restart();
        emit progressSnapshot(m_currentPath, m_mediaTitle, m_position, m_duration, m_currentSourceId);
    }
}

void MpvPlayerController::takeScreenshot(const QString &outputPath) {
    if (deferNativeUnsupported(QStringLiteral("mpv screenshot"), [this, outputPath] { takeScreenshot(outputPath); })) return;
    const QString mode = m_screenshotMode;
    const QString ext = (m_screenshotFormat == QStringLiteral("webp") || m_screenshotFormat == QStringLiteral("jxl"))
                            ? m_screenshotFormat
                            : QStringLiteral("png");
    QString target = outputPath;
    if (target.isEmpty()) {
        const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss_zzz"));
        const uint64_t seq = m_nextScreenshotReplyId;
        if (mode == QStringLiteral("clipboard") && !m_directHdrActive) {
            target = QDir::tempPath() + QStringLiteral("/lumacinema_clip_%1_%2.png").arg(stamp).arg(seq);
        } else {
            const QString picDir = !m_screenshotDir.trimmed().isEmpty()
                                       ? m_screenshotDir.trimmed()
                                       : (QStandardPaths::writableLocation(QStandardPaths::PicturesLocation)
                                          + QStringLiteral("/LumaCinema"));
            QDir().mkpath(picDir);
            target = picDir + QStringLiteral("/shot_%1_%2.%3").arg(stamp).arg(seq).arg(ext);
        }
    }

    auto *tx = activeTransport();
    if (!tx || !tx->isAvailable()) return;
    if (tx->isIpcTransport()) {
        tx->command({QStringLiteral("screenshot-to-file"), target, QStringLiteral("subtitles")});
        showOsd(QStringLiteral("直出窗口截图已保存：%1").arg(QFileInfo(target).fileName()));
        return;
    }
    if (!m_mpv) return;
    if (m_nextScreenshotReplyId < MpvReplyRanges::kScreenshotMin
        || m_nextScreenshotReplyId > MpvReplyRanges::kScreenshotMax) {
        m_nextScreenshotReplyId = MpvReplyRanges::kScreenshotMin;
    }
    const uint64_t replyId = m_nextScreenshotReplyId++;
    m_pendingScreenshots.insert(replyId, PendingScreenshot{target, mode});
    const QByteArray p = target.toUtf8();
    const char *cmd[] = {"screenshot-to-file", p.constData(), "subtitles", nullptr};
    // Fully asynchronous & concurrency-safe: each rapid S press has its own replyId!
    mpv_command_async(m_mpv, replyId, cmd);
}

void MpvPlayerController::launchCinemaDirectHdr() {
    if (m_directHdrActive && m_directLauncher && m_directLauncher->isActive()) {
        return;
    }
    m_autoSubsurfaceLaunchPending = false;
    launchCinemaDirectHdrInternal(/*autoRoutedSubsurface=*/false);
}

void MpvPlayerController::launchCinemaDirectHdrInternal(bool autoRoutedSubsurface) {
    if (deferNativeUnsupported(QStringLiteral("external Direct HDR"), [this, autoRoutedSubsurface] {
            launchCinemaDirectHdrInternal(autoRoutedSubsurface);
        })) return;
    if (m_currentPath.isEmpty()) return;
    if (m_session.phase() == PlaybackSession::Phase::Resolving) {
        showOsd(QStringLiteral("正在解析媒体流，请稍后重试"));
        return;
    }
    if (m_vulkan) {
        m_vulkan->ensureInitialized();
        m_vulkan->refresh();
    }

    // Prevent startup race: cancel any queued embedded load so embedded & direct mpv NEVER play simultaneously!
    m_session.clearPending();

    // Capture embedded loaded state BEFORE clearing it so explicit subtitle-off survives into Direct HDR!
    const bool wasEmbeddedLoaded = m_session.embeddedLoadedForCurrent();
    m_session.setEmbeddedLoadedForCurrent(false);
    m_session.setPhase(PlaybackSession::Phase::DirectHdr);
    if (m_mpv) {
        const char *stopCmd[] = {"stop", nullptr};
        mpv_command_async(m_mpv, 0, stopCmd);
    }

    const QString vCodec = m_mediaInfo.value(QStringLiteral("videoCodec")).toString();
    DirectHdrLaunchParams p;
    // Pass private unredacted target URL so authenticated signed/token URLs never 401/403 in Direct HDR (LOG-02)!
    const auto &sessionReq = m_session.request();
    p.mediaPath = sessionReq.target.isEmpty() ? m_currentPath : sessionReq.target;
    p.mediaTitle = m_mediaTitle;
    p.httpHeaders = sessionReq.httpHeaders;
    p.codec = vCodec;
    p.isNvidia = m_vulkan && m_vulkan->primaryGpuName().contains(QStringLiteral("NVIDIA"), Qt::CaseInsensitive);
    p.supportsVulkanVideo = m_vulkan
                            && (vCodec.isEmpty() ? m_vulkan->supportsVulkanVideo()
                                                 : m_vulkan->supportsVulkanVideoCodec(vCodec));
    p.hwdecEnabled = m_hwdecEnabled;
    p.softwareRenderer = m_vulkan && m_vulkan->isSoftwareRasterizer();
    if (m_vulkan && m_vulkan->vramTotalMB() > 0.0 && !m_vulkan->isSoftwareRasterizer()) {
        p.availableVramMB = m_vulkan->vramAvailableMB();
    }
    if (m_vulkan && m_vulkan->gpuCapabilities().vulkanDeviceType != QLatin1String("none")) {
        p.vulkanDevice = m_vulkan->gpuCapabilities().vulkanDevice;
    }
    p.toneMapping = m_toneMapping;
    p.toneMode = m_toneMode;
    p.gamutMode = m_gamutMode;
    p.sourcePrimariesOverride = m_sourcePrimariesOverride;

    // Resolve Dual-Layer Display + Film Gamut routing (zero double-ICC on Wayland!)
    const bool wayland = m_displayColor ? m_displayColor->waylandSession()
                                        : QGuiApplication::platformName().contains(QStringLiteral("wayland"), Qt::CaseInsensitive);
    const QString detectedIcc = m_displayColor ? m_displayColor->iccPath() : QString();
    const QString detectedGamut = m_displayColor ? m_displayColor->detectedGamut() : QStringLiteral("bt.709");
    const QString effectiveIcc = (!m_customIccPath.isEmpty() && QFileInfo::exists(m_customIccPath)) ? m_customIccPath : detectedIcc;

    if (m_filmGamutMode == QStringLiteral("native")) {
        p.targetColorspaceHint = QStringLiteral("no");
        p.targetPrim = QStringLiteral("auto");
        p.targetTrc = QStringLiteral("auto");
    } else if (m_displayColorMode == QStringLiteral("icc") && !effectiveIcc.isEmpty()) {
        // Explicit libplacebo 3D LUT ICC profiling (disable compositor hint to prevent double ICC transform!)
        p.targetColorspaceHint = QStringLiteral("no");
        p.iccProfilePath = effectiveIcc;
    } else if (m_displayColorMode == QStringLiteral("manual")) {
        const bool hdrTrc = (m_displayTrc == QStringLiteral("pq") || m_displayTrc == QStringLiteral("hlg"));
        p.targetColorspaceHint = hdrTrc ? QStringLiteral("yes") : QStringLiteral("no");
        p.targetPrim = m_displayPrimaries;
        p.targetTrc = m_displayTrc;
    } else {
        // Auto mode: Wayland hands exact source colorspace to wp_color_management_v1 (KWin maps to i1Display3 ICC
        // with zero double-profiling AND unlocks full Display P3 gamut for wide-gamut films!).
        // X11 / unmanaged sessions fall back cleanly to detected ICC or detected EDID primaries!
        if (wayland) {
            p.targetColorspaceHint = m_sdrToHdrEnabled ? QStringLiteral("yes") : QStringLiteral("auto");
            if (m_filmGamutMode == QStringLiteral("cinema_p3")) {
                p.targetPrim = QStringLiteral("display-p3");
            }
        } else if (!effectiveIcc.isEmpty()) {
            p.targetColorspaceHint = QStringLiteral("no");
            p.iccProfilePath = effectiveIcc;
        } else {
            p.targetColorspaceHint = QStringLiteral("no");
            p.targetPrim = (m_filmGamutMode == QStringLiteral("cinema_p3"))
                               ? QStringLiteral("display-p3")
                               : detectedGamut;
        }
    }
    p.shaderPreset = m_shaderPreset;
    QString effectiveInterp;
    resolveInterpolationSpec(/*forIpc=*/true, &effectiveInterp, &p.interpScriptFile, nullptr, &p.nvofPluginPath);
    if (effectiveInterp != m_interpolationMode) {
        qInfo().noquote() << "[LumaCinema DirectHDR] interpolation fallback" << m_interpolationMode
                          << "->" << effectiveInterp
                          << "(VapourSynth interp pre-filters entire GOP on seek; opt in via LUMA_DIRECT_HDR_VS_INTERP=1)";
    }
    p.interpolationMode = effectiveInterp;
    p.interpColorUserData = p.interpScriptFile.isEmpty() ? QString() : buildH273ColorUserData();
    // Use REAL hardware VkPhysicalDeviceShaderIntegerDotProductFeatures probe (ZERO blind guessing!)
    p.presetShaderFiles = resolvePresetShaderPaths(m_vulkan && m_vulkan->dp4aSupported());
    p.embedMode = autoRoutedSubsurface ? DirectEmbedMode::WaylandSubsurface : resolveDirectEmbedMode();
    p.requireEmbeddedSubsurface = autoRoutedSubsurface;
    if (p.embedMode == DirectEmbedMode::WaylandSubsurface && m_viewportItem && m_directLauncher) {
        m_directLauncher->syncSubsurfaceGeometry(
            m_viewportItem->currentWindowGeometry(),
            m_viewportItem->currentDevicePixelRatio(),
            m_viewportItem->isVisible());
    }
    if (p.embedMode == DirectEmbedMode::X11Wid && m_x11ChildWindow) {
        QQuickWindow *win = m_viewportItem ? m_viewportItem->window() : nullptr;
        if (win && m_x11ChildWindow->ensureCreated(win)) {
            p.embedWid = m_x11ChildWindow->windowId();
        } else {
            p.embedMode = DirectEmbedMode::ExternalWindow;
        }
    }
    p.preferredAudioLangs = m_preferredAudioLang;
    p.preferredSubLangs = m_preferredSubLang;
    p.subAutoMode = QStringLiteral("fuzzy");
    {
        const bool isRemote = p.mediaPath.contains(QStringLiteral("://"));
        CacheBudgetRequest cacheReq;
        if (m_isLiveStream) {
            cacheReq.profile = MediaCacheProfile::LiveStream;
        } else if (m_isAudioOnly) {
            cacheReq.profile = isRemote ? MediaCacheProfile::PureAudioRemote : MediaCacheProfile::PureAudioLocal;
        } else {
            cacheReq.profile = isRemote ? MediaCacheProfile::RemoteVideo : MediaCacheProfile::LocalVideo;
        }
        cacheReq.userLocalVideoMB = m_localCacheMB;
        cacheReq.userRemoteVideoMB = m_remoteCacheMB;
        const CacheBudgetDecision cacheDec = CacheBudgetPolicy::compute(cacheReq);
        m_lastCacheBudgetMB = cacheDec.demuxerMaxBytesMB;
        p.demuxerMaxBytes = static_cast<qint64>(cacheDec.demuxerMaxBytesMB) * 1024LL * 1024LL;
        p.demuxerMaxBackBytes = static_cast<qint64>(cacheDec.demuxerMaxBackBytesMB) * 1024LL * 1024LL;
    }
    p.volume = m_volume;
    p.muted = m_muted;
    p.replayGainMode = m_replayGainMode;
    p.speed = m_speed;
    p.subDelay = m_subDelay;
    p.audioDelay = m_audioDelay;
    p.subScale = m_subScale;
    p.subPos = m_subPos;
    p.subFont = m_subFont;
    p.subColor = m_subColor;
    p.subBorderSize = m_subBorderSize;
    p.subBgOpacity = m_subBgOpacity;
    p.subAssPreserve = m_subAssPreserve;
    p.secondarySubtitleTrack = m_secondarySubtitleTrack;
    p.secondarySubPos = m_secondarySubPos;
    p.hdrSubtitleDim = m_hdrSubtitleDim;
    p.isHdr = m_mediaInfo.value(QStringLiteral("isHdr")).toBool();
    p.sdrToHdrEnabled = m_sdrToHdrEnabled;
    p.sdrToHdrPeak = m_sdrToHdrPeak;
    p.aspectMode = m_aspectMode;
    p.videoZoom = m_videoZoom;
    p.videoRotate = m_videoRotate;
    p.startPosition = m_position;
    p.activeAudioTrack = m_activeAudioTrack;
    p.activeSubtitleTrack = m_activeSubtitleTrack;
    p.subtitleExplicitlyDisabled = wasEmbeddedLoaded && !m_subtitleTracks.isEmpty() && m_activeSubtitleTrack == 0;
    p.sdrEscapeOverride = m_sdrEscapeOverride;
    if (m_pipewire) {
        m_pipewire->setCurrentStreamSpec(buildCurrentStreamAudioSpec());
        const AudioRoutePlan route = m_pipewire->planCurrentRoute();
        p.audioOutDriver = route.mpvAo;
        p.audioDevice = route.mpvAudioDevice;
        p.audioExclusive = route.mpvAudioExclusive;
        p.spdifOption = route.mpvSpdif;
        p.audioFilter = route.bypassDsp ? QString() : m_pipewire->buildMpvAudioFilter();
        p.gaplessAudio = m_lastSyncDecision.gaplessActive;
        p.videoSync = route.forbidDisplayResample ? QStringLiteral("audio") : m_lastSyncDecision.mpvVideoSync;
    } else {
        p.audioDevice = m_activeAudioDevice;
    }
    p.shaderFile = shaderPath(QStringLiteral("luma_direct_pipeline.glsl"));
    p.customShaderFiles = resolveActiveCustomShaderPaths();
    p.shaderOpts = buildDirectShaderOpts();

    const bool started = m_directLauncher->launch(p);
    if (!started && m_autoSubsurfaceLaunchPending) {
        m_autoSubsurfaceLaunchPending = false;
        const auto &req = m_session.request();
        const QString target = req.target.isEmpty() ? m_currentPath : req.target;
        if (!target.isEmpty()) {
            QScopedValueRollback<bool> keepQueue(m_preservingQueue, true);
            loadMediaInternal(target, std::max(0.0, m_position), m_mediaTitle, req.httpHeaders,
                              m_currentSourceId, m_isLiveStream,
                              req.clipStartSec, req.clipEndSec, req.safePath,
                              /*forceEmbeddedFallback=*/true);
        }
    }
}

void MpvPlayerController::stopCinemaDirectHdr() {
    m_directLauncher->stop();
}

void MpvPlayerController::stopDirectPlayback(bool waitSynchronously) {
    // A global stop, replacement or teardown must not interpret the launcher's
    // final position notification as a request to resume embedded playback.
    QScopedValueRollback<bool> suppressReturn(m_suppressDirectReturn, true);
    m_directLauncher->stop(waitSynchronously);
}

QString MpvPlayerController::nextQueueTitle() const {
    const int idx = m_queuePolicy.peekNext(m_queueIndex);
    if (idx < 0 || idx >= m_queuePaths.size()) return {};
    if (idx < m_queueTitles.size() && !m_queueTitles[idx].trimmed().isEmpty()) {
        return m_queueTitles[idx].trimmed();
    }
    return QFileInfo(m_queuePaths[idx]).completeBaseName();
}



} // namespace luma
