#include "backend/MpvPlayerController.hpp"
#include "backend/MpvAsyncHelpers.hpp"
#include "backend/MpvPlayerNative.hpp"
#if LUMA_HAS_NATIVE_PLACEBO
#include "video/native/NativeVideoEngine.hpp"
#endif
#include "core/MediaHelpers.hpp"
#include "core/UrlSanitizer.hpp"
#include "display/WaylandSubsurfaceMpvHost.hpp"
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


namespace {

QVariant mpvNodeToVariant(const mpv_node &node) {
    switch (node.format) {
    case MPV_FORMAT_STRING:
        return QString::fromUtf8(node.u.string);
    case MPV_FORMAT_FLAG:
        return node.u.flag != 0;
    case MPV_FORMAT_INT64:
        return static_cast<qlonglong>(node.u.int64);
    case MPV_FORMAT_DOUBLE:
        return node.u.double_;
    case MPV_FORMAT_NODE_ARRAY: {
        QVariantList list;
        if (node.u.list) {
            list.reserve(node.u.list->num);
            for (int i = 0; i < node.u.list->num; ++i) {
                list.append(mpvNodeToVariant(node.u.list->values[i]));
            }
        }
        return list;
    }
    case MPV_FORMAT_NODE_MAP: {
        QVariantMap map;
        if (node.u.list) {
            for (int i = 0; i < node.u.list->num; ++i) {
                const QString key = QString::fromUtf8(node.u.list->keys[i]);
                map.insert(key, mpvNodeToVariant(node.u.list->values[i]));
            }
        }
        return map;
    }
    default:
        return {};
    }
}


} // namespace

void MpvPlayerController::requestLiveStatsSnapshotAsync(bool seedInitialHistory) {
    auto *tx = activeTransport();
    if (!tx || !tx->isAvailable() || !hasMedia()) return;
    if (!tx->isIpcTransport() && !m_mpvInitialized) return;
    if (m_statsBatchInFlight) return;

    struct LiveStatsBatch {
        int remaining = 9;
        uint64_t generation = 0;
        bool seedInitial = false;
        double videoBitrateBps = 0.0;
        double audioBitrateBps = 0.0;
        double fps = 0.0;
        double avsyncSec = 0.0;
        qint64 dropped = 0;
        qint64 voDropped = 0;
        double cacheSpeedBps = 0.0;
        double cacheDur = 0.0;
        qint64 fileSizeBytes = 0;
    };

    const uint64_t gen = m_session.generation();
    m_statsBatchInFlight = true;
    m_statsBatchGeneration = gen;
    auto batch = std::make_shared<LiveStatsBatch>();
    batch->generation = gen;
    batch->seedInitial = seedInitialHistory;

    auto finishOne = [this, batch]() {
        if (--batch->remaining > 0) return;
        if (m_statsBatchGeneration == batch->generation) {
            m_statsBatchInFlight = false;
        }
        if (!MpvAsyncHelpers::isGenerationCurrent(batch->generation, m_session.generation())
            || !hasMedia()) {
            return;
        }

        const double kbps = batch->videoBitrateBps / 1000.0;
        const double audioKbps = batch->audioBitrateBps / 1000.0;
        const double fps = batch->fps;
        const double avsync = batch->avsyncSec * 1000.0;
        const qint64 dropped = batch->dropped;
        const qint64 voDropped = batch->voDropped;
        const double cacheSpeed = batch->cacheSpeedBps / 1024.0; // KB/s
        const double cacheDur = batch->cacheDur;

        // Compute honest container-average video bitrate when VBR MKV lacks live video-bitrate.
        // NEVER disguise FLAC/audio bitrate as video bitrate!
        const double fileSizeBytes = static_cast<double>(batch->fileSizeBytes);
        double avgVideoKbps = 0.0;
        if (!m_isAudioOnly && fileSizeBytes > 1024.0 && m_duration > 1.0) {
            const double totalKbps = (fileSizeBytes * 8.0 / 1000.0) / m_duration;
            avgVideoKbps = std::max(0.0, totalKbps - std::max(0.0, audioKbps));
        }

        const bool estimated = (!m_isAudioOnly && kbps <= 0.1 && avgVideoKbps > 0.1);
        m_videoBitrateKbps = m_isAudioOnly ? 0.0 : (kbps > 0.1 ? kbps : avgVideoKbps);

        const double chartVal = m_isAudioOnly
            ? audioKbps
            : (kbps > 0.1 ? kbps : avgVideoKbps);
        if (batch->seedInitial && m_bitrateHistory.size() < 2) {
            const double avgFallback = m_mediaInfo.value(QStringLiteral("avgVideoBitrateKbps")).toDouble();
            const double seed = (chartVal > 0.1)
                ? chartVal
                : (m_isAudioOnly ? audioKbps : (avgFallback > 0.1 ? avgFallback : m_videoBitrateKbps));
            if (seed > 0.1) {
                while (m_bitrateHistory.size() < 2) {
                    m_bitrateHistory.append(seed);
                }
            }
        } else {
            m_bitrateHistory.append(chartVal);
            while (m_bitrateHistory.size() > 60) {
                m_bitrateHistory.removeFirst();
            }
        }

        m_cachedFrameDropCount = dropped;
        m_cachedEstimatedVfFps = fps;

        QVariantMap stats;
        stats[QStringLiteral("videoBitrateKbps")] = kbps;
        stats[QStringLiteral("avgVideoBitrateKbps")] = avgVideoKbps;
        stats[QStringLiteral("bitrateEstimated")] = estimated;
        stats[QStringLiteral("audioBitrateKbps")] = audioKbps;
        stats[QStringLiteral("estimatedFps")] = fps;
        stats[QStringLiteral("avSyncMs")] = avsync;
        stats[QStringLiteral("droppedFrames")] = static_cast<qlonglong>(dropped);
        stats[QStringLiteral("voDroppedFrames")] = static_cast<qlonglong>(voDropped);
        stats[QStringLiteral("cacheSpeedKBps")] = cacheSpeed;
        stats[QStringLiteral("cacheDurationSec")] = cacheDur;
        m_liveStats = stats;
        emit bitrateChanged();
    };

    auto fetchProp = [this, tx](const char *prop, int mpvFmt, std::function<void(int, const QVariant &)> cb) {
        if (tx->isIpcTransport()) {
            tx->getPropertyAsync(QString::fromLatin1(prop),
                [cb = std::move(cb)](const QJsonValue &data, const QString &err) {
                    const bool ok = (err.isEmpty() || err == QLatin1String("success"));
                    cb(ok ? 0 : -1, data.toVariant());
                });
        } else {
            mpvGetAsync(prop, mpvFmt, std::move(cb));
        }
    };

    fetchProp("video-bitrate", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->videoBitrateBps = v.toDouble();
        finishOne();
    });
    fetchProp("audio-bitrate", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->audioBitrateBps = v.toDouble();
        finishOne();
    });
    fetchProp("estimated-vf-fps", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->fps = v.toDouble();
        finishOne();
    });
    fetchProp("avsync", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->avsyncSec = v.toDouble();
        finishOne();
    });
    fetchProp("frame-drop-count", MPV_FORMAT_INT64, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->dropped = v.toLongLong();
        finishOne();
    });
    fetchProp("vo-drop-frame-count", MPV_FORMAT_INT64, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->voDropped = v.toLongLong();
        finishOne();
    });
    fetchProp("cache-speed", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->cacheSpeedBps = v.toDouble();
        finishOne();
    });
    fetchProp("demuxer-cache-duration", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->cacheDur = v.toDouble();
        finishOne();
    });
    fetchProp("file-size", MPV_FORMAT_INT64, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->fileSizeBytes = v.toLongLong();
        finishOne();
    });
}

void MpvPlayerController::probeSidecarArtworkAsync(const QString &mediaPath, uint64_t generation) {
    if (m_sidecarArtProbedForSession || mediaPath.isEmpty() || mediaPath.contains(QStringLiteral("://"))) {
        return;
    }
    m_sidecarArtProbedForSession = true;
    auto emitter = m_emitter;
    QThreadPool::globalInstance()->start([emitter, generation, mediaPath]() {
        const QString artUrl = MediaHelpers::discoverSidecarArtwork(mediaPath);
        if (artUrl.isEmpty()) return;
        emitter->post([generation, artUrl](MpvPlayerController *self) {
            if (!MpvAsyncHelpers::isGenerationCurrent(generation, self->m_session.generation())
                || self->m_isAudioOnly) {
                return;
            }
            self->m_cachedSidecarArtUrl = artUrl;
            if (self->m_mediaInfo.value(QStringLiteral("artUrl")).toString() != artUrl) {
                self->m_mediaInfo[QStringLiteral("artUrl")] = artUrl;
                emit self->mediaInfoChanged();
            }
        });
    });
}

