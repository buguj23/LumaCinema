#include "backend/DirectHdrLauncher.hpp"
#include "core/HwDecRouter.hpp"
#include "core/UrlSanitizer.hpp"

#include <QCoreApplication>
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
std::atomic<bool> g_mpvProbeStarted{false};
std::atomic<bool> g_mpvProbeDone{false};

QString probeMpvCandidatesSync(QString *diagOut) {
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
    m_pollTimer->setInterval(1500);
    connect(m_pollTimer, &QTimer::timeout, this, &DirectHdrLauncher::pollStateAsync);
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
        const QString found = probeMpvCandidatesSync(&diag);
        {
            QMutexLocker lk(&g_mpvProbeMutex);
            g_cachedHealthyMpv = found;
            g_cachedMpvDiag = diag;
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

QString DirectHdrLauncher::findWorkingMpvBinary(QString *diagOut) {
    if (g_mpvProbeDone.load(std::memory_order_acquire)) {
        QMutexLocker lk(&g_mpvProbeMutex);
        if (!g_cachedHealthyMpv.isEmpty() && QFileInfo::exists(g_cachedHealthyMpv)) {
            return g_cachedHealthyMpv;
        }
        if (diagOut && !g_cachedMpvDiag.isEmpty()) {
            *diagOut = g_cachedMpvDiag;
        }
    }
    // Fast non-blocking fallback if background probe hasn't finished yet: prefer /usr/bin/mpv directly
    for (const QString &sys : {QStringLiteral("/usr/bin/mpv"), QStringLiteral("/bin/mpv")}) {
        if (QFileInfo::exists(sys) && QFileInfo(sys).isExecutable()) {
            return sys;
        }
    }
    const QString found = probeMpvCandidatesSync(diagOut);
    if (!found.isEmpty()) {
        QMutexLocker lk(&g_mpvProbeMutex);
        g_cachedHealthyMpv = found;
        g_mpvProbeDone.store(true, std::memory_order_release);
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
    const QString mpvBin = findWorkingMpvBinary(&probeDiag);
    if (mpvBin.isEmpty()) {
        const QString msg = QStringLiteral("Cinema Direct HDR 启动失败：%1").arg(probeDiag);
        if (errorOut) *errorOut = msg;
        emit processError(msg);
        return false;
    }

    const bool isWayland = QGuiApplication::platformName().contains(QStringLiteral("wayland"), Qt::CaseInsensitive);
    const auto route = HwDecRouter::decide(RenderBackendMode::CinemaDirectWaylandVk, p.codec, p.isNvidia, p.supportsVulkanVideo);
    m_hwdecReason = route.reason;

    const QString runtimeDir = UrlSanitizer::privateRuntimeDir();
    const qint64 pid = QCoreApplication::applicationPid();
    const uint64_t gen = ++m_launchGen;
    m_ipcPath = runtimeDir + QStringLiteral("/lumacinema-direct-%1-%2.sock").arg(pid).arg(gen);
    QFile::remove(m_ipcPath);

    const bool useVsInterp = (p.interpolationMode == QStringLiteral("mvtools") || p.interpolationMode == QStringLiteral("rife"))
                             && !p.interpScriptFile.isEmpty()
                             && QFileInfo::exists(p.interpScriptFile);
    const QString effectiveHwdec = !p.hwdecEnabled
        ? QStringLiteral("no")
        : (useVsInterp ? QStringLiteral("nvdec-copy,vaapi-copy,auto-copy") : route.hwdecOption);

    const bool usesNeuralPreset = (p.shaderPreset == QStringLiteral("artcnn")
                                   || p.shaderPreset == QStringLiteral("artcnn-lite")
                                   || p.shaderPreset == QStringLiteral("cunny")
                                   || p.shaderPreset == QStringLiteral("fsrcnnx")
                                   || p.shaderPreset == QStringLiteral("chroma"));

    QStringList args;
    // Isolate from user's ~/.config/mpv/mpv.conf & Lua scripts to avoid broken external hooks
    args << QStringLiteral("--no-config")
         << QStringLiteral("--osc=yes")
         << QStringLiteral("--osd-bar=yes")
         << QStringLiteral("--force-window=yes")
         << QStringLiteral("--keep-open=yes")
         << QStringLiteral("--wayland-content-type=video")
         << QStringLiteral("--vo=gpu-next")
         << QStringLiteral("--gpu-api=vulkan")
         << QStringLiteral("--gpu-context=%1").arg(isWayland ? QStringLiteral("waylandvk") : QStringLiteral("x11vk"))
         << QStringLiteral("--target-colorspace-hint=%1").arg((p.isHdr || p.sdrToHdrEnabled) ? QStringLiteral("yes") : QStringLiteral("auto"))
         << QStringLiteral("--target-colorspace-hint-mode=source-dynamic")
         << QStringLiteral("--target-contrast=auto")
         << QStringLiteral("--hdr-compute-peak=yes")
         << QStringLiteral("--hdr-peak-percentile=99.995")
         << QStringLiteral("--tone-mapping=%1").arg(p.toneMapping.isEmpty() ? QStringLiteral("spline") : p.toneMapping)
         << QStringLiteral("--tone-mapping-knee-offset=%1").arg(p.toneMode == QStringLiteral("detail") ? QStringLiteral("1.6") : QStringLiteral("1.0"))
         << QStringLiteral("--hdr-contrast-recovery=%1").arg(p.toneMode == QStringLiteral("detail") ? QStringLiteral("0.3") : QStringLiteral("0.0"))
         << QStringLiteral("--gamut-mapping-mode=%1").arg(p.gamutMode.isEmpty() ? QStringLiteral("perceptual") : p.gamutMode)
         << QStringLiteral("--hwdec=%1").arg(effectiveHwdec)
         << QStringLiteral("--scale=%1").arg(usesNeuralPreset ? QStringLiteral("ewa_lanczos") : QStringLiteral("spline36"))
         << QStringLiteral("--cscale=spline36")
         << QStringLiteral("--dscale=mitchell")
         << QStringLiteral("--correct-downscaling=yes")
         << QStringLiteral("--scale-antiring=0.6")
         << QStringLiteral("--cscale-antiring=0.6")
         << QStringLiteral("--dither-depth=auto")
         << QStringLiteral("--ao=pipewire,pulse,alsa")
         << QStringLiteral("--sub-auto=fuzzy")
         << QStringLiteral("--slang=zh,chi,chs,cht,zho,en,eng")
         << QStringLiteral("--alang=ja,jpn,zh,chi,en,eng")
         << QStringLiteral("--volume=%1").arg(p.volume, 0, 'f', 1)
         << QStringLiteral("--mute=%1").arg(p.muted ? QStringLiteral("yes") : QStringLiteral("no"))
         << QStringLiteral("--speed=%1").arg(p.speed, 0, 'f', 3)
         << QStringLiteral("--sub-delay=%1").arg(p.subDelay, 0, 'f', 2)
         << QStringLiteral("--audio-delay=%1").arg(p.audioDelay, 0, 'f', 2)
         << QStringLiteral("--sub-scale=%1").arg(std::clamp(p.subScale, 0.4, 2.5), 0, 'f', 2)
         << QStringLiteral("--sub-pos=%1").arg(std::clamp(p.subPos, 50, 100))
         << QStringLiteral("--sub-color=%1").arg(p.subColor.isEmpty() ? QStringLiteral("#FFFFFF") : p.subColor)
         << QStringLiteral("--sub-border-size=%1").arg(std::clamp(p.subBorderSize, 0.0, 6.0), 0, 'f', 1)
         << QStringLiteral("--start=%1").arg(p.startPosition, 0, 'f', 2)
         << QStringLiteral("--input-ipc-server=%1").arg(m_ipcPath)
         << QStringLiteral("--title=LumaCinema · Direct HDR — %1").arg(p.mediaTitle);

    // Modern mpv v0.42 linear HDR subtitle luminance cap (100% preserves colored ASS/SSA & PGS!)
    if (p.hdrSubtitleDim && p.isHdr) {
        args << QStringLiteral("--sub-hdr-peak=sdr")
             << QStringLiteral("--image-subs-hdr-peak=sdr");
    } else {
        args << QStringLiteral("--sub-hdr-peak=auto")
             << QStringLiteral("--image-subs-hdr-peak=video");
    }
    if (!p.subFont.trimmed().isEmpty()) {
        args << QStringLiteral("--sub-font=%1").arg(p.subFont.trimmed());
    }
    const int subBgAlpha = std::clamp(static_cast<int>(std::round(p.subBgOpacity * 255.0)), 0, 255);
    args << QStringLiteral("--sub-back-color=#%1000000").arg(subBgAlpha, 2, 16, QLatin1Char('0')).toUpper();
    args << QStringLiteral("--sub-ass-override=%1").arg(p.subAssPreserve ? QStringLiteral("no") : QStringLiteral("force"));

    if (p.secondarySubtitleTrack > 0) {
        args << QStringLiteral("--secondary-sid=%1").arg(p.secondarySubtitleTrack);
    }
    const int secPos = (p.secondarySubPos == QStringLiteral("above")) ? std::max(10, p.subPos - 14) : 4;
    args << QStringLiteral("--secondary-sub-pos=%1").arg(secPos);

    if (!p.replayGainMode.isEmpty() && p.replayGainMode != QStringLiteral("no")) {
        args << QStringLiteral("--replaygain=%1").arg(p.replayGainMode);
    }

    // Picture geometry parity with embedded stage
    if (!p.aspectMode.isEmpty() && p.aspectMode != QStringLiteral("auto") && p.aspectMode != QStringLiteral("fill")) {
        args << QStringLiteral("--video-aspect-override=%1").arg(p.aspectMode);
    }
    if (p.aspectMode == QStringLiteral("fill")) {
        args << QStringLiteral("--panscan=1.0");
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

    if (!p.audioDevice.isEmpty() && p.audioDevice != QStringLiteral("auto")) {
        args << QStringLiteral("--audio-device=pipewire/%1").arg(p.audioDevice);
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

    const bool usesSsim = std::any_of(p.presetShaderFiles.cbegin(), p.presetShaderFiles.cend(), [](const QString &s) {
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

    // Motion Interpolation: mpv native oversample, VapourSynth MVTools, or VapourSynth Practical-RIFE 4.25
    if (p.interpolationMode == QStringLiteral("oversample")) {
        args << QStringLiteral("--video-sync=display-resample")
             << QStringLiteral("--interpolation=yes")
             << QStringLiteral("--tscale=oversample");
    } else if (useVsInterp) {
        QString vfArg = QStringLiteral("--vf=vapoursynth=%1:buffered-frames=4:concurrent-frames=4").arg(p.interpScriptFile);
        if (!p.interpColorUserData.isEmpty()) {
            vfArg += QStringLiteral(":user-data=%1").arg(p.interpColorUserData);
        }
        args << vfArg;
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
    m_paused = false;
    m_proc = new QProcess(this);
    m_proc->setProcessChannelMode(QProcess::SeparateChannels);

    connect(m_proc, &QProcess::finished, this, [this](int exitCode, QProcess::ExitStatus exitStatus) {
        m_pollTimer->stop();
        QString stderrText;
        if (m_proc) {
            stderrText = QString::fromUtf8(m_proc->readAllStandardError()).trimmed();
            m_proc->deleteLater();
            m_proc = nullptr;
        }
        cleanupTempFiles();

        const bool wasActive = m_active;
        m_active = false;
        m_paused = true;
        if (wasActive) {
            emit pausedChanged(true);
            emit activeChanged(false);
        }

        if (m_lastSyncedPos >= 0.0) {
            emit positionSynced(m_lastSyncedPos, true);
        }

        if (exitStatus != QProcess::NormalExit || (exitCode != 0 && exitCode != 4)) {
            QString summary = stderrText.section(QLatin1Char('\n'), -2).trimmed();
            if (summary.isEmpty()) {
                summary = QStringLiteral("退出码 %1").arg(exitCode);
            }
            emit processError(QStringLiteral("Cinema Direct HDR 异常退出：%1").arg(summary));
        }
    });

    connect(m_proc, &QProcess::errorOccurred, this, [this, mpvBin](QProcess::ProcessError err) {
        if (err == QProcess::FailedToStart) {
            m_pollTimer->stop();
            cleanupTempFiles();
            if (m_proc) {
                m_proc->deleteLater();
                m_proc = nullptr;
            }
            const bool wasActive = m_active;
            m_active = false;
            m_paused = true;
            if (wasActive) {
                emit pausedChanged(true);
                emit activeChanged(false);
            }
            emit processError(QStringLiteral("无法启动 Cinema Direct HDR (%1)").arg(mpvBin));
        }
    });

    // Fully asynchronous QProcess::start — ZERO waitForStarted() GUI stall!
    m_proc->start(mpvBin, args);
    m_active = true;
    m_pollTimer->start();
    emit activeChanged(true);
    emit pausedChanged(false);
    return true;
}

void DirectHdrLauncher::stop(bool waitSynchronously) {
    m_pollTimer->stop();
    if (m_proc) {
        if (waitSynchronously) {
            if (!m_ipcPath.isEmpty() && QFileInfo::exists(m_ipcPath)) {
                QLocalSocket sock;
                sock.connectToServer(m_ipcPath);
                if (sock.waitForConnected(40)) {
                    sock.write("{\"command\":[\"get_property\",\"time-pos\"]}\n");
                    sock.flush();
                    if (sock.waitForReadyRead(60)) {
                        const QJsonDocument doc = QJsonDocument::fromJson(sock.readLine());
                        const double pos = doc.object().value(QStringLiteral("data")).toDouble(-1.0);
                        if (pos >= 0.0) {
                            m_lastSyncedPos = pos;
                        }
                    }
                    sock.write("{\"command\":[\"quit\"]}\n");
                    sock.flush();
                    sock.waitForBytesWritten(30);
                }
            }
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
            QProcess *proc = m_proc;
            m_proc->disconnect(this);
            m_proc = nullptr;
            const QString oldIpc = m_ipcPath;
            const QString oldHdr = m_headerCfgPath;
            m_ipcPath.clear();
            m_headerCfgPath.clear();

            if (!oldIpc.isEmpty()) {
                QThreadPool::globalInstance()->start([oldIpc]() {
                    if (!QFileInfo::exists(oldIpc)) return;
                    QLocalSocket sock;
                    sock.connectToServer(oldIpc);
                    if (sock.waitForConnected(40)) {
                        sock.write("{\"command\":[\"quit\"]}\n");
                        sock.flush();
                        sock.waitForBytesWritten(30);
                    }
                });
            }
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
    const QString ipc = m_ipcPath;
    auto emitter = m_emitter;
    QThreadPool::globalInstance()->start([emitter, ipc]() {
        if (!QFileInfo::exists(ipc)) return;
        QLocalSocket sock;
        sock.connectToServer(ipc);
        if (!sock.waitForConnected(50)) return;
        sock.write("{\"command\":[\"get_property\",\"time-pos\"],\"request_id\":1}\n"
                   "{\"command\":[\"get_property\",\"pause\"],\"request_id\":2}\n");
        sock.flush();

        double pos = -1.0;
        int pauseState = -1;
        for (int tries = 0; tries < 4 && (pos < 0.0 || pauseState < 0); ++tries) {
            if (!sock.canReadLine() && !sock.waitForReadyRead(60)) break;
            while (sock.canReadLine()) {
                const QJsonObject obj = QJsonDocument::fromJson(sock.readLine()).object();
                const int rid = obj.value(QStringLiteral("request_id")).toInt();
                if (rid == 1 && obj.value(QStringLiteral("error")).toString() == QStringLiteral("success")) {
                    pos = obj.value(QStringLiteral("data")).toDouble(-1.0);
                } else if (rid == 2 && obj.value(QStringLiteral("error")).toString() == QStringLiteral("success")) {
                    pauseState = obj.value(QStringLiteral("data")).toBool() ? 1 : 0;
                }
            }
        }

        if (pos >= 0.0 || pauseState >= 0) {
            emitter->post([pos, pauseState](DirectHdrLauncher *self) {
                if (!self->m_active) return;
                if (pos >= 0.0) {
                    self->m_lastSyncedPos = pos;
                    emit self->positionSynced(pos, false);
                }
                if (pauseState >= 0) {
                    const bool p = (pauseState == 1);
                    if (self->m_paused != p) {
                        self->m_paused = p;
                        emit self->pausedChanged(p);
                    }
                }
            });
        }
    });
}

void DirectHdrLauncher::sendCommandAsync(const QJsonArray &command) {
    if (!m_active || m_ipcPath.isEmpty()) return;
    const QString ipc = m_ipcPath;
    QThreadPool::globalInstance()->start([ipc, command]() {
        if (!QFileInfo::exists(ipc)) return;
        QLocalSocket sock;
        sock.connectToServer(ipc);
        if (!sock.waitForConnected(40)) return;
        const QJsonObject cmd{{QStringLiteral("command"), command}};
        QByteArray line = QJsonDocument(cmd).toJson(QJsonDocument::Compact);
        line.append('\n');
        sock.write(line);
        sock.flush();
        sock.waitForBytesWritten(40);
    });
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
