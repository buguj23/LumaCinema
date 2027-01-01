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

namespace {

struct MpvWakeupCtx {
    std::weak_ptr<SafeEmitter<MpvPlayerController>> emitter;
};

void onMpvWakeup(void *ctx) {
    auto *w = static_cast<MpvWakeupCtx *>(ctx);
    if (!w) return;
    if (auto em = w->emitter.lock()) {
        em->post([](MpvPlayerController *self) {
            QMetaObject::invokeMethod(self, "drainMpvEvents", Qt::DirectConnection);
        });
    }
}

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

MpvPlayerController::MpvPlayerController(VulkanTelemetry *vulkan,
                                         PipeWireController *pipewire,
                                         DisplayColorProbe *displayColor,
                                         QObject *parent)
    : QObject(parent),
      m_vulkan(vulkan),
      m_pipewire(pipewire),
      m_displayColor(displayColor),
      m_directLauncher(new DirectHdrLauncher(this)),
      m_emitter(std::make_shared<SafeEmitter<MpvPlayerController>>(this)),
      m_timingBuf(std::make_shared<FrameTimingBuffer>()) {
    initializeNativePlayback();
    if (m_displayColor) {
        connect(m_displayColor, &DisplayColorProbe::profileChanged, this, [this]() {
            applyColorManagement();
            emit colorManagementChanged();
        });
    }
    m_osdTimer = new QTimer(this);
    m_osdTimer->setSingleShot(true);
    m_osdTimer->setInterval(1700);
    connect(m_osdTimer, &QTimer::timeout, this, [this]() {
        m_osdText.clear();
        emit osdChanged();
    });

    // LNX-05: Guard against permanent hasMedia=true/pos=0 deadlock if QQuickRhiItem cannot initialize (e.g. software scenegraph)
    m_renderReadyGuardTimer = new QTimer(this);
    m_renderReadyGuardTimer->setSingleShot(true);
    m_renderReadyGuardTimer->setInterval(5000);
    connect(m_renderReadyGuardTimer, &QTimer::timeout, this, [this]() {
        if (!m_renderContextReady && hasMedia() && !m_isAudioOnly && !m_directHdrActive
            && !nativePlaybackSelected() && !nativeTransitionPending()) {
            m_session.reset();
            m_currentPath.clear();
            m_mediaTitle.clear();
            m_paused = true;
            m_lastError = QStringLiteral("视频渲染上下文初始化超时（当前图形后端不支持 QQuickRhiItem，请使用 Vulkan 或 OpenGL/llvmpipe 后端）");
            emit mediaStateChanged();
            emit playbackStateChanged();
            emit errorOccurred(m_lastError);
            showOsd(m_lastError);
        }
    });

    // P2-07: Safety timeout for slow-source seek completion indicator (never hangs if seek is dropped)
    m_seekPendingGuardTimer = new QTimer(this);
    m_seekPendingGuardTimer->setSingleShot(true);
    m_seekPendingGuardTimer->setInterval(2500);
    connect(m_seekPendingGuardTimer, &QTimer::timeout, this, [this]() {
        if (m_seekPending) {
            m_seekPending = false;
            emit seekPendingChanged();
        }
    });

    // P2-05: Delayed idle memory trim after stop() so libmpv/Mesa/glibc arenas return freed pages
    m_idleTrimTimer = new QTimer(this);
    m_idleTrimTimer->setSingleShot(true);
    m_idleTrimTimer->setInterval(6000);
    connect(m_idleTrimTimer, &QTimer::timeout, this, [this]() {
        if (!hasMedia()) {
#ifdef __GLIBC__
            ::malloc_trim(0);
#endif
        }
    });

    // Timers ONLY run while actively playing (zero idle wakeups!)
    m_progressTimer = new QTimer(this);
    m_progressTimer->setInterval(5000);
    connect(m_progressTimer, &QTimer::timeout, this, [this]() {
        if (hasMedia() && !m_directHdrActive && !m_paused && m_duration > 1.0 && !m_isLiveStream) {
            if (m_currentPath == m_lastProgressSnapshotPath
                && std::abs(m_position - m_lastProgressSnapshotPos) < 1.0) {
                return;
            }
            m_lastProgressSnapshotPath = m_currentPath;
            m_lastProgressSnapshotPos = m_position;
            m_lastProgressSnapshotTimer.restart();
            emit progressSnapshot(m_currentPath, m_mediaTitle, m_position, m_duration, m_currentSourceId);
        }
    });

    m_bitrateTimer = new QTimer(this);
    m_bitrateTimer->setInterval(1000);
    connect(m_bitrateTimer, &QTimer::timeout, this, [this]() {
        if (!m_mpv || !hasMedia() || m_paused || m_directHdrActive) return;
        requestLiveStatsSnapshotAsync(/*seedInitialHistory=*/false);
    });

    connect(m_directLauncher, &DirectHdrLauncher::activeChanged, this, [this](bool active) {
        m_directHdrActive = active;
        if (active) {
            m_session.setPhase(PlaybackSession::Phase::DirectHdr);
        } else if (hasMedia()) {
            m_session.setPhase(PlaybackSession::Phase::Loading);
        }
        m_hwdecReason = m_directLauncher->lastHwdecReason();
        syncTimers();
        emit backendChanged();
        emit colorManagementChanged();
        emit playbackStateChanged();
        emit mediaInfoChanged();
    });
    connect(m_directLauncher, &DirectHdrLauncher::pausedChanged, this, [this](bool p) {
        m_paused = p;
        emit playbackStateChanged();
        if (p) {
            flushProgress();
        }
    });
    connect(m_directLauncher, &DirectHdrLauncher::positionSynced, this, [this](double pos, bool finalSync) {
        if (m_suppressDirectReturn) return;
        const bool posMoved = std::abs(pos - m_position) >= 0.05;
        m_position = pos;
        if (posMoved || finalSync) {
            emit positionChanged();
        }
        if (finalSync && !m_directHdrActive && !m_currentPath.isEmpty()) {
            const auto &sessionReq = m_session.request();
            const QString resumeTarget = sessionReq.originalTarget.isEmpty()
                                             ? m_currentPath : sessionReq.originalTarget;
            if (!m_session.embeddedLoadedForCurrent()) {
                // Direct HDR was launched cold (e.g. from DetailSheet / --direct-hdr):
                // hand off seamlessly to embedded playback at the exact synced timestamp!
                QScopedValueRollback<bool> keepQueue(m_preservingQueue, true);
                loadMedia(resumeTarget, std::max(0.0, pos), m_mediaTitle, sessionReq.httpHeaders,
                          m_currentSourceId, m_isLiveStream,
                          sessionReq.clipStartSec, sessionReq.clipEndSec, sessionReq.safePath);
            } else if (m_renderContextReady && m_mpv) {
                const QByteArray sec = QByteArray::number(std::max(0.0, pos), 'f', 3);
                const char *cmd[] = {"seek", sec.constData(), "absolute", nullptr};
                mpv_command_async(m_mpv, 0, cmd);
                int pauseFlag = 0;
                mpv_set_property_async(m_mpv, 0, "pause", MPV_FORMAT_FLAG, &pauseFlag);
            } else {
                // Wait for MpvVideoItem to re-mount its OpenGL render context, then seek & resume cleanly!
                m_session.setPendingDirectReturnPos(std::max(0.0, pos));
            }
        }
        // P1-07: Gate Direct HDR progress persistence on !paused(), 5s cadence, and >=1.0s position delta!
        if (hasMedia() && m_duration > 1.0 && !m_isLiveStream) {
            const bool pathChanged = (m_lastProgressSnapshotPath != m_currentPath);
            const bool elapsedOk = !m_lastProgressSnapshotTimer.isValid()
                                   || m_lastProgressSnapshotTimer.elapsed() >= 5000;
            const bool deltaOk = pathChanged || std::abs(m_position - m_lastProgressSnapshotPos) >= 1.0;
            if (finalSync || (!paused() && (pathChanged || (elapsedOk && deltaOk)))) {
                m_lastProgressSnapshotPath = m_currentPath;
                m_lastProgressSnapshotPos = m_position;
                m_lastProgressSnapshotTimer.restart();
                emit progressSnapshot(m_currentPath, m_mediaTitle, m_position, m_duration, m_currentSourceId);
            }
        }
    });
    connect(m_directLauncher, &DirectHdrLauncher::telemetrySynced, this, [this](const QVariantMap &t) {
        if (!m_directHdrActive) return;
        bool shaderOptsDirty = false;
        if (t.contains(QStringLiteral("duration"))) {
            const double d = t.value(QStringLiteral("duration")).toDouble();
            if (d > 0.5 && !qFuzzyCompare(m_duration + 1.0, d + 1.0)) {
                m_duration = d;
                emit mediaStateChanged();
            }
        }
        if (t.contains(QStringLiteral("volume"))) {
            const double v = t.value(QStringLiteral("volume")).toDouble();
            if (!qFuzzyCompare(m_volume + 1.0, v + 1.0)) {
                m_volume = v;
                emit audioStateChanged();
            }
        }
        if (t.contains(QStringLiteral("muted"))) {
            const bool m = t.value(QStringLiteral("muted")).toBool();
            if (m_muted != m) {
                m_muted = m;
                emit audioStateChanged();
            }
        }
        if (t.contains(QStringLiteral("speed"))) {
            const double s = t.value(QStringLiteral("speed")).toDouble();
            if (s > 0.1 && !qFuzzyCompare(m_speed, s)) {
                m_speed = s;
                emit playbackStateChanged();
            }
        }
        if (t.value(QStringLiteral("eofReached")).toBool() && !m_eofReported && hasMedia()) {
            m_eofReached = true;
            m_eofReported = true;
            emit playbackStateChanged();
            emit playbackFinished(m_currentPath, m_duration, m_duration, m_currentSourceId);
        }
        bool mediaInfoDirty = false;
        if (t.contains(QStringLiteral("hwdecCurrent"))) {
            const QString normHw = HwDecRouter::normalizeActiveName(t.value(QStringLiteral("hwdecCurrent")).toString());
            if (m_hwdecActive != normHw) {
                m_hwdecActive = normHw;
                mediaInfoDirty = true;
            }
        }
        if (t.contains(QStringLiteral("videoCodec"))) {
            const QString vc = t.value(QStringLiteral("videoCodec")).toString();
            if (!vc.isEmpty() && m_mediaInfo.value(QStringLiteral("videoCodec")).toString() != vc) {
                m_mediaInfo[QStringLiteral("videoCodec")] = vc;
                mediaInfoDirty = true;
            }
        }
        if (t.contains(QStringLiteral("audioCodec"))) {
            const QString ac = t.value(QStringLiteral("audioCodec")).toString();
            if (!ac.isEmpty() && m_mediaInfo.value(QStringLiteral("audioCodec")).toString() != ac) {
                m_mediaInfo[QStringLiteral("audioCodec")] = ac;
                mediaInfoDirty = true;
            }
        }
        if (t.contains(QStringLiteral("width")) && t.value(QStringLiteral("width")).toInt() > 0) {
            const int w = t.value(QStringLiteral("width")).toInt();
            if (m_mediaInfo.value(QStringLiteral("width")).toInt() != w) {
                m_mediaInfo[QStringLiteral("width")] = w;
                mediaInfoDirty = true;
            }
        }
        if (t.contains(QStringLiteral("height")) && t.value(QStringLiteral("height")).toInt() > 0) {
            const int h = t.value(QStringLiteral("height")).toInt();
            if (m_mediaInfo.value(QStringLiteral("height")).toInt() != h) {
                m_mediaInfo[QStringLiteral("height")] = h;
                mediaInfoDirty = true;
            }
        }
        if (t.contains(QStringLiteral("fps")) && t.value(QStringLiteral("fps")).toDouble() > 0.1) {
            m_mediaInfo[QStringLiteral("fps")] = t.value(QStringLiteral("fps")).toDouble();
        }
        if (t.contains(QStringLiteral("videoBitrateKbps")) && t.value(QStringLiteral("videoBitrateKbps")).toDouble() > 0.1) {
            m_videoBitrateKbps = t.value(QStringLiteral("videoBitrateKbps")).toDouble();
            m_mediaInfo[QStringLiteral("videoBitrateKbps")] = m_videoBitrateKbps;
        }
        if (t.contains(QStringLiteral("hwPixelFormat")) || t.contains(QStringLiteral("pixelFormat"))) {
            const QString hwPf = t.value(QStringLiteral("hwPixelFormat")).toString();
            const QString swPf = t.value(QStringLiteral("pixelFormat")).toString();
            const QString effPf = !hwPf.isEmpty() ? hwPf : swPf;
            if (!effPf.isEmpty()) {
                const QString low = effPf.toLower();
                int bd = 8;
                if (low.contains(QStringLiteral("p010")) || low.contains(QStringLiteral("p10")) || low.contains(QStringLiteral("10le")) || low.contains(QStringLiteral("gbrp10"))) bd = 10;
                else if (low.contains(QStringLiteral("p012")) || low.contains(QStringLiteral("12le"))) bd = 12;
                else if (low.contains(QStringLiteral("p016")) || low.contains(QStringLiteral("16le"))) bd = 16;
                if (m_mediaInfo.value(QStringLiteral("bitDepth")).toInt() != bd) {
                    m_mediaInfo[QStringLiteral("bitDepth")] = bd;
                    m_mediaInfo[QStringLiteral("pixelFormat")] = effPf;
                    mediaInfoDirty = true;
                }
            }
        }
        if (t.contains(QStringLiteral("primaries"))) {
            const QString pr = t.value(QStringLiteral("primaries")).toString();
            if (!pr.isEmpty() && m_mediaInfo.value(QStringLiteral("primaries")).toString() != pr) {
                m_mediaInfo[QStringLiteral("primaries")] = pr;
                mediaInfoDirty = true;
                shaderOptsDirty = true;
            }
        }
        if (t.contains(QStringLiteral("gamma"))) {
            const QString gm = t.value(QStringLiteral("gamma")).toString();
            if (!gm.isEmpty() && m_mediaInfo.value(QStringLiteral("gamma")).toString() != gm) {
                m_mediaInfo[QStringLiteral("gamma")] = gm;
                const bool isHdr = (gm == QStringLiteral("pq") || gm == QStringLiteral("hlg"));
                m_mediaInfo[QStringLiteral("isHdr")] = isHdr;
                m_hdrFormatTag = (gm == QStringLiteral("pq")) ? QStringLiteral("HDR10")
                                 : ((gm == QStringLiteral("hlg")) ? QStringLiteral("HLG") : QString());
                m_mediaInfo[QStringLiteral("hdrFormatTag")] = m_hdrFormatTag;
                mediaInfoDirty = true;
                shaderOptsDirty = true;
            }
        }
        if (mediaInfoDirty) {
            emit mediaInfoChanged();
            emit colorManagementChanged();
        }
        const QString og = t.value(QStringLiteral("outGamma")).toString();
        if (!og.isEmpty() && og != m_directOutGamma) {
            m_directOutGamma = og;
            shaderOptsDirty = true;
        }
        const QString op = t.value(QStringLiteral("outPrimaries")).toString();
        if (!op.isEmpty() && op != m_directOutPrimaries) {
            m_directOutPrimaries = op;
            shaderOptsDirty = true;
        }
        const double ml = t.value(QStringLiteral("outMaxLuma")).toDouble();
        if (ml > 50.0 && !qFuzzyCompare(m_directOutMaxLuma + 1.0, ml + 1.0)) {
            m_directOutMaxLuma = ml;
            shaderOptsDirty = true;
        }
        if (t.contains(QStringLiteral("osdDimensions"))) {
            const QVariantMap d = t.value(QStringLiteral("osdDimensions")).toMap();
            const double w = d.value(QStringLiteral("w")).toDouble();
            const double h = d.value(QStringLiteral("h")).toDouble();
            if (w > 1.0 && h > 1.0) {
                const double mlPx = d.value(QStringLiteral("ml")).toDouble();
                const double mrPx = d.value(QStringLiteral("mr")).toDouble();
                const double mtPx = d.value(QStringLiteral("mt")).toDouble();
                const double mbPx = d.value(QStringLiteral("mb")).toDouble();
                const QRectF next(std::clamp(mlPx / w, 0.0, 0.45),
                                  std::clamp(mtPx / h, 0.0, 0.45),
                                  std::clamp((w - mlPx - mrPx) / w, 0.1, 1.0),
                                  std::clamp((h - mtPx - mbPx) / h, 0.1, 1.0));
                if (next != m_videoRect) {
                    m_videoRect = next;
                    emit videoRectChanged();
                    shaderOptsDirty = true;
                }
            }
        }
        if (shaderOptsDirty) {
            m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
        }
    });
    connect(m_directLauncher, &DirectHdrLauncher::processError, this, [this](const QString &msg) {
        m_lastError = msg;
        emit errorOccurred(m_lastError);
        showOsd(msg);
    });
    connect(m_directLauncher, &DirectHdrLauncher::lowVramWarning, this, [this](const QString &msg) {
        reportLowVramWarning(msg);
    });
    connect(m_directLauncher, &DirectHdrLauncher::fallbackToEmbeddedRequested, this, [this](const QString &reason) {
        if (m_currentPath.isEmpty()) return;
        const auto &req = m_session.request();
        const QString target = req.target.isEmpty() ? m_currentPath : req.target;
        qWarning().noquote() << "[LumaCinema] Direct HDR startup failed (" << reason
                             << "); falling back automatically to embedded playback for" << UrlSanitizer::redact(target);
        QScopedValueRollback<bool> keepQueue(m_preservingQueue, true);
        loadMedia(target, std::max(0.0, m_position), m_mediaTitle, req.httpHeaders,
                  m_currentSourceId, m_isLiveStream,
                  req.clipStartSec, req.clipEndSec, req.safePath);
        showOsd(QStringLiteral("Direct HDR 不可用，已自动回退内嵌播放"));
    });

    if (m_pipewire) {
        connect(m_pipewire, &PipeWireController::audioConfigChanged,
                this, &MpvPlayerController::applyPipeWireAudioConfig);
        connect(m_pipewire, &PipeWireController::selectedSinkChanged,
                this, &MpvPlayerController::selectAudioDevice);
        if (auto *arbiter = m_pipewire->outputArbiter()) {
            connect(arbiter, &AudioOutputArbiter::alsaDevicePauseReleased,
                    this, &MpvPlayerController::onAlsaDevicePauseReleased);
            connect(arbiter, &AudioOutputArbiter::alsaDevicePreempted,
                    this, &MpvPlayerController::onAlsaDevicePreempted);
        }
    }
    if (m_vulkan) {
        connect(m_vulkan, &VulkanTelemetry::telemetryChanged, this, [this]() {
            const bool nvofNow = probeNvofAvailable();
            if (m_nvofAvailable != nvofNow) {
                m_nvofAvailable = nvofNow;
                emit enhanceChanged();
            }
        });
    }
    m_mvtoolsAvailable = probeMvtoolsAvailable();
    m_rifeAvailable = probeRifeAvailable();
    m_nvofAvailable = probeNvofAvailable();
    refreshCustomShaders();
}

MpvPlayerController::~MpvPlayerController() {
    m_emitter->invalidate();
    flushProgress();
    m_native->bridge->setSurfaceCapabilityCallback({});
    cancelNativePlayback();
    stopDirectPlayback(true);
    m_session.reset();
    if (!m_activeProxyToken.isEmpty() && m_hubClient) {
        m_hubClient->releaseStream(m_activeProxyToken);
        m_activeProxyToken.clear();
    }
    if (m_mpv) {
        m_pendingGetReplies.clear();
        m_pendingSetReplies.clear();
        m_mpvInitialized = false;
        mpv_set_wakeup_callback(m_mpv, nullptr, nullptr);
        mpv_terminate_destroy(m_mpv);
        m_mpv = nullptr;
    }
}

bool MpvPlayerController::isAudioPath(const QString &path) {
    const QString clean = path.section(QLatin1Char('?'), 0, 0).toLower();
    static const QStringList kAudioExts = {
        QStringLiteral(".flac"), QStringLiteral(".alac"), QStringLiteral(".wav"),
        QStringLiteral(".ape"),  QStringLiteral(".wv"),   QStringLiteral(".dsf"),
        QStringLiteral(".dff"),  QStringLiteral(".mp3"),  QStringLiteral(".aac"),
        QStringLiteral(".opus"), QStringLiteral(".ogg"),  QStringLiteral(".m4a"),
    };
    for (const QString &ext : kAudioExts) {
        if (clean.endsWith(ext)) return true;
    }
    return false;
}

VideoEngineKind MpvPlayerController::engineKind() const {
    if (nativePlaybackSelected()) return m_native->bridge->surfaceCapability().kind;
    if (!m_directHdrActive) return VideoEngineKind::MpvGlInterop;
    return supportsLibplacebo() ? VideoEngineKind::MpvExternalGpuNext : VideoEngineKind::MpvExternalLegacyGpu;
}

bool MpvPlayerController::openMedia(const MediaOpenRequest &request) {
    if (request.targetUri.trimmed().isEmpty() || !std::isfinite(request.startPositionSec)
        || request.startPositionSec < 0.0) return false;
    for (const QString &header : request.httpHeaders) {
        if (header.contains(QLatin1Char('\r')) || header.contains(QLatin1Char('\n'))) return false;
    }
    ensureInitialized();
    if (!m_mpv) return false;
    setMuted(request.muted);
    if (m_directHdrActive) {
        loadMediaDirectHdr(request.targetUri, request.startPositionSec, request.displayTitle,
                           request.httpHeaders, 0, request.liveStream);
    } else {
        loadMedia(request.targetUri, request.startPositionSec, request.displayTitle,
                  request.httpHeaders, 0, request.liveStream);
    }
    return hasMedia() && m_lastError.isEmpty();
}

void MpvPlayerController::applyHwdecOption(const QString &hwdecOption) {
    static const QStringList allowed = {QStringLiteral("no"), QStringLiteral("auto"),
        QStringLiteral("auto-safe"), QStringLiteral("auto-copy"), QStringLiteral("auto-copy-safe"),
        QStringLiteral("vulkan"), QStringLiteral("vulkan-copy"), QStringLiteral("vaapi"),
        QStringLiteral("vaapi-copy"), QStringLiteral("nvdec"), QStringLiteral("nvdec-copy"),
        QStringLiteral("drm"), QStringLiteral("v4l2request"), QStringLiteral("v4l2request-copy"),
        QStringLiteral("v4l2m2m"), QStringLiteral("v4l2m2m-copy")};
    if (!allowed.contains(hwdecOption)) return;
    const bool nativeSupported = (hwdecOption == QLatin1String("no")
        || hwdecOption == QLatin1String("auto")
        || hwdecOption == QLatin1String("vaapi"));
    if (!nativeSupported && deferNativeUnsupported(QStringLiteral("hardware decoding"),
        [this, hwdecOption] { applyHwdecOption(hwdecOption); })) return;
    if (nativePlaybackSelected()) {
#if LUMA_HAS_NATIVE_PLACEBO
        if (m_native->engine) {
            m_native->engine->applyHwdecOption(hwdecOption);
            refreshNativeMetadata();
        }
#endif
        return;
    }
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("hwdec"), hwdecOption});
    } else if (m_mpv) {
        mpvSetStringAsync("hwdec", hwdecOption);
    }
}