void MpvPlayerController::applyOsdDimensionsMap(const QVariantMap &d) {
    const auto next = MpvAsyncHelpers::parseOsdDimensionsMap(d);
    if (!next.has_value()) return;
    if (*next != m_videoRect) {
        m_videoRect = *next;
        emit videoRectChanged();
    }
}

void MpvPlayerController::rebuildTracksFromCache() {
    m_audioTracks.clear();
    m_subtitleTracks.clear();
    for (const QVariant &v : m_rawTrackList) {
        const QVariantMap m = v.toMap();
        const QString type = m.value(QStringLiteral("type")).toString();
        if (type == QStringLiteral("audio")) m_audioTracks.append(m);
        else if (type == QStringLiteral("sub")) m_subtitleTracks.append(m);
    }
    emit tracksChanged();
}

void MpvPlayerController::drainMpvEvents() {
    while (m_mpv) {
        mpv_event *ev = mpv_wait_event(m_mpv, 0.0);
        if (!ev || ev->event_id == MPV_EVENT_NONE) break;
        if (filterNativeMpvEvent(*ev)) continue;

        switch (ev->event_id) {
        case MPV_EVENT_LOG_MESSAGE:
            if (auto *msg = static_cast<mpv_event_log_message *>(ev->data)) {
                const QString text = QString::fromUtf8(msg->text).trimmed();
                if (qEnvironmentVariableIntValue("LUMA_MPV_LOG") == 1) {
                    qInfo().noquote() << QStringLiteral("[mpv/%1/%2] %3")
                        .arg(QString::fromUtf8(msg->prefix), QString::fromUtf8(msg->level), text);
                }
                // LNX-04 safety net: if libswresample rejects a resampler option at runtime,
                // immediately reset audio-swresample-o to prevent silent audio track drop!
                if (text.contains(QStringLiteral("libswresample failed to initialize"), Qt::CaseInsensitive)
                    && m_pipewire && m_pipewire->soxrEnabled()) {
                    qWarning().noquote() << "[LumaCinema] libswresample init failed; disabling SoXR resampler automatically.";
                    mpvSetStringAsync("audio-swresample-o", "");
                    m_pipewire->setSoxrEnabled(false);
                    showOsd(QStringLiteral("高精度重采样初始化失败，已自动恢复默认重采样"));
                }
                // LNX-15 safety net: if an audio lavfi filter fails at runtime (e.g. missing plugin in distro FFmpeg),
                // immediately clear `af` and re-arm `aid=auto` so playback never silently loses audio (aid=no)!
                if ((text.contains(QStringLiteral("Audio filter initialized failed"), Qt::CaseInsensitive)
                     || text.contains(QStringLiteral("Creating filter 'lavfi' failed"), Qt::CaseInsensitive))
                    && m_pipewire && !m_pipewire->buildMpvAudioFilter().isEmpty()) {
                    qWarning().noquote() << "[LumaCinema] Audio filter failed (" << text << "); bypassing af to preserve audio.";
                    mpvSetStringAsync("af", "");
                    mpvSetStringAsync("aid", "auto");
                    showOsd(QStringLiteral("部分音频滤镜当前 FFmpeg 不支持，已自动直通音轨保声"));
                }
                // Runtime DecodeFallbackWatchdog: demote Tier 0 -> 1 -> 2 -> 3 on HW decoder failure
                if (m_hwdecEnabled && m_vulkan && m_vulkan->initialized()
                    && (text.contains(QStringLiteral("Failed to open hardware decoder"), Qt::CaseInsensitive)
                        || text.contains(QStringLiteral("Hardware decoding failed"), Qt::CaseInsensitive)
                        || text.contains(QStringLiteral("Error creating a Vulkan video"), Qt::CaseInsensitive)
                        || text.contains(QStringLiteral("Error initializing VAAPI"), Qt::CaseInsensitive))) {
                    DecodePolicyRequest dreq;
                    dreq.hwdecEnabled = true;
                    dreq.filterNeedsCpuFrames = isVsInterpolationActive();
                    dreq.renderApi = m_directHdrActive ? RenderApiTarget::VulkanNative : RenderApiTarget::OpenGlInterop;
                    dreq.stream = buildCurrentVideoStreamSpec();
                    const DecodePlan next = m_decodePolicy.demoteOnFailure(
                        m_vulkan->gpuCapabilities(), dreq, m_decodePolicy.lastPlan().primaryBackend, text.left(120));
                    m_hwdecReason = next.reason;
                    mpvSetStringAsync("hwdec", next.mpvHwdecOption);
                    emit mediaInfoChanged();
                }
            }
            break;
        case MPV_EVENT_GET_PROPERTY_REPLY: {
            auto cb = m_pendingGetReplies.take(ev->reply_userdata);
            if (!cb) break;
            QVariant value;
            if (ev->error >= 0 && ev->data) {
                const auto *prop = static_cast<const mpv_event_property *>(ev->data);
                if (prop->data) {
                    switch (prop->format) {
                    case MPV_FORMAT_STRING:
                        if (*static_cast<char *const *>(prop->data)) {
                            value = QString::fromUtf8(*static_cast<char *const *>(prop->data));
                        }
                        break;
                    case MPV_FORMAT_FLAG:
                        value = (*static_cast<const int *>(prop->data) != 0);
                        break;
                    case MPV_FORMAT_INT64:
                        value = static_cast<qlonglong>(*static_cast<const int64_t *>(prop->data));
                        break;
                    case MPV_FORMAT_DOUBLE:
                        value = *static_cast<const double *>(prop->data);
                        break;
                    case MPV_FORMAT_NODE:
                        value = mpvNodeToVariant(*static_cast<const mpv_node *>(prop->data));
                        break;
                    default:
                        break;
                    }
                }
            }
            cb(ev->error, value);
            break;
        }
        case MPV_EVENT_SET_PROPERTY_REPLY: {
            if (auto cb = m_pendingSetReplies.take(ev->reply_userdata)) {
                cb(ev->error);
            }
            break;
        }
        case MPV_EVENT_COMMAND_REPLY:
            if (m_pendingScreenshots.contains(ev->reply_userdata)) {
                const PendingScreenshot shot = m_pendingScreenshots.take(ev->reply_userdata);
                if (ev->error < 0) {
                    showOsd(QStringLiteral("截图失败：%1").arg(QString::fromUtf8(mpv_error_string(ev->error))));
                } else {
                    const QString &saved = shot.path;
                    if (shot.mode == QStringLiteral("clipboard") ||
                        shot.mode == QStringLiteral("save_and_copy")) {
                        QImage img(saved);
                        if (!img.isNull() && QGuiApplication::clipboard()) {
                            QGuiApplication::clipboard()->setImage(img);
                        }
                        if (shot.mode == QStringLiteral("clipboard")) {
                            QFile::remove(saved);
                            showOsd(QStringLiteral("画面已复制到剪贴板"));
                        } else {
                            showOsd(QStringLiteral("截图已保存并复制到剪贴板：%1").arg(QFileInfo(saved).fileName()));
                        }
                    } else {
                        showOsd(QStringLiteral("截图已保存：%1").arg(QFileInfo(saved).fileName()));
                    }
                }
            }
            break;
        case MPV_EVENT_FILE_LOADED:
            if (m_session.phase() == PlaybackSession::Phase::Resolving) break;
            if (m_preQueuedTransitionPending && m_preQueuedQueueIndex >= 0) {
                commitPreQueuedTransition();
            }
            m_lastError.clear();
            m_eofReached = false;
            m_eofReported = false;
            m_session.setPhase(m_paused ? PlaybackSession::Phase::Paused
                                        : PlaybackSession::Phase::Playing);
            emit errorOccurred(QString());
            refreshMediaInfo();
            refreshTracksAndChapters();
            applyPipeWireAudioConfig();
            autoDiscoverExternalSubtitles();
            refreshVideoRect();
            applySubtitleStyle();
            if (m_interpolationMode == QStringLiteral("rife") || m_interpolationMode == QStringLiteral("mvtools")
                || m_interpolationMode == QStringLiteral("nvof")) {
                applyInterpolationMode();
            }
            syncTimers();
            m_forceNextPositionEmit = true;
            flushPositionSignals(/*forceEmitPosition=*/true, /*forceEmitSeconds=*/true);
            emit mediaStateChanged();
            nativeFallbackFileLoaded();
            break;
        case MPV_EVENT_VIDEO_RECONFIG:
        case MPV_EVENT_AUDIO_RECONFIG:
        case MPV_EVENT_PLAYBACK_RESTART: {
            if (m_native && m_native->pauseAfterFallbackSeek
                && ev->event_id == MPV_EVENT_PLAYBACK_RESTART) {
                const bool shouldPause =
                    m_native->desiredPaused
                    && m_native->pauseAfterFallbackSeekGeneration == m_session.generation();
                m_native->pauseAfterFallbackSeek = false;
                m_native->pauseAfterFallbackSeekGeneration = 0;
                if (shouldPause) {
                    int pause = 1;
                    mpv_set_property_async(m_mpv, 0, "pause", MPV_FORMAT_FLAG, &pause);
                    m_paused = true;
                    m_session.setPhase(PlaybackSession::Phase::Paused);
                }
            }
            if (ev->event_id == MPV_EVENT_PLAYBACK_RESTART && m_seekPending) {
                m_seekPending = false;
                if (m_seekPendingGuardTimer) m_seekPendingGuardTimer->stop();
                emit seekPendingChanged();
                m_forceNextPositionEmit = true;
                flushPositionSignals(/*forceEmitPosition=*/true, /*forceEmitSeconds=*/true);
            }
            refreshMediaInfo();
            refreshTracksAndChapters();
            refreshVideoRect();
            break;
        }
        case MPV_EVENT_END_FILE: {
            if (m_native && m_native->suppressMpv) break;
            if (m_session.phase() == PlaybackSession::Phase::Resolving) break;
            if (m_seekPending) {
                m_seekPending = false;
                if (m_seekPendingGuardTimer) m_seekPendingGuardTimer->stop();
                emit seekPendingChanged();
            }
            auto *ef = static_cast<mpv_event_end_file *>(ev->data);
            if (!ef) break;
            if (ef->reason == MPV_END_FILE_REASON_ERROR) {
                clearPreQueuedEntries(false);
                if (m_queueIndex >= 0 && m_queueIndex < m_queuePaths.size()) {
                    m_queuePolicy.onPlaybackFailed(m_queueIndex);
                }
                if (m_hasVideoFrame) {
                    m_hasVideoFrame = false;
                    emit videoFrameChanged();
                }
                const QString reason = QString::fromUtf8(mpv_error_string(ef->error));
                m_session.setPhase(PlaybackSession::Phase::Error);
                m_lastError = QStringLiteral("播放失败：%1（%2）").arg(reason, UrlSanitizer::redact(m_currentPath));
                emit errorOccurred(m_lastError);
                showOsd(QStringLiteral("播放失败：%1").arg(reason));
            } else if (ef->reason == MPV_END_FILE_REASON_EOF) {
                if (m_preQueuedQueueIndex >= 0 && !m_preQueuedTransitionPending) {
                    if (!m_eofReported) {
                        m_eofReported = true;
                        emit playbackFinished(m_currentPath, m_duration, m_duration, m_currentSourceId);
                    }
                    m_preQueuedTransitionPending = true;
                    break;
                }
                m_eofReached = true;
                m_session.setPhase(PlaybackSession::Phase::Ended);
                flushPositionSignals(/*forceEmitPosition=*/true, /*forceEmitSeconds=*/false);
                syncTimers();
                emit playbackStateChanged();
                if (!m_eofReported) {
                    m_eofReported = true;
                    // Pass m_duration (NOT 0.0!) so HubClient & Rust DB reliably mark is_watched = true
                    emit playbackFinished(m_currentPath, m_duration, m_duration, m_currentSourceId);
                }
                handleEndOfFileQueuePolicy();
            }
            break;
        }
        case MPV_EVENT_PROPERTY_CHANGE: {
            auto *prop = static_cast<mpv_event_property *>(ev->data);
            if (!prop) break;

            if (prop->format == MPV_FORMAT_NONE || !prop->data) {
                if (ev->reply_userdata == 9) {
                    m_activeAudioTrack = 0;
                    emit tracksChanged();
                } else if (ev->reply_userdata == 10) {
                    m_activeSubtitleTrack = 0;
                    emit tracksChanged();
                } else if (ev->reply_userdata == 17) {
                    m_secondarySubtitleTrack = 0;
                    emit tracksChanged();
                } else if (ev->reply_userdata == 8) {
                    m_hwdecActive = QStringLiteral("software");
                    emit mediaInfoChanged();
                } else if (ev->reply_userdata == MpvReplyRanges::kObserveTrackList) {
                    m_rawTrackList.clear();
                    rebuildTracksFromCache();
                } else if (ev->reply_userdata == MpvReplyRanges::kObserveChapterList) {
                    m_chapters.clear();
                    m_chapterTitle.clear();
                    emit tracksChanged();
                } else if (ev->reply_userdata == MpvReplyRanges::kObserveSubText) {
                    m_currentSubtitleText.clear();
                } else if (ev->reply_userdata == MpvReplyRanges::kObserveVideoOutGamma) {
                    m_embeddedOutGamma.clear();
                } else if (ev->reply_userdata == MpvReplyRanges::kObserveEstimatedFrameNumber) {
                    m_estimatedFrameNumber.store(0, std::memory_order_relaxed);
                } else if (ev->reply_userdata == MpvReplyRanges::kObserveFrameDropCount) {
                    m_cachedFrameDropCount = 0;
                } else if (ev->reply_userdata == MpvReplyRanges::kObserveEstimatedVfFps) {
                    m_cachedEstimatedVfFps = 0.0;
                }
                break;
            }

            switch (ev->reply_userdata) {
            case 1:
                m_paused = *static_cast<int *>(prop->data) != 0;
                if (m_session.phase() != PlaybackSession::Phase::Loading
                    && m_session.phase() != PlaybackSession::Phase::Resolving
                    && m_session.phase() != PlaybackSession::Phase::DirectHdr) {
                    m_session.setPhase(m_paused ? PlaybackSession::Phase::Paused
                                                : PlaybackSession::Phase::Playing);
                }
                if (m_paused) {
                    flushPositionSignals(/*forceEmitPosition=*/true, /*forceEmitSeconds=*/false);
                }
                if (!m_paused && m_alsaDetachedForPause) {
                    reattachAudioAfterPauseRelease();
                }
                syncTimers();
                emit playbackStateChanged();
                break;
            case 2: {
                const double rawPos = *static_cast<double *>(prop->data);
                double nextPos = rawPos;
                if (isBoundedClipActive()) {
                    const double relPos = std::max(0.0, rawPos - activeClipStartSec());
                    nextPos = (m_duration > 0.0) ? std::min(relPos, m_duration) : relPos;
                }
                applyPositionUpdate(nextPos, /*forceEmitPosition=*/false, /*forceEmitSeconds=*/false);
                updateCurrentLyricIndex();
                break;
            }
            case 3: {
                const double rawDur = *static_cast<double *>(prop->data);
                m_rawDuration = rawDur;
                const double clipStart = activeClipStartSec();
                const double clipEnd = activeClipEndSec();
                if (clipEnd > clipStart) {
                    const double effectiveEnd = (rawDur > clipStart && clipEnd > rawDur) ? rawDur : clipEnd;
                    m_duration = std::max(0.0, effectiveEnd - clipStart);
                } else if (clipStart > 0.0) {
                    m_duration = std::max(0.0, rawDur - clipStart);
                } else {
                    m_duration = rawDur;
                }
                emit mediaStateChanged();
                break;
            }
            case 4:
                m_volume = *static_cast<double *>(prop->data);
                emit audioStateChanged();
                break;
            case 5:
                m_muted = *static_cast<int *>(prop->data) != 0;
                emit audioStateChanged();
                break;
            case 6:
                m_speed = *static_cast<double *>(prop->data);
                emit playbackStateChanged();
                break;
            case 7:
                if (*static_cast<char **>(prop->data) && !m_session.request().explicitTitle) {
                    QString t = QString::fromUtf8(*static_cast<char **>(prop->data)).trimmed();
                    if (!t.isEmpty() && !t.contains(QStringLiteral("://"))) {
                        // Strip raw container extensions if mpv fell back to filename as media-title
                        static const QStringList kMediaExts = {
                            QStringLiteral(".mkv"), QStringLiteral(".mp4"), QStringLiteral(".m4v"),
                            QStringLiteral(".mov"), QStringLiteral(".avi"), QStringLiteral(".webm"),
                            QStringLiteral(".ts"),  QStringLiteral(".m2ts"), QStringLiteral(".flv"),
                            QStringLiteral(".flac"), QStringLiteral(".mp3"), QStringLiteral(".wav"),
                            QStringLiteral(".opus"), QStringLiteral(".ogg"), QStringLiteral(".m4a"),
                            QStringLiteral(".dsf"), QStringLiteral(".dff"), QStringLiteral(".alac"),
                        };
                        for (const QString &ext : kMediaExts) {
                            if (t.endsWith(ext, Qt::CaseInsensitive) && t.size() > ext.size() + 1) {
                                t.chop(ext.size());
                                break;
                            }
                        }
                        m_mediaTitle = t;
                        emit mediaStateChanged();
                    }
                }
                break;
            case 8:
                if (*static_cast<char **>(prop->data)) {
                    const QString normHw = HwDecRouter::normalizeActiveName(
                        QString::fromUtf8(*static_cast<char **>(prop->data)));
                    if (m_hwdecActive != normHw) {
                        m_hwdecActive = normHw;
                        emit mediaInfoChanged();
                    }
                }
                break;
            case 9:
                m_activeAudioTrack = static_cast<int>(*static_cast<int64_t *>(prop->data));
                emit tracksChanged();
                break;
            case 10:
                m_activeSubtitleTrack = static_cast<int>(*static_cast<int64_t *>(prop->data));
                emit tracksChanged();
                break;
            case 11:
                if (*static_cast<char **>(prop->data)) {
                    const QString codec = QString::fromUtf8(*static_cast<char **>(prop->data));
                    applyHwDecRouting(codec);
                    refreshMediaInfo();
                    applySubtitleStyle();
                }
                break;
            case 12:
                m_chapterIndex = static_cast<int>(*static_cast<int64_t *>(prop->data));
                if (m_chapterIndex >= 0 && m_chapterIndex < m_chapters.size()) {
                    m_chapterTitle = m_chapters[m_chapterIndex].toMap().value(QStringLiteral("title")).toString();
                } else {
                    m_chapterTitle.clear();
                }
                emit tracksChanged();
                break;
            case 13:
                m_subDelay = *static_cast<double *>(prop->data);
                emit timingOffsetChanged();
                break;
            case 14:
                m_audioDelay = *static_cast<double *>(prop->data);
                emit timingOffsetChanged();
                break;
            case 15:
                if (*static_cast<int *>(prop->data) != 0 && hasMedia() && !m_preQueuedTransitionPending) {
                    m_eofReached = true;
                    syncTimers();
                    emit playbackStateChanged();
                    if (!m_eofReported) {
                        m_eofReported = true;
                        emit playbackFinished(m_currentPath, m_duration, m_duration, m_currentSourceId);
                    }
                    handleEndOfFileQueuePolicy();
                }
                break;
            case 16:
                if (prop->format == MPV_FORMAT_NODE && prop->data) {
                    applyOsdDimensionsMap(mpvNodeToVariant(*static_cast<const mpv_node *>(prop->data)).toMap());
                }
                break;
            case 17:
                m_secondarySubtitleTrack = static_cast<int>(*static_cast<int64_t *>(prop->data));
                emit tracksChanged();
                break;
            case MpvReplyRanges::kObserveTrackList:
                if (prop->format == MPV_FORMAT_NODE && prop->data) {
                    m_rawTrackList = mpvNodeToVariant(*static_cast<const mpv_node *>(prop->data)).toList();
                    rebuildTracksFromCache();
                }
                break;
            case MpvReplyRanges::kObserveChapterList:
                if (prop->format == MPV_FORMAT_NODE && prop->data) {
                    m_chapters = mpvNodeToVariant(*static_cast<const mpv_node *>(prop->data)).toList();
                    if (m_chapterIndex >= 0 && m_chapterIndex < m_chapters.size()) {
                        m_chapterTitle = m_chapters[m_chapterIndex].toMap().value(QStringLiteral("title")).toString();
                    } else {
                        m_chapterTitle.clear();
                    }
                    emit tracksChanged();
                }
                break;
            case MpvReplyRanges::kObserveSubText:
                if (prop->format == MPV_FORMAT_STRING && prop->data && *static_cast<char **>(prop->data)) {
                    m_currentSubtitleText = MpvAsyncHelpers::formatSubtitleText(
                        QString::fromUtf8(*static_cast<char **>(prop->data)));
                } else {
                    m_currentSubtitleText.clear();
                }
                break;
            case MpvReplyRanges::kObserveVideoOutGamma:
                if (prop->format == MPV_FORMAT_STRING && prop->data && *static_cast<char **>(prop->data)) {
                    m_embeddedOutGamma = QString::fromUtf8(*static_cast<char **>(prop->data));
                } else {
                    m_embeddedOutGamma.clear();
                }
                break;
            case MpvReplyRanges::kObserveEstimatedFrameNumber:
                if (prop->format == MPV_FORMAT_INT64 && prop->data) {
                    const int64_t est = *static_cast<int64_t *>(prop->data);
                    m_estimatedFrameNumber.store(est > 0 ? static_cast<uint64_t>(est) : 0ULL,
                                                 std::memory_order_relaxed);
                }
                break;
            case MpvReplyRanges::kObserveFrameDropCount:
                if (prop->format == MPV_FORMAT_INT64 && prop->data) {
                    m_cachedFrameDropCount = *static_cast<int64_t *>(prop->data);
                }
                break;
            case MpvReplyRanges::kObserveEstimatedVfFps:
                if (prop->format == MPV_FORMAT_DOUBLE && prop->data) {
                    m_cachedEstimatedVfFps = *static_cast<double *>(prop->data);
                }
                break;
            default:
                break;
            }
            break;
        }
        default:
            break;
        }
    }
}

