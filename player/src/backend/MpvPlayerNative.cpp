#include "MpvPlayerController.hpp"
#include "MpvPlayerNative.hpp"
#if LUMA_HAS_NATIVE_PLACEBO
#include "video/native/NativeVideoEngine.hpp"
#include "video/native/NativeVulkanContext.hpp"
#endif

#include <QFile>
#include <QRandomGenerator>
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
    return m_native && (m_native->pendingNative || m_native->pendingMpv || m_native->startingMpv);
}
bool MpvPlayerController::nativeVideoEngineActive() const {
    return nativePlaybackSelected() && m_native->bridge->renderReady();
}
QString MpvPlayerController::nativeVideoEngineReason() const {
    if (!nativeVideoEngineEnabled()) return QStringLiteral("Experimental native engine is disabled");
    if (!LUMA_HAS_NATIVE_PLACEBO) return QStringLiteral("Native FFmpeg/libplacebo dependencies were not available at build time");
    if (!m_native->fallbackReason.isEmpty()) return m_native->fallbackReason;
    return m_native->bridge->surfaceCapability().reason;
}
QVariantMap MpvPlayerController::nativeVideoEngineDiagnostics() const {
    QVariantMap result = m_native->bridge->surfaceCapability().diagnostics();
    result.insert(QStringLiteral("compiled"), bool(LUMA_HAS_NATIVE_PLACEBO));
    result.insert(QStringLiteral("requested"), nativeVideoEngineEnabled());
    result.insert(QStringLiteral("selected"), nativePlaybackSelected());
    result.insert(QStringLiteral("active"), nativeVideoEngineActive());
    result.insert(QStringLiteral("transitionPending"), nativeTransitionPending());
    result.insert(QStringLiteral("stopAcknowledgementPending"), m_native->stopReply != 0);
    result.insert(QStringLiteral("deferredActionCount"), m_native->actions.size());
    result.insert(QStringLiteral("fallbackReason"), m_native->fallbackReason);
    result.insert(QStringLiteral("reason"), nativeVideoEngineReason());
#if LUMA_HAS_NATIVE_PLACEBO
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
    m_native->probeSurface = surface;
}

void MpvPlayerController::setNativeVideoEngineEnabled(bool enabled) {
    if (m_native->requested == enabled) return;
    m_native->requested = enabled;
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
    if (!LUMA_HAS_NATIVE_PLACEBO) return QStringLiteral("Native FFmpeg/libplacebo engine was not compiled");
    if (request.audioOnly || request.liveStream) return QStringLiteral("Native experiment supports finite video media; using mpv for audio-only/live input");
    const QUrl url(request.target);
    if (!url.scheme().isEmpty() && url.scheme() != QLatin1String("file") && !request.confinedProxy)
        return QStringLiteral("Native remote input requires an authenticated hub-confined proxy");
    if (!request.httpHeaders.isEmpty()) return QStringLiteral("Native header-bearing input requires hub proxy confinement");
    if (request.confinedProxy && m_activeProxyToken.isEmpty()) return QStringLiteral("Native hub proxy lease is not active");
    if (!qFuzzyCompare(m_speed, 1.0) || m_interpolationMode != QLatin1String("off") || m_toneMode != QLatin1String("standard"))
        return QStringLiteral("Native speed/interpolation is unsupported; using mpv");
    if (m_replayGainMode != QLatin1String("no") || m_audioDelay != 0.0 || m_subDelay != 0.0 || m_secondarySubtitleTrack > 0)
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
    if (m_sdrToHdrEnabled || (m_displayPrimaries != QLatin1String("auto") && m_displayPrimaries != QLatin1String("bt.709"))
        || (m_displayTrc != QLatin1String("auto") && m_displayTrc != QLatin1String("bt.1886"))
        || m_sourcePrimariesOverride != QLatin1String("auto") || m_filmGamutMode != QLatin1String("reference"))
        return QStringLiteral("Native output is Rec.709/BT.1886 SDR; requested HDR/gamut override requires mpv");
    return {};
}

