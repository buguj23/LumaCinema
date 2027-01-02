#pragma once

#include "backend/MpvIpcTransport.hpp"
#include "core/SafeDispatch.hpp"
#include "gpu/VramBudgetPolicy.hpp"

#include <QByteArray>
#include <QFileInfo>
#include <QJsonArray>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QRectF>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariantMap>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>

namespace luma {

class WaylandDisplayAdapter;
class WaylandSubsurfaceMpvHost;

enum class DirectEmbedMode {
    ExternalWindow = 0,
    WaylandSubsurface = 1,
    X11Wid = 2,
};

struct DirectHdrLaunchParams {
    QString mediaPath;
    QString mediaTitle;
    QStringList httpHeaders;
    QString codec;
    DirectEmbedMode embedMode = DirectEmbedMode::ExternalWindow;
    quint64 embedWid = 0; // Native X11 child window XID when embedMode == X11Wid
    bool isNvidia = false;
    bool supportsVulkanVideo = false;
    bool hwdecEnabled = true;
    bool softwareRenderer = false;
    QString vulkanDevice; // Actual probed device name; empty when Vulkan is unavailable.
    QString toneMapping;
    QString toneMode;
    QString gamutMode;
    QString targetColorspaceHint; // "auto" | "yes" | "no"
    QString targetPrim;           // ""/"auto" | "bt.709" | "display-p3" | "dci-p3" | "adobe" | "bt.2020"
    QString targetTrc;            // ""/"auto" | "bt.1886" | "srgb" | "gamma2.2" | "gamma2.4" | "pq" | "hlg"
    QString iccProfilePath;       // explicit ICC path when libplacebo 3D LUT profiling is active
    QString sourcePrimariesOverride; // ""/"auto" | "bt.709" | "display-p3" | "dci-p3" | "bt.2020"
    QString shaderPreset;
    QString interpolationMode;
    QString interpScriptFile;
    QString interpColorUserData;
    QString nvofPluginPath;
    QStringList presetShaderFiles;
    double volume = 100.0;
    bool muted = false;
    QString replayGainMode;
    double speed = 1.0;
    double subDelay = 0.0;
    double audioDelay = 0.0;
    double subScale = 1.0;
    int subPos = 96;
    QString subFont;
    QString subColor;
    double subBorderSize = 2.2;
    double subBgOpacity = 0.0;
    bool subAssPreserve = true;
    int secondarySubtitleTrack = 0;
    QString secondarySubPos;
    bool hdrSubtitleDim = true;
    bool isHdr = false;
    bool sdrToHdrEnabled = false;
    int sdrToHdrPeak = 500;
    QString aspectMode;
    double videoZoom = 0.0;
    int videoRotate = 0;
    double startPosition = 0.0;
    int activeAudioTrack = 0;
    int activeSubtitleTrack = 0;
    bool subtitleExplicitlyDisabled = false;
    QString preferredAudioLangs;
    QString preferredSubLangs;
    QString subAutoMode;
    qint64 demuxerMaxBytes = 0;
    qint64 demuxerMaxBackBytes = 0;
    int cacheSecs = 0;
    QString audioDevice;
    QString audioOutDriver;
    bool audioExclusive = false;
    bool gaplessAudio = false;
    QString videoSync;
    bool sdrEscapeOverride = false;
    QString spdifOption;
    QString audioFilter;
    QString shaderFile;
    QStringList customShaderFiles;
    QString shaderOpts;
    double availableVramMB = -1.0; // < 0 means VRAM headroom unknown (skip degradation)
    bool requireEmbeddedSubsurface = false; // If true, Wayland subsurface failure falls back to Tier 2 instead of ExternalWindow
};

// Dedicated subprocess & IPC manager for Cinema Direct HDR (mpv --vo=gpu-next):
// - Probes & caches healthy system mpv binary ASYNCHRONOUSLY off the GUI thread (ZERO main-thread stall!)
// - Non-blocking launch() with unique per-generation IPC sockets (ZERO stop(true) freeze!)
// - Passes HTTP auth headers strictly via atomic 0600 temp include file (ZERO TOCTOU, ZERO config injection!)
// - Full mpv v0.42+ Wayland wp_color_management_v1 dynamic HDR (target-colorspace-hint-mode=source-dynamic),
//   native linear HDR subtitle dimming (sub-hdr-peak=sdr), neural GLSL & RIFE/MVTools VapourSynth support
class DirectHdrLauncher : public QObject {
    Q_OBJECT

public:
    explicit DirectHdrLauncher(QObject *parent = nullptr);
    ~DirectHdrLauncher() override;

