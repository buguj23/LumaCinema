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

void MpvPlayerController::applyCinemaToneCurve() {
    if (nativePlaybackSelected()) {
        if (m_toneMode != QLatin1String("standard") && m_toneMode != QLatin1String("detail")) {
            requestNativeFallback(QStringLiteral("tone mode '%1' requires mpv").arg(m_toneMode));
        } else {
            applyNativeRenderSettings();
        }
        return;
    }
    auto *tx = activeTransport();
    if (!tx || !tx->isAvailable()) return;
    const double knee = (m_toneMode == QStringLiteral("detail")) ? 1.6 : 1.0;
    const double contrast = (m_toneMode == QStringLiteral("detail")) ? 0.3 : 0.0;
    if (tx->isIpcTransport()) {
        tx->setPropertyString("tone-mapping", m_toneMapping);
        tx->setPropertyDouble("tone-mapping-knee-offset", knee);
        tx->setPropertyDouble("hdr-contrast-recovery", contrast);
        tx->setPropertyString("gamut-mapping-mode", m_gamutMode);
        return;
    }
    // Isolated Tier 2 OpenGL vo_gpu fallback: map libplacebo-only modes to closest equivalents.
    const QString voGpuTm = (m_toneMapping == QStringLiteral("spline") || m_toneMapping == QStringLiteral("st2094-40"))
                                ? QStringLiteral("bt.2390")
                                : m_toneMapping;
    const QString voGpuGm = (m_gamutMode == QStringLiteral("perceptual"))
                                ? QStringLiteral("desaturate")
                                : m_gamutMode;
    tx->setPropertyString("tone-mapping", voGpuTm);
    tx->setPropertyString("gamut-mapping-mode", voGpuGm);
}

