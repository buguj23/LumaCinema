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
#include <map>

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

constexpr qint64 kPreampDebounceMs = 30;

QVector<CrossoverWay> resolveCrossoverWays(const DspConfigSnapshot &dsp, uint32_t inputChannels, uint32_t outRate) {
    QVector<CrossoverWay> resolved;
    if (dsp.bypass || !dsp.crossover.isActive()) {
        return resolved;
    }
    const double maxFreq = static_cast<double>(outRate) * 0.47;
    if (!dsp.crossover.ways.isEmpty()) {
        resolved.reserve(dsp.crossover.ways.size());
        for (const auto &w : dsp.crossover.ways) {
            CrossoverWay item = w;
            item.sourceChannel = std::min<uint32_t>(w.sourceChannel, inputChannels - 1u);
            item.outputChannel = std::min<uint32_t>(w.outputChannel, 7u);
            item.lowCutHz = (w.lowCutHz >= 10.0) ? std::clamp(w.lowCutHz, 10.0, maxFreq) : 0.0;
            item.highCutHz = (w.highCutHz >= 10.0) ? std::clamp(w.highCutHz, 10.0, maxFreq) : 0.0;
            if (item.lowCutHz > 0.0 && item.highCutHz > 0.0 && item.lowCutHz >= item.highCutHz) {
                item.highCutHz = 0.0;
            }
            item.gainDb = std::clamp(w.gainDb, -24.0, 24.0);
            resolved.append(item);
        }
        return resolved;
    }

    QVector<double> splits;
    for (double f : dsp.crossover.splitFrequenciesHz) {
        if (f >= 10.0 && f <= maxFreq) {
            splits.append(f);
        }
    }
    if (splits.isEmpty()) {
        return resolved;
    }
    std::sort(splits.begin(), splits.end());
    QVector<double> uniqueSplits;
    for (double f : splits) {
        if (uniqueSplits.isEmpty() || std::abs(f - uniqueSplits.last()) >= 0.5) {
            uniqueSplits.append(f);
        }
    }

    const int bands = uniqueSplits.size() + 1;
    for (int bandIdx = 0; bandIdx < bands; ++bandIdx) {
        const double lowCut = (bandIdx == 0) ? 0.0 : uniqueSplits.at(bandIdx - 1);
        const double highCut = (bandIdx + 1 == bands) ? 0.0 : uniqueSplits.at(bandIdx);
        for (uint32_t ch = 0; ch < inputChannels; ++ch) {
            const uint32_t outCh = static_cast<uint32_t>(bandIdx) * inputChannels + ch;
            if (outCh >= 8u) {
                break;
            }
            CrossoverWay way;
            way.name = QStringLiteral("band%1_ch%2").arg(bandIdx).arg(ch);
            way.sourceChannel = ch;
            way.outputChannel = outCh;
            way.lowCutHz = lowCut;
            way.highCutHz = highCut;
            way.gainDb = 0.0;
            way.inverted = false;
            resolved.append(way);
        }
    }
    return resolved;
}

QString crossoverBiquadComboType(CrossoverFilterFamily family, bool highPass) {
    if (family == CrossoverFilterFamily::Butterworth) {
        return highPass ? QStringLiteral("ButterworthHighpass") : QStringLiteral("ButterworthLowpass");
    }
    return highPass ? QStringLiteral("LinkwitzRileyHighpass") : QStringLiteral("LinkwitzRileyLowpass");
}

QString ditherTypeYamlName(DitherType type, uint32_t outRate) {
    const bool is441Family = (outRate % 44100u == 0u);
    switch (type) {
    case DitherType::None: return QStringLiteral("None");
    case DitherType::Flat: return QStringLiteral("Flat");
    case DitherType::Highpass: return QStringLiteral("Highpass");
    case DitherType::Lipshitz: return is441Family ? QStringLiteral("Lipshitz441") : QStringLiteral("Lipshitz48");
    case DitherType::Shibata: return is441Family ? QStringLiteral("Shibata441") : QStringLiteral("Shibata48");
    case DitherType::ShibataLow: return is441Family ? QStringLiteral("ShibataLow441") : QStringLiteral("ShibataLow48");
    case DitherType::Fweighted: return QStringLiteral("Fweighted441");
    }
    return is441Family ? QStringLiteral("Lipshitz441") : QStringLiteral("Lipshitz48");
}

bool almostEqual(double a, double b, double eps = 1e-6) {
    return std::abs(a - b) <= eps;
}

bool peqBandsEqual(const QVector<PeqBand> &a, const QVector<PeqBand> &b) {
    if (a.size() != b.size()) return false;
    for (int i = 0; i < a.size(); ++i) {
        if (a[i].enabled != b[i].enabled
            || a[i].type != b[i].type
            || !almostEqual(a[i].freqHz, b[i].freqHz)
            || !almostEqual(a[i].gainDb, b[i].gainDb)
            || !almostEqual(a[i].q, b[i].q)) {
            return false;
        }
    }
    return true;
}

bool crossoverEqual(const ActiveCrossoverSpec &a, const ActiveCrossoverSpec &b) {
    if (a.enabled != b.enabled || a.family != b.family || a.order != b.order) return false;
    if (a.splitFrequenciesHz.size() != b.splitFrequenciesHz.size()) return false;
    for (int i = 0; i < a.splitFrequenciesHz.size(); ++i) {
        if (!almostEqual(a.splitFrequenciesHz[i], b.splitFrequenciesHz[i])) return false;
    }
    if (a.ways.size() != b.ways.size()) return false;
    for (int i = 0; i < a.ways.size(); ++i) {
        if (a.ways[i].sourceChannel != b.ways[i].sourceChannel
            || a.ways[i].outputChannel != b.ways[i].outputChannel
            || !almostEqual(a.ways[i].lowCutHz, b.ways[i].lowCutHz)
            || !almostEqual(a.ways[i].highCutHz, b.ways[i].highCutHz)
            || !almostEqual(a.ways[i].gainDb, b.ways[i].gainDb)
            || a.ways[i].inverted != b.ways[i].inverted) {
            return false;
        }
    }
    return true;
}

