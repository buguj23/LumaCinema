#include "backend/DirectHdrLauncher.hpp"
#include "backend/MpvIpcProtocol.hpp"
#include "core/HwDecRouter.hpp"
#include "core/UrlSanitizer.hpp"
#include "display/WaylandDisplayAdapter.hpp"
#include "display/WaylandSubsurfaceMpvHost.hpp"

#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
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
#include <algorithm>
#include <chrono>
#include <cmath>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace luma {

namespace {
constexpr qint64 kDefaultNegativeMpvProbeTtlMs = 30000;
constexpr qint64 kSyncIpcReadBudgetMs = 25;
constexpr qint64 kSyncIpcWriteBudgetMs = 15;
constexpr qint64 kSyncTerminateBudgetMs = 250;
constexpr qint64 kSyncKillBudgetMs = 100;

QMutex g_mpvProbeMutex;
QString g_cachedHealthyMpv;
QString g_cachedMpvDiag;
DirectHdrLauncher::MpvVersion g_cachedMpvVersion;
std::chrono::steady_clock::time_point g_mpvProbeTimestamp{};
bool g_mpvProbeDone = false;
qint64 g_negativeMpvProbeTtlMs = kDefaultNegativeMpvProbeTtlMs;
DirectHdrLauncher::MpvProbeFn g_mpvProbeFnForTest;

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

QString runMpvProbe(QString *diagOut, DirectHdrLauncher::MpvVersion *verOut) {
    DirectHdrLauncher::MpvProbeFn testFn;
    {
        QMutexLocker lk(&g_mpvProbeMutex);
        testFn = g_mpvProbeFnForTest;
    }
    if (testFn) {
        return testFn(diagOut, verOut);
    }
    return probeMpvCandidatesSync(diagOut, verOut);
}

bool tryGetCachedMpvBinary(QString *binOut, QString *diagOut, DirectHdrLauncher::MpvVersion *verOut) {
    QMutexLocker lk(&g_mpvProbeMutex);
    if (!g_mpvProbeDone) {
        return false;
    }
    if (!g_cachedHealthyMpv.isEmpty()) {
        if (QFileInfo::exists(g_cachedHealthyMpv)) {
            if (binOut) *binOut = g_cachedHealthyMpv;
            if (verOut) *verOut = g_cachedMpvVersion;
            return true;
        }
        g_mpvProbeDone = false;
        g_cachedHealthyMpv.clear();
        return false;
    }
    const auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - g_mpvProbeTimestamp)
                           .count();
    if (ageMs >= 0 && ageMs < g_negativeMpvProbeTtlMs) {
        if (binOut) binOut->clear();
        if (diagOut) {
            *diagOut = g_cachedMpvDiag.isEmpty()
                           ? QStringLiteral("未找到可用的 mpv 可执行文件")
                           : g_cachedMpvDiag;
        }
        if (verOut) *verOut = {};
        return true;
    }
    g_mpvProbeDone = false;
    return false;
}

void recordMpvProbeResult(const QString &found, const QString &diag, DirectHdrLauncher::MpvVersion ver) {
    QMutexLocker lk(&g_mpvProbeMutex);
    g_cachedHealthyMpv = found;
    g_cachedMpvDiag = diag;
    g_cachedMpvVersion = ver;
    g_mpvProbeTimestamp = std::chrono::steady_clock::now();
    g_mpvProbeDone = true;
}
} // namespace

DirectHdrLauncher::DirectHdrLauncher(QObject *parent)
    : QObject(parent), m_emitter(std::make_shared<SafeEmitter<DirectHdrLauncher>>(this)) {
    m_ipcConnectTimer = new QTimer(this);
    m_ipcConnectTimer->setInterval(120);
    connect(m_ipcConnectTimer, &QTimer::timeout, this, &DirectHdrLauncher::ensureIpcConnected);
}

DirectHdrLauncher::~DirectHdrLauncher() {
    m_emitter->invalidate();
    stop(true);
}

void DirectHdrLauncher::setWaylandDisplayAdapter(WaylandDisplayAdapter *adapter) {
    m_waylandAdapter = adapter;
    if (m_subsurfaceHost) {
        m_subsurfaceHost->setDisplayAdapter(adapter);
    }
}

void DirectHdrLauncher::clearMpvProbeCache() {
    QMutexLocker lk(&g_mpvProbeMutex);
    g_mpvProbeDone = false;
    g_cachedHealthyMpv.clear();
    g_cachedMpvDiag.clear();
    g_cachedMpvVersion = {};
    g_mpvProbeTimestamp = {};
}

