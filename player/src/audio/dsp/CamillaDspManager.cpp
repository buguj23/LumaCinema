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


bool isExecutableFile(const QString &path) {
    if (path.isEmpty()) return false;
    const QFileInfo fi(path);
    return fi.exists() && fi.isFile() && fi.isExecutable();
}

constexpr qint64 kPreampDebounceMs = 30;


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