void MpvPlayerController::applyShaderChain(const QStringList &shaderPaths, bool linearDownscaling) {
    QStringList canonicalPaths;
    for (const QString &path : shaderPaths) {
        const QFileInfo info(path);
        const QString canonical = info.canonicalFilePath();
        if (!info.isFile() || !info.isReadable() || canonical.contains(QLatin1Char(':'))
            || canonical.contains(QLatin1Char('\n')) || canonical.contains(QLatin1Char('\r'))
            || !ShaderChainManager::isSafeShaderFilename(info.fileName())) return;
        if (!canonicalPaths.contains(canonical)) canonicalPaths.append(canonical);
        if (info.fileName().contains(QStringLiteral("SSimDownscaler"), Qt::CaseInsensitive)) linearDownscaling = false;
    }
    const QString chain = canonicalPaths.join(QLatin1Char(':'));
#if LUMA_HAS_NATIVE_PLACEBO
    if (nativePlaybackSelected()) {
        m_native->shaderOverride = canonicalPaths;
        m_native->overrideLinearDownscaling = linearDownscaling;
        m_native->engine->applyShaderChain(canonicalPaths, linearDownscaling);
        return;
    }
#endif
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("linear-downscaling"), linearDownscaling});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("glsl-shaders"), chain});
    } else if (m_mpv) {
        mpvSetStringAsync("linear-downscaling", linearDownscaling ? "yes" : "no");
        mpvSetStringAsync("glsl-shaders", chain);
    }
}

bool MpvPlayerController::detectLiveUrl(const QString &path) {
    const QString low = path.trimmed().toLower();
    if (low.startsWith(QStringLiteral("rtmp://")) || low.startsWith(QStringLiteral("rtmps://")) ||
        low.startsWith(QStringLiteral("rtsp://")) || low.startsWith(QStringLiteral("rtsps://")) ||
        low.startsWith(QStringLiteral("rtp://")) || low.startsWith(QStringLiteral("udp://"))) {
        return true;
    }
    const QString clean = low.section(QLatin1Char('#'), 0, 0).section(QLatin1Char('?'), 0, 0);
    return clean.endsWith(QStringLiteral(".m3u8")) || clean.endsWith(QStringLiteral(".m3u")) ||
           clean.endsWith(QStringLiteral(".mpd"));
}

void MpvPlayerController::setStatsOverlayActive(bool active) {
    if (m_statsOverlayActive == active) return;
    m_statsOverlayActive = active;
    syncTimers();
    if (active && m_mpv && hasMedia() && !m_directHdrActive) {
        requestLiveStatsSnapshotAsync(/*seedInitialHistory=*/true);
    }
}

void MpvPlayerController::syncTimers() {
    const bool activeEmbedded = hasMedia() && !m_paused && !m_directHdrActive;
    if (m_pipewire) {
        m_pipewire->setPlaybackActive(hasMedia() && !paused());
    }
    if (activeEmbedded) {
        if (!m_progressTimer->isActive()) m_progressTimer->start();
    } else {
        if (m_progressTimer->isActive()) m_progressTimer->stop();
    }
    if (activeEmbedded && m_statsOverlayActive && !nativePlaybackSelected() && !nativeTransitionPending()) {
        if (!m_bitrateTimer->isActive()) m_bitrateTimer->start();
    } else {
        if (m_bitrateTimer->isActive()) m_bitrateTimer->stop();
    }
}

void MpvPlayerController::ensureInitialized() {
    if (!m_mpv) {
        initMpv();
    }
    if (!m_engineActive) {
        m_engineActive = true;
        emit engineStateChanged();
    }
}

void MpvPlayerController::initMpv() {
    if (m_mpv) return;
    if (m_vulkan) m_vulkan->ensureInitialized();

    m_mpv = mpv_create();
    if (!m_mpv) {
        m_lastError = QStringLiteral("Failed to create libmpv instance");
        emit errorOccurred(m_lastError);
        return;
    }

    mpv_set_option_string(m_mpv, "config", "no");
    mpv_set_option_string(m_mpv, "load-scripts", "no");
    mpv_set_option_string(m_mpv, "terminal", "no");
    mpv_set_option_string(m_mpv, "msg-level", "all=warn");
    mpv_set_option_string(m_mpv, "vo", "libmpv");
    mpv_set_option_string(m_mpv, "ao", "pipewire,pulse,alsa");
    m_appliedMpvAo = QStringLiteral("pipewire,pulse,alsa");
    m_alsaDetachedForPause = false;
    mpv_set_option_string(m_mpv, "audio-client-name", "LumaCinema");
    mpv_set_option_string(m_mpv, "keep-open", "yes");
    mpv_set_option_string(m_mpv, "idle", "yes");
    mpv_set_option_string(m_mpv, "sub-auto", "fuzzy");
    mpv_set_option_string(m_mpv, "slang", m_preferredSubLang.toUtf8().constData());
    mpv_set_option_string(m_mpv, "alang", m_preferredAudioLang.toUtf8().constData());
    mpv_set_option_string(m_mpv, "sub-codepage", m_subCodepage.toUtf8().constData());
    // Protect NVDEC hardware decoding when rendering heavy >8 MiB vector (\p1) ASS fansubs!
    mpv_set_option_string(m_mpv, "sub-ass-use-video-data", "all");
    mpv_set_option_string(m_mpv, "blend-subtitles", "no");
    // P2-05: Bound FFmpeg software decode worker threads so stop() doesn't leave 15-30 idle 8 MiB-stack threads
    const int lavcThreads = std::clamp(QThread::idealThreadCount() / 2, 2, 6);
    mpv_set_option_string(m_mpv, "vd-lavc-threads", QByteArray::number(lavcThreads).constData());
    mpv_set_option_string(m_mpv, "vd-lavc-dr", "yes");
    mpv_set_option_string(m_mpv, "demuxer-max-bytes", QStringLiteral("%1MiB").arg(m_localCacheMB).toUtf8().constData());
    mpv_set_option_string(m_mpv, "demuxer-max-back-bytes", "16MiB");
    // Explicit 8-bit fruit dithering in embedded libmpv GL render API (dither-depth=auto disables dithering!)
    mpv_set_option_string(m_mpv, "dither-depth", "8");
    mpv_set_option_string(m_mpv, "dither", "fruit");
    mpv_set_option_string(m_mpv, "hdr-compute-peak", "yes");
    const QString voGpuTm = (m_toneMapping == QStringLiteral("spline") || m_toneMapping == QStringLiteral("st2094-40"))
                                ? QStringLiteral("bt.2390")
                                : m_toneMapping;
    const QString voGpuGm = (m_gamutMode == QStringLiteral("perceptual"))
                                ? QStringLiteral("desaturate")
                                : m_gamutMode;
    mpv_set_option_string(m_mpv, "tone-mapping", voGpuTm.toUtf8().constData());
    mpv_set_option_string(m_mpv, "gamut-mapping-mode", voGpuGm.toUtf8().constData());
    mpv_set_option_string(m_mpv, "sub-shadow-offset", "1.5");
    mpv_set_option_string(m_mpv, "sub-border-size", QByteArray::number(m_subBorderSize, 'f', 1).constData());
    mpv_set_option_string(m_mpv, "sub-scale", QByteArray::number(m_subScale, 'f', 2).constData());
    mpv_set_option_string(m_mpv, "sub-pos", QByteArray::number(m_subPos).constData());
    mpv_set_option_string(m_mpv, "replaygain", m_replayGainMode.toUtf8().constData());

    applyHwDecRouting(QString());

    if (mpv_initialize(m_mpv) < 0) {
        m_lastError = QStringLiteral("Failed to initialize libmpv");
        mpv_destroy(m_mpv);
        m_mpv = nullptr;
        m_mpvInitialized = false;
        emit errorOccurred(m_lastError);
        return;
    }
    m_mpvInitialized = true;

    // Always subscribe to "error" messages so LNX-04 (SoXR) & LNX-15 (af failure) self-healing triggers
    // even when verbose LUMA_MPV_LOG=1 is off!
    mpv_request_log_messages(m_mpv, qEnvironmentVariableIntValue("LUMA_MPV_LOG") == 1 ? "v" : "error");

    mpv_observe_property(m_mpv, 1, "pause", MPV_FORMAT_FLAG);
    mpv_observe_property(m_mpv, 2, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 3, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 4, "volume", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 5, "mute", MPV_FORMAT_FLAG);
    mpv_observe_property(m_mpv, 6, "speed", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 7, "media-title", MPV_FORMAT_STRING);
    mpv_observe_property(m_mpv, 8, "hwdec-current", MPV_FORMAT_STRING);
    mpv_observe_property(m_mpv, 9, "aid", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 10, "sid", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 11, "video-format", MPV_FORMAT_STRING);
    mpv_observe_property(m_mpv, 12, "chapter", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 13, "sub-delay", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 14, "audio-delay", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 15, "eof-reached", MPV_FORMAT_FLAG);
    mpv_observe_property(m_mpv, 16, "osd-dimensions", MPV_FORMAT_NODE);
    mpv_observe_property(m_mpv, 17, "secondary-sid", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, MpvReplyRanges::kObserveTrackList, "track-list", MPV_FORMAT_NODE);
    mpv_observe_property(m_mpv, MpvReplyRanges::kObserveChapterList, "chapter-list", MPV_FORMAT_NODE);
    mpv_observe_property(m_mpv, MpvReplyRanges::kObserveSubText, "sub-text", MPV_FORMAT_STRING);
    mpv_observe_property(m_mpv, MpvReplyRanges::kObserveVideoOutGamma, "video-out-params/gamma", MPV_FORMAT_STRING);
    mpv_observe_property(m_mpv, MpvReplyRanges::kObserveEstimatedFrameNumber, "estimated-frame-number", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, MpvReplyRanges::kObserveFrameDropCount, "frame-drop-count", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, MpvReplyRanges::kObserveEstimatedVfFps, "estimated-vf-fps", MPV_FORMAT_DOUBLE);

    auto *ctx = new MpvWakeupCtx{m_emitter};
    connect(this, &QObject::destroyed, [ctx]() { delete ctx; });
    mpv_set_wakeup_callback(m_mpv, onMpvWakeup, ctx);

    applyCinemaToneCurve();
    applyColorManagement();
    applySubtitleStyle();
    applyShaderPreset();
    applyInterpolationMode();
    applyPipeWireAudioConfig();
    mpvSetStringAsync("gapless-audio", "yes");
    if (!m_activeAudioDevice.isEmpty() && m_activeAudioDevice != QStringLiteral("auto")
        && !m_lastAudioRoute.lockUnityVolume) {
        const QString mpvDev = AudioOutputArbiter::normalizeDeviceUri(m_activeAudioDevice);
        mpvSetStringAsync("audio-device", mpvDev);
    }
    if (!qFuzzyCompare(m_volume, 100.0) && !m_lastAudioRoute.lockUnityVolume) {
        mpv_set_property_async(m_mpv, 0, "volume", MPV_FORMAT_DOUBLE, &m_volume);
    }
}

uint64_t MpvPlayerController::nextAsyncPropertyReplyId() {
    if (m_nextAsyncReplyId < MpvReplyRanges::kAsyncPropertyMin
        || m_nextAsyncReplyId >= MpvReplyRanges::kAsyncPropertyMax) {
        m_nextAsyncReplyId = MpvReplyRanges::kAsyncPropertyMin;
    }
    return m_nextAsyncReplyId++;
}

void MpvPlayerController::mpvSetStringAsync(const char *prop,
                                            const QByteArray &value,
                                            std::function<void(int)> onReply) {
    if (!m_mpv || !prop) return;
    if (!m_mpvInitialized) {
        const int err = mpv_set_option_string(m_mpv, prop, value.constData());
        if (onReply) onReply(err);
        return;
    }
    const uint64_t replyId = onReply ? nextAsyncPropertyReplyId() : 0;
    if (onReply) {
        m_pendingSetReplies.insert(replyId, std::move(onReply));
    }
    const char *cstr = value.constData();
    const int err = mpv_set_property_async(m_mpv, replyId, prop, MPV_FORMAT_STRING, &cstr);
    if (err < 0 && replyId != 0) {
        if (auto cb = m_pendingSetReplies.take(replyId)) {
            cb(err);
        }
    }
}

void MpvPlayerController::mpvSetStringAsync(const char *prop,
                                            const char *value,
                                            std::function<void(int)> onReply) {
    mpvSetStringAsync(prop, QByteArray(value ? value : ""), std::move(onReply));
}

void MpvPlayerController::mpvSetStringAsync(const char *prop,
                                            const QString &value,
                                            std::function<void(int)> onReply) {
    mpvSetStringAsync(prop, value.toUtf8(), std::move(onReply));
}

void MpvPlayerController::mpvGetAsync(const char *prop,
                                      int format,
                                      std::function<void(int, const QVariant &)> onReply) {
    if (!onReply) return;
    if (!m_mpv || !m_mpvInitialized || !prop) {
        onReply(MPV_ERROR_UNINITIALIZED, {});
        return;
    }
    const uint64_t replyId = nextAsyncPropertyReplyId();
    m_pendingGetReplies.insert(replyId, std::move(onReply));
    const int err = mpv_get_property_async(m_mpv, replyId, prop, static_cast<mpv_format>(format));
    if (err < 0) {
        if (auto cb = m_pendingGetReplies.take(replyId)) {
            cb(err, {});
        }
    }
}

