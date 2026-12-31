#include "audio/dsp/CamillaDspManager.hpp"
#include "core/UrlSanitizer.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QRandomGenerator>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUuid>
#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <unistd.h>
#endif

namespace luma {

namespace {

class CamillaBridgeProxy final : public IExternalDspBridge {
public:
    explicit CamillaBridgeProxy(CamillaDspManager *mgr) : m_mgr(mgr) {}
    QString name() const override { return m_mgr ? m_mgr->name() : QStringLiteral("camilladsp"); }
    bool isConnected() const override { return m_mgr && m_mgr->isConnected(); }
    bool isActive() const override { return m_mgr && m_mgr->isActive(); }
    double reportedLatencyMs() const override { return m_mgr ? m_mgr->reportedLatencyMs() : 0.0; }
    QJsonObject toJson() const override { return m_mgr ? m_mgr->toJson() : QJsonObject{}; }

private:
    QPointer<CamillaDspManager> m_mgr;
};

QString formatNum(double v, int prec = 4) {
    return QString::number(v, 'f', prec);
}

bool isExecutableFile(const QString &path) {
    if (path.isEmpty()) return false;
    const QFileInfo fi(path);
    return fi.exists() && fi.isFile() && fi.isExecutable();
}

} // namespace

CamillaDspManager::CamillaDspManager(QObject *parent)
    : QObject(parent) {
    m_wsRetryTimer = new QTimer(this);
    m_wsRetryTimer->setInterval(200);
    connect(m_wsRetryTimer, &QTimer::timeout, this, &CamillaDspManager::startWebSocketConnect);

    m_pollTimer = new QTimer(this);
    m_pollTimer->setInterval(1500);
    connect(m_pollTimer, &QTimer::timeout, this, &CamillaDspManager::pollTelemetry);
    m_nodePrefix = QStringLiteral("luma-camilla-%1-%2").arg(QCoreApplication::applicationPid())
        .arg(QUuid::createUuid().toString(QUuid::Id128));
    m_routeTimer = new QTimer(this);
    m_routeTimer->setInterval(100);
    connect(m_routeTimer, &QTimer::timeout, this, [this] {
        const auto route = m_route.poll();
        m_status.routeTargetAvailable = route.targetAvailable;
        const bool ready = route.ready && m_status.wsConnected && m_proc && m_proc->state() == QProcess::Running;
        if (!route.error.isEmpty() || (!ready && m_routeElapsed.elapsed() > 5000)) {
            m_failedYaml = m_runningYaml;
            const QString error = route.error.isEmpty() ? QStringLiteral("Timed out confirming CamillaDSP PipeWire route") : route.error;
            stop(false);
            m_status.lastError = error;
            m_status.stateString = QStringLiteral("error");
            emit processError(error);
            emitStatus();
            return;
        }
        if (m_status.active != ready) {
            m_status.active = ready;
            m_status.routeTarget = route.targetName;
            m_status.stateString = ready ? QStringLiteral("running") : QStringLiteral("connecting");
            emit latencyChanged(reportedLatencyMs());
            emitStatus();
        }
    });
}

CamillaDspManager::~CamillaDspManager() {
    stop(true);
}

std::shared_ptr<IExternalDspBridge> CamillaDspManager::asExternalBridge() {
    return std::make_shared<CamillaBridgeProxy>(this);
}

QString CamillaDspManager::escapeYamlSingleQuoted(const QString &raw) {
    QString out = raw;
    out.remove(QLatin1Char('\0'));
    out.remove(QLatin1Char('\r'));
    out.remove(QLatin1Char('\n'));
    out.replace(QLatin1Char('\''), QStringLiteral("''"));
    return out;
}

QString CamillaDspManager::normalizeAlsaFormatV4(const QString &raw) {
    const QString up = raw.trimmed().toUpper();
    if (up.isEmpty() || up == QStringLiteral("S32LE") || up == QStringLiteral("S32_LE")) {
        return QStringLiteral("S32_LE");
    }
    if (up == QStringLiteral("S16LE") || up == QStringLiteral("S16_LE")) {
        return QStringLiteral("S16_LE");
    }
    if (up == QStringLiteral("S24LE3") || up == QStringLiteral("S24_3_LE")) {
        return QStringLiteral("S24_3_LE");
    }
    if (up == QStringLiteral("S24LE") || up == QStringLiteral("S24_4_LE") || up == QStringLiteral("S24_LE")) {
        return QStringLiteral("S24_4_LE");
    }
    if (up == QStringLiteral("FLOAT32LE") || up == QStringLiteral("F32LE") || up == QStringLiteral("F32_LE")) {
        return QStringLiteral("F32_LE");
    }
    if (up == QStringLiteral("FLOAT64LE") || up == QStringLiteral("F64LE") || up == QStringLiteral("F64_LE")) {
        return QStringLiteral("F64_LE");
    }
    return raw.trimmed();
}

QString CamillaDspManager::discoverBinaryPath(const QString &appDirOverride) {
    const QString envBin = qEnvironmentVariable("LUMA_CAMILLADSP_BIN").trimmed();
    if (isExecutableFile(envBin)) {
        return QFileInfo(envBin).canonicalFilePath();
    }

    const QString appDir = !appDirOverride.trimmed().isEmpty()
                               ? appDirOverride.trimmed()
                               : (QCoreApplication::instance() ? QCoreApplication::applicationDirPath() : QString());

    QStringList candidates;
    if (!appDir.isEmpty()) {
        candidates << (appDir + QStringLiteral("/luma-camilladsp"))
                   << (appDir + QStringLiteral("/camilladsp"))
                   << (appDir + QStringLiteral("/../libexec/lumacinema/luma-camilladsp"))
                   << (appDir + QStringLiteral("/../lib/lumacinema/luma-camilladsp"))
                   << (appDir + QStringLiteral("/../lib64/lumacinema/luma-camilladsp"));
    }
    candidates << QStringLiteral("/usr/libexec/lumacinema/luma-camilladsp")
               << QStringLiteral("/usr/lib/lumacinema/luma-camilladsp")
               << QStringLiteral("/usr/lib64/lumacinema/luma-camilladsp")
               << QStringLiteral("/usr/local/libexec/lumacinema/luma-camilladsp")
               << QStringLiteral("/usr/local/lib/lumacinema/luma-camilladsp")
               << QStringLiteral("/app/libexec/lumacinema/luma-camilladsp")
               << QStringLiteral("/app/lib/lumacinema/luma-camilladsp");

    for (const QString &cand : candidates) {
        if (isExecutableFile(cand)) {
            return QFileInfo(cand).canonicalFilePath();
        }
    }

    const QString sysBin = QStandardPaths::findExecutable(QStringLiteral("camilladsp"));
    if (isExecutableFile(sysBin)) {
        return QFileInfo(sysBin).canonicalFilePath();
    }
    return {};
}

CamillaBinaryProbeResult CamillaDspManager::probeBinarySnapshot(const QString &appDirOverride,
                                                                const QString &previousIdentity,
                                                                bool *unchangedOut) {
    CamillaBinaryProbeResult result;
    const QString bin = discoverBinaryPath(appDirOverride);
    const QFileInfo info(bin);
    result.identity = bin + QString::number(info.size()) + QString::number(info.lastModified().toMSecsSinceEpoch());
    if (!previousIdentity.isEmpty() && result.identity == previousIdentity) {
        if (unchangedOut) *unchangedOut = true;
        return result;
    }
    if (unchangedOut) *unchangedOut = false;
    result.binaryPath = bin;
    result.available = false;
    result.lastError = QStringLiteral("CamillaDSP binary not found; using in-graph DSP");
    if (!bin.isEmpty()) {
        QProcess process;
        process.start(bin, {QStringLiteral("--help")});
        if (process.waitForFinished(800) && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0) {
            const QString help = QString::fromUtf8(process.readAllStandardOutput());
            result.versionString = help.section(QLatin1Char('\n'), 0, 0).trimmed();
            result.available = help.contains(QRegularExpression(QStringLiteral("^Capture: [^\r\n]*\\bPipeWire\\b"), QRegularExpression::MultilineOption))
                && help.contains(QRegularExpression(QStringLiteral("^Playback: [^\r\n]*\\bPipeWire\\b"), QRegularExpression::MultilineOption))
                && help.contains(QRegularExpression(QStringLiteral("^Built with features: [^\r\n]*\\bwebsocket\\b"), QRegularExpression::MultilineOption));
            result.lastError = result.available ? QString() : QStringLiteral("CamillaDSP requires PipeWire capture/playback and websocket support");
        } else {
            process.kill();
            process.waitForFinished(250);
            result.lastError = QStringLiteral("CamillaDSP capability probe failed or timed out");
        }
    }
    return result;
}

bool CamillaDspManager::applyBinaryProbeResult(const CamillaBinaryProbeResult &result) {
    if (!result.identity.isEmpty() && result.identity == m_probeIdentity) {
        return m_status.available;
    }
    m_probeIdentity = result.identity;
    m_status.binaryPath = result.binaryPath;
    m_status.available = result.available;
    m_status.versionString = result.versionString;
    m_status.lastError = result.lastError;
    emitStatus();
    return m_status.available;
}

bool CamillaDspManager::probeBinary(const QString &appDirOverride) {
    bool unchanged = false;
    const CamillaBinaryProbeResult result = probeBinarySnapshot(appDirOverride, m_probeIdentity, &unchanged);
    if (unchanged) {
        return m_status.available;
    }
    return applyBinaryProbeResult(result);
}

void CamillaDspManager::setEnabled(bool enabled) {
    if (m_enabled == enabled) return;
    m_enabled = enabled;
    m_failedYaml.clear();
    if (!m_enabled) {
        stop(false);
    } else if (!m_status.suspendedForBypass && m_hasLastConfig) {
        applyAndStart(m_lastDsp, m_lastBackend);
    }
    emitStatus();
}

double CamillaDspManager::computeGroupDelayMs(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend) {
    const uint32_t fs = std::clamp<uint32_t>(backend.sampleRateHz ? backend.sampleRateHz : 48000u, 8000u, 384000u);
    const uint32_t chunk = std::clamp<uint32_t>(backend.chunkSize ? backend.chunkSize : 1024u, 64u, 16384u);
    const uint32_t qLim = std::clamp<uint32_t>(backend.queueLimit ? backend.queueLimit : 2u, 1u, 16u);

    // PipeWire/ALSA capture + playback buffering: (chunksize * queuelimit) + 1 processing chunk
    double delayMs = (static_cast<double>(chunk) * static_cast<double>(qLim + 1u) * 1000.0) / static_cast<double>(fs);

    if (!dsp.bypass) {
        if (dsp.fir.enabled && dsp.fir.measuredTaps > 0) {
            delayMs += dsp.fir.estimatedGroupDelayMs(fs);
        }
        if (dsp.resampler.mode == ResamplerMode::SoXR) {
            delayMs += dsp.resampler.linearPhase ? 6.0 : 1.5;
        }
        if (dsp.truePeakLimiter) {
            delayMs += 2.0;
        }
    }
    return delayMs;
}

QString CamillaDspManager::generateConfigYaml(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend) {
    const uint32_t outRate = std::clamp<uint32_t>(
        (dsp.resampler.targetSampleRateHz >= 8000u)
            ? dsp.resampler.targetSampleRateHz
            : (backend.sampleRateHz ? backend.sampleRateHz : 48000u),
        8000u, 384000u);
    const uint32_t capRate = std::clamp<uint32_t>(
        backend.captureSampleRateHz ? backend.captureSampleRateHz : outRate,
        8000u, 384000u);
    const uint32_t channels = std::clamp<uint32_t>(backend.channels ? backend.channels : 2u, 1u, 8u);
    const uint32_t chunkSize = std::clamp<uint32_t>(backend.chunkSize ? backend.chunkSize : 1024u, 64u, 16384u);
    const uint32_t queueLimit = std::clamp<uint32_t>(backend.queueLimit ? backend.queueLimit : 2u, 1u, 16u);
    const QString capNode = backend.captureNodeName.trimmed().isEmpty()
                                ? QStringLiteral("luma-camilladsp-in")
                                : backend.captureNodeName.trimmed();

    QString yaml;
    yaml.reserve(4096);
    yaml += QStringLiteral("# Auto-generated by LumaCinema CamillaDspManager (CamillaDSP v3/v4 YAML)\n");
    yaml += QStringLiteral("devices:\n");
    yaml += QStringLiteral("  samplerate: %1\n").arg(outRate);
    yaml += QStringLiteral("  chunksize: %1\n").arg(chunkSize);
    yaml += QStringLiteral("  queuelimit: %1\n").arg(queueLimit);

    const bool needResample = (capRate != outRate) || backend.enableRateAdjust;
    if (backend.enableRateAdjust) {
        yaml += QStringLiteral("  enable_rate_adjust: true\n");
    }
    if (needResample) {
        yaml += QStringLiteral("  capture_samplerate: %1\n").arg(capRate);
        yaml += QStringLiteral("  resampler:\n");
        if (dsp.resampler.mode == ResamplerMode::SoXR) {
            yaml += QStringLiteral("    type: AsyncSinc\n");
            yaml += QStringLiteral("    profile: %1\n")
                        .arg(dsp.resampler.precision >= 28 ? QStringLiteral("Accurate") : QStringLiteral("Balanced"));
        } else {
            yaml += QStringLiteral("    type: AsyncPoly\n");
            yaml += QStringLiteral("    interpolation: Cubic\n");
        }
    }

    // Capture device
    const QString alsaFmtV4 = normalizeAlsaFormatV4(backend.alsaFormat);
    yaml += QStringLiteral("  capture:\n");
    if (backend.captureBackend == CamillaCaptureBackend::PipeWire) {
        yaml += QStringLiteral("    type: PipeWire\n");
        yaml += QStringLiteral("    channels: %1\n").arg(channels);
        yaml += QStringLiteral("    node_name: '%1'\n").arg(escapeYamlSingleQuoted(capNode));
        yaml += QStringLiteral("    node_description: 'LumaCinema CamillaDSP Input'\n");
        yaml += QStringLiteral("    node_group_name: 'lumacinema-dsp'\n");
    } else {
        yaml += QStringLiteral("    type: Alsa\n");
        yaml += QStringLiteral("    channels: %1\n").arg(channels);
        yaml += QStringLiteral("    device: 'hw:Loopback,1,0'\n");
        yaml += QStringLiteral("    format: %1\n").arg(escapeYamlSingleQuoted(alsaFmtV4));
    }

    // Playback device
    yaml += QStringLiteral("  playback:\n");
    if (backend.playbackBackend == AudioBackendKind::AlsaExclusive && !backend.playbackTarget.trimmed().isEmpty()) {
        QString alsaDev = backend.playbackTarget.trimmed();
        if (alsaDev.startsWith(QStringLiteral("alsa/"))) {
            alsaDev = alsaDev.mid(5);
        }
        yaml += QStringLiteral("    type: Alsa\n");
        yaml += QStringLiteral("    channels: %1\n").arg(channels);
        yaml += QStringLiteral("    device: '%1'\n").arg(escapeYamlSingleQuoted(alsaDev));
        yaml += QStringLiteral("    format: %1\n").arg(escapeYamlSingleQuoted(alsaFmtV4));
    } else {
        yaml += QStringLiteral("    type: PipeWire\n");
        yaml += QStringLiteral("    channels: %1\n").arg(channels);
        yaml += QStringLiteral("    node_name: '%1'\n").arg(escapeYamlSingleQuoted(backend.playbackNodeName));
        yaml += QStringLiteral("    node_description: 'LumaCinema CamillaDSP Output'\n");
        yaml += QStringLiteral("    node_group_name: 'lumacinema-dsp'\n");
        QString pwTarget = backend.playbackTarget.trimmed();
        if (pwTarget.startsWith(QStringLiteral("pipewire/"))) {
            pwTarget = pwTarget.mid(9);
        }
        if (!pwTarget.isEmpty() && pwTarget != QStringLiteral("auto")) {
            // CamillaDSP v4 PipeWire playback key is `autoconnect_to` (NOT `target_node`)
            yaml += QStringLiteral("    autoconnect_to: '%1'\n").arg(escapeYamlSingleQuoted(pwTarget));
        }
    }

    // Compute auto preamp headroom
    double maxPosGain = 0.0;
    if (!dsp.bypass && dsp.peqEnabled) {
        for (const auto &b : dsp.peqBands) {
            if (b.enabled && b.gainDb > maxPosGain) {
                maxPosGain = b.gainDb;
            }
        }
    }
    if (!dsp.bypass && dsp.dialogueBoostDb > 0.1) {
        maxPosGain = std::max(maxPosGain, dsp.dialogueBoostDb);
    }
    double effectivePreamp = dsp.preampDb;
    if (dsp.autoPreampHeadroom && maxPosGain > 0.1) {
        effectivePreamp = std::min(effectivePreamp, -maxPosGain - 0.5);
    }
    effectivePreamp = std::clamp(effectivePreamp, -24.0, 12.0);

    QStringList filterDefs;
    QStringList processorDefs;
    QStringList allChannelFilters;
    QStringList firLeftFilters;
    QStringList firRightFilters;

    if (!dsp.bypass) {
        if (std::abs(effectivePreamp) > 0.05) {
            filterDefs << QStringLiteral(
                "  luma_preamp:\n"
                "    type: Gain\n"
                "    parameters:\n"
                "      gain: %1\n"
                "      inverted: false\n")
                              .arg(formatNum(effectivePreamp, 2));
            allChannelFilters << QStringLiteral("luma_preamp");
        }

        // 10+ Band Parametric EQ / AutoEQ
        if (dsp.peqEnabled) {
            int idx = 0;
            for (const auto &b : dsp.peqBands) {
                if (!b.enabled) continue;
                const double freq = std::clamp(b.freqHz, 10.0, static_cast<double>(outRate) * 0.47);
                const double q = std::clamp(b.q, 0.1, 24.0);
                const double gain = std::clamp(b.gainDb, -24.0, 24.0);
                const QString fname = QStringLiteral("luma_peq_%1").arg(++idx);
                QString btype = QStringLiteral("Peaking");
                bool usesGain = true;
                switch (b.type) {
                case PeqFilterType::Peak: btype = QStringLiteral("Peaking"); break;
                case PeqFilterType::LowShelf: btype = QStringLiteral("Lowshelf"); break;
                case PeqFilterType::HighShelf: btype = QStringLiteral("Highshelf"); break;
                case PeqFilterType::LowPass: btype = QStringLiteral("Lowpass"); usesGain = false; break;
                case PeqFilterType::HighPass: btype = QStringLiteral("Highpass"); usesGain = false; break;
                }
                if (usesGain && std::abs(gain) < 0.05) {
                    --idx;
                    continue;
                }
                QString def = QStringLiteral(
                    "  %1:\n"
                    "    type: Biquad\n"
                    "    parameters:\n"
                    "      type: %2\n"
                    "      freq: %3\n"
                    "      q: %4\n")
                                  .arg(fname, btype, formatNum(freq, 2), formatNum(q, 4));
                if (usesGain) {
                    def += QStringLiteral("      gain: %1\n").arg(formatNum(gain, 2));
                }
                filterDefs << def;
                allChannelFilters << fname;
            }
        }

        // Night Mode / Dialogue Boost
        if (dsp.nightMode || dsp.dialogueBoostDb > 0.1) {
            const double vocalGain = dsp.nightMode ? std::max(2.5, dsp.dialogueBoostDb) : dsp.dialogueBoostDb;
            if (dsp.nightMode) {
                filterDefs << QStringLiteral(
                    "  luma_night_hpf:\n"
                    "    type: Biquad\n"
                    "    parameters:\n"
                    "      type: Highpass\n"
                    "      freq: 42.0\n"
                    "      q: 0.7071\n");
                allChannelFilters << QStringLiteral("luma_night_hpf");
            }
            if (vocalGain > 0.1) {
                filterDefs << QStringLiteral(
                    "  luma_dialogue:\n"
                    "    type: Biquad\n"
                    "    parameters:\n"
                    "      type: Peaking\n"
                    "      freq: 2250.0\n"
                    "      q: 0.90\n"
                    "      gain: %1\n")
                                  .arg(formatNum(std::clamp(vocalGain, 0.0, 12.0), 2));
                allChannelFilters << QStringLiteral("luma_dialogue");
            }
            if (dsp.nightMode && channels >= 2u) {
                // CamillaDSP v3/v4: Compressor MUST live under top-level `processors:`, never `filters:`!
                processorDefs << QStringLiteral(
                    "  luma_night_comp:\n"
                    "    type: Compressor\n"
                    "    parameters:\n"
                    "      channels: %1\n"
                    "      monitor_channels: [0, 1]\n"
                    "      process_channels: [0, 1]\n"
                    "      attack: 0.015\n"
                    "      release: 0.180\n"
                    "      threshold: -20.0\n"
                    "      factor: 3.5\n"
                    "      makeup_gain: 3.5\n"
                    "      soft_clip: true\n")
                                     .arg(channels);
            }
        }

        // REW / AutoEQ WAV FIR Convolution (up to 131k taps, partitioned FFT inside CamillaDSP)
        if (dsp.fir.enabled && !dsp.fir.impulsePath.trimmed().isEmpty()) {
            const QString escWav = escapeYamlSingleQuoted(dsp.fir.impulsePath.trimmed());
            const int rightChannelIdx = (dsp.fir.measuredChannels >= 2u) ? 1 : 0;
            filterDefs << QStringLiteral(
                "  luma_fir_l:\n"
                "    type: Conv\n"
                "    parameters:\n"
                "      type: Wav\n"
                "      filename: '%1'\n"
                "      channel: 0\n")
                              .arg(escWav);
            firLeftFilters << QStringLiteral("luma_fir_l");
            if (channels >= 2u) {
                filterDefs << QStringLiteral(
                    "  luma_fir_r:\n"
                    "    type: Conv\n"
                    "    parameters:\n"
                    "      type: Wav\n"
                    "      filename: '%1'\n"
                    "      channel: %2\n")
                                  .arg(escWav)
                                  .arg(rightChannelIdx);
                firRightFilters << QStringLiteral("luma_fir_r");
            }
        }

        // True Peak / Hard Clip Limiter guardrail
        if (dsp.truePeakLimiter) {
            const double ceilDb = std::clamp(dsp.truePeakCeilingDbfs, -6.0, -0.1);
            filterDefs << QStringLiteral(
                "  luma_limiter:\n"
                "    type: Limiter\n"
                "    parameters:\n"
                "      soft_clip: true\n"
                "      clip_limit: %1\n")
                              .arg(formatNum(ceilDb, 2));
            allChannelFilters << QStringLiteral("luma_limiter");
        }
    }

    if (!filterDefs.isEmpty()) {
        yaml += QStringLiteral("\nfilters:\n");
        for (const QString &def : filterDefs) {
            yaml += def;
        }
    }
    if (!processorDefs.isEmpty()) {
        yaml += QStringLiteral("\nprocessors:\n");
        for (const QString &def : processorDefs) {
            yaml += def;
        }
    }

    // Crossfeed stereo mixer (gentle acoustic crossfeed matrix when headphone spatial active)
    const bool useCrossfeedMixer = !dsp.bypass && channels == 2u
                                && (dsp.spatial == SpatialMode::Bs2b || dsp.spatial == SpatialMode::SofaHrtf);
    if (useCrossfeedMixer) {
        yaml += QStringLiteral(
            "\nmixers:\n"
            "  luma_crossfeed:\n"
            "    channels:\n"
            "      in: 2\n"
            "      out: 2\n"
            "    mapping:\n"
            "      - dest: 0\n"
            "        sources:\n"
            "          - channel: 0\n"
            "            gain: -1.5\n"
            "            inverted: false\n"
            "          - channel: 1\n"
            "            gain: -11.5\n"
            "            inverted: false\n"
            "      - dest: 1\n"
            "        sources:\n"
            "          - channel: 1\n"
            "            gain: -1.5\n"
            "            inverted: false\n"
            "          - channel: 0\n"
            "            gain: -11.5\n"
            "            inverted: false\n");
    }

    // Pipeline stage graph
    const bool hasProcessor = (!dsp.bypass && dsp.nightMode && channels >= 2u);
    const bool emptyPipeline = !useCrossfeedMixer && firLeftFilters.isEmpty()
                            && allChannelFilters.isEmpty() && !hasProcessor;
    if (emptyPipeline) {
        yaml += QStringLiteral("\npipeline: []\n");
        return yaml;
    }

    yaml += QStringLiteral("\npipeline:\n");
    if (useCrossfeedMixer) {
        yaml += QStringLiteral(
            "  - type: Mixer\n"
            "    name: luma_crossfeed\n");
    }
    if (!firLeftFilters.isEmpty()) {
        yaml += QStringLiteral(
            "  - type: Filter\n"
            "    channels: [0]\n"
            "    names:\n"
            "      - luma_fir_l\n");
    }
    if (!firRightFilters.isEmpty()) {
        yaml += QStringLiteral(
            "  - type: Filter\n"
            "    channels: [1]\n"
            "    names:\n"
            "      - luma_fir_r\n");
    }
    if (!allChannelFilters.isEmpty()) {
        QStringList chNums;
        for (uint32_t c = 0; c < channels; ++c) {
            chNums << QString::number(c);
        }
        yaml += QStringLiteral("  - type: Filter\n");
        yaml += QStringLiteral("    channels: [%1]\n").arg(chNums.join(QStringLiteral(", ")));
        yaml += QStringLiteral("    names:\n");
        for (const QString &fn : allChannelFilters) {
            yaml += QStringLiteral("      - %1\n").arg(fn);
        }
    }
    if (hasProcessor) {
        yaml += QStringLiteral(
            "  - type: Processor\n"
            "    name: luma_night_comp\n");
    }
    return yaml;
}

quint16 CamillaDspManager::pickEphemeralLoopbackPort() {
    QTcpServer srv;
    if (srv.listen(QHostAddress::LocalHost, 0)) {
        const quint16 port = srv.serverPort();
        srv.close();
        return port;
    }
    return 0;
}

bool CamillaDspManager::writePrivateFile0600(const QString &path, const QByteArray &data) {
#ifdef Q_OS_UNIX
    const QByteArray utf8 = path.toUtf8();
    ::unlink(utf8.constData());
    const int fd = ::open(utf8.constData(), O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    qint64 written = 0;
    while (written < data.size()) {
        const ssize_t n = ::write(fd, data.constData() + written, static_cast<size_t>(data.size() - written));
        if (n <= 0) {
            ::close(fd);
            ::unlink(utf8.constData());
            return false;
        }
        written += n;
    }
    ::close(fd);
    return true;
#else
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    return f.write(data) == data.size();
#endif
}

void CamillaDspManager::cleanupConfigFile() {
    if (!m_status.configPath.isEmpty()) {
        QFile::remove(m_status.configPath);
        m_status.configPath.clear();
    }
}

bool CamillaDspManager::applyAndStart(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend) {
    m_lastDsp = dsp;
    m_lastBackend = backend;
    m_hasLastConfig = true;

    if (!m_enabled || m_status.suspendedForBypass || dsp.bypass) {
        stop(false);
        return false;
    }

    if (!m_status.available && !probeBinary()) {
        emitStatus();
        return false;
    }
    CamillaBackendConfig routedBackend = backend;
    routedBackend.captureNodeName = m_nodePrefix + QStringLiteral("-capture");
    routedBackend.playbackNodeName = m_nodePrefix + QStringLiteral("-playback");
    routedBackend.playbackTarget.clear();
    const QString yaml = generateConfigYaml(dsp, routedBackend);
    const QString key = yaml + backend.playbackTarget;
    if (key == m_failedYaml) return false;
    const double delayMs = computeGroupDelayMs(dsp, backend);
    const bool delayChanged = std::abs(delayMs - m_status.computedGroupDelayMs) > 0.05;
    m_status.computedGroupDelayMs = delayMs;

    if (m_proc && m_proc->state() != QProcess::NotRunning && m_runningYaml == key) return true;

    stop(false);
    m_runningYaml = key;
    if (backend.captureBackend != CamillaCaptureBackend::PipeWire
        || backend.playbackBackend != AudioBackendKind::PipeWire
        || !m_route.start(backend.channels, backend.sampleRateHz, backend.playbackTarget,
                          routedBackend.captureNodeName, routedBackend.playbackNodeName)) {
        m_failedYaml = key;
        m_route.stop();
        m_status.lastError = QStringLiteral("Unable to create managed PipeWire Sink/Source route");
        emitStatus();
        return false;
    }
    const auto route = m_route.poll();
    m_status.captureNodeName = route.sinkName;
    m_status.routeSource = route.sourceName;

    const quint16 port = pickEphemeralLoopbackPort();
    if (port == 0) {
        m_failedYaml = key;
        m_route.stop();
        m_status.lastError = QStringLiteral("Failed to allocate loopback port for CamillaDSP WebSocket");
        emit processError(m_status.lastError);
        emitStatus();
        return false;
    }

    const QString runtimeDir = UrlSanitizer::privateRuntimeDir();
    QDir().mkpath(runtimeDir);
    const QString cfgPath = runtimeDir + QStringLiteral("/lumacinema-camilladsp-%1-%2.yml")
                                             .arg(QCoreApplication::applicationPid())
                                             .arg(++m_launchGen);
    if (!writePrivateFile0600(cfgPath, yaml.toUtf8())) {
        m_failedYaml = key;
        m_route.stop();
        m_status.lastError = QStringLiteral("Failed to write private 0600 CamillaDSP config YAML");
        emit processError(m_status.lastError);
        emitStatus();
        return false;
    }

    m_status.configPath = cfgPath;
    m_status.wsPort = port;
    m_status.lastError.clear();
    m_status.stateString = QStringLiteral("starting");

    m_proc = new QProcess(this);
    m_proc->setProcessChannelMode(QProcess::SeparateChannels);

    connect(m_proc, &QProcess::finished, this, [this](int exitCode, QProcess::ExitStatus exitStatus) {
        m_status.routeTargetAvailable = m_route.poll().targetAvailable;
        m_failedYaml = m_runningYaml;
        m_routeTimer->stop();
        m_route.stop();
        m_wsRetryTimer->stop();
        m_pollTimer->stop();
        resetWebSocket();
        QString errOut;
        if (m_proc) {
            errOut = QString::fromUtf8(m_proc->readAllStandardError()).trimmed();
            m_proc->deleteLater();
            m_proc = nullptr;
        }
        cleanupConfigFile();
        m_status.running = false;
        m_status.active = false;
        m_status.wsConnected = false;
        m_status.wsPort = 0;
        m_status.stateString = m_status.suspendedForBypass ? QStringLiteral("bypassed") : QStringLiteral("stopped");
        if (exitStatus != QProcess::NormalExit || exitCode != 0) {
            m_status.lastError = errOut.isEmpty()
                                     ? QStringLiteral("CamillaDSP exited with code %1").arg(exitCode)
                                     : errOut.section(QLatin1Char('\n'), -2).trimmed();
            emit processError(m_status.lastError);
        }
        emit latencyChanged(0.0);
        emitStatus();
    });

    connect(m_proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError err) {
        if (err == QProcess::FailedToStart) {
            m_failedYaml = m_runningYaml;
            m_routeTimer->stop();
            m_route.stop();
            m_wsRetryTimer->stop();
            m_pollTimer->stop();
            resetWebSocket();
            cleanupConfigFile();
            if (m_proc) {
                m_proc->deleteLater();
                m_proc = nullptr;
            }
            m_status.running = false;
            m_status.active = false;
            m_status.lastError = QStringLiteral("Failed to launch CamillaDSP (%1)").arg(m_status.binaryPath);
            m_status.stateString = QStringLiteral("error");
            emit processError(m_status.lastError);
            emit latencyChanged(0.0);
            emitStatus();
        }
    });

    const QStringList args{
        QStringLiteral("-p"), QString::number(port),
        QStringLiteral("-a"), QStringLiteral("127.0.0.1"),
        cfgPath,
    };
    m_proc->start(m_status.binaryPath, args);
    m_status.running = true;
    m_status.active = false;
    m_status.stateString = QStringLiteral("connecting");
    m_wsRetryTimer->start();
    m_routeElapsed.start();
    m_routeTimer->start();
    if (delayChanged) emit latencyChanged(m_status.computedGroupDelayMs);
    emitStatus();
    return true;
}

void CamillaDspManager::setBypassSuspended(bool suspended) {
    if (m_status.suspendedForBypass == suspended) return;
    m_status.suspendedForBypass = suspended;
    if (suspended) {
        // Synchronously tear down CamillaDSP sidecar so ALSA hardware / PipeWire graph is completely free!
        stop(true);
        m_status.stateString = QStringLiteral("bypassed");
        emit latencyChanged(0.0);
        emitStatus();
    } else if (m_enabled && m_hasLastConfig && !m_lastDsp.bypass) {
        applyAndStart(m_lastDsp, m_lastBackend);
    } else {
        m_status.stateString = QStringLiteral("inactive");
        emitStatus();
    }
}

void CamillaDspManager::stop(bool waitSynchronously) {
    m_routeTimer->stop();
    m_route.stop();
    m_runningYaml.clear();
    m_wsRetryTimer->stop();
    m_pollTimer->stop();
    if (m_status.wsConnected) {
        sendWebSocketJson(QByteArrayLiteral("\"Stop\""));
    }
    resetWebSocket();

    if (m_proc) {
        if (waitSynchronously) {
            m_proc->disconnect(this);
            m_proc->terminate();
            if (!m_proc->waitForFinished(600)) {
                m_proc->kill();
                m_proc->waitForFinished(250);
            }
            m_proc->deleteLater();
            m_proc = nullptr;
            cleanupConfigFile();
        } else {
            QProcess *proc = m_proc;
            m_proc->disconnect(this);
            m_proc = nullptr;
            const QString oldCfg = m_status.configPath;
            m_status.configPath.clear();

            // Track detached stopping process so stop(true) / ~CamillaDspManager() reaps it
            // cleanly with zero orphan processes or leaked 0600 YAML files!
            m_stoppingProcs.append(StoppingProcess{QPointer<QProcess>(proc), oldCfg});
            proc->terminate();
            connect(proc, &QProcess::finished, this, [this, proc, oldCfg]() {
                if (!oldCfg.isEmpty()) QFile::remove(oldCfg);
                m_stoppingProcs.erase(
                    std::remove_if(m_stoppingProcs.begin(), m_stoppingProcs.end(),
                                   [proc](const StoppingProcess &sp) { return sp.proc == proc || sp.proc.isNull(); }),
                    m_stoppingProcs.end());
                proc->deleteLater();
            });
            QTimer::singleShot(900, proc, [proc]() {
                if (proc->state() != QProcess::NotRunning) {
                    proc->kill();
                }
            });
        }
    } else {
        cleanupConfigFile();
    }

    if (waitSynchronously) {
        // Reap any previously detached non-blocking stop() children synchronously on teardown!
        const auto pending = m_stoppingProcs;
        m_stoppingProcs.clear();
        for (const auto &sp : pending) {
            if (QProcess *p = sp.proc.data()) {
                p->disconnect(this);
                if (p->state() != QProcess::NotRunning) {
                    p->terminate();
                    if (!p->waitForFinished(400)) {
                        p->kill();
                        p->waitForFinished(200);
                    }
                }
                p->deleteLater();
            }
            if (!sp.configPath.isEmpty()) {
                QFile::remove(sp.configPath);
            }
        }
    }

    const bool wasActive = m_status.running || m_status.active;
    m_status.running = false;
    m_status.active = false;
    m_status.wsConnected = false;
    m_status.wsPort = 0;
    m_status.processingLoadPct = 0.0;
    m_status.bufferLevelFrames = 0;
    m_status.stateString = m_status.suspendedForBypass ? QStringLiteral("bypassed") : QStringLiteral("inactive");
    if (wasActive) {
        emit latencyChanged(0.0);
        emitStatus();
    }
}

// --- Lightweight RFC 6455 WebSocket Client over QTcpSocket ---

QByteArray CamillaDspManager::buildWebSocketTextFrame(const QByteArray &payload, const uint8_t maskKey[4]) {
    QByteArray frame;
    const uint64_t len = static_cast<uint64_t>(payload.size());
    frame.reserve(static_cast<int>(len + 14));
    frame.append(static_cast<char>(0x81)); // FIN=1, opcode=0x1 (text)
    if (len < 126u) {
        frame.append(static_cast<char>(0x80u | static_cast<uint8_t>(len)));
    } else if (len <= 0xFFFFu) {
        frame.append(static_cast<char>(0x80u | 126u));
        frame.append(static_cast<char>((len >> 8) & 0xFFu));
        frame.append(static_cast<char>(len & 0xFFu));
    } else {
        frame.append(static_cast<char>(0x80u | 127u));
        for (int shift = 56; shift >= 0; shift -= 8) {
            frame.append(static_cast<char>((len >> shift) & 0xFFu));
        }
    }
    for (int i = 0; i < 4; ++i) {
        frame.append(static_cast<char>(maskKey[i]));
    }
    for (int i = 0; i < payload.size(); ++i) {
        frame.append(static_cast<char>(static_cast<uint8_t>(payload.at(i)) ^ maskKey[i & 3]));
    }
    return frame;
}

bool CamillaDspManager::tryParseWebSocketFrame(QByteArray &inBuffer, uint8_t *opcodeOut, QByteArray *payloadOut) {
    if (inBuffer.size() < 2) return false;
    const auto *b = reinterpret_cast<const uint8_t *>(inBuffer.constData());
    const uint8_t opcode = b[0] & 0x0Fu;
    const bool masked = (b[1] & 0x80u) != 0;
    uint64_t payloadLen = b[1] & 0x7Fu;
    qsizetype pos = 2;

    if (payloadLen == 126u) {
        if (inBuffer.size() < pos + 2) return false;
        payloadLen = (static_cast<uint64_t>(b[pos]) << 8) | static_cast<uint64_t>(b[pos + 1]);
        pos += 2;
    } else if (payloadLen == 127u) {
        if (inBuffer.size() < pos + 8) return false;
        payloadLen = 0;
        for (int i = 0; i < 8; ++i) {
            payloadLen = (payloadLen << 8) | static_cast<uint64_t>(b[pos + i]);
        }
        pos += 8;
    }
    if (payloadLen > 4u * 1024u * 1024u) {
        inBuffer.clear();
        return false;
    }
    const qsizetype maskBytes = masked ? 4 : 0;
    const qsizetype totalLen = pos + maskBytes + static_cast<qsizetype>(payloadLen);
    if (inBuffer.size() < totalLen) return false;

    uint8_t mask[4]{0, 0, 0, 0};
    if (masked) {
        std::memcpy(mask, b + pos, 4);
        pos += 4;
    }

    QByteArray out = inBuffer.mid(pos, static_cast<qsizetype>(payloadLen));
    if (masked) {
        for (qsizetype i = 0; i < out.size(); ++i) {
            out[i] = static_cast<char>(static_cast<uint8_t>(out[i]) ^ mask[i & 3]);
        }
    }
    inBuffer.remove(0, totalLen);

    if (opcodeOut) *opcodeOut = opcode;
    if (payloadOut) *payloadOut = std::move(out);
    return true;
}

void CamillaDspManager::startWebSocketConnect() {
    if (!m_status.running || m_status.wsPort == 0) {
        m_wsRetryTimer->stop();
        return;
    }
    if (m_ws && (m_ws->state() == QAbstractSocket::ConnectedState
                 || m_ws->state() == QAbstractSocket::ConnectingState)) {
        return;
    }
    resetWebSocket();
    m_ws = new QTcpSocket(this);
    connect(m_ws, &QTcpSocket::connected, this, &CamillaDspManager::onWsConnected);
    connect(m_ws, &QTcpSocket::readyRead, this, &CamillaDspManager::onWsReadyRead);
    connect(m_ws, &QTcpSocket::disconnected, this, [this]() {
        m_status.wsConnected = false;
        m_status.active = false;
        m_wsHandshakeDone = false;
        m_pollTimer->stop();
        if (m_status.running && !m_wsRetryTimer->isActive()) {
            m_wsRetryTimer->start();
        }
        emitStatus();
    });
    m_ws->connectToHost(QHostAddress::LocalHost, m_status.wsPort);
}

void CamillaDspManager::resetWebSocket() {
    m_wsHandshakeDone = false;
    m_wsReadBuf.clear();
    m_wsExpectedAccept.clear();
    if (m_ws) {
        m_ws->disconnect(this);
        m_ws->abort();
        m_ws->deleteLater();
        m_ws = nullptr;
    }
}

void CamillaDspManager::onWsConnected() {
    if (!m_ws) return;
    QByteArray nonce(16, Qt::Uninitialized);
    for (int i = 0; i < 16; ++i) {
        nonce[i] = static_cast<char>(QRandomGenerator::global()->bounded(256));
    }
    const QByteArray keyB64 = nonce.toBase64();
    const QByteArray magic = keyB64 + QByteArrayLiteral("258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    m_wsExpectedAccept = QString::fromLatin1(
        QCryptographicHash::hash(magic, QCryptographicHash::Sha1).toBase64());

    const QByteArray req = QByteArrayLiteral("GET / HTTP/1.1\r\nHost: 127.0.0.1:")
                         + QByteArray::number(m_status.wsPort)
                         + QByteArrayLiteral("\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ")
                         + keyB64
                         + QByteArrayLiteral("\r\nSec-WebSocket-Version: 13\r\n\r\n");
    m_ws->write(req);
    m_ws->flush();
}

void CamillaDspManager::onWsReadyRead() {
    if (!m_ws) return;
    m_wsReadBuf.append(m_ws->readAll());
    if (m_wsReadBuf.size() > 1024 * 1024) {
        resetWebSocket();
        return;
    }

    if (!m_wsHandshakeDone) {
        const int hdrEnd = m_wsReadBuf.indexOf("\r\n\r\n");
        if (hdrEnd < 0) return;
        const QByteArray hdrs = m_wsReadBuf.left(hdrEnd);
        m_wsReadBuf.remove(0, hdrEnd + 4);

        const bool is101 = hdrs.startsWith("HTTP/1.1 101");
        const bool acceptOk = hdrs.contains(m_wsExpectedAccept.toLatin1());
        if (!is101 || !acceptOk) {
            resetWebSocket();
            return;
        }
        m_wsHandshakeDone = true;
        m_status.wsConnected = true;
        m_wsRetryTimer->stop();
        m_pollTimer->start();
        pollTelemetry();
        emitStatus();
    }

    uint8_t opcode = 0;
    QByteArray payload;
    while (tryParseWebSocketFrame(m_wsReadBuf, &opcode, &payload)) {
        if (opcode == 0x1u) { // Text
            handleWsTextMessage(payload);
        } else if (opcode == 0x9u && m_ws) { // Ping -> Pong
            uint8_t mk[4]{0x12, 0x34, 0x56, 0x78};
            QByteArray pong = buildWebSocketTextFrame(payload, mk);
            pong[0] = static_cast<char>(0x8Au);
            m_ws->write(pong);
            m_ws->flush();
        } else if (opcode == 0x8u) { // Close
            resetWebSocket();
            return;
        }
    }
}

void CamillaDspManager::sendWebSocketJson(const QByteArray &jsonText) {
    if (!m_ws || !m_wsHandshakeDone || m_ws->state() != QAbstractSocket::ConnectedState) {
        return;
    }
    uint8_t maskKey[4];
    const quint32 r = QRandomGenerator::global()->generate();
    maskKey[0] = static_cast<uint8_t>((r >> 24) & 0xFFu);
    maskKey[1] = static_cast<uint8_t>((r >> 16) & 0xFFu);
    maskKey[2] = static_cast<uint8_t>((r >> 8) & 0xFFu);
    maskKey[3] = static_cast<uint8_t>(r & 0xFFu);
    m_ws->write(buildWebSocketTextFrame(jsonText, maskKey));
    m_ws->flush();
}

void CamillaDspManager::pollTelemetry() {
    if (!m_status.wsConnected) return;
    sendWebSocketJson(QByteArrayLiteral("\"GetState\""));
    sendWebSocketJson(QByteArrayLiteral("\"GetProcessingLoad\""));
    sendWebSocketJson(QByteArrayLiteral("\"GetBufferLevel\""));
}

void CamillaDspManager::handleWsTextMessage(const QByteArray &msg) {
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(msg, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return;
    }
    const QJsonObject obj = doc.object();
    bool changed = false;

    if (obj.contains(QStringLiteral("GetState"))) {
        const QJsonObject r = obj.value(QStringLiteral("GetState")).toObject();
        const QString val = r.value(QStringLiteral("value")).toString();
        if (!val.isEmpty() && m_status.stateString != val) {
            m_status.stateString = val;
            changed = true;
        }
    }
    if (obj.contains(QStringLiteral("GetProcessingLoad"))) {
        const QJsonObject r = obj.value(QStringLiteral("GetProcessingLoad")).toObject();
        const double load = r.value(QStringLiteral("value")).toDouble(0.0);
        if (std::abs(load - m_status.processingLoadPct) > 0.1) {
            m_status.processingLoadPct = load;
            changed = true;
        }
    }
    if (obj.contains(QStringLiteral("GetBufferLevel"))) {
        const QJsonObject r = obj.value(QStringLiteral("GetBufferLevel")).toObject();
        const int lvl = r.value(QStringLiteral("value")).toInt(0);
        if (lvl != m_status.bufferLevelFrames) {
            m_status.bufferLevelFrames = lvl;
            changed = true;
        }
    }
    if (changed) {
        emitStatus();
    }
}

void CamillaDspManager::emitStatus() {
    emit statusChanged(m_status);
}

} // namespace luma