void MpvPlayerController::refreshVideoRect() {
    auto *tx = activeTransport();
    if (!tx || !tx->isAvailable()) return;
    const uint64_t gen = m_session.generation();
    auto cb = [this, gen](int err, const QVariant &val) {
        if (err < 0 || !MpvAsyncHelpers::isGenerationCurrent(gen, m_session.generation())) return;
        applyOsdDimensionsMap(val.toMap());
    };
    if (tx->isIpcTransport()) {
        tx->getPropertyAsync(QStringLiteral("osd-dimensions"),
            [cb = std::move(cb)](const QJsonValue &data, const QString &err) {
                const bool ok = (err.isEmpty() || err == QLatin1String("success"));
                cb(ok ? 0 : -1, data.toVariant());
            });
    } else if (m_mpvInitialized) {
        mpvGetAsync("osd-dimensions", MPV_FORMAT_NODE, std::move(cb));
    }
}

void MpvPlayerController::refreshMediaInfo() {
    if (nativePlaybackSelected()) { refreshNativeMetadata(); return; }
    if (!m_mpv || !m_mpvInitialized) return;

    struct MediaInfoBatch {
        int remaining = 30;
        uint64_t generation = 0;
        uint64_t batchSeq = 0;
        qint64 fileSizeBytes = 0;
        QString fileFormat;
        QString vCodec;
        int vw = 0;
        int vh = 0;
        QString aCodec;
        QString aFmt;
        QString aChannels;
        int aSampleRate = 0;
        QString audioArtist;
        QString audioAlbum;
        QString hwdecCurrent;
        double liveAudioBps = 0.0;
        QString embeddedLyricsLower;
        QString embeddedLyricsUpper;
        QString videoCodecDesc;
        double containerFps = 0.0;
        QString swPixFmt;
        QString hwPixFmt;
        QString primaries;
        QString gamma;
        QString colormatrix;
        QString colorlevels;
        double sigPeak = 0.0;
        double maxCll = 0.0;
        double maxFall = 0.0;
        double liveVideoBps = 0.0;
        int64_t doviProfile = 0;
        double sceneMaxR = 0.0;
        double maxPqY = 0.0;
    };

    const uint64_t gen = m_session.generation();
    const uint64_t seq = ++m_mediaInfoBatchSeq;
    auto batch = std::make_shared<MediaInfoBatch>();
    batch->generation = gen;
    batch->batchSeq = seq;

    auto finishOne = [this, batch]() {
        if (--batch->remaining > 0) return;
        if (!MpvAsyncHelpers::isBatchCurrent(batch->generation, m_session.generation(),
                                             batch->batchSeq, m_mediaInfoBatchSeq)
            || nativePlaybackSelected() || m_directHdrActive) {
            return;
        }

        const QString prevH273 = buildH273ColorUserData();
        const bool prevIsHdr = m_mediaInfo.value(QStringLiteral("isHdr")).toBool();
        const QString prevAudioCodec = m_mediaInfo.value(QStringLiteral("audioCodec")).toString();
        const int prevAudioSr = m_mediaInfo.value(QStringLiteral("audioSampleRate")).toInt();
        const int prevAudioBd = m_mediaInfo.value(QStringLiteral("audioBitDepth")).toInt();
        const bool prevAudioOnly = m_isAudioOnly;

        QVariantMap info;
        const qint64 fileSizeBytes = batch->fileSizeBytes;
        info[QStringLiteral("fileFormat")] = batch->fileFormat;
        info[QStringLiteral("fileSizeMB")] = static_cast<double>(fileSizeBytes) / (1024.0 * 1024.0);
        const QString &vCodec = batch->vCodec;
        const int vw = batch->vw;
        const int vh = batch->vh;

        QString aCodec = batch->aCodec;
        const QString &aFmt = batch->aFmt;
        int audioBitDepth = 0;
        if (aFmt == QStringLiteral("s16") || aFmt == QStringLiteral("s16p")) audioBitDepth = 16;
        else if (aFmt == QStringLiteral("s24") || aFmt == QStringLiteral("s24p")) audioBitDepth = 24;
        else if (aFmt == QStringLiteral("s32") || aFmt == QStringLiteral("s32p")) audioBitDepth = 24; // 24-bit FLAC unpacks to s32 in FFmpeg/mpv
        else if (aFmt == QStringLiteral("float") || aFmt == QStringLiteral("floatp")) audioBitDepth = 32;
        QString aChannels = batch->aChannels;
        int aSampleRate = batch->aSampleRate;
        info[QStringLiteral("audioArtist")] = batch->audioArtist;
        info[QStringLiteral("audioAlbum")] = batch->audioAlbum;
        info[QStringLiteral("hwdec")] = HwDecRouter::normalizeActiveName(batch->hwdecCurrent);
        info[QStringLiteral("hwdecLabel")] = HwDecRouter::displayLabel(info.value(QStringLiteral("hwdec")).toString());

        // 1. Inspect cached observed `track-list` FIRST so `m_isAudioOnly` is authoritative BEFORE computing video stats/badges!
        // Prevents embedded FLAC/MP3 cover art (MJPEG 500x500) from polluting top/bottom bars as a video stream.
        bool hasRealVideoTrack = false;
        bool videoTrackIsAlbumArt = false;
        bool trackHasDolbyVision = false;
        for (const QVariant &v : m_rawTrackList) {
            const QVariantMap tm = v.toMap();
            const QString ttype = tm.value(QStringLiteral("type")).toString();
            if (ttype == QStringLiteral("video")) {
                if (tm.value(QStringLiteral("albumart")).toBool()) {
                    videoTrackIsAlbumArt = true;
                } else {
                    hasRealVideoTrack = true;
                }
                if (tm.value(QStringLiteral("dolby-vision-profile")).toInt() > 0 ||
                    tm.value(QStringLiteral("dolbyvision")).toBool()) {
                    trackHasDolbyVision = true;
                }
            } else if (ttype == QStringLiteral("audio") && (tm.value(QStringLiteral("selected")).toBool() || aCodec.isEmpty())) {
                if (aCodec.isEmpty()) aCodec = tm.value(QStringLiteral("codec")).toString();
                if (aSampleRate <= 0) aSampleRate = tm.value(QStringLiteral("demux-samplerate")).toInt();
                if (aChannels.isEmpty()) {
                    aChannels = tm.value(QStringLiteral("demux-channels")).toString();
                    if (aChannels.isEmpty()) {
                        const int ch = tm.value(QStringLiteral("demux-channel-count")).toInt();
                        if (ch == 2) aChannels = QStringLiteral("stereo");
                        else if (ch == 6) aChannels = QStringLiteral("5.1");
                        else if (ch == 8) aChannels = QStringLiteral("7.1");
                        else if (ch > 0) aChannels = QStringLiteral("%1ch").arg(ch);
                    }
                }
            }
        }

        // Audio-only ONLY if audio extension, or NO real video track exists (e.g. albumart-only FLAC or pure audio)
        m_isAudioOnly = isAudioPath(m_currentPath) || (!hasRealVideoTrack && !aCodec.isEmpty() && !m_isLiveStream && (videoTrackIsAlbumArt || vCodec.isEmpty()));

        const double liveAudioKbps = batch->liveAudioBps / 1000.0;
        double effectiveAudioKbps = liveAudioKbps;
        if (m_isAudioOnly && effectiveAudioKbps <= 0.1 && fileSizeBytes > 1024 && m_duration > 1.0) {
            effectiveAudioKbps = (static_cast<double>(fileSizeBytes) * 8.0 / 1000.0) / m_duration;
        }

        info[QStringLiteral("audioCodec")] = aCodec;
        info[QStringLiteral("audioFormat")] = aFmt;
        info[QStringLiteral("audioBitDepth")] = audioBitDepth;
        info[QStringLiteral("audioChannels")] = aChannels;
        info[QStringLiteral("audioSampleRate")] = aSampleRate;
        info[QStringLiteral("audioBitrateKbps")] = effectiveAudioKbps;

        // JAS Hi-Res Audio standard: lossless stream with sampleRate > 48 kHz OR bitDepth >= 24-bit
        const QString aLow = aCodec.toLower();
        const bool isLosslessCodec = (aLow == QStringLiteral("flac") || aLow == QStringLiteral("alac") ||
                                      aLow == QStringLiteral("ape") || aLow == QStringLiteral("wavpack") ||
                                      aLow.startsWith(QStringLiteral("pcm_")) || aLow.startsWith(QStringLiteral("dsd")));
        info[QStringLiteral("isHiResAudio")] = isLosslessCodec && (aSampleRate > 48000 || audioBitDepth >= 24 || aLow.startsWith(QStringLiteral("dsd")));

        // Embedded LRC fallback (when no sidecar .lrc was found, check mpv `metadata/by-key/lyrics`)
        if (m_isAudioOnly && m_lyricsLines.isEmpty()) {
            const QString &embeddedLyrics = !batch->embeddedLyricsLower.isEmpty()
                                                ? batch->embeddedLyricsLower
                                                : batch->embeddedLyricsUpper;
            if (!embeddedLyrics.isEmpty()) {
                const QVariantList parsed = MediaHelpers::parseLrcText(embeddedLyrics);
                if (!parsed.isEmpty()) {
                    m_lyricsLines = parsed;
                    emit lyricsChanged();
                    updateCurrentLyricIndex();
                }
            }
        }

        if (m_isAudioOnly) {
            // Pure audio / albumart-only mode: NEVER expose embedded MJPEG cover dimensions or fake video bitrate!
            info[QStringLiteral("videoCodec")] = QString();
            info[QStringLiteral("videoCodecDesc")] = QString();
            info[QStringLiteral("width")] = 0;
            info[QStringLiteral("height")] = 0;
            info[QStringLiteral("fps")] = 0.0;
            info[QStringLiteral("bitDepth")] = 0;
            info[QStringLiteral("isHdr")] = false;
            info[QStringLiteral("videoBitrateKbps")] = 0.0;
            info[QStringLiteral("avgVideoBitrateKbps")] = 0.0;
            info[QStringLiteral("bitrateEstimated")] = false;
            m_videoBitrateKbps = 0.0;
            m_hdrFormatTag.clear();
            info[QStringLiteral("hdrFormatTag")] = QString();
        } else {
            info[QStringLiteral("videoCodec")] = vCodec;
            info[QStringLiteral("videoCodecDesc")] = batch->videoCodecDesc;
            info[QStringLiteral("width")] = vw;
            info[QStringLiteral("height")] = vh;
            info[QStringLiteral("fps")] = batch->containerFps;

            // Zero-copy NVDEC/VAAPI reports "cuda"/"vaapi" in pixelformat; true 10-bit depth lives in hw-pixelformat!
            const QString &swPixFmt = batch->swPixFmt;
            const QString &hwPixFmt = batch->hwPixFmt;
            const QString effectivePixFmt = !hwPixFmt.isEmpty() ? hwPixFmt : swPixFmt;
            const QString pixLow = effectivePixFmt.toLower();
            int bitDepth = 8;
            if (pixLow.contains(QStringLiteral("p010")) || pixLow.contains(QStringLiteral("p10")) ||
                pixLow.contains(QStringLiteral("10le")) || pixLow.contains(QStringLiteral("10be")) ||
                pixLow.contains(QStringLiteral("x2rgb10")) || pixLow.contains(QStringLiteral("gbrp10"))) {
                bitDepth = 10;
            } else if (pixLow.contains(QStringLiteral("p012")) || pixLow.contains(QStringLiteral("p12")) ||
                       pixLow.contains(QStringLiteral("12le")) || pixLow.contains(QStringLiteral("12be")) ||
                       pixLow.contains(QStringLiteral("gbrp12"))) {
                bitDepth = 12;
            } else if (pixLow.contains(QStringLiteral("p016")) || pixLow.contains(QStringLiteral("p16")) ||
                       pixLow.contains(QStringLiteral("16le")) || pixLow.contains(QStringLiteral("16be"))) {
                bitDepth = 16;
            }
            info[QStringLiteral("pixelFormat")] = effectivePixFmt;
            info[QStringLiteral("surfaceFormat")] = swPixFmt;
            info[QStringLiteral("bitDepth")] = bitDepth;
            info[QStringLiteral("primaries")] = batch->primaries;
            const QString &gamma = batch->gamma;
            info[QStringLiteral("gamma")] = gamma;
            const QString &colormatrix = batch->colormatrix;
            info[QStringLiteral("colormatrix")] = colormatrix;
            info[QStringLiteral("colorlevels")] = batch->colorlevels;
            info[QStringLiteral("sigPeak")] = batch->sigPeak;
            info[QStringLiteral("maxCll")] = batch->maxCll;
            info[QStringLiteral("maxFall")] = batch->maxFall;

            if (!m_cachedSidecarArtUrl.isEmpty()) {
                info[QStringLiteral("artUrl")] = m_cachedSidecarArtUrl;
            } else {
                probeSidecarArtworkAsync(m_currentPath, batch->generation);
            }

            const double liveVideoKbps = batch->liveVideoBps / 1000.0;
            double avgVideoKbps = 0.0;
            if (fileSizeBytes > 1024 && m_duration > 1.0 && vw > 0) {
                avgVideoKbps = std::max(0.0, (static_cast<double>(fileSizeBytes) * 8.0 / 1000.0) / m_duration - std::max(0.0, liveAudioKbps));
            }
            m_videoBitrateKbps = liveVideoKbps > 0.1 ? liveVideoKbps : avgVideoKbps;
            info[QStringLiteral("videoBitrateKbps")] = liveVideoKbps;
            info[QStringLiteral("avgVideoBitrateKbps")] = avgVideoKbps;
            info[QStringLiteral("bitrateEstimated")] = (liveVideoKbps <= 0.1 && avgVideoKbps > 0.1);

            const bool isHdr = (gamma == QStringLiteral("pq") || gamma == QStringLiteral("hlg") ||
                                info[QStringLiteral("sigPeak")].toDouble() > 1.2);
            info[QStringLiteral("isHdr")] = isHdr;

            // Detect TRUE HDR format strictly via verified mpv v0.42+ properties:
            // - Dolby Vision: current-tracks/video/dolby-vision-profile + track-list dolby-vision-profile
            // - HDR10+ dynamic metadata: video-params/scene-max-r or video-params/max-pq-y > 0
            const int64_t doviProfile = batch->doviProfile;
            const bool isTrueDv = trackHasDolbyVision || doviProfile > 0 ||
                                  colormatrix.contains(QStringLiteral("dolbyvision"), Qt::CaseInsensitive);
            const bool isHdr10Plus = (batch->sceneMaxR > 0.0) || (batch->maxPqY > 0.0);
            if (isTrueDv) {
                m_hdrFormatTag = doviProfile > 0
                    ? QStringLiteral("Dolby Vision P%1").arg(doviProfile)
                    : QStringLiteral("Dolby Vision");
            } else if (gamma == QStringLiteral("hlg")) {
                m_hdrFormatTag = QStringLiteral("HLG");
            } else if (isHdr && isHdr10Plus) {
                m_hdrFormatTag = QStringLiteral("HDR10+");
            } else if (isHdr) {
                m_hdrFormatTag = QStringLiteral("HDR10");
            } else {
                m_hdrFormatTag.clear();
            }
            info[QStringLiteral("hdrFormatTag")] = m_hdrFormatTag;
        }

        const bool nextHasVideo = (vw > 0 && vh > 0 && !m_isAudioOnly && m_lastError.isEmpty());
        const bool videoFrameDidChange = (m_hasVideoFrame != nextHasVideo);
        m_hasVideoFrame = nextHasVideo;
        m_mediaInfo = info;

        if (videoFrameDidChange) {
            emit videoFrameChanged();
        }
        emit mediaInfoChanged();
        emit colorManagementChanged();
        emit bitrateChanged();
        if (!m_hdrFormatTag.isEmpty() && !m_hdrSplashEmittedForSession) {
            m_hdrSplashEmittedForSession = true;
            emit hdrSplashTriggered(m_hdrFormatTag);
        }

        if (prevAudioOnly && !m_isAudioOnly) {
            autoDiscoverExternalSubtitles();
        }
        if (m_mediaInfo.value(QStringLiteral("isHdr")).toBool() != prevIsHdr) {
            applySubtitleStyle();
        }
        if (m_pipewire
            && (m_isAudioOnly != prevAudioOnly
                || aCodec != prevAudioCodec
                || aSampleRate != prevAudioSr
                || audioBitDepth != prevAudioBd)) {
            applyPipeWireAudioConfig();
        }
        if ((m_interpolationMode == QStringLiteral("rife") || m_interpolationMode == QStringLiteral("mvtools")
             || m_interpolationMode == QStringLiteral("nvof"))
            && buildH273ColorUserData() != prevH273) {
            applyInterpolationMode();
        }
    };

    mpvGetAsync("file-size", MPV_FORMAT_INT64, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->fileSizeBytes = v.toLongLong();
        finishOne();
    });
    mpvGetAsync("file-format", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->fileFormat = v.toString();
        finishOne();
    });
    mpvGetAsync("video-format", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->vCodec = v.toString();
        finishOne();
    });
    mpvGetAsync("video-params/w", MPV_FORMAT_INT64, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->vw = v.toInt();
        finishOne();
    });
    mpvGetAsync("video-params/h", MPV_FORMAT_INT64, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->vh = v.toInt();
        finishOne();
    });
    mpvGetAsync("audio-codec-name", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->aCodec = v.toString();
        finishOne();
    });
    mpvGetAsync("audio-params/format", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->aFmt = v.toString();
        finishOne();
    });
    mpvGetAsync("audio-params/channels", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->aChannels = v.toString();
        finishOne();
    });
    mpvGetAsync("audio-params/samplerate", MPV_FORMAT_INT64, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->aSampleRate = v.toInt();
        finishOne();
    });
    mpvGetAsync("metadata/by-key/artist", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->audioArtist = v.toString();
        finishOne();
    });
    mpvGetAsync("metadata/by-key/album", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->audioAlbum = v.toString();
        finishOne();
    });
    mpvGetAsync("hwdec-current", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->hwdecCurrent = v.toString();
        finishOne();
    });
    mpvGetAsync("audio-bitrate", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->liveAudioBps = v.toDouble();
        finishOne();
    });
    mpvGetAsync("metadata/by-key/lyrics", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->embeddedLyricsLower = v.toString();
        finishOne();
    });
    mpvGetAsync("metadata/by-key/LYRICS", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->embeddedLyricsUpper = v.toString();
        finishOne();
    });
    mpvGetAsync("video-codec", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->videoCodecDesc = v.toString();
        finishOne();
    });
    mpvGetAsync("container-fps", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->containerFps = v.toDouble();
        finishOne();
    });
    mpvGetAsync("video-params/pixelformat", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->swPixFmt = v.toString();
        finishOne();
    });
    mpvGetAsync("video-params/hw-pixelformat", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->hwPixFmt = v.toString();
        finishOne();
    });
    mpvGetAsync("video-params/primaries", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->primaries = v.toString();
        finishOne();
    });
    mpvGetAsync("video-params/gamma", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->gamma = v.toString();
        finishOne();
    });
    mpvGetAsync("video-params/colormatrix", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->colormatrix = v.toString();
        finishOne();
    });
    mpvGetAsync("video-params/colorlevels", MPV_FORMAT_STRING, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->colorlevels = v.toString();
        finishOne();
    });
    mpvGetAsync("video-params/sig-peak", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->sigPeak = v.toDouble();
        finishOne();
    });
    mpvGetAsync("video-params/max-cll", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->maxCll = v.toDouble();
        finishOne();
    });
    mpvGetAsync("video-params/max-fall", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->maxFall = v.toDouble();
        finishOne();
    });
    mpvGetAsync("video-bitrate", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->liveVideoBps = v.toDouble();
        finishOne();
    });
    mpvGetAsync("current-tracks/video/dolby-vision-profile", MPV_FORMAT_INT64, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->doviProfile = v.toLongLong();
        finishOne();
    });
    mpvGetAsync("video-params/scene-max-r", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->sceneMaxR = v.toDouble();
        finishOne();
    });
    mpvGetAsync("video-params/max-pq-y", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->maxPqY = v.toDouble();
        finishOne();
    });
}