void MpvPlayerController::requestLiveStatsSnapshotAsync(bool seedInitialHistory) {
    if (!m_mpv || !m_mpvInitialized || !hasMedia() || m_directHdrActive) return;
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
            || !hasMedia() || m_directHdrActive) {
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

    mpvGetAsync("video-bitrate", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->videoBitrateBps = v.toDouble();
        finishOne();
    });
    mpvGetAsync("audio-bitrate", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->audioBitrateBps = v.toDouble();
        finishOne();
    });
    mpvGetAsync("estimated-vf-fps", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->fps = v.toDouble();
        finishOne();
    });
    mpvGetAsync("avsync", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->avsyncSec = v.toDouble();
        finishOne();
    });
    mpvGetAsync("frame-drop-count", MPV_FORMAT_INT64, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->dropped = v.toLongLong();
        finishOne();
    });
    mpvGetAsync("vo-drop-frame-count", MPV_FORMAT_INT64, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->voDropped = v.toLongLong();
        finishOne();
    });
    mpvGetAsync("cache-speed", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->cacheSpeedBps = v.toDouble();
        finishOne();
    });
    mpvGetAsync("demuxer-cache-duration", MPV_FORMAT_DOUBLE, [batch, finishOne](int err, const QVariant &v) {
        if (err >= 0) batch->cacheDur = v.toDouble();
        finishOne();
    });
    mpvGetAsync("file-size", MPV_FORMAT_INT64, [batch, finishOne](int err, const QVariant &v) {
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

QString MpvPlayerController::shaderPath(const QString &filename) const {
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList candidates = {
        appDir + QStringLiteral("/shaders/") + filename,
        appDir + QStringLiteral("/../share/lumacinema/shaders/") + filename,
        appDir + QStringLiteral("/../../shaders/") + filename,
        QStringLiteral("/usr/share/lumacinema/shaders/") + filename,
    };
    for (const QString &c : candidates) {
        if (QFileInfo::exists(c)) {
            return QFileInfo(c).canonicalFilePath();
        }
    }
    return candidates.first();
}

double MpvPlayerController::toneLiftFactor() const {
    if (m_toneMode == QStringLiteral("bright")) return 1.35;
    if (m_toneMode == QStringLiteral("dynamic")) return 1.58;
    return 1.0;
}

double MpvPlayerController::effectiveEnhanceStrength() const {
    if (!m_enhanceEnabled) return 0.0;
    // Softly attenuate AMD CAS when stacked on top of a neural upscaler (ArtCNN/CuNNy/FSRCNNX)
    // to prevent double-sharpening halos and ringing artifacts (COMP-03)
    const bool neuralActive = (m_shaderPreset == QStringLiteral("artcnn")
                               || m_shaderPreset == QStringLiteral("artcnn-lite")
                               || m_shaderPreset == QStringLiteral("cunny")
                               || m_shaderPreset == QStringLiteral("fsrcnnx"));
    return neuralActive ? (m_enhanceStrength * 0.65) : m_enhanceStrength;
}

bool MpvPlayerController::hasActiveEnhancement() const {
    return toneLiftFactor() > 1.001 || m_enhanceEnabled || m_sdrToHdrEnabled || m_hdrSaturation > 0;
}

bool MpvPlayerController::postShaderNeeded() const {
    return hasActiveEnhancement() || m_abSplitEnabled || m_hdrAnalysisMode > 0;
}

bool MpvPlayerController::isVsInterpolationActive() const {
    if (m_directHdrActive) {
        const QString eff = DirectHdrLauncher::effectiveInterpolationMode(
            m_interpolationMode, m_rifeAvailable, m_nvofAvailable, m_mvtoolsAvailable,
            qEnvironmentVariableIntValue("LUMA_DIRECT_HDR_VS_INTERP") == 1);
        return eff == QStringLiteral("rife") || eff == QStringLiteral("nvof") || eff == QStringLiteral("mvtools");
    }
    if (m_interpolationMode == QStringLiteral("nvof") && m_nvofAvailable) return true;
    if (m_interpolationMode == QStringLiteral("mvtools") && m_mvtoolsAvailable) return true;
    if (m_interpolationMode == QStringLiteral("rife") && m_rifeAvailable
        && qEnvironmentVariableIntValue("LUMA_ALLOW_EMBEDDED_RIFE") == 1) {
        return true;
    }
    return false;
}

void MpvPlayerController::setWaylandBridge(WaylandNativeBridge *bridge) {
    if (m_waylandBridge == bridge) return;
    if (m_waylandBridge) {
        disconnect(m_waylandBridge, nullptr, this, nullptr);
    }
    m_waylandBridge = bridge;
    if (m_waylandBridge) {
        const DisplayOutputMetrics m = m_waylandBridge->outputMetrics();
        m_framePacer.setDisplayRefresh(m.refreshHz, m.refreshNs);
        connect(m_waylandBridge, &WaylandNativeBridge::presentationFeedback,
                this, [this](const PresentationFeedbackEvent &ev) {
                    m_framePacer.recordPresentationFeedback(ev);
                });
        connect(m_waylandBridge, &WaylandNativeBridge::outputMetricsChanged,
                this, [this]() {
                    if (m_waylandBridge) {
                        const DisplayOutputMetrics om = m_waylandBridge->outputMetrics();
                        m_framePacer.setDisplayRefresh(om.refreshHz, om.refreshNs);
                    }
                });
        if (m_viewportItem) {
            m_viewportItem->setScanoutFormatHints(m_waylandBridge->waylandCapabilities().dmabufFormats);
        }
    }
}

void MpvPlayerController::attachViewport(QObject *viewportObj) {
    auto *vp = qobject_cast<VideoViewportItem *>(viewportObj);
    if (m_viewportItem == vp) return;
    if (m_viewportItem) {
        disconnect(m_viewportItem, nullptr, this, nullptr);
        m_viewportItem->setFramePresentedCallback({});
        m_viewportItem->attachMpvHandle(nullptr);
        m_viewportItem->attachNativeBridge({});
    }
    m_viewportItem = vp;
    if (!m_viewportItem) {
        setRenderContextReady(false);
        return;
    }
    ensureInitialized();
    if (m_waylandBridge) {
        m_viewportItem->setScanoutFormatHints(m_waylandBridge->waylandCapabilities().dmabufFormats);
    }
    m_viewportItem->setPausedState(m_paused);
    m_viewportItem->setFramePresentedCallback([this](bool freshFrame) {
        if (freshFrame) {
            m_presentedFrames.fetch_add(1, std::memory_order_relaxed);
            m_framePacer.recordRenderFallbackSample();
            if (m_timingBuf) m_timingBuf->record();
            if (m_emitter) {
                m_emitter->post([](MpvPlayerController *self) {
                    if (self->m_waylandBridge) {
                        self->m_waylandBridge->requestPresentationFeedback();
                    }
                    if (!self->nativePlaybackSelected() && !self->nativeTransitionPending() && !self->m_firstFrameEmittedForLoad) {
                        self->m_firstFrameEmittedForLoad = true;
                        emit self->firstFrameRendered();
                    }
                });
            }
        }
    });
    connect(m_viewportItem, &VideoViewportItem::renderReadyChanged, this, [this]() {
        if (m_viewportItem && m_viewportItem->renderReady()) {
            setRenderContextReady(true);
        }
    });
    connect(m_viewportItem, &VideoViewportItem::renderBackendKindChanged, this, [this](int kind) {
        setEmbeddedBackendKind(kind);
        emit backendChanged();
    });
    connect(m_viewportItem, &VideoViewportItem::statsChanged, this, [this]() {
        emit backendChanged();
    });
    connect(m_viewportItem, &VideoViewportItem::lowVramWarningChanged, this, [this](const QString &warning) {
        reportLowVramWarning(warning);
    });
    connect(this, &MpvPlayerController::playbackStateChanged, m_viewportItem, [this]() {
        if (m_viewportItem) m_viewportItem->setPausedState(paused());
    });
    connect(this, &MpvPlayerController::engineStateChanged, m_viewportItem, [this]() {
        if (m_viewportItem) m_viewportItem->attachMpvHandle(m_mpv);
    });
    m_viewportItem->attachMpvHandle(m_mpv);
    const QPointer<MpvPlayerController> owner(this);
    m_viewportItem->setMpvContextReadyCallback([owner](bool ready) {
        if (!owner || !owner->m_native) return;
        owner->m_native->mpvContextReady = ready;
        if (!ready && owner->m_viewportItem) owner->m_viewportItem->requestFrameUpdate();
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
    m_viewportItem->attachNativeBridge(m_native->bridge);
    if (m_viewportItem->renderReady()) {
        setRenderContextReady(true);
    }
}

QString MpvPlayerController::interopSyncMode() const {
    if (m_viewportItem) return m_viewportItem->interopSyncMode();
    return QStringLiteral("none");
}

int MpvPlayerController::fboCopiesPerFrame() const {
    if (m_viewportItem) return m_viewportItem->fboCopiesPerFrame();
    return 0;
}

uint64_t MpvPlayerController::decodedFrameCount() const {
#if LUMA_HAS_NATIVE_PLACEBO
    if (nativePlaybackSelected()) return m_native->engine->diagnostics().value(QStringLiteral("decodedFrames")).toULongLong();
#endif
    if (m_directHdrActive) return m_directLauncher->estimatedFrameNumber();
    const uint64_t rendered = m_presentedFrames.load(std::memory_order_relaxed);
    if (!m_mpv) return rendered;
    const uint64_t mpvCount = m_estimatedFrameNumber.load(std::memory_order_relaxed);
    return std::max(rendered, mpvCount);
}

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

VideoStreamSpec MpvPlayerController::buildCurrentVideoStreamSpec() const {
#if LUMA_HAS_NATIVE_PLACEBO
    if (nativePlaybackSelected()) return m_native->engine->currentStreamSpec();
#endif
    VideoStreamSpec spec;
    spec.codec = m_mediaInfo.value(QStringLiteral("videoCodec")).toString();
    spec.width = m_mediaInfo.value(QStringLiteral("width")).toInt();
    spec.height = m_mediaInfo.value(QStringLiteral("height")).toInt();
    const int bd = m_mediaInfo.value(QStringLiteral("bitDepth")).toInt();
    spec.bitDepth = (bd > 0) ? bd : 8;
    spec.pixelFormat = m_mediaInfo.value(QStringLiteral("pixelFormat")).toString();
    spec.fps = m_mediaInfo.value(QStringLiteral("fps")).toDouble();
    spec.primaries = m_mediaInfo.value(QStringLiteral("primaries")).toString();
    spec.gamma = m_mediaInfo.value(QStringLiteral("gamma")).toString();
    spec.hdrFormat = m_hdrFormatTag;
    spec.isHdr = m_mediaInfo.value(QStringLiteral("isHdr")).toBool();
    spec.hasDolbyVision = m_hdrFormatTag.contains(QStringLiteral("Dolby Vision"), Qt::CaseInsensitive);
    const double peak = m_mediaInfo.value(QStringLiteral("sigPeak")).toDouble();
    spec.sigPeak = (peak > 0.0) ? peak : 1.0;
    spec.maxCll = m_mediaInfo.value(QStringLiteral("maxCll")).toDouble();
    spec.maxFall = m_mediaInfo.value(QStringLiteral("maxFall")).toDouble();
    return spec;
}

ColorPipelineDecision MpvPlayerController::computeColorDecision(bool surfaceSupportsHdr) const {
    ColorDisplayInput disp = m_displayColor ? m_displayColor->toColorDisplayInput() : ColorDisplayInput{};
    if (!m_displayColor) {
        disp.isWayland = QGuiApplication::platformName().contains(QStringLiteral("wayland"), Qt::CaseInsensitive);
    }
    ColorUserSettings user;
    user.displayColorMode = m_displayColorMode;
    user.displayPrimaries = m_displayPrimaries;
    user.displayTrc = m_displayTrc;
    user.customIccPath = m_customIccPath;
    user.filmGamutMode = m_filmGamutMode;
    user.sourcePrimariesOverride = m_sourcePrimariesOverride;
    user.toneMapping = m_toneMapping;
    user.gamutMapping = m_gamutMode;
    user.sdrEscapeOverride = m_sdrEscapeOverride;
    user.sdrToHdrEnabled = m_sdrToHdrEnabled;
    user.sdrToHdrPeakNits = m_sdrToHdrPeak;
    user.hdrSubtitleDim = m_hdrSubtitleDim;
    const bool nativePlayback = nativePlaybackSelected();
    if (nativePlayback) {
        user.filmGamutMode = QStringLiteral("reference");
        user.sdrToHdrEnabled = false;
    }
    auto decision = ColorPipelineController::resolve(
        disp, buildCurrentVideoStreamSpec(), user,
        /*engineSupportsLibplacebo=*/m_directHdrActive || nativePlayback,
        surfaceSupportsHdr && !nativePlayback);
    if (nativePlayback && decision.iccProfilePath.isEmpty()) {
        decision.effectiveTargetPrimaries = QStringLiteral("bt.709");
        decision.targetTrc = decision.transfer = QStringLiteral("bt.1886");
        decision.shaderOutPrimariesIndex = ColorPipelineController::primariesToShaderIndex(decision.effectiveTargetPrimaries);
    }
    return decision;
}

void MpvPlayerController::applyHwDecRouting(const QString &codec) {
    if (nativePlaybackSelected()) return;
    const bool glRhiFallback = (qgetenv("QSG_RHI_BACKEND").trimmed().toLower() == "opengl")
                               || (m_embeddedBackendKind.load(std::memory_order_acquire) == 2);
    DecodePolicyRequest req;
    req.hwdecEnabled = m_hwdecEnabled;
    req.filterNeedsCpuFrames = isVsInterpolationActive();
    req.stream = buildCurrentVideoStreamSpec();
    if (!codec.isEmpty()) req.stream.codec = codec;

    if (m_directHdrActive) {
        req.renderApi = RenderApiTarget::VulkanNative;
    } else if (glRhiFallback) {
        req.renderApi = RenderApiTarget::OpenGlFallback;
    } else if (m_vulkan && m_vulkan->isSoftwareRasterizer()) {
        req.renderApi = RenderApiTarget::Software;
    } else {
        req.renderApi = RenderApiTarget::OpenGlInterop;
    }

    QString hwdecOpt;
    if (m_vulkan && m_vulkan->initialized()) {
        const DecodePlan plan = m_decodePolicy.selectForStream(m_vulkan->gpuCapabilities(), req);
        hwdecOpt = plan.mpvHwdecOption;
        m_hwdecReason = plan.reason;
    } else {
        const bool isNvidia = m_vulkan && m_vulkan->isNvidiaPrimary();
        const bool vkVideo = m_vulkan && (codec.isEmpty() ? m_vulkan->supportsVulkanVideo()
                                                          : m_vulkan->supportsVulkanVideoCodec(codec));
        const auto decision = HwDecRouter::computeEffectiveHwdec(
            m_hwdecEnabled,
            req.filterNeedsCpuFrames,
            m_directHdrActive ? RenderBackendMode::CinemaDirectWaylandVk : RenderBackendMode::EmbeddedQtGL,
            codec,
            isNvidia,
            vkVideo,
            glRhiFallback);
        hwdecOpt = decision.hwdecOption;
        m_hwdecReason = decision.reason;
    }

    applyHwdecOption(hwdecOpt);
}

void MpvPlayerController::setRenderContextReady(bool ready) {
    m_renderContextReady = ready;
    if (ready && m_renderReadyGuardTimer) {
        m_renderReadyGuardTimer->stop();
    }
    if (ready && nativeTransitionPending()) { continueNativeTransition(); return; }
    if (ready && m_session.hasPending() && !m_directHdrActive) {
        const std::optional<PlaybackSession::PendingRequest> pending = m_session.takePending();
        QScopedValueRollback<bool> keepQueue(m_preservingQueue, true);
        loadMedia(pending->target, pending->resumeSec, pending->title,
                  pending->httpHeaders, pending->sourceId, pending->liveStream,
                  pending->clipStartSec, pending->clipEndSec, pending->logicalPath);
    } else if (ready && m_session.pendingDirectReturnPos() >= 0.0 && !m_directHdrActive && m_mpv) {
        const double pos = m_session.pendingDirectReturnPos();
        m_session.clearPendingDirectReturnPos();
        const QByteArray sec = QByteArray::number(pos, 'f', 3);
        const char *cmd[] = {"seek", sec.constData(), "absolute", nullptr};
        mpv_command_async(m_mpv, 0, cmd);
        int pauseFlag = 0;
        mpv_set_property_async(m_mpv, 0, "pause", MPV_FORMAT_FLAG, &pauseFlag);
    }
}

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
    m_position = 0.0;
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
    if (m_directHdrActive) {
        stopDirectPlayback();
    }

    const PlaybackSession::Request req = makeSessionRequest(
        pathOrUrl, resumeSec, displayTitle, httpHeaders, sourceId, liveStream,
        clipStartSec, clipEndSec, logicalPath);
    resetSessionMetadata(false);
    m_position = std::max(0.0, req.resumeSec);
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
    if (pathOrUrl.trimmed().isEmpty()) {
        return;
    }

    ensureInitialized();
    if (!m_mpv) return;

    if (!consumeQueueLoadMatch(pathOrUrl, sourceId, clipStartSec, clipEndSec, logicalPath)) {
        resetQueueState();
    }
    flushProgress();
    clearPreQueuedEntries(false);
    cancelNativePlayback();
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
                m_position = std::max(0.0, req.resumeSec);
                m_lastError = resolved.error.isEmpty() ? QStringLiteral("无法解析远程媒体流") : resolved.error;
                emit mediaStateChanged();
                emit positionChanged();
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
            if (directHdr) launchCinemaDirectHdr();
            else if (!tryNativePlayback(effective)) loadMediaDirectToMpv(effective);
        });
    return true;
}

void MpvPlayerController::loadMediaDirectToMpv(const PlaybackSession::Request &req, bool preciseResume, std::optional<bool> paused) {
    if (!m_mpv) return;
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
    emit positionChanged();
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
    if (m_eofReached && !m_directHdrActive) {
        replayFromStart();
        return;
    }
    setPaused(!paused());
}

void MpvPlayerController::setPaused(bool pause) {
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
    if (m_directHdrActive) {
        m_directLauncher->setPausedAsync(pause);
        return;
    }
    if (!m_mpv) return;
    if (pause) {
        flushProgress();
    } else if (m_alsaDetachedForPause) {
        reattachAudioAfterPauseRelease();
    }
    int flag = pause ? 1 : 0;
    mpv_set_property_async(m_mpv, 0, "pause", MPV_FORMAT_FLAG, &flag);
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
    m_position = 0.0;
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
    emit positionChanged();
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
    m_eofReached = false;
    if (nativePlaybackSelected() || nativeTransitionPending()) {
        m_position = m_seekTarget = clamped;
        m_seekPending = true;
#if LUMA_HAS_NATIVE_PLACEBO
        if (nativePlaybackSelected()) m_native->engine->seekAbsolute(clamped);
#endif
        if (m_native->pendingNative) m_native->pendingNative->resumeSec = clamped;
        if (m_native->pendingMpv) m_native->pendingMpv->resumeSec = clamped;
        if (m_native->startingMpv) deferNativeUnsupported(QStringLiteral("seek during fallback"), [this, clamped] { seekAbsolute(clamped); });
        emit seekPendingChanged();
        emit positionChanged();
        return;
    }
    if (m_directHdrActive) {
        m_directLauncher->seekAbsoluteAsync(mpvTarget);
        m_position = clamped;
        emit positionChanged();
        return;
    }
    if (!m_mpv) return;
    clearPreQueuedEntries(true);
    m_seekTarget = clamped;
    if (!m_seekPending) {
        m_seekPending = true;
        emit seekPendingChanged();
    } else {
        emit seekPendingChanged();
    }
    if (m_seekPendingGuardTimer) {
        m_seekPendingGuardTimer->start();
    }
    const QByteArray sec = QByteArray::number(mpvTarget, 'f', 3);
    const char *cmd[] = {"seek", sec.constData(), "absolute", nullptr};
    mpv_command_async(m_mpv, 0, cmd);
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
    m_eofReached = false;
    if (m_directHdrActive) {
        m_directLauncher->seekRelativeAsync(deltaSeconds);
        showOsd(deltaSeconds >= 0 ? QStringLiteral("快进 %1 秒").arg(static_cast<int>(std::round(deltaSeconds)))
                                  : QStringLiteral("后退 %1 秒").arg(static_cast<int>(std::round(-deltaSeconds))));
        return;
    }
    if (!m_mpv) return;
    clearPreQueuedEntries(true);
    const QByteArray sec = QByteArray::number(deltaSeconds, 'f', 3);
    const char *cmd[] = {"seek", sec.constData(), "relative", nullptr};
    mpv_command_async(m_mpv, 0, cmd);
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
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("frame-step")});
        showOsd(QStringLiteral("下一帧"));
        return;
    }
    if (!m_mpv) return;
    const char *cmd[] = {"frame-step", nullptr};
    mpv_command_async(m_mpv, 0, cmd);
    showOsd(QStringLiteral("下一帧"));
}

void MpvPlayerController::frameBackStep() {
    if (deferNativeUnsupported(QStringLiteral("reverse frame step"), [this] { frameBackStep(); })) return;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("frame-back-step")});
        showOsd(QStringLiteral("上一帧"));
        return;
    }
    if (!m_mpv) return;
    const char *cmd[] = {"frame-back-step", nullptr};
    mpv_command_async(m_mpv, 0, cmd);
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
    if (m_directHdrActive) {
        m_directLauncher->setVolumeAsync(vol);
        if (m_muted && vol > 0.0) {
            m_muted = false;
            m_directLauncher->setMutedAsync(false);
        }
    } else if (m_mpv) {
        if (m_muted && vol > 0.0) {
            int unmute = 0;
            mpv_set_property_async(m_mpv, 0, "mute", MPV_FORMAT_FLAG, &unmute);
        }
        mpv_set_property_async(m_mpv, 0, "volume", MPV_FORMAT_DOUBLE, &vol);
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
    if (m_directHdrActive) {
        m_directLauncher->setMutedAsync(mute);
    } else if (m_mpv) {
        int flag = mute ? 1 : 0;
        mpv_set_property_async(m_mpv, 0, "mute", MPV_FORMAT_FLAG, &flag);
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
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("replaygain"), m_replayGainMode});
    } else if (m_mpv) {
        mpvSetStringAsync("replaygain", m_replayGainMode);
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
    if (m_directHdrActive) {
        m_directLauncher->setSpeedAsync(spd);
    } else if (m_mpv) {
        mpv_set_property_async(m_mpv, 0, "speed", MPV_FORMAT_DOUBLE, &spd);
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

void MpvPlayerController::selectAudioTrack(int trackId) {
#if LUMA_HAS_NATIVE_PLACEBO
    if (nativePlaybackSelected()) {
        if (trackId < 0 || trackId > m_audioTracks.size()) return;
        const int stream = trackId == 0 ? -1 : m_audioTracks[trackId - 1].toMap().value(QStringLiteral("nativeStreamIndex")).toInt();
        if (!m_native->engine->selectAudioTrack(stream)) {
            m_native->pendingAudioSelection = trackId;
            deferNativeUnsupported(QStringLiteral("audio track"), [this, trackId] { selectAudioTrack(trackId); });
            return;
        }
        m_activeAudioTrack = trackId;
        emit tracksChanged();
        return;
    }
#endif
    if (trackId < 0 || trackId > m_audioTracks.size()) return;
    if (nativeTransitionPending()) {
        const int nativeStream = trackId == 0 ? -1
            : m_audioTracks[trackId - 1].toMap().value(QStringLiteral("nativeStreamIndex")).toInt();
        deferNativeUnsupported(QStringLiteral("audio track"), [this, nativeStream] {
            selectAudioTrack(nativeStream < 0 ? 0 : mpvTrackIdForNativeStream(m_audioTracks, nativeStream));
        });
        return;
    }
    if (trackId == m_activeAudioTrack) return;
    if (deferNativeUnsupported(QStringLiteral("audio track"), [this, trackId] { selectAudioTrack(trackId); })) return;
    if (m_directHdrActive) {
        if (trackId <= 0) m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("aid"), QStringLiteral("no")});
        else m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("aid"), trackId});
        m_activeAudioTrack = std::max(0, trackId);
        emit tracksChanged();
        showOsd(trackId <= 0 ? QStringLiteral("已关闭音轨") : QStringLiteral("音轨 #%1").arg(trackId));
        return;
    }
    if (!m_mpv) return;
    m_activeAudioTrack = std::max(0, trackId);
    const QByteArray idStr = trackId <= 0 ? QByteArray("no") : QByteArray::number(trackId);
    mpvSetStringAsync("aid", idStr);
    if (trackId <= 0) {
        m_activeAudioTrack = 0;
        emit tracksChanged();
    }
    showOsd(trackId <= 0 ? QStringLiteral("已关闭音轨") : QStringLiteral("音轨 #%1").arg(trackId));
}

