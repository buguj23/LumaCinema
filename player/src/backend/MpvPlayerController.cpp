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
#include <vector>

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
      m_ipcAdapter(std::make_unique<MpvIpcBackendAdapter>(m_directLauncher)),
      m_openGlFallback(std::make_unique<MpvOpenGlFallbackAdapter>(nullptr)),
      m_x11ChildWindow(new X11VideoChildWindow(this)),
      m_emitter(std::make_shared<SafeEmitter<MpvPlayerController>>(this)),
      m_timingBuf(std::make_shared<FrameTimingBuffer>()) {
    initializeNativePlayback();
    if (m_displayColor) {
        connect(m_displayColor, &DisplayColorProbe::profileChanged, this, [this]() {
            applyColorManagement();
            emit colorManagementChanged();
        });
    }
    if (m_vulkan) {
        connect(m_vulkan, &VulkanTelemetry::telemetryChanged, this, [this]() {
            if (!m_mpvInitialized || nativePlaybackSelected() || m_directHdrActive) return;
            const auto &gpu = m_vulkan->gpuCapabilities();
            if ((gpu.nvdecAvailable || gpu.vaapiAvailable) && !HwDecRouter::isHardwareBackend(m_hwdecActive)) {
                applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
            }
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
        if (!activeTransport() || !hasMedia() || paused()) return;
        requestLiveStatsSnapshotAsync(/*seedInitialHistory=*/false);
    });

    connect(m_directLauncher, &DirectHdrLauncher::activeChanged, this, [this](bool active) {
        m_directHdrActive = active;
        if (active) {
            m_autoSubsurfaceLaunchPending = false;
            m_session.setPhase(PlaybackSession::Phase::DirectHdr);
        } else if (hasMedia()) {
            m_session.setPhase(PlaybackSession::Phase::Loading);
        }
        m_hwdecReason = m_directLauncher->lastHwdecReason();
        syncViewportHoleState();
        syncTimers();
        emit backendChanged();
        emit colorManagementChanged();
        emit playbackStateChanged();
        emit mediaInfoChanged();
    });
    connect(m_directLauncher, &DirectHdrLauncher::fileLoaded, this, [this]() {
        if (!m_directHdrActive) return;
        m_lastError.clear();
        m_eofReached = false;
        m_eofReported = false;
        emit errorOccurred(QString());
        applyPipeWireAudioConfig();
        autoDiscoverExternalSubtitles();
        applySubtitleStyle();
        syncTimers();
        emit mediaStateChanged();
    });
    connect(m_directLauncher, &DirectHdrLauncher::seekStarted, this, [this]() {
        if (!m_directHdrActive) return;
        if (!m_seekPending) {
            m_seekPending = true;
            emit seekPendingChanged();
        }
        if (m_seekPendingGuardTimer) m_seekPendingGuardTimer->start();
    });
    connect(m_directLauncher, &DirectHdrLauncher::playbackRestarted, this, [this]() {
        if (!m_directHdrActive) return;
        if (m_seekPending) {
            m_seekPending = false;
            if (m_seekPendingGuardTimer) m_seekPendingGuardTimer->stop();
            emit seekPendingChanged();
        }
    });
    connect(m_directLauncher, &DirectHdrLauncher::endFile, this, [this](const QString &reason, const QString &fileError) {
        if (!m_directHdrActive) return;
        if (m_seekPending) {
            m_seekPending = false;
            if (m_seekPendingGuardTimer) m_seekPendingGuardTimer->stop();
            emit seekPendingChanged();
        }
        if (reason == QLatin1String("eof") && hasMedia()) {
            m_eofReached = true;
            m_session.setPhase(PlaybackSession::Phase::Ended);
            flushPositionSignals(/*forceEmitPosition=*/true, /*forceEmitSeconds=*/false);
            syncTimers();
            emit playbackStateChanged();
            if (!m_eofReported) {
                m_eofReported = true;
                emit playbackFinished(m_currentPath, m_duration, m_duration, m_currentSourceId);
            }
            handleEndOfFileQueuePolicy();
        } else if (reason == QLatin1String("error") && hasMedia()) {
            const QString errReason = fileError.isEmpty() ? QStringLiteral("unknown") : fileError;
            m_session.setPhase(PlaybackSession::Phase::Error);
            m_lastError = QStringLiteral("播放失败：%1（%2）").arg(errReason, UrlSanitizer::redact(m_currentPath));
            emit errorOccurred(m_lastError);
            showOsd(QStringLiteral("播放失败：%1").arg(errReason));
        }
    });
    connect(m_directLauncher, &DirectHdrLauncher::pausedChanged, this, [this](bool p) {
        m_paused = p;
        if (p) {
            flushPositionSignals(/*forceEmitPosition=*/true, /*forceEmitSeconds=*/false);
        }
        emit playbackStateChanged();
        if (p) {
            flushProgress();
        }
    });
    connect(m_directLauncher, &DirectHdrLauncher::positionSynced, this, [this](double pos, bool finalSync) {
        if (m_suppressDirectReturn) return;
        applyPositionUpdate(pos, /*forceEmitPosition=*/finalSync, /*forceEmitSeconds=*/finalSync);
        updateCurrentLyricIndex();
        if (finalSync && !m_directHdrActive && !m_currentPath.isEmpty()) {
            const auto &sessionReq = m_session.request();
            const QString resumeTarget = sessionReq.originalTarget.isEmpty()
                                             ? m_currentPath : sessionReq.originalTarget;
            if (!m_session.embeddedLoadedForCurrent()) {
                // Direct HDR / Wayland subsurface was launched cold (e.g. default Wayland routing,
                // DetailSheet, or --direct-hdr): hand off seamlessly to Tier 2 embedded playback
                // at the exact synced timestamp without re-entering WaylandSubsurface.
                QScopedValueRollback<bool> keepQueue(m_preservingQueue, true);
                loadMediaInternal(resumeTarget, std::max(0.0, pos), m_mediaTitle, sessionReq.httpHeaders,
                                  m_currentSourceId, m_isLiveStream,
                                  sessionReq.clipStartSec, sessionReq.clipEndSec, sessionReq.safePath,
                                  /*forceEmbeddedFallback=*/true);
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
        if (t.contains(QStringLiteral("eofReached"))) {
            const bool eof = t.value(QStringLiteral("eofReached")).toBool();
            if (eof && !m_eofReported && hasMedia()) {
                m_eofReached = true;
                m_eofReported = true;
                emit playbackStateChanged();
                emit playbackFinished(m_currentPath, m_duration, m_duration, m_currentSourceId);
            } else if (!eof && (m_eofReached || m_eofReported)) {
                m_eofReached = false;
                m_eofReported = false;
                emit playbackStateChanged();
            }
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
        if (!m_isAudioOnly && m_mediaInfo.value(QStringLiteral("width")).toInt() > 0
            && m_mediaInfo.value(QStringLiteral("height")).toInt() > 0) {
            if (!m_hasVideoFrame) {
                m_hasVideoFrame = true;
                emit videoFrameChanged();
            }
            if (!m_firstFrameEmittedForLoad && m_directLauncher->estimatedFrameNumber() > 0) {
                m_firstFrameEmittedForLoad = true;
                emit firstFrameRendered();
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
        if (t.contains(QStringLiteral("trackList"))) {
            m_rawTrackList = t.value(QStringLiteral("trackList")).toList();
            rebuildTracksFromCache();
        }
        if (t.contains(QStringLiteral("chapterList"))) {
            m_chapters = t.value(QStringLiteral("chapterList")).toList();
            if (m_chapterIndex >= 0 && m_chapterIndex < m_chapters.size()) {
                m_chapterTitle = m_chapters[m_chapterIndex].toMap().value(QStringLiteral("title")).toString();
            } else {
                m_chapterTitle.clear();
            }
            emit tracksChanged();
        }
        if (t.contains(QStringLiteral("aid"))) {
            const int aid = std::max(0, t.value(QStringLiteral("aid")).toInt());
            if (m_activeAudioTrack != aid) {
                m_activeAudioTrack = aid;
                emit tracksChanged();
            }
        }
        if (t.contains(QStringLiteral("sid"))) {
            const int sid = std::max(0, t.value(QStringLiteral("sid")).toInt());
            if (m_activeSubtitleTrack != sid) {
                m_activeSubtitleTrack = sid;
                emit tracksChanged();
            }
        }
        if (t.contains(QStringLiteral("secondarySid"))) {
            const int secSid = std::max(0, t.value(QStringLiteral("secondarySid")).toInt());
            if (m_secondarySubtitleTrack != secSid) {
                m_secondarySubtitleTrack = secSid;
                emit tracksChanged();
            }
        }
        if (t.contains(QStringLiteral("chapter"))) {
            const int ch = t.value(QStringLiteral("chapter"), -1).toInt();
            if (m_chapterIndex != ch) {
                m_chapterIndex = ch;
                if (m_chapterIndex >= 0 && m_chapterIndex < m_chapters.size()) {
                    m_chapterTitle = m_chapters[m_chapterIndex].toMap().value(QStringLiteral("title")).toString();
                } else {
                    m_chapterTitle.clear();
                }
                emit tracksChanged();
            }
        }
        if (t.contains(QStringLiteral("subDelay"))) {
            const double sd = t.value(QStringLiteral("subDelay")).toDouble();
            if (!qFuzzyCompare(m_subDelay + 100.0, sd + 100.0)) {
                m_subDelay = sd;
                emit timingOffsetChanged();
            }
        }
        if (t.contains(QStringLiteral("audioDelay"))) {
            const double ad = t.value(QStringLiteral("audioDelay")).toDouble();
            if (!qFuzzyCompare(m_audioDelay + 100.0, ad + 100.0)) {
                m_audioDelay = ad;
                emit timingOffsetChanged();
            }
        }
        if (t.contains(QStringLiteral("subText"))) {
            m_currentSubtitleText = MpvAsyncHelpers::formatSubtitleText(
                t.value(QStringLiteral("subText")).toString());
        }
        if (t.contains(QStringLiteral("mediaTitle")) && !m_session.request().explicitTitle) {
            const QString mt = t.value(QStringLiteral("mediaTitle")).toString().trimmed();
            if (!mt.isEmpty() && !mt.contains(QStringLiteral("://")) && m_mediaTitle != mt) {
                m_mediaTitle = mt;
                emit mediaStateChanged();
            }
        }
        if (t.contains(QStringLiteral("estimatedVfFps"))) {
            m_cachedEstimatedVfFps = t.value(QStringLiteral("estimatedVfFps")).toDouble();
        }
        if (t.contains(QStringLiteral("droppedFrames"))) {
            m_cachedFrameDropCount = t.value(QStringLiteral("droppedFrames")).toLongLong();
        }
        if (shaderOptsDirty) {
            m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
        }
    });
    connect(m_directLauncher, &DirectHdrLauncher::processError, this, [this](const QString &msg) {
        if (m_autoSubsurfaceLaunchPending) {
            qWarning().noquote() << "[LumaCinema] Default Wayland subsurface startup error (" << msg
                                 << "); deferring cleanly to Tier 2 embedded fallback.";
            return;
        }
        m_lastError = msg;
        emit errorOccurred(m_lastError);
        showOsd(msg);
    });
    connect(m_directLauncher, &DirectHdrLauncher::lowVramWarning, this, [this](const QString &msg) {
        reportLowVramWarning(msg);
    });
    connect(m_directLauncher, &DirectHdrLauncher::fallbackToEmbeddedRequested, this, [this](const QString &reason) {
        const bool wasAutoSubsurface = m_autoSubsurfaceLaunchPending;
        m_autoSubsurfaceLaunchPending = false;
        if (m_currentPath.isEmpty()) return;
        if (wasAutoSubsurface && !m_lastError.isEmpty()) {
            m_lastError.clear();
            emit errorOccurred(QString());
        }
        const auto &req = m_session.request();
        const QString target = req.target.isEmpty() ? m_currentPath : req.target;
        qWarning().noquote() << "[LumaCinema]"
                             << (wasAutoSubsurface ? "Default Wayland subsurface" : "Direct HDR")
                             << "startup failed (" << reason
                             << "); falling back automatically to Tier 2 embedded playback for"
                             << UrlSanitizer::redact(target);
        QScopedValueRollback<bool> keepQueue(m_preservingQueue, true);
        loadMediaInternal(target, std::max(0.0, m_position), m_mediaTitle, req.httpHeaders,
                          m_currentSourceId, m_isLiveStream,
                          req.clipStartSec, req.clipEndSec, req.safePath,
                          /*forceEmbeddedFallback=*/true);
        if (!wasAutoSubsurface) {
            showOsd(QStringLiteral("Direct HDR 不可用，已自动回退内嵌播放"));
        }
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
            if (!m_vsNvofPluginReady || !m_vulkan || !m_vulkan->initialized()) return;
            const bool isNv = m_vulkan->primaryGpuName().contains(QStringLiteral("NVIDIA"), Qt::CaseInsensitive);
            const bool nvofNow = isNv && m_vulkan->supportsNvOpticalFlow();
            if (m_nvofAvailable != nvofNow) {
                m_nvofAvailable = nvofNow;
                emit enhanceChanged();
            }
        });
    }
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
        if (m_openGlFallback) m_openGlFallback->attachHandle(nullptr);
        m_pendingGetReplies.clear();
        m_pendingSetReplies.clear();
        m_mpvInitialized = false;
        mpv_set_wakeup_callback(m_mpv, nullptr, nullptr);
        mpv_terminate_destroy(m_mpv);
        m_mpv = nullptr;
    }
    if (m_x11ChildWindow) {
        m_x11ChildWindow->destroy();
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
        for (const QChar ch : header) {
            const ushort u = ch.unicode();
            if (u < 0x20 || u == 0x7F) return false;
        }
    }
    setMuted(request.muted);
    if (externalDirectWindowActive()) {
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
        QStringLiteral("vaapi-copy"), QStringLiteral("nvdec"), QStringLiteral("nvdec-copy")};
    const QStringList rawTokens = hwdecOption.split(QLatin1Char(','));
    if (rawTokens.isEmpty() || rawTokens.size() > 8) return;
    QStringList validatedTokens;
    validatedTokens.reserve(rawTokens.size());
    for (const QString &raw : rawTokens) {
        const QString tok = raw.trimmed();
        if (tok.isEmpty() || !allowed.contains(tok)) return;
        if (!validatedTokens.contains(tok)) {
            validatedTokens.append(tok);
        }
    }
    if (validatedTokens.isEmpty()) return;
    const QString normalizedOption = validatedTokens.join(QLatin1Char(','));
    const bool nativeSupported = (normalizedOption == QLatin1String("no")
        || normalizedOption == QLatin1String("auto")
        || normalizedOption == QLatin1String("vaapi"));
    if (!nativeSupported && deferNativeUnsupported(QStringLiteral("hardware decoding"),
        [this, normalizedOption] { applyHwdecOption(normalizedOption); })) return;
    if (nativePlaybackSelected()) {
#if LUMA_HAS_NATIVE_PLACEBO
        if (m_native->engine) {
            m_native->engine->applyHwdecOption(normalizedOption);
            refreshNativeMetadata();
        }
#endif
        return;
    }
    if (auto *tx = activeTransport()) {
        tx->setPropertyString(QStringLiteral("hwdec"), normalizedOption);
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
    if (auto *tx = activeTransport()) {
        tx->setPropertyBool(QStringLiteral("linear-downscaling"), linearDownscaling);
        tx->setPropertyString(QStringLiteral("glsl-shaders"), chain);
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
    if (active && activeTransport() && hasMedia()) {
        requestLiveStatsSnapshotAsync(/*seedInitialHistory=*/true);
    }
}

void MpvPlayerController::syncTimers() {
    const bool activeEmbedded = hasMedia() && !m_paused && !m_directHdrActive;
    const bool activeStatsTransport = hasMedia() && !paused() && activeTransport() != nullptr;
    if (m_pipewire) {
        m_pipewire->setPlaybackActive(hasMedia() && !paused());
    }
    if (activeEmbedded) {
        if (!m_progressTimer->isActive()) m_progressTimer->start();
    } else {
        if (m_progressTimer->isActive()) m_progressTimer->stop();
    }
    if (activeStatsTransport && m_statsOverlayActive && !nativePlaybackSelected() && !nativeTransitionPending()) {
        if (!m_bitrateTimer->isActive()) m_bitrateTimer->start();
    } else {
        if (m_bitrateTimer->isActive()) m_bitrateTimer->stop();
    }
}

void MpvPlayerController::ensureInitialized() {
    const bool hadMpv = (m_mpv != nullptr);
    if (!m_mpv) {
        initMpv();
    }
    if (!m_engineActive) {
        m_engineActive = true;
        emit engineStateChanged();
    } else if (!hadMpv && m_mpv) {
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
    const bool softwareGl = m_vulkan && m_vulkan->isSoftwareRasterizer();
    MpvOpenGlFallbackAdapter::configureFallbackOptions(m_mpv, softwareGl);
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
    mpv_set_option_string(m_mpv, "mute", m_muted ? "yes" : "no");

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
    if (m_openGlFallback) {
        m_openGlFallback->setSoftwareRenderer(m_vulkan && m_vulkan->isSoftwareRasterizer());
        m_openGlFallback->attachHandle(m_mpv);
    }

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

void MpvPlayerController::mpvSetStringListAsync(const char *prop,
                                                const QStringList &values,
                                                std::function<void(int)> onReply) {
    if (!m_mpv || !prop) return;
    std::vector<QByteArray> utf8Storage;
    utf8Storage.reserve(static_cast<size_t>(values.size()));
    for (const QString &v : values) {
        utf8Storage.push_back(v.toUtf8());
    }
    std::vector<mpv_node> items;
    items.reserve(utf8Storage.size());
    for (QByteArray &buf : utf8Storage) {
        mpv_node item{};
        item.format = MPV_FORMAT_STRING;
        item.u.string = buf.data();
        items.push_back(item);
    }
    mpv_node_list list{};
    list.num = static_cast<int>(items.size());
    list.values = items.empty() ? nullptr : items.data();
    list.keys = nullptr;

    mpv_node root{};
    root.format = MPV_FORMAT_NODE_ARRAY;
    root.u.list = &list;

    if (!m_mpvInitialized) {
        const int err = mpv_set_option(m_mpv, prop, MPV_FORMAT_NODE, &root);
        if (onReply) onReply(err);
        return;
    }
    const uint64_t replyId = onReply ? nextAsyncPropertyReplyId() : 0;
    if (onReply) {
        m_pendingSetReplies.insert(replyId, std::move(onReply));
    }
    const int err = mpv_set_property_async(m_mpv, replyId, prop, MPV_FORMAT_NODE, &root);
    if (err < 0 && replyId != 0) {
        if (auto cb = m_pendingSetReplies.take(replyId)) {
            cb(err);
        }
    }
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

void MpvPlayerController::setWaylandBridge(WaylandNativeBridge *bridge) {
    if (m_waylandBridge == bridge) return;
    if (m_waylandBridge) {
        disconnect(m_waylandBridge, nullptr, this, nullptr);
    }
    m_waylandBridge = bridge;
    if (m_directLauncher) {
        m_directLauncher->setWaylandDisplayAdapter(bridge ? bridge->adapter() : nullptr);
    }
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
    connect(m_viewportItem, &VideoViewportItem::videoHoleGeometryChanged, this,
            [this](const QRectF &windowRect, qreal dpr, bool visible) {
                if (m_directLauncher && (m_directLauncher->isEmbeddedWaylandSubsurface() || m_autoSubsurfaceLaunchPending)) {
                    m_directLauncher->syncSubsurfaceGeometry(windowRect, dpr, visible);
                }
                if (m_x11ChildWindow && m_x11ChildWindow->isValid()) {
                    const bool showX11 = visible && m_directHdrActive
                                         && m_directLauncher->activeEmbedMode() == DirectEmbedMode::X11Wid;
                    m_x11ChildWindow->syncGeometry(windowRect, dpr, showX11);
                }
            });
    if (m_directLauncher && (m_autoSubsurfaceLaunchPending || m_directLauncher->isEmbeddedWaylandSubsurface())) {
        m_directLauncher->syncSubsurfaceGeometry(
            m_viewportItem->currentWindowGeometry(),
            m_viewportItem->currentDevicePixelRatio(),
            m_viewportItem->isVisible());
    }
    syncViewportHoleState();
    if (m_viewportItem->renderReady()) {
        setRenderContextReady(true);
    }
}

DirectEmbedMode MpvPlayerController::resolveDirectEmbedMode() const {
    const QByteArray overrideMode = qgetenv("LUMA_DIRECT_EMBED_MODE").trimmed().toLower();
    if (overrideMode == "external") {
        return DirectEmbedMode::ExternalWindow;
    }
    if (overrideMode == "wayland-subsurface") {
        return DirectEmbedMode::WaylandSubsurface;
    }
    if (overrideMode == "x11-wid" && X11VideoChildWindow::isSupportedOnCurrentPlatform()) {
        return DirectEmbedMode::X11Wid;
    }
    if (m_directLauncher && m_directLauncher->canUseWaylandSubsurface()) {
        return DirectEmbedMode::WaylandSubsurface;
    }
    if (X11VideoChildWindow::isSupportedOnCurrentPlatform()
        && m_viewportItem && m_viewportItem->window()
        && qEnvironmentVariableIntValue("LUMA_X11_WID_EMBED") == 1) {
        return DirectEmbedMode::X11Wid;
    }
    return DirectEmbedMode::ExternalWindow;
}

DefaultPlaybackRoute MpvPlayerController::evaluateDefaultPlaybackRoute(const PlaybackSession::Request &req,
                                                                       bool forceEmbeddedFallback) const {
    if (forceEmbeddedFallback) {
        return DefaultPlaybackRoute::EmbeddedFallback;
    }
    if (m_defaultRouteOverrideForTest.has_value()) {
        if (req.audioOnly || req.isBoundedClip() || nativeVideoEngineEnabled()) {
            return DefaultPlaybackRoute::EmbeddedFallback;
        }
        return *m_defaultRouteOverrideForTest;
    }
    DefaultPlaybackRoutingInput in;
    in.platformName = QGuiApplication::platformName();
    in.waylandSubsurfaceCapable = m_directLauncher && m_directLauncher->canUseWaylandSubsurface();
    in.x11WidCapable = X11VideoChildWindow::isSupportedOnCurrentPlatform();
    in.audioOnly = req.audioOnly;
    in.boundedClip = req.isBoundedClip();
    in.nativeEngineEnabled = nativeVideoEngineEnabled();
    in.forceEmbeddedFallback = forceEmbeddedFallback;
    in.embedModeOverride = QString::fromUtf8(qgetenv("LUMA_DIRECT_EMBED_MODE"));
    return decideDefaultPlaybackRoute(in);
}

void MpvPlayerController::syncViewportHoleState() {
    const bool hole = videoHoleActive();
    if (m_viewportItem) {
        m_viewportItem->setVideoHoleMode(hole);
    }
    if (m_directLauncher && m_directLauncher->isEmbeddedWaylandSubsurface() && m_viewportItem) {
        const bool showSubsurface = hole && m_viewportItem->isVisible();
        m_directLauncher->syncSubsurfaceGeometry(
            m_viewportItem->currentWindowGeometry(),
            m_viewportItem->currentDevicePixelRatio(),
            showSubsurface);
    }
    if (m_x11ChildWindow && m_x11ChildWindow->isValid()) {
        if (!hole || !m_directLauncher || m_directLauncher->activeEmbedMode() != DirectEmbedMode::X11Wid) {
            m_x11ChildWindow->syncGeometry(QRectF(), 1.0, false);
        } else if (m_viewportItem) {
            m_x11ChildWindow->syncGeometry(
                m_viewportItem->currentWindowGeometry(),
                m_viewportItem->currentDevicePixelRatio(),
                m_viewportItem->isVisible());
        }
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

bool MpvPlayerController::captureDirectVideoFrame(const QString &outputPath, int timeoutMs) {
    if (!m_directHdrActive || !m_directLauncher) {
        return false;
    }
    return m_directLauncher->captureWindowScreenshotSync(outputPath, timeoutMs);
}

QRectF MpvPlayerController::videoViewportGeometryInWindow() const {
    return m_viewportItem ? m_viewportItem->currentWindowGeometry() : QRectF();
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

void MpvPlayerController::applyHwDecRouting(const QString &codec) {
    if (nativePlaybackSelected()) return;
    if (m_vulkan && !m_vulkan->initialized()) {
        m_vulkan->ensureInitialized();
    }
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
        loadMediaInternal(pending->target, pending->resumeSec, pending->title,
                          pending->httpHeaders, pending->sourceId, pending->liveStream,
                          pending->clipStartSec, pending->clipEndSec, pending->logicalPath,
                          /*forceEmbeddedFallback=*/true);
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

void MpvPlayerController::applyPositionUpdate(double newPos, bool forceEmitPosition, bool forceEmitSeconds) {
    static constexpr double kPositionEmitDeltaSec = 0.05;
    static constexpr qint64 kPositionEmitIntervalMs = 50;

    m_position = newPos;
    const int newSeconds = std::max(0, static_cast<int>(std::floor(std::max(0.0, m_position))));
    const bool secondsChanged = (newSeconds != m_positionSeconds);
    if (secondsChanged) {
        m_positionSeconds = newSeconds;
    }

    const bool hasPriorEmit = (m_lastEmittedPosition >= 0.0);
    const bool moved = !hasPriorEmit || !qFuzzyCompare(m_position + 1.0, m_lastEmittedPosition + 1.0);
    const bool deltaReached = !hasPriorEmit || (std::abs(m_position - m_lastEmittedPosition) >= kPositionEmitDeltaSec);
    const bool intervalReached = moved && (!m_lastPositionEmitTimer.isValid()
                                           || m_lastPositionEmitTimer.elapsed() >= kPositionEmitIntervalMs);

    if (forceEmitPosition || m_forceNextPositionEmit || deltaReached || intervalReached) {
        m_forceNextPositionEmit = false;
        m_lastEmittedPosition = m_position;
        m_lastPositionEmitTimer.restart();
        emit positionChanged();
    }

    if (secondsChanged || forceEmitSeconds) {
        emit positionSecondsChanged();
    }
}

void MpvPlayerController::flushPositionSignals(bool forceEmitPosition, bool forceEmitSeconds) {
    applyPositionUpdate(m_position, forceEmitPosition, forceEmitSeconds);
}

void MpvPlayerController::resetPositionState(double pos, bool emitSignals) {
    m_position = std::max(0.0, pos);
    m_positionSeconds = std::max(0, static_cast<int>(std::floor(m_position)));
    if (emitSignals) {
        m_forceNextPositionEmit = false;
        m_lastEmittedPosition = m_position;
        m_lastPositionEmitTimer.restart();
        emit positionChanged();
        emit positionSecondsChanged();
    } else {
        m_lastEmittedPosition = -1.0;
        m_lastPositionEmitTimer.invalidate();
        m_forceNextPositionEmit = true;
    }
}

void MpvPlayerController::feedTimePosForTest(double rawPos) {
    double nextPos = rawPos;
    if (isBoundedClipActive()) {
        const double relPos = std::max(0.0, rawPos - activeClipStartSec());
        nextPos = (m_duration > 0.0) ? std::min(relPos, m_duration) : relPos;
    }
    applyPositionUpdate(nextPos, /*forceEmitPosition=*/false, /*forceEmitSeconds=*/false);
    updateCurrentLyricIndex();
}

} // namespace luma
