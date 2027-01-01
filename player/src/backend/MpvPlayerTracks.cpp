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

QString MpvPlayerController::currentSubtitleText() const {
    if (!m_mpv || m_directHdrActive) return QString();
    return m_currentSubtitleText;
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


} // namespace luma