void DirectHdrLauncher::setMpvProbeFnForTest(MpvProbeFn fn) {
    QMutexLocker lk(&g_mpvProbeMutex);
    g_mpvProbeFnForTest = std::move(fn);
}

void DirectHdrLauncher::setNegativeMpvProbeTtlMsForTest(qint64 ttlMs) {
    QMutexLocker lk(&g_mpvProbeMutex);
    g_negativeMpvProbeTtlMs = ttlMs >= 0 ? ttlMs : kDefaultNegativeMpvProbeTtlMs;
}

QString DirectHdrLauncher::findWorkingMpvBinaryForTest(QString *diagOut, MpvVersion *versionOut) {
    return findWorkingMpvBinary(diagOut, versionOut);
}

void DirectHdrLauncher::attachProcessForTest(QProcess *proc) {
    m_proc = proc;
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
    QString cachedBin;
    if (tryGetCachedMpvBinary(&cachedBin, diagOut, versionOut)) {
        return cachedBin;
    }
    QString diag;
    MpvVersion ver;
    const QString found = runMpvProbe(&diag, &ver);
    recordMpvProbeResult(found, diag, ver);
    if (diagOut && !diag.isEmpty()) {
        *diagOut = diag;
    }
    if (versionOut && !found.isEmpty()) {
        *versionOut = ver;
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

bool DirectHdrLauncher::launch(const DirectHdrLaunchParams &rawParams, QString *errorOut) {
    if (!isValidLaunchTarget(rawParams.mediaPath)) {
        return false;
    }
    // 100% NON-BLOCKING stop of any previous instance (unique per-generation IPC & header paths avoid races!)
    stop(false);

    DirectHdrVramDecision vramDecision;
    const DirectHdrLaunchParams p = applyLowVramDegradation(rawParams, &vramDecision);
    if (vramDecision.lowVram && !vramDecision.warningMessage.isEmpty()) {
        qWarning().noquote() << "[LumaCinema DirectHDR] Low VRAM guard:" << vramDecision.warningMessage;
        emit lowVramWarning(vramDecision.warningMessage);
    }

    const uint64_t gen = ++m_launchGen;

    QString mpvBin;
    QString probeDiag;
    MpvVersion mpvVer;
    if (tryGetCachedMpvBinary(&mpvBin, &probeDiag, &mpvVer)) {
        if (mpvBin.isEmpty()) {
            const QString msg = QStringLiteral("Cinema Direct HDR 启动失败：%1").arg(probeDiag);
            if (errorOut) *errorOut = msg;
            emit processError(msg);
            emit fallbackToEmbeddedRequested(msg);
            return false;
        }
        return finishLaunchWithMpv(gen, p, mpvBin, mpvVer, errorOut);
    }

    // Probe mpv off the UI thread so launch() never stalls on synchronous QProcess::waitForFinished.
    auto emitter = m_emitter;
    QThreadPool::globalInstance()->start([emitter, gen, p]() {
        QString diag;
        MpvVersion ver;
        const QString found = runMpvProbe(&diag, &ver);
        recordMpvProbeResult(found, diag, ver);
        emitter->post([gen, p, found, diag, ver](DirectHdrLauncher *self) {
            if (self->m_launchGen != gen) {
                return;
            }
            if (found.isEmpty()) {
                const QString effectiveDiag = diag.isEmpty()
                                                  ? QStringLiteral("未找到可用的 mpv 可执行文件")
                                                  : diag;
                const QString msg = QStringLiteral("Cinema Direct HDR 启动失败：%1").arg(effectiveDiag);
                emit self->processError(msg);
                emit self->fallbackToEmbeddedRequested(msg);
                return;
            }
            self->finishLaunchWithMpv(gen, p, found, ver, nullptr);
        });
    });
    return true;
}

bool DirectHdrLauncher::finishLaunchWithMpv(uint64_t gen,
                                            const DirectHdrLaunchParams &p,
                                            const QString &mpvBin,
                                            MpvVersion mpvVer,
                                            QString *errorOut) {
    Q_UNUSED(errorOut);
    const bool isWayland = QGuiApplication::platformName().contains(QStringLiteral("wayland"), Qt::CaseInsensitive);
    const QString runtimeDir = UrlSanitizer::privateRuntimeDir();
    const qint64 pid = QCoreApplication::applicationPid();
    m_ipcPath = runtimeDir + QStringLiteral("/lumacinema-direct-%1-%2.sock").arg(pid).arg(gen);
    QFile::remove(m_ipcPath);

    const bool useVsInterp = (p.interpolationMode == QStringLiteral("mvtools") || p.interpolationMode == QStringLiteral("rife")
                              || p.interpolationMode == QStringLiteral("nvof"))
                             && !p.interpScriptFile.isEmpty()
                             && QFileInfo::exists(p.interpScriptFile);
    const auto route = HwDecRouter::computeEffectiveHwdec(
        p.hwdecEnabled && !p.softwareRenderer, useVsInterp, RenderBackendMode::CinemaDirectWaylandVk,
        p.codec, p.isNvidia, p.supportsVulkanVideo, false);
    m_hwdecReason = route.reason;
    if (p.softwareRenderer) m_hwdecReason = QStringLiteral("Software Vulkan renderer; using CPU decode");
    const QString effectiveHwdec = route.hwdecOption;

    // Pass remote HTTP auth headers strictly via atomic 0600 temp include file
    QString headerCfgPath;
    if (!p.httpHeaders.isEmpty()) {
        QStringList cleanHdrs;
        for (const QString &h : p.httpHeaders) {
            const QString c = sanitizeHeaderValue(h);
            if (!c.isEmpty()) cleanHdrs << c;
        }
        if (!cleanHdrs.isEmpty()) {
            const QString candidatePath =
                runtimeDir + QStringLiteral("/lumacinema-direct-%1-%2-hdr.conf").arg(pid).arg(gen);
            const QByteArray payload = ("http-header-fields=" + cleanHdrs.join(QLatin1Char(',')) + "\n").toUtf8();
            if (writePrivateFile0600(candidatePath, payload)) {
                m_headerCfgPath = candidatePath;
                headerCfgPath = candidatePath;
            }
        }
    }

    int waylandClientFd = -1;
    bool useWaylandSubsurface = false;
#ifdef Q_OS_UNIX
    if (isWayland && m_waylandAdapter && m_waylandAdapter->isConnected()
        && m_waylandAdapter->nativeDisplay() && m_waylandAdapter->subcompositor()
        && m_waylandAdapter->parentSurface()) {
        if (!m_subsurfaceHost) {
            m_subsurfaceHost = std::make_unique<WaylandSubsurfaceMpvHost>(m_waylandAdapter.data(), this);
            connect(m_subsurfaceHost.get(), &WaylandSubsurfaceMpvHost::surfaceLost, this,
                    [this](const QString &reason) {
                        if (m_active && m_embeddedWaylandSubsurface) {
                            qWarning().noquote() << "[LumaCinema DirectHDR] Wayland subsurface lost:" << reason;
                        }
                    });
        } else {
            m_subsurfaceHost->setDisplayAdapter(m_waylandAdapter.data());
        }
        if (m_subsurfaceHost->start()) {
            waylandClientFd = m_subsurfaceHost->takeClientSocketFd();
            useWaylandSubsurface = (waylandClientFd >= 0);
        }
    }
#endif
    m_embeddedWaylandSubsurface = useWaylandSubsurface;

    const QStringList args = buildLaunchArgs(
        p, mpvVer, isWayland, effectiveHwdec, m_ipcPath, headerCfgPath, useWaylandSubsurface);
    if (args.isEmpty()) {
#ifdef Q_OS_UNIX
        if (waylandClientFd >= 0) {
            ::close(waylandClientFd);
            waylandClientFd = -1;
        }
#endif
        if (m_subsurfaceHost) {
            m_subsurfaceHost->teardown();
        }
        m_embeddedWaylandSubsurface = false;
        cleanupTempFiles();
        return false;
    }

    m_lastSyncedPos = p.startPosition;
    m_ipcConnectedOnce = false;
    m_paused = false;
    m_proc = new QProcess(this);
    m_proc->setProcessChannelMode(QProcess::SeparateChannels);

    connect(m_proc, &QProcess::finished, this, [this](int exitCode, QProcess::ExitStatus exitStatus) {
        m_ipcConnectTimer->stop();
        resetIpcSocket();
        if (m_subsurfaceHost) {
            m_subsurfaceHost->teardown();
        }
        m_embeddedWaylandSubsurface = false;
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
            clearMpvProbeCache();
            m_ipcConnectTimer->stop();
            resetIpcSocket();
            if (m_subsurfaceHost) {
                m_subsurfaceHost->teardown();
            }
            m_embeddedWaylandSubsurface = false;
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
    // Pass authoritative LUMA_NVOF_PLUGIN path and WAYLAND_SOCKET=<fd> (with FD_CLOEXEC cleared
    // strictly on the inherited child FD in pre-exec setup).
    QProcessEnvironment procEnv = QProcessEnvironment::systemEnvironment();
    bool hasCustomEnv = false;
    if (!p.nvofPluginPath.isEmpty()) {
        procEnv.insert(QStringLiteral("LUMA_NVOF_PLUGIN"), p.nvofPluginPath);
        hasCustomEnv = true;
    }
#ifdef Q_OS_UNIX
    if (waylandClientFd >= 0) {
        procEnv.remove(QStringLiteral("WAYLAND_DISPLAY"));
        procEnv.insert(QStringLiteral("WAYLAND_SOCKET"), QString::number(waylandClientFd));
        hasCustomEnv = true;
        m_proc->setChildProcessModifier([waylandClientFd]() {
            const int flags = ::fcntl(waylandClientFd, F_GETFD);
            if (flags >= 0) {
                ::fcntl(waylandClientFd, F_SETFD, flags & ~FD_CLOEXEC);
            }
        });
    }
#endif
    if (hasCustomEnv) {
        m_proc->setProcessEnvironment(procEnv);
    }
    qInfo().noquote() << "[LumaCinema DirectHDR] launching bin=" << mpvBin
                      << "ver=" << mpvVer.major << "." << mpvVer.minor
                      << "ipc=" << m_ipcPath
                      << "waylandSubsurface=" << useWaylandSubsurface;
    m_proc->start(mpvBin, args);
#ifdef Q_OS_UNIX
    // Immediately close parent's copy of the client FD so EOF propagates immediately on mpv exit/crash.
    if (waylandClientFd >= 0) {
        ::close(waylandClientFd);
        waylandClientFd = -1;
    }
#endif
    m_active = true;
    m_ipcConnectTimer->start();
    return true;
}

void DirectHdrLauncher::resetIpcSocket() {
    m_ipcQueue.clear();
    m_ipcReadBuf.clear();
    m_activeVideoOutput.clear();
    m_estimatedFrameNumber = 0;
    m_droppedFrames = 0;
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
            subscribeStateAsync();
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
        const int rid = MpvIpcProtocol::propertyId(obj);
        if (rid == 0) continue;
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
        case 23:
            m_activeVideoOutput = data.toString();
            break;
        case 24:
            if (data.isDouble()) m_estimatedFrameNumber = static_cast<uint64_t>(std::max<qint64>(0, data.toInteger()));
            break;
        case 25:
            if (data.isDouble()) m_droppedFrames = static_cast<uint64_t>(std::max<qint64>(0, data.toInteger()));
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
    ++m_launchGen;
    m_ipcConnectTimer->stop();
    if (m_subsurfaceHost) {
        m_subsurfaceHost->teardown();
    }
    m_embeddedWaylandSubsurface = false;
    if (m_proc) {
        if (waitSynchronously) {
            QElapsedTimer deadline;
            deadline.start();
            if (m_ipcSock && m_ipcSock->state() == QLocalSocket::ConnectedState) {
                m_ipcSock->write("{\"command\":[\"get_property\",\"time-pos\"],\"request_id\":1}\n");
                m_ipcSock->flush();
                if (m_ipcSock->waitForReadyRead(static_cast<int>(kSyncIpcReadBudgetMs))) {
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
                m_ipcSock->waitForBytesWritten(static_cast<int>(kSyncIpcWriteBudgetMs));
            }
            resetIpcSocket();
            m_proc->disconnect(this);
            m_proc->terminate();
            const qint64 remainingTerminateMs = std::max<qint64>(1, kSyncTerminateBudgetMs - deadline.elapsed());
            if (!m_proc->waitForFinished(static_cast<int>(remainingTerminateMs))) {
                m_proc->kill();
                m_proc->waitForFinished(static_cast<int>(kSyncKillBudgetMs));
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

void DirectHdrLauncher::subscribeStateAsync() {
    if (!m_active || m_ipcPath.isEmpty()) return;
    ensureIpcConnected();
    if (!m_ipcSock || m_ipcSock->state() != QLocalSocket::ConnectedState) return;

    static const QByteArray observations = MpvIpcProtocol::observationBatch();
    m_ipcSock->write(observations);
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