void MpvPlayerController::selectSubtitleTrack(int trackId) {
#if LUMA_HAS_NATIVE_PLACEBO
    if (nativePlaybackSelected()) {
        if (trackId < 0 || trackId > m_subtitleTracks.size()) return;
        const int stream = trackId == 0 ? -1 : m_subtitleTracks[trackId - 1].toMap().value(QStringLiteral("nativeStreamIndex")).toInt();
        if (!m_native->engine->selectSubtitleTrack(stream)) {
            m_native->pendingSubtitleSelection = trackId;
            deferNativeUnsupported(QStringLiteral("subtitle track"), [this, trackId] { selectSubtitleTrack(trackId); });
            return;
        }
        m_activeSubtitleTrack = trackId;
        emit tracksChanged();
        return;
    }
#endif
    if (trackId < 0 || trackId > m_subtitleTracks.size()) return;
    if (nativeTransitionPending()) {
        const int nativeStream = trackId == 0 ? -1
            : m_subtitleTracks[trackId - 1].toMap().value(QStringLiteral("nativeStreamIndex")).toInt();
        deferNativeUnsupported(QStringLiteral("subtitle track"), [this, nativeStream] {
            selectSubtitleTrack(nativeStream < 0 ? 0 : mpvTrackIdForNativeStream(m_subtitleTracks, nativeStream));
        });
        return;
    }
    if (trackId == m_activeSubtitleTrack) return;
    if (deferNativeUnsupported(QStringLiteral("subtitle track"), [this, trackId] { selectSubtitleTrack(trackId); })) return;
    if (m_directHdrActive) {
        if (trackId <= 0) m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("sid"), QStringLiteral("no")});
        else m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("sid"), trackId});
        m_activeSubtitleTrack = std::max(0, trackId);
        emit tracksChanged();
        showOsd(trackId <= 0 ? QStringLiteral("字幕已关闭") : QStringLiteral("字幕 #%1").arg(trackId));
        return;
    }
    if (!m_mpv) return;
    m_activeSubtitleTrack = std::max(0, trackId);
    const QByteArray idStr = trackId <= 0 ? QByteArray("no") : QByteArray::number(trackId);
    mpvSetStringAsync("sid", idStr);
    if (trackId <= 0) {
        m_activeSubtitleTrack = 0;
        emit tracksChanged();
    }
    showOsd(trackId <= 0 ? QStringLiteral("字幕已关闭") : QStringLiteral("字幕 #%1").arg(trackId));
}

void MpvPlayerController::selectSecondarySubtitleTrack(int trackId) {
    if (deferNativeUnsupported(QStringLiteral("secondary subtitles"), [this, trackId] { selectSecondarySubtitleTrack(trackId); })) return;
    if (m_directHdrActive) {
        if (trackId <= 0) m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("secondary-sid"), QStringLiteral("no")});
        else m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("secondary-sid"), trackId});
        m_secondarySubtitleTrack = std::max(0, trackId);
        emit tracksChanged();
        showOsd(trackId <= 0 ? QStringLiteral("双字幕已关闭") : QStringLiteral("第二字幕 #%1").arg(trackId));
        return;
    }
    if (!m_mpv) return;
    const QByteArray idStr = trackId <= 0 ? QByteArray("no") : QByteArray::number(trackId);
    mpvSetStringAsync("secondary-sid", idStr);
    if (trackId <= 0) {
        m_secondarySubtitleTrack = 0;
        emit tracksChanged();
    }
    showOsd(trackId <= 0 ? QStringLiteral("双字幕已关闭") : QStringLiteral("第二字幕 #%1").arg(trackId));
}

void MpvPlayerController::addExternalSubtitle(const QString &path, bool asSecondary) {
    if (deferNativeUnsupported(QStringLiteral("external subtitles"), [this, path, asSecondary] { addExternalSubtitle(path, asSecondary); })) return;
    if (path.trimmed().isEmpty()) return;
    QString target = path.trimmed();
    if (target.startsWith(QStringLiteral("file://"))) {
        target = QUrl(target).toLocalFile();
    }
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{
            QStringLiteral("sub-add"),
            target,
            asSecondary ? QStringLiteral("auto") : QStringLiteral("select"),
        });
        showOsd(asSecondary
                    ? QStringLiteral("已加载第二字幕：%1").arg(QFileInfo(target).fileName())
                    : QStringLiteral("已加载外挂字幕：%1").arg(QFileInfo(target).fileName()));
        return;
    }
    if (!m_mpv) return;
    QSet<int> prevIds;
    if (asSecondary) {
        for (const QVariant &v : m_subtitleTracks) {
            const int id = v.toMap().value(QStringLiteral("id")).toInt();
            if (id > 0) prevIds.insert(id);
        }
    }
    const QByteArray utf8 = target.toUtf8();
    const char *flags = asSecondary ? "auto" : "select";
    const char *cmd[] = {"sub-add", utf8.constData(), flags, nullptr};
    mpv_command_async(m_mpv, 0, cmd);
    QTimer::singleShot(250, this, [this, target, asSecondary, prevIds]() {
        refreshTracksAndChapters();
        if (!asSecondary) return;
        int matchedId = 0;
        int newestId = 0;
        for (const QVariant &v : m_subtitleTracks) {
            const QVariantMap m = v.toMap();
            const int id = m.value(QStringLiteral("id")).toInt();
            if (id <= 0) continue;
            const QString extFile = m.value(QStringLiteral("external-filename")).toString();
            if (!extFile.isEmpty() && extFile == target) {
                matchedId = id;
            }
            if (!prevIds.contains(id) && id > newestId) {
                newestId = id;
            }
        }
        const int chosen = matchedId > 0 ? matchedId : newestId;
        if (chosen > 0 && chosen != m_activeSubtitleTrack) {
            selectSecondarySubtitleTrack(chosen);
        }
    });
    showOsd(asSecondary
                ? QStringLiteral("已加载第二字幕：%1").arg(QFileInfo(target).fileName())
                : QStringLiteral("已加载外挂字幕：%1").arg(QFileInfo(target).fileName()));
}

void MpvPlayerController::setSubDelay(double sec) {
    const double clamped = std::clamp(sec, -30.0, 30.0);
    if (qFuzzyCompare(m_subDelay + 100.0, clamped + 100.0)) return;
    if (deferNativeUnsupported(QStringLiteral("subtitle timing offset"), [this, clamped] { setSubDelay(clamped); })) return;
    m_subDelay = clamped;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("sub-delay"), m_subDelay});
    } else if (m_mpv) {
        mpv_set_property_async(m_mpv, 0, "sub-delay", MPV_FORMAT_DOUBLE, &m_subDelay);
    }
    emit timingOffsetChanged();
    showOsd(QStringLiteral("字幕延迟 %1s").arg(m_subDelay, 0, 'f', 1));
}

void MpvPlayerController::adjustSubDelay(double delta) { setSubDelay(m_subDelay + delta); }

void MpvPlayerController::setAudioDelay(double sec) {
    const double clamped = std::clamp(sec, -10.0, 10.0);
    if (qFuzzyCompare(m_audioDelay + 100.0, clamped + 100.0)) return;
    if (deferNativeUnsupported(QStringLiteral("audio timing offset"), [this, clamped] { setAudioDelay(clamped); })) return;
    m_audioDelay = clamped;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("audio-delay"), m_audioDelay});
    } else if (m_mpv) {
        mpv_set_property_async(m_mpv, 0, "audio-delay", MPV_FORMAT_DOUBLE, &m_audioDelay);
    }
    emit timingOffsetChanged();
    showOsd(QStringLiteral("音频延迟 %1ms").arg(static_cast<int>(std::round(m_audioDelay * 1000.0))));
}

void MpvPlayerController::adjustAudioDelay(double delta) { setAudioDelay(m_audioDelay + delta); }

void MpvPlayerController::setSubScale(double scale) {
    const double clamped = std::clamp(scale, 0.4, 2.5);
    if (qFuzzyCompare(m_subScale, clamped)) return;
    if (deferNativeUnsupported(QStringLiteral("subtitle scale"), [this, clamped] { setSubScale(clamped); })) return;
    m_subScale = clamped;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("sub-scale"), m_subScale});
    } else if (m_mpv) {
        mpv_set_property_async(m_mpv, 0, "sub-scale", MPV_FORMAT_DOUBLE, &m_subScale);
    }
    emit timingOffsetChanged();
    showOsd(QStringLiteral("字幕缩放 %1%").arg(static_cast<int>(std::round(m_subScale * 100.0))));
}

void MpvPlayerController::setSubPos(int pos) {
    const int clamped = std::clamp(pos, 10, 100);
    if (m_subPos == clamped) return;
    if (deferNativeUnsupported(QStringLiteral("subtitle position"), [this, clamped] { setSubPos(clamped); })) return;
    m_subPos = clamped;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("sub-pos"), m_subPos});
    } else if (m_mpv) {
        int64_t v = m_subPos;
        mpv_set_property_async(m_mpv, 0, "sub-pos", MPV_FORMAT_INT64, &v);
    }
    emit timingOffsetChanged();
}

void MpvPlayerController::setSubFont(const QString &fontFamily) {
    if (m_subFont == fontFamily) return;
    if (deferNativeUnsupported(QStringLiteral("subtitle font"), [this, fontFamily] { setSubFont(fontFamily); })) return;
    m_subFont = fontFamily;
    applySubtitleStyle();
    emit timingOffsetChanged();
}

void MpvPlayerController::setSubColor(const QString &hexColor) {
    const QString normalized = hexColor.trimmed();
    if (m_subColor == normalized || normalized.isEmpty()) return;
    if (deferNativeUnsupported(QStringLiteral("subtitle color"), [this, normalized] { setSubColor(normalized); })) return;
    m_subColor = normalized;
    applySubtitleStyle();
    emit timingOffsetChanged();
}

void MpvPlayerController::setSubBorderSize(double px) {
    const double clamped = std::clamp(px, 0.0, 6.0);
    if (qFuzzyCompare(m_subBorderSize + 1.0, clamped + 1.0)) return;
    if (deferNativeUnsupported(QStringLiteral("subtitle border style"), [this, clamped] { setSubBorderSize(clamped); })) return;
    m_subBorderSize = clamped;
    applySubtitleStyle();
    emit timingOffsetChanged();
}

void MpvPlayerController::setSubBgOpacity(double opacity) {
    const double clamped = std::clamp(opacity, 0.0, 0.9);
    if (qFuzzyCompare(m_subBgOpacity + 1.0, clamped + 1.0)) return;
    if (deferNativeUnsupported(QStringLiteral("subtitle background style"), [this, clamped] { setSubBgOpacity(clamped); })) return;
    m_subBgOpacity = clamped;
    applySubtitleStyle();
    emit timingOffsetChanged();
}

void MpvPlayerController::setSubAssPreserve(bool preserve) {
    if (m_subAssPreserve == preserve) return;
    if (deferNativeUnsupported(QStringLiteral("ASS subtitle style override"), [this, preserve] { setSubAssPreserve(preserve); })) return;
    m_subAssPreserve = preserve;
    applySubtitleStyle();
    emit timingOffsetChanged();
    showOsd(preserve ? QStringLiteral("ASS 特效字幕：保留原样") : QStringLiteral("ASS 字幕：套用自定义样式"));
}

void MpvPlayerController::setSecondarySubPos(const QString &posMode) {
    if (m_secondarySubPos == posMode) return;
    if (deferNativeUnsupported(QStringLiteral("secondary subtitle position"), [this, posMode] { setSecondarySubPos(posMode); })) return;
    m_secondarySubPos = posMode;
    applySubtitleStyle();
    emit timingOffsetChanged();
}

void MpvPlayerController::setSeekStepSec(int sec) {
    const int clamped = std::clamp(sec, 2, 120);
    if (m_seekStepSec == clamped) return;
    m_seekStepSec = clamped;
    emit timingOffsetChanged();
}

void MpvPlayerController::setAspectMode(const QString &mode) {
    if (m_aspectMode == mode) return;
    if (deferNativeUnsupported(QStringLiteral("aspect mode"), [this, mode] { setAspectMode(mode); })) return;
    m_aspectMode = mode;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("keepaspect"), mode != QStringLiteral("stretch")});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("video-unscaled"), mode == QStringLiteral("1:1")});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("panscan"), mode == QStringLiteral("fill") ? 1.0 : 0.0});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("video-aspect-override"),
            (mode == QStringLiteral("auto") || mode == QStringLiteral("fill") || mode == QStringLiteral("stretch") || mode == QStringLiteral("1:1"))
                ? QStringLiteral("-1") : mode});
    } else if (m_mpv) {
        mpvSetStringAsync("keepaspect", "yes");
        mpvSetStringAsync("video-unscaled", "no");
        if (mode == QStringLiteral("auto")) {
            mpvSetStringAsync("video-aspect-override", "-1");
            mpvSetStringAsync("panscan", "0");
        } else if (mode == QStringLiteral("fill")) {
            mpvSetStringAsync("video-aspect-override", "-1");
            mpvSetStringAsync("panscan", "1");
        } else if (mode == QStringLiteral("stretch")) {
            mpvSetStringAsync("keepaspect", "no");
            mpvSetStringAsync("panscan", "0");
        } else if (mode == QStringLiteral("1:1")) {
            mpvSetStringAsync("video-unscaled", "yes");
            mpvSetStringAsync("panscan", "0");
        } else {
            mpvSetStringAsync("panscan", "0");
            mpvSetStringAsync("video-aspect-override", mode);
        }
    }
    emit pictureChanged();
    showOsd(QStringLiteral("画面比例：%1").arg(mode));
}

void MpvPlayerController::setVideoZoom(double zoom) {
    const double clamped = std::clamp(zoom, -0.5, 1.5);
    if (qFuzzyCompare(m_videoZoom + 2.0, clamped + 2.0)) return;
    if (deferNativeUnsupported(QStringLiteral("video zoom"), [this, clamped] { setVideoZoom(clamped); })) return;
    m_videoZoom = clamped;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("video-zoom"), m_videoZoom});
    } else if (m_mpv) {
        mpv_set_property_async(m_mpv, 0, "video-zoom", MPV_FORMAT_DOUBLE, &m_videoZoom);
    }
    emit pictureChanged();
    showOsd(QStringLiteral("画面缩放 %1%").arg(static_cast<int>(std::round(std::pow(2.0, m_videoZoom) * 100.0))));
}

void MpvPlayerController::setVideoRotate(int deg) {
    const int norm = ((deg % 360) + 360) % 360;
    if (m_videoRotate == norm) return;
    if (deferNativeUnsupported(QStringLiteral("video rotation"), [this, norm] { setVideoRotate(norm); })) return;
    m_videoRotate = norm;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("video-rotate"), m_videoRotate});
    } else if (m_mpv) {
        mpvSetStringAsync("video-rotate", QByteArray::number(m_videoRotate));
    }
    emit pictureChanged();
    showOsd(QStringLiteral("画面旋转 %1°").arg(m_videoRotate));
}

bool MpvPlayerController::rifeEmbeddedSupported() const {
    return m_rifeAvailable && qEnvironmentVariableIntValue("LUMA_ALLOW_EMBEDDED_RIFE") == 1;
}

void MpvPlayerController::setScreenshotFormat(const QString &fmt) {
    const QString norm = (fmt == QStringLiteral("webp") || fmt == QStringLiteral("jxl")) ? fmt : QStringLiteral("png");
    if (m_screenshotFormat == norm) return;
    m_screenshotFormat = norm;
    emit playbackStateChanged();
}

void MpvPlayerController::setScreenshotDir(const QString &dir) {
    const QString clean = dir.trimmed();
    if (m_screenshotDir == clean) return;
    m_screenshotDir = clean;
    emit playbackStateChanged();
}

void MpvPlayerController::setDeinterlace(bool enabled) {
    if (m_deinterlace == enabled) return;
    if (enabled && deferNativeUnsupported(QStringLiteral("deinterlacing"), [this, enabled] { setDeinterlace(enabled); })) return;
    m_deinterlace = enabled;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("deinterlace"), enabled ? QStringLiteral("yes") : QStringLiteral("no")});
    } else if (m_mpv) {
        mpvSetStringAsync("deinterlace", enabled ? "yes" : "no");
    }
    emit pictureChanged();
    showOsd(enabled ? QStringLiteral("硬件去交错已开启") : QStringLiteral("硬件去交错已关闭"));
}

void MpvPlayerController::setBrightness(int v) {
    const int c = std::clamp(v, -100, 100);
    if (m_brightness == c) return;
    if (deferNativeUnsupported(QStringLiteral("brightness adjustment"), [this, c] { setBrightness(c); })) return;
    m_brightness = c;
    if (m_directHdrActive) m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("brightness"), c});
    else if (m_mpv) mpvSetStringAsync("brightness", QByteArray::number(c));
    emit pictureChanged();
}

void MpvPlayerController::setContrast(int v) {
    const int c = std::clamp(v, -100, 100);
    if (m_contrast == c) return;
    if (deferNativeUnsupported(QStringLiteral("contrast adjustment"), [this, c] { setContrast(c); })) return;
    m_contrast = c;
    if (m_directHdrActive) m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("contrast"), c});
    else if (m_mpv) mpvSetStringAsync("contrast", QByteArray::number(c));
    emit pictureChanged();
}

void MpvPlayerController::setSaturation(int v) {
    const int c = std::clamp(v, -100, 100);
    if (m_saturation == c) return;
    if (deferNativeUnsupported(QStringLiteral("saturation adjustment"), [this, c] { setSaturation(c); })) return;
    m_saturation = c;
    if (m_directHdrActive) m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("saturation"), c});
    else if (m_mpv) mpvSetStringAsync("saturation", QByteArray::number(c));
    emit pictureChanged();
}

void MpvPlayerController::setHue(int v) {
    const int c = std::clamp(v, -100, 100);
    if (m_hue == c) return;
    if (deferNativeUnsupported(QStringLiteral("hue adjustment"), [this, c] { setHue(c); })) return;
    m_hue = c;
    if (m_directHdrActive) m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("hue"), c});
    else if (m_mpv) mpvSetStringAsync("hue", QByteArray::number(c));
    emit pictureChanged();
}

void MpvPlayerController::setGammaAdjust(int v) {
    const int c = std::clamp(v, -100, 100);
    if (m_gammaAdjust == c) return;
    if (deferNativeUnsupported(QStringLiteral("gamma adjustment"), [this, c] { setGammaAdjust(c); })) return;
    m_gammaAdjust = c;
    if (m_directHdrActive) m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("gamma"), c});
    else if (m_mpv) mpvSetStringAsync("gamma", QByteArray::number(c));
    emit pictureChanged();
}

void MpvPlayerController::resetPictureAdjustments() {
    setBrightness(0);
    setContrast(0);
    setSaturation(0);
    setHue(0);
    setGammaAdjust(0);
    showOsd(QStringLiteral("画面基础参数已重置"));
}

void MpvPlayerController::frameStepForward() {
    if (!hasMedia() || m_isLiveStream) return;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("frame-step")});
    } else if (m_mpv) {
        const char *cmd[] = {"frame-step", nullptr};
        mpv_command_async(m_mpv, 0, cmd);
    }
    showOsd(QStringLiteral("逐帧前进 +1 帧"));
}

void MpvPlayerController::frameStepBackward() {
    if (!hasMedia() || m_isLiveStream) return;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("frame-back-step")});
    } else if (m_mpv) {
        const char *cmd[] = {"frame-back-step", nullptr};
        mpv_command_async(m_mpv, 0, cmd);
    }
    showOsd(QStringLiteral("逐帧后退 -1 帧"));
}

