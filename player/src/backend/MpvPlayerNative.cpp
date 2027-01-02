#include "MpvPlayerController.hpp"
#include "MpvPlayerNative.hpp"
#if LUMA_HAS_NATIVE_PLACEBO
#include "video/native/NativeVideoEngine.hpp"
#include "video/native/NativeVulkanContext.hpp"
#endif

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QQuickWindow>
#include <QUrl>
#include <mpv/client.h>
#include <algorithm>
#include <cmath>

namespace luma {

NativePlaybackState::NativePlaybackState() : bridge(std::make_shared<NativeVideoBridge>()) {
    deadline.setSingleShot(true);
    deadline.setInterval(10000);
}
NativePlaybackState::~NativePlaybackState() = default;

void MpvPlayerController::initializeNativePlayback() {
    m_native = std::make_unique<NativePlaybackState>();
    const QPointer<MpvPlayerController> owner(this);
    m_native->bridge->setSurfaceCapabilityCallback([owner](const NativeSurfaceCapability &capability) {
        if (owner) QMetaObject::invokeMethod(owner, [owner, capability] {
            if (!owner || capability.revision != owner->m_native->bridge->surfaceCapability().revision) return;
            emit owner->nativeVideoEngineChanged();
            owner->continueNativeTransition();
        }, Qt::QueuedConnection);
    });
    connect(&m_native->deadline, &QTimer::timeout, this, [this] {
        if (m_native->generation != m_session.generation()) return;
        if (m_native->pendingNative && !m_native->stopReply) {
            requestNativeFallback(QStringLiteral("Native Qt surface capability probe timed out"));
            return;
        }
        const QString reason = m_native->stopReply ? QStringLiteral("mpv stop acknowledgement timed out")
            : QStringLiteral("mpv fallback surface/load transition timed out");
        stop();
        m_lastError = reason;
        m_native->fallbackReason = reason;
        emit errorOccurred(reason);
        emit nativeVideoEngineChanged();
    });
}

bool MpvPlayerController::nativeVideoEngineEnabled() const { return m_native && m_native->requested; }
bool MpvPlayerController::nativeVideoEngineAvailable() const {
    return LUMA_HAS_NATIVE_PLACEBO && m_native && m_native->bridge->surfaceCapability().available;
}
bool MpvPlayerController::nativePlaybackSelected() const { return m_native && m_native->selected; }
bool MpvPlayerController::supportsVulkanDirectSurface() const {
    if (nativePlaybackSelected()) return m_native->bridge->surfaceCapability().kind == VideoEngineKind::PlaceboVulkanNative;
    return m_directHdrActive && supportsLibplacebo();
}
bool MpvPlayerController::nativeTransitionPending() const {
    return m_native && (m_native->pendingNative || m_native->pendingMpv || m_native->startingMpv
                        || m_native->restoringFallbackTracks);
}
bool MpvPlayerController::nativeVideoEngineActive() const {
    return nativePlaybackSelected() && m_native->bridge->renderReady();
}
QString MpvPlayerController::nativeVideoEngineReason() const {
    if (!LUMA_HAS_NATIVE_PLACEBO) {
        return QStringLiteral("Experimental native FFmpeg/libplacebo engine is frozen and not compiled in default builds; playback uses stock mpv");
    }
    if (!nativeVideoEngineEnabled()) return QStringLiteral("Experimental native engine is disabled");
    if (!m_native->fallbackReason.isEmpty()) return m_native->fallbackReason;
    return m_native->bridge->surfaceCapability().reason;
}
QVariantMap MpvPlayerController::nativeVideoEngineDiagnostics() const {
    QVariantMap result = m_native->bridge->surfaceCapability().diagnostics();
    result.insert(QStringLiteral("compiled"), bool(LUMA_HAS_NATIVE_PLACEBO));
    result.insert(QStringLiteral("requested"), nativeVideoEngineEnabled());
    result.insert(QStringLiteral("cliOverride"), m_native->cliOverride);
    result.insert(QStringLiteral("selected"), nativePlaybackSelected());
    result.insert(QStringLiteral("active"), nativeVideoEngineActive());
    result.insert(QStringLiteral("transitionPending"), nativeTransitionPending());
    result.insert(QStringLiteral("stopAcknowledgementPending"), m_native->stopReply != 0);
    result.insert(QStringLiteral("deferredActionCount"), m_native->actions.size());
    result.insert(QStringLiteral("fallbackReason"), m_native->fallbackReason);
    result.insert(QStringLiteral("reason"), nativeVideoEngineReason());
    const auto capability = m_native->bridge->surfaceCapability();
    result.insert(QStringLiteral("configurationReady"), nativeVideoEngineEnabled()
        && capability.probed && capability.available && m_native->fallbackReason.isEmpty());
#if LUMA_HAS_NATIVE_PLACEBO
    if (nativePlaybackSelected()) {
        result.insert(QStringLiteral("renderSettings"), m_native->bridge->renderSettingsDiagnostics());
    }
    if (m_native->engine) result.insert(QStringLiteral("playback"), m_native->engine->diagnostics());
#endif
    if (!result.contains(QStringLiteral("playback"))) result.insert(QStringLiteral("playback"), m_native->lastEngineDiagnostics);
    return result;
}

void MpvPlayerController::setNativeVideoVulkanContext(std::shared_ptr<NativeVulkanContext> context) {
    m_native->vulkan = std::move(context);
    m_native->bridge->setVulkanContext(m_native->vulkan);
    if (m_viewportItem) m_viewportItem->requestFrameUpdate();
}

void MpvPlayerController::setNativeVideoWindow(QQuickWindow *window) {
    m_native->window = window;
    ensureNativeProbeSurface();
}

void MpvPlayerController::ensureNativeProbeSurface() {
    if (!m_native->requested || !LUMA_HAS_NATIVE_PLACEBO) {
        if (m_native->probeSurface) { delete m_native->probeSurface; m_native->probeSurface = nullptr; }
        return;
    }
    if (!m_native->window || m_native->probeSurface) return;
    auto *surface = new VideoViewportItem(m_native->window->contentItem());
    surface->setSize(QSizeF(16, 16));
    surface->setNativeProbeOnly(true);
    surface->attachNativeBridge(m_native->bridge);
    const QPointer<MpvPlayerController> owner(this);
    surface->setMpvContextReadyCallback([owner](bool ready) {
        if (!owner || !owner->m_native) return;
        owner->m_native->mpvContextReady = ready;
        if (ready && owner->m_native->startingMpv && owner->m_native->startSeen) {
            const uint64_t generation = owner->m_native->generation;
            QTimer::singleShot(0, owner, [owner, generation] {
                if (!owner || !owner->m_native || generation != owner->m_session.generation()
                    || !owner->m_native->startingMpv || !owner->m_native->startSeen) return;
                const auto request = owner->m_session.request();
                owner->loadMediaDirectToMpv(request, true, false);
            });
        }
        if (ready) owner->continueNativeTransition();
    });
    m_native->probeSurface = surface;
}

void MpvPlayerController::setNativeVideoEngineCliOverride(bool enabled) {
    if (!m_native) return;
    m_native->cliOverride = enabled;
    if (m_native->requested == enabled) {
        emit nativeVideoEngineChanged();
        return;
    }
    m_native->requested = enabled;
    if (enabled && m_native->selected) m_native->mpvContextReady = false;
    m_native->bridge->setProbeEnabled(enabled && LUMA_HAS_NATIVE_PLACEBO);
    ensureNativeProbeSurface();
    if (!enabled && (nativePlaybackSelected() || m_native->pendingNative))
        requestNativeFallback(QStringLiteral("Native engine disabled; returning to mpv"));
    else if (enabled && hasMedia() && !m_directHdrActive && !nativeTransitionPending()) {
        auto request = m_session.request();
        request.resumeSec = std::max(0.0, m_position);
        tryNativePlayback(request, m_paused);
    }
    if (m_viewportItem) m_viewportItem->requestFrameUpdate();
    emit nativeVideoEngineChanged();
    emit backendChanged();
}

void MpvPlayerController::restoreNativeVideoEnginePreference(bool enabled) {
    if (!m_native) return;
    if (m_native->cliOverride) return;
    setNativeVideoEngineEnabled(enabled);
}

void MpvPlayerController::setNativeVideoEngineEnabled(bool enabled) {
    if (!m_native) return;
    m_native->cliOverride = false;
    if (m_native->requested == enabled) return;
    m_native->requested = enabled;
    if (enabled && m_native->selected) m_native->mpvContextReady = false;
    m_native->bridge->setProbeEnabled(enabled && LUMA_HAS_NATIVE_PLACEBO);
    ensureNativeProbeSurface();
    if (!enabled && (nativePlaybackSelected() || m_native->pendingNative))
        requestNativeFallback(QStringLiteral("Native engine disabled; returning to mpv"));
    else if (enabled && hasMedia() && !m_directHdrActive && !nativeTransitionPending()) {
        auto request = m_session.request();
        request.resumeSec = std::max(0.0, m_position);
        tryNativePlayback(request, m_paused);
    }
    if (m_viewportItem) m_viewportItem->requestFrameUpdate();
    emit nativeVideoEngineChanged();
    emit backendChanged();
}

QString MpvPlayerController::nativeCompatibilityReason(const PlaybackSession::Request &request) const {
    if (!LUMA_HAS_NATIVE_PLACEBO) return QStringLiteral("Experimental native FFmpeg/libplacebo engine is frozen and not compiled in this build; using mpv");
    if (request.audioOnly || request.liveStream) return QStringLiteral("Native experiment supports finite video media; using mpv for audio-only/live input");
    const QUrl url(request.target);
    if (!url.scheme().isEmpty() && url.scheme() != QLatin1String("file") && !request.confinedProxy)
        return QStringLiteral("Native remote input requires an authenticated hub-confined proxy");
    if (!request.httpHeaders.isEmpty()) return QStringLiteral("Native header-bearing input requires hub proxy confinement");
    if (request.confinedProxy && m_activeProxyToken.isEmpty()) return QStringLiteral("Native hub proxy lease is not active");
    if (!qFuzzyCompare(m_speed, 1.0) || m_interpolationMode != QLatin1String("off"))
        return QStringLiteral("Native speed/interpolation is unsupported; using mpv");
    if ((m_toneMode != QLatin1String("standard") && m_toneMode != QLatin1String("detail")) || m_enhanceEnabled
        || m_hdrAnalysisMode > 0 || m_abSplitEnabled || m_hdrSaturation > 0)
        return QStringLiteral("Native enhancement overlays or tone detail controls require mpv");
    if (m_preferredAudioLang != QLatin1String("ja,jpn,zh,chi,en,eng")
        || m_preferredSubLang != QLatin1String("zh,chi,chs,cht,zho,en,eng"))
        return QStringLiteral("Native stream selection does not yet implement preferred-language ordering; using mpv");
    if (m_replayGainMode != QLatin1String("no") || m_audioDelay != 0.0 || m_subDelay != 0.0
        || m_secondarySubtitleTrack > 0)
        return QStringLiteral("Native replay gain, timing offsets or secondary subtitles require mpv");
    if (m_pipewire && (m_pipewire->sessionMode() != QLatin1String("standard-pcm") || m_pipewire->passthroughEnabled()
        || m_pipewire->camillaDspEnabled() || !m_pipewire->buildMpvAudioFilter().isEmpty()
        || !m_pipewire->buildMpvResamplerOption().isEmpty()))
        return QStringLiteral("Native ordinary PCM does not implement DSP, exclusive/bit-perfect, passthrough or advanced resampling; using mpv");
    if (m_activeAudioDevice != QLatin1String("auto") && !m_activeAudioDevice.startsWith(QLatin1String("pipewire/"))
        && (m_activeAudioDevice.startsWith(QLatin1String("alsa/")) || m_activeAudioDevice.startsWith(QLatin1String("pulse/"))))
        return QStringLiteral("Native PCM requires a PipeWire target; using mpv for this device");
    if (m_deinterlace || m_brightness || m_contrast || m_saturation || m_hue || m_gammaAdjust
        || m_videoRotate || m_videoZoom != 0.0 || m_aspectMode != QLatin1String("auto"))
        return QStringLiteral("Native video transforms/filters require mpv");
    if (m_hdrSubtitleDim && m_mediaInfo.value(QStringLiteral("isHdr")).toBool() && m_activeSubtitleTrack > 0)
        return QStringLiteral("Native renderer does not yet apply HDR subtitle luminance controls; using mpv");
    if (m_activeSubtitleTrack > 0) {
        if (m_subScale != 1.0 || m_subPos != 96 || m_secondarySubPos != QLatin1String("top"))
            return QStringLiteral("Native subtitle scale, position or secondary subtitles are unsupported; using mpv");
        if (m_subFont != QLatin1String("Noto Sans CJK SC") || m_subColor != QLatin1String("#FFFFFF")
            || m_subBorderSize != 2.2 || m_subBgOpacity != 0.0 || !m_subAssPreserve)
            return QStringLiteral("Native subtitle style overrides are unsupported; using mpv");
    }
    if ((m_displayColorMode != QLatin1String("auto") && m_displayColorMode != QLatin1String("icc"))
        || m_sdrToHdrEnabled || m_sdrEscapeOverride
        || (m_displayPrimaries != QLatin1String("auto") && m_displayPrimaries != QLatin1String("bt.709"))
        || (m_displayTrc != QLatin1String("auto") && m_displayTrc != QLatin1String("bt.1886"))
        || m_sourcePrimariesOverride != QLatin1String("auto") || m_filmGamutMode != QLatin1String("reference"))
        return QStringLiteral("Native output is 100-nit Rec.709/BT.1886 SDR; requested HDR/display/source override requires mpv");
    return {};
}

bool MpvPlayerController::tryNativePlayback(const PlaybackSession::Request &request, bool paused) {
    if (!nativeVideoEngineEnabled()) return false;
    m_native->pauseAfterFallbackSeek = false;
    m_native->pauseAfterFallbackSeekGeneration = 0;
    const QString reason = nativeCompatibilityReason(request);
    const auto capability = m_native->bridge->surfaceCapability();
    if (!reason.isEmpty() || (capability.probed && !capability.available)) {
        m_native->fallbackReason = reason.isEmpty() ? capability.reason : reason;
        emit nativeVideoEngineChanged();
        return false;
    }
    m_native->generation = m_session.generation();
    m_native->mpvContextReady = true;
    m_native->pendingNative = request;
    m_native->pendingMpv.reset();
    m_native->desiredPaused = paused;
    m_native->fallbackRetryUsed = false;
    m_native->fallbackReason.clear();
    m_native->activeFallbackEntry = -1;
    m_native->restoringFallbackTracks = false;
    m_native->suppressMpv = true;
    m_paused = paused;
    m_native->deadline.start();
    if (!m_native->stopReply) {
        m_native->stopReply = ++m_native->nextReply;
        const char *command[] = {"stop", nullptr};
        if (!m_mpv || mpv_command_async(m_mpv, m_native->stopReply, command) < 0) {
            m_native->stopReply = 0;
            requestNativeFallback(QStringLiteral("Cannot stop dormant mpv before native playback"));
        }
    }
    if (m_viewportItem) m_viewportItem->requestFrameUpdate();
    emit nativeVideoEngineChanged();
    emit mediaStateChanged();
    emit playbackStateChanged();
    return true;
}

void MpvPlayerController::cancelNativePlayback() {
    if (!m_native) return;
    const bool selected = nativePlaybackSelected();
#if LUMA_HAS_NATIVE_PLACEBO
    if (m_native->engine) {
        m_native->engine->stop();
        m_native->lastEngineDiagnostics = m_native->engine->diagnostics();
    }
#endif
    m_native->selected = false;
    m_native->pendingNative.reset();
    m_native->pendingMpv.reset();
    m_native->actions.clear();
    m_native->startingMpv = false;
    m_native->restoringFallbackTracks = false;
    m_native->desiredPaused = false;
    m_native->pauseAfterFallbackSeek = false;
    m_native->pauseAfterFallbackSeekGeneration = 0;
    m_native->startSeen = false;
    m_native->activeFallbackEntry = -1;
    m_native->fallbackReason.clear();
    m_native->deadline.stop();
    if (selected) m_native->suppressMpv = true;
    if (m_viewportItem) m_viewportItem->requestFrameUpdate();
    emit nativeVideoEngineChanged();
}

void MpvPlayerController::requestNativeFallback(const QString &reason) {
    if (!nativePlaybackSelected() && !m_native->pendingNative) return;
    auto request = m_native->pendingNative ? *m_native->pendingNative : m_session.request();
#if LUMA_HAS_NATIVE_PLACEBO
    if (nativePlaybackSelected() && m_native->engine) {
        request.resumeSec = std::max(0.0, m_native->engine->position());
        m_native->engine->stop();
        m_native->lastEngineDiagnostics = m_native->engine->diagnostics();
    }
#endif
    const auto nativeStreamForId = [](const QVariantList &tracks, int publicId) {
        if (publicId == 0) return -1;
        if (publicId < 0 || publicId > tracks.size()) return -2;
        return tracks[publicId - 1].toMap().value(QStringLiteral("nativeStreamIndex")).toInt();
    };
    m_native->fallbackAudio = -2;
    m_native->fallbackSubtitle = -2;
    if (m_mediaInfo.contains(QStringLiteral("nativeCpuDecode"))) {
        const int selectedAudio = m_native->pendingAudioSelection == -2
            ? m_activeAudioTrack : m_native->pendingAudioSelection;
        const int selectedSubtitle = m_native->pendingSubtitleSelection == -2
            ? m_activeSubtitleTrack : m_native->pendingSubtitleSelection;
        m_native->fallbackAudio = nativeStreamForId(m_audioTracks, selectedAudio);
        m_native->fallbackSubtitle = nativeStreamForId(m_subtitleTracks, selectedSubtitle);
    }
    m_native->pendingAudioSelection = -2;
    m_native->pendingSubtitleSelection = -2;
    m_native->selected = false;
    m_native->mpvContextReady = false;
    m_native->pendingNative.reset();
    m_native->pendingMpv = request;
    m_native->generation = m_session.generation();
    m_native->activeFallbackEntry = -1;
    m_native->restoringFallbackTracks = false;
    m_native->pauseAfterFallbackSeek = false;
    m_native->pauseAfterFallbackSeekGeneration = 0;
    m_native->suppressMpv = true;
    if (m_native->fallbackReason.isEmpty()) m_native->fallbackReason = reason.left(512);
    m_native->fallbackPosition = request.resumeSec;
    resetPositionState(request.resumeSec, /*emitSignals=*/false);
    m_paused = m_native->desiredPaused;
    m_hasVideoFrame = false;
    m_firstFrameEmittedForLoad = false;
    m_session.setPhase(PlaybackSession::Phase::Loading);
    m_native->deadline.start();
    if (m_viewportItem) m_viewportItem->requestFrameUpdate();
    emit videoFrameChanged();
    emit nativeVideoEngineChanged();
    emit backendChanged();
    continueNativeTransition();
}

bool MpvPlayerController::deferNativeUnsupported(const QString &key, std::function<void()> action) {
    if (!nativePlaybackSelected() && !nativeTransitionPending()) return false;
    auto &actions = m_native->actions;
    actions.removeIf([&key](const NativePlaybackState::Action &pending) { return pending.key == key; });
    if (actions.size() >= 128) {
        m_lastError = QStringLiteral("Native fallback action limit exceeded");
        emit errorOccurred(m_lastError);
        return true;
    }
    actions.append({key, std::move(action)});
    requestNativeFallback(QStringLiteral("Native engine does not support %1; falling back to mpv").arg(key));
    return true;
}

void MpvPlayerController::continueNativeTransition() {
    if (m_native->generation != m_session.generation() || m_native->stopReply) return;
    if (m_native->pendingNative) {
        const auto capability = m_native->bridge->surfaceCapability();
        if (!capability.probed) return;
        if (!nativeVideoEngineEnabled() || !capability.available) {
            requestNativeFallback(capability.reason);
            return;
        }
        const QString incompatibility = nativeCompatibilityReason(*m_native->pendingNative);
        if (!incompatibility.isEmpty()) {
            requestNativeFallback(incompatibility);
            return;
        }
        startNativePlayback(*m_native->pendingNative);
    } else if (m_native->pendingMpv && (m_renderContextReady || m_native->pendingMpv->audioOnly)) {
        if (!m_native->pendingMpv->audioOnly && !m_native->mpvContextReady) {
            if (m_viewportItem) m_viewportItem->requestMpvContextConfirmation();
            return;
        }
        const auto request = *m_native->pendingMpv;
        m_native->pendingMpv.reset();
        m_native->startingMpv = true;
        m_native->startSeen = false;
        m_native->playlistEntry = -1;
        m_native->loadReply = ++m_native->nextReply;
        m_native->deadline.start();
        loadMediaDirectToMpv(request, true, m_native->desiredPaused);
        emit nativeVideoEngineChanged();
    }
}

bool MpvPlayerController::filterNativeMpvEvent(const mpv_event &event) {
    if (event.event_id == MPV_EVENT_COMMAND_REPLY && event.reply_userdata >= (uint64_t{1} << 62)) {
        if (event.reply_userdata == m_native->stopReply) {
            m_native->stopReply = 0;
            if (event.error < 0 && m_native->pendingNative) requestNativeFallback(QStringLiteral("Dormant mpv stop command failed"));
            else continueNativeTransition();
        } else if (event.reply_userdata == m_native->loadReply && event.error < 0) {
            const QString reason = QStringLiteral("mpv fallback load command failed (%1)").arg(event.error);
            stop();
            m_lastError = reason;
            emit errorOccurred(reason);
        }
        return true;
    }
    if ((event.event_id == MPV_EVENT_GET_PROPERTY_REPLY
         || event.event_id == MPV_EVENT_SET_PROPERTY_REPLY)
        && event.reply_userdata < (uint64_t{1} << 62)) {
        return false;
    }
    if (!m_native->suppressMpv) return false;
    if (!m_native->startingMpv) {
        if (m_native->activeFallbackEntry <= 0) return true;
        if (event.event_id == MPV_EVENT_END_FILE) {
            const auto *ended = static_cast<const mpv_event_end_file *>(event.data);
            if (!ended || ended->playlist_entry_id != m_native->activeFallbackEntry) return true;
            m_native->suppressMpv = false;
            m_native->startSeen = false;
            m_native->playlistEntry = -1;
            m_native->activeFallbackEntry = -1;
            return false;
        }
        if (event.event_id == MPV_EVENT_START_FILE) {
            const auto *started = static_cast<const mpv_event_start_file *>(event.data);
            return !started || started->playlist_entry_id != m_native->activeFallbackEntry;
        }
        if (event.event_id == MPV_EVENT_FILE_LOADED) return true;
        return false;
    }
    if (m_native->startingMpv && event.event_id == MPV_EVENT_START_FILE) {
        const auto *started = static_cast<const mpv_event_start_file *>(event.data);
        m_native->startSeen = started != nullptr;
        if (started) m_native->playlistEntry = started->playlist_entry_id;
        return true;
    }
    if (m_native->startingMpv && event.event_id == MPV_EVENT_FILE_LOADED) return !m_native->startSeen;
    if (event.event_id == MPV_EVENT_END_FILE) {
        const auto *ended = static_cast<const mpv_event_end_file *>(event.data);
        if (!m_native->startSeen || !ended || ended->playlist_entry_id != m_native->playlistEntry) return true;
        if (m_native->startingMpv) {
            if (m_native->fallbackRetryUsed) {
                m_native->deadline.stop();
                m_native->startingMpv = false;
                m_native->actions.clear();
                m_native->suppressMpv = false;
                return false;
            }
            m_native->fallbackRetryUsed = true;
            m_native->startingMpv = false;
            m_native->startSeen = false;
            m_native->playlistEntry = -1;
            m_native->loadReply = 0;
            QTimer::singleShot(0, this, [this] {
                if (m_native && m_native->suppressMpv && !m_native->startingMpv) {
                    auto request = m_session.request();
                    request.resumeSec = m_native->fallbackPosition;
                    m_native->pendingMpv = std::move(request);
                    continueNativeTransition();
                }
            });
            return true;
        }
        return false;
    }
    return m_native->startingMpv;
}

void MpvPlayerController::nativeFallbackFileLoaded() {
    if (!m_native->startingMpv) return;
    m_native->deadline.stop();
    m_native->startingMpv = false;
    // Isolate only stale pre-fallback START_FILE/END_FILE entries queued behind
    // this FILE_LOADED in the current drain pass; events matching
    // activeFallbackEntry (including PLAYBACK_RESTART and real fast EOF/error)
    // are never suppressed.
    m_native->activeFallbackEntry = m_native->playlistEntry;
    m_native->suppressMpv = (m_native->activeFallbackEntry > 0);
    m_native->loadReply = 0;
    int mute = m_muted ? 1 : 0;
    mpv_set_property_async(m_mpv, 0, "mute", MPV_FORMAT_FLAG, &mute);
    mpv_set_property_async(m_mpv, 0, "volume", MPV_FORMAT_DOUBLE, &m_volume);
    const auto generation = m_session.generation();
    const int fallbackAudio = m_native->fallbackAudio;
    const int fallbackSubtitle = m_native->fallbackSubtitle;
    m_native->fallbackAudio = -2;
    m_native->fallbackSubtitle = -2;

    auto finishFallback = [this, generation, fallbackAudio, fallbackSubtitle]() {
        if (!m_mpv || !m_native || generation != m_session.generation() || m_native->selected) return;
        m_native->restoringFallbackTracks = false;
        if (fallbackAudio != -2) {
            const int trackId = mpvTrackIdForNativeStream(m_audioTracks, fallbackAudio);
            const QByteArray id = trackId > 0 ? QByteArray::number(trackId) : QByteArray("no");
            m_activeAudioTrack = std::max(0, trackId);
            mpvSetStringAsync("aid", id);
        }
        if (fallbackSubtitle != -2) {
            const int trackId = mpvTrackIdForNativeStream(m_subtitleTracks, fallbackSubtitle);
            const QByteArray id = trackId > 0 ? QByteArray::number(trackId) : QByteArray("no");
            m_activeSubtitleTrack = std::max(0, trackId);
            mpvSetStringAsync("sid", id);
        }
        if (fallbackAudio != -2 || fallbackSubtitle != -2) {
            emit tracksChanged();
        }
        if (m_native->desiredPaused) {
            m_native->pauseAfterFallbackSeek = true;
            m_native->pauseAfterFallbackSeekGeneration = generation;
            const QByteArray start = QByteArray::number(m_native->fallbackPosition, 'f', 6);
            const char *seek[] = {"seek", start.constData(), "absolute+exact", nullptr};
            mpv_command_async(m_mpv, 0, seek);
        }
        m_seekPending = false;
        emit seekPendingChanged();
        auto actions = std::move(m_native->actions);
        m_native->actions.clear();
        for (auto &action : actions) {
            if (generation != m_session.generation()) break;
            action.execute();
        }
        QTimer::singleShot(0, this, [this, generation] {
            if (!m_native || generation != m_session.generation() || m_native->selected
                || m_native->pendingMpv || m_native->startingMpv
                || m_native->restoringFallbackTracks) return;
            m_native->suppressMpv = false;
            m_native->startSeen = false;
            m_native->playlistEntry = -1;
            m_native->activeFallbackEntry = -1;
            emit nativeVideoEngineChanged();
            emit backendChanged();
            // Reconcile eof-reached asynchronously in case keep-open=yes parked at EOF
            // while startingMpv filtered property-change notifications.
            mpvGetAsync("eof-reached", MPV_FORMAT_FLAG,
                        [this, generation](int err, const QVariant &val) {
                            if (err < 0 || !val.toBool() || !m_mpv || !m_native
                                || generation != m_session.generation() || m_native->selected
                                || !hasMedia() || m_preQueuedTransitionPending || m_eofReached) {
                                return;
                            }
                            m_eofReached = true;
                            syncTimers();
                            emit playbackStateChanged();
                            if (!m_eofReported) {
                                m_eofReported = true;
                                emit playbackFinished(m_currentPath, m_duration, m_duration, m_currentSourceId);
                            }
                            handleEndOfFileQueuePolicy();
                        });
        });
        emit nativeVideoEngineChanged();
        emit backendChanged();
    };

    const bool needsTrackList = (fallbackAudio != -2 && m_audioTracks.isEmpty())
                             || (fallbackSubtitle != -2 && m_subtitleTracks.isEmpty());
    if (needsTrackList) {
        m_native->restoringFallbackTracks = true;
        emit nativeVideoEngineChanged();
        mpvGetAsync("track-list", MPV_FORMAT_NODE,
                    [this, generation, finishFallback](int err, const QVariant &val) {
                        if (!m_mpv || !m_native || generation != m_session.generation()
                            || m_native->selected) return;
                        if (err >= 0) {
                            const QVariantList tracks = val.toList();
                            if (!tracks.isEmpty()) {
                                m_rawTrackList = tracks;
                                rebuildTracksFromCache();
                            }
                        }
                        finishFallback();
                    });
    } else {
        finishFallback();
    }
}

void MpvPlayerController::startNativePlayback(PlaybackSession::Request request) {
#if LUMA_HAS_NATIVE_PLACEBO
    m_native->pendingNative.reset();
    m_native->deadline.stop();
    if (!m_native->engine) {
        m_native->engine = std::make_unique<NativeVideoEngine>(m_native->bridge);
        connect(m_native->engine.get(), &NativeVideoEngine::mediaOpened, this, &MpvPlayerController::refreshNativeMetadata);
        connect(m_native->engine.get(), &NativeVideoEngine::tracksChanged, this, &MpvPlayerController::refreshNativeMetadata);
        connect(m_native->engine.get(), &NativeVideoEngine::positionChanged, this, [this](double position) {
            if (!nativePlaybackSelected()) return;
            applyPositionUpdate(position, /*forceEmitPosition=*/false, /*forceEmitSeconds=*/false);
            updateCurrentLyricIndex();
        });
        connect(m_native->engine.get(), &NativeVideoEngine::pausedChanged, this, [this](bool paused) {
            if (!nativePlaybackSelected()) return;
            m_paused = m_native->desiredPaused = paused;
            if (paused) {
                flushPositionSignals(/*forceEmitPosition=*/true, /*forceEmitSeconds=*/false);
            }
            syncTimers();
            emit playbackStateChanged();
        });
        connect(m_native->engine.get(), &NativeVideoEngine::seekCompleted, this, [this](double position) {
            if (!nativePlaybackSelected()) return;
            m_seekPending = false;
            m_seekTarget = -1.0;
            m_seekPendingGuardTimer->stop();
            emit seekPendingChanged();
            applyPositionUpdate(position, /*forceEmitPosition=*/true, /*forceEmitSeconds=*/true);
        });
        connect(m_native->engine.get(), &NativeVideoEngine::frameRequested, this, [this] {
            if (nativePlaybackSelected() && m_viewportItem) m_viewportItem->requestFrameUpdate();
        });
        connect(m_native->engine.get(), &NativeVideoEngine::presentationChanged, this, [this] {
            if (!nativePlaybackSelected()) return;
            if (!m_hasVideoFrame) { m_hasVideoFrame = true; emit videoFrameChanged(); }
            if (!m_firstFrameEmittedForLoad) {
                m_firstFrameEmittedForLoad = true;
                refreshNativeMetadata();
                emit firstFrameRendered();
                emit nativeVideoEngineChanged();
                emit backendChanged();
            }
        });
        connect(m_native->engine.get(), &NativeVideoEngine::failure, this, [this](const QString &reason) {
            if (nativePlaybackSelected()) requestNativeFallback(reason);
        });
        connect(m_native->engine.get(), &NativeVideoEngine::finished, this, [this] {
            if (!nativePlaybackSelected()) return;
            m_eofReached = true;
            m_session.setPhase(PlaybackSession::Phase::Ended);
            flushPositionSignals(/*forceEmitPosition=*/true, /*forceEmitSeconds=*/false);
            syncTimers();
            emit playbackStateChanged();
            if (!m_eofReported) {
                m_eofReported = true;
                emit playbackFinished(m_currentPath, m_position, m_duration, m_currentSourceId);
            }
            if (!nativePlaybackSelected()) return;
            handleEndOfFileQueuePolicy();
        });
    }
    m_native->selected = true;
    m_session.request() = request;
    m_session.setEmbeddedLoadedForCurrent(true);
    m_session.setPhase(PlaybackSession::Phase::Loading);
    resetPositionState(request.resumeSec, /*emitSignals=*/false);
    m_eofReached = m_eofReported = m_firstFrameEmittedForLoad = false;
    m_presentedFrames.store(0, std::memory_order_relaxed);
    m_framePacer.reset();
    if (m_timingBuf) m_timingBuf->reset();
    m_native->engine->setVulkanContext(m_native->vulkan);
    m_native->engine->setVolume(m_volume);
    m_native->engine->setMuted(m_muted);
    m_native->engine->setAudioTarget(m_activeAudioDevice.startsWith(QLatin1String("pipewire/"))
        ? m_activeAudioDevice.mid(9) : m_activeAudioDevice);
    m_native->engine->applyHwdecOption(m_hwdecEnabled ? QStringLiteral("auto") : QStringLiteral("no"));
    applyNativeRenderSettings();
    if (!nativePlaybackSelected()) return;
    MediaOpenRequest nativeRequest;
    nativeRequest.targetUri = request.target;
    nativeRequest.displayTitle = request.title;
    nativeRequest.startPositionSec = request.resumeSec;
    nativeRequest.httpHeaders = request.httpHeaders;
    nativeRequest.liveStream = request.liveStream;
    nativeRequest.muted = m_muted;
    nativeRequest.confinedProxy = request.confinedProxy;
    const bool requestedPause = m_native->desiredPaused;
    if (!m_native->engine->openMedia(nativeRequest)) {
        requestNativeFallback(m_native->engine->error());
        return;
    }
    m_native->desiredPaused = requestedPause;
    if (requestedPause) m_native->engine->setPaused(true);
    emit backendChanged();
    emit nativeVideoEngineChanged();
#else
    Q_UNUSED(request);
#endif
}

void MpvPlayerController::refreshNativeMetadata() {
#if LUMA_HAS_NATIVE_PLACEBO
    if (!nativePlaybackSelected() || !m_native->engine) return;
    const auto &info = m_native->engine->mediaInfo();
    const auto playback = m_native->engine->diagnostics();
    const auto videoDecoder = playback.value(QStringLiteral("videoDecoder")).toMap();
    const QString decodeMode = videoDecoder.value(QStringLiteral("mode"), QStringLiteral("software")).toString();
    const bool zeroCopy = playback.value(QStringLiteral("zeroCopy")).toBool();
    const bool vulkanActive = (decodeMode == QLatin1String("vulkan_video")) && zeroCopy;
    const bool vaapiActive = (decodeMode == QLatin1String("vaapi_dmabuf")) && zeroCopy;
    const bool hwActive = vulkanActive || vaapiActive;
    const QString fallbackReason = videoDecoder.value(QStringLiteral("fallbackReason")).toString();
    m_mediaInfo = info.mediaInfo;
    m_mediaInfo.insert(QStringLiteral("nativeCpuDecode"), !hwActive);
    m_mediaInfo.insert(QStringLiteral("hwdec"), vulkanActive ? QStringLiteral("vulkan") : (vaapiActive ? QStringLiteral("vaapi") : QStringLiteral("no")));
    m_mediaInfo.insert(QStringLiteral("hwdecMode"), decodeMode);
    m_mediaInfo.insert(QStringLiteral("hwdecZeroCopy"), zeroCopy);
    m_mediaInfo.insert(QStringLiteral("hwdecLabel"),
        vulkanActive ? QStringLiteral("Vulkan Video zero-copy (native)")
                     : (vaapiActive ? QStringLiteral("VA-API DMA-BUF zero-copy (native)")
                                    : QStringLiteral("FFmpeg CPU (native experiment)")));
    const QString decoderPixelFormat = videoDecoder.value(QStringLiteral("pixelFormat")).toString();
    if (!decoderPixelFormat.isEmpty()) {
        m_mediaInfo.insert(QStringLiteral("decoderPixelFormat"), decoderPixelFormat);
    }
    m_mediaInfo.insert(QStringLiteral("nativeOutputColorSpace"), QStringLiteral("rec709_bt1886_100nits_sdr"));
    m_mediaInfo.insert(QStringLiteral("physicalHdrActive"), false);
    m_duration = info.duration;
    const auto publicTracks = [](const QVariantList &tracks) {
        QVariantList result;
        for (const auto &track : tracks) {
            auto entry = track.toMap();
            entry.insert(QStringLiteral("nativeStreamIndex"), entry.value(QStringLiteral("id")));
            entry.insert(QStringLiteral("id"), result.size() + 1);
            result.append(entry);
        }
        return result;
    };
    m_audioTracks = publicTracks(info.audioTracks);
    m_subtitleTracks = publicTracks(info.subtitleTracks);
    m_chapters = info.chapters;
    const auto publicIdentifier = [](const QVariantList &tracks, int streamIndex) {
        for (const auto &track : tracks) {
            const auto entry = track.toMap();
            if (entry.value(QStringLiteral("nativeStreamIndex")).toInt() == streamIndex) return entry.value(QStringLiteral("id")).toInt();
        }
        return 0;
    };
    m_activeAudioTrack = publicIdentifier(m_audioTracks, info.audioTrack);
    m_activeSubtitleTrack = publicIdentifier(m_subtitleTracks, info.subtitleTrack);
    m_secondarySubtitleTrack = 0;
    m_hdrFormatTag = info.video.hdrFormat;
    m_isAudioOnly = false;
    m_hwdecActive = vulkanActive ? QStringLiteral("vulkan") : (vaapiActive ? QStringLiteral("vaapi") : QStringLiteral("no"));
    m_hwdecReason = vulkanActive
        ? QStringLiteral("Native Vulkan Video zero-copy hardware decoding")
        : (vaapiActive
            ? QStringLiteral("Native VA-API DMA-BUF zero-copy hardware decoding")
            : (!fallbackReason.isEmpty() ? fallbackReason
                                         : QStringLiteral("Native engine using FFmpeg CPU decoding")));
    m_session.setPhase(m_paused ? PlaybackSession::Phase::Paused : PlaybackSession::Phase::Playing);
    applyColorManagement();
    syncTimers();
    emit mediaStateChanged();
    emit mediaInfoChanged();
    emit tracksChanged();
    emit nativeVideoEngineChanged();
#endif
}

int MpvPlayerController::mpvTrackIdForNativeStream(const QVariantList &tracks, int streamIndex) const {
    for (const QVariant &track : tracks) {
        const QVariantMap entry = track.toMap();
        if (entry.value(QStringLiteral("nativeStreamIndex")).toInt() == streamIndex
            || entry.value(QStringLiteral("ff-index")).toInt() == streamIndex)
            return entry.value(QStringLiteral("id")).toInt();
    }
    return 0;
}

void MpvPlayerController::applyNativeRenderSettings() {
#if LUMA_HAS_NATIVE_PLACEBO
    if (!nativePlaybackSelected() || !m_native->engine) return;
    NativeRenderSettings settings;
    settings.toneMapping = m_toneMapping == QLatin1String("bt.2390")
        ? QStringLiteral("bt2390")
        : (m_toneMapping == QLatin1String("bt.2446a") ? QStringLiteral("bt2446a") : m_toneMapping);
    settings.gamutMapping = m_gamutMode;
    settings.contrastRecovery = (m_toneMode == QLatin1String("detail")) ? 0.3f : 0.0f;
    settings.peakDetection = (settings.toneMapping != QLatin1String("clip"));
    settings.mapDovi = true;
    settings.ditherMethod = QStringLiteral("fruit");
    settings.ditherDepth = 8;
    const bool dp4a = (m_native->vulkan && m_native->vulkan->dp4aSupported())
        || (m_vulkan && m_vulkan->dp4aSupported());
    ShaderChainRequest sreq;
    sreq.preset = m_shaderPreset;
    sreq.customShaderNames = m_activeCustomShaders;
    sreq.customShadersDir = customShadersDir();
    sreq.searchDirs = ShaderChainManager::defaultSearchDirs(QCoreApplication::applicationDirPath());
    sreq.rendererSupportsDp4a = dp4a;
    sreq.highVramHeadroom = (!m_vulkan || !m_vulkan->initialized() || m_vulkan->heavyAiAllowed());
    const ResolvedShaderChain resolvedChain = ShaderChainManager::resolve(sreq);
    settings.deband = resolvedChain.deband;
    if (m_native->shaderOverride) {
        settings.shaderPaths = *m_native->shaderOverride;
        settings.linearDownscaling = m_native->overrideLinearDownscaling;
    } else {
        settings.shaderPaths = resolvedChain.shaderPaths;
        settings.linearDownscaling = resolvedChain.linearDownscaling;
    }
    if (!m_customIccPath.isEmpty() && !QFileInfo::exists(m_customIccPath)) {
        requestNativeFallback(QStringLiteral("Native display ICC profile file not found"));
        return;
    }
    m_lastColorDecision = computeColorDecision(false);
    if (!m_lastColorDecision.iccProfilePath.isEmpty()) {
        constexpr qint64 kMaxIccBytes = 8 * 1024 * 1024;
        QFile profile(m_lastColorDecision.iccProfilePath);
        if (!profile.open(QIODevice::ReadOnly) || profile.size() > kMaxIccBytes) {
            requestNativeFallback(QStringLiteral("Native display ICC read/budget validation failed"));
            return;
        }
        const QByteArray iccBytes = profile.read(kMaxIccBytes + 1);
        if (iccBytes.size() > kMaxIccBytes) {
            requestNativeFallback(QStringLiteral("Native display ICC read/budget validation failed"));
            return;
        }
        settings.iccProfile = iccBytes;
    }
    m_native->engine->setRenderSettings(std::move(settings));
#endif
}

}
