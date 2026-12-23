#include "backend/MpvPlayerController.hpp"
#include "core/UrlSanitizer.hpp"

#include <mpv/client.h>

#include <QClipboard>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <cmath>
#include <numeric>

namespace luma {

namespace {

constexpr uint64_t kReplyScreenshot = 1001;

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

QString mpvGetString(mpv_handle *mpv, const char *prop) {
    if (!mpv) return {};
    char *raw = mpv_get_property_string(mpv, prop);
    if (!raw) return {};
    QString s = QString::fromUtf8(raw);
    mpv_free(raw);
    return s;
}

double mpvGetDouble(mpv_handle *mpv, const char *prop) {
    if (!mpv) return 0.0;
    double val = 0.0;
    mpv_get_property(mpv, prop, MPV_FORMAT_DOUBLE, &val);
    return val;
}

int64_t mpvGetInt(mpv_handle *mpv, const char *prop) {
    if (!mpv) return 0;
    int64_t val = 0;
    mpv_get_property(mpv, prop, MPV_FORMAT_INT64, &val);
    return val;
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
                                         QObject *parent)
    : QObject(parent),
      m_vulkan(vulkan),
      m_pipewire(pipewire),
      m_directLauncher(new DirectHdrLauncher(this)),
      m_emitter(std::make_shared<SafeEmitter<MpvPlayerController>>(this)),
      m_timingBuf(std::make_shared<FrameTimingBuffer>()) {
    m_osdTimer = new QTimer(this);
    m_osdTimer->setSingleShot(true);
    m_osdTimer->setInterval(1700);
    connect(m_osdTimer, &QTimer::timeout, this, [this]() {
        m_osdText.clear();
        emit osdChanged();
    });

    // Timers ONLY run while actively playing (zero idle wakeups!)
    m_progressTimer = new QTimer(this);
    m_progressTimer->setInterval(5000);
    connect(m_progressTimer, &QTimer::timeout, this, [this]() {
        if (hasMedia() && !m_directHdrActive && !m_paused && m_duration > 1.0 && !m_isLiveStream) {
            emit progressSnapshot(m_currentPath, m_mediaTitle, m_position, m_duration, m_currentSourceId);
        }
    });

    m_bitrateTimer = new QTimer(this);
    m_bitrateTimer->setInterval(1000);
    connect(m_bitrateTimer, &QTimer::timeout, this, [this]() {
        if (!m_mpv || !hasMedia() || m_paused || m_directHdrActive) return;
        const double kbps = mpvGetDouble(m_mpv, "video-bitrate") / 1000.0;
        const double audioKbps = mpvGetDouble(m_mpv, "audio-bitrate") / 1000.0;
        const double fps = mpvGetDouble(m_mpv, "estimated-vf-fps");
        const double avsync = mpvGetDouble(m_mpv, "avsync") * 1000.0;
        const qint64 dropped = mpvGetInt(m_mpv, "frame-drop-count");
        const qint64 voDropped = mpvGetInt(m_mpv, "vo-drop-frame-count");
        const double cacheSpeed = mpvGetDouble(m_mpv, "cache-speed") / 1024.0; // KB/s
        const double cacheDur = mpvGetDouble(m_mpv, "demuxer-cache-duration");

        m_videoBitrateKbps = kbps;
        const double sampleVal = kbps > 0.1 ? kbps : audioKbps;
        m_bitrateHistory.append(sampleVal);
        while (m_bitrateHistory.size() > 60) {
            m_bitrateHistory.removeFirst();
        }
        QVariantMap stats;
        stats[QStringLiteral("videoBitrateKbps")] = kbps;
        stats[QStringLiteral("audioBitrateKbps")] = audioKbps;
        stats[QStringLiteral("estimatedFps")] = fps;
        stats[QStringLiteral("avSyncMs")] = avsync;
        stats[QStringLiteral("droppedFrames")] = static_cast<qlonglong>(dropped);
        stats[QStringLiteral("voDroppedFrames")] = static_cast<qlonglong>(voDropped);
        stats[QStringLiteral("cacheSpeedKBps")] = cacheSpeed;
        stats[QStringLiteral("cacheDurationSec")] = cacheDur;
        m_liveStats = stats;
        emit bitrateChanged();
    });

    connect(m_directLauncher, &DirectHdrLauncher::activeChanged, this, [this](bool active) {
        m_directHdrActive = active;
        m_hwdecReason = m_directLauncher->lastHwdecReason();
        syncTimers();
        emit backendChanged();
        emit playbackStateChanged();
        emit mediaInfoChanged();
    });
    connect(m_directLauncher, &DirectHdrLauncher::pausedChanged, this, [this](bool) {
        emit playbackStateChanged();
    });
    connect(m_directLauncher, &DirectHdrLauncher::positionSynced, this, [this](double pos, bool finalSync) {
        m_position = pos;
        emit positionChanged();
        if (finalSync && m_mpv && !m_directHdrActive) {
            const QByteArray sec = QByteArray::number(std::max(0.0, pos), 'f', 3);
            const char *cmd[] = {"seek", sec.constData(), "absolute", nullptr};
            mpv_command_async(m_mpv, 0, cmd);
        }
        if (hasMedia() && m_duration > 1.0 && !m_isLiveStream) {
            emit progressSnapshot(m_currentPath, m_mediaTitle, m_position, m_duration, m_currentSourceId);
        }
    });
    connect(m_directLauncher, &DirectHdrLauncher::processError, this, [this](const QString &msg) {
        m_lastError = msg;
        emit errorOccurred(m_lastError);
        showOsd(msg);
    });

    if (m_pipewire) {
        connect(m_pipewire, &PipeWireController::audioConfigChanged,
                this, &MpvPlayerController::applyPipeWireAudioConfig);
    }
}

MpvPlayerController::~MpvPlayerController() {
    m_emitter->invalidate();
    flushProgress();
    m_directLauncher->stop(true);
    if (m_mpv) {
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

bool MpvPlayerController::detectLiveUrl(const QString &path) {
    const QString low = path.trimmed().toLower();
    if (low.startsWith(QStringLiteral("rtmp://")) || low.startsWith(QStringLiteral("rtmps://")) ||
        low.startsWith(QStringLiteral("rtsp://")) || low.startsWith(QStringLiteral("rtp://")) ||
        low.startsWith(QStringLiteral("udp://"))) {
        return true;
    }
    const QString clean = low.section(QLatin1Char('#'), 0, 0).section(QLatin1Char('?'), 0, 0);
    return clean.endsWith(QStringLiteral(".m3u8")) || clean.endsWith(QStringLiteral(".mpd")) ||
           ((low.startsWith(QStringLiteral("http://")) || low.startsWith(QStringLiteral("https://"))) &&
            (clean.endsWith(QStringLiteral(".ts")) || clean.endsWith(QStringLiteral(".flv")) ||
             clean.contains(QStringLiteral("/live/"))));
}

void MpvPlayerController::syncTimers() {
    const bool activeEmbedded = hasMedia() && !m_paused && !m_directHdrActive;
    if (activeEmbedded) {
        if (!m_progressTimer->isActive()) m_progressTimer->start();
        if (!m_bitrateTimer->isActive()) m_bitrateTimer->start();
    } else {
        if (m_progressTimer->isActive()) m_progressTimer->stop();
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

    mpv_set_option_string(m_mpv, "terminal", "no");
    mpv_set_option_string(m_mpv, "msg-level", "all=warn");
    mpv_set_option_string(m_mpv, "vo", "libmpv");
    mpv_set_option_string(m_mpv, "ao", "pipewire,pulse,alsa");
    mpv_set_option_string(m_mpv, "audio-client-name", "LumaCinema");
    mpv_set_option_string(m_mpv, "keep-open", "yes");
    mpv_set_option_string(m_mpv, "idle", "yes");
    mpv_set_option_string(m_mpv, "sub-auto", "fuzzy");
    mpv_set_option_string(m_mpv, "slang", "zh,chi,chs,cht,zho,en,eng");
    mpv_set_option_string(m_mpv, "alang", "ja,jpn,zh,chi,en,eng");
    mpv_set_option_string(m_mpv, "demuxer-max-bytes", "256MiB");
    mpv_set_option_string(m_mpv, "demuxer-max-back-bytes", "64MiB");
    mpv_set_option_string(m_mpv, "hdr-compute-peak", "yes");
    mpv_set_option_string(m_mpv, "tone-mapping", m_toneMapping.toUtf8().constData());
    mpv_set_option_string(m_mpv, "gamut-mapping-mode", m_gamutMode.toUtf8().constData());
    mpv_set_option_string(m_mpv, "sub-shadow-offset", "1.5");
    mpv_set_option_string(m_mpv, "sub-border-size", QByteArray::number(m_subBorderSize, 'f', 1).constData());
    mpv_set_option_string(m_mpv, "sub-scale", QByteArray::number(m_subScale, 'f', 2).constData());
    mpv_set_option_string(m_mpv, "sub-pos", QByteArray::number(m_subPos).constData());

    applyHwDecRouting(QString());

    if (mpv_initialize(m_mpv) < 0) {
        m_lastError = QStringLiteral("Failed to initialize libmpv");
        mpv_destroy(m_mpv);
        m_mpv = nullptr;
        emit errorOccurred(m_lastError);
        return;
    }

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

    auto *ctx = new MpvWakeupCtx{m_emitter};
    connect(this, &QObject::destroyed, [ctx]() { delete ctx; });
    mpv_set_wakeup_callback(m_mpv, onMpvWakeup, ctx);

    applyMyPlayerGoToneCurve();
    applySubtitleStyle();
    applyShaderPreset();
    applyPipeWireAudioConfig();
    if (!m_activeAudioDevice.isEmpty() && m_activeAudioDevice != QStringLiteral("auto")) {
        const QString mpvDev = QStringLiteral("pipewire/") + m_activeAudioDevice;
        mpv_set_property_string(m_mpv, "audio-device", mpvDev.toUtf8().constData());
    }
    if (!qFuzzyCompare(m_volume, 100.0)) {
        mpv_set_property_async(m_mpv, 0, "volume", MPV_FORMAT_DOUBLE, &m_volume);
    }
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

bool MpvPlayerController::hasActiveEnhancement() const {
    return toneLiftFactor() > 1.001 || m_enhanceEnabled || m_sdrToHdrEnabled || m_hdrSaturation > 0;
}

bool MpvPlayerController::postShaderNeeded() const {
    return hasActiveEnhancement() || m_abSplitEnabled || m_hdrAnalysisMode > 0;
}

void MpvPlayerController::applyHwDecRouting(const QString &codec) {
    if (!m_mpv) return;
    if (!m_hwdecEnabled) {
        m_hwdecReason = QStringLiteral("软件解码模式 (用户手动关闭硬解)");
        mpv_set_property_string(m_mpv, "hwdec", "no");
        return;
    }
    const bool isNvidia = m_vulkan && m_vulkan->primaryGpuName().contains(QStringLiteral("NVIDIA"), Qt::CaseInsensitive);
    const bool vkVideo = m_vulkan && m_vulkan->supportsVulkanVideo();
    const auto decision = HwDecRouter::decide(
        m_directHdrActive ? RenderBackendMode::CinemaDirectWaylandVk : RenderBackendMode::EmbeddedQtGL,
        codec, isNvidia, vkVideo);
    m_hwdecReason = decision.reason;
    mpv_set_property_string(m_mpv, "hwdec", decision.hwdecOption.toUtf8().constData());
}

void MpvPlayerController::setRenderContextReady(bool ready) {
    m_renderContextReady = ready;
    if (ready && !m_pendingPath.isEmpty() && !m_directHdrActive) {
        const QString p = m_pendingPath;
        const QString t = m_pendingTitle;
        const double r = m_pendingResumeSec;
        const QStringList hdrs = m_pendingHeaders;
        const int sid = m_pendingSourceId;
        const bool live = m_pendingLiveStream;
        m_pendingPath.clear();
        m_pendingTitle.clear();
        m_pendingHeaders.clear();
        m_pendingResumeSec = 0.0;
        m_pendingSourceId = 0;
        m_pendingLiveStream = false;
        loadMedia(p, r, t, hdrs, sid, live);
    }
}

void MpvPlayerController::loadLiveChannel(const QString &url, const QString &channelName) {
    loadMedia(url, 0.0, channelName, {}, 0, true);
}

void MpvPlayerController::loadMedia(const QString &pathOrUrl,
                                    double resumeSec,
                                    const QString &displayTitle,
                                    const QStringList &httpHeaders,
                                    int sourceId,
                                    bool liveStream) {
    if (pathOrUrl.trimmed().isEmpty()) {
        return;
    }

    ensureInitialized();
    if (!m_mpv) return;

    flushProgress();
    if (m_directHdrActive) {
        m_directLauncher->stop();
    }

    QString target = pathOrUrl.trimmed();
    if (target.startsWith(QStringLiteral("file://"))) {
        target = QUrl(target).toLocalFile();
    }

    const QString safePath = UrlSanitizer::redact(target);

    // Reset ALL stale metadata immediately
    m_lastError.clear();
    m_position = 0.0;
    m_duration = 0.0;
    m_videoBitrateKbps = 0.0;
    m_bitrateHistory.clear();
    m_liveStats.clear();
    m_eofReached = false;
    m_resumedFromSec = (resumeSec > 5.0) ? resumeSec : 0.0;
    m_isAudioOnly = isAudioPath(safePath);
    m_isLiveStream = liveStream || detectLiveUrl(safePath);
    m_hdrFormatTag.clear();
    m_mediaInfo.clear();
    m_audioTracks.clear();
    m_subtitleTracks.clear();
    m_chapters.clear();
    m_activeAudioTrack = 0;
    m_activeSubtitleTrack = 0;
    m_secondarySubtitleTrack = 0;
    m_chapterIndex = -1;
    m_chapterTitle.clear();
    m_timingBuf->reset();

    m_currentPath = safePath;
    m_currentSourceId = sourceId;
    m_currentHttpHeaders = httpHeaders;
    m_hasExplicitTitle = !displayTitle.trimmed().isEmpty();
    if (m_hasExplicitTitle) {
        m_mediaTitle = displayTitle.trimmed();
    } else {
        m_mediaTitle = QFileInfo(safePath).completeBaseName();
        if (m_mediaTitle.isEmpty()) m_mediaTitle = safePath;
    }

    if (!m_renderContextReady) {
        m_pendingPath = target;
        m_pendingTitle = displayTitle;
        m_pendingHeaders = httpHeaders;
        m_pendingResumeSec = resumeSec;
        m_pendingSourceId = sourceId;
        m_pendingLiveStream = m_isLiveStream;
        emit mediaStateChanged();
        emit mediaInfoChanged();
        emit tracksChanged();
        return;
    }

    if (!httpHeaders.isEmpty()) {
        const QByteArray joined = httpHeaders.join(QLatin1Char(',')).toUtf8();
        mpv_set_property_string(m_mpv, "http-header-fields", joined.constData());
    } else {
        mpv_set_property_string(m_mpv, "http-header-fields", "");
    }

    if (resumeSec > 1.0 && !m_isLiveStream) {
        const QByteArray startOpt = QByteArray::number(resumeSec, 'f', 2);
        mpv_set_property_string(m_mpv, "start", startOpt.constData());
    } else {
        mpv_set_property_string(m_mpv, "start", "none");
    }

    const QByteArray utf8 = target.toUtf8();
    const char *cmd[] = {"loadfile", utf8.constData(), "replace", nullptr};
    mpv_command_async(m_mpv, 0, cmd);

    int pauseFlag = 0;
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
                                   const QVariantList &headersList) {
    m_queuePaths = paths;
    m_queueTitles = titles;
    m_queueSourceIds.clear();
    m_queueHeaders.clear();
    for (int i = 0; i < paths.size(); ++i) {
        m_queueSourceIds.append(i < sourceIds.size() ? sourceIds[i].toInt() : 0);
        m_queueHeaders.append(i < headersList.size() ? headersList[i].toStringList() : QStringList{});
    }
    m_queueIndex = std::clamp(startIndex, -1, static_cast<int>(paths.size()) - 1);
    emit queueChanged();
}

bool MpvPlayerController::playNextInQueue() {
    if (m_queueIndex >= 0 && m_queueIndex + 1 < m_queuePaths.size()) {
        ++m_queueIndex;
        const QString title = (m_queueIndex < m_queueTitles.size()) ? m_queueTitles[m_queueIndex] : QString();
        const int sid = (m_queueIndex < m_queueSourceIds.size()) ? m_queueSourceIds[m_queueIndex] : 0;
        const QStringList hdrs = (m_queueIndex < m_queueHeaders.size()) ? m_queueHeaders[m_queueIndex] : QStringList{};
        loadMedia(m_queuePaths[m_queueIndex], 0.0, title, hdrs, sid, m_isLiveStream);
        emit queueChanged();
        showOsd(QStringLiteral("下一项：%1").arg(m_mediaTitle));
        return true;
    }
    return false;
}

bool MpvPlayerController::playPrevInQueue() {
    if (m_queueIndex > 0 && m_queueIndex - 1 < m_queuePaths.size()) {
        --m_queueIndex;
        const QString title = (m_queueIndex < m_queueTitles.size()) ? m_queueTitles[m_queueIndex] : QString();
        const int sid = (m_queueIndex < m_queueSourceIds.size()) ? m_queueSourceIds[m_queueIndex] : 0;
        const QStringList hdrs = (m_queueIndex < m_queueHeaders.size()) ? m_queueHeaders[m_queueIndex] : QStringList{};
        loadMedia(m_queuePaths[m_queueIndex], 0.0, title, hdrs, sid, m_isLiveStream);
        emit queueChanged();
        showOsd(QStringLiteral("上一项：%1").arg(m_mediaTitle));
        return true;
    }
    return false;
}

void MpvPlayerController::togglePause() {
    if (m_eofReached && !m_directHdrActive) {
        replayFromStart();
        return;
    }
    setPaused(!paused());
}

void MpvPlayerController::setPaused(bool pause) {
    if (m_directHdrActive) {
        m_directLauncher->setPausedAsync(pause);
        return;
    }
    if (!m_mpv) return;
    if (pause) flushProgress();
    int flag = pause ? 1 : 0;
    mpv_set_property_async(m_mpv, 0, "pause", MPV_FORMAT_FLAG, &flag);
}

void MpvPlayerController::replayFromStart() {
    m_eofReached = false;
    seekAbsolute(0.0);
    setPaused(false);
    emit playbackStateChanged();
    showOsd(QStringLiteral("从头播放"));
}

void MpvPlayerController::stop() {
    flushProgress();
    m_directLauncher->stop();

    // Clear ANY pending deferred load so closing before renderContextReady NEVER causes zombie playback!
    m_pendingPath.clear();
    m_pendingTitle.clear();
    m_pendingHeaders.clear();
    m_pendingResumeSec = 0.0;
    m_pendingSourceId = 0;
    m_pendingLiveStream = false;

    if (m_mpv) {
        const char *cmd[] = {"stop", nullptr};
        mpv_command_async(m_mpv, 0, cmd);
    }
    m_currentPath.clear();
    m_currentSourceId = 0;
    m_currentHttpHeaders.clear();
    m_mediaTitle.clear();
    m_hasExplicitTitle = false;
    m_paused = true;
    m_eofReached = false;
    m_isAudioOnly = false;
    m_isLiveStream = false;
    m_hdrFormatTag.clear();
    m_resumedFromSec = 0.0;
    m_position = 0.0;
    m_duration = 0.0;
    m_videoBitrateKbps = 0.0;
    m_bitrateHistory.clear();
    m_liveStats.clear();
    m_mediaInfo.clear();
    m_audioTracks.clear();
    m_subtitleTracks.clear();
    m_chapters.clear();
    syncTimers();
    emit mediaStateChanged();
    emit playbackStateChanged();
    emit mediaInfoChanged();
    emit tracksChanged();
    emit positionChanged();
    emit bitrateChanged();
}

void MpvPlayerController::seekAbsolute(double seconds) {
    const double clamped = std::max(0.0, seconds);
    m_eofReached = false;
    if (m_directHdrActive) {
        m_directLauncher->seekAbsoluteAsync(clamped);
        m_position = clamped;
        emit positionChanged();
        return;
    }
    if (!m_mpv) return;
    const QByteArray sec = QByteArray::number(clamped, 'f', 3);
    const char *cmd[] = {"seek", sec.constData(), "absolute", nullptr};
    mpv_command_async(m_mpv, 0, cmd);
}

void MpvPlayerController::seekRelative(double deltaSeconds) {
    m_eofReached = false;
    if (m_directHdrActive) {
        m_directLauncher->seekRelativeAsync(deltaSeconds);
        showOsd(deltaSeconds >= 0 ? QStringLiteral("快进 %1 秒").arg(static_cast<int>(std::round(deltaSeconds)))
                                  : QStringLiteral("后退 %1 秒").arg(static_cast<int>(std::round(-deltaSeconds))));
        return;
    }
    if (!m_mpv) return;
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
    if (!m_mpv) return;
    const char *cmd[] = {"frame-step", nullptr};
    mpv_command_async(m_mpv, 0, cmd);
    showOsd(QStringLiteral("下一帧"));
}

void MpvPlayerController::frameBackStep() {
    if (!m_mpv) return;
    const char *cmd[] = {"frame-back-step", nullptr};
    mpv_command_async(m_mpv, 0, cmd);
    showOsd(QStringLiteral("上一帧"));
}

void MpvPlayerController::setVolume(double vol) {
    vol = std::clamp(vol, 0.0, 150.0);
    if (qFuzzyCompare(m_volume + 1.0, vol + 1.0) && !m_muted) return;
    m_volume = vol;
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
    if (m_directHdrActive) {
        m_directLauncher->setMutedAsync(mute);
    } else if (m_mpv) {
        int flag = mute ? 1 : 0;
        mpv_set_property_async(m_mpv, 0, "mute", MPV_FORMAT_FLAG, &flag);
    }
    emit audioStateChanged();
    showOsd(mute ? QStringLiteral("已静音") : QStringLiteral("取消静音"));
}

void MpvPlayerController::setSpeed(double spd) {
    spd = std::clamp(spd, 0.25, 4.0);
    if (qFuzzyCompare(m_speed, spd)) return;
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
    if (m_mpv) applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
    emit mediaInfoChanged();
    showOsd(enabled ? QStringLiteral("已开启硬件解码") : QStringLiteral("已切换为 CPU 软解"));
}

void MpvPlayerController::setEndAction(const QString &action) {
    if (m_endAction == action) return;
    m_endAction = action;
    emit playbackStateChanged();
}

void MpvPlayerController::setScreenshotMode(const QString &mode) {
    if (m_screenshotMode == mode) return;
    m_screenshotMode = mode;
    emit playbackStateChanged();
}

void MpvPlayerController::selectAudioTrack(int trackId) {
    if (!m_mpv) return;
    const QByteArray idStr = trackId <= 0 ? QByteArray("no") : QByteArray::number(trackId);
    mpv_set_property_string(m_mpv, "aid", idStr.constData());
    if (trackId <= 0) {
        m_activeAudioTrack = 0;
        emit tracksChanged();
    }
    showOsd(trackId <= 0 ? QStringLiteral("已关闭音轨") : QStringLiteral("音轨 #%1").arg(trackId));
}

void MpvPlayerController::selectSubtitleTrack(int trackId) {
    if (!m_mpv) return;
    const QByteArray idStr = trackId <= 0 ? QByteArray("no") : QByteArray::number(trackId);
    mpv_set_property_string(m_mpv, "sid", idStr.constData());
    if (trackId <= 0) {
        m_activeSubtitleTrack = 0;
        emit tracksChanged();
    }
    showOsd(trackId <= 0 ? QStringLiteral("字幕已关闭") : QStringLiteral("字幕 #%1").arg(trackId));
}

void MpvPlayerController::selectSecondarySubtitleTrack(int trackId) {
    if (!m_mpv) return;
    const QByteArray idStr = trackId <= 0 ? QByteArray("no") : QByteArray::number(trackId);
    mpv_set_property_string(m_mpv, "secondary-sid", idStr.constData());
    if (trackId <= 0) {
        m_secondarySubtitleTrack = 0;
        emit tracksChanged();
    }
    showOsd(trackId <= 0 ? QStringLiteral("双字幕已关闭") : QStringLiteral("第二字幕 #%1").arg(trackId));
}

void MpvPlayerController::addExternalSubtitle(const QString &path) {
    if (!m_mpv || path.trimmed().isEmpty()) return;
    QString target = path.trimmed();
    if (target.startsWith(QStringLiteral("file://"))) {
        target = QUrl(target).toLocalFile();
    }
    const QByteArray utf8 = target.toUtf8();
    const char *cmd[] = {"sub-add", utf8.constData(), "select", nullptr};
    mpv_command_async(m_mpv, 0, cmd);
    QTimer::singleShot(250, this, [this]() { refreshTracksAndChapters(); });
    showOsd(QStringLiteral("已加载外挂字幕：%1").arg(QFileInfo(target).fileName()));
}

void MpvPlayerController::setSubDelay(double sec) {
    const double clamped = std::clamp(sec, -30.0, 30.0);
    if (qFuzzyCompare(m_subDelay + 100.0, clamped + 100.0)) return;
    m_subDelay = clamped;
    if (m_mpv) mpv_set_property_async(m_mpv, 0, "sub-delay", MPV_FORMAT_DOUBLE, &m_subDelay);
    emit timingOffsetChanged();
    showOsd(QStringLiteral("字幕延迟 %1s").arg(m_subDelay, 0, 'f', 1));
}

void MpvPlayerController::adjustSubDelay(double delta) { setSubDelay(m_subDelay + delta); }

void MpvPlayerController::setAudioDelay(double sec) {
    const double clamped = std::clamp(sec, -10.0, 10.0);
    if (qFuzzyCompare(m_audioDelay + 100.0, clamped + 100.0)) return;
    m_audioDelay = clamped;
    if (m_mpv) mpv_set_property_async(m_mpv, 0, "audio-delay", MPV_FORMAT_DOUBLE, &m_audioDelay);
    emit timingOffsetChanged();
    showOsd(QStringLiteral("音频延迟 %1ms").arg(static_cast<int>(std::round(m_audioDelay * 1000.0))));
}

void MpvPlayerController::adjustAudioDelay(double delta) { setAudioDelay(m_audioDelay + delta); }

void MpvPlayerController::setSubScale(double scale) {
    const double clamped = std::clamp(scale, 0.4, 2.5);
    if (qFuzzyCompare(m_subScale, clamped)) return;
    m_subScale = clamped;
    if (m_mpv) mpv_set_property_async(m_mpv, 0, "sub-scale", MPV_FORMAT_DOUBLE, &m_subScale);
    emit timingOffsetChanged();
    showOsd(QStringLiteral("字幕缩放 %1%").arg(static_cast<int>(std::round(m_subScale * 100.0))));
}

void MpvPlayerController::setSubPos(int pos) {
    const int clamped = std::clamp(pos, 10, 100);
    if (m_subPos == clamped) return;
    m_subPos = clamped;
    if (m_mpv) {
        int64_t v = m_subPos;
        mpv_set_property_async(m_mpv, 0, "sub-pos", MPV_FORMAT_INT64, &v);
    }
    emit timingOffsetChanged();
}

void MpvPlayerController::setSubFont(const QString &fontFamily) {
    if (m_subFont == fontFamily) return;
    m_subFont = fontFamily;
    applySubtitleStyle();
    emit timingOffsetChanged();
}

void MpvPlayerController::setSubColor(const QString &hexColor) {
    if (m_subColor == hexColor || hexColor.trimmed().isEmpty()) return;
    m_subColor = hexColor.trimmed();
    applySubtitleStyle();
    emit timingOffsetChanged();
}

void MpvPlayerController::setSubBorderSize(double px) {
    const double clamped = std::clamp(px, 0.0, 6.0);
    if (qFuzzyCompare(m_subBorderSize + 1.0, clamped + 1.0)) return;
    m_subBorderSize = clamped;
    applySubtitleStyle();
    emit timingOffsetChanged();
}

void MpvPlayerController::setSubBgOpacity(double opacity) {
    const double clamped = std::clamp(opacity, 0.0, 0.9);
    if (qFuzzyCompare(m_subBgOpacity + 1.0, clamped + 1.0)) return;
    m_subBgOpacity = clamped;
    applySubtitleStyle();
    emit timingOffsetChanged();
}

void MpvPlayerController::setSubAssPreserve(bool preserve) {
    if (m_subAssPreserve == preserve) return;
    m_subAssPreserve = preserve;
    applySubtitleStyle();
    emit timingOffsetChanged();
    showOsd(preserve ? QStringLiteral("ASS 特效字幕：保留原样") : QStringLiteral("ASS 字幕：套用自定义样式"));
}

void MpvPlayerController::setSecondarySubPos(const QString &posMode) {
    if (m_secondarySubPos == posMode) return;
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
    m_aspectMode = mode;
    if (m_mpv) {
        mpv_set_property_string(m_mpv, "keepaspect", "yes");
        mpv_set_property_string(m_mpv, "video-unscaled", "no");
        if (mode == QStringLiteral("auto")) {
            mpv_set_property_string(m_mpv, "video-aspect-override", "-1");
            mpv_set_property_string(m_mpv, "panscan", "0");
        } else if (mode == QStringLiteral("fill")) {
            mpv_set_property_string(m_mpv, "video-aspect-override", "-1");
            mpv_set_property_string(m_mpv, "panscan", "1");
        } else if (mode == QStringLiteral("stretch")) {
            mpv_set_property_string(m_mpv, "keepaspect", "no");
            mpv_set_property_string(m_mpv, "panscan", "0");
        } else if (mode == QStringLiteral("1:1")) {
            mpv_set_property_string(m_mpv, "video-unscaled", "yes");
            mpv_set_property_string(m_mpv, "panscan", "0");
        } else {
            mpv_set_property_string(m_mpv, "panscan", "0");
            mpv_set_property_string(m_mpv, "video-aspect-override", mode.toUtf8().constData());
        }
    }
    emit pictureChanged();
    showOsd(QStringLiteral("画面比例：%1").arg(mode));
}

void MpvPlayerController::setVideoZoom(double zoom) {
    const double clamped = std::clamp(zoom, -0.5, 1.5);
    if (qFuzzyCompare(m_videoZoom + 2.0, clamped + 2.0)) return;
    m_videoZoom = clamped;
    if (m_mpv) mpv_set_property_async(m_mpv, 0, "video-zoom", MPV_FORMAT_DOUBLE, &m_videoZoom);
    emit pictureChanged();
    showOsd(QStringLiteral("画面缩放 %1%").arg(static_cast<int>(std::round(std::pow(2.0, m_videoZoom) * 100.0))));
}

void MpvPlayerController::setVideoRotate(int deg) {
    const int norm = ((deg % 360) + 360) % 360;
    if (m_videoRotate == norm) return;
    m_videoRotate = norm;
    if (m_mpv) {
        const QByteArray s = QByteArray::number(m_videoRotate);
        mpv_set_property_string(m_mpv, "video-rotate", s.constData());
    }
    emit pictureChanged();
    showOsd(QStringLiteral("画面旋转 %1°").arg(m_videoRotate));
}

void MpvPlayerController::setAutoPlayNext(bool enabled) {
    if (m_autoPlayNext == enabled) return;
    m_autoPlayNext = enabled;
    emit queueChanged();
}

void MpvPlayerController::prevChapter() {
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
    if (!m_mpv || index < 0 || index >= m_chapters.size()) return;
    int64_t idx = index;
    mpv_set_property_async(m_mpv, 0, "chapter", MPV_FORMAT_INT64, &idx);
}

void MpvPlayerController::selectAudioDevice(const QString &deviceName) {
    const QString norm = deviceName.trimmed().isEmpty() ? QStringLiteral("auto") : deviceName.trimmed();
    if (m_activeAudioDevice == norm) return;
    m_activeAudioDevice = norm;
    if (m_mpv) {
        const QString mpvDev = (m_activeAudioDevice == QStringLiteral("auto"))
                                   ? QStringLiteral("auto")
                                   : (QStringLiteral("pipewire/") + m_activeAudioDevice);
        mpv_set_property_string(m_mpv, "audio-device", mpvDev.toUtf8().constData());
    }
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
    if (m_resumedFromSec > 0.0) {
        m_resumedFromSec = 0.0;
        emit mediaStateChanged();
    }
}

void MpvPlayerController::flushProgress() {
    if (hasMedia() && m_duration > 1.0 && !m_isLiveStream) {
        emit progressSnapshot(m_currentPath, m_mediaTitle, m_position, m_duration, m_currentSourceId);
    }
}

void MpvPlayerController::takeScreenshot(const QString &outputPath) {
    if (!m_mpv) return;
    QString target = outputPath;
    if (target.isEmpty()) {
        const QString picDir = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation)
                               + QStringLiteral("/LumaCinema");
        QDir().mkpath(picDir);
        const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss_zzz"));
        target = picDir + QStringLiteral("/shot_%1.png").arg(stamp);
    }
    m_pendingScreenshotPath = target;
    const QByteArray p = target.toUtf8();
    const char *cmd[] = {"screenshot-to-file", p.constData(), "subtitles", nullptr};
    // Fully asynchronous: NEVER freezes the GUI thread during 4K PNG encoding!
    mpv_command_async(m_mpv, kReplyScreenshot, cmd);
}

QString MpvPlayerController::buildDirectShaderOpts() const {
    const bool isPq = m_mediaInfo.value(QStringLiteral("gamma")).toString() == QStringLiteral("pq");
    QStringList opts;
    opts << QStringLiteral("abActive=%1").arg(m_abSplitEnabled ? 1.0 : 0.0, 0, 'f', 1)
         << QStringLiteral("abSplitX=%1").arg(m_abSplitPos, 0, 'f', 4)
         << QStringLiteral("toneLift=%1").arg(toneLiftFactor(), 0, 'f', 3)
         << QStringLiteral("casStrength=%1").arg(m_enhanceEnabled ? m_enhanceStrength : 0.0, 0, 'f', 3)
         << QStringLiteral("sdrBoost=%1").arg(m_sdrToHdrEnabled ? (static_cast<double>(m_sdrToHdrPeak) / 1000.0) : 0.0, 0, 'f', 3)
         << QStringLiteral("hdrSat=%1").arg(static_cast<double>(m_hdrSaturation) / 100.0, 0, 'f', 3)
         << QStringLiteral("haMode=%1").arg(static_cast<double>(m_hdrAnalysisMode), 0, 'f', 1)
         << QStringLiteral("isPq=%1").arg(isPq ? 1.0 : 0.0, 0, 'f', 1);
    return opts.join(QLatin1Char(','));
}

void MpvPlayerController::launchCinemaDirectHdr() {
    if (m_currentPath.isEmpty()) return;
    if (m_vulkan) m_vulkan->ensureInitialized();

    // Prevent startup race: cancel any queued embedded load so embedded & direct mpv NEVER play simultaneously!
    m_pendingPath.clear();
    m_pendingTitle.clear();
    m_pendingHeaders.clear();
    m_pendingResumeSec = 0.0;
    m_pendingSourceId = 0;

    if (m_mpv) {
        int pauseFlag = 1;
        mpv_set_property_async(m_mpv, 0, "pause", MPV_FORMAT_FLAG, &pauseFlag);
    }

    DirectHdrLaunchParams p;
    p.mediaPath = m_currentPath;
    p.mediaTitle = m_mediaTitle;
    p.httpHeaders = m_currentHttpHeaders;
    p.codec = m_mediaInfo.value(QStringLiteral("videoCodec")).toString();
    p.isNvidia = m_vulkan && m_vulkan->primaryGpuName().contains(QStringLiteral("NVIDIA"), Qt::CaseInsensitive);
    p.supportsVulkanVideo = m_vulkan && m_vulkan->supportsVulkanVideo();
    p.hwdecEnabled = m_hwdecEnabled;
    p.toneMapping = m_toneMapping;
    p.toneMode = m_toneMode;
    p.gamutMode = m_gamutMode;
    p.volume = m_volume;
    p.muted = m_muted;
    p.speed = m_speed;
    p.subDelay = m_subDelay;
    p.audioDelay = m_audioDelay;
    p.hdrSubtitleDim = m_hdrSubtitleDim;
    p.isHdr = m_mediaInfo.value(QStringLiteral("isHdr")).toBool();
    p.startPosition = m_position;
    p.activeAudioTrack = m_activeAudioTrack;
    p.activeSubtitleTrack = m_activeSubtitleTrack;
    p.audioDevice = m_activeAudioDevice;
    if (m_pipewire) {
        p.spdifOption = m_pipewire->buildMpvSpdifOption();
        p.audioFilter = m_pipewire->buildMpvAudioFilter();
    }
    p.shaderFile = shaderPath(QStringLiteral("luma_direct_pipeline.glsl"));
    p.shaderOpts = buildDirectShaderOpts();

    m_directLauncher->launch(p);
}

void MpvPlayerController::stopCinemaDirectHdr() {
    m_directLauncher->stop();
}

void MpvPlayerController::applyMyPlayerGoToneCurve() {
    if (!m_mpv) return;
    const double knee = (m_toneMode == QStringLiteral("detail")) ? 1.6 : 1.0;
    const double contrast = (m_toneMode == QStringLiteral("detail")) ? 0.3 : 0.0;
    mpv_set_property_string(m_mpv, "tone-mapping", m_toneMapping.toUtf8().constData());
    mpv_set_property_string(m_mpv, "tone-mapping-knee-offset", QByteArray::number(knee, 'f', 2).constData());
    mpv_set_property_string(m_mpv, "hdr-contrast-recovery", QByteArray::number(contrast, 'f', 2).constData());
    mpv_set_property_string(m_mpv, "gamut-mapping-mode", m_gamutMode.toUtf8().constData());
}

void MpvPlayerController::applySubtitleStyle() {
    if (!m_mpv) return;
    const bool isHdr = m_mediaInfo.value(QStringLiteral("isHdr")).toBool();
    // P1-2 FIX: Only dim subtitles when playing REAL HDR content! Never wash out SDR or colored ASS scripts!
    const QString effectiveColor = (m_hdrSubtitleDim && isHdr) ? QStringLiteral("#D4D8E0") : m_subColor;
    mpv_set_property_string(m_mpv, "sub-color", effectiveColor.toUtf8().constData());
    mpv_set_property_string(m_mpv, "sub-border-size", QByteArray::number(m_subBorderSize, 'f', 1).constData());

    if (!m_subFont.trimmed().isEmpty()) {
        mpv_set_property_string(m_mpv, "sub-font", m_subFont.trimmed().toUtf8().constData());
    }

    const int alpha = std::clamp(static_cast<int>(std::round(m_subBgOpacity * 255.0)), 0, 255);
    const QString backColor = QStringLiteral("#%1000000").arg(alpha, 2, 16, QLatin1Char('0')).toUpper();
    mpv_set_property_string(m_mpv, "sub-back-color", backColor.toUtf8().constData());

    if (m_subAssPreserve) {
        // Default: 100% preserve styled colored ASS/SSA anime & film subtitles and PGS colors
        mpv_set_property_string(m_mpv, "sub-gray", "no");
        mpv_set_property_string(m_mpv, "sub-ass-override", "no");
        mpv_set_property_string(m_mpv, "sub-ass-style-overrides", "");
    } else {
        mpv_set_property_string(m_mpv, "sub-gray", (m_hdrSubtitleDim && isHdr) ? "yes" : "no");
        mpv_set_property_string(m_mpv, "sub-ass-override", "force");
        mpv_set_property_string(m_mpv, "sub-ass-style-overrides", "");
    }

    int64_t secPos = (m_secondarySubPos == QStringLiteral("above")) ? std::max(10, m_subPos - 14) : 4;
    mpv_set_property_async(m_mpv, 0, "secondary-sub-pos", MPV_FORMAT_INT64, &secPos);
}

void MpvPlayerController::applyShaderPreset() {
    if (!m_mpv) return;
    // Built-in high-quality mpv/libplacebo scaling & deband presets (works out of the box on all Linux GPUs)
    if (m_shaderPreset == QStringLiteral("anime4k-fast")) {
        mpv_set_property_string(m_mpv, "scale", "ewa_lanczos");
        mpv_set_property_string(m_mpv, "deband", "yes");
        mpv_set_property_string(m_mpv, "sharpen", "0.35");
    } else if (m_shaderPreset == QStringLiteral("anime4k-hq")) {
        mpv_set_property_string(m_mpv, "scale", "ewa_lanczossharp");
        mpv_set_property_string(m_mpv, "cscale", "ewa_lanczos");
        mpv_set_property_string(m_mpv, "deband", "yes");
        mpv_set_property_string(m_mpv, "sharpen", "0.55");
    } else if (m_shaderPreset == QStringLiteral("fsrcnnx")) {
        mpv_set_property_string(m_mpv, "scale", "ewa_lanczos4sharpest");
        mpv_set_property_string(m_mpv, "cscale", "spline36");
        mpv_set_property_string(m_mpv, "deband", "yes");
        mpv_set_property_string(m_mpv, "sharpen", "0.25");
    } else if (m_shaderPreset == QStringLiteral("deband")) {
        mpv_set_property_string(m_mpv, "scale", "spline36");
        mpv_set_property_string(m_mpv, "deband", "yes");
        mpv_set_property_string(m_mpv, "sharpen", "0");
    } else {
        mpv_set_property_string(m_mpv, "scale", "bilinear");
        mpv_set_property_string(m_mpv, "deband", "no");
        mpv_set_property_string(m_mpv, "sharpen", "0");
    }
}

void MpvPlayerController::setToneMode(const QString &mode) {
    if (m_toneMode == mode) return;
    m_toneMode = mode;
    applyMyPlayerGoToneCurve();
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setToneMapping(const QString &curve) {
    if (m_toneMapping == curve) return;
    m_toneMapping = curve;
    applyMyPlayerGoToneCurve();
    emit enhanceChanged();
}

void MpvPlayerController::setGamutMode(const QString &mode) {
    if (m_gamutMode == mode) return;
    m_gamutMode = mode;
    applyMyPlayerGoToneCurve();
    emit enhanceChanged();
}

void MpvPlayerController::setShaderPreset(const QString &preset) {
    if (m_shaderPreset == preset) return;
    m_shaderPreset = preset;
    applyShaderPreset();
    emit enhanceChanged();
    showOsd(QStringLiteral("画质着色器：%1").arg(preset));
}

void MpvPlayerController::setHdrAnalysisMode(int mode) {
    mode = std::clamp(mode, 0, 3);
    if (m_hdrAnalysisMode == mode) return;
    m_hdrAnalysisMode = mode;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setAbSplitEnabled(bool enabled) {
    if (m_abSplitEnabled == enabled) return;
    m_abSplitEnabled = enabled;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setAbSplitPos(double pos) {
    pos = std::clamp(pos, 0.05, 0.95);
    if (qFuzzyCompare(m_abSplitPos, pos)) return;
    m_abSplitPos = pos;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setEnhanceEnabled(bool enabled) {
    if (m_enhanceEnabled == enabled) return;
    m_enhanceEnabled = enabled;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setEnhanceStrength(double strength) {
    strength = std::clamp(strength, 0.0, 1.0);
    if (qFuzzyCompare(m_enhanceStrength, strength)) return;
    m_enhanceStrength = strength;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setSdrToHdrEnabled(bool enabled) {
    if (m_sdrToHdrEnabled == enabled) return;
    m_sdrToHdrEnabled = enabled;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setSdrToHdrPeak(int nits) {
    nits = std::clamp(nits, 200, 1000);
    if (m_sdrToHdrPeak == nits) return;
    m_sdrToHdrPeak = nits;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setHdrSaturation(int pct) {
    pct = std::clamp(pct, 0, 30);
    if (m_hdrSaturation == pct) return;
    m_hdrSaturation = pct;
    m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    emit enhanceChanged();
}

void MpvPlayerController::setIslandGlassEnabled(bool enabled) {
    if (m_islandGlassEnabled == enabled) return;
    m_islandGlassEnabled = enabled;
    emit enhanceChanged();
}

void MpvPlayerController::setHdrSubtitleDim(bool enabled) {
    if (m_hdrSubtitleDim == enabled) return;
    m_hdrSubtitleDim = enabled;
    applySubtitleStyle();
    emit enhanceChanged();
}

void MpvPlayerController::applyPipeWireAudioConfig() {
    if (!m_mpv || !m_pipewire) return;
    const QByteArray spdif = m_pipewire->buildMpvSpdifOption().toUtf8();
    mpv_set_property_string(m_mpv, "audio-spdif", spdif.constData());
    const QByteArray af = m_pipewire->buildMpvAudioFilter().toUtf8();
    mpv_set_property_string(m_mpv, "af", af.constData());
}

void MpvPlayerController::drainMpvEvents() {
    while (m_mpv) {
        mpv_event *ev = mpv_wait_event(m_mpv, 0.0);
        if (!ev || ev->event_id == MPV_EVENT_NONE) break;

        switch (ev->event_id) {
        case MPV_EVENT_COMMAND_REPLY:
            if (ev->reply_userdata == kReplyScreenshot) {
                if (ev->error < 0) {
                    showOsd(QStringLiteral("截图失败：%1").arg(QString::fromUtf8(mpv_error_string(ev->error))));
                } else {
                    const QString saved = m_pendingScreenshotPath;
                    if (m_screenshotMode == QStringLiteral("clipboard") ||
                        m_screenshotMode == QStringLiteral("save_and_copy")) {
                        QImage img(saved);
                        if (!img.isNull() && QGuiApplication::clipboard()) {
                            QGuiApplication::clipboard()->setImage(img);
                        }
                        if (m_screenshotMode == QStringLiteral("clipboard")) {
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
            m_lastError.clear();
            m_eofReached = false;
            emit errorOccurred(QString());
            refreshMediaInfo();
            refreshTracksAndChapters();
            refreshVideoRect();
            applySubtitleStyle();
            syncTimers();
            if (!m_hdrFormatTag.isEmpty()) {
                emit hdrSplashTriggered(m_hdrFormatTag);
            }
            emit mediaStateChanged();
            break;
        case MPV_EVENT_END_FILE: {
            auto *ef = static_cast<mpv_event_end_file *>(ev->data);
            if (!ef) break;
            if (ef->reason == MPV_END_FILE_REASON_ERROR) {
                const QString reason = QString::fromUtf8(mpv_error_string(ef->error));
                m_lastError = QStringLiteral("播放失败：%1（%2）").arg(reason, UrlSanitizer::redact(m_currentPath));
                emit errorOccurred(m_lastError);
                showOsd(QStringLiteral("播放失败：%1").arg(reason));
            } else if (ef->reason == MPV_END_FILE_REASON_EOF) {
                m_eofReached = true;
                syncTimers();
                emit playbackStateChanged();
                emit playbackFinished(m_currentPath, 0.0, m_duration, m_currentSourceId);
                if (m_endAction == QStringLiteral("loop")) {
                    replayFromStart();
                } else if (m_endAction == QStringLiteral("close")) {
                    emit closePlayerRequested();
                } else if (m_autoPlayNext) {
                    playNextInQueue();
                }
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
                }
                break;
            }

            switch (ev->reply_userdata) {
            case 1:
                m_paused = *static_cast<int *>(prop->data) != 0;
                syncTimers();
                emit playbackStateChanged();
                break;
            case 2:
                m_position = *static_cast<double *>(prop->data);
                emit positionChanged();
                break;
            case 3:
                m_duration = *static_cast<double *>(prop->data);
                emit mediaStateChanged();
                break;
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
                if (*static_cast<char **>(prop->data) && !m_hasExplicitTitle) {
                    const QString t = QString::fromUtf8(*static_cast<char **>(prop->data)).trimmed();
                    if (!t.isEmpty() && !t.contains(QStringLiteral("://"))) {
                        m_mediaTitle = t;
                        emit mediaStateChanged();
                    }
                }
                break;
            case 8:
                if (*static_cast<char **>(prop->data)) {
                    m_hwdecActive = QString::fromUtf8(*static_cast<char **>(prop->data));
                    emit mediaInfoChanged();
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
                if (*static_cast<int *>(prop->data) != 0 && hasMedia()) {
                    m_eofReached = true;
                    syncTimers();
                    emit playbackStateChanged();
                    emit playbackFinished(m_currentPath, 0.0, m_duration, m_currentSourceId);
                    if (m_endAction == QStringLiteral("loop")) {
                        replayFromStart();
                    } else if (m_endAction == QStringLiteral("close")) {
                        emit closePlayerRequested();
                    } else if (m_autoPlayNext) {
                        playNextInQueue();
                    }
                }
                break;
            case 16:
                refreshVideoRect();
                break;
            case 17:
                m_secondarySubtitleTrack = static_cast<int>(*static_cast<int64_t *>(prop->data));
                emit tracksChanged();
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
    if (!m_mpv) return;
    mpv_node dimNode{};
    if (mpv_get_property(m_mpv, "osd-dimensions", MPV_FORMAT_NODE, &dimNode) < 0) return;
    const QVariantMap d = mpvNodeToVariant(dimNode).toMap();
    mpv_free_node_contents(&dimNode);

    const double w = d.value(QStringLiteral("w")).toDouble();
    const double h = d.value(QStringLiteral("h")).toDouble();
    if (w <= 1.0 || h <= 1.0) return;

    const double ml = d.value(QStringLiteral("ml")).toDouble();
    const double mr = d.value(QStringLiteral("mr")).toDouble();
    const double mt = d.value(QStringLiteral("mt")).toDouble();
    const double mb = d.value(QStringLiteral("mb")).toDouble();

    const QRectF next(std::clamp(ml / w, 0.0, 0.45),
                      std::clamp(mt / h, 0.0, 0.45),
                      std::clamp((w - ml - mr) / w, 0.1, 1.0),
                      std::clamp((h - mt - mb) / h, 0.1, 1.0));
    if (next != m_videoRect) {
        m_videoRect = next;
        emit videoRectChanged();
    }
}

void MpvPlayerController::refreshMediaInfo() {
    if (!m_mpv) return;
    QVariantMap info;
    info[QStringLiteral("fileFormat")] = mpvGetString(m_mpv, "file-format");
    info[QStringLiteral("fileSizeMB")] = static_cast<double>(mpvGetInt(m_mpv, "file-size")) / (1024.0 * 1024.0);
    const QString vCodec = mpvGetString(m_mpv, "video-format");
    info[QStringLiteral("videoCodec")] = vCodec;
    info[QStringLiteral("videoCodecDesc")] = mpvGetString(m_mpv, "video-codec");
    const int vw = static_cast<int>(mpvGetInt(m_mpv, "video-params/w"));
    const int vh = static_cast<int>(mpvGetInt(m_mpv, "video-params/h"));
    info[QStringLiteral("width")] = vw;
    info[QStringLiteral("height")] = vh;
    info[QStringLiteral("fps")] = mpvGetDouble(m_mpv, "container-fps");
    info[QStringLiteral("pixelFormat")] = mpvGetString(m_mpv, "video-params/pixelformat");
    info[QStringLiteral("primaries")] = mpvGetString(m_mpv, "video-params/primaries");
    const QString gamma = mpvGetString(m_mpv, "video-params/gamma");
    info[QStringLiteral("gamma")] = gamma;
    info[QStringLiteral("sigPeak")] = mpvGetDouble(m_mpv, "video-params/sig-peak");
    info[QStringLiteral("maxCll")] = mpvGetDouble(m_mpv, "video-params/max-cll");
    info[QStringLiteral("maxFall")] = mpvGetDouble(m_mpv, "video-params/max-fall");
    m_videoBitrateKbps = mpvGetDouble(m_mpv, "video-bitrate") / 1000.0;
    info[QStringLiteral("videoBitrateKbps")] = m_videoBitrateKbps;
    const QString aCodec = mpvGetString(m_mpv, "audio-codec-name");
    info[QStringLiteral("audioCodec")] = aCodec;
    info[QStringLiteral("audioChannels")] = mpvGetString(m_mpv, "audio-params/channels");
    info[QStringLiteral("audioSampleRate")] = static_cast<int>(mpvGetInt(m_mpv, "audio-params/samplerate"));
    info[QStringLiteral("hwdec")] = mpvGetString(m_mpv, "hwdec-current");

    const bool isHdr = (gamma == QStringLiteral("pq") || gamma == QStringLiteral("hlg") ||
                        info[QStringLiteral("sigPeak")].toDouble() > 1.2);
    info[QStringLiteral("isHdr")] = isHdr;

    // Detect exact HDR format tag for HdrSplash TV-grade opening badge
    const QString upperPath = m_currentPath.toUpper();
    if (gamma == QStringLiteral("hlg")) {
        m_hdrFormatTag = QStringLiteral("HLG");
    } else if (isHdr && (upperPath.contains(QStringLiteral(".DV.")) || upperPath.contains(QStringLiteral("DOVI")) ||
                         upperPath.contains(QStringLiteral("DOLBY")))) {
        m_hdrFormatTag = QStringLiteral("Dolby Vision");
    } else if (isHdr && (upperPath.contains(QStringLiteral("HDR10+")) || upperPath.contains(QStringLiteral("HDR10PLUS")))) {
        m_hdrFormatTag = QStringLiteral("HDR10+");
    } else if (isHdr) {
        m_hdrFormatTag = QStringLiteral("HDR10");
    } else {
        m_hdrFormatTag.clear();
    }
    info[QStringLiteral("hdrFormatTag")] = m_hdrFormatTag;

    // Detect audio-only files (including FLAC with embedded cover art or pure WAV/MP3)
    const bool isAlbumArt = (vCodec == QStringLiteral("mjpeg") || vCodec == QStringLiteral("png") || vCodec.isEmpty());
    m_isAudioOnly = isAudioPath(m_currentPath) || (isAlbumArt && !aCodec.isEmpty() && !m_isLiveStream);

    m_mediaInfo = info;
    emit mediaInfoChanged();
    emit bitrateChanged();
}

void MpvPlayerController::refreshTracksAndChapters() {
    if (!m_mpv) return;

    m_audioTracks.clear();
    m_subtitleTracks.clear();
    mpv_node tracksNode{};
    if (mpv_get_property(m_mpv, "track-list", MPV_FORMAT_NODE, &tracksNode) >= 0) {
        const QVariantList tracks = mpvNodeToVariant(tracksNode).toList();
        mpv_free_node_contents(&tracksNode);
        for (const QVariant &v : tracks) {
            const QVariantMap m = v.toMap();
            const QString type = m.value(QStringLiteral("type")).toString();
            if (type == QStringLiteral("audio")) m_audioTracks.append(m);
            else if (type == QStringLiteral("sub")) m_subtitleTracks.append(m);
        }
    }

    m_chapters.clear();
    mpv_node chapNode{};
    if (mpv_get_property(m_mpv, "chapter-list", MPV_FORMAT_NODE, &chapNode) >= 0) {
        m_chapters = mpvNodeToVariant(chapNode).toList();
        mpv_free_node_contents(&chapNode);
    }

    emit tracksChanged();
}

QVariantMap MpvPlayerController::dumpFrameTimings() const {
    std::vector<double> samples = m_timingBuf->snapshot();

    QVariantMap out;
    out[QStringLiteral("sampleCount")] = static_cast<int>(samples.size());
    out[QStringLiteral("droppedFrames")] = static_cast<qlonglong>(mpvGetInt(m_mpv, "frame-drop-count"));
    out[QStringLiteral("estimatedVfFps")] = mpvGetDouble(m_mpv, "estimated-vf-fps");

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
    out[QStringLiteral("shaderPreset")] = m_shaderPreset;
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
    out[QStringLiteral("islandGlassEnabled")] = m_islandGlassEnabled;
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

} // namespace luma