namespace {
QMutex g_nvofPathCacheMutex;
bool g_nvofPathCached = false;
QString g_nvofPathCachedEnvKey;
QString g_nvofPathCachedResult;
int g_nvofResolveScanCount = 0;
std::atomic<int> g_vsFsScanCount{0};
std::atomic<int> g_customShaderScanCount{0};

struct VapourSynthFsScanResult {
    bool hasVspipe = false;
    bool mvtoolsFast = false;
    bool rifeFast = false;
    bool nvofFast = false;
    QString nvofPluginPath;
};

QString resolveShaderAssetPathOnWorker(const QString &appDir, const QString &filename) {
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
    return {};
}

QStringList scanCustomShadersDir(const QString &dirPath) {
    g_customShaderScanCount.fetch_add(1, std::memory_order_relaxed);
    QStringList found;
    const QDir dir(dirPath);
    if (dir.exists()) {
        const QFileInfoList entries = dir.entryInfoList(
            {QStringLiteral("*.glsl"), QStringLiteral("*.hook")},
            QDir::Files | QDir::Readable,
            QDir::Name | QDir::IgnoreCase);
        for (const QFileInfo &fi : entries) {
            if (MpvPlayerController::isSafeShaderFilename(fi.fileName())
                && fi.fileName().compare(QStringLiteral("luma_direct_pipeline.glsl"), Qt::CaseInsensitive) != 0) {
                found << fi.fileName();
            }
        }
    }
    return found;
}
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

int MpvPlayerController::vapourSynthFsScanCountForTest() {
    return g_vsFsScanCount.load(std::memory_order_acquire);
}

void MpvPlayerController::resetVapourSynthFsScanCountForTest() {
    g_vsFsScanCount.store(0, std::memory_order_release);
}

int MpvPlayerController::customShaderScanCountForTest() {
    return g_customShaderScanCount.load(std::memory_order_acquire);
}

void MpvPlayerController::resetCustomShaderScanCountForTest() {
    g_customShaderScanCount.store(0, std::memory_order_release);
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

void MpvPlayerController::ensureVapourSynthProbed() {
    probeVapourSynthCapabilitiesAsync();
    if (m_customShadersScanned && !m_customShadersScanned->load(std::memory_order_acquire)) {
        refreshCustomShadersAsync();
    }
}

void MpvPlayerController::probeVapourSynthCapabilitiesAsync() {
    if (!m_vsProbeState) return;
    int expected = 0;
    if (!m_vsProbeState->compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        return;
    }

    const QString appDir = QCoreApplication::instance() ? QCoreApplication::applicationDirPath() : QString();
    auto emitter = m_emitter;
    auto probeState = m_vsProbeState;

    std::thread([emitter, probeState, appDir]() {
        struct DoneGuard {
            std::shared_ptr<std::atomic<int>> state;
            ~DoneGuard() {
                if (state) {
                    state->store(2, std::memory_order_release);
                }
            }
        } doneGuard{probeState};

        // Single consolidated filesystem scan (1x vspipe lookup + 1x /usr/lib multiarch & Python enumeration).
        g_vsFsScanCount.fetch_add(1, std::memory_order_relaxed);
        VapourSynthFsScanResult fs;
        const QString vspipe = QStandardPaths::findExecutable(QStringLiteral("vspipe"));
        if (vspipe.isEmpty()) {
            emitter->post([](MpvPlayerController *self) {
                self->m_vsNvofPluginReady = false;
                if (self->m_mvtoolsAvailable || self->m_rifeAvailable || self->m_nvofAvailable) {
                    self->m_mvtoolsAvailable = false;
                    self->m_rifeAvailable = false;
                    self->m_nvofAvailable = false;
                    emit self->enhanceChanged();
                }
            });
            return;
        }
        fs.hasVspipe = true;

        QStringList pluginRoots = {
            QStringLiteral("/usr/lib/vapoursynth"),
            QStringLiteral("/usr/local/lib/vapoursynth"),
            QStringLiteral("/usr/lib64/vapoursynth"),
            QDir::homePath() + QStringLiteral("/.local/lib/vapoursynth"),
        };
        const QDir usrLib(QStringLiteral("/usr/lib"));
        for (const QString &multi : usrLib.entryList({QStringLiteral("*-linux-*")}, QDir::Dirs)) {
            pluginRoots << usrLib.filePath(multi + QStringLiteral("/vapoursynth"));
        }
        for (const QString &pyDir : usrLib.entryList({QStringLiteral("python3*")}, QDir::Dirs)) {
            pluginRoots.prepend(usrLib.filePath(pyDir + QStringLiteral("/site-packages/vapoursynth/plugins")));
        }

        // LNX-10: Check BOTH libmvtools.so (Debian/Fedora) AND mvtools.so (Arch/CachyOS official package)
        static const QStringList kMvNames = {
            QStringLiteral("/libmvtools.so"),
            QStringLiteral("/mvtools.so"),
        };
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
            if (!fs.mvtoolsFast) {
                for (const QString &name : kMvNames) {
                    if (QFileInfo(root + name).isFile()) {
                        fs.mvtoolsFast = true;
                        break;
                    }
                }
            }
            if (!fs.rifeFast) {
                if (!hasMlrtPlugin
                    && (QFileInfo(root + QStringLiteral("/libvstrt.so")).isFile()
                        || QFileInfo(root + QStringLiteral("/libvsort.so")).isFile())) {
                    hasMlrtPlugin = true;
                }
                if (!hasOnnxModel) {
                    for (const QString &rel : kOnnxModels) {
                        if (QFileInfo(root + rel).isFile()) {
                            hasOnnxModel = true;
                            break;
                        }
                    }
                }
                if (!hasNcnnPlugin && QFileInfo(root + QStringLiteral("/librife.so")).isFile()) {
                    hasNcnnPlugin = true;
                }
                if (!hasNcnnModel) {
                    for (const QString &rel : kNcnnModels) {
                        if (QFileInfo(root + rel).isDir()) {
                            hasNcnnModel = true;
                            break;
                        }
                    }
                }
                if ((hasMlrtPlugin && hasOnnxModel) || (hasNcnnPlugin && hasNcnnModel)) {
                    fs.rifeFast = true;
                }
            }
        }

        const QString nvofScript = resolveShaderAssetPathOnWorker(appDir, QStringLiteral("luma_nvof_interp.vpy"));
        if (!nvofScript.isEmpty()) {
            fs.nvofPluginPath = resolveNvofPluginPath();
            fs.nvofFast = !fs.nvofPluginPath.isEmpty();
        }

        // LNX-10: Verify in an isolated background subprocess that:
        // 1. mpv actually has the `vapoursynth` video filter compiled in (Debian/Ubuntu official mpv does NOT!)
        // 2. VapourSynth plugins load cleanly without broken shared-lib ABI (e.g. missing libLLVM.so.x)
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
                self->m_vsNvofPluginReady = false;
                if (self->m_mvtoolsAvailable || self->m_rifeAvailable || self->m_nvofAvailable) {
                    self->m_mvtoolsAvailable = false;
                    self->m_rifeAvailable = false;
                    self->m_nvofAvailable = false;
                    emit self->enhanceChanged();
                }
            });
            return;
        }