void MpvPlayerController::refreshTracksAndChapters() {
    if (nativePlaybackSelected()) { refreshNativeMetadata(); return; }
    if (!m_mpv) return;
    rebuildTracksFromCache();
}

QVariantMap MpvPlayerController::dumpFrameTimings() const {
    std::vector<double> samples = m_timingBuf->snapshot();

    QVariantMap out;
    out[QStringLiteral("sampleCount")] = static_cast<int>(samples.size());
    out[QStringLiteral("droppedFrames")] = m_liveStats.contains(QStringLiteral("droppedFrames"))
        ? m_liveStats.value(QStringLiteral("droppedFrames")).toLongLong()
        : static_cast<qlonglong>(m_cachedFrameDropCount);
    out[QStringLiteral("estimatedVfFps")] = m_liveStats.contains(QStringLiteral("estimatedFps"))
        ? m_liveStats.value(QStringLiteral("estimatedFps")).toDouble()
        : m_cachedEstimatedVfFps;

    if (!samples.empty()) {
        std::sort(samples.begin(), samples.end());
        const double mean = std::accumulate(samples.begin(), samples.end(), 0.0) / static_cast<double>(samples.size());
        auto pct = [&](double p) {
            const size_t idx = std::min(samples.size() - 1, static_cast<size_t>(p * static_cast<double>(samples.size())));
            return samples[idx];
        };
        out[QStringLiteral("meanFrameMs")] = mean;
        out[QStringLiteral("p50FrameMs")] = pct(0.50);
        out[QStringLiteral("p95FrameMs")] = pct(0.95);
        out[QStringLiteral("p99FrameMs")] = pct(0.99);
        out[QStringLiteral("maxFrameMs")] = samples.back();
        out[QStringLiteral("measuredFps")] = mean > 0.01 ? (1000.0 / mean) : 0.0;
    }

    if (m_vulkan) out[QStringLiteral("vulkan")] = m_vulkan->snapshot();
    return out;
}