void MpvPlayerController::setSubCodepage(const QString &cp) {
    const QString clean = cp.trimmed().isEmpty() ? QStringLiteral("auto") : cp.trimmed();
    if (m_subCodepage == clean) return;
    if (deferNativeUnsupported(QStringLiteral("subtitle codepage"), [this, clean] { setSubCodepage(clean); })) return;
    m_subCodepage = clean;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("sub-codepage"), m_subCodepage});
    } else if (m_mpv) {
        mpvSetStringAsync("sub-codepage", m_subCodepage);
        const char *reloadCmd[] = {"sub-reload", nullptr};
        mpv_command_async(m_mpv, 0, reloadCmd);
    }
    emit timingOffsetChanged();
    showOsd(QStringLiteral("字幕编码：%1").arg(m_subCodepage));
}

void MpvPlayerController::setPreferredAudioLang(const QString &langs) {
    const QString clean = langs.trimmed().isEmpty() ? QStringLiteral("ja,jpn,zh,chi,en,eng") : langs.trimmed();
    if (m_preferredAudioLang == clean) return;
    if (deferNativeUnsupported(QStringLiteral("preferred audio language"), [this, clean] { setPreferredAudioLang(clean); })) return;
    m_preferredAudioLang = clean;
    if (m_mpv) mpvSetStringAsync("alang", m_preferredAudioLang);
    emit audioStateChanged();
}

void MpvPlayerController::setPreferredSubLang(const QString &langs) {
    const QString clean = langs.trimmed().isEmpty() ? QStringLiteral("zh,chi,chs,cht,zho,en,eng") : langs.trimmed();
    if (m_preferredSubLang == clean) return;
    if (deferNativeUnsupported(QStringLiteral("preferred subtitle language"), [this, clean] { setPreferredSubLang(clean); })) return;
    m_preferredSubLang = clean;
    if (m_mpv) mpvSetStringAsync("slang", m_preferredSubLang);
    emit timingOffsetChanged();
}

void MpvPlayerController::setLocalCacheMB(int mb) {
    const int c = std::clamp(mb, 16, 512);
    if (m_localCacheMB == c) return;
    m_localCacheMB = c;
    if (m_mpv && !m_session.request().target.contains(QStringLiteral("://"))) {
        mpvSetStringAsync("demuxer-max-bytes", QStringLiteral("%1MiB").arg(c));
    }
    emit playbackStateChanged();
}

void MpvPlayerController::setRemoteCacheMB(int mb) {
    const int c = std::clamp(mb, 32, 1024);
    if (m_remoteCacheMB == c) return;
    m_remoteCacheMB = c;
    if (m_mpv && m_session.request().target.contains(QStringLiteral("://"))) {
        mpvSetStringAsync("demuxer-max-bytes", QStringLiteral("%1MiB").arg(c));
    }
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

void MpvPlayerController::prevChapter() {
    if (nativePlaybackSelected()) { selectChapter(std::max(0, m_chapterIndex - 1)); return; }
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("add"), QStringLiteral("chapter"), -1});
        showOsd(QStringLiteral("上一章节"));
        return;
    }
    if (!m_mpv) return;
    if (m_chapters.size() > 1) {
        const char *cmd[] = {"add", "chapter", "-1", nullptr};
        mpv_command_async(m_mpv, 0, cmd);
        showOsd(QStringLiteral("上一章节"));
    } else if (!playPrevInQueue()) {
        seekRelative(-30.0);
    }
}

void MpvPlayerController::nextChapter() {
    if (nativePlaybackSelected()) { selectChapter(std::min(static_cast<int>(m_chapters.size()) - 1, m_chapterIndex + 1)); return; }
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("add"), QStringLiteral("chapter"), 1});
        showOsd(QStringLiteral("下一章节"));
        return;
    }
    if (!m_mpv) return;
    if (m_chapters.size() > 1) {
        const char *cmd[] = {"add", "chapter", "1", nullptr};
        mpv_command_async(m_mpv, 0, cmd);
        showOsd(QStringLiteral("下一章节"));
    } else if (!playNextInQueue()) {
        seekRelative(30.0);
    }
}

void MpvPlayerController::selectChapter(int index) {
    if (nativePlaybackSelected()) {
        if (index >= 0 && index < m_chapters.size()) {
            m_chapterIndex = index;
            seekAbsolute(m_chapters[index].toMap().value(QStringLiteral("time")).toDouble());
        }
        return;
    }
    if (m_directHdrActive) {
        if (index >= 0) {
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("chapter"), index});
        }
        return;
    }
    if (!m_mpv || index < 0 || index >= m_chapters.size()) return;
    int64_t idx = index;
    mpv_set_property_async(m_mpv, 0, "chapter", MPV_FORMAT_INT64, &idx);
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

QString MpvPlayerController::currentSubtitleText() const {
    if (!m_mpv || m_directHdrActive) return QString();
    return m_currentSubtitleText;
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

    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("screenshot-to-file"), target, QStringLiteral("subtitles")});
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

QString MpvPlayerController::buildDirectShaderOpts() const {
    const QString effGamma = !m_directOutGamma.isEmpty()
                                 ? m_directOutGamma.toLower()
                                 : m_mediaInfo.value(QStringLiteral("gamma")).toString().toLower();
    const QString effPrim = !m_directOutPrimaries.isEmpty()
                                ? m_directOutPrimaries.toLower()
                                : effectiveTargetPrimaries().toLower();
    double outTransfer = 0.0; // 0 = SDR BT.1886, 1 = PQ ST.2084, 2 = HLG ARIB STD-B67
    if (effGamma == QStringLiteral("pq")) outTransfer = 1.0;
    else if (effGamma == QStringLiteral("hlg")) outTransfer = 2.0;

    const double outPrimaries = static_cast<double>(DisplayColorProbe::gamutToShaderIndex(effPrim));
    const double targetPeakNits = (m_directOutMaxLuma > 50.0)
                                      ? std::clamp(m_directOutMaxLuma, 100.0, 10000.0)
                                      : ((outTransfer > 0.5) ? 1000.0 : 203.0);

    // Avoid double SDR->HDR boosting: when Direct HDR inverse-tone-mapping is active, mpv itself handles HDR expansion!
    const bool mpvInverseTmActive = m_directHdrActive && !m_mediaInfo.value(QStringLiteral("isHdr")).toBool() && m_sdrToHdrEnabled;
    const double sdrBoostVal = (m_sdrToHdrEnabled && !mpvInverseTmActive && outTransfer < 0.5)
                                   ? (static_cast<double>(m_sdrToHdrPeak) / 1000.0)
                                   : 0.0;

    QStringList opts;
    opts << QStringLiteral("abActive=%1").arg(m_abSplitEnabled ? 1.0 : 0.0, 0, 'f', 1)
         << QStringLiteral("abSplitX=%1").arg(m_abSplitPos, 0, 'f', 4)
         << QStringLiteral("toneLift=%1").arg(toneLiftFactor(), 0, 'f', 3)
         << QStringLiteral("casStrength=%1").arg(effectiveEnhanceStrength(), 0, 'f', 3)
         << QStringLiteral("sdrBoost=%1").arg(sdrBoostVal, 0, 'f', 3)
         << QStringLiteral("hdrSat=%1").arg(static_cast<double>(m_hdrSaturation) / 100.0, 0, 'f', 3)
         << QStringLiteral("haMode=%1").arg(static_cast<double>(m_hdrAnalysisMode), 0, 'f', 1)
         << QStringLiteral("outTransfer=%1").arg(outTransfer, 0, 'f', 1)
         << QStringLiteral("outPrimaries=%1").arg(outPrimaries, 0, 'f', 1)
         << QStringLiteral("targetPeakNits=%1").arg(targetPeakNits, 0, 'f', 1)
         << QStringLiteral("vidX=%1").arg(m_videoRect.x(), 0, 'f', 4)
         << QStringLiteral("vidY=%1").arg(m_videoRect.y(), 0, 'f', 4)
         << QStringLiteral("vidW=%1").arg(m_videoRect.width(), 0, 'f', 4)
         << QStringLiteral("vidH=%1").arg(m_videoRect.height(), 0, 'f', 4);
    return opts.join(QLatin1Char(','));
}

void MpvPlayerController::launchCinemaDirectHdr() {
    if (deferNativeUnsupported(QStringLiteral("external Direct HDR"), [this] { launchCinemaDirectHdr(); })) return;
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
    p.supportsVulkanVideo = m_vulkan && m_vulkan->supportsVulkanVideoCodec(vCodec);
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
    const QString effectiveInterp = DirectHdrLauncher::effectiveInterpolationMode(
        m_interpolationMode, m_rifeAvailable, m_nvofAvailable, m_mvtoolsAvailable,
        qEnvironmentVariableIntValue("LUMA_DIRECT_HDR_VS_INTERP") == 1);
    if (effectiveInterp != m_interpolationMode) {
        qInfo().noquote() << "[LumaCinema DirectHDR] interpolation fallback" << m_interpolationMode
                          << "->" << effectiveInterp
                          << "(VapourSynth interp pre-filters entire GOP on seek; opt in via LUMA_DIRECT_HDR_VS_INTERP=1)";
    }
    p.interpolationMode = effectiveInterp;
    p.interpScriptFile.clear();
    p.interpColorUserData.clear();
    if (effectiveInterp == QStringLiteral("rife") && m_rifeAvailable) {
        p.interpScriptFile = shaderPath(QStringLiteral("luma_rife_interp.vpy"));
        p.interpColorUserData = buildH273ColorUserData();
    } else if (effectiveInterp == QStringLiteral("nvof") && m_nvofAvailable) {
        p.interpScriptFile = shaderPath(QStringLiteral("luma_nvof_interp.vpy"));
        p.interpColorUserData = buildH273ColorUserData();
        p.nvofPluginPath = resolveNvofPluginPath();
    } else if (effectiveInterp == QStringLiteral("mvtools") && m_mvtoolsAvailable) {
        p.interpScriptFile = shaderPath(QStringLiteral("luma_mvtools_interp.vpy"));
        p.interpColorUserData = buildH273ColorUserData();
    }
    // Use REAL hardware VkPhysicalDeviceShaderIntegerDotProductFeatures probe (ZERO blind guessing!)
    p.presetShaderFiles = resolvePresetShaderPaths(m_vulkan && m_vulkan->dp4aSupported());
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

    m_directLauncher->launch(p);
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

void MpvPlayerController::applyCinemaToneCurve() {
    if (nativePlaybackSelected()) {
        if (m_toneMode != QLatin1String("standard") && m_toneMode != QLatin1String("detail")) {
            requestNativeFallback(QStringLiteral("tone mode '%1' requires mpv").arg(m_toneMode));
        } else {
            applyNativeRenderSettings();
        }
        return;
    }
    const double knee = (m_toneMode == QStringLiteral("detail")) ? 1.6 : 1.0;
    const double contrast = (m_toneMode == QStringLiteral("detail")) ? 0.3 : 0.0;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("tone-mapping"), m_toneMapping});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("tone-mapping-knee-offset"), knee});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("hdr-contrast-recovery"), contrast});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("gamut-mapping-mode"), m_gamutMode});
    }
    if (!m_mpv) return;
    // Embedded vo=libmpv (vo_gpu) does not implement libplacebo-only 'spline'/'st2094-40'/'perceptual';
    // map them cleanly to vo_gpu's closest perceptual equivalents (Direct HDR keeps native libplacebo values).
    const QString voGpuTm = (m_toneMapping == QStringLiteral("spline") || m_toneMapping == QStringLiteral("st2094-40"))
                                ? QStringLiteral("bt.2390")
                                : m_toneMapping;
    const QString voGpuGm = (m_gamutMode == QStringLiteral("perceptual"))
                                ? QStringLiteral("desaturate")
                                : m_gamutMode;
    mpvSetStringAsync("tone-mapping", voGpuTm);
    mpvSetStringAsync("gamut-mapping-mode", voGpuGm);
}

void MpvPlayerController::applySubtitleStyle() {
    const bool isHdr = m_mediaInfo.value(QStringLiteral("isHdr")).toBool();
    const int alpha = std::clamp(static_cast<int>(std::round(m_subBgOpacity * 255.0)), 0, 255);
    const QString alphaHex = QString::number(alpha, 16).rightJustified(2, QLatin1Char('0')).toUpper();
    const QString backColor = QStringLiteral("#") + alphaHex + QStringLiteral("000000");
    // LNX-21: mpv defaults sub-border-style to outline-and-shadow (where sub-back-color is only
    // an alias for shadow color). Switch to background-box whenever background opacity is enabled
    // so the 35%/65% subtitle backdrop box actually renders around SRT/plain-text subtitles!
    const QString borderStyle = (m_subBgOpacity > 0.01)
                                    ? QStringLiteral("background-box")
                                    : QStringLiteral("outline-and-shadow");
    const int secPos = (m_secondarySubPos == QStringLiteral("above")) ? std::max(10, m_subPos - 14) : 4;
    const QString hdrPeak = (m_hdrSubtitleDim && isHdr) ? QStringLiteral("sdr") : QStringLiteral("auto");
    const QString imgPeak = (m_hdrSubtitleDim && isHdr) ? QStringLiteral("sdr") : QStringLiteral("video");

    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("sub-color"), m_subColor});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("sub-border-size"), m_subBorderSize});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("sub-border-style"), borderStyle});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("sub-back-color"), backColor});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("sub-hdr-peak"), hdrPeak});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("image-subs-hdr-peak"), imgPeak});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("sub-ass-override"), m_subAssPreserve ? QStringLiteral("no") : QStringLiteral("force")});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("secondary-sub-pos"), secPos});
        if (!m_subFont.trimmed().isEmpty()) {
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("sub-font"), m_subFont.trimmed()});
        }
    }
    if (!m_mpv) return;
    // Modern mpv v0.42 linear HDR luminance capping (sub-hdr-peak=sdr / image-subs-hdr-peak=sdr):
    // dims HDR subtitle peak cleanly in linear space while 100% preserving colored ASS/SSA & PGS styles!
    mpvSetStringAsync("sub-color", m_subColor);
    mpvSetStringAsync("sub-border-size", QByteArray::number(m_subBorderSize, 'f', 1));
    mpvSetStringAsync("sub-border-style", borderStyle);
    if (hdrPeak == QStringLiteral("auto")) {
        mpvSetStringAsync("sub-hdr-peak", hdrPeak, [this, hdrPeak](int err) {
            const QString fallback = MpvAsyncHelpers::subHdrPeakFallback(hdrPeak, err);
            if (!fallback.isEmpty() && m_mpv) {
                // LNX-03: mpv 0.41 libmpv lacks `auto` for sub-hdr-peak; fall back to 1000 nits
                mpvSetStringAsync("sub-hdr-peak", fallback);
            }
        });
    } else {
        mpvSetStringAsync("sub-hdr-peak", hdrPeak);
    }
    mpvSetStringAsync("image-subs-hdr-peak", imgPeak);

    if (!m_subFont.trimmed().isEmpty()) {
        mpvSetStringAsync("sub-font", m_subFont.trimmed());
    }

    mpvSetStringAsync("sub-back-color", backColor);
    mpvSetStringAsync("sub-gray", "no");
    mpvSetStringAsync("sub-ass-override", m_subAssPreserve ? "no" : "force");
    mpvSetStringAsync("sub-ass-style-overrides", "");

    int64_t secPos64 = secPos;
    mpv_set_property_async(m_mpv, 0, "secondary-sub-pos", MPV_FORMAT_INT64, &secPos64);
}

bool MpvPlayerController::probeMvtoolsAvailable() {
    // LNX-10: Check BOTH libmvtools.so (Debian/Fedora) AND mvtools.so (Arch/CachyOS official package)
    // across standard, multiarch, ~/.local, and Python site-packages VapourSynth plugin dirs!
    if (QStandardPaths::findExecutable(QStringLiteral("vspipe")).isEmpty()) return false;
    QStringList pluginDirs = {
        QStringLiteral("/usr/lib/vapoursynth"),
        QStringLiteral("/usr/lib64/vapoursynth"),
        QStringLiteral("/usr/local/lib/vapoursynth"),
        QDir::homePath() + QStringLiteral("/.local/lib/vapoursynth"),
    };
    const QDir usrLib(QStringLiteral("/usr/lib"));
    for (const QString &multi : usrLib.entryList({QStringLiteral("*-linux-*")}, QDir::Dirs)) {
        pluginDirs << usrLib.filePath(multi + QStringLiteral("/vapoursynth"));
    }
    for (const QString &pyDir : usrLib.entryList({QStringLiteral("python3*")}, QDir::Dirs)) {
        pluginDirs.prepend(usrLib.filePath(pyDir + QStringLiteral("/site-packages/vapoursynth/plugins")));
    }
    static const QStringList kMvNames = {
        QStringLiteral("/libmvtools.so"),
        QStringLiteral("/mvtools.so"),
    };
    for (const QString &dir : pluginDirs) {
        for (const QString &name : kMvNames) {
            if (QFileInfo(dir + name).isFile()) return true;
        }
    }
    return false;
}

bool MpvPlayerController::probeRifeAvailable() {
    if (QStandardPaths::findExecutable(QStringLiteral("vspipe")).isEmpty()) return false;
    QStringList pluginRoots = {
        QStringLiteral("/usr/lib/vapoursynth"),
        QStringLiteral("/usr/local/lib/vapoursynth"),
        QStringLiteral("/usr/lib64/vapoursynth"),
        QDir::homePath() + QStringLiteral("/.local/lib/vapoursynth"),
    };
    const QDir pyLib(QStringLiteral("/usr/lib"));
    for (const QString &multi : pyLib.entryList({QStringLiteral("*-linux-*")}, QDir::Dirs)) {
        pluginRoots << pyLib.filePath(multi + QStringLiteral("/vapoursynth"));
    }
    for (const QString &pyDir : pyLib.entryList({QStringLiteral("python3*")}, QDir::Dirs)) {
        pluginRoots.prepend(pyLib.filePath(pyDir + QStringLiteral("/site-packages/vapoursynth/plugins")));
    }

    // Must match the exact ONNX files and NCNN directories loaded by shaders/luma_rife_interp.vpy
    static const QStringList kOnnxModels = {
        QStringLiteral("/models/rife_v2/rife_v4.26.onnx"),
        QStringLiteral("/models/rife_v2/rife_v4.26_heavy.onnx"),
        QStringLiteral("/models/rife_v2/rife_v4.25_lite.onnx"),
        QStringLiteral("/models/rife_v2/rife_v4.25.onnx"),
    };
    static const QStringList kNcnnModels = {
        QStringLiteral("/models/rife-v4.26_ensembleFalse"),
        QStringLiteral("/models/rife-v4.25-lite_ensembleFalse"),
        QStringLiteral("/models/rife-v4.25_ensembleFalse"),
    };

    bool hasMlrtPlugin = false;
    bool hasOnnxModel = false;
    bool hasNcnnPlugin = false;
    bool hasNcnnModel = false;

    for (const QString &root : pluginRoots) {
        if (QFileInfo(root + QStringLiteral("/libvstrt.so")).isFile()
            || QFileInfo(root + QStringLiteral("/libvsort.so")).isFile()) {
            hasMlrtPlugin = true;
        }
        for (const QString &rel : kOnnxModels) {
            if (QFileInfo(root + rel).isFile()) {
                hasOnnxModel = true;
                break;
            }
        }
        if (QFileInfo(root + QStringLiteral("/librife.so")).isFile()) {
            hasNcnnPlugin = true;
        }
        for (const QString &rel : kNcnnModels) {
            if (QFileInfo(root + rel).isDir()) {
                hasNcnnModel = true;
                break;
            }
        }
        if ((hasMlrtPlugin && hasOnnxModel) || (hasNcnnPlugin && hasNcnnModel)) {
            return true;
        }
    }
    return false;
}

namespace {
QMutex g_nvofPathCacheMutex;
bool g_nvofPathCached = false;
QString g_nvofPathCachedEnvKey;
QString g_nvofPathCachedResult;
int g_nvofResolveScanCount = 0;
} // namespace

int MpvPlayerController::nvofResolveScanCountForTest() {
    QMutexLocker lk(&g_nvofPathCacheMutex);
    return g_nvofResolveScanCount;
}

void MpvPlayerController::clearNvofPluginPathCacheForTest() {
    QMutexLocker lk(&g_nvofPathCacheMutex);
    g_nvofPathCached = false;
    g_nvofPathCachedEnvKey.clear();
    g_nvofPathCachedResult.clear();
    g_nvofResolveScanCount = 0;
}