    bool isActive() const { return m_active; }
    bool isPaused() const { return m_paused; }
    DirectEmbedMode activeEmbedMode() const { return m_embedMode; }
    bool isEmbeddedInWindow() const {
        return m_embeddedWaylandSubsurface
               || m_embedMode == DirectEmbedMode::WaylandSubsurface
               || m_embedMode == DirectEmbedMode::X11Wid;
    }
    bool isEmbeddedWaylandSubsurface() const { return m_embeddedWaylandSubsurface; }
    bool canUseWaylandSubsurface() const;
    void setWaylandDisplayAdapter(WaylandDisplayAdapter *adapter);
    void syncSubsurfaceGeometry(const QRectF &logicalRect, double devicePixelRatio, bool visible);
    WaylandSubsurfaceMpvHost *subsurfaceHost() const { return m_subsurfaceHost.get(); }
    MpvIpcTransport *ipcTransport() const { return m_ipc; }
    QString activeVideoOutput() const { return m_activeVideoOutput; }
    uint64_t estimatedFrameNumber() const { return m_estimatedFrameNumber; }
    uint64_t droppedFrames() const { return m_droppedFrames; }
    QString lastHwdecReason() const { return m_hwdecReason; }
    void injectIpcPropertyForTest(int propertyId, const QString &propertyName, const QJsonValue &data) {
        const bool wasActive = m_active;
        m_active = true;
        handleIpcPropertyChanged(propertyId, propertyName, data);
        m_active = wasActive;
    }

    // VapourSynth interpolation filters operate on the whole filter graph and, on
    // precise seeks, mpv has to run them over every frame from the preceding GOP
    // keyframe before the seek target reaches the screen. With RIFE/MVTools/NVOF
    // that stalls the external window for tens of seconds on mid-range GPUs and
    // breaks Direct HDR's zero-copy scanout path. Default to mpv's lightweight
    // oversample interpolation in Direct HDR; opt in to VapourSynth via
    // LUMA_DIRECT_HDR_VS_INTERP=1.
    static QString effectiveInterpolationMode(const QString &requestedMode, bool rifeAvailable,
                                              bool nvofAvailable, bool mvtoolsAvailable,
                                              bool allowVsInterp) {
        if (requestedMode == QStringLiteral("rife") || requestedMode == QStringLiteral("nvof")
            || requestedMode == QStringLiteral("mvtools")) {
            if (allowVsInterp) {
                if (requestedMode == QStringLiteral("rife") && rifeAvailable) {
                    return requestedMode;
                }
                if (requestedMode == QStringLiteral("nvof") && nvofAvailable) {
                    return requestedMode;
                }
                if (requestedMode == QStringLiteral("mvtools") && mvtoolsAvailable) {
                    return requestedMode;
                }
            }
            return QStringLiteral("oversample");
        }
        if (requestedMode == QStringLiteral("oversample") || requestedMode == QStringLiteral("off")) {
            return requestedMode;
        }
        return QStringLiteral("off");
    }

    struct MpvVersion {
        int major = 0;
        int minor = 0;
        bool valid() const { return major > 0 || minor > 0; }
        bool atLeast(int maj, int min) const {
            return major > maj || (major == maj && minor >= min);
        }
    };

    static MpvVersion parseMpvVersion(const QString &versionOutput) {
        static const QRegularExpression re(QStringLiteral(R"(mpv\s+v?(\d+)\.(\d+))"));
        const auto m = re.match(versionOutput);
        if (m.hasMatch()) {
            return {m.captured(1).toInt(), m.captured(2).toInt()};
        }
        return {0, 0};
    }

