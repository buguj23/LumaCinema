#include "backend/MpvPlayerController.hpp"

#include <mpv/client.h>

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QMetaObject>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <cmath>
#include <numeric>
#include <vector>

namespace luma {

namespace {

void onMpvWakeup(void *ctx) {
    auto *self = static_cast<MpvPlayerController *>(ctx);
    QMetaObject::invokeMethod(self, "drainMpvEvents", Qt::QueuedConnection);
}

QString mpvGetString(mpv_handle *mpv, const char *prop) {
    if (!mpv) return {};
    char *raw = mpv_get_property_string(mpv, prop);
    if (!raw) return {};
    QString out = QString::fromUtf8(raw);
    mpv_free(raw);
    return out;
}

double mpvGetDouble(mpv_handle *mpv, const char *prop, double fallback = 0.0) {
    if (!mpv) return fallback;
    double val = fallback;
    if (mpv_get_property(mpv, prop, MPV_FORMAT_DOUBLE, &val) < 0) return fallback;
    return val;
}

int64_t mpvGetInt(mpv_handle *mpv, const char *prop, int64_t fallback = 0) {
    if (!mpv) return fallback;
    int64_t val = fallback;
    if (mpv_get_property(mpv, prop, MPV_FORMAT_INT64, &val) < 0) return fallback;
    return val;
}

QVariant mpvNodeToVariant(const mpv_node &node) {
    switch (node.format) {
    case MPV_FORMAT_STRING:
        return QString::fromUtf8(node.u.string);
    case MPV_FORMAT_FLAG:
        return static_cast<bool>(node.u.flag);
    case MPV_FORMAT_INT64:
        return QVariant::fromValue<qlonglong>(node.u.int64);
    case MPV_FORMAT_DOUBLE:
        return node.u.double_;
    case MPV_FORMAT_NODE_ARRAY: {
        QVariantList list;
        for (int i = 0; i < node.u.list->num; ++i) {
            list.append(mpvNodeToVariant(node.u.list->values[i]));
        }
        return list;
    }
    case MPV_FORMAT_NODE_MAP: {
        QVariantMap map;
        for (int i = 0; i < node.u.list->num; ++i) {
            map.insert(QString::fromUtf8(node.u.list->keys[i]),
                       mpvNodeToVariant(node.u.list->values[i]));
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
    : QObject(parent), m_vulkan(vulkan), m_pipewire(pipewire) {
    m_osdTimer = new QTimer(this);
    m_osdTimer->setSingleShot(true);
    m_osdTimer->setInterval(1700);
    connect(m_osdTimer, &QTimer::timeout, this, [this]() {
        m_osdText.clear();
        emit osdChanged();
    });

    m_progressTimer = new QTimer(this);
    m_progressTimer->setInterval(5000);
    connect(m_progressTimer, &QTimer::timeout, this, [this]() {
        if (hasMedia() && m_directHdrActive) {
            syncDirectHdrPositionBack();
        } else if (hasMedia() && !m_paused && m_duration > 1.0) {
            emit progressSnapshot(m_currentPath, m_mediaTitle, m_position, m_duration);
        }
    });
    m_progressTimer->start();

    // Periodically refresh live video bitrate & video rect during playback
    m_bitrateTimer = new QTimer(this);
    m_bitrateTimer->setInterval(2000);
    connect(m_bitrateTimer, &QTimer::timeout, this, [this]() {
        if (hasMedia() && !m_paused && !m_directHdrActive) {
            refreshMediaInfo();
            refreshVideoRect();
        }
    });
    m_bitrateTimer->start();

    initMpv();
    if (m_pipewire) {
        connect(m_pipewire, &PipeWireController::audioConfigChanged,
                this, &MpvPlayerController::applyPipeWireAudioConfig);
    }
}

MpvPlayerController::~MpvPlayerController() {
    flushProgress();
    stopCinemaDirectHdr();
    if (m_mpv) {
        mpv_set_wakeup_callback(m_mpv, nullptr, nullptr);
        mpv_terminate_destroy(m_mpv);
        m_mpv = nullptr;
    }
}

void MpvPlayerController::initMpv() {
    m_mpv = mpv_create();
    if (!m_mpv) {
        m_lastError = QStringLiteral("Failed to create libmpv instance");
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
    mpv_set_option_string(m_mpv, "demuxer-max-bytes", "512MiB");
    mpv_set_option_string(m_mpv, "demuxer-max-back-bytes", "128MiB");
    mpv_set_option_string(m_mpv, "hdr-compute-peak", "yes");
    mpv_set_option_string(m_mpv, "tone-mapping", m_toneMapping.toUtf8().constData());
    mpv_set_option_string(m_mpv, "gamut-mapping-mode", m_gamutMode.toUtf8().constData());
    mpv_set_option_string(m_mpv, "sub-color", m_hdrSubtitleDim ? "#D4D8E0" : "#FFFFFF");
    mpv_set_option_string(m_mpv, "sub-shadow-offset", "1.5");
    mpv_set_option_string(m_mpv, "sub-border-size", "2.2");
    mpv_set_option_string(m_mpv, "sub-pos", QByteArray::number(m_subPos).constData());

    applyHwDecRouting(QString());

    if (mpv_initialize(m_mpv) < 0) {
        m_lastError = QStringLiteral("Failed to initialize libmpv");
        mpv_destroy(m_mpv);
        m_mpv = nullptr;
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

    mpv_set_wakeup_callback(m_mpv, onMpvWakeup, this);
    applyMyPlayerGoToneCurve();
}

QString MpvPlayerController::shaderPath(const QString &filename) const {
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList candidates = {
        appDir + QStringLiteral("/shaders/") + filename,
        appDir + QStringLiteral("/../share/lumacinema/shaders/") + filename,
        appDir + QStringLiteral("/../../shaders/") + filename,
        QStringLiteral(LUMA_SHADER_DIR "/") + filename,
    };
    for (const QString &c : candidates) {
        if (QFileInfo::exists(c)) {
            return QFileInfo(c).canonicalFilePath();
        }
    }
    return candidates.last();
}

double MpvPlayerController::toneLiftFactor() const {
    if (m_toneMode == QStringLiteral("bright")) return 1.35;  // MyPlayerGO liftBright
    if (m_toneMode == QStringLiteral("dynamic")) return 1.58; // MyPlayerGO liftDyn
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
    if (ready && !m_pendingPath.isEmpty()) {
        const QString p = m_pendingPath;
        const QString t = m_pendingTitle;
        const double r = m_pendingResumeSec;
        m_pendingPath.clear();
        m_pendingTitle.clear();
        m_pendingResumeSec = 0.0;
        loadMedia(p, r, t);
    }
}

void MpvPlayerController::loadMedia(const QString &pathOrUrl, double resumeSec, const QString &displayTitle) {
    if (!m_mpv || pathOrUrl.trimmed().isEmpty()) {
        return;
    }

    flushProgress();

    QString target = pathOrUrl.trimmed();
    if (target.startsWith(QStringLiteral("file://"))) {
        target = QUrl(target).toLocalFile();
    }

    // Reset ALL stale metadata from previous playback immediately!
    m_lastError.clear();
    m_position = 0.0;
    m_duration = 0.0;
    m_mediaInfo.clear();
    m_audioTracks.clear();
    m_subtitleTracks.clear();
    m_chapters.clear();
    m_activeAudioTrack = 0;
    m_activeSubtitleTrack = 0;
    m_secondarySubtitleTrack = 0;
    m_chapterIndex = -1;
    m_chapterTitle.clear();
    {
        std::lock_guard<std::mutex> lock(m_timingMutex);
        m_timingHead = 0;
        m_timingCount = 0;
        m_hasLastFrame = false;
    }

    m_currentPath = target;
    if (!displayTitle.trimmed().isEmpty()) {
        m_mediaTitle = displayTitle.trimmed();
    } else {
        m_mediaTitle = QFileInfo(target).completeBaseName();
        if (m_mediaTitle.isEmpty()) m_mediaTitle = target;
    }

    if (!m_renderContextReady) {
        m_pendingPath = target;
        m_pendingTitle = m_mediaTitle;
        m_pendingResumeSec = resumeSec;
        emit mediaStateChanged();
        emit mediaInfoChanged();
        emit tracksChanged();
        return;
    }

    if (resumeSec > 1.0) {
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
}

void MpvPlayerController::setQueue(const QStringList &paths, const QStringList &titles, int startIndex) {
    m_queuePaths = paths;
    m_queueTitles = titles;
    m_queueIndex = std::clamp(startIndex, -1, static_cast<int>(paths.size()) - 1);
    emit queueChanged();
}

bool MpvPlayerController::playNextInQueue() {
    if (m_queueIndex >= 0 && m_queueIndex + 1 < m_queuePaths.size()) {
        ++m_queueIndex;
        const QString title = (m_queueIndex < m_queueTitles.size()) ? m_queueTitles[m_queueIndex] : QString();
        loadMedia(m_queuePaths[m_queueIndex], 0.0, title);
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
        loadMedia(m_queuePaths[m_queueIndex], 0.0, title);
        emit queueChanged();
        showOsd(QStringLiteral("上一项：%1").arg(m_mediaTitle));
        return true;
    }
    return false;
}

void MpvPlayerController::togglePause() {
    setPaused(!m_paused);
}

void MpvPlayerController::setPaused(bool pause) {
    if (!m_mpv) return;
    if (pause) flushProgress();
    int flag = pause ? 1 : 0;
    mpv_set_property_async(m_mpv, 0, "pause", MPV_FORMAT_FLAG, &flag);
}

void MpvPlayerController::stop() {
    flushProgress();
    stopCinemaDirectHdr();
    if (!m_mpv) return;
    const char *cmd[] = {"stop", nullptr};
    mpv_command_async(m_mpv, 0, cmd);
    m_currentPath.clear();
    m_mediaTitle.clear();
    m_position = 0.0;
    m_duration = 0.0;
    m_mediaInfo.clear();
    m_audioTracks.clear();
    m_subtitleTracks.clear();
    m_chapters.clear();
    emit mediaStateChanged();
    emit mediaInfoChanged();
    emit tracksChanged();
    emit positionChanged();
}

void MpvPlayerController::seekAbsolute(double seconds) {
    if (!m_mpv) return;
    const QByteArray sec = QByteArray::number(std::max(0.0, seconds), 'f', 3);
    const char *cmd[] = {"seek", sec.constData(), "absolute", nullptr};
    mpv_command_async(m_mpv, 0, cmd);
}

void MpvPlayerController::seekRelative(double deltaSeconds) {
    if (!m_mpv) return;
    const QByteArray sec = QByteArray::number(deltaSeconds, 'f', 3);
    const char *cmd[] = {"seek", sec.constData(), "relative", nullptr};
    mpv_command_async(m_mpv, 0, cmd);
    showOsd(deltaSeconds >= 0 ? QStringLiteral("快进 %1 秒").arg(static_cast<int>(std::round(deltaSeconds)))
                              : QStringLiteral("后退 %1 秒").arg(static_cast<int>(std::round(-deltaSeconds))));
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
    if (!m_mpv) return;
    if (m_muted && vol > 0.0) {
        int unmute = 0;
        mpv_set_property_async(m_mpv, 0, "mute", MPV_FORMAT_FLAG, &unmute);
    }
    mpv_set_property_async(m_mpv, 0, "volume", MPV_FORMAT_DOUBLE, &vol);
    showOsd(QStringLiteral("音量 %1%").arg(static_cast<int>(std::round(vol))));
}

void MpvPlayerController::setMuted(bool mute) {
    if (!m_mpv) return;
    int flag = mute ? 1 : 0;
    mpv_set_property_async(m_mpv, 0, "mute", MPV_FORMAT_FLAG, &flag);
    showOsd(mute ? QStringLiteral("已静音") : QStringLiteral("取消静音"));
}

void MpvPlayerController::setSpeed(double spd) {
    spd = std::clamp(spd, 0.25, 4.0);
    if (!m_mpv) return;
    mpv_set_property_async(m_mpv, 0, "speed", MPV_FORMAT_DOUBLE, &spd);
    showOsd(QStringLiteral("倍速 %1×").arg(QString::number(spd, 'g', 3)));
}

void MpvPlayerController::setHwdecEnabled(bool enabled) {
    if (m_hwdecEnabled == enabled) return;
    m_hwdecEnabled = enabled;
    applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
    showOsd(enabled ? QStringLiteral("已开启硬件解码") : QStringLiteral("已切换软件解码"));
    emit mediaInfoChanged();
}

void MpvPlayerController::selectAudioTrack(int trackId) {
    if (!m_mpv) return;
    if (trackId <= 0) {
        mpv_set_property_string(m_mpv, "aid", "no");
        m_activeAudioTrack = 0;
        emit tracksChanged();
    } else {
        int64_t id = trackId;
        mpv_set_property_async(m_mpv, 0, "aid", MPV_FORMAT_INT64, &id);
    }
    QTimer::singleShot(180, this, &MpvPlayerController::refreshMediaInfo);
}

void MpvPlayerController::selectSubtitleTrack(int trackId) {
    if (!m_mpv) return;
    if (trackId <= 0) {
        mpv_set_property_string(m_mpv, "sid", "no");
        m_activeSubtitleTrack = 0;
        emit tracksChanged();
    } else {
        int64_t id = trackId;
        mpv_set_property_async(m_mpv, 0, "sid", MPV_FORMAT_INT64, &id);
    }
}

void MpvPlayerController::selectSecondarySubtitleTrack(int trackId) {
    if (!m_mpv) return;
    if (trackId <= 0) {
        mpv_set_property_string(m_mpv, "secondary-sid", "no");
        m_secondarySubtitleTrack = 0;
        emit tracksChanged();
    } else {
        int64_t id = trackId;
        mpv_set_property_async(m_mpv, 0, "secondary-sid", MPV_FORMAT_INT64, &id);
    }
}

void MpvPlayerController::addExternalSubtitle(const QString &path) {
    if (!m_mpv || path.isEmpty()) return;
    QString local = path;
    if (local.startsWith(QStringLiteral("file://"))) {
        local = QUrl(local).toLocalFile();
    }
    const QByteArray p = local.toUtf8();
    const char *cmd[] = {"sub-add", p.constData(), "select", nullptr};
    mpv_command_async(m_mpv, 0, cmd);
    showOsd(QStringLiteral("已加载外挂字幕：%1").arg(QFileInfo(local).fileName()));
    QTimer::singleShot(250, this, &MpvPlayerController::refreshTracksAndChapters);
}

void MpvPlayerController::setSubDelay(double sec) {
    sec = std::clamp(sec, -30.0, 30.0);
    m_subDelay = sec;
    if (m_mpv) mpv_set_property_async(m_mpv, 0, "sub-delay", MPV_FORMAT_DOUBLE, &sec);
    emit timingOffsetChanged();
    showOsd(QStringLiteral("字幕延迟 %1%2 秒").arg(sec >= 0 ? "+" : "").arg(sec, 0, 'f', 1));
}

void MpvPlayerController::adjustSubDelay(double delta) { setSubDelay(m_subDelay + delta); }

void MpvPlayerController::setAudioDelay(double sec) {
    sec = std::clamp(sec, -10.0, 10.0);
    m_audioDelay = sec;
    if (m_mpv) mpv_set_property_async(m_mpv, 0, "audio-delay", MPV_FORMAT_DOUBLE, &sec);
    emit timingOffsetChanged();
    showOsd(QStringLiteral("音频延迟 %1%2 秒").arg(sec >= 0 ? "+" : "").arg(sec, 0, 'f', 2));
}

void MpvPlayerController::adjustAudioDelay(double delta) { setAudioDelay(m_audioDelay + delta); }

void MpvPlayerController::setSubScale(double scale) {
    scale = std::clamp(scale, 0.5, 2.5);
    m_subScale = scale;
    if (m_mpv) mpv_set_property_async(m_mpv, 0, "sub-scale", MPV_FORMAT_DOUBLE, &scale);
    emit timingOffsetChanged();
}

void MpvPlayerController::setSubPos(int pos) {
    pos = std::clamp(pos, 50, 100);
    m_subPos = pos;
    if (m_mpv) {
        int64_t v = pos;
        mpv_set_property_async(m_mpv, 0, "sub-pos", MPV_FORMAT_INT64, &v);
    }
    emit timingOffsetChanged();
}

void MpvPlayerController::setSeekStepSec(int sec) {
    sec = std::clamp(sec, 2, 120);
    if (m_seekStepSec == sec) return;
    m_seekStepSec = sec;
    emit timingOffsetChanged();
}

void MpvPlayerController::setAspectMode(const QString &mode) {
    m_aspectMode = mode;
    if (m_mpv) {
        if (mode == QStringLiteral("fill")) {
            mpv_set_property_string(m_mpv, "video-aspect-override", "-1");
            mpv_set_property_string(m_mpv, "panscan", "1.0");
        } else {
            mpv_set_property_string(m_mpv, "panscan", "0.0");
            const QString v = (mode == QStringLiteral("auto")) ? QStringLiteral("-1") : mode;
            mpv_set_property_string(m_mpv, "video-aspect-override", v.toUtf8().constData());
        }
    }
    showOsd(QStringLiteral("画面比例：%1").arg(mode));
    emit pictureChanged();
    QTimer::singleShot(120, this, &MpvPlayerController::refreshVideoRect);
}

void MpvPlayerController::setVideoZoom(double zoom) {
    m_videoZoom = std::clamp(zoom, -0.5, 1.5);
    if (m_mpv) mpv_set_property_async(m_mpv, 0, "video-zoom", MPV_FORMAT_DOUBLE, &m_videoZoom);
    emit pictureChanged();
    QTimer::singleShot(120, this, &MpvPlayerController::refreshVideoRect);
}

void MpvPlayerController::setVideoRotate(int deg) {
    m_videoRotate = ((deg % 360) + 360) % 360;
    if (m_mpv) {
        int64_t r = m_videoRotate;
        mpv_set_property_async(m_mpv, 0, "video-rotate", MPV_FORMAT_INT64, &r);
    }
    showOsd(QStringLiteral("旋转 %1°").arg(m_videoRotate));
    emit pictureChanged();
}

void MpvPlayerController::setAutoPlayNext(bool enabled) {
    if (m_autoPlayNext == enabled) return;
    m_autoPlayNext = enabled;
    emit queueChanged();
}

void MpvPlayerController::prevChapter() {
    if (!m_mpv) return;
    if (m_chapters.size() > 1 && m_chapterIndex > 0) {
        selectChapter(m_chapterIndex - 1);
    } else if (!playPrevInQueue()) {
        seekRelative(-30.0);
    }
}

void MpvPlayerController::nextChapter() {
    if (!m_mpv) return;
    if (m_chapters.size() > 1 && m_chapterIndex + 1 < m_chapters.size()) {
        selectChapter(m_chapterIndex + 1);
    } else if (!playNextInQueue()) {
        seekRelative(30.0);
    }
}

void MpvPlayerController::selectChapter(int index) {
    if (!m_mpv || index < 0 || index >= m_chapters.size()) return;
    int64_t ch = index;
    mpv_set_property_async(m_mpv, 0, "chapter", MPV_FORMAT_INT64, &ch);
    const QString title = m_chapters[index].toMap().value(QStringLiteral("title")).toString();
    showOsd(title.isEmpty() ? QStringLiteral("章节 %1").arg(index + 1) : title);
}

void MpvPlayerController::selectAudioDevice(const QString &deviceName) {
    m_activeAudioDevice = deviceName.isEmpty() ? QStringLiteral("auto") : deviceName;
    if (m_mpv) {
        const QString val = (m_activeAudioDevice == QStringLiteral("auto"))
                                ? QStringLiteral("auto")
                                : QStringLiteral("pipewire/") + m_activeAudioDevice;
        mpv_set_property_string(m_mpv, "audio-device", val.toUtf8().constData());
    }
    emit audioStateChanged();
    showOsd(QStringLiteral("音频输出：%1").arg(m_activeAudioDevice));
}

void MpvPlayerController::showOsd(const QString &text) {
    m_osdText = text;
    emit osdChanged();
    if (m_osdTimer) m_osdTimer->start();
}

void MpvPlayerController::clearError() {
    if (!m_lastError.isEmpty()) {
        m_lastError.clear();
        emit errorOccurred(QString());
    }
}

void MpvPlayerController::flushProgress() {
    if (hasMedia() && m_duration > 1.0 && m_position >= 0.0) {
        emit progressSnapshot(m_currentPath, m_mediaTitle, m_position, m_duration);
    }
}

void MpvPlayerController::takeScreenshot(const QString &outputPath) {
    if (!m_mpv) return;
    QString target = outputPath;
    if (target.isEmpty()) {
        const QString picDir = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation)
                               + QStringLiteral("/LumaCinema");
        QDir().mkpath(picDir);
        const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"));
        target = picDir + QStringLiteral("/shot_%1.png").arg(stamp);
    }
    const QByteArray p = target.toUtf8();
    const char *cmd[] = {"screenshot-to-file", p.constData(), "subtitles", nullptr};
    mpv_command_async(m_mpv, 0, cmd);
    showOsd(QStringLiteral("截图已保存：%1").arg(QFileInfo(target).fileName()));
}

QString MpvPlayerController::buildDirectShaderOpts() const {
    QStringList opts;
    opts << QStringLiteral("abActive=%1").arg(m_abSplitEnabled ? 1.0 : 0.0, 0, 'f', 1)
         << QStringLiteral("abSplitX=%1").arg(m_abSplitPos, 0, 'f', 4)
         << QStringLiteral("toneLift=%1").arg(toneLiftFactor(), 0, 'f', 3)
         << QStringLiteral("casStrength=%1").arg(m_enhanceEnabled ? m_enhanceStrength : 0.0, 0, 'f', 3)
         << QStringLiteral("sdrBoost=%1").arg(m_sdrToHdrEnabled ? (static_cast<double>(m_sdrToHdrPeak) / 1000.0) : 0.0, 0, 'f', 3)
         << QStringLiteral("hdrSat=%1").arg(static_cast<double>(m_hdrSaturation) / 100.0, 0, 'f', 3)
         << QStringLiteral("haMode=%1").arg(static_cast<double>(m_hdrAnalysisMode), 0, 'f', 1);
    return opts.join(QLatin1Char(','));
}

void MpvPlayerController::launchCinemaDirectHdr() {
    if (m_currentPath.isEmpty()) return;
    stopCinemaDirectHdr();
    setPaused(true);

    const QString mpvBin = QStandardPaths::findExecutable(QStringLiteral("mpv"));
    if (mpvBin.isEmpty()) {
        m_lastError = QStringLiteral("未在 PATH 中找到 mpv 可执行文件，无法启动 Cinema Direct HDR");
        emit errorOccurred(m_lastError);
        showOsd(m_lastError);
        return;
    }

    const bool isWayland = QGuiApplication::platformName().contains(QStringLiteral("wayland"), Qt::CaseInsensitive);
    const bool isNvidia = m_vulkan && m_vulkan->primaryGpuName().contains(QStringLiteral("NVIDIA"), Qt::CaseInsensitive);
    const bool vkVideo = m_vulkan && m_vulkan->supportsVulkanVideo();
    const QString codec = m_mediaInfo.value(QStringLiteral("videoCodec")).toString();
    const auto route = HwDecRouter::decide(RenderBackendMode::CinemaDirectWaylandVk, codec, isNvidia, vkVideo);
    m_hwdecReason = route.reason;

    QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (runtimeDir.isEmpty()) runtimeDir = QDir::tempPath();
    m_directIpcPath = runtimeDir + QStringLiteral("/lumacinema-direct-%1.sock").arg(QCoreApplication::applicationPid());
    QFile::remove(m_directIpcPath);

    QStringList args;
    args << QStringLiteral("--vo=gpu-next")
         << QStringLiteral("--gpu-api=vulkan")
         << QStringLiteral("--gpu-context=%1").arg(isWayland ? QStringLiteral("waylandvk") : QStringLiteral("x11vk"))
         << QStringLiteral("--target-colorspace-hint=yes")
         << QStringLiteral("--hdr-compute-peak=yes")
         << QStringLiteral("--tone-mapping=%1").arg(m_toneMapping)
         << QStringLiteral("--tone-mapping-knee-offset=%1").arg(m_toneMode == QStringLiteral("detail") ? QStringLiteral("1.6") : QStringLiteral("1.0"))
         << QStringLiteral("--hdr-contrast-recovery=%1").arg(m_toneMode == QStringLiteral("detail") ? QStringLiteral("0.3") : QStringLiteral("0.0"))
         << QStringLiteral("--gamut-mapping-mode=%1").arg(m_gamutMode)
         << QStringLiteral("--hwdec=%1").arg(m_hwdecEnabled ? route.hwdecOption : QStringLiteral("no"))
         << QStringLiteral("--ao=pipewire,pulse,alsa")
         << QStringLiteral("--volume=%1").arg(m_volume, 0, 'f', 1)
         << QStringLiteral("--mute=%1").arg(m_muted ? QStringLiteral("yes") : QStringLiteral("no"))
         << QStringLiteral("--speed=%1").arg(m_speed, 0, 'f', 3)
         << QStringLiteral("--sub-delay=%1").arg(m_subDelay, 0, 'f', 2)
         << QStringLiteral("--audio-delay=%1").arg(m_audioDelay, 0, 'f', 2)
         << QStringLiteral("--sub-color=%1").arg(m_hdrSubtitleDim ? QStringLiteral("#D4D8E0") : QStringLiteral("#FFFFFF"))
         << QStringLiteral("--start=%1").arg(m_position, 0, 'f', 2)
         << QStringLiteral("--input-ipc-server=%1").arg(m_directIpcPath)
         << QStringLiteral("--title=LumaCinema · Direct HDR — %1").arg(m_mediaTitle);

    if (m_activeAudioTrack > 0) args << QStringLiteral("--aid=%1").arg(m_activeAudioTrack);
    if (m_activeSubtitleTrack > 0) args << QStringLiteral("--sid=%1").arg(m_activeSubtitleTrack);
    else args << QStringLiteral("--sid=no");
    if (m_activeAudioDevice != QStringLiteral("auto")) {
        args << QStringLiteral("--audio-device=pipewire/%1").arg(m_activeAudioDevice);
    }

    if (m_pipewire) {
        const QString spdif = m_pipewire->buildMpvSpdifOption();
        if (!spdif.isEmpty()) args << QStringLiteral("--audio-spdif=%1").arg(spdif);
        const QString af = m_pipewire->buildMpvAudioFilter();
        if (!af.isEmpty()) args << QStringLiteral("--af=%1").arg(af);
    }

    const QString directShader = shaderPath(QStringLiteral("luma_direct_pipeline.glsl"));
    if (QFileInfo::exists(directShader)) {
        args << QStringLiteral("--glsl-shaders=%1").arg(directShader)
             << QStringLiteral("--glsl-shader-opts=%1").arg(buildDirectShaderOpts());
    }

    args << m_currentPath;

    m_directProc = new QProcess(this);
    connect(m_directProc, &QProcess::finished, this, [this](int, QProcess::ExitStatus) {
        m_directHdrActive = false;
        QFile::remove(m_directIpcPath);
        emit backendChanged();
        if (m_directProc) {
            m_directProc->deleteLater();
            m_directProc = nullptr;
        }
    });

    m_directProc->start(mpvBin, args);
    m_directHdrActive = m_directProc->waitForStarted(3000);
    if (!m_directHdrActive) {
        m_lastError = QStringLiteral("启动 Cinema Direct HDR (mpv gpu-next) 失败");
        emit errorOccurred(m_lastError);
    }
    emit backendChanged();
    emit mediaInfoChanged();
}

void MpvPlayerController::syncDirectHdrPositionBack(bool seekEmbedded) {
    if (m_directIpcPath.isEmpty() || !QFileInfo::exists(m_directIpcPath)) return;
    QLocalSocket sock;
    sock.connectToServer(m_directIpcPath);
    if (!sock.waitForConnected(40)) return;
    sock.write("{\"command\":[\"get_property\",\"time-pos\"]}\n");
    sock.flush();
    if (sock.waitForReadyRead(60)) {
        const QJsonDocument doc = QJsonDocument::fromJson(sock.readLine());
        const double pos = doc.object().value(QStringLiteral("data")).toDouble(-1.0);
        if (pos >= 0.0) {
            m_position = pos;
            if (seekEmbedded) seekAbsolute(pos);
            emit progressSnapshot(m_currentPath, m_mediaTitle, m_position, m_duration);
        }
    }
}

void MpvPlayerController::pushDirectShaderOptsLive() {
    if (!m_directHdrActive || m_directIpcPath.isEmpty() || !QFileInfo::exists(m_directIpcPath)) return;
    QLocalSocket sock;
    sock.connectToServer(m_directIpcPath);
    if (!sock.waitForConnected(30)) return;
    const QJsonObject cmd{
        {QStringLiteral("command"), QJsonArray{QStringLiteral("set_property"),
                                               QStringLiteral("glsl-shader-opts"),
                                               buildDirectShaderOpts()}}
    };
    QByteArray line = QJsonDocument(cmd).toJson(QJsonDocument::Compact);
    line.append('\n');
    sock.write(line);
    sock.flush();
    sock.waitForBytesWritten(30);
}

void MpvPlayerController::stopCinemaDirectHdr() {
    if (m_directProc) {
        syncDirectHdrPositionBack(true);
        m_directProc->terminate();
        if (!m_directProc->waitForFinished(1500)) {
            m_directProc->kill();
        }
        m_directProc->deleteLater();
        m_directProc = nullptr;
    }
    QFile::remove(m_directIpcPath);
    if (m_directHdrActive) {
        m_directHdrActive = false;
        emit backendChanged();
    }
}

void MpvPlayerController::applyMyPlayerGoToneCurve() {
    if (!m_mpv) return;
    // Exact MyPlayerGO internal/mpv/look.go toneCurve() logic
    const double knee = (m_toneMode == QStringLiteral("detail")) ? 1.6 : 1.0;
    const double contrast = (m_toneMode == QStringLiteral("detail")) ? 0.3 : 0.0;
    mpv_set_property_string(m_mpv, "tone-mapping", m_toneMapping.toUtf8().constData());
    mpv_set_property_string(m_mpv, "tone-mapping-knee-offset", QByteArray::number(knee, 'f', 2).constData());
    mpv_set_property_string(m_mpv, "hdr-contrast-recovery", QByteArray::number(contrast, 'f', 2).constData());
    mpv_set_property_string(m_mpv, "gamut-mapping-mode", m_gamutMode.toUtf8().constData());
}

void MpvPlayerController::setToneMode(const QString &mode) {
    if (m_toneMode == mode) return;
    m_toneMode = mode;
    applyMyPlayerGoToneCurve();
    pushDirectShaderOptsLive();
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

void MpvPlayerController::setHdrAnalysisMode(int mode) {
    mode = std::clamp(mode, 0, 3);
    if (m_hdrAnalysisMode == mode) return;
    m_hdrAnalysisMode = mode;
    pushDirectShaderOptsLive();
    emit enhanceChanged();
}

void MpvPlayerController::setAbSplitEnabled(bool enabled) {
    if (m_abSplitEnabled == enabled) return;
    m_abSplitEnabled = enabled;
    pushDirectShaderOptsLive();
    emit enhanceChanged();
}

void MpvPlayerController::setAbSplitPos(double pos) {
    pos = std::clamp(pos, 0.05, 0.95);
    if (qFuzzyCompare(m_abSplitPos, pos)) return;
    m_abSplitPos = pos;
    // Instant GPU uniform update in luma_post.frag — ZERO disk writes, ZERO GLSL recompiles!
    pushDirectShaderOptsLive();
    emit enhanceChanged();
}

void MpvPlayerController::setEnhanceEnabled(bool enabled) {
    if (m_enhanceEnabled == enabled) return;
    m_enhanceEnabled = enabled;
    pushDirectShaderOptsLive();
    emit enhanceChanged();
}

void MpvPlayerController::setEnhanceStrength(double strength) {
    strength = std::clamp(strength, 0.0, 1.0);
    if (qFuzzyCompare(m_enhanceStrength, strength)) return;
    m_enhanceStrength = strength;
    pushDirectShaderOptsLive();
    emit enhanceChanged();
}

void MpvPlayerController::setSdrToHdrEnabled(bool enabled) {
    if (m_sdrToHdrEnabled == enabled) return;
    m_sdrToHdrEnabled = enabled;
    pushDirectShaderOptsLive();
    emit enhanceChanged();
}

void MpvPlayerController::setSdrToHdrPeak(int nits) {
    nits = std::clamp(nits, 200, 1000);
    if (m_sdrToHdrPeak == nits) return;
    m_sdrToHdrPeak = nits;
    pushDirectShaderOptsLive();
    emit enhanceChanged();
}

void MpvPlayerController::setHdrSaturation(int pct) {
    pct = std::clamp(pct, 0, 30);
    if (m_hdrSaturation == pct) return;
    m_hdrSaturation = pct;
    pushDirectShaderOptsLive();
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
    if (m_mpv) mpv_set_property_string(m_mpv, "sub-color", enabled ? "#D4D8E0" : "#FFFFFF");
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
        case MPV_EVENT_FILE_LOADED:
            m_lastError.clear();
            emit errorOccurred(QString());
            refreshMediaInfo();
            refreshTracksAndChapters();
            refreshVideoRect();
            emit mediaStateChanged();
            break;
        case MPV_EVENT_END_FILE: {
            auto *ef = static_cast<mpv_event_end_file *>(ev->data);
            if (!ef) break;
            if (ef->reason == MPV_END_FILE_REASON_ERROR) {
                const QString reason = QString::fromUtf8(mpv_error_string(ef->error));
                m_lastError = QStringLiteral("播放失败：%1（%2）").arg(reason, m_currentPath);
                emit errorOccurred(m_lastError);
                showOsd(QStringLiteral("播放失败：%1").arg(reason));
            } else if (ef->reason == MPV_END_FILE_REASON_EOF) {
                emit playbackFinished(m_currentPath, m_position, m_duration);
                if (m_autoPlayNext) playNextInQueue();
            }
            break;
        }
        case MPV_EVENT_PROPERTY_CHANGE: {
            auto *prop = static_cast<mpv_event_property *>(ev->data);
            if (!prop) break;

            // CRITICAL FIX (#7): When sid/aid/secondary-sid is set to "no", mpv emits MPV_FORMAT_NONE (data == nullptr)!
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
                if (*static_cast<char **>(prop->data) && m_mediaTitle.isEmpty()) {
                    m_mediaTitle = QString::fromUtf8(*static_cast<char **>(prop->data));
                    emit mediaStateChanged();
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
            case 15: // eof-reached (CRITICAL FIX #20 for keep-open=yes!)
                if (*static_cast<int *>(prop->data) != 0 && hasMedia()) {
                    flushProgress();
                    emit playbackFinished(m_currentPath, m_duration, m_duration);
                    if (m_autoPlayNext) {
                        playNextInQueue();
                    }
                }
                break;
            case 16: // osd-dimensions (keeps A/B split handle pixel-aligned with letterbox bars!)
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
    info[QStringLiteral("videoCodec")] = mpvGetString(m_mpv, "video-format");
    info[QStringLiteral("videoCodecDesc")] = mpvGetString(m_mpv, "video-codec");
    info[QStringLiteral("width")] = static_cast<int>(mpvGetInt(m_mpv, "video-params/w"));
    info[QStringLiteral("height")] = static_cast<int>(mpvGetInt(m_mpv, "video-params/h"));
    info[QStringLiteral("fps")] = mpvGetDouble(m_mpv, "container-fps");
    info[QStringLiteral("pixelFormat")] = mpvGetString(m_mpv, "video-params/pixelformat");
    info[QStringLiteral("primaries")] = mpvGetString(m_mpv, "video-params/primaries");
    info[QStringLiteral("gamma")] = mpvGetString(m_mpv, "video-params/gamma");
    info[QStringLiteral("sigPeak")] = mpvGetDouble(m_mpv, "video-params/sig-peak");
    info[QStringLiteral("maxCll")] = mpvGetDouble(m_mpv, "video-params/max-cll");
    info[QStringLiteral("maxFall")] = mpvGetDouble(m_mpv, "video-params/max-fall");
    info[QStringLiteral("videoBitrateKbps")] = mpvGetDouble(m_mpv, "video-bitrate") / 1000.0;
    info[QStringLiteral("audioCodec")] = mpvGetString(m_mpv, "audio-codec-name");
    info[QStringLiteral("audioChannels")] = mpvGetString(m_mpv, "audio-params/channels");
    info[QStringLiteral("audioSampleRate")] = static_cast<int>(mpvGetInt(m_mpv, "audio-params/samplerate"));
    info[QStringLiteral("hwdec")] = mpvGetString(m_mpv, "hwdec-current");

    const QString gamma = info[QStringLiteral("gamma")].toString();
    const bool isHdr = (gamma == QStringLiteral("pq") || gamma == QStringLiteral("hlg") ||
                        info[QStringLiteral("sigPeak")].toDouble() > 1.2);
    info[QStringLiteral("isHdr")] = isHdr;

    m_mediaInfo = info;
    emit mediaInfoChanged();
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

void MpvPlayerController::recordPresentedFrame() {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(m_timingMutex);
    if (m_hasLastFrame) {
        const double ms = std::chrono::duration<double, std::milli>(now - m_lastFrameTime).count();
        // Discard pause/seek resume gaps (> 500ms) so FPS/P99 reflects true active playback pacing!
        if (ms > 0.2 && ms < 500.0) {
            m_frameIntervalsMs[m_timingHead] = ms;
            m_timingHead = (m_timingHead + 1) % kTimingWindow;
            if (m_timingCount < kTimingWindow) ++m_timingCount;
        }
    }
    m_lastFrameTime = now;
    m_hasLastFrame = true;
}

QVariantMap MpvPlayerController::dumpFrameTimings() const {
    std::vector<double> samples;
    {
        std::lock_guard<std::mutex> lock(m_timingMutex);
        samples.reserve(m_timingCount);
        for (size_t i = 0; i < m_timingCount; ++i) {
            samples.push_back(m_frameIntervalsMs[i]);
        }
    }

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
    out[QStringLiteral("backendMode")] = backendMode();
    out[QStringLiteral("directHdrActive")] = m_directHdrActive;
    out[QStringLiteral("directScanoutEligible")] = m_directHdrActive;
    out[QStringLiteral("platform")] = QGuiApplication::platformName();
    out[QStringLiteral("toneMode")] = m_toneMode;
    out[QStringLiteral("toneLiftFactor")] = toneLiftFactor();
    out[QStringLiteral("toneMapping")] = m_toneMapping;
    out[QStringLiteral("gamutMode")] = m_gamutMode;
    out[QStringLiteral("hdrAnalysisMode")] = m_hdrAnalysisMode;
    out[QStringLiteral("abSplitEnabled")] = m_abSplitEnabled;
    out[QStringLiteral("abSplitPos")] = m_abSplitPos;
    out[QStringLiteral("enhanceEnabled")] = m_enhanceEnabled;
    out[QStringLiteral("enhanceStrength")] = m_enhanceStrength;
    out[QStringLiteral("sdrToHdrEnabled")] = m_sdrToHdrEnabled;
    out[QStringLiteral("sdrToHdrPeak")] = m_sdrToHdrPeak;
    out[QStringLiteral("hdrSaturation")] = m_hdrSaturation;
    out[QStringLiteral("islandGlassEnabled")] = m_islandGlassEnabled;
    out[QStringLiteral("hwdecActive")] = m_hwdecActive;
    out[QStringLiteral("hwdecReason")] = m_hwdecReason;
    out[QStringLiteral("activeSubtitleTrack")] = m_activeSubtitleTrack;
    out[QStringLiteral("activeAudioTrack")] = m_activeAudioTrack;
    out[QStringLiteral("chapterCount")] = m_chapters.size();
    out[QStringLiteral("mediaInfo")] = m_mediaInfo;
    if (m_vulkan) {
        out[QStringLiteral("vramBudgetTier")] = m_vulkan->budgetTier();
        out[QStringLiteral("vramUsedMB")] = m_vulkan->vramUsedMB();
        out[QStringLiteral("vramBudgetMB")] = m_vulkan->vramBudgetMB();
    }
    return out;
}

} // namespace luma