QString MpvPlayerController::resolveNvofPluginPath() {
    // LNX-11: Single authoritative search order matching shaders/luma_nvof_interp.vpy:
    // 1. LUMA_NVOF_PLUGIN env override
    // 2. Same install prefix as executable (lib, lib64, and Debian/Ubuntu multiarch lib/<triplet>)
    // 3. System multiarch & standard fallbacks (never lets stale /usr/local hijack ~/.local or /usr!)
    const QString envPlugin = qEnvironmentVariable("LUMA_NVOF_PLUGIN").trimmed();
    {
        QMutexLocker lk(&g_nvofPathCacheMutex);
        if (g_nvofPathCached && g_nvofPathCachedEnvKey == envPlugin) {
            return g_nvofPathCachedResult;
        }
    }

    QString resolved;
    if (!envPlugin.isEmpty() && QFileInfo(envPlugin).isFile()) {
        resolved = QFileInfo(envPlugin).canonicalFilePath();
    } else {
        const QString appDir = QCoreApplication::applicationDirPath();
        QStringList candidates;
        candidates << appDir + QStringLiteral("/libluma_nvof.so")
                   << appDir + QStringLiteral("/../lib/lumacinema/libluma_nvof.so")
                   << appDir + QStringLiteral("/../lib64/lumacinema/libluma_nvof.so");
        const QDir prefixLib(appDir + QStringLiteral("/../lib"));
        for (const QString &multi : prefixLib.entryList({QStringLiteral("*-linux-*")}, QDir::Dirs)) {
            candidates << prefixLib.filePath(multi + QStringLiteral("/lumacinema/libluma_nvof.so"));
        }
        const QDir usrLib(QStringLiteral("/usr/lib"));
        for (const QString &multi : usrLib.entryList({QStringLiteral("*-linux-*")}, QDir::Dirs)) {
            candidates << usrLib.filePath(multi + QStringLiteral("/lumacinema/libluma_nvof.so"));
        }
        candidates << QStringLiteral("/usr/lib/lumacinema/libluma_nvof.so")
                   << QStringLiteral("/usr/lib64/lumacinema/libluma_nvof.so")
                   << QStringLiteral("/usr/local/lib/lumacinema/libluma_nvof.so")
                   << QStringLiteral("/usr/lib/vapoursynth/libluma_nvof.so")
                   << QStringLiteral("/usr/lib64/vapoursynth/libluma_nvof.so")
                   << QStringLiteral("/usr/local/lib/vapoursynth/libluma_nvof.so");
        for (const QString &p : candidates) {
            if (!p.isEmpty() && QFileInfo(p).isFile()) {
                resolved = QFileInfo(p).canonicalFilePath();
                break;
            }
        }
    }

    {
        QMutexLocker lk(&g_nvofPathCacheMutex);
        g_nvofPathCached = true;
        g_nvofPathCachedEnvKey = envPlugin;
        g_nvofPathCachedResult = resolved;
        ++g_nvofResolveScanCount;
    }
    return resolved;
}

bool MpvPlayerController::probeNvofAvailable() const {
    if (QStandardPaths::findExecutable(QStringLiteral("vspipe")).isEmpty()) return false;
    if (!QFileInfo::exists(shaderPath(QStringLiteral("luma_nvof_interp.vpy")))) return false;
    if (resolveNvofPluginPath().isEmpty()) return false;
    // LNX-10: Never report NVOF "ready" on AMD/Intel or GPUs lacking VK_NV_optical_flow!
    if (m_vulkan && m_vulkan->initialized()) {
        const bool isNv = m_vulkan->primaryGpuName().contains(QStringLiteral("NVIDIA"), Qt::CaseInsensitive);
        if (!isNv || !m_vulkan->supportsNvOpticalFlow()) {
            return false;
        }
    }
    return true;
}

void MpvPlayerController::ensureVapourSynthProbed() {
    probeVapourSynthCapabilitiesAsync();
}

void MpvPlayerController::probeVapourSynthCapabilitiesAsync() {
    if (!m_vsProbeState) return;
    int expected = 0;
    if (!m_vsProbeState->compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        return;
    }

    // LNX-10: Verify in an isolated background subprocess that:
    // 1. mpv actually has the `vapoursynth` video filter compiled in (Debian/Ubuntu official mpv does NOT!)
    // 2. VapourSynth plugins load cleanly without broken shared-lib ABI (e.g. missing libLLVM.so.x)
    const QString vspipe = QStandardPaths::findExecutable(QStringLiteral("vspipe"));
    if (vspipe.isEmpty()) {
        m_vsProbeState->store(2, std::memory_order_release);
        return;
    }

    const QString nvofSo = resolveNvofPluginPath();
    const bool rifeFast = m_rifeAvailable;
    const bool nvofFast = m_nvofAvailable;
    auto emitter = m_emitter;
    auto probeState = m_vsProbeState;

    std::thread([emitter, probeState, nvofSo, rifeFast, nvofFast]() {
        struct DoneGuard {
            std::shared_ptr<std::atomic<int>> state;
            ~DoneGuard() {
                if (state) {
                    state->store(2, std::memory_order_release);
                }
            }
        } doneGuard{probeState};

        bool mpvHasVs = true;
        const QString mpvBin = QStandardPaths::findExecutable(QStringLiteral("mpv"));
        if (!mpvBin.isEmpty()) {
            QProcess p;
            p.start(mpvBin, {QStringLiteral("--vf=help")});
            if (p.waitForFinished(1500) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0) {
                const QString out = QString::fromUtf8(p.readAllStandardOutput());
                mpvHasVs = out.contains(QStringLiteral("vapoursynth"), Qt::CaseInsensitive);
            }
        }
        if (!mpvHasVs) {
            emitter->post([](MpvPlayerController *self) {
                if (self->m_mvtoolsAvailable || self->m_rifeAvailable || self->m_nvofAvailable) {
                    self->m_mvtoolsAvailable = false;
                    self->m_rifeAvailable = false;
                    self->m_nvofAvailable = false;
                    emit self->enhanceChanged();
                }
            });
            return;
        }

        const QString pyBin = QFileInfo(QStringLiteral("/usr/bin/python3")).isExecutable()
                                  ? QStringLiteral("/usr/bin/python3")
                                  : QStandardPaths::findExecutable(QStringLiteral("python3"));
        if (pyBin.isEmpty()) return;

        static const QString pyScript = QStringLiteral(
            "import json, os, sys\n"
            "res = {'ok': False, 'mv': False, 'rife': False, 'nvof': False}\n"
            "try:\n"
            "    import vapoursynth as vs\n"
            "    c = vs.core\n"
            "    res['ok'] = True\n"
            "    res['mv'] = hasattr(c, 'mv')\n"
            "    res['rife'] = hasattr(c, 'rife') or hasattr(c, 'trt') or hasattr(c, 'ort')\n"
            "    p = sys.argv[1] if len(sys.argv) > 1 else ''\n"
            "    if p and os.path.isfile(p):\n"
            "        try:\n"
            "            if not hasattr(c, 'nvof'): c.std.LoadPlugin(path=p)\n"
            "            res['nvof'] = hasattr(c, 'nvof') and hasattr(c.nvof, 'Interpolate')\n"
            "        except Exception:\n"
            "            res['nvof'] = False\n"
            "except Exception:\n"
            "    pass\n"
            "print(json.dumps(res))\n");

        QProcess py;
        py.start(pyBin, {QStringLiteral("-c"), pyScript, nvofSo});
        if (!py.waitForFinished(2500) || py.exitStatus() != QProcess::NormalExit) {
            return;
        }
        const QJsonDocument doc = QJsonDocument::fromJson(py.readAllStandardOutput().trimmed());
        if (!doc.isObject()) return;
        const QJsonObject obj = doc.object();
        if (!obj.value(QStringLiteral("ok")).toBool()) return;

        const bool mvReal = obj.value(QStringLiteral("mv")).toBool();
        const bool rifeReal = rifeFast && obj.value(QStringLiteral("rife")).toBool();
        const bool nvofReal = nvofFast && obj.value(QStringLiteral("nvof")).toBool();

        emitter->post([mvReal, rifeReal, nvofReal](MpvPlayerController *self) {
            bool nvofFinal = nvofReal;
            if (self->m_vulkan && self->m_vulkan->initialized()) {
                const bool isNv = self->m_vulkan->primaryGpuName().contains(QStringLiteral("NVIDIA"), Qt::CaseInsensitive);
                if (!isNv || !self->m_vulkan->supportsNvOpticalFlow()) nvofFinal = false;
            }
            if (self->m_mvtoolsAvailable != mvReal || self->m_rifeAvailable != rifeReal || self->m_nvofAvailable != nvofFinal) {
                self->m_mvtoolsAvailable = mvReal;
                self->m_rifeAvailable = rifeReal;
                self->m_nvofAvailable = nvofFinal;
                emit self->enhanceChanged();
            }
        });
    }).detach();
}

QString MpvPlayerController::buildH273ColorUserData() const {
    const QString cm = m_mediaInfo.value(QStringLiteral("colormatrix")).toString().toLower();
    const QString pr = m_mediaInfo.value(QStringLiteral("primaries")).toString().toLower();
    const QString tr = m_mediaInfo.value(QStringLiteral("gamma")).toString().toLower();
    const QString lv = m_mediaInfo.value(QStringLiteral("colorlevels")).toString().toLower();

    int matrix = 1; // BT.709
    if (cm.contains(QStringLiteral("dolbyvision"))) matrix = 14; // ICTCP / Dolby Vision IPTPQc2
    else if (cm.contains(QStringLiteral("2020"))) matrix = 9;
    else if (cm.contains(QStringLiteral("601")) || cm.contains(QStringLiteral("bt.470"))) matrix = 6;
    else if (cm.contains(QStringLiteral("240"))) matrix = 7;

    int primaries = 1; // BT.709
    if (pr.contains(QStringLiteral("2020"))) primaries = 9;
    else if (pr.contains(QStringLiteral("p3"))) primaries = 12;
    else if (pr.contains(QStringLiteral("601"))) primaries = 6;

    int transfer = 1; // BT.709
    if (tr == QStringLiteral("pq")) transfer = 16;
    else if (tr == QStringLiteral("hlg")) transfer = 18;
    else if (tr == QStringLiteral("srgb")) transfer = 13;

    const int range = (lv == QStringLiteral("full")) ? 0 : 1; // H.273: 0=full, 1=limited
    return QStringLiteral("%1/%2/%3/%4").arg(matrix).arg(primaries).arg(transfer).arg(range);
}

QStringList MpvPlayerController::resolvePresetShaderPaths(bool vulkanDp4aCapable) const {
    ShaderChainRequest sreq;
    sreq.preset = m_shaderPreset;
    sreq.searchDirs = ShaderChainManager::defaultSearchDirs(QCoreApplication::applicationDirPath());
    sreq.rendererSupportsDp4a = vulkanDp4aCapable;
    sreq.highVramHeadroom = (!m_vulkan || !m_vulkan->initialized() || m_vulkan->heavyAiAllowed());
    return ShaderChainManager::resolve(sreq).shaderPaths;
}

void MpvPlayerController::applyShaderPreset() {
    if (nativePlaybackSelected()) { m_native->shaderOverride.reset(); applyNativeRenderSettings(); return; }
    const bool debandOn = (m_shaderPreset == QStringLiteral("artcnn")
                           || m_shaderPreset == QStringLiteral("artcnn-lite")
                           || m_shaderPreset == QStringLiteral("cunny")
                           || m_shaderPreset == QStringLiteral("chroma"));
    const bool neuralScale = (debandOn || m_shaderPreset == QStringLiteral("fsrcnnx"));
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("scale"),
            neuralScale ? QStringLiteral("ewa_lanczos") : QStringLiteral("spline36")});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("deband"), debandOn});
        applyCustomShaders();
        m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
        return;
    }
    if (!m_mpv) return;
    // Polar LUTs avoid undefined padding in stock libmpv's separable scalers.
    mpvSetStringAsync("dscale", kEmbeddedScalingKernel);
    mpvSetStringAsync("correct-downscaling", "yes");
    mpvSetStringAsync("scale-antiring", "0.6");
    mpvSetStringAsync("cscale-antiring", "0.6");
    // Explicit 8-bit fruit dithering in embedded OpenGL libmpv (dither-depth=auto turns dithering off!)
    mpvSetStringAsync("dither-depth", "8");
    mpvSetStringAsync("dither", "fruit");
    mpvSetStringAsync("sharpen", "0");

    mpvSetStringAsync("scale", kEmbeddedScalingKernel);
    mpvSetStringAsync("cscale", kEmbeddedScalingKernel);
    mpvSetStringAsync("deband", debandOn ? "yes" : "no");

    applyCustomShaders();
}

void MpvPlayerController::applyInterpolationMode() {
    QStringList baseVf;
    if (m_sourcePrimariesOverride != QStringLiteral("auto")) {
        baseVf << QStringLiteral("format=primaries=%1").arg(m_sourcePrimariesOverride);
    }
    auto composeVf = [&](const QString &extra) -> QString {
        QStringList all = baseVf;
        if (!extra.isEmpty()) all << extra;
        return all.join(QLatin1Char(','));
    };

    if (m_directHdrActive) {
        const QString effInterp = DirectHdrLauncher::effectiveInterpolationMode(
            m_interpolationMode, m_rifeAvailable, m_nvofAvailable, m_mvtoolsAvailable,
            qEnvironmentVariableIntValue("LUMA_DIRECT_HDR_VS_INTERP") == 1);
        if (effInterp == QStringLiteral("oversample")) {
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("vf"), composeVf(QString())});
            applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("video-sync"), QStringLiteral("display-resample")});
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("interpolation"), true});
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("tscale"), QStringLiteral("oversample")});
        } else if (effInterp == QStringLiteral("rife") && m_rifeAvailable) {
            const QString script = shaderPath(QStringLiteral("luma_rife_interp.vpy"));
            if (QFileInfo::exists(script)) {
                m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("interpolation"), false});
                m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("video-sync"), QStringLiteral("audio")});
                applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
                const QString vfSpec = QStringLiteral("vapoursynth=%1:buffered-frames=2:concurrent-frames=1:user-data=%2")
                                           .arg(script, buildH273ColorUserData());
                m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("vf"), composeVf(vfSpec)});
            }
        } else if (effInterp == QStringLiteral("nvof") && m_nvofAvailable) {
            const QString script = shaderPath(QStringLiteral("luma_nvof_interp.vpy"));
            if (QFileInfo::exists(script)) {
                m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("interpolation"), false});
                m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("video-sync"), QStringLiteral("audio")});
                applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
                const QString vfSpec = QStringLiteral("vapoursynth=%1:buffered-frames=2:concurrent-frames=1:user-data=%2")
                                           .arg(script, buildH273ColorUserData());
                m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("vf"), composeVf(vfSpec)});
            }
        } else if (effInterp == QStringLiteral("mvtools") && m_mvtoolsAvailable) {
            const QString script = shaderPath(QStringLiteral("luma_mvtools_interp.vpy"));
            if (QFileInfo::exists(script)) {
                m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("interpolation"), false});
                m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("video-sync"), QStringLiteral("audio")});
                applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
                const QString vfSpec = QStringLiteral("vapoursynth=%1:buffered-frames=2:concurrent-frames=2:user-data=%2")
                                           .arg(script, buildH273ColorUserData());
                m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("vf"), composeVf(vfSpec)});
            }
        } else {
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("vf"), composeVf(QString())});
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("interpolation"), false});
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("video-sync"), QStringLiteral("audio")});
            applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
        }
        return;
    }
    if (!m_mpv) return;
    if (m_interpolationMode == QStringLiteral("oversample")) {
        mpvSetStringAsync("vf", composeVf(QString()));
        applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
        // Required prerequisites for mpv interpolation in embedded vo=libmpv (which cannot query compositor refresh directly!)
        // Cap >65Hz panels at 60Hz by default so 240Hz laptops don't burn 3.2x CPU (override via LUMA_OVERSAMPLE_NATIVE_HZ=1).
        double hz = 60.0;
        if (auto *scr = QGuiApplication::primaryScreen()) {
            const qreal r = scr->refreshRate();
            if (r >= 24.0 && r <= 360.0) {
                const bool allowNative = qEnvironmentVariableIntValue("LUMA_OVERSAMPLE_NATIVE_HZ") == 1;
                hz = (!allowNative && r > 65.0) ? 60.0 : r;
            }
        }
        mpvSetStringAsync("video-sync", "display-resample");
        mpvSetStringAsync("display-fps-override", QByteArray::number(hz, 'f', 2));
        mpvSetStringAsync("interpolation", "yes");
        mpvSetStringAsync("tscale", "oversample");
    } else if (m_interpolationMode == QStringLiteral("rife") && m_rifeAvailable) {
        // ORT CUDA allocates ~2.4 GB RSS inside the host process and can fault on dynamic teardown inside Qt OpenGL.
        // Keep embedded playback safe by defaulting RIFE to isolated Direct HDR (opt-in via LUMA_ALLOW_EMBEDDED_RIFE=1).
        const bool allowEmbeddedRife = qEnvironmentVariableIntValue("LUMA_ALLOW_EMBEDDED_RIFE") == 1;
        const QString script = shaderPath(QStringLiteral("luma_rife_interp.vpy"));
        if (allowEmbeddedRife && QFileInfo::exists(script)) {
            mpvSetStringAsync("interpolation", "no");
            mpvSetStringAsync("video-sync", "audio");
            mpvSetStringAsync("display-fps-override", "0");
            applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
            const QString vfSpec = QStringLiteral("vapoursynth=%1:buffered-frames=2:concurrent-frames=1:user-data=%2")
                                       .arg(script, buildH273ColorUserData());
            mpvSetStringAsync("vf", composeVf(vfSpec));
            return;
        }
        qInfo().noquote() << "[LumaCinema RIFE] embedded mode guarded (use Direct HDR for isolated ORT CUDA RIFE, or set LUMA_ALLOW_EMBEDDED_RIFE=1)";
        mpvSetStringAsync("vf", composeVf(QString()));
        mpvSetStringAsync("display-fps-override", "60.00");
        mpvSetStringAsync("video-sync", "display-resample");
        mpvSetStringAsync("interpolation", "yes");
        mpvSetStringAsync("tscale", "oversample");
        applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
        showOsd(QStringLiteral("RIFE 已回退为平滑补帧（当前设备性能不足/独立直出默认关闭）"));
        return;
    } else if (m_interpolationMode == QStringLiteral("nvof") && m_nvofAvailable) {
        const QString script = shaderPath(QStringLiteral("luma_nvof_interp.vpy"));
        if (QFileInfo::exists(script)) {
            const QString nvofSo = resolveNvofPluginPath();
            if (!nvofSo.isEmpty()) {
                qputenv("LUMA_NVOF_PLUGIN", nvofSo.toUtf8());
            }
            mpvSetStringAsync("interpolation", "no");
            mpvSetStringAsync("video-sync", "audio");
            mpvSetStringAsync("display-fps-override", "0");
            applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
            const QString vfSpec = QStringLiteral("vapoursynth=%1:buffered-frames=2:concurrent-frames=1:user-data=%2")
                                       .arg(script, buildH273ColorUserData());
            mpvSetStringAsync("vf", composeVf(vfSpec));
            return;
        }
    } else if (m_interpolationMode == QStringLiteral("mvtools") && m_mvtoolsAvailable) {
        const QString script = shaderPath(QStringLiteral("luma_mvtools_interp.vpy"));
        if (QFileInfo::exists(script)) {
            mpvSetStringAsync("interpolation", "no");
            mpvSetStringAsync("video-sync", "audio");
            mpvSetStringAsync("display-fps-override", "0");
            applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
            const QString vfSpec = QStringLiteral("vapoursynth=%1:buffered-frames=2:concurrent-frames=2:user-data=%2")
                                       .arg(script, buildH273ColorUserData());
            mpvSetStringAsync("vf", composeVf(vfSpec));
            return;
        }
    } else {
        mpvSetStringAsync("vf", composeVf(QString()));
        mpvSetStringAsync("interpolation", "no");
        mpvSetStringAsync("video-sync", "audio");
        mpvSetStringAsync("display-fps-override", "0");
        applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
    }
}