    // Build version-safe Direct HDR CLI flags (LNX-03):
    // Automatically strips or adapts options unavailable on older distro mpv builds (0.35..0.41)
    // so Ubuntu 24.04/26.04, Debian 12/13, Fedora 44/45, openSUSE, and Arch all launch cleanly!
    static QStringList buildVersionCompatibleCoreArgs(const DirectHdrLaunchParams &p,
                                                      MpvVersion ver,
                                                      bool isWayland,
                                                      const QString &effectiveHwdec,
                                                      const QString &ipcPath,
                                                      bool embeddedWaylandSubsurface = false) {
        // Conservative fallback when version could not be parsed: assume mpv 0.37 baseline
        const MpvVersion v = ver.valid() ? ver : MpvVersion{0, 37};
        const bool usesNeuralPreset = (p.shaderPreset == QStringLiteral("artcnn")
                                       || p.shaderPreset == QStringLiteral("artcnn-lite")
                                       || p.shaderPreset == QStringLiteral("cunny")
                                       || p.shaderPreset == QStringLiteral("fsrcnnx")
                                       || p.shaderPreset == QStringLiteral("chroma"));
        const QString rawCsHint = !p.targetColorspaceHint.isEmpty()
                                      ? p.targetColorspaceHint
                                      : (p.sdrToHdrEnabled ? QStringLiteral("yes") : QStringLiteral("auto"));
        const QString reqToneMap = p.toneMapping.isEmpty() ? QStringLiteral("spline") : p.toneMapping;
        const QString effToneMap = (!v.atLeast(0, 37) && reqToneMap == QStringLiteral("spline"))
                                       ? QStringLiteral("bt.2390")
                                       : reqToneMap;
        const QString reqGamut = p.gamutMode.isEmpty() ? QStringLiteral("perceptual") : p.gamutMode;
        const QString effGamut = (!v.atLeast(0, 38) && reqGamut == QStringLiteral("perceptual"))
                                     ? QStringLiteral("desaturate")
                                     : reqGamut;

        const bool useWaylandSubsurface = embeddedWaylandSubsurface
                                          || (p.embedMode == DirectEmbedMode::WaylandSubsurface);
        const bool useX11Wid = !useWaylandSubsurface
                               && (p.embedMode == DirectEmbedMode::X11Wid && p.embedWid != 0);
        const bool embedded = useWaylandSubsurface || useX11Wid;
        const bool useWaylandContext = useWaylandSubsurface || (!useX11Wid && isWayland);

        QStringList args;
        args << QStringLiteral("--no-config")
             << QStringLiteral("--osc=%1").arg(embedded ? QStringLiteral("no") : QStringLiteral("yes"))
             << QStringLiteral("--osd-bar=%1").arg(embedded ? QStringLiteral("no") : QStringLiteral("yes"))
             << QStringLiteral("--force-window=%1").arg(useX11Wid ? QStringLiteral("no") : QStringLiteral("yes"))
             << QStringLiteral("--keep-open=yes");
        if (useWaylandSubsurface) {
            args << QStringLiteral("--no-border")
                 << QStringLiteral("--no-keepaspect-window");
            if (v.atLeast(0, 40)) {
                // Keep clipboard on the VO backend so stock mpv >= 0.40 avoids an extra
                // clipboard-wayland connection (and protects the one-shot WAYLAND_SOCKET fallback).
                args << QStringLiteral("--clipboard-backends=vo");
            }
        }
        if (useX11Wid) {
            args << QStringLiteral("--wid=%1").arg(p.embedWid);
        }
        if (useWaylandContext && v.atLeast(0, 36)) {
            args << QStringLiteral("--wayland-content-type=video");
        }
        args << QStringLiteral("--vo=%1").arg(v.atLeast(0, 35) ? QStringLiteral("gpu-next") : QStringLiteral("gpu"));
        if (p.softwareRenderer && p.vulkanDevice.isEmpty() && !useX11Wid) {
            args << QStringLiteral("--gpu-api=opengl") << QStringLiteral("--gpu-context=auto");
        } else {
            args << QStringLiteral("--gpu-api=vulkan")
                 << QStringLiteral("--gpu-context=%1")
                        .arg(useWaylandContext ? QStringLiteral("waylandvk") : QStringLiteral("x11vk"));
        }
        if (p.softwareRenderer) {
            args << QStringLiteral("--gpu-sw=yes");
            // mpv 0.35..0.39 does not forward allow_sw to pl_vulkan_create.
            // An explicit, actually probed device overrides that default guard.
            if (!p.vulkanDevice.isEmpty())
                args << QStringLiteral("--vulkan-device=%1").arg(p.vulkanDevice);
        }

        if (v.atLeast(0, 40)) {
            args << QStringLiteral("--target-colorspace-hint=%1").arg(rawCsHint);
        } else if (v.atLeast(0, 35)) {
            const QString boolHint = (rawCsHint == QStringLiteral("auto"))
                                         ? ((p.isHdr || p.sdrToHdrEnabled) ? QStringLiteral("yes") : QStringLiteral("no"))
                                         : rawCsHint;
            args << QStringLiteral("--target-colorspace-hint=%1").arg(boolHint);
        }
        if (v.atLeast(0, 41)) {
            args << QStringLiteral("--target-colorspace-hint-mode=source-dynamic");
        }
        args << QStringLiteral("--target-contrast=auto")
             << QStringLiteral("--hdr-compute-peak=yes")
             << QStringLiteral("--hdr-peak-percentile=99.995")
             << QStringLiteral("--tone-mapping=%1").arg(effToneMap);
        if (v.atLeast(0, 42)) {
            args << QStringLiteral("--tone-mapping-knee-offset=%1").arg(p.toneMode == QStringLiteral("detail") ? QStringLiteral("1.6") : QStringLiteral("1.0"));
        }
        if (v.atLeast(0, 36)) {
            args << QStringLiteral("--hdr-contrast-recovery=%1").arg(p.toneMode == QStringLiteral("detail") ? QStringLiteral("0.3") : QStringLiteral("0.0"));
        }
        args << QStringLiteral("--gamut-mapping-mode=%1").arg(effGamut);

        if (!p.iccProfilePath.isEmpty() && QFileInfo::exists(p.iccProfilePath)) {
            args << QStringLiteral("--icc-profile=%1").arg(p.iccProfilePath)
                 << QStringLiteral("--icc-intent=1");
        } else {
            if (!p.targetPrim.isEmpty() && p.targetPrim != QStringLiteral("auto")) {
                args << QStringLiteral("--target-prim=%1").arg(p.targetPrim);
            }
            if (!p.targetTrc.isEmpty() && p.targetTrc != QStringLiteral("auto")) {
                args << QStringLiteral("--target-trc=%1").arg(p.targetTrc);
            }
        }

        args << QStringLiteral("--hwdec=%1").arg(effectiveHwdec)
             << QStringLiteral("--scale=%1").arg(usesNeuralPreset ? QStringLiteral("ewa_lanczos") : QStringLiteral("spline36"))
             << QStringLiteral("--cscale=spline36")
             << QStringLiteral("--dscale=mitchell")
             << QStringLiteral("--correct-downscaling=yes")
             << QStringLiteral("--scale-antiring=0.6")
             << QStringLiteral("--cscale-antiring=0.6")
             << QStringLiteral("--dither-depth=auto")
             << QStringLiteral("--ao=pipewire,pulse,alsa")
             << QStringLiteral("--sub-auto=%1")
                    .arg(p.subAutoMode.isEmpty() ? QStringLiteral("fuzzy") : p.subAutoMode)
             << QStringLiteral("--slang=%1")
                    .arg(p.preferredSubLangs.isEmpty() ? QStringLiteral("zh,chi,chs,cht,zho,en,eng") : p.preferredSubLangs)
             << QStringLiteral("--alang=%1")
                    .arg(p.preferredAudioLangs.isEmpty() ? QStringLiteral("ja,jpn,zh,chi,en,eng") : p.preferredAudioLangs)
             << QStringLiteral("--volume=%1").arg(p.volume, 0, 'f', 1)
             << QStringLiteral("--mute=%1").arg(p.muted ? QStringLiteral("yes") : QStringLiteral("no"))
             << QStringLiteral("--speed=%1").arg(p.speed, 0, 'f', 3)
             << QStringLiteral("--sub-delay=%1").arg(p.subDelay, 0, 'f', 2)
             << QStringLiteral("--audio-delay=%1").arg(p.audioDelay, 0, 'f', 2)
             << QStringLiteral("--sub-scale=%1").arg(std::clamp(p.subScale, 0.4, 2.5), 0, 'f', 2)
             << QStringLiteral("--sub-pos=%1").arg(std::clamp(p.subPos, 10, 100))
             << QStringLiteral("--sub-color=%1").arg(p.subColor.isEmpty() ? QStringLiteral("#FFFFFF") : p.subColor)
             << QStringLiteral("--sub-border-size=%1").arg(std::clamp(p.subBorderSize, 0.0, 6.0), 0, 'f', 1)
             << QStringLiteral("--start=%1").arg(p.startPosition, 0, 'f', 2)
             << QStringLiteral("--input-ipc-server=%1").arg(ipcPath)
             << QStringLiteral("--title=LumaCinema · Direct HDR — %1").arg(p.mediaTitle);

        // Linear HDR subtitle luminance cap (mpv 0.41+: <sdr|10-10000>; 0.42+ adds `auto`)
        if (p.isHdr && v.atLeast(0, 41)) {
            if (p.hdrSubtitleDim) {
                args << QStringLiteral("--sub-hdr-peak=sdr")
                     << QStringLiteral("--image-subs-hdr-peak=sdr");
            } else {
                args << QStringLiteral("--sub-hdr-peak=%1").arg(v.atLeast(0, 42) ? QStringLiteral("auto") : QStringLiteral("1000"))
                     << QStringLiteral("--image-subs-hdr-peak=video");
            }
        }
        if (!p.subFont.trimmed().isEmpty()) {
            args << QStringLiteral("--sub-font=%1").arg(p.subFont.trimmed());
        }
        const int subBgAlpha = std::clamp(static_cast<int>(std::round(p.subBgOpacity * 255.0)), 0, 255);
        const QString subAlphaHex = QString::number(subBgAlpha, 16).rightJustified(2, QLatin1Char('0')).toUpper();
        if (v.atLeast(0, 38)) {
            // LNX-21: Enable background-box when backdrop opacity > 0 so sub-back-color renders a box, not just shadow
            args << QStringLiteral("--sub-border-style=%1")
                        .arg(p.subBgOpacity > 0.01 ? QStringLiteral("background-box")
                                                   : QStringLiteral("outline-and-shadow"));
        }
        args << (QStringLiteral("--sub-back-color=#") + subAlphaHex + QStringLiteral("000000"));
        args << QStringLiteral("--sub-ass-override=%1").arg(p.subAssPreserve ? QStringLiteral("no") : QStringLiteral("force"));

        if (p.secondarySubtitleTrack > 0) {
            args << QStringLiteral("--secondary-sid=%1").arg(p.secondarySubtitleTrack);
            if (v.atLeast(0, 38)) {
                const int secPos = (p.secondarySubPos == QStringLiteral("above")) ? std::max(10, p.subPos - 14) : 4;
                args << QStringLiteral("--secondary-sub-pos=%1").arg(secPos);
            }
        }
        if (p.demuxerMaxBytes > 0) {
            args << QStringLiteral("--demuxer-max-bytes=%1").arg(p.demuxerMaxBytes);
        }
        if (p.demuxerMaxBackBytes > 0) {
            args << QStringLiteral("--demuxer-max-back-bytes=%1").arg(p.demuxerMaxBackBytes);
        }
        if (p.cacheSecs > 0) {
            args << QStringLiteral("--cache-secs=%1").arg(p.cacheSecs);
        }
        return args;
    }