        bool mvReal = fs.mvtoolsFast;
        bool rifeReal = fs.rifeFast;
        bool nvofReal = fs.nvofFast;

        const QString pyBin = QFileInfo(QStringLiteral("/usr/bin/python3")).isExecutable()
                                  ? QStringLiteral("/usr/bin/python3")
                                  : QStandardPaths::findExecutable(QStringLiteral("python3"));
        if (!pyBin.isEmpty()) {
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
            py.start(pyBin, {QStringLiteral("-c"), pyScript, fs.nvofPluginPath});
            if (py.waitForFinished(2500) && py.exitStatus() == QProcess::NormalExit) {
                const QJsonDocument doc = QJsonDocument::fromJson(py.readAllStandardOutput().trimmed());
                if (doc.isObject()) {
                    const QJsonObject obj = doc.object();
                    if (obj.value(QStringLiteral("ok")).toBool()) {
                        mvReal = obj.value(QStringLiteral("mv")).toBool();
                        rifeReal = fs.rifeFast && obj.value(QStringLiteral("rife")).toBool();
                        nvofReal = fs.nvofFast && obj.value(QStringLiteral("nvof")).toBool();
                    }
                }
            }
        }

        emitter->post([mvReal, rifeReal, nvofReal](MpvPlayerController *self) {
            self->m_vsNvofPluginReady = nvofReal;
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
    sreq.openGlCompat = (!m_vulkan || !m_vulkan->initialized() || m_vulkan->gpuCapabilities().vulkanDevice.isEmpty());
    sreq.highVramHeadroom = (!m_vulkan || (!m_vulkan->isSoftwareRasterizer() && (!m_vulkan->initialized() || m_vulkan->heavyAiAllowed())));
    return ShaderChainManager::resolve(sreq).shaderPaths;
}

ResolvedShaderChain MpvPlayerController::resolveUnifiedShaderChain(bool forIpc) const {
    ShaderChainRequest sreq;
    sreq.preset = m_shaderPreset;
    sreq.customShaderNames = m_activeCustomShaders;
    sreq.customShadersDir = customShadersDir();
    sreq.searchDirs = ShaderChainManager::defaultSearchDirs(QCoreApplication::applicationDirPath());
    const bool ipcUsesOpenGl = forIpc && (!m_vulkan || !m_vulkan->initialized() || m_vulkan->gpuCapabilities().vulkanDevice.isEmpty());
    sreq.rendererSupportsDp4a = forIpc && !ipcUsesOpenGl && m_vulkan && m_vulkan->dp4aSupported();
    sreq.openGlCompat = !forIpc || ipcUsesOpenGl;
    sreq.highVramHeadroom = (!m_vulkan || (!m_vulkan->isSoftwareRasterizer() && (!m_vulkan->initialized() || m_vulkan->heavyAiAllowed())));
    ResolvedShaderChain resolved = ShaderChainManager::resolve(sreq);
    if (forIpc) {
        const QString directPost = shaderPath(QStringLiteral("luma_direct_pipeline.glsl"));
        if (!directPost.isEmpty() && QFileInfo::exists(directPost) && !resolved.shaderPaths.contains(directPost)) {
            resolved.shaderPaths << directPost;
        }
    }
    return resolved;
}

void MpvPlayerController::resolveInterpolationSpec(bool forIpc,
                                                   QString *effectiveModeOut,
                                                   QString *scriptOut,
                                                   QString *vfSpecOut,
                                                   QString *nvofPluginOut) const {
    QString effMode = m_interpolationMode;
    if (forIpc) {
        effMode = DirectHdrLauncher::effectiveInterpolationMode(
            m_interpolationMode, m_rifeAvailable, m_nvofAvailable, m_mvtoolsAvailable,
            qEnvironmentVariableIntValue("LUMA_DIRECT_HDR_VS_INTERP") == 1);
    } else if (effMode == QStringLiteral("rife") && m_rifeAvailable
               && qEnvironmentVariableIntValue("LUMA_ALLOW_EMBEDDED_RIFE") != 1) {
        effMode = QStringLiteral("oversample");
    }

    QString script;
    int concurrentFrames = 1;
    QString nvofPlugin;
    if (effMode == QStringLiteral("rife") && m_rifeAvailable) {
        script = shaderPath(QStringLiteral("luma_rife_interp.vpy"));
    } else if (effMode == QStringLiteral("nvof") && m_nvofAvailable) {
        script = shaderPath(QStringLiteral("luma_nvof_interp.vpy"));
        nvofPlugin = resolveNvofPluginPath();
    } else if (effMode == QStringLiteral("mvtools") && m_mvtoolsAvailable) {
        script = shaderPath(QStringLiteral("luma_mvtools_interp.vpy"));
        concurrentFrames = 2;
    }

    QString vfSpec;
    if (!script.isEmpty() && QFileInfo::exists(script)) {
        vfSpec = QStringLiteral("vapoursynth=%1:buffered-frames=2:concurrent-frames=%2:user-data=%3")
                     .arg(script)
                     .arg(concurrentFrames)
                     .arg(buildH273ColorUserData());
    } else if (effMode == QStringLiteral("rife") || effMode == QStringLiteral("nvof")
               || effMode == QStringLiteral("mvtools")) {
        script.clear();
        effMode = QStringLiteral("off");
    }

    if (effectiveModeOut) *effectiveModeOut = effMode;
    if (scriptOut) *scriptOut = script;
    if (vfSpecOut) *vfSpecOut = vfSpec;
    if (nvofPluginOut) *nvofPluginOut = nvofPlugin;
}

void MpvPlayerController::applyShaderPreset() {
    if (nativePlaybackSelected()) { m_native->shaderOverride.reset(); applyNativeRenderSettings(); return; }
    auto *tx = activeTransport();
    if (!tx || !tx->isAvailable()) return;
    const bool debandOn = (m_shaderPreset == QStringLiteral("artcnn")
                           || m_shaderPreset == QStringLiteral("artcnn-lite")
                           || m_shaderPreset == QStringLiteral("cunny")
                           || m_shaderPreset == QStringLiteral("chroma"));
    const bool neuralScale = (debandOn || m_shaderPreset == QStringLiteral("fsrcnnx"));
    if (tx->isIpcTransport()) {
        tx->setPropertyString("scale", neuralScale ? QStringLiteral("ewa_lanczos") : QStringLiteral("spline36"));
        tx->setPropertyBool("deband", debandOn);
        applyCustomShaders();
        m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
        return;
    }
    // Isolated Tier 2 OpenGL vo_gpu fallback scaling & dithering constraints.
    tx->setPropertyString("dscale", QString::fromLatin1(kEmbeddedDownscalingKernel));
    tx->setPropertyString("correct-downscaling", QStringLiteral("no"));
    tx->setPropertyString("scale-antiring", QStringLiteral("0.6"));
    tx->setPropertyString("cscale-antiring", QStringLiteral("0.6"));
    tx->setPropertyString("dither-depth", QStringLiteral("8"));
    tx->setPropertyString("dither", QStringLiteral("fruit"));
    tx->setPropertyString("sharpen", QStringLiteral("0"));
    tx->setPropertyString("scale", QString::fromLatin1(kEmbeddedScalingKernel));
    tx->setPropertyString("cscale", QString::fromLatin1(kEmbeddedChromaScalingKernel));
    tx->setPropertyString("deband", debandOn ? QStringLiteral("yes") : QStringLiteral("no"));

    applyCustomShaders();
}

void MpvPlayerController::applyInterpolationMode() {
    auto *tx = activeTransport();
    if (!tx || !tx->isAvailable()) return;

    QStringList baseVf;
    if (m_sourcePrimariesOverride != QStringLiteral("auto")) {
        baseVf << QStringLiteral("format=primaries=%1").arg(m_sourcePrimariesOverride);
    }
    auto composeVf = [&](const QString &extra) -> QString {
        QStringList all = baseVf;
        if (!extra.isEmpty()) all << extra;
        return all.join(QLatin1Char(','));
    };

    const bool ipc = tx->isIpcTransport();
    QString effInterp;
    QString script;
    QString vfSpec;
    QString nvofPlugin;
    resolveInterpolationSpec(ipc, &effInterp, &script, &vfSpec, &nvofPlugin);

    if (!ipc && m_interpolationMode == QStringLiteral("rife") && m_rifeAvailable
        && effInterp != QStringLiteral("rife")) {
        qInfo().noquote() << "[LumaCinema RIFE] embedded mode guarded (use Direct HDR for isolated ORT CUDA RIFE, or set LUMA_ALLOW_EMBEDDED_RIFE=1)";
        showOsd(QStringLiteral("RIFE 已回退为平滑补帧（当前设备性能不足/独立直出默认关闭）"));
    }

    if (effInterp == QStringLiteral("oversample")) {
        tx->setPropertyString("vf", composeVf(QString()));
        applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
        tx->setPropertyString("video-sync", QStringLiteral("display-resample"));
        if (!ipc) {
            double hz = 60.0;
            if (auto *scr = QGuiApplication::primaryScreen()) {
                const qreal r = scr->refreshRate();
                if (r >= 24.0 && r <= 360.0) {
                    const bool allowNative = qEnvironmentVariableIntValue("LUMA_OVERSAMPLE_NATIVE_HZ") == 1;
                    hz = (!allowNative && r > 65.0) ? 60.0 : r;
                }
            }
            tx->setPropertyString("display-fps-override", QString::number(hz, 'f', 2));
        }
        tx->setPropertyBool("interpolation", true);
        tx->setPropertyString("tscale", QStringLiteral("oversample"));
    } else if (!vfSpec.isEmpty()) {
        if (!nvofPlugin.isEmpty()) {
            qputenv("LUMA_NVOF_PLUGIN", nvofPlugin.toUtf8());
        }
        tx->setPropertyBool("interpolation", false);
        tx->setPropertyString("video-sync", QStringLiteral("audio"));
        if (!ipc) {
            tx->setPropertyString("display-fps-override", QStringLiteral("0"));
        }
        applyHwDecRouting(m_mediaInfo.value(QStringLiteral("videoCodec")).toString());
        tx->setPropertyString("vf", composeVf(vfSpec));
    } else {
        tx->setPropertyString("vf", composeVf(QString()));
        tx->setPropertyBool("interpolation", false);
        tx->setPropertyString("video-sync", QStringLiteral("audio"));
        if (!ipc) {
            tx->setPropertyString("display-fps-override", QStringLiteral("0"));
        }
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

    auto *tx = activeTransport();
    if (!tx || !tx->isAvailable()) return;
    if (tx->isIpcTransport()) {
        tx->setPropertyString("target-colorspace-hint", csHint);
    }
    tx->setPropertyString("icc-profile", iccProfile);
    if (iccProfile.isEmpty()) {
        tx->setPropertyString("target-prim", targetPrim);
        tx->setPropertyString("target-trc", targetTrc);
    }
    if (tx->isIpcTransport()) {
        m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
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
        sreq.highVramHeadroom = (!m_vulkan || (!m_vulkan->isSoftwareRasterizer() && (!m_vulkan->initialized() || m_vulkan->heavyAiAllowed())));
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
    if (auto *tx = activeTransport(); tx && tx->isAvailable() && tx->isIpcTransport()
        && !m_mediaInfo.value(QStringLiteral("isHdr")).toBool()) {
        tx->setPropertyBool("inverse-tone-mapping", enabled);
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

void MpvPlayerController::applyDiscoveredCustomShaders(const QStringList &found) {
    if (m_customShadersScanned) {
        m_customShadersScanned->store(true, std::memory_order_release);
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

void MpvPlayerController::refreshCustomShaders() {
    applyDiscoveredCustomShaders(scanCustomShadersDir(customShadersDir()));
}

void MpvPlayerController::refreshCustomShadersAsync() {
    const QString dirPath = customShadersDir();
    auto emitter = m_emitter;
    auto scanned = m_customShadersScanned;
    std::thread([emitter, scanned, dirPath]() {
        const QStringList found = scanCustomShadersDir(dirPath);
        if (scanned) {
            scanned->store(true, std::memory_order_release);
        }
        emitter->post([found](MpvPlayerController *self) {
            self->applyDiscoveredCustomShaders(found);
        });
    }).detach();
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
    auto *tx = activeTransport();
    if (!tx || !tx->isAvailable()) return;
    const ResolvedShaderChain resolved = resolveUnifiedShaderChain(tx->isIpcTransport());
    tx->setPropertyBool("linear-downscaling", resolved.linearDownscaling);
    tx->setPropertyString("glsl-shaders", resolved.shaderPaths.join(QLatin1Char(':')));
    if (tx->isIpcTransport()) {
        m_directLauncher->pushShaderOptsAsync(buildDirectShaderOpts());
    }
}


} // namespace luma
