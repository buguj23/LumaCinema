#include "backend/DirectHdrLauncher.hpp"
#include "core/HwDecRouter.hpp"
#include "core/UrlSanitizer.hpp"

#include <QCoreApplication>
#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QMutex>
#include <QMutexLocker>
#include <QStandardPaths>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <cmath>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace luma {

namespace {
QMutex g_mpvProbeMutex;
QString g_cachedHealthyMpv;
QString g_cachedMpvDiag;
DirectHdrLauncher::MpvVersion g_cachedMpvVersion;
std::atomic<bool> g_mpvProbeStarted{false};
std::atomic<bool> g_mpvProbeDone{false};

QString probeMpvCandidatesSync(QString *diagOut, DirectHdrLauncher::MpvVersion *verOut = nullptr) {
    QStringList candidates;
    // Prefer distro system mpv first so broken user-compiled /usr/local/bin/mpv never blocks launch
    for (const QString &sys : {QStringLiteral("/usr/bin/mpv"), QStringLiteral("/bin/mpv")}) {
        if (QFileInfo::exists(sys) && !candidates.contains(sys)) {
            candidates << sys;
        }
    }
    const QString pathBin = QStandardPaths::findExecutable(QStringLiteral("mpv"));
    if (!pathBin.isEmpty() && !candidates.contains(pathBin)) {
        candidates << pathBin;
    }

    QString lastErr;
    for (const QString &bin : candidates) {
        QProcess probe;
        probe.start(bin, {QStringLiteral("--version")});
        if (probe.waitForFinished(1200) && probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0) {
            if (verOut) {
                const QString out = QString::fromUtf8(probe.readAllStandardOutput());
                *verOut = DirectHdrLauncher::parseMpvVersion(out);
            }
            return bin;
        }
        lastErr = QString::fromUtf8(probe.readAllStandardError()).trimmed();
        if (lastErr.isEmpty()) {
            lastErr = QStringLiteral("%1 退出码 %2").arg(bin).arg(probe.exitCode());
        }
    }
    if (diagOut) {
        *diagOut = lastErr.isEmpty() ? QStringLiteral("未找到可用的 mpv 可执行文件") : lastErr;
    }
    return {};
}
} // namespace

DirectHdrLauncher::DirectHdrLauncher(QObject *parent)
    : QObject(parent), m_emitter(std::make_shared<SafeEmitter<DirectHdrLauncher>>(this)) {
    m_pollTimer = new QTimer(this);
    m_pollTimer->setInterval(1000);
    connect(m_pollTimer, &QTimer::timeout, this, &DirectHdrLauncher::pollStateAsync);

    m_ipcConnectTimer = new QTimer(this);
    m_ipcConnectTimer->setInterval(120);
    connect(m_ipcConnectTimer, &QTimer::timeout, this, &DirectHdrLauncher::ensureIpcConnected);

    // Warm the mpv binary probe off the GUI thread right on startup!
    prewarmMpvBinaryAsync();
}

DirectHdrLauncher::~DirectHdrLauncher() {
    m_emitter->invalidate();
    stop(true);
}