    static bool isValidLaunchTarget(const QString &target) {
        return !target.isEmpty() && !target.contains(QChar(0));
    }

    static QString sanitizeLaunchTarget(const QString &rawTarget) {
        if (!isValidLaunchTarget(rawTarget)) {
            return {};
        }
        QString launchTarget = rawTarget;
        if (launchTarget.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive)
            || launchTarget.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive)) {
            QUrl u(launchTarget);
            if (u.isValid() && (!u.userName().isEmpty() || !u.password().isEmpty())) {
                u.setUserName(QString());
                u.setPassword(QString());
                launchTarget = u.toString();
            }
        }
        return isValidLaunchTarget(launchTarget) ? launchTarget : QString();
    }

    // Pure/deterministic low-VRAM guard for Cinema Direct HDR:
    // Sheds heavy neural GLSL shaders, motion interpolation (oversample / VapourSynth),
    // and deband when available VRAM is below safe headroom to prevent NV_ERR_NO_MEMORY
    // / Vulkan OOM crashes during external mpv launch.
    static inline DirectHdrLaunchParams applyLowVramDegradation(const DirectHdrLaunchParams &params,
                                                                DirectHdrVramDecision *decisionOut = nullptr) {
        const bool hasNeuralPreset = (params.shaderPreset == QStringLiteral("artcnn")
                                      || params.shaderPreset == QStringLiteral("artcnn-lite")
                                      || params.shaderPreset == QStringLiteral("cunny")
                                      || params.shaderPreset == QStringLiteral("fsrcnnx")
                                      || params.shaderPreset == QStringLiteral("chroma"));
        const bool hasHeavyShaders = hasNeuralPreset
                                     || !params.presetShaderFiles.isEmpty()
                                     || !params.customShaderFiles.isEmpty();
        const bool hasInterpolation = !params.interpolationMode.isEmpty()
                                      && params.interpolationMode != QStringLiteral("off");
        const bool hasDeband = (params.shaderPreset == QStringLiteral("artcnn")
                                || params.shaderPreset == QStringLiteral("artcnn-lite")
                                || params.shaderPreset == QStringLiteral("cunny")
                                || params.shaderPreset == QStringLiteral("chroma"));

        const DirectHdrVramDecision decision = evaluateDirectHdrVramBudget(
            params.availableVramMB, hasHeavyShaders, hasInterpolation, hasDeband);
        if (decisionOut) {
            *decisionOut = decision;
        }
        if (!decision.lowVram) {
            return params;
        }

        DirectHdrLaunchParams out = params;
        if (decision.shedNeuralShaders) {
            out.presetShaderFiles.clear();
            out.shaderPreset = QStringLiteral("none");
        }
        if (decision.shedCustomShaders) {
            out.customShaderFiles.clear();
        }
        if (decision.shedDirectPostShader) {
            out.shaderFile.clear();
        }
        if (decision.shedInterpolation) {
            out.interpolationMode = QStringLiteral("off");
            out.interpScriptFile.clear();
            out.interpColorUserData.clear();
        }
        if (decision.shedDeband) {
            out.shaderPreset = QStringLiteral("none");
        }
        return out;
    }

    // Build full Direct HDR mpv CLI arguments, always placing `--` immediately before
    // the positional media target so mpv never parses leading-dash paths/URIs as options.
    static QStringList buildLaunchArgs(const DirectHdrLaunchParams &rawParams,
                                       MpvVersion ver,
                                       bool isWayland,
                                       const QString &effectiveHwdec,
                                       const QString &ipcPath,
                                       const QString &headerCfgPath = QString(),
                                       bool embeddedWaylandSubsurface = false) {
        const DirectHdrLaunchParams p = applyLowVramDegradation(rawParams);
        const QString launchTarget = sanitizeLaunchTarget(p.mediaPath);
        if (launchTarget.isEmpty()) {
            return {};
        }

        const bool useVsInterp = (p.interpolationMode == QStringLiteral("mvtools")
                                  || p.interpolationMode == QStringLiteral("rife")
                                  || p.interpolationMode == QStringLiteral("nvof"))
                                 && !p.interpScriptFile.isEmpty()
                                 && QFileInfo::exists(p.interpScriptFile);

        QStringList args = buildVersionCompatibleCoreArgs(
            p, ver, isWayland, effectiveHwdec, ipcPath, embeddedWaylandSubsurface);

        if (!p.replayGainMode.isEmpty() && p.replayGainMode != QStringLiteral("no")) {
            args << QStringLiteral("--replaygain=%1").arg(p.replayGainMode);
        }

        // Picture geometry parity with embedded stage (fixes FEAT-01: stretch & 1:1!)
        if (p.aspectMode == QStringLiteral("fill")) {
            args << QStringLiteral("--panscan=1.0");
        } else if (p.aspectMode == QStringLiteral("stretch")) {
            args << QStringLiteral("--keepaspect=no");
        } else if (p.aspectMode == QStringLiteral("1:1")) {
            args << QStringLiteral("--video-unscaled=yes");
        } else if (!p.aspectMode.isEmpty() && p.aspectMode != QStringLiteral("auto")) {
            args << QStringLiteral("--video-aspect-override=%1").arg(p.aspectMode);
        }
        if (std::abs(p.videoZoom) > 0.001) {
            args << QStringLiteral("--video-zoom=%1").arg(p.videoZoom, 0, 'f', 3);
        }
        if (p.videoRotate != 0) {
            args << QStringLiteral("--video-rotate=%1").arg(p.videoRotate);
        }

        if (!p.isHdr && p.sdrToHdrEnabled) {
            args << QStringLiteral("--inverse-tone-mapping=yes")
                 << QStringLiteral("--target-peak=%1").arg(std::clamp(p.sdrToHdrPeak, 200, 1000));
        }

        if (!headerCfgPath.isEmpty()) {
            args << QStringLiteral("--include=%1").arg(headerCfgPath);
        }

        if (p.activeAudioTrack > 0) args << QStringLiteral("--aid=%1").arg(p.activeAudioTrack);
        if (p.activeSubtitleTrack > 0) args << QStringLiteral("--sid=%1").arg(p.activeSubtitleTrack);
        else if (p.subtitleExplicitlyDisabled) args << QStringLiteral("--sid=no");
        else args << QStringLiteral("--sid=auto");

        if (!p.audioOutDriver.isEmpty()) {
            args << QStringLiteral("--ao=%1").arg(p.audioOutDriver);
        }
        if (!p.audioDevice.isEmpty() && p.audioDevice != QStringLiteral("auto")) {
            const QString devSpec = p.audioDevice.contains(QLatin1Char('/'))
                                        ? p.audioDevice
                                        : (QStringLiteral("pipewire/") + p.audioDevice);
            args << QStringLiteral("--audio-device=%1").arg(devSpec);
        }
        if (p.audioExclusive) {
            args << QStringLiteral("--audio-exclusive=yes");
        }
        if (p.gaplessAudio) {
            args << QStringLiteral("--gapless-audio=yes");
        }
        if (p.sdrEscapeOverride) {
            args << QStringLiteral("--target-colorspace-hint=no");
        }
        if (!p.spdifOption.isEmpty()) args << QStringLiteral("--audio-spdif=%1").arg(p.spdifOption);
        if (!p.audioFilter.isEmpty()) args << QStringLiteral("--af=%1").arg(p.audioFilter);

        QStringList shaderChain;
        for (const QString &ps : p.presetShaderFiles) {
            if (!ps.isEmpty() && QFileInfo::exists(ps)) {
                shaderChain << ps;
            }
        }
        for (const QString &cs : p.customShaderFiles) {
            if (!cs.isEmpty() && QFileInfo::exists(cs) && !shaderChain.contains(cs)) {
                shaderChain << cs;
            }
        }
        if (!p.shaderFile.isEmpty() && QFileInfo::exists(p.shaderFile)) {
            shaderChain << p.shaderFile;
        }
        if (!shaderChain.isEmpty()) {
            args << QStringLiteral("--glsl-shaders=%1").arg(shaderChain.join(QLatin1Char(':')))
                 << QStringLiteral("--glsl-shader-opts=%1").arg(p.shaderOpts);
        }

        const bool usesSsim = std::any_of(shaderChain.cbegin(), shaderChain.cend(), [](const QString &s) {
            return s.contains(QStringLiteral("SSimDownscaler"), Qt::CaseInsensitive);
        });
        if (usesSsim) {
            args << QStringLiteral("--linear-downscaling=no");
        }

        if (p.shaderPreset == QStringLiteral("artcnn") || p.shaderPreset == QStringLiteral("artcnn-lite")
            || p.shaderPreset == QStringLiteral("cunny") || p.shaderPreset == QStringLiteral("chroma")) {
            args << QStringLiteral("--deband=yes");
        } else {
            args << QStringLiteral("--deband=no");
        }

        // Motion Interpolation & Source Primaries Override (composed cleanly in a single --vf chain)
        QStringList vfChain;
        if (!p.sourcePrimariesOverride.isEmpty() && p.sourcePrimariesOverride != QStringLiteral("auto")) {
            vfChain << QStringLiteral("format=primaries=%1").arg(p.sourcePrimariesOverride);
        }
        if (p.interpolationMode == QStringLiteral("oversample") && p.videoSync != QStringLiteral("audio")) {
            args << QStringLiteral("--video-sync=display-resample")
                 << QStringLiteral("--interpolation=yes")
                 << QStringLiteral("--tscale=oversample");
        } else if (useVsInterp) {
            args << QStringLiteral("--video-sync=audio");
            const bool singleThreadedVs = (p.interpolationMode == QStringLiteral("rife")
                                           || p.interpolationMode == QStringLiteral("nvof"));
            const QString vsFilter = singleThreadedVs
                ? QStringLiteral("vapoursynth=%1:buffered-frames=2:concurrent-frames=1").arg(p.interpScriptFile)
                : QStringLiteral("vapoursynth=%1:buffered-frames=2:concurrent-frames=2").arg(p.interpScriptFile);
            QString fullVs = vsFilter;
            if (!p.interpColorUserData.isEmpty()) {
                fullVs += QStringLiteral(":user-data=%1").arg(p.interpColorUserData);
            }
            vfChain << fullVs;
        } else if (!p.videoSync.isEmpty()) {
            args << QStringLiteral("--video-sync=%1").arg(p.videoSync);
        }
        if (!vfChain.isEmpty()) {
            args << QStringLiteral("--vf=%1").arg(vfChain.join(QLatin1Char(',')));
        }

        args << QStringLiteral("--") << launchTarget;
        return args;
    }

    bool launch(const DirectHdrLaunchParams &params, QString *errorOut = nullptr);
    void stop(bool waitSynchronously = false);
    static void clearMpvProbeCache();
    void pushShaderOptsAsync(const QString &shaderOpts);
    uint64_t sendCommandAsync(const QJsonArray &command, MpvIpcTransport::ReplyCallback onReply = {});
    uint64_t getPropertyAsync(const QString &name, MpvIpcTransport::ReplyCallback onReply);
    uint64_t setPropertyAsync(const QString &name, const QJsonValue &value, MpvIpcTransport::ReplyCallback onReply = {});
    void setPausedAsync(bool pause);
    void seekAbsoluteAsync(double seconds);
    void seekRelativeAsync(double deltaSeconds);
    void setVolumeAsync(double vol);
    void setMutedAsync(bool mute);
    void setSpeedAsync(double spd);
    bool captureWindowScreenshotSync(const QString &outputPath, int timeoutMs = 3000);

    static QString sanitizeHeaderValue(const QString &raw);
    static QByteArray buildHeaderConfigPayload(const QStringList &httpHeaders);

    // Lightweight deterministic test hooks for unit tests
    using MpvProbeFn = std::function<QString(QString *diagOut, MpvVersion *verOut)>;
    static void setMpvProbeFnForTest(MpvProbeFn fn);
    static void setNegativeMpvProbeTtlMsForTest(qint64 ttlMs);
    static QString findWorkingMpvBinaryForTest(QString *diagOut = nullptr, MpvVersion *versionOut = nullptr);
    void attachProcessForTest(QProcess *proc);