void MpvPlayerController::setToneMode(const QString &mode) {
    // Accept legacy "layered" / "natural" aliases and clamp unknown values to "standard"
    QString norm = (mode == QStringLiteral("layered")) ? QStringLiteral("detail") : mode;
    if (norm != QStringLiteral("standard") && norm != QStringLiteral("detail") &&
        norm != QStringLiteral("bright") && norm != QStringLiteral("dynamic")) {
        norm = QStringLiteral("standard");
    }
    if (m_toneMode == norm) return;
    if (norm != QLatin1String("standard") && norm != QLatin1String("detail")
        && deferNativeUnsupported(QStringLiteral("tone mode"), [this, norm] { setToneMode(norm); })) return;
    m_toneMode = norm;
    applyCinemaToneCurve();
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setToneMapping(const QString &curve) {
    const QString normalized = curve.trimmed().toLower();
    static const QSet<QString> allowed{QStringLiteral("bt.2390"), QStringLiteral("bt.2446a"),
        QStringLiteral("spline"), QStringLiteral("st2094-40")};
    const QString next = allowed.contains(normalized) ? normalized : QStringLiteral("spline");
    if (m_toneMapping == next) return;
    m_toneMapping = next;
    applyCinemaToneCurve();
    emit enhanceChanged();
}

void MpvPlayerController::setGamutMode(const QString &mode) {
    const QString normalized = mode.trimmed().toLower();
    static const QSet<QString> allowed{QStringLiteral("perceptual"), QStringLiteral("relative"),
        QStringLiteral("saturation"), QStringLiteral("clip")};
    const QString next = allowed.contains(normalized) ? normalized : QStringLiteral("perceptual");
    if (m_gamutMode == next) return;
    m_gamutMode = next;
    applyCinemaToneCurve();
    emit enhanceChanged();
    emit colorManagementChanged();
}

QString MpvPlayerController::effectiveTargetPrimaries() const {
    if (m_filmGamutMode == QStringLiteral("native")) {
        return m_displayColor ? m_displayColor->detectedGamut() : QStringLiteral("bt.709");
    }
    if (m_filmGamutMode == QStringLiteral("cinema_p3")) {
        return QStringLiteral("display-p3");
    }
    if (m_displayColorMode == QStringLiteral("manual") && m_displayPrimaries != QStringLiteral("auto")) {
        return m_displayPrimaries;
    }
    if (m_displayColorMode == QStringLiteral("icc")) {
        if (!m_customIccPath.isEmpty() && QFileInfo::exists(m_customIccPath)) {
            const auto parsed = DisplayColorProbe::parseIccFile(m_customIccPath);
            if (parsed.valid) return DisplayColorProbe::classifyGamut(parsed.primaries);
        }
        return m_displayColor ? m_displayColor->detectedGamut() : QStringLiteral("bt.709");
    }
    // Auto mode:
    if (m_directHdrActive) {
        if (!m_directOutPrimaries.isEmpty()) return m_directOutPrimaries.toLower();
        return m_displayColor ? m_displayColor->detectedGamut() : QStringLiteral("bt.709");
    }
    // Embedded OpenGL surface: when compositor (KWin Wayland ICC) manages the surface as sRGB,
    // libmpv targets bt.709 so KWin maps cleanly to display ICC; on unmanaged X11/Wayland, targets panel gamut directly.
    if (m_displayColor && m_displayColor->compositorManagesColor()) {
        return QStringLiteral("bt.709");
    }
    return m_displayColor ? m_displayColor->detectedGamut() : QStringLiteral("bt.709");
}

int MpvPlayerController::shaderOutPrimaries() const {
    return DisplayColorProbe::gamutToShaderIndex(effectiveTargetPrimaries());
}

QString MpvPlayerController::colorPipelineSummary() const {
    const QString srcRaw = (m_sourcePrimariesOverride != QStringLiteral("auto"))
                               ? m_sourcePrimariesOverride
                               : m_mediaInfo.value(QStringLiteral("primaries")).toString();
    const QString srcLabel = srcRaw.isEmpty()
                                 ? QStringLiteral("Rec.709")
                                 : DisplayColorProbe::gamutDisplayLabel(srcRaw);

    QString targetLabel;
    if (m_filmGamutMode == QStringLiteral("native")) {
        targetLabel = QStringLiteral("面板原生直通");
    } else if (m_displayColorMode == QStringLiteral("icc")) {
        const QString iccPath = (!m_customIccPath.isEmpty() && QFileInfo::exists(m_customIccPath))
                                    ? m_customIccPath
                                    : (m_displayColor ? m_displayColor->iccPath() : QString());
        targetLabel = iccPath.isEmpty()
                          ? DisplayColorProbe::gamutDisplayLabel(effectiveTargetPrimaries())
                          : QStringLiteral("%1 (3D LUT ICC)").arg(DisplayColorProbe::gamutDisplayLabel(effectiveTargetPrimaries()));
    } else if (m_displayColorMode == QStringLiteral("manual")) {
        targetLabel = DisplayColorProbe::gamutDisplayLabel(m_displayPrimaries);
    } else if (m_directHdrActive && m_displayColor && m_displayColor->compositorManagesColor()) {
        targetLabel = QStringLiteral("%1 (Wayland 色管)").arg(m_displayColor->detectedGamutLabel());
    } else if (m_displayColor && m_displayColor->compositorManagesColor()) {
        targetLabel = QStringLiteral("%1 (系统 ICC)").arg(m_displayColor->detectedGamutLabel());
    } else {
        targetLabel = DisplayColorProbe::gamutDisplayLabel(effectiveTargetPrimaries());
    }

    if (m_filmGamutMode == QStringLiteral("cinema_p3")) {
        targetLabel = QStringLiteral("Display P3 影院广色域");
    }
    return QStringLiteral("%1 → %2").arg(srcLabel, targetLabel);
}

void MpvPlayerController::applyColorManagement() {
    if (nativePlaybackSelected()) {
        const QString incompatibility = nativeCompatibilityReason(m_session.request());
        if (!incompatibility.isEmpty()) requestNativeFallback(incompatibility);
        else applyNativeRenderSettings();
        return;
    }
    m_lastColorDecision = computeColorDecision(/*surfaceSupportsHdr=*/m_directHdrActive);
    const QString &csHint = m_lastColorDecision.targetColorspaceHint;
    const QString &iccProfile = m_lastColorDecision.iccProfilePath;
    const QString &targetPrim = m_lastColorDecision.effectiveTargetPrimaries;
    const QString &targetTrc = m_lastColorDecision.targetTrc;

    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("target-colorspace-hint"), csHint});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("icc-profile"), iccProfile});
        if (iccProfile.isEmpty()) {
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("target-prim"), targetPrim});
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("target-trc"), targetTrc});
        }
        m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
        applyInterpolationMode();
        return;
    }

    if (!m_mpv) return;
    mpvSetStringAsync("icc-profile", iccProfile);
    if (iccProfile.isEmpty()) {
        mpvSetStringAsync("target-prim", targetPrim);
        mpvSetStringAsync("target-trc", targetTrc);
    }
    applyInterpolationMode();
}

void MpvPlayerController::setDisplayColorMode(const QString &mode) {
    QString norm = mode.trimmed().toLower();
    if (norm != QStringLiteral("auto") && norm != QStringLiteral("icc") && norm != QStringLiteral("manual")) {
        norm = QStringLiteral("auto");
    }
    if (m_displayColorMode == norm) return;
    if (norm != QLatin1String("auto") && norm != QLatin1String("icc")
        && deferNativeUnsupported(QStringLiteral("display color mode"), [this, norm] { setDisplayColorMode(norm); })) return;
    m_displayColorMode = norm;
    applyColorManagement();
    emit colorManagementChanged();
}

void MpvPlayerController::setDisplayPrimaries(const QString &prim) {
    static const QStringList kAllowed = {
        QStringLiteral("auto"), QStringLiteral("bt.709"), QStringLiteral("display-p3"),
        QStringLiteral("dci-p3"), QStringLiteral("adobe"), QStringLiteral("bt.2020"),
    };
    const QString norm = kAllowed.contains(prim) ? prim : QStringLiteral("auto");
    if (m_displayPrimaries == norm) return;
    if (deferNativeUnsupported(QStringLiteral("display primaries"), [this, norm] { setDisplayPrimaries(norm); })) return;
    m_displayPrimaries = norm;
    applyColorManagement();
    emit colorManagementChanged();
}

void MpvPlayerController::setDisplayTrc(const QString &trc) {
    static const QStringList kAllowed = {
        QStringLiteral("auto"), QStringLiteral("bt.1886"), QStringLiteral("srgb"),
        QStringLiteral("gamma2.2"), QStringLiteral("gamma2.4"), QStringLiteral("pq"), QStringLiteral("hlg"),
    };
    const QString norm = kAllowed.contains(trc) ? trc : QStringLiteral("auto");
    if (m_displayTrc == norm) return;
    if (deferNativeUnsupported(QStringLiteral("display transfer function"), [this, norm] { setDisplayTrc(norm); })) return;
    m_displayTrc = norm;
    applyColorManagement();
    emit colorManagementChanged();
}

void MpvPlayerController::setCustomIccPath(const QString &path) {
    QString clean = path.trimmed();
    if (clean.startsWith(QStringLiteral("file://"))) {
        clean = QUrl(clean).toLocalFile();
    }
    if (m_customIccPath == clean) return;
    m_customIccPath = clean;
    applyColorManagement();
    emit colorManagementChanged();
}

void MpvPlayerController::setFilmGamutMode(const QString &mode) {
    QString norm = mode.trimmed().toLower();
    if (norm != QStringLiteral("reference") && norm != QStringLiteral("cinema_p3") && norm != QStringLiteral("native")) {
        norm = QStringLiteral("reference");
    }
    if (m_filmGamutMode == norm) return;
    if (deferNativeUnsupported(QStringLiteral("film gamut mode"), [this, norm] { setFilmGamutMode(norm); })) return;
    m_filmGamutMode = norm;
    applyColorManagement();
    emit colorManagementChanged();
    if (!m_suppressOsd) {
        const QString lbl = (norm == QStringLiteral("cinema_p3"))
                                ? QStringLiteral("影院 Display P3")
                                : (norm == QStringLiteral("native") ? QStringLiteral("面板原生直通") : QStringLiteral("标准参考色域"));
        showOsd(QStringLiteral("影片色域：%1").arg(lbl));
    }
}

void MpvPlayerController::setSourcePrimariesOverride(const QString &prim) {
    static const QStringList kAllowed = {
        QStringLiteral("auto"), QStringLiteral("bt.709"), QStringLiteral("display-p3"),
        QStringLiteral("dci-p3"), QStringLiteral("bt.2020"),
    };
    const QString norm = kAllowed.contains(prim) ? prim : QStringLiteral("auto");
    if (m_sourcePrimariesOverride == norm) return;
    if (deferNativeUnsupported(QStringLiteral("source primaries override"), [this, norm] { setSourcePrimariesOverride(norm); })) return;
    m_sourcePrimariesOverride = norm;
    applyColorManagement();
    emit colorManagementChanged();
    if (!m_suppressOsd) {
        showOsd(QStringLiteral("片源色域标记：%1").arg(DisplayColorProbe::gamutDisplayLabel(norm)));
    }
}

void MpvPlayerController::setShaderPreset(const QString &preset) {
    QString norm = preset;
    // Map legacy presets seamlessly onto the 2026 neural GLSL stack
    if (norm == QStringLiteral("lanczos") || norm == QStringLiteral("anime4k-fast")) norm = QStringLiteral("artcnn");
    else if (norm == QStringLiteral("anime-clean") || norm == QStringLiteral("anime4k-hq")) norm = QStringLiteral("cunny");
    else if (norm == QStringLiteral("sharp-hq")) norm = QStringLiteral("fsrcnnx");
    else if (norm == QStringLiteral("deband") || norm == QStringLiteral("cfl")) norm = QStringLiteral("chroma");
    if (norm != QStringLiteral("none") && norm != QStringLiteral("artcnn") && norm != QStringLiteral("artcnn-lite")
        && norm != QStringLiteral("cunny") && norm != QStringLiteral("fsrcnnx") && norm != QStringLiteral("chroma")
        && norm != QStringLiteral("ssim")) {
        norm = QStringLiteral("none");
    }
    if (m_shaderPreset == norm) return;
    if (nativePlaybackSelected() || nativeTransitionPending()) {
        ShaderChainRequest sreq;
        sreq.preset = norm;
        sreq.searchDirs = ShaderChainManager::defaultSearchDirs(QCoreApplication::applicationDirPath());
        sreq.rendererSupportsDp4a = (m_vulkan && m_vulkan->dp4aSupported());
        sreq.highVramHeadroom = (!m_vulkan || !m_vulkan->initialized() || m_vulkan->heavyAiAllowed());
        QStringList shaderPaths = ShaderChainManager::resolve(sreq).shaderPaths;
        for (const QString &path : resolveActiveCustomShaderPaths()) {
            if (!shaderPaths.contains(path)) shaderPaths.append(path);
        }
        size_t totalBytes = 0;
        for (const QString &path : shaderPaths) {
            const QFileInfo info(path);
            if (!info.isFile() || !info.isReadable() || info.size() > 1024 * 1024) {
                deferNativeUnsupported(QStringLiteral("shader preset unsupported by native engine"),
                    [this, norm] { setShaderPreset(norm); });
                return;
            }
            totalBytes += static_cast<size_t>(info.size());
        }
        if (shaderPaths.size() > 16 || totalBytes > 4 * 1024 * 1024) {
            deferNativeUnsupported(QStringLiteral("shader preset exceeds native budget"),
                [this, norm] { setShaderPreset(norm); });
            return;
        }
    }
    m_shaderPreset = norm;
    applyShaderPreset();
    emit enhanceChanged();
    static const QHash<QString, QString> kLabels = {
        {QStringLiteral("none"), QStringLiteral("原画直通")},
        {QStringLiteral("artcnn"), QStringLiteral("ArtCNN C4F32 + CfL + SSim (2D/3D/电影全能)")},
        {QStringLiteral("artcnn-lite"), QStringLiteral("ArtCNN C4F16 + CfL + SSim (均衡实时)")},
        {QStringLiteral("cunny"), QStringLiteral("CuNNy 4x32 DS + CfL + SSim (二次元锐利超分)")},
        {QStringLiteral("fsrcnnx"), QStringLiteral("FSRCNNX 16-0-4-1 + CfL + SSim (实拍电影忠实还原)")},
        {QStringLiteral("chroma"), QStringLiteral("CfL_Prediction + SSimDownscaler (4K 黄金色度)")},
        {QStringLiteral("ssim"), QStringLiteral("SSimDownscaler")},
    };
    showOsd(QStringLiteral("神经着色器：%1").arg(kLabels.value(norm, norm)));
}

void MpvPlayerController::setInterpolationMode(const QString &mode) {
    QString norm = mode;
    if (norm != QStringLiteral("off") && norm != QStringLiteral("oversample")
        && norm != QStringLiteral("mvtools") && norm != QStringLiteral("rife")
        && norm != QStringLiteral("nvof")) {
        norm = QStringLiteral("off");
    }
    if (norm == QStringLiteral("mvtools") || norm == QStringLiteral("rife") || norm == QStringLiteral("nvof")) {
        ensureVapourSynthProbed();
    }
    if (norm == QStringLiteral("rife") && !m_rifeAvailable) {
        showOsd(QStringLiteral("未检测到 RIFE 运行时，已回退原生防抖动"));
        norm = QStringLiteral("oversample");
    }
    if (norm == QStringLiteral("nvof") && (!m_nvofAvailable
        || (m_vulkan && m_vulkan->initialized() && !m_vulkan->supportsNvOpticalFlow()))) {
        showOsd(QStringLiteral("未检测到 NVIDIA VK_NV_optical_flow 硬件/插件，已回退原生防抖动"));
        norm = QStringLiteral("oversample");
    }
    if (norm == QStringLiteral("mvtools") && !m_mvtoolsAvailable) {
        showOsd(QStringLiteral("未检测到 VapourSynth MVTools，已回退原生防抖动"));
        norm = QStringLiteral("oversample");
    }
    if (m_interpolationMode == norm) return;
    if (norm != QLatin1String("off")
        && deferNativeUnsupported(QStringLiteral("frame interpolation"), [this, norm] { setInterpolationMode(norm); })) return;
    m_interpolationMode = norm;
    applyInterpolationMode();
    emit enhanceChanged();
    static const QHash<QString, QString> kInterpLabels = {
        {QStringLiteral("off"), QStringLiteral("关闭（电影原生帧率）")},
        {QStringLiteral("oversample"), QStringLiteral("原生防抖动 (tscale=oversample)")},
        {QStringLiteral("mvtools"), QStringLiteral("MVTools 16-bit 光流 60fps 补帧")},
        {QStringLiteral("rife"), QStringLiteral("RIFE 4.26/4.25 光流补帧（SDR）")},
        {QStringLiteral("nvof"), QStringLiteral("NVOF 硬件光流补帧 (VK_NV_optical_flow)")},
    };
    if (norm == QStringLiteral("rife") && m_shaderPreset == QStringLiteral("artcnn")
        && m_vulkan && m_vulkan->initialized() && !m_vulkan->heavyAiAllowed()) {
        showOsd(QStringLiteral("提示：RIFE 补帧 + ArtCNN 高显存占用，如掉帧可切至 ArtCNN 轻量"));
    } else {
        showOsd(QStringLiteral("流畅补帧：%1").arg(kInterpLabels.value(norm, norm)));
    }
}