bool MpvPlayerController::tryNativePlayback(const PlaybackSession::Request &request, bool paused) {
    if (!nativeVideoEngineEnabled()) return false;
    const QString reason = nativeCompatibilityReason(request);
    const auto capability = m_native->bridge->surfaceCapability();
    if (!reason.isEmpty() || (capability.probed && !capability.available)) {
        m_native->fallbackReason = reason.isEmpty() ? capability.reason : reason;
        emit nativeVideoEngineChanged();
        return false;
    }
    m_native->generation = m_session.generation();
    m_native->pendingNative = request;
    m_native->pendingMpv.reset();
    m_native->desiredPaused = paused;
    m_native->fallbackReason.clear();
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
    m_native->startSeen = false;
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
        if (m_mediaInfo.value(QStringLiteral("nativeCpuDecode")).toBool()) {
            m_native->fallbackAudio = m_activeAudioTrack;
            m_native->fallbackSubtitle = m_activeSubtitleTrack;
        }
        request.resumeSec = std::max(0.0, m_native->engine->position());
        m_native->engine->stop();
        m_native->lastEngineDiagnostics = m_native->engine->diagnostics();
    }
#endif
    m_native->selected = false;
    m_native->pendingNative.reset();
    m_native->pendingMpv = request;
    m_native->generation = m_session.generation();
    m_native->suppressMpv = true;
    if (m_native->fallbackReason.isEmpty()) m_native->fallbackReason = reason.left(512);
    m_position = request.resumeSec;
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
        startNativePlayback(*m_native->pendingNative);
    } else if (m_native->pendingMpv && (m_renderContextReady || m_native->pendingMpv->audioOnly)) {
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
    if (!m_native->suppressMpv) return false;
    if (!m_native->startingMpv) return true;
    if (event.event_id == MPV_EVENT_START_FILE) {
        const auto *started = static_cast<const mpv_event_start_file *>(event.data);
        m_native->startSeen = started != nullptr;
        if (started) m_native->playlistEntry = started->playlist_entry_id;
        return true;
    }
    if (event.event_id == MPV_EVENT_FILE_LOADED && m_native->startSeen) return false;
    if (event.event_id == MPV_EVENT_END_FILE && m_native->startSeen) {
        const auto *ended = static_cast<const mpv_event_end_file *>(event.data);
        if (ended && ended->playlist_entry_id == m_native->playlistEntry) {
            m_native->deadline.stop();
            m_native->startingMpv = false;
            m_native->actions.clear();
            m_native->suppressMpv = false;
            return false;
        }
    }
    return true;
}