QVariantMap MpvPlayerController::inspectColorPipeline() const {
    QVariantMap out;
    out[QStringLiteral("engineActive")] = m_engineActive;
    out[QStringLiteral("backendMode")] = backendMode();
    out[QStringLiteral("directHdrActive")] = m_directHdrActive;
    out[QStringLiteral("directScanoutEligible")] = m_directHdrActive;
    out[QStringLiteral("platform")] = QGuiApplication::platformName();
    out[QStringLiteral("toneMode")] = m_toneMode;
    out[QStringLiteral("toneLiftFactor")] = toneLiftFactor();
    out[QStringLiteral("toneMapping")] = m_toneMapping;
    out[QStringLiteral("gamutMode")] = m_gamutMode;
    out[QStringLiteral("displayColorMode")] = m_displayColorMode;
    out[QStringLiteral("displayPrimaries")] = m_displayPrimaries;
    out[QStringLiteral("displayTrc")] = m_displayTrc;
    out[QStringLiteral("customIccPath")] = m_customIccPath;
    out[QStringLiteral("filmGamutMode")] = m_filmGamutMode;
    out[QStringLiteral("sourcePrimariesOverride")] = m_sourcePrimariesOverride;
    out[QStringLiteral("effectiveTargetPrimaries")] = effectiveTargetPrimaries();
    out[QStringLiteral("shaderOutPrimaries")] = shaderOutPrimaries();
    out[QStringLiteral("colorPipelineSummary")] = colorPipelineSummary();
    if (m_displayColor) out[QStringLiteral("displayColor")] = m_displayColor->telemetry();
    out[QStringLiteral("shaderPreset")] = m_shaderPreset;
    out[QStringLiteral("availableCustomShaders")] = m_availableCustomShaders;
    out[QStringLiteral("activeCustomShaders")] = m_activeCustomShaders;
    out[QStringLiteral("abLoopActive")] = abLoopActive();
    out[QStringLiteral("subtitleTrackCount")] = static_cast<int>(m_subtitleTracks.size());
    out[QStringLiteral("hdrAnalysisMode")] = m_hdrAnalysisMode;
    out[QStringLiteral("abSplitEnabled")] = m_abSplitEnabled;
    out[QStringLiteral("abSplitPos")] = m_abSplitPos;
    out[QStringLiteral("enhanceEnabled")] = m_enhanceEnabled;
    out[QStringLiteral("enhanceStrength")] = m_enhanceStrength;
    out[QStringLiteral("sdrToHdrEnabled")] = m_sdrToHdrEnabled;
    out[QStringLiteral("sdrToHdrPeak")] = m_sdrToHdrPeak;
    out[QStringLiteral("hdrSaturation")] = m_hdrSaturation;
    out[QStringLiteral("hdrSubtitleDim")] = m_hdrSubtitleDim;
    out[QStringLiteral("subAssPreserve")] = m_subAssPreserve;
    out[QStringLiteral("hwdecEnabled")] = m_hwdecEnabled;
    out[QStringLiteral("hwdecActive")] = m_hwdecActive;
    out[QStringLiteral("hwdecReason")] = m_hwdecReason;
    out[QStringLiteral("hdrFormatTag")] = m_hdrFormatTag;
    out[QStringLiteral("isAudioOnly")] = m_isAudioOnly;
    out[QStringLiteral("isLiveStream")] = m_isLiveStream;
    out[QStringLiteral("mediaInfo")] = m_mediaInfo;
    if (m_vulkan) out[QStringLiteral("vulkan")] = m_vulkan->snapshot();
    return out;
}