void MpvPlayerController::setHdrAnalysisMode(int mode) {
    mode = std::clamp(mode, 0, 3);
    if (m_hdrAnalysisMode == mode) return;
    if (mode != 0 && deferNativeUnsupported(QStringLiteral("HDR analysis overlay"), [this, mode] { setHdrAnalysisMode(mode); })) return;
    m_hdrAnalysisMode = mode;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setAbSplitEnabled(bool enabled) {
    if (m_abSplitEnabled == enabled) return;
    if (enabled && deferNativeUnsupported(QStringLiteral("A/B comparison view"), [this, enabled] { setAbSplitEnabled(enabled); })) return;
    m_abSplitEnabled = enabled;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setAbSplitPos(double pos) {
    pos = std::clamp(pos, 0.05, 0.95);
    if (m_abSplitEnabled && deferNativeUnsupported(QStringLiteral("A/B comparison view"), [this, pos] { setAbSplitPos(pos); })) return;
    if (qFuzzyCompare(m_abSplitPos, pos)) return;
    m_abSplitPos = pos;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setEnhanceEnabled(bool enabled) {
    if (m_enhanceEnabled == enabled) return;
    if (enabled && deferNativeUnsupported(QStringLiteral("enhancement controls"), [this, enabled] { setEnhanceEnabled(enabled); })) return;
    m_enhanceEnabled = enabled;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setEnhanceStrength(double strength) {
    strength = std::clamp(strength, 0.0, 1.0);
    if (qFuzzyCompare(m_enhanceStrength, strength)) return;
    if (m_enhanceEnabled && deferNativeUnsupported(QStringLiteral("enhancement strength"), [this, strength] { setEnhanceStrength(strength); })) return;
    m_enhanceStrength = strength;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setSdrToHdrEnabled(bool enabled) {
    if (m_sdrToHdrEnabled == enabled) return;
    if (enabled && deferNativeUnsupported(QStringLiteral("SDR-to-HDR output"), [this, enabled] { setSdrToHdrEnabled(enabled); })) return;
    m_sdrToHdrEnabled = enabled;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    if (m_directHdrActive && !m_mediaInfo.value(QStringLiteral("isHdr")).toBool()) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("inverse-tone-mapping"), enabled});
    }
    emit enhanceChanged();
}

void MpvPlayerController::setSdrToHdrPeak(int nits) {
    nits = std::clamp(nits, 200, 1000);
    if (m_sdrToHdrPeak == nits) return;
    if (m_sdrToHdrEnabled && deferNativeUnsupported(QStringLiteral("SDR-to-HDR peak level"), [this, nits] { setSdrToHdrPeak(nits); })) return;
    m_sdrToHdrPeak = nits;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setHdrSaturation(int pct) {
    pct = std::clamp(pct, 0, 30);
    if (m_hdrSaturation == pct) return;
    if (pct != 0 && (nativePlaybackSelected() || nativeTransitionPending())
        && deferNativeUnsupported(QStringLiteral("HDR saturation control"), [this, pct] { setHdrSaturation(pct); })) return;
    if ((m_displayTrc == QLatin1String("pq") || m_displayTrc == QLatin1String("hlg"))
        && deferNativeUnsupported(QStringLiteral("HDR saturation control"), [this, pct] { setHdrSaturation(pct); })) return;
    m_hdrSaturation = pct;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setHdrSubtitleDim(bool enabled) {
    if (m_hdrSubtitleDim == enabled) return;
    if (nativePlaybackSelected() || nativeTransitionPending()) {
        if (deferNativeUnsupported(QStringLiteral("HDR subtitle peak"), [this, enabled] { setHdrSubtitleDim(enabled); })) return;
    }
    m_hdrSubtitleDim = enabled;
    applySubtitleStyle();
    emit enhanceChanged();
}

void MpvPlayerController::setSdrEscapeOverride(bool enabled) {
    if (m_sdrEscapeOverride == enabled) return;
    if (enabled && deferNativeUnsupported(QStringLiteral("SDR escape override"), [this, enabled] { setSdrEscapeOverride(enabled); })) return;
    m_sdrEscapeOverride = enabled;
    applyColorManagement();
    emit colorManagementChanged();
}

QString MpvPlayerController::nextQueueTitle() const {
    const int idx = m_queuePolicy.peekNext(m_queueIndex);
    if (idx < 0 || idx >= m_queuePaths.size()) return {};
    if (idx < m_queueTitles.size() && !m_queueTitles[idx].trimmed().isEmpty()) {
        return m_queueTitles[idx].trimmed();
    }
    return QFileInfo(m_queuePaths[idx]).completeBaseName();
}

QString MpvPlayerController::customShadersDir() const {
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
           + QStringLiteral("/lumacinema/shaders");
}

bool MpvPlayerController::isSafeShaderFilename(const QString &name) {
    return ShaderChainManager::isSafeShaderFilename(name);
}

bool MpvPlayerController::loadShaderExtension(const QString &manifestPath) {
    QString error;
    const auto extension = ShaderChainManager::loadExtension(manifestPath, customShadersDir(), &error);
    if (!extension) {
        showOsd(error);
        return false;
    }
    setActiveCustomShaders(extension->shaderNames);
    if (m_activeCustomShaders != extension->shaderNames) return false;
    m_selectedShaderExtension = extension->identifier;
    emit customShadersChanged();
    return true;
}

void MpvPlayerController::refreshCustomShaders() {
    QStringList found;
    const QDir dir(customShadersDir());
    if (dir.exists()) {
        const QFileInfoList entries = dir.entryInfoList(
            {QStringLiteral("*.glsl"), QStringLiteral("*.hook")},
            QDir::Files | QDir::Readable,
            QDir::Name | QDir::IgnoreCase);
        for (const QFileInfo &fi : entries) {
            if (isSafeShaderFilename(fi.fileName())
                && fi.fileName().compare(QStringLiteral("luma_direct_pipeline.glsl"), Qt::CaseInsensitive) != 0) {
                found << fi.fileName();
            }
        }
    }

    QStringList prunedActive;
    for (const QString &name : m_activeCustomShaders) {
        if (found.contains(name)) {
            prunedActive << name;
        }
    }

    const bool availChanged = (found != m_availableCustomShaders);
    const bool activeChanged = (prunedActive != m_activeCustomShaders);
    m_availableCustomShaders = found;
    m_activeCustomShaders = prunedActive;
    if (activeChanged) {
        m_selectedShaderExtension.clear();
        applyCustomShaders();
    }
    if (availChanged || activeChanged) {
        emit customShadersChanged();
    }
}

void MpvPlayerController::toggleCustomShader(const QString &name) {
    if (!isSafeShaderFilename(name)) return;
    if (!m_availableCustomShaders.contains(name)) {
        refreshCustomShaders();
        if (!m_availableCustomShaders.contains(name)) return;
    }
    const bool disabling = m_activeCustomShaders.contains(name);
    if (!disabling && (nativePlaybackSelected() || nativeTransitionPending())) {
        const QDir dir(customShadersDir());
        const QFileInfo info(dir.filePath(name));
        QStringList combined = resolvePresetShaderPaths(m_vulkan && m_vulkan->dp4aSupported());
        for (const QString &p : resolveActiveCustomShaderPaths()) {
            if (!combined.contains(p)) combined.append(p);
        }
        const QString canon = info.canonicalFilePath();
        if (!canon.isEmpty() && !combined.contains(canon)) combined.append(canon);
        size_t totalBytes = 0;
        bool valid = info.isFile() && info.isReadable() && info.size() <= 1024 * 1024;
        for (const QString &p : combined) {
            const QFileInfo fi(p);
            if (!fi.isFile() || !fi.isReadable() || fi.size() > 1024 * 1024) { valid = false; break; }
            totalBytes += static_cast<size_t>(fi.size());
        }
        if (!valid || combined.size() > 16 || totalBytes > 4 * 1024 * 1024) {
            deferNativeUnsupported(QStringLiteral("custom shader unsupported by native budget"),
                [this, name] { toggleCustomShader(name); });
            return;
        }
    }
    m_selectedShaderExtension.clear();
    if (disabling) {
        m_activeCustomShaders.removeAll(name);
        showOsd(QStringLiteral("已停用着色器：%1").arg(name));
    } else {
        m_activeCustomShaders.append(name);
        showOsd(QStringLiteral("已启用着色器：%1").arg(name));
    }
    applyCustomShaders();
    emit customShadersChanged();
}

void MpvPlayerController::moveCustomShader(const QString &name, int delta) {
    if (delta == 0) return;
    const int idx = m_activeCustomShaders.indexOf(name);
    if (idx < 0) return;
    const int nextIdx = std::clamp(idx + delta, 0, static_cast<int>(m_activeCustomShaders.size()) - 1);
    if (nextIdx == idx) return;
    m_selectedShaderExtension.clear();
    m_activeCustomShaders.move(idx, nextIdx);
    applyCustomShaders();
    emit customShadersChanged();
    showOsd(QStringLiteral("着色器顺序：#%1 %2").arg(nextIdx + 1).arg(name));
}

void MpvPlayerController::setActiveCustomShaders(const QStringList &names) {
    refreshCustomShaders();
    QStringList valid;
    for (const QString &n : names) {
        if (isSafeShaderFilename(n) && m_availableCustomShaders.contains(n) && !valid.contains(n)) {
            valid << n;
        }
    }
    if (valid == m_activeCustomShaders) return;
    m_selectedShaderExtension.clear();
    m_activeCustomShaders = valid;
    applyCustomShaders();
    emit customShadersChanged();
}

void MpvPlayerController::clearCustomShaders() {
    if (m_activeCustomShaders.isEmpty()) return;
    m_activeCustomShaders.clear();
    m_selectedShaderExtension.clear();
    applyCustomShaders();
    emit customShadersChanged();
    showOsd(QStringLiteral("已清空自定义 GLSL 着色器链"));
}

void MpvPlayerController::openCustomShadersFolder() {
    const QString dirPath = customShadersDir();
    QDir().mkpath(dirPath);
    QDesktopServices::openUrl(QUrl::fromLocalFile(dirPath));
}

QStringList MpvPlayerController::resolveActiveCustomShaderPaths() const {
    QStringList resolved;
    const QDir dir(customShadersDir());
    const QString baseCanon = dir.canonicalPath();
    if (baseCanon.isEmpty()) return resolved;
    for (const QString &name : m_activeCustomShaders) {
        if (!isSafeShaderFilename(name)) continue;
        const QFileInfo fi(dir.filePath(name));
        if (!fi.isFile()) continue;
        const QString canon = fi.canonicalFilePath();
        if (canon.startsWith(baseCanon + QLatin1Char('/'))) {
            resolved << canon;
        }
    }
    return resolved;
}

void MpvPlayerController::applyCustomShaders() {
    if (nativePlaybackSelected()) { m_native->shaderOverride.reset(); applyNativeRenderSettings(); return; }
    if (nativeTransitionPending()) { m_native->shaderOverride.reset(); return; }
    if (m_directHdrActive) {
        QStringList combined = resolvePresetShaderPaths(m_vulkan && m_vulkan->dp4aSupported());
        for (const QString &cp : resolveActiveCustomShaderPaths()) {
            if (!combined.contains(cp)) combined << cp;
        }
        const QString directPost = shaderPath(QStringLiteral("luma_direct_pipeline.glsl"));
        if (!directPost.isEmpty() && QFileInfo::exists(directPost) && !combined.contains(directPost)) {
            combined << directPost;
        }
        const bool hasSsim = std::any_of(combined.cbegin(), combined.cend(), [](const QString &s) {
            return s.contains(QStringLiteral("SSimDownscaler"), Qt::CaseInsensitive);
        });
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("linear-downscaling"), !hasSsim});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("glsl-shaders"), combined.join(QLatin1Char(':'))});
        m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
        return;
    }
    if (!m_mpv) return;
    // Embedded libmpv always uses MPV_RENDER_API_TYPE_OPENGL (even when Qt Quick's outer shell
    // uses VulkanRingInterop dma-buf), so Vulkan-only GL_EXT_spirv_intrinsics DP4a shaders and
    // mid-file optional float16 #extension directives must not be passed verbatim.
    ShaderChainRequest sreq;
    sreq.preset = m_shaderPreset;
    sreq.customShaderNames = m_activeCustomShaders;
    sreq.customShadersDir = customShadersDir();
    sreq.searchDirs = ShaderChainManager::defaultSearchDirs(QCoreApplication::applicationDirPath());
    sreq.rendererSupportsDp4a = false;
    sreq.openGlCompat = true;
    sreq.highVramHeadroom = (!m_vulkan || !m_vulkan->initialized() || m_vulkan->heavyAiAllowed());
    const ResolvedShaderChain resolved = ShaderChainManager::resolve(sreq);
    mpvSetStringAsync("linear-downscaling", resolved.linearDownscaling ? "yes" : "no");
    const QByteArray joined = resolved.shaderPaths.join(QLatin1Char(':')).toUtf8();
    mpvSetStringAsync("glsl-shaders", joined);
}

int MpvPlayerController::scoreSubtitleLanguage(const QString &filename) {
    return MediaHelpers::scoreSubtitleLanguage(filename);
}

QStringList MpvPlayerController::discoverExternalSubtitles(const QString &mediaPath) {
    return MediaHelpers::discoverExternalSubtitles(mediaPath);
}

void MpvPlayerController::autoDiscoverExternalSubtitles() {
    if (!m_mpv || m_isAudioOnly || m_isLiveStream || m_currentPath.isEmpty()) return;
    if (m_currentPath.contains(QStringLiteral("://"))) return;

    const uint64_t gen = m_session.generation();
    const QString mediaPath = m_currentPath;

    // Snapshot raw external subtitle paths from cached `track-list` (zero sync mpv or FS calls on GUI thread).
    QStringList existingExtPaths;
    for (const QVariant &tv : m_rawTrackList) {
        const QVariantMap tm = tv.toMap();
        if (tm.value(QStringLiteral("type")).toString() == QStringLiteral("sub") &&
            tm.value(QStringLiteral("external")).toBool()) {
            const QString ext = tm.value(QStringLiteral("external-filename")).toString();
            if (!ext.isEmpty()) {
                existingExtPaths.append(ext);
            }
        }
    }

    auto emitter = m_emitter;
    QThreadPool::globalInstance()->start([emitter, gen, mediaPath, existingExtPaths]() {
        const QStringList discovered = MediaHelpers::discoverExternalSubtitles(mediaPath);
        if (discovered.isEmpty()) return;

        // Canonicalize already-loaded external subtitle paths on worker thread so we never duplicate.
        QSet<QString> loadedCanon;
        for (const QString &ext : existingExtPaths) {
            const QString c = QFileInfo(ext).canonicalFilePath();
            loadedCanon.insert(c.isEmpty() ? ext : c);
        }

        QStringList toAdd;
        toAdd.reserve(discovered.size());
        for (const QString &subPath : discovered) {
            if (!loadedCanon.contains(subPath)) {
                toAdd.append(subPath);
            }
        }
        if (toAdd.isEmpty()) return;

        emitter->post([gen, toAdd](MpvPlayerController *self) {
            if (!self->m_mpv || !MpvAsyncHelpers::isGenerationCurrent(gen, self->m_session.generation())
                || self->m_isAudioOnly || self->m_isLiveStream) {
                return;
            }
            int addedCount = 0;
            const bool shouldSelectFirst = (self->m_activeSubtitleTrack <= 0);
            for (const QString &subPath : toAdd) {
                if (self->m_autoDiscoveredSubPaths.contains(subPath)) continue;
                self->m_autoDiscoveredSubPaths.insert(subPath);
                const QByteArray utf8 = subPath.toUtf8();
                const char *flag = (addedCount == 0 && shouldSelectFirst) ? "select" : "auto";
                const char *cmd[] = {"sub-add", utf8.constData(), flag, nullptr};
                mpv_command_async(self->m_mpv, 0, cmd);
                ++addedCount;
            }
        });
    });
}

void MpvPlayerController::resetAbLoopSilent() {
    const bool hadLoop = (m_abLoopA >= 0.0 || m_abLoopB >= 0.0);
    m_abLoopA = -1.0;
    m_abLoopB = -1.0;
    if (m_directHdrActive) {
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("ab-loop-a"), QStringLiteral("no")});
        m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("ab-loop-b"), QStringLiteral("no")});
    } else if (m_mpv) {
        mpvSetStringAsync("ab-loop-a", "no");
        mpvSetStringAsync("ab-loop-b", "no");
    }
    if (hadLoop) {
        emit abLoopChanged();
    }
}

void MpvPlayerController::cycleAbLoop() {
    if (deferNativeUnsupported(QStringLiteral("A-B loop"), [this] { cycleAbLoop(); })) return;
    if ((!m_mpv && !m_directHdrActive) || !hasMedia() || m_isLiveStream) return;
    auto fmtTime = [](double sec) -> QString {
        const int s = std::max(0, static_cast<int>(std::floor(sec)));
        return QStringLiteral("%1:%2")
            .arg(s / 60, 2, 10, QLatin1Char('0'))
            .arg(s % 60, 2, 10, QLatin1Char('0'));
    };

    if (m_abLoopA < 0.0) {
        m_abLoopA = std::max(0.0, m_position);
        m_abLoopB = -1.0;
        double mpvLoopA = activeClipStartSec() + m_abLoopA;
        if (m_directHdrActive) {
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("ab-loop-a"), mpvLoopA});
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("ab-loop-b"), QStringLiteral("no")});
        } else {
            mpv_set_property_async(m_mpv, 0, "ab-loop-a", MPV_FORMAT_DOUBLE, &mpvLoopA);
            mpvSetStringAsync("ab-loop-b", "no");
        }
        emit abLoopChanged();
        showOsd(QStringLiteral("A-B 循环 · 已设起点 A (%1)").arg(fmtTime(m_abLoopA)));
    } else if (m_abLoopB < 0.0) {
        if (m_position <= m_abLoopA + 0.5) {
            showOsd(QStringLiteral("A-B 循环 · 终点 B 需晚于起点 A"));
            return;
        }
        m_abLoopB = m_position;
        double mpvLoopB = activeClipStartSec() + m_abLoopB;
        if (m_directHdrActive) {
            m_directLauncher->sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("ab-loop-b"), mpvLoopB});
        } else {
            mpv_set_property_async(m_mpv, 0, "ab-loop-b", MPV_FORMAT_DOUBLE, &mpvLoopB);
        }
        emit abLoopChanged();
        showOsd(QStringLiteral("A-B 循环已开启 (%1 → %2)").arg(fmtTime(m_abLoopA), fmtTime(m_abLoopB)));
    } else {
        clearAbLoop();
    }
}

void MpvPlayerController::clearAbLoop() {
    const bool hadLoop = (m_abLoopA >= 0.0 || m_abLoopB >= 0.0);
    resetAbLoopSilent();
    if (hadLoop) {
        showOsd(QStringLiteral("A-B 循环已取消"));
    }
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
            emit mediaStateChanged();
            nativeFallbackFileLoaded();
            break;
        case MPV_EVENT_VIDEO_RECONFIG:
        case MPV_EVENT_AUDIO_RECONFIG:
        case MPV_EVENT_PLAYBACK_RESTART: {
            if (m_native && m_native->pauseAfterFallbackSeek
                && ev->event_id == MPV_EVENT_PLAYBACK_RESTART) {
                m_native->pauseAfterFallbackSeek = false;
                int pause = 1;
                mpv_set_property_async(m_mpv, 0, "pause", MPV_FORMAT_FLAG, &pause);
                m_paused = true;
                m_session.setPhase(PlaybackSession::Phase::Paused);
            }
            if (ev->event_id == MPV_EVENT_PLAYBACK_RESTART && m_seekPending) {
                m_seekPending = false;
                if (m_seekPendingGuardTimer) m_seekPendingGuardTimer->stop();
                emit seekPendingChanged();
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
                if (!m_paused && m_alsaDetachedForPause) {
                    reattachAudioAfterPauseRelease();
                }
                syncTimers();
                emit playbackStateChanged();
                break;
            case 2: {
                const double rawPos = *static_cast<double *>(prop->data);
                if (isBoundedClipActive()) {
                    const double relPos = std::max(0.0, rawPos - activeClipStartSec());
                    m_position = (m_duration > 0.0) ? std::min(relPos, m_duration) : relPos;
                } else {
                    m_position = rawPos;
                }
                emit positionChanged();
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
    if (!m_mpv || !m_mpvInitialized) return;
    const uint64_t gen = m_session.generation();
    mpvGetAsync("osd-dimensions", MPV_FORMAT_NODE, [this, gen](int err, const QVariant &val) {
        if (err < 0 || !MpvAsyncHelpers::isGenerationCurrent(gen, m_session.generation())) return;
        applyOsdDimensionsMap(val.toMap());
    });
}

void MpvPlayerController::loadSyncedLyrics(const QString &mediaPath) {
    if (!m_lyricsLines.isEmpty()) {
        m_lyricsLines.clear();
        emit lyricsChanged();
    }
    if (m_currentLyricIndex != -1) {
        m_currentLyricIndex = -1;
        emit currentLyricIndexChanged();
    }
    if (mediaPath.isEmpty() || mediaPath.contains(QStringLiteral("://"))) {
        return;
    }
    const uint64_t gen = m_session.generation();
    auto emitter = m_emitter;
    QThreadPool::globalInstance()->start([emitter, gen, mediaPath]() {
        const QVariantList next = MediaHelpers::loadSyncedLyricsForMedia(mediaPath);
        if (next.isEmpty()) return;
        emitter->post([gen, next](MpvPlayerController *self) {
            if (!MpvAsyncHelpers::isGenerationCurrent(gen, self->m_session.generation())) return;
            if (next != self->m_lyricsLines) {
                self->m_lyricsLines = next;
                emit self->lyricsChanged();
            }
            self->updateCurrentLyricIndex();
        });
    });
}

void MpvPlayerController::updateCurrentLyricIndex() {
    if (m_lyricsLines.isEmpty()) {
        if (m_currentLyricIndex != -1) {
            m_currentLyricIndex = -1;
            emit currentLyricIndexChanged();
        }
        return;
    }
    // Binary search for the latest lyric line with timeSec <= m_position + 0.08
    const double pos = m_position + 0.08;
    int lo = 0;
    int hi = static_cast<int>(m_lyricsLines.size()) - 1;
    int found = -1;
    while (lo <= hi) {
        const int mid = lo + (hi - lo) / 2;
        const double t = m_lyricsLines[mid].toMap().value(QStringLiteral("timeSec")).toDouble();
        if (t <= pos) {
            found = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    if (found != m_currentLyricIndex) {
        m_currentLyricIndex = found;
        emit currentLyricIndexChanged();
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
    rep.video.surfaceHost = m_directHdrActive ? QStringLiteral("external_window")
                                              : surfaceHostKindToString(hs.hostKind);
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
    rep.video.shaderExtensionId = m_selectedShaderExtension;
    rep.video.hdrFormat = m_hdrFormatTag;
    rep.video.decodedFrames = decodedFrameCount();
    rep.video.renderedFrames = hs.presentedFrames;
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

QVariantMap MpvPlayerController::inspectPipeline() const {
    return PipelineDiagnostics::serialize(collectDiagnosticsReport()).toVariantMap();
}

} // namespace luma