void MpvPlayerController::nativeFallbackFileLoaded() {
    if (!m_native->startingMpv) return;
    m_native->deadline.stop();
    m_native->startingMpv = false;
    m_native->suppressMpv = false;
    m_native->loadReply = 0;
    int pause = m_native->desiredPaused ? 1 : 0;
    int mute = m_muted ? 1 : 0;
    mpv_set_property_async(m_mpv, 0, "pause", MPV_FORMAT_FLAG, &pause);
    mpv_set_property_async(m_mpv, 0, "mute", MPV_FORMAT_FLAG, &mute);
    mpv_set_property_async(m_mpv, 0, "volume", MPV_FORMAT_DOUBLE, &m_volume);
    if (m_native->fallbackAudio >= 0) selectAudioTrack(m_native->fallbackAudio);
    if (m_native->fallbackSubtitle >= 0) selectSubtitleTrack(m_native->fallbackSubtitle);
    m_seekPending = false;
    emit seekPendingChanged();
    auto actions = std::move(m_native->actions);
    m_native->actions.clear();
    const auto generation = m_session.generation();
    for (auto &action : actions) {
        if (generation != m_session.generation()) break;
        action.execute();
    }
    emit nativeVideoEngineChanged();
    emit backendChanged();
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
            m_position = position;
            updateCurrentLyricIndex();
            emit positionChanged();
        });
        connect(m_native->engine.get(), &NativeVideoEngine::pausedChanged, this, [this](bool paused) {
            if (!nativePlaybackSelected()) return;
            m_paused = m_native->desiredPaused = paused;
            syncTimers();
            emit playbackStateChanged();
        });
        connect(m_native->engine.get(), &NativeVideoEngine::seekCompleted, this, [this](double position) {
            if (!nativePlaybackSelected()) return;
            m_position = position;
            m_seekPending = false;
            m_seekTarget = -1.0;
            m_seekPendingGuardTimer->stop();
            emit seekPendingChanged();
            emit positionChanged();
        });
        connect(m_native->engine.get(), &NativeVideoEngine::frameRequested, this, [this] {
            if (nativePlaybackSelected() && m_viewportItem) m_viewportItem->requestFrameUpdate();
        });
        connect(m_native->engine.get(), &NativeVideoEngine::presentationChanged, this, [this] {
            if (!nativePlaybackSelected()) return;
            if (!m_hasVideoFrame) { m_hasVideoFrame = true; emit videoFrameChanged(); }
            if (!m_firstFrameEmittedForLoad) {
                m_firstFrameEmittedForLoad = true;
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
            syncTimers();
            emit playbackStateChanged();
            if (!m_eofReported) {
                m_eofReported = true;
                emit playbackFinished(m_currentPath, m_position, m_duration, m_currentSourceId);
            }
            if (!nativePlaybackSelected()) return;
            if (m_endAction == QLatin1String("loop") || m_queueLoopMode == QLatin1String("one")) replayFromStart();
            else if (m_endAction == QLatin1String("close")) emit closePlayerRequested();
            else if (m_autoPlayNext && !m_autoPlaySuppressedForCurrent && !playNextInQueue()) {
                if (m_queueLoopMode == QLatin1String("all") && !m_queuePaths.isEmpty()) playQueueIndex(0);
                else if (m_queueLoopMode == QLatin1String("shuffle") && m_queuePaths.size() > 1) {
                    int next = QRandomGenerator::global()->bounded(static_cast<int>(m_queuePaths.size()));
                    if (next == m_queueIndex) next = (next + 1) % static_cast<int>(m_queuePaths.size());
                    playQueueIndex(next);
                }
            }
        });
    }
    m_native->selected = true;
    m_session.request() = request;
    m_session.setEmbeddedLoadedForCurrent(true);
    m_session.setPhase(PlaybackSession::Phase::Loading);
    m_position = request.resumeSec;
    m_eofReached = m_eofReported = m_firstFrameEmittedForLoad = false;
    m_presentedFrames.store(0, std::memory_order_relaxed);
    m_framePacer.reset();
    if (m_timingBuf) m_timingBuf->reset();
    m_native->engine->setVulkanContext(m_native->vulkan);
    m_native->engine->setVolume(m_volume);
    m_native->engine->setMuted(m_muted);
    m_native->engine->setAudioTarget(m_activeAudioDevice.startsWith(QLatin1String("pipewire/"))
        ? m_activeAudioDevice.mid(9) : m_activeAudioDevice);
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
    m_mediaInfo = info.mediaInfo;
    m_mediaInfo.insert(QStringLiteral("hwdec"), QStringLiteral("no"));
    m_mediaInfo.insert(QStringLiteral("hwdecLabel"), QStringLiteral("FFmpeg CPU (native experiment)"));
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
    m_hwdecActive = QStringLiteral("no");
    m_hwdecReason = QStringLiteral("Experimental native engine uses FFmpeg CPU decoding");
    m_session.setPhase(m_paused ? PlaybackSession::Phase::Paused : PlaybackSession::Phase::Playing);
    applyColorManagement();
    syncTimers();
    emit mediaStateChanged();
    emit mediaInfoChanged();
    emit tracksChanged();
    emit nativeVideoEngineChanged();
#endif
}

void MpvPlayerController::applyNativeRenderSettings() {
#if LUMA_HAS_NATIVE_PLACEBO
    if (!nativePlaybackSelected() || !m_native->engine) return;
    NativeRenderSettings settings;
    settings.toneMapping = m_toneMapping;
    settings.gamutMapping = m_gamutMode;
    const bool dp4a = m_vulkan && m_vulkan->dp4aSupported();
    settings.shaderPaths = m_native->shaderOverride.value_or(resolvePresetShaderPaths(dp4a) + resolveActiveCustomShaderPaths());
    settings.linearDownscaling = m_native->shaderOverride ? m_native->overrideLinearDownscaling : std::none_of(settings.shaderPaths.begin(), settings.shaderPaths.end(), [](const QString &path) {
        return path.contains(QStringLiteral("SSimDownscaler"), Qt::CaseInsensitive);
    });
    m_lastColorDecision = computeColorDecision(false);
    if (!m_lastColorDecision.iccProfilePath.isEmpty()) {
        QFile profile(m_lastColorDecision.iccProfilePath);
        if (!profile.open(QIODevice::ReadOnly) || profile.size() > 8 * 1024 * 1024) {
            requestNativeFallback(QStringLiteral("Native display ICC read/budget validation failed"));
            return;
        }
        settings.iccProfile = profile.read(8 * 1024 * 1024 + 1);
    }
    m_native->engine->setRenderSettings(std::move(settings));
#endif
}

}