void DirectHdrLauncher::prewarmMpvBinaryAsync() {
    if (g_mpvProbeStarted.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    QThreadPool::globalInstance()->start([]() {
        QString diag;
        DirectHdrLauncher::MpvVersion ver;
        const QString found = probeMpvCandidatesSync(&diag, &ver);
        {
            QMutexLocker lk(&g_mpvProbeMutex);
            g_cachedHealthyMpv = found;
            g_cachedMpvDiag = diag;
            g_cachedMpvVersion = ver;
        }
        g_mpvProbeDone.store(true, std::memory_order_release);
    });
}

QString DirectHdrLauncher::sanitizeHeaderValue(const QString &raw) {
    QString out = raw;
    out.remove(QLatin1Char('\r'));
    out.remove(QLatin1Char('\n'));
    out.remove(QChar(0));
    return out.trimmed();
}

bool DirectHdrLauncher::writePrivateFile0600(const QString &path, const QByteArray &data) {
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

QString DirectHdrLauncher::findWorkingMpvBinary(QString *diagOut, MpvVersion *versionOut) {
    if (g_mpvProbeDone.load(std::memory_order_acquire)) {
        QMutexLocker lk(&g_mpvProbeMutex);
        if (!g_cachedHealthyMpv.isEmpty() && QFileInfo::exists(g_cachedHealthyMpv)) {
            if (versionOut) *versionOut = g_cachedMpvVersion;
            return g_cachedHealthyMpv;
        }
        if (diagOut && !g_cachedMpvDiag.isEmpty()) {
            *diagOut = g_cachedMpvDiag;
        }
    }
    MpvVersion ver;
    const QString found = probeMpvCandidatesSync(diagOut, &ver);
    if (!found.isEmpty()) {
        QMutexLocker lk(&g_mpvProbeMutex);
        g_cachedHealthyMpv = found;
        g_cachedMpvVersion = ver;
        g_mpvProbeDone.store(true, std::memory_order_release);
        if (versionOut) *versionOut = ver;
    }
    return found;
}

void DirectHdrLauncher::cleanupTempFiles() {
    if (!m_ipcPath.isEmpty()) {
        QFile::remove(m_ipcPath);
        m_ipcPath.clear();
    }
    if (!m_headerCfgPath.isEmpty()) {
        QFile::remove(m_headerCfgPath);
        m_headerCfgPath.clear();
    }
}

bool DirectHdrLauncher::launch(const DirectHdrLaunchParams &p, QString *errorOut) {
    if (p.mediaPath.isEmpty()) {
        return false;
    }
    // 100% NON-BLOCKING stop of any previous instance (unique per-generation IPC & header paths avoid races!)
    stop(false);

    QString probeDiag;
    MpvVersion mpvVer;
    const QString mpvBin = findWorkingMpvBinary(&probeDiag, &mpvVer);
    if (mpvBin.isEmpty()) {
        const QString msg = QStringLiteral("Cinema Direct HDR 启动失败：%1").arg(probeDiag);
        if (errorOut) *errorOut = msg;
        emit processError(msg);
        emit fallbackToEmbeddedRequested(msg);
        return false;
    }

    const bool isWayland = QGuiApplication::platformName().contains(QStringLiteral("wayland"), Qt::CaseInsensitive);
    const QString runtimeDir = UrlSanitizer::privateRuntimeDir();
    const qint64 pid = QCoreApplication::applicationPid();
    const uint64_t gen = ++m_launchGen;
    m_ipcPath = runtimeDir + QStringLiteral("/lumacinema-direct-%1-%2.sock").arg(pid).arg(gen);
    QFile::remove(m_ipcPath);

    const bool useVsInterp = (p.interpolationMode == QStringLiteral("mvtools") || p.interpolationMode == QStringLiteral("rife")
                              || p.interpolationMode == QStringLiteral("nvof"))
                             && !p.interpScriptFile.isEmpty()
                             && QFileInfo::exists(p.interpScriptFile);
    const auto route = HwDecRouter::computeEffectiveHwdec(
        p.hwdecEnabled, useVsInterp, RenderBackendMode::CinemaDirectWaylandVk,
        p.codec, p.isNvidia, p.supportsVulkanVideo, false);
    m_hwdecReason = route.reason;
    const QString effectiveHwdec = route.hwdecOption;

    QStringList args = buildVersionCompatibleCoreArgs(p, mpvVer, isWayland, effectiveHwdec, m_ipcPath);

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

    // Pass remote HTTP auth headers strictly via atomic 0600 temp include file
    if (!p.httpHeaders.isEmpty()) {
        QStringList cleanHdrs;
        for (const QString &h : p.httpHeaders) {
            const QString c = sanitizeHeaderValue(h);
            if (!c.isEmpty()) cleanHdrs << c;
        }
        if (!cleanHdrs.isEmpty()) {
            m_headerCfgPath = runtimeDir + QStringLiteral("/lumacinema-direct-%1-%2-hdr.conf").arg(pid).arg(gen);
            const QByteArray payload = ("http-header-fields=" + cleanHdrs.join(QLatin1Char(',')) + "\n").toUtf8();
            if (writePrivateFile0600(m_headerCfgPath, payload)) {
                args << QStringLiteral("--include=%1").arg(m_headerCfgPath);
            }
        }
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

    QString launchTarget = p.mediaPath;
    if (launchTarget.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive) ||
        launchTarget.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive)) {
        QUrl u(launchTarget);
        if (u.isValid() && (!u.userName().isEmpty() || !u.password().isEmpty())) {
            u.setUserName(QString());
            u.setPassword(QString());
            launchTarget = u.toString();
        }
    }
    args << launchTarget;

    m_lastSyncedPos = p.startPosition;
    m_ipcConnectedOnce = false;
    m_paused = false;
    m_proc = new QProcess(this);
    m_proc->setProcessChannelMode(QProcess::SeparateChannels);

    connect(m_proc, &QProcess::finished, this, [this](int exitCode, QProcess::ExitStatus exitStatus) {
        m_pollTimer->stop();
        m_ipcConnectTimer->stop();
        resetIpcSocket();
        QString stderrText;
        QString stdoutText;
        if (m_proc) {
            stderrText = QString::fromUtf8(m_proc->readAllStandardError()).trimmed();
            stdoutText = QString::fromUtf8(m_proc->readAllStandardOutput()).trimmed();
            m_proc->deleteLater();
            m_proc = nullptr;
        }
        cleanupTempFiles();

        const bool wasConfirmedActive = m_active && m_ipcConnectedOnce;
        const bool failedBeforeConnect = !m_ipcConnectedOnce;
        m_active = false;
        m_ipcConnectedOnce = false;
        m_paused = true;
        if (wasConfirmedActive) {
            emit pausedChanged(true);
            emit activeChanged(false);
        }

        const bool abnormalExit = (exitStatus != QProcess::NormalExit || (exitCode != 0 && exitCode != 4));
        if (!abnormalExit && m_lastSyncedPos >= 0.0) {
            emit positionSynced(m_lastSyncedPos, true);
        }

        if (abnormalExit) {
            const QString combined = (!stderrText.isEmpty() ? stderrText : stdoutText);
            QString summary = combined.section(QLatin1Char('\n'), -2).trimmed();
            if (summary.isEmpty()) {
                summary = QStringLiteral("退出码 %1").arg(exitCode);
            }
            qWarning().noquote() << "[LumaCinema DirectHDR] exited abnormally code=" << exitCode
                                 << "status=" << exitStatus << "err=" << stderrText.left(400)
                                 << "out=" << stdoutText.left(400);
            const QString errMsg = QStringLiteral("Cinema Direct HDR 异常退出：%1").arg(summary);
            emit processError(errMsg);
            if (failedBeforeConnect) {
                emit fallbackToEmbeddedRequested(summary);
            } else if (m_lastSyncedPos >= 0.0) {
                emit positionSynced(m_lastSyncedPos, true);
            }
        }
    });

    connect(m_proc, &QProcess::errorOccurred, this, [this, mpvBin](QProcess::ProcessError err) {
        if (err == QProcess::FailedToStart) {
            m_pollTimer->stop();
            m_ipcConnectTimer->stop();
            resetIpcSocket();
            cleanupTempFiles();
            if (m_proc) {
                m_proc->deleteLater();
                m_proc = nullptr;
            }
            const bool wasConfirmedActive = m_active && m_ipcConnectedOnce;
            m_active = false;
            m_ipcConnectedOnce = false;
            m_paused = true;
            if (wasConfirmedActive) {
                emit pausedChanged(true);
                emit activeChanged(false);
            }
            qWarning().noquote() << "[LumaCinema DirectHDR] FailedToStart bin=" << mpvBin;
            const QString msg = QStringLiteral("无法启动 Cinema Direct HDR (%1)").arg(mpvBin);
            emit processError(msg);
            emit fallbackToEmbeddedRequested(msg);
        }
    });

    // Fully asynchronous QProcess::start + ordered persistent IPC socket (LNX-03 & LNX-11):
    // Pass authoritative LUMA_NVOF_PLUGIN path so .vpy always loads the exact matched .so!
    if (!p.nvofPluginPath.isEmpty()) {
        QProcessEnvironment procEnv = QProcessEnvironment::systemEnvironment();
        procEnv.insert(QStringLiteral("LUMA_NVOF_PLUGIN"), p.nvofPluginPath);
        m_proc->setProcessEnvironment(procEnv);
    }
    qInfo().noquote() << "[LumaCinema DirectHDR] launching bin=" << mpvBin
                      << "ver=" << mpvVer.major << "." << mpvVer.minor << "ipc=" << m_ipcPath;
    m_proc->start(mpvBin, args);
    m_active = true;
    m_ipcConnectTimer->start();
    m_pollTimer->start();
    return true;
}

void DirectHdrLauncher::resetIpcSocket() {
    m_ipcQueue.clear();
    m_ipcReadBuf.clear();
    if (m_ipcSock) {
        m_ipcSock->disconnect(this);
        m_ipcSock->abort();
        m_ipcSock->deleteLater();
        m_ipcSock = nullptr;
    }
}

void DirectHdrLauncher::ensureIpcConnected() {
    if (!m_active || m_ipcPath.isEmpty()) {
        m_ipcConnectTimer->stop();
        return;
    }
    if (m_ipcSock && m_ipcSock->state() == QLocalSocket::ConnectedState) {
        m_ipcConnectTimer->stop();
        return;
    }
    if (!QFileInfo::exists(m_ipcPath)) {
        return;
    }
    if (!m_ipcSock) {
        m_ipcSock = new QLocalSocket(this);
        connect(m_ipcSock, &QLocalSocket::connected, this, [this]() {
            m_ipcConnectTimer->stop();
            if (!m_ipcConnectedOnce) {
                m_ipcConnectedOnce = true;
                emit activeChanged(true);
                emit pausedChanged(false);
            }
            flushIpcQueue();
            pollStateAsync();
        });
        connect(m_ipcSock, &QLocalSocket::readyRead, this, &DirectHdrLauncher::onIpcReadyRead);
        connect(m_ipcSock, &QLocalSocket::disconnected, this, [this]() {
            m_ipcReadBuf.clear();
            if (m_active && !m_ipcConnectTimer->isActive()) {
                m_ipcConnectTimer->start();
            }
        });
    }
    if (m_ipcSock->state() == QLocalSocket::UnconnectedState) {
        m_ipcSock->connectToServer(m_ipcPath);
    }
}

void DirectHdrLauncher::flushIpcQueue() {
    if (!m_ipcSock || m_ipcSock->state() != QLocalSocket::ConnectedState) {
        return;
    }
    while (!m_ipcQueue.isEmpty()) {
        m_ipcSock->write(m_ipcQueue.takeFirst());
    }
    m_ipcSock->flush();
}

void DirectHdrLauncher::onIpcReadyRead() {
    if (!m_ipcSock || !m_active) return;
    constexpr qint64 kMaxIpcBuf = 1024 * 1024;
    m_ipcReadBuf.append(m_ipcSock->readAll());
    if (m_ipcReadBuf.size() > kMaxIpcBuf) {
        m_ipcReadBuf.clear();
        return;
    }

    QVariantMap telemetry;
    bool gotPos = false;
    double posVal = -1.0;

    while (true) {
        const int nl = m_ipcReadBuf.indexOf('\n');
        if (nl < 0) break;
        const QByteArray line = m_ipcReadBuf.left(nl).trimmed();
        m_ipcReadBuf.remove(0, nl + 1);
        if (line.isEmpty()) continue;

        const QJsonObject obj = QJsonDocument::fromJson(line).object();
        if (obj.value(QStringLiteral("error")).toString() != QStringLiteral("success")) {
            continue;
        }
        const int rid = obj.value(QStringLiteral("request_id")).toInt(0);
        const QJsonValue data = obj.value(QStringLiteral("data"));
        switch (rid) {
        case 1:
            if (data.isDouble()) {
                posVal = data.toDouble(-1.0);
                gotPos = (posVal >= 0.0);
            }
            break;
        case 2:
            if (data.isBool()) {
                const bool p = data.toBool();
                if (m_paused != p) {
                    m_paused = p;
                    if (m_pollTimer) {
                        m_pollTimer->setInterval(m_paused ? 2000 : 1000);
                    }
                    emit pausedChanged(p);
                }
            }
            break;
        case 3:
            if (data.isDouble()) telemetry[QStringLiteral("duration")] = data.toDouble();
            break;
        case 4:
            if (data.isDouble()) telemetry[QStringLiteral("volume")] = data.toDouble();
            break;
        case 5:
            if (data.isBool()) telemetry[QStringLiteral("muted")] = data.toBool();
            break;
        case 6:
            if (data.isDouble()) telemetry[QStringLiteral("speed")] = data.toDouble();
            break;
        case 7:
            if (data.isBool()) telemetry[QStringLiteral("eofReached")] = data.toBool();
            break;
        case 8:
            if (data.isString()) telemetry[QStringLiteral("outGamma")] = data.toString();
            break;
        case 9:
            if (data.isString()) telemetry[QStringLiteral("outPrimaries")] = data.toString();
            break;
        case 10:
            if (data.isDouble()) telemetry[QStringLiteral("outMaxLuma")] = data.toDouble();
            break;
        case 11:
            if (data.isObject()) telemetry[QStringLiteral("osdDimensions")] = data.toObject().toVariantMap();
            break;
        case 12:
            if (data.isString()) telemetry[QStringLiteral("hwdecCurrent")] = data.toString();
            break;
        case 13:
            if (data.isString()) telemetry[QStringLiteral("videoCodec")] = data.toString();
            break;
        case 14:
            if (data.isDouble()) telemetry[QStringLiteral("width")] = data.toInt();
            break;
        case 15:
            if (data.isDouble()) telemetry[QStringLiteral("height")] = data.toInt();
            break;
        case 16:
            if (data.isString()) telemetry[QStringLiteral("gamma")] = data.toString();
            break;
        case 17:
            if (data.isString()) telemetry[QStringLiteral("primaries")] = data.toString();
            break;
        case 18:
            if (data.isString()) telemetry[QStringLiteral("hwPixelFormat")] = data.toString();
            break;
        case 19:
            if (data.isString()) telemetry[QStringLiteral("pixelFormat")] = data.toString();
            break;
        case 20:
            if (data.isDouble()) telemetry[QStringLiteral("fps")] = data.toDouble();
            break;
        case 21:
            if (data.isDouble()) telemetry[QStringLiteral("videoBitrateKbps")] = data.toDouble() / 1000.0;
            break;
        case 22:
            if (data.isString()) telemetry[QStringLiteral("audioCodec")] = data.toString();
            break;
        default:
            break;
        }
    }

    if (gotPos) {
        const bool moved = (m_lastSyncedPos < 0.0) || (std::abs(posVal - m_lastSyncedPos) >= 0.05);
        if (!m_paused || moved) {
            m_lastSyncedPos = posVal;
            emit positionSynced(posVal, false);
        }
    }
    if (!telemetry.isEmpty()) {
        emit telemetrySynced(telemetry);
    }
}

void DirectHdrLauncher::stop(bool waitSynchronously) {
    m_pollTimer->stop();
    m_ipcConnectTimer->stop();
    if (m_proc) {
        if (waitSynchronously) {
            if (m_ipcSock && m_ipcSock->state() == QLocalSocket::ConnectedState) {
                m_ipcSock->write("{\"command\":[\"get_property\",\"time-pos\"],\"request_id\":1}\n");
                m_ipcSock->flush();
                if (m_ipcSock->waitForReadyRead(60)) {
                    while (m_ipcSock->canReadLine()) {
                        const QJsonObject obj = QJsonDocument::fromJson(m_ipcSock->readLine()).object();
                        if (obj.value(QStringLiteral("request_id")).toInt() == 1) {
                            const double pos = obj.value(QStringLiteral("data")).toDouble(-1.0);
                            if (pos >= 0.0) m_lastSyncedPos = pos;
                        }
                    }
                }
                m_ipcSock->write("{\"command\":[\"quit\"]}\n");
                m_ipcSock->flush();
                m_ipcSock->waitForBytesWritten(30);
            }
            resetIpcSocket();
            m_proc->disconnect(this);
            m_proc->terminate();
            if (!m_proc->waitForFinished(800)) {
                m_proc->kill();
                m_proc->waitForFinished(300);
            }
            m_proc->deleteLater();
            m_proc = nullptr;
            cleanupTempFiles();
        } else {
            if (m_ipcSock && m_ipcSock->state() == QLocalSocket::ConnectedState) {
                m_ipcSock->write("{\"command\":[\"quit\"]}\n");
                m_ipcSock->flush();
            }
            resetIpcSocket();
            QProcess *proc = m_proc;
            m_proc->disconnect(this);
            m_proc = nullptr;
            const QString oldIpc = m_ipcPath;
            const QString oldHdr = m_headerCfgPath;
            m_ipcPath.clear();
            m_headerCfgPath.clear();

            proc->terminate();
            connect(proc, &QProcess::finished, proc, [proc, oldIpc, oldHdr]() {
                if (!oldIpc.isEmpty()) QFile::remove(oldIpc);
                if (!oldHdr.isEmpty()) QFile::remove(oldHdr);
                proc->deleteLater();
            });
            QTimer::singleShot(1200, proc, [proc]() {
                if (proc->state() != QProcess::NotRunning) {
                    proc->kill();
                }
            });
        }
    } else {
        resetIpcSocket();
        cleanupTempFiles();
    }

    if (m_active) {
        m_active = false;
        m_paused = true;
        emit pausedChanged(true);
        emit activeChanged(false);
        if (m_lastSyncedPos >= 0.0) {
            emit positionSynced(m_lastSyncedPos, true);
        }
    }
}

void DirectHdrLauncher::pollStateAsync() {
    if (!m_active || m_ipcPath.isEmpty()) return;
    ensureIpcConnected();
    if (!m_ipcSock || m_ipcSock->state() != QLocalSocket::ConnectedState) return;

    static const QByteArray kPollBatch =
        "{\"command\":[\"get_property\",\"time-pos\"],\"request_id\":1}\n"
        "{\"command\":[\"get_property\",\"pause\"],\"request_id\":2}\n"
        "{\"command\":[\"get_property\",\"duration\"],\"request_id\":3}\n"
        "{\"command\":[\"get_property\",\"volume\"],\"request_id\":4}\n"
        "{\"command\":[\"get_property\",\"mute\"],\"request_id\":5}\n"
        "{\"command\":[\"get_property\",\"speed\"],\"request_id\":6}\n"
        "{\"command\":[\"get_property\",\"eof-reached\"],\"request_id\":7}\n"
        "{\"command\":[\"get_property\",\"video-out-params/gamma\"],\"request_id\":8}\n"
        "{\"command\":[\"get_property\",\"video-out-params/primaries\"],\"request_id\":9}\n"
        "{\"command\":[\"get_property\",\"video-out-params/max-luma\"],\"request_id\":10}\n"
        "{\"command\":[\"get_property\",\"osd-dimensions\"],\"request_id\":11}\n"
        "{\"command\":[\"get_property\",\"hwdec-current\"],\"request_id\":12}\n"
        "{\"command\":[\"get_property\",\"video-format\"],\"request_id\":13}\n"
        "{\"command\":[\"get_property\",\"video-params/w\"],\"request_id\":14}\n"
        "{\"command\":[\"get_property\",\"video-params/h\"],\"request_id\":15}\n"
        "{\"command\":[\"get_property\",\"video-params/gamma\"],\"request_id\":16}\n"
        "{\"command\":[\"get_property\",\"video-params/primaries\"],\"request_id\":17}\n"
        "{\"command\":[\"get_property\",\"video-params/hw-pixelformat\"],\"request_id\":18}\n"
        "{\"command\":[\"get_property\",\"video-params/pixelformat\"],\"request_id\":19}\n"
        "{\"command\":[\"get_property\",\"container-fps\"],\"request_id\":20}\n"
        "{\"command\":[\"get_property\",\"video-bitrate\"],\"request_id\":21}\n"
        "{\"command\":[\"get_property\",\"audio-codec-name\"],\"request_id\":22}\n";
    m_ipcSock->write(kPollBatch);
    m_ipcSock->flush();
}

void DirectHdrLauncher::sendCommandAsync(const QJsonArray &command) {
    if (!m_active || m_ipcPath.isEmpty()) return;
    const QJsonObject cmd{{QStringLiteral("command"), command}};
    QByteArray line = QJsonDocument(cmd).toJson(QJsonDocument::Compact);
    line.append('\n');

    // Ordered FIFO command queue over the single persistent IPC socket (eliminates QThreadPool races!)
    if (m_ipcQueue.size() < 256) {
        m_ipcQueue.append(std::move(line));
    }
    ensureIpcConnected();
    flushIpcQueue();
}

void DirectHdrLauncher::pushShaderOptsAsync(const QString &shaderOpts) {
    sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("glsl-shader-opts"), shaderOpts});
}

void DirectHdrLauncher::setPausedAsync(bool pause) {
    m_paused = pause;
    emit pausedChanged(pause);
    sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("pause"), pause});
}

void DirectHdrLauncher::seekAbsoluteAsync(double seconds) {
    sendCommandAsync(QJsonArray{QStringLiteral("seek"), std::max(0.0, seconds), QStringLiteral("absolute")});
}

void DirectHdrLauncher::seekRelativeAsync(double deltaSeconds) {
    sendCommandAsync(QJsonArray{QStringLiteral("seek"), deltaSeconds, QStringLiteral("relative")});
}

void DirectHdrLauncher::setVolumeAsync(double vol) {
    sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("volume"), vol});
}

void DirectHdrLauncher::setMutedAsync(bool mute) {
    sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("mute"), mute});
}

void DirectHdrLauncher::setSpeedAsync(double spd) {
    sendCommandAsync(QJsonArray{QStringLiteral("set_property"), QStringLiteral("speed"), spd});
}

} // namespace luma