signals:
    void activeChanged(bool active);
    void pausedChanged(bool paused);
    void positionSynced(double positionSec, bool finalSync);
    void telemetrySynced(const QVariantMap &telemetry);
    void propertyChanged(int propertyId, const QString &propertyName, const QJsonValue &data);
    void fileLoaded();
    void endFile(const QString &reason, const QString &fileError);
    void seekStarted();
    void playbackRestarted();
    void processError(const QString &message);
    void lowVramWarning(const QString &message);
    void fallbackToEmbeddedRequested(const QString &reason);

private:
    static QString findWorkingMpvBinary(QString *diagOut = nullptr, MpvVersion *versionOut = nullptr);
    bool finishLaunchWithMpv(uint64_t gen,
                             const DirectHdrLaunchParams &p,
                             const QString &mpvBin,
                             MpvVersion mpvVer,
                             QString *errorOut = nullptr);
    static bool writePrivateFile0600(const QString &path, const QByteArray &data);
    void handleIpcPropertyChanged(int propertyId, const QString &propertyName, const QJsonValue &data);
    void refreshVideoParamsAsync();
    void resetPlaybackTelemetry();
    void updateDerivedFrameCount();
    void cleanupTempFiles();

    QProcess *m_proc = nullptr;
    MpvIpcTransport *m_ipc = nullptr;
    QString m_ipcPath;
    QString m_headerCfgPath;
    QString m_hwdecReason;
    QString m_activeVideoOutput;
    uint64_t m_estimatedFrameNumber = 0;
    uint64_t m_droppedFrames = 0;
    double m_containerFps = 0.0;
    double m_estimatedVfFps = 0.0;
    double m_observedTimePos = -1.0;
    double m_lastCountedTimePos = -1.0;
    bool m_reanchorTimePosOnNextSample = false;
    bool m_hasVideoTrack = false;
    bool m_screenshotInFlight = false;
    double m_lastSyncedPos = -1.0;
    QString m_recentStderr;
    uint64_t m_launchGen = 0;
    DirectEmbedMode m_embedMode = DirectEmbedMode::ExternalWindow;
    bool m_active = false;
    bool m_ipcConnectedOnce = false;
    bool m_paused = false;
    bool m_embeddedWaylandSubsurface = false;
    QRectF m_lastViewportRect;
    double m_lastViewportDpr = 1.0;
    bool m_lastViewportVisible = false;
    QPointer<WaylandDisplayAdapter> m_waylandAdapter;
    std::unique_ptr<WaylandSubsurfaceMpvHost> m_subsurfaceHost;
    std::shared_ptr<SafeEmitter<DirectHdrLauncher>> m_emitter;
};

} // namespace luma