bool ditherEqual(const DitherSpec &a, const DitherSpec &b) {
    return a.enabled == b.enabled
        && a.bits == b.bits
        && a.type == b.type
        && almostEqual(a.amplitude, b.amplitude);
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

    m_liveReloadTimer = new QTimer(this);
    m_liveReloadTimer->setSingleShot(true);
    m_liveReloadTimer->setInterval(static_cast<int>(kPreampDebounceMs));
    connect(m_liveReloadTimer, &QTimer::timeout, this, &CamillaDspManager::flushPendingLiveReload);

    m_probeTimeoutTimer = new QTimer(this);
    m_probeTimeoutTimer->setSingleShot(true);
    m_probeTimeoutTimer->setInterval(800);
    connect(m_probeTimeoutTimer, &QTimer::timeout, this, [this]() {
        onProbeTimeout(m_probeGen);
    });

    m_nodePrefix = QStringLiteral("luma-camilla-%1-%2").arg(QCoreApplication::applicationPid())
        .arg(QUuid::createUuid().toString(QUuid::Id128));
    m_routeTimer = new QTimer(this);
    m_routeTimer->setInterval(100);
    connect(m_routeTimer, &QTimer::timeout, this, &CamillaDspManager::pollRoute);
    m_route.setChangeCallback([this]() {
        QMetaObject::invokeMethod(this, &CamillaDspManager::onRouteTopologyChanged, Qt::QueuedConnection);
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

QString CamillaDspManager::computeBinaryIdentity(const QString &binPath) {
    const QFileInfo info(binPath);
    return binPath + QString::number(info.size()) + QString::number(info.lastModified().toMSecsSinceEpoch());
}

CamillaBinaryProbeResult CamillaDspManager::parseHelpOutput(const QString &binPath,
                                                            const QString &identity,
                                                            const QByteArray &stdoutData) {
    CamillaBinaryProbeResult result;
    result.identity = identity;
    result.binaryPath = binPath;
    const QString help = QString::fromUtf8(stdoutData);
    result.versionString = help.section(QLatin1Char('\n'), 0, 0).trimmed();
    result.available = help.contains(QRegularExpression(QStringLiteral("^Capture: [^\r\n]*\\bPipeWire\\b"), QRegularExpression::MultilineOption))
        && help.contains(QRegularExpression(QStringLiteral("^Playback: [^\r\n]*\\bPipeWire\\b"), QRegularExpression::MultilineOption))
        && help.contains(QRegularExpression(QStringLiteral("^Built with features: [^\r\n]*\\bwebsocket\\b"), QRegularExpression::MultilineOption));
    result.lastError = result.available ? QString() : QStringLiteral("CamillaDSP requires PipeWire capture/playback and websocket support");
    return result;
}

CamillaBinaryProbeResult CamillaDspManager::probeBinarySnapshot(const QString &appDirOverride,
                                                                const QString &previousIdentity,
                                                                bool *unchangedOut) {
    CamillaBinaryProbeResult result;
    const QString bin = discoverBinaryPath(appDirOverride);
    result.identity = computeBinaryIdentity(bin);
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
            result = parseHelpOutput(bin, result.identity, process.readAllStandardOutput());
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

void CamillaDspManager::cancelInFlightProbe() {
    ++m_probeGen;
    if (m_probeTimeoutTimer) {
        m_probeTimeoutTimer->stop();
    }
    m_inFlightProbeIdentity.clear();
    m_inFlightProbeBinary.clear();
    if (m_probeProc) {
        QProcess *proc = m_probeProc;
        m_probeProc = nullptr;
        proc->disconnect(this);
        if (proc->state() == QProcess::NotRunning) {
            proc->deleteLater();
        } else {
            proc->kill();
            scheduleStoppingProcessCleanup(proc, QString(), false);
        }
    }
}

void CamillaDspManager::finishAsyncProbe(uint64_t gen, const CamillaBinaryProbeResult &result) {
    if (gen != m_probeGen) {
        return;
    }
    if (m_probeTimeoutTimer) {
        m_probeTimeoutTimer->stop();
    }
    m_inFlightProbeIdentity.clear();
    m_inFlightProbeBinary.clear();
    applyBinaryProbeResult(result);
    emit binaryProbeFinished(m_status.available);

    if (m_pendingApplyAfterProbe) {
        const DspConfigSnapshot pendingDsp = m_pendingProbeDsp;
        const CamillaBackendConfig pendingBackend = m_pendingProbeBackend;
        m_pendingApplyAfterProbe = false;
        if (m_status.available && m_enabled && !m_status.suspendedForBypass && !pendingDsp.bypass) {
            applyAndStart(pendingDsp, pendingBackend);
        }
    }
}

void CamillaDspManager::onProbeTimeout(uint64_t gen) {
    if (gen != m_probeGen || !m_probeProc) {
        return;
    }
    const QString bin = m_inFlightProbeBinary;
    const QString identity = m_inFlightProbeIdentity;
    QProcess *proc = m_probeProc;
    m_probeProc = nullptr;
    proc->disconnect(this);
    if (proc->state() == QProcess::NotRunning) {
        proc->deleteLater();
    } else {
        proc->kill();
        scheduleStoppingProcessCleanup(proc, QString(), false);
    }

    CamillaBinaryProbeResult result;
    result.identity = identity;
    result.binaryPath = bin;
    result.available = false;
    result.lastError = QStringLiteral("CamillaDSP capability probe failed or timed out");
    finishAsyncProbe(gen, result);
}

bool CamillaDspManager::probeBinary(const QString &appDirOverride) {
    const QString bin = discoverBinaryPath(appDirOverride);
    const QString identity = computeBinaryIdentity(bin);
    if (!m_probeIdentity.isEmpty() && identity == m_probeIdentity) {
        return m_status.available;
    }
    if (m_probeProc && identity == m_inFlightProbeIdentity) {
        return m_status.available;
    }

    cancelInFlightProbe();

    if (bin.isEmpty()) {
        CamillaBinaryProbeResult result;
        result.identity = identity;
        result.available = false;
        result.lastError = QStringLiteral("CamillaDSP binary not found; using in-graph DSP");
        applyBinaryProbeResult(result);
        emit binaryProbeFinished(false);
        return false;
    }

    const uint64_t gen = m_probeGen;
    m_inFlightProbeIdentity = identity;
    m_inFlightProbeBinary = bin;

    auto *proc = new QProcess(this);
    proc->setProcessChannelMode(QProcess::SeparateChannels);
    m_probeProc = proc;

    connect(proc, &QProcess::finished, this, [this, gen, proc, bin, identity](int exitCode, QProcess::ExitStatus exitStatus) {
        if (m_probeProc == proc) {
            m_probeProc = nullptr;
        }
        const QByteArray out = proc->readAllStandardOutput();
        proc->deleteLater();
        if (gen != m_probeGen) {
            return;
        }
        CamillaBinaryProbeResult result;
        if (exitStatus == QProcess::NormalExit && exitCode == 0) {
            result = parseHelpOutput(bin, identity, out);
        } else {
            result.identity = identity;
            result.binaryPath = bin;
            result.available = false;
            result.lastError = QStringLiteral("CamillaDSP capability probe failed or timed out");
        }
        finishAsyncProbe(gen, result);
    });

    connect(proc, &QProcess::errorOccurred, this, [this, gen, proc, bin, identity](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) {
            return;
        }
        if (m_probeProc == proc) {
            m_probeProc = nullptr;
        }
        proc->deleteLater();
        if (gen != m_probeGen) {
            return;
        }
        CamillaBinaryProbeResult result;
        result.identity = identity;
        result.binaryPath = bin;
        result.available = false;
        result.lastError = QStringLiteral("CamillaDSP capability probe failed or timed out");
        finishAsyncProbe(gen, result);
    });

    if (m_probeTimeoutTimer) {
        m_probeTimeoutTimer->start(800);
    }
    proc->start(bin, {QStringLiteral("--help")});
    return false;
}

void CamillaDspManager::setEnabled(bool enabled) {
    if (m_enabled == enabled) return;
    m_enabled = enabled;
    m_failedYaml.clear();
    if (!m_enabled) {
        m_pendingApplyAfterProbe = false;
        stop(false);
    } else if (!m_status.suspendedForBypass && m_hasLastConfig) {
        applyAndStart(m_lastDsp, m_lastBackend);
    }
    emitStatus();
}

double CamillaDspManager::computeGroupDelayMs(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend) {
    const uint32_t fs = std::clamp<uint32_t>(
        (dsp.resampler.targetSampleRateHz >= 8000u)
            ? dsp.resampler.targetSampleRateHz
            : (backend.sampleRateHz ? backend.sampleRateHz : 48000u),
        8000u, 384000u);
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
        if (dsp.crossover.isActive()) {
            delayMs += dsp.crossover.estimatedGroupDelayMs();
        }
    }
    return delayMs;
}

uint32_t CamillaDspManager::effectivePlaybackChannels(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend) {
    const uint32_t outRate = std::clamp<uint32_t>(
        (dsp.resampler.targetSampleRateHz >= 8000u)
            ? dsp.resampler.targetSampleRateHz
            : (backend.sampleRateHz ? backend.sampleRateHz : 48000u),
        8000u, 384000u);
    const uint32_t captureChannels = std::clamp<uint32_t>(backend.channels ? backend.channels : 2u, 1u, 8u);
    const QVector<CrossoverWay> ways = resolveCrossoverWays(dsp, captureChannels, outRate);
    uint32_t playbackChannels = captureChannels;
    for (const auto &w : ways) {
        playbackChannels = std::max<uint32_t>(playbackChannels, w.outputChannel + 1u);
    }
    return std::clamp<uint32_t>(playbackChannels, 1u, 8u);
}

QString CamillaDspManager::buildStructuralDeviceKey(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend) {
    const uint32_t outRate = std::clamp<uint32_t>(
        (dsp.resampler.targetSampleRateHz >= 8000u)
            ? dsp.resampler.targetSampleRateHz
            : (backend.sampleRateHz ? backend.sampleRateHz : 48000u),
        8000u, 384000u);
    const uint32_t capRate = std::clamp<uint32_t>(
        backend.captureSampleRateHz ? backend.captureSampleRateHz : outRate,
        8000u, 384000u);
    const uint32_t captureChannels = std::clamp<uint32_t>(backend.channels ? backend.channels : 2u, 1u, 8u);
    const uint32_t playbackChannels = effectivePlaybackChannels(dsp, backend);
    const uint32_t chunkSize = std::clamp<uint32_t>(backend.chunkSize ? backend.chunkSize : 1024u, 64u, 16384u);
    const uint32_t queueLimit = std::clamp<uint32_t>(backend.queueLimit ? backend.queueLimit : 2u, 1u, 16u);
    const bool needResample = (capRate != outRate) || backend.enableRateAdjust;
    const QString resamplerKey = needResample
                                     ? QStringLiteral("%1:%2")
                                           .arg(static_cast<int>(dsp.resampler.mode))
                                           .arg(dsp.resampler.precision >= 28 ? 1 : 0)
                                     : QStringLiteral("none");
    return QStringLiteral("cap=%1|play=%2|target=%3|outRate=%4|capRate=%5|capCh=%6|playCh=%7|chunk=%8|q=%9|fmt=%10|ra=%11|rs=%12")
        .arg(static_cast<int>(backend.captureBackend))
        .arg(static_cast<int>(backend.playbackBackend))
        .arg(backend.playbackTarget.trimmed())
        .arg(outRate)
        .arg(capRate)
        .arg(captureChannels)
        .arg(playbackChannels)
        .arg(chunkSize)
        .arg(queueLimit)
        .arg(normalizeAlsaFormatV4(backend.alsaFormat))
        .arg(backend.enableRateAdjust ? 1 : 0)
        .arg(resamplerKey);
}

QString CamillaDspManager::buildDspPipelineKey(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend) {
    const QString yaml = generateConfigYaml(dsp, backend);
    const qsizetype filtersIdx = yaml.indexOf(QStringLiteral("\nfilters:\n"));
    const qsizetype processorsIdx = yaml.indexOf(QStringLiteral("\nprocessors:\n"));
    const qsizetype mixersIdx = yaml.indexOf(QStringLiteral("\nmixers:\n"));
    const qsizetype pipelineIdx = yaml.indexOf(QStringLiteral("\npipeline:"));
    qsizetype start = yaml.size();
    for (qsizetype idx : {filtersIdx, processorsIdx, mixersIdx, pipelineIdx}) {
        if (idx >= 0 && idx < start) {
            start = idx;
        }
    }
    return (start < yaml.size()) ? yaml.mid(start) : yaml;
}

bool CamillaDspManager::isPreampOnlyDiff(const DspConfigSnapshot &a, const DspConfigSnapshot &b) {
    if (almostEqual(a.preampDb, b.preampDb)) {
        return false;
    }
    return a.bypass == b.bypass
        && a.nightMode == b.nightMode
        && almostEqual(a.dialogueBoostDb, b.dialogueBoostDb)
        && a.peqEnabled == b.peqEnabled
        && peqBandsEqual(a.peqBands, b.peqBands)
        && a.autoPreampHeadroom == b.autoPreampHeadroom
        && a.fir.enabled == b.fir.enabled
        && a.fir.impulsePath == b.fir.impulsePath
        && a.fir.measuredTaps == b.fir.measuredTaps
        && a.fir.measuredPeakSample == b.fir.measuredPeakSample
        && a.fir.measuredSampleRate == b.fir.measuredSampleRate
        && a.fir.measuredChannels == b.fir.measuredChannels
        && a.spatial == b.spatial
        && a.sofaPath == b.sofaPath
        && a.loudness == b.loudness
        && almostEqual(a.loudnessTargetLufs, b.loudnessTargetLufs)
        && a.truePeakLimiter == b.truePeakLimiter
        && almostEqual(a.truePeakCeilingDbfs, b.truePeakCeilingDbfs)
        && crossoverEqual(a.crossover, b.crossover)
        && ditherEqual(a.dither, b.dither)
        && a.resampler.mode == b.resampler.mode
        && a.resampler.precision == b.resampler.precision
        && a.resampler.cheby == b.resampler.cheby
        && a.resampler.linearPhase == b.resampler.linearPhase
        && a.resampler.targetSampleRateHz == b.resampler.targetSampleRateHz;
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
    const uint32_t captureChannels = std::clamp<uint32_t>(backend.channels ? backend.channels : 2u, 1u, 8u);
    const QVector<CrossoverWay> crossoverWays = resolveCrossoverWays(dsp, captureChannels, outRate);
    const bool useCrossover = !crossoverWays.isEmpty();
    uint32_t playbackChannels = captureChannels;
    for (const auto &w : crossoverWays) {
        playbackChannels = std::max<uint32_t>(playbackChannels, w.outputChannel + 1u);
    }
    playbackChannels = std::clamp<uint32_t>(playbackChannels, 1u, 8u);
    const uint32_t channels = captureChannels;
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
        yaml += QStringLiteral("    channels: %1\n").arg(playbackChannels);
        yaml += QStringLiteral("    device: '%1'\n").arg(escapeYamlSingleQuoted(alsaDev));
        yaml += QStringLiteral("    format: %1\n").arg(escapeYamlSingleQuoted(alsaFmtV4));
    } else {
        yaml += QStringLiteral("    type: PipeWire\n");
        yaml += QStringLiteral("    channels: %1\n").arg(playbackChannels);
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
    QStringList mixerDefs;
    QStringList allChannelFilters;
    QStringList firLeftFilters;
    QStringList firRightFilters;
    std::map<uint32_t, QStringList> crossoverChannelFilters;
    bool emitDither = false;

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

        // Active multi-way crossover (BiquadCombo Linkwitz-Riley / Butterworth per output channel)
        if (useCrossover) {
            const uint32_t xoverOrder = dsp.crossover.normalizedOrder();
            std::map<uint32_t, QVector<CrossoverWay>> waysByOutput;
            for (const auto &w : crossoverWays) {
                waysByOutput[w.outputChannel].append(w);
            }
            for (const auto &[destCh, destWays] : waysByOutput) {
                double lowCutHz = 0.0;
                double highCutHz = 0.0;
                for (const auto &w : destWays) {
                    if (w.lowCutHz > 0.0 && lowCutHz <= 0.0) lowCutHz = w.lowCutHz;
                    if (w.highCutHz > 0.0 && highCutHz <= 0.0) highCutHz = w.highCutHz;
                }
                if (lowCutHz > 0.0) {
                    const QString hpName = QStringLiteral("luma_xover_ch%1_hp").arg(destCh);
                    filterDefs << QStringLiteral(
                        "  %1:\n"
                        "    type: BiquadCombo\n"
                        "    parameters:\n"
                        "      type: %2\n"
                        "      freq: %3\n"
                        "      order: %4\n")
                                      .arg(hpName,
                                           crossoverBiquadComboType(dsp.crossover.family, true),
                                           formatNum(lowCutHz, 2))
                                      .arg(xoverOrder);
                    crossoverChannelFilters[destCh] << hpName;
                }
                if (highCutHz > 0.0) {
                    const QString lpName = QStringLiteral("luma_xover_ch%1_lp").arg(destCh);
                    filterDefs << QStringLiteral(
                        "  %1:\n"
                        "    type: BiquadCombo\n"
                        "    parameters:\n"
                        "      type: %2\n"
                        "      freq: %3\n"
                        "      order: %4\n")
                                      .arg(lpName,
                                           crossoverBiquadComboType(dsp.crossover.family, false),
                                           formatNum(highCutHz, 2))
                                      .arg(xoverOrder);
                    crossoverChannelFilters[destCh] << lpName;
                }
            }
        }

        // Final-stage noise-shaping Dither (always emitted after limiter and crossover)
        if (dsp.dither.enabled) {
            const uint32_t bits = std::clamp<uint32_t>(dsp.dither.bits ? dsp.dither.bits : 24u, 8u, 32u);
            const QString ditherType = ditherTypeYamlName(dsp.dither.type, outRate);
            QString def = QStringLiteral(
                "  luma_dither:\n"
                "    type: Dither\n"
                "    parameters:\n"
                "      type: %1\n"
                "      bits: %2\n")
                              .arg(ditherType)
                              .arg(bits);
            if (dsp.dither.type == DitherType::Flat) {
                const double amp = std::clamp(dsp.dither.amplitude, 0.1, 8.0);
                def += QStringLiteral("      amplitude: %1\n").arg(formatNum(amp, 2));
            }
            filterDefs << def;
            emitDither = true;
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
        mixerDefs << QStringLiteral(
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

    // Active crossover channel-splitting mixer
    if (useCrossover) {
        std::map<uint32_t, QVector<CrossoverWay>> waysByOutput;
        for (const auto &w : crossoverWays) {
            waysByOutput[w.outputChannel].append(w);
        }
        QString mixerDef = QStringLiteral(
            "  luma_crossover:\n"
            "    channels:\n"
            "      in: %1\n"
            "      out: %2\n"
            "    mapping:\n")
                               .arg(captureChannels)
                               .arg(playbackChannels);
        for (const auto &[destCh, destWays] : waysByOutput) {
            mixerDef += QStringLiteral("      - dest: %1\n").arg(destCh);
            mixerDef += QStringLiteral("        sources:\n");
            for (const auto &w : destWays) {
                mixerDef += QStringLiteral(
                    "          - channel: %1\n"
                    "            gain: %2\n"
                    "            inverted: %3\n")
                                .arg(w.sourceChannel)
                                .arg(formatNum(w.gainDb, 2), w.inverted ? QStringLiteral("true") : QStringLiteral("false"));
            }
        }
        mixerDefs << mixerDef;
    }

    if (!mixerDefs.isEmpty()) {
        yaml += QStringLiteral("\nmixers:\n");
        for (const QString &def : mixerDefs) {
            yaml += def;
        }
    }

    // Pipeline stage graph
    const bool hasProcessor = (!dsp.bypass && dsp.nightMode && channels >= 2u);
    const bool emptyPipeline = !useCrossfeedMixer && !useCrossover && !emitDither
                            && firLeftFilters.isEmpty() && allChannelFilters.isEmpty() && !hasProcessor;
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
    if (useCrossover) {
        yaml += QStringLiteral(
            "  - type: Mixer\n"
            "    name: luma_crossover\n");
        for (const auto &[destCh, fnames] : crossoverChannelFilters) {
            if (fnames.isEmpty()) continue;
            yaml += QStringLiteral("  - type: Filter\n");
            yaml += QStringLiteral("    channels: [%1]\n").arg(destCh);
            yaml += QStringLiteral("    names:\n");
            for (const QString &fn : fnames) {
                yaml += QStringLiteral("      - %1\n").arg(fn);
            }
        }
    }
    if (emitDither) {
        QStringList outChNums;
        for (uint32_t c = 0; c < playbackChannels; ++c) {
            outChNums << QString::number(c);
        }
        yaml += QStringLiteral("  - type: Filter\n");
        yaml += QStringLiteral("    channels: [%1]\n").arg(outChNums.join(QStringLiteral(", ")));
        yaml += QStringLiteral(
            "    names:\n"
            "      - luma_dither\n");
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
        m_pendingApplyAfterProbe = false;
        stop(false);
        return false;
    }

    if (!m_status.available && !probeBinary()) {
        if (isBinaryProbeInFlight()) {
            m_pendingApplyAfterProbe = true;
            m_pendingProbeDsp = dsp;
            m_pendingProbeBackend = backend;
        }
        emitStatus();
        return false;
    }
    CamillaBackendConfig routedBackend = backend;
    routedBackend.captureNodeName = m_nodePrefix + QStringLiteral("-capture");
    routedBackend.playbackNodeName = m_nodePrefix + QStringLiteral("-playback");
    routedBackend.playbackTarget.clear();
    const QString yaml = generateConfigYaml(dsp, routedBackend);
    const QString structuralKey = buildStructuralDeviceKey(dsp, backend);
    const QString pipelineKey = buildDspPipelineKey(dsp, routedBackend);
    const QString key = structuralKey + QLatin1Char('\n') + yaml;
    if (key == m_failedYaml) return false;
    const double delayMs = computeGroupDelayMs(dsp, backend);
    const bool delayChanged = std::abs(delayMs - m_status.computedGroupDelayMs) > 0.05;

    const bool sidecarActiveProc = m_proc && m_proc->state() != QProcess::NotRunning;
    if (sidecarActiveProc && !m_forceRestartNextApply) {
        if (m_runningStructuralKey == structuralKey && m_runningPipelineKey == pipelineKey && !m_hasPendingLiveReload) {
            m_status.computedGroupDelayMs = delayMs;
            if (delayChanged) {
                emit latencyChanged(m_status.computedGroupDelayMs);
            }
            return true;
        }
        if (m_proc->state() == QProcess::Running && m_status.wsConnected && m_runningStructuralKey == structuralKey) {
            const bool preampOnly = m_hasRunningDsp && isPreampOnlyDiff(m_runningDsp, dsp);
            if (preampOnly && m_lastLiveReloadElapsed.isValid() && m_lastLiveReloadElapsed.elapsed() < kPreampDebounceMs) {
                m_pendingLiveYaml = yaml;
                m_pendingLiveFullKey = key;
                m_pendingLiveStructuralKey = structuralKey;
                m_pendingLivePipelineKey = pipelineKey;
                m_pendingLiveDsp = dsp;
                m_pendingLiveDelayMs = delayMs;
                m_hasPendingLiveReload = true;
                m_liveReloadTimer->start(static_cast<int>(kPreampDebounceMs));
                return true;
            }
            m_liveReloadTimer->stop();
            m_hasPendingLiveReload = false;
            return sendLiveConfigReload(yaml, key, structuralKey, pipelineKey, dsp, delayMs, delayChanged);
        }
    }

    m_forceRestartNextApply = false;
    m_status.computedGroupDelayMs = delayMs;

    stop(false);
    m_runningYaml = key;
    m_runningStructuralKey = structuralKey;
    m_runningPipelineKey = pipelineKey;
    m_runningDsp = dsp;
    m_hasRunningDsp = true;
    const uint32_t routeChannels = effectivePlaybackChannels(dsp, backend);
    if (backend.captureBackend != CamillaCaptureBackend::PipeWire
        || backend.playbackBackend != AudioBackendKind::PipeWire
        || !m_route.start(routeChannels, backend.sampleRateHz, backend.playbackTarget,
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
        m_liveReloadTimer->stop();
        m_hasPendingLiveReload = false;
        m_pendingLiveReloadAck = false;
        m_pendingRestartFallback = false;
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
        m_status.sidecarPid = 0;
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
            m_liveReloadTimer->stop();
            m_hasPendingLiveReload = false;
            m_pendingLiveReloadAck = false;
            m_pendingRestartFallback = false;
            resetWebSocket();
            cleanupConfigFile();
            if (m_proc) {
                m_proc->deleteLater();
                m_proc = nullptr;
            }
            m_status.running = false;
            m_status.active = false;
            m_status.sidecarPid = 0;
            m_status.lastError = QStringLiteral("Failed to launch CamillaDSP (%1)").arg(m_status.binaryPath);
            m_status.stateString = QStringLiteral("error");
            emit processError(m_status.lastError);
            emit latencyChanged(0.0);
            emitStatus();
        }
    });

    connect(m_proc, &QProcess::started, this, [this]() {
        if (m_proc) {
            const qint64 pid = m_proc->processId();
            if (pid > 0 && m_status.sidecarPid != pid) {
                m_status.sidecarPid = pid;
                emitStatus();
            }
        }
    });

    const QStringList args{
        QStringLiteral("-p"), QString::number(port),
        QStringLiteral("-a"), QStringLiteral("127.0.0.1"),
        cfgPath,
    };
    m_proc->start(m_status.binaryPath, args);
    m_status.sidecarPid = m_proc->processId();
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

bool CamillaDspManager::sendLiveConfigReload(const QString &yaml,
                                             const QString &fullKey,
                                             const QString &structuralKey,
                                             const QString &pipelineKey,
                                             const DspConfigSnapshot &dsp,
                                             double delayMs,
                                             bool delayChanged) {
    if (!m_proc || m_proc->state() != QProcess::Running || !m_status.wsConnected) {
        return false;
    }
    if (!m_status.configPath.isEmpty() && !writePrivateFile0600(m_status.configPath, yaml.toUtf8())) {
        m_status.lastError = QStringLiteral("Failed to update private 0600 CamillaDSP config YAML for live reload");
        emit processError(m_status.lastError);
        emitStatus();
        return false;
    }
    m_runningYaml = fullKey;
    m_runningStructuralKey = structuralKey;
    m_runningPipelineKey = pipelineKey;
    m_runningDsp = dsp;
    m_hasRunningDsp = true;
    m_pendingLiveReloadAck = true;
    m_liveReloadFallbackAttempted = false;
    m_lastLiveReloadElapsed.restart();
    m_status.computedGroupDelayMs = delayMs;
    sendWebSocketJson(buildSetConfigCommand(yaml));
    if (delayChanged) {
        emit latencyChanged(m_status.computedGroupDelayMs);
    }
    emitStatus();
    return true;
}

void CamillaDspManager::flushPendingLiveReload() {
    if (!m_hasPendingLiveReload) {
        return;
    }
    m_hasPendingLiveReload = false;
    if (!m_enabled || m_status.suspendedForBypass || !m_proc || m_proc->state() != QProcess::Running || !m_status.wsConnected) {
        return;
    }
    if (m_pendingLiveStructuralKey != m_runningStructuralKey) {
        return;
    }
    const bool delayChanged = std::abs(m_pendingLiveDelayMs - m_status.computedGroupDelayMs) > 0.05;
    sendLiveConfigReload(m_pendingLiveYaml,
                         m_pendingLiveFullKey,
                         m_pendingLiveStructuralKey,
                         m_pendingLivePipelineKey,
                         m_pendingLiveDsp,
                         m_pendingLiveDelayMs,
                         delayChanged);
}

bool CamillaDspManager::setLiveVolume(double volumeDb) {
    if (!m_proc || m_proc->state() != QProcess::Running || !m_status.wsConnected) {
        return false;
    }
    sendWebSocketJson(buildSetVolumeCommand(volumeDb));
    return true;
}

void CamillaDspManager::scheduleControlledRestartFallback() {
    if (m_pendingRestartFallback || m_liveReloadFallbackAttempted) {
        return;
    }
    if (!m_proc || m_proc->state() != QProcess::Running || !m_enabled || m_status.suspendedForBypass || !m_hasLastConfig) {
        return;
    }
    m_liveReloadFallbackAttempted = true;
    m_pendingRestartFallback = true;
    QTimer::singleShot(0, this, [this]() {
        if (!m_pendingRestartFallback) {
            return;
        }
        m_pendingRestartFallback = false;
        if (!m_enabled || m_status.suspendedForBypass || !m_hasLastConfig) {
            return;
        }
        m_forceRestartNextApply = true;
        applyAndStart(m_lastDsp, m_lastBackend);
    });
}

void CamillaDspManager::setBypassSuspended(bool suspended) {
    if (m_status.suspendedForBypass == suspended) return;
    m_status.suspendedForBypass = suspended;
    if (suspended) {
        // Non-blocking teardown so the Qt GUI thread never stalls; AudioOutputArbiter
        // coordinates exclusive ALSA acquisition once stoppingProcessesDrained() fires.
        m_pendingApplyAfterProbe = false;
        stop(false);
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

void CamillaDspManager::setPlaybackActive(bool active) {
    if (m_playbackActive == active) {
        return;
    }
    m_playbackActive = active;
    syncPollTimer(true);
}

void CamillaDspManager::setTelemetryUiActive(bool active) {
    if (m_telemetryUiActive == active) {
        return;
    }
    m_telemetryUiActive = active;
    syncPollTimer(true);
}

void CamillaDspManager::setPollIntervalForTest(int intervalMs) {
    if (m_pollTimer) {
        m_pollTimer->setInterval(std::max(10, intervalMs));
    }
}

void CamillaDspManager::armRouteForTest(bool wsConnected) {
    m_status.running = true;
    m_status.active = false;
    m_status.wsConnected = wsConnected;
    m_status.lastError.clear();
    m_status.stateString = QStringLiteral("connecting");
    m_routeElapsed.restart();
    if (m_routeTimer) {
        m_routeTimer->start();
    }
}

void CamillaDspManager::applyRouteStateForTest(const CamillaRouteState &route) {
    applyRoutePollResult(route, false);
}

void CamillaDspManager::notifyRouteTopologyChangedForTest(const CamillaRouteState &route) {
    if (!m_status.running) {
        return;
    }
    if (m_routeTimer && !m_routeTimer->isActive()) {
        m_routeElapsed.restart();
    }
    applyRoutePollResult(route, false);
    if (m_status.running && !m_status.active && m_routeTimer && !m_routeTimer->isActive()) {
        m_routeElapsed.restart();
        m_routeTimer->start();
    }
}

void CamillaDspManager::connectWsToPortForTest(quint16 port) {
    m_status.running = true;
    m_status.wsPort = port;
    startWebSocketConnect();
}

void CamillaDspManager::pollRoute() {
    applyRoutePollResult(m_route.poll(), true);
}

void CamillaDspManager::applyRoutePollResult(const CamillaRouteState &route, bool requireRunningProc) {
    m_status.routeTargetAvailable = route.targetAvailable;
    const bool procOk = !requireRunningProc || (m_proc && m_proc->state() == QProcess::Running);
    const bool ready = route.ready && m_status.wsConnected && procOk;
    if (!route.error.isEmpty() || (!ready && m_routeElapsed.elapsed() > 5000)) {
        m_failedYaml = m_runningYaml;
        const QString error = route.error.isEmpty()
                                  ? QStringLiteral("Timed out confirming CamillaDSP PipeWire route")
                                  : route.error;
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
    if (ready && m_routeTimer && m_routeTimer->isActive()) {
        m_routeTimer->stop();
    }
}

void CamillaDspManager::onRouteTopologyChanged() {
    if (!m_status.running) {
        return;
    }
    if (m_routeTimer && !m_routeTimer->isActive()) {
        m_routeElapsed.restart();
    }
    pollRoute();
    if (m_status.running && !m_status.active && m_routeTimer && !m_routeTimer->isActive()) {
        m_routeElapsed.restart();
        m_routeTimer->start();
    }
}

bool CamillaDspManager::shouldPollTelemetry() const {
    return m_status.wsConnected && (m_playbackActive || m_telemetryUiActive);
}

void CamillaDspManager::syncPollTimer(bool pollImmediatelyOnStart) {
    if (!m_pollTimer) {
        return;
    }
    if (shouldPollTelemetry()) {
        if (!m_pollTimer->isActive()) {
            m_pollTimer->start();
            if (pollImmediatelyOnStart) {
                pollTelemetry();
            }
        }
    } else {
        m_pollTimer->stop();
    }
}

void CamillaDspManager::stop(bool waitSynchronously) {
    m_routeTimer->stop();
    m_route.stop();
    m_liveReloadTimer->stop();
    m_hasPendingLiveReload = false;
    m_pendingLiveReloadAck = false;
    m_pendingRestartFallback = false;
    m_runningYaml.clear();
    m_runningStructuralKey.clear();
    m_runningPipelineKey.clear();
    m_hasRunningDsp = false;
    m_wsRetryTimer->stop();
    m_pollTimer->stop();
    if (m_status.wsConnected) {
        sendWebSocketJson(QByteArrayLiteral("\"Stop\""));
    }
    resetWebSocket();

    if (waitSynchronously) {
        ++m_probeGen;
        if (m_probeTimeoutTimer) {
            m_probeTimeoutTimer->stop();
        }
        m_inFlightProbeIdentity.clear();
        m_inFlightProbeBinary.clear();
        m_pendingApplyAfterProbe = false;

        QList<QProcess *> toReap;
        QStringList configsToRemove;
        if (m_probeProc) {
            m_probeProc->disconnect(this);
            toReap.append(m_probeProc);
            m_probeProc = nullptr;
        }
        if (m_proc) {
            m_proc->disconnect(this);
            toReap.append(m_proc);
            m_proc = nullptr;
        }
        const auto pending = m_stoppingProcs;
        m_stoppingProcs.clear();
        for (const auto &sp : pending) {
            if (QProcess *p = sp.proc.data()) {
                p->disconnect(this);
                if (!toReap.contains(p)) {
                    toReap.append(p);
                }
            }
            if (!sp.configPath.isEmpty()) {
                configsToRemove.append(sp.configPath);
            }
        }

        // Signal terminate() on all tracked children up front, then wait against one shared deadline.
        for (QProcess *p : toReap) {
            if (p->state() != QProcess::NotRunning) {
                p->terminate();
            }
        }

        constexpr qint64 kSharedTerminateBudgetMs = 250;
        constexpr qint64 kSharedKillBudgetMs = 150;
        QElapsedTimer terminateDeadline;
        terminateDeadline.start();
        for (QProcess *p : toReap) {
            if (p->state() != QProcess::NotRunning) {
                const qint64 remaining = kSharedTerminateBudgetMs - terminateDeadline.elapsed();
                if (remaining > 0) {
                    p->waitForFinished(static_cast<int>(remaining));
                }
            }
        }

        bool anyAlive = false;
        for (QProcess *p : toReap) {
            if (p->state() != QProcess::NotRunning) {
                p->kill();
                anyAlive = true;
            }
        }
        if (anyAlive) {
            QElapsedTimer killDeadline;
            killDeadline.start();
            for (QProcess *p : toReap) {
                if (p->state() != QProcess::NotRunning) {
                    const qint64 remaining = kSharedKillBudgetMs - killDeadline.elapsed();
                    if (remaining > 0) {
                        p->waitForFinished(static_cast<int>(remaining));
                    }
                }
            }
        }

        for (QProcess *p : toReap) {
            p->deleteLater();
        }
        cleanupConfigFile();
        for (const QString &cfg : configsToRemove) {
            QFile::remove(cfg);
        }
    } else if (m_proc) {
        QProcess *proc = m_proc;
        m_proc->disconnect(this);
        m_proc = nullptr;
        const QString oldCfg = m_status.configPath;
        m_status.configPath.clear();

        if (proc->state() == QProcess::NotRunning) {
            if (!oldCfg.isEmpty()) QFile::remove(oldCfg);
            proc->deleteLater();
        } else {
            // Track detached stopping process so stop(true) / ~CamillaDspManager() reaps it
            // cleanly with zero orphan processes or leaked 0600 YAML files!
            scheduleStoppingProcessCleanup(proc, oldCfg, true);
        }
    } else {
        cleanupConfigFile();
    }

    const bool wasActive = m_status.running || m_status.active;
    m_status.running = false;
    m_status.active = false;
    m_status.wsConnected = false;
    m_status.wsPort = 0;
    m_status.sidecarPid = 0;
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
        pollTelemetry();
        syncPollTimer(false);
        if (m_status.running && !m_status.active && m_routeTimer && !m_routeTimer->isActive()) {
            m_routeElapsed.restart();
            m_routeTimer->start();
        }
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

QByteArray CamillaDspManager::buildSetConfigCommand(const QString &yaml) {
    return QJsonDocument(QJsonObject{{QStringLiteral("SetConfig"), yaml}})
        .toJson(QJsonDocument::Compact);
}

QByteArray CamillaDspManager::buildSetVolumeCommand(double volumeDb) {
    const double clamped = std::clamp(volumeDb, -150.0, 50.0);
    return QJsonDocument(QJsonObject{{QStringLiteral("SetVolume"), clamped}})
        .toJson(QJsonDocument::Compact);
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
    if (obj.contains(QStringLiteral("SetConfig"))) {
        const QJsonObject r = obj.value(QStringLiteral("SetConfig")).toObject();
        const QString res = r.value(QStringLiteral("result")).toString();
        m_pendingLiveReloadAck = false;
        if (res.compare(QStringLiteral("Ok"), Qt::CaseInsensitive) == 0) {
            m_liveReloadFallbackAttempted = false;
            ++m_status.liveReloadCount;
            if (!m_status.lastError.isEmpty()) {
                m_status.lastError.clear();
            }
            changed = true;
        } else {
            QString detail = r.value(QStringLiteral("value")).toString().trimmed();
            if (detail.isEmpty()) {
                detail = r.value(QStringLiteral("error")).toString().trimmed();
            }
            m_status.lastError = detail.isEmpty()
                                     ? QStringLiteral("CamillaDSP rejected live SetConfig reload (%1)")
                                           .arg(res.isEmpty() ? QStringLiteral("Error") : res)
                                     : QStringLiteral("CamillaDSP live SetConfig error: %1").arg(detail);
            emit processError(m_status.lastError);
            changed = true;
            scheduleControlledRestartFallback();
        }
    }
    if (obj.contains(QStringLiteral("SetVolume"))) {
        const QJsonObject r = obj.value(QStringLiteral("SetVolume")).toObject();
        const QString res = r.value(QStringLiteral("result")).toString();
        if (res.compare(QStringLiteral("Ok"), Qt::CaseInsensitive) == 0) {
            if (!m_status.lastError.isEmpty()) {
                m_status.lastError.clear();
                changed = true;
            }
        } else {
            QString detail = r.value(QStringLiteral("value")).toString().trimmed();
            if (detail.isEmpty()) {
                detail = r.value(QStringLiteral("error")).toString().trimmed();
            }
            m_status.lastError = detail.isEmpty()
                                     ? QStringLiteral("CamillaDSP rejected live SetVolume update (%1)")
                                           .arg(res.isEmpty() ? QStringLiteral("Error") : res)
                                     : QStringLiteral("CamillaDSP live SetVolume error: %1").arg(detail);
            emit processError(m_status.lastError);
            changed = true;
            scheduleControlledRestartFallback();
        }
    }
    if (changed) {
        emitStatus();
    }
}

void CamillaDspManager::emitStatus() {
    emit statusChanged(m_status);
}

void CamillaDspManager::scheduleStoppingProcessCleanup(QProcess *proc, const QString &configPath, bool sendTerminate) {
    if (!proc) return;
    m_stoppingProcs.append(StoppingProcess{QPointer<QProcess>(proc), configPath});
    connect(proc, &QProcess::finished, this, [this, proc, configPath]() {
        if (!configPath.isEmpty()) QFile::remove(configPath);
        m_stoppingProcs.erase(
            std::remove_if(m_stoppingProcs.begin(), m_stoppingProcs.end(),
                           [proc](const StoppingProcess &sp) { return sp.proc == proc || sp.proc.isNull(); }),
            m_stoppingProcs.end());
        proc->deleteLater();
        if (m_stoppingProcs.isEmpty()) {
            emit stoppingProcessesDrained();
        }
    });
    if (sendTerminate) {
        proc->terminate();
        QTimer::singleShot(900, proc, [proc]() {
            if (proc->state() != QProcess::NotRunning) {
                proc->kill();
            }
        });
    }
}

void CamillaDspManager::attachRunningProcessForTest(QProcess *proc, const QString &configPath) {
    if (!proc) return;
    m_proc = proc;
    m_status.configPath = configPath;
    m_status.running = (proc->state() != QProcess::NotRunning);
    m_status.sidecarPid = proc->processId();
}

void CamillaDspManager::attachStoppingProcessForTest(QProcess *proc, const QString &configPath) {
    if (!proc) return;
    m_stoppingProcs.append(StoppingProcess{QPointer<QProcess>(proc), configPath});
}

} // namespace luma