PipelineDiagnosticReport MpvPlayerController::collectDiagnosticsReport(const QJsonObject &desktopSection,
                                                                       int64_t startupMs,
                                                                       int64_t firstFrameMs,
                                                                       int qmlErrorCount) const {
    PipelineDiagnosticReport rep;
    rep.system.env = m_envCaps;
    if (m_waylandBridge) {
        rep.system.wayland = m_waylandBridge->waylandCapabilities();
    }
    if (m_vulkan) {
        rep.system.gpu = m_vulkan->gpuCapabilities();
    }

    // Align GPU RHI backend & render path labels with actual runtime state
    const int bk = m_embeddedBackendKind.load(std::memory_order_acquire);
    if (bk == 1) {
        rep.system.gpu.rhiBackend = QStringLiteral("vulkan");
        rep.system.gpu.renderPath = QStringLiteral("unified_scenegraph");
    } else if (bk == 2) {
        rep.system.gpu.rhiBackend = QStringLiteral("opengl");
        rep.system.gpu.renderPath = QStringLiteral("opengl_ring");
    } else if (rep.system.gpu.rhiBackend.isEmpty() || rep.system.gpu.rhiBackend == QLatin1String("unknown")) {
        const QByteArray qsg = qgetenv("QSG_RHI_BACKEND").trimmed().toLower();
        rep.system.gpu.rhiBackend = qsg.isEmpty() ? QStringLiteral("vulkan") : QString::fromLatin1(qsg);
    }

    rep.displayColor = computeColorDecision(/*surfaceSupportsHdr=*/m_directHdrActive);

    // The embedded host cannot measure the external process's presentation.
    // Do not reuse its previous samples, render counts or interop state.
    const FramePacingStats fp = m_directHdrActive ? FramePacingStats{} : m_framePacer.stats();
    const DecodePlan &dp = m_decodePolicy.lastPlan();
    const SurfaceHostStats hs = !m_directHdrActive && m_viewportItem
        ? m_viewportItem->stats() : SurfaceHostStats{};

    rep.video.engine = engineName();
    rep.video.nativeEngine = QJsonObject::fromVariantMap(nativeVideoEngineDiagnostics());
    rep.video.sessionPhase = m_session.phaseName();
    rep.video.streamProxyActive = !m_activeProxyToken.isEmpty();
    if (m_directHdrActive) {
        if (m_directLauncher->activeEmbedMode() == DirectEmbedMode::WaylandSubsurface) {
            rep.video.surfaceHost = QStringLiteral("wayland_subsurface");
        } else if (m_directLauncher->activeEmbedMode() == DirectEmbedMode::X11Wid) {
            rep.video.surfaceHost = QStringLiteral("x11_wid");
        } else {
            rep.video.surfaceHost = QStringLiteral("external_window");
        }
    } else {
        rep.video.surfaceHost = surfaceHostKindToString(hs.hostKind);
    }
    rep.video.requestedTier = static_cast<int>(dp.requestedTier);
    rep.video.activeTier = HwDecRouter::isHardwareBackend(m_hwdecActive)
                               ? static_cast<int>(dp.activeTier)
                               : static_cast<int>(DecodeTier::Tier3Software);
    rep.video.hwdecSelected = dp.mpvHwdecOption;
    rep.video.hwdecActive = HwDecRouter::normalizeActiveName(m_hwdecActive);
    rep.video.fallbackReason = m_hwdecReason.isEmpty() ? dp.reason : m_hwdecReason;
    rep.video.fallbackEvents = m_decodePolicy.fallbackEventsJson();
    rep.video.fboCopiesPerFrame = hs.fboCopiesPerFrame;
    rep.video.interopSyncMode = interopSyncModeToString(hs.syncMode);
    rep.video.codec = m_mediaInfo.value(QStringLiteral("videoCodec")).toString();
    rep.video.pixFmt = m_mediaInfo.value(QStringLiteral("pixelFormat")).toString();
    rep.video.bitDepth = buildCurrentVideoStreamSpec().bitDepth;
    rep.video.hdrFormat = m_hdrFormatTag;
    rep.video.decodedFrames = decodedFrameCount();
    rep.video.renderedFrames = (m_directHdrActive && m_directLauncher)
                                   ? m_directLauncher->estimatedFrameNumber()
                                   : hs.presentedFrames;
    rep.video.reusedRenderFrames = hs.reusedRenderFrames;
    rep.video.renderFailures = hs.renderFailures;
    rep.video.lastRenderError = hs.lastRenderError;
    rep.video.surfacePixelFormat = hs.pixelFormatName;
    rep.video.interopFallbackReason = m_directHdrActive ? QString() : hs.interopFallbackReason;
    rep.video.droppedFrames = m_directHdrActive ? m_directLauncher->droppedFrames()
        : static_cast<uint64_t>(std::max<qint64>(0, m_cachedFrameDropCount));
    rep.video.presentationRefreshNs = m_directHdrActive ? 0 : fp.presentationRefreshNs;
    rep.video.zeroCopyScanout = fp.zeroCopyScanout;
    rep.video.presentationFeedbackActive = fp.hasPresentationFeedback;
    rep.video.surfaceReady = m_directHdrActive ? !m_directLauncher->activeVideoOutput().isEmpty()
        : (m_viewportItem && m_viewportItem->isReady());
    rep.video.sharedGpuFrames = !m_directHdrActive && hs.syncMode != InteropSyncMode::None
        && hs.ringSlotCount > 0 && hs.presentedFrames > 0;
    rep.video.outputTransfer = m_directHdrActive ? m_directOutGamma : m_embeddedOutGamma;
    rep.video.p50FrameMs = fp.p50FrameMs;
    rep.video.p99FrameMs = fp.p99FrameMs;
    rep.video.maxFrameMs = fp.maxFrameMs;
    rep.video.frameTimingSampleCount = fp.sampleCount;
    rep.video.longFrameIntervalCount = fp.longIntervalCount;
    rep.video.outOfOrderFeedbackCount = fp.outOfOrderFeedbackCount;
    rep.video.frameTimingSource = fp.hasPresentationFeedback ? QStringLiteral("wp_presentation")
        : (fp.sampleCount > 0 ? QStringLiteral("render_thread_clock") : QStringLiteral("none"));
    rep.video.zeroGlFinishStall = hs.zeroGlFinishStall;
#if LUMA_HAS_NATIVE_PLACEBO
    if (nativePlaybackSelected()) {
        const auto playback = m_native->engine->diagnostics();
        const auto videoDecoder = playback.value(QStringLiteral("videoDecoder")).toMap();
        const bool vaapiZeroCopy = playback.value(QStringLiteral("zeroCopy")).toBool()
            && videoDecoder.value(QStringLiteral("mode")).toString() == QLatin1String("vaapi_dmabuf");
        const QString requestedHwdec = playback.value(QStringLiteral("hwdecOption"), QStringLiteral("no")).toString();
        rep.video.requestedTier = static_cast<int>(requestedHwdec == QLatin1String("no")
            ? DecodeTier::Tier3Software : DecodeTier::Tier1ZeroCopyAlt);
        rep.video.activeTier = static_cast<int>(vaapiZeroCopy
            ? DecodeTier::Tier1ZeroCopyAlt : DecodeTier::Tier3Software);
        rep.video.hwdecSelected = requestedHwdec;
        rep.video.hwdecActive = vaapiZeroCopy ? QStringLiteral("vaapi") : QStringLiteral("no");
        rep.video.fallbackReason = m_native->fallbackReason.isEmpty() ? m_hwdecReason : m_native->fallbackReason;
        rep.video.outputTransfer = QStringLiteral("bt.1886");
        rep.video.renderedFrames = playback.value(QStringLiteral("presentedFrames")).toULongLong();
        rep.video.droppedFrames = playback.value(QStringLiteral("droppedFrames")).toULongLong();
        rep.video.surfaceReady = m_native->bridge->renderReady();
        rep.video.sharedGpuFrames = rep.video.surfaceReady;
    } else
#endif
    if (!m_native->fallbackReason.isEmpty()) {
        rep.video.fallbackReason = m_native->fallbackReason;
    }

    if (m_pipewire) {
        rep.audioSection = m_pipewire->audioTelemetryJson();
    }
    rep.syncSection = m_lastSyncDecision.toJson(m_lastCacheBudgetMB);
#if LUMA_HAS_NATIVE_PLACEBO
    if (nativePlaybackSelected()) {
        const auto playback = m_native->engine->diagnostics();
        const auto audio = playback.value(QStringLiteral("audio")).toMap();
        rep.audioSection.insert(QStringLiteral("backend"), audio.isEmpty() ? QStringLiteral("none") : QStringLiteral("pipewire_native_pcm"));
        rep.audioSection.insert(QStringLiteral("sessionMode"), QStringLiteral("standard-pcm"));
        rep.audioSection.insert(QStringLiteral("bitPerfectActive"), false);
        rep.audioSection.insert(QStringLiteral("sampleRateSrcHz"), m_mediaInfo.value(QStringLiteral("audioSampleRate")).toInt());
        rep.audioSection.insert(QStringLiteral("sampleRateOutHz"), audio.isEmpty() ? 0 : 48000);
        rep.audioSection.insert(QStringLiteral("bitDepth"), audio.isEmpty() ? 0 : 16);
        rep.audioSection.insert(QStringLiteral("dspStagesActive"), QJsonArray{});
        rep.audioSection.insert(QStringLiteral("nativePcm"), QJsonObject::fromVariantMap(audio));
        rep.syncSection = QJsonObject{{QStringLiteral("backend"), QStringLiteral("native_playback_clock")},
            {QStringLiteral("clockSource"), playback.value(QStringLiteral("clockSource")).toString()},
            {QStringLiteral("physicalDacTimingCertified"), false},
            {QStringLiteral("speed"), 1.0}, {QStringLiteral("audioDelayMs"), 0.0}};
    }
#endif
    if (!desktopSection.isEmpty()) {
        rep.desktopSection = desktopSection;
    }

    // Populate structured Wayland subsurface & fallback telemetry (protocol-driven, zero XDG_CURRENT_DESKTOP branching)
    rep.subsurface.available = (m_directLauncher != nullptr && m_directLauncher->canUseWaylandSubsurface());
    rep.subsurface.colorManagementAdvertised = rep.system.wayland.hasColorManagement;
    if (m_directLauncher) {
        if (const WaylandSubsurfaceMpvHost *subHost = m_directLauncher->subsurfaceHost()) {
            rep.subsurface.attached = subHost->isSubsurfaceAttached();
            rep.subsurface.placedBelowParent = subHost->isPlacedBelowParent();
            rep.subsurface.emptyInputRegion = subHost->hasEmptyInputRegion();
            rep.subsurface.colorManagementForwarded = subHost->isColorManagementForwarded();
            rep.subsurface.completedSyncResizeCount = subHost->completedSyncResizeCount();
            rep.subsurface.forwardedGlobals = subHost->forwardedGlobalNames();
            const QSize logical = subHost->currentLogicalSize();
            rep.subsurface.finalLogicalWidth = logical.width();
            rep.subsurface.finalLogicalHeight = logical.height();
        }
    }
    if (rep.subsurface.attached) {
        rep.subsurface.fallbackMode = QStringLiteral("wayland_subsurface");
        rep.subsurface.fallbackReason.clear();
    } else if (m_directHdrActive && m_directLauncher) {
        if (m_directLauncher->activeEmbedMode() == DirectEmbedMode::X11Wid) {
            rep.subsurface.fallbackMode = QStringLiteral("x11_wid");
            rep.subsurface.fallbackReason = QStringLiteral("X11 child window embedding active");
        } else {
            rep.subsurface.fallbackMode = QStringLiteral("external_window");
            rep.subsurface.fallbackReason = QStringLiteral("Wayland subsurface unavailable; using external window");
        }
    } else if (!rep.system.wayland.connected) {
        if (rep.system.env.displayServer == DisplayServerKind::X11) {
            rep.subsurface.fallbackMode = QStringLiteral("x11_embedded_opengl");
            rep.subsurface.fallbackReason = QStringLiteral("X11 session; Wayland subsurface unavailable");
        } else {
            rep.subsurface.fallbackMode = QStringLiteral("software_opengl");
            rep.subsurface.fallbackReason = QStringLiteral("Non-Wayland session; embedded fallback active");
        }
    } else if (rep.system.gpu.rhiBackend == QLatin1String("opengl")
               || rep.system.gpu.rhiBackend == QLatin1String("software")
               || rep.system.gpu.isSoftwareRasterizer) {
        rep.subsurface.fallbackMode = QStringLiteral("wayland_embedded_opengl");
        rep.subsurface.fallbackReason = QStringLiteral("Wayland embedded software/OpenGL fallback active");
    } else {
        rep.subsurface.fallbackMode = QStringLiteral("wayland_embedded_scenegraph");
        rep.subsurface.fallbackReason = QStringLiteral("Wayland embedded scenegraph active");
    }

    rep.process = PipelineDiagnostics::readCurrentProcessTelemetry(startupMs, firstFrameMs, qmlErrorCount);
    rep.invariants = PipelineDiagnostics::evaluateInvariants(rep);
    return rep;
}

void MpvPlayerController::reportLowVramWarning(const QString &msg) {
    const QString trimmed = msg.trimmed();
    if (trimmed.isEmpty() || trimmed == m_lowVramWarning) {
        return;
    }
    m_lowVramWarning = trimmed;
    qWarning().noquote() << "[LumaCinema LowVRAM]" << m_lowVramWarning;
    emit lowVramWarningChanged();
    showOsd(m_lowVramWarning);
}


} // namespace luma
