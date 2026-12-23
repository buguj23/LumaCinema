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
#include <QStandardPaths>
#include <QThreadPool>
#include <QTimer>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif

namespace luma {

DirectHdrLauncher::DirectHdrLauncher(QObject *parent)
    : QObject(parent), m_emitter(std::make_shared<SafeEmitter<DirectHdrLauncher>>(this)) {
    m_pollTimer = new QTimer(this);
    m_pollTimer->setInterval(2000);
    connect(m_pollTimer, &QTimer::timeout, this, &DirectHdrLauncher::pollPositionAsync);
}

DirectHdrLauncher::~DirectHdrLauncher() {
    m_emitter->invalidate();
    stop();
}

QString DirectHdrLauncher::findWorkingMpvBinary(QString *diagOut) {
    QStringList candidates;
    // Prefer distro system mpv first so broken user-local builds (e.g. missing libplacebo.so.360) don't crash Direct HDR!
    if (QFileInfo::exists(QStringLiteral("/usr/bin/mpv"))) {
        candidates << QStringLiteral("/usr/bin/mpv");
    }
    const QString pathBin = QStandardPaths::findExecutable(QStringLiteral("mpv"));
    if (!pathBin.isEmpty() && !candidates.contains(pathBin)) {
        candidates << pathBin;
    }

    QString lastErr;
    for (const QString &bin : candidates) {
        QProcess probe;
        probe.start(bin, {QStringLiteral("--version")});
        if (probe.waitForFinished(1500) && probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0) {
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
    stop();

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
    m_ipcPath = runtimeDir + QStringLiteral("/lumacinema-direct-%1.sock").arg(pid);
    QFile::remove(m_ipcPath);

    QStringList args;
    args << QStringLiteral("--vo=gpu-next")
         << QStringLiteral("--gpu-api=vulkan")
         << QStringLiteral("--gpu-context=%1").arg(isWayland ? QStringLiteral("waylandvk") : QStringLiteral("x11vk"))
         << QStringLiteral("--target-colorspace-hint=yes")
         << QStringLiteral("--hdr-compute-peak=yes")
         << QStringLiteral("--tone-mapping=%1").arg(p.toneMapping)
         << QStringLiteral("--tone-mapping-knee-offset=%1").arg(p.toneMode == QStringLiteral("detail") ? QStringLiteral("1.6") : QStringLiteral("1.0"))
         << QStringLiteral("--hdr-contrast-recovery=%1").arg(p.toneMode == QStringLiteral("detail") ? QStringLiteral("0.3") : QStringLiteral("0.0"))
         << QStringLiteral("--gamut-mapping-mode=%1").arg(p.gamutMode)
         << QStringLiteral("--hwdec=%1").arg(p.hwdecEnabled ? route.hwdecOption : QStringLiteral("no"))
         << QStringLiteral("--ao=pipewire,pulse,alsa")
         << QStringLiteral("--volume=%1").arg(p.volume, 0, 'f', 1)
         << QStringLiteral("--mute=%1").arg(p.muted ? QStringLiteral("yes") : QStringLiteral("no"))
         << QStringLiteral("--speed=%1").arg(p.speed, 0, 'f', 3)
         << QStringLiteral("--sub-delay=%1").arg(p.subDelay, 0, 'f', 2)
         << QStringLiteral("--audio-delay=%1").arg(p.audioDelay, 0, 'f', 2)
         << QStringLiteral("--sub-color=%1").arg(p.hdrSubtitleDim ? QStringLiteral("#D4D8E0") : QStringLiteral("#FFFFFF"))
         << QStringLiteral("--start=%1").arg(p.startPosition, 0, 'f', 2)
         << QStringLiteral("--input-ipc-server=%1").arg(m_ipcPath)
         << QStringLiteral("--title=LumaCinema · Direct HDR — %1").arg(p.mediaTitle);

    // Pass remote HTTP auth headers strictly via a private 0600 include file (ZERO secrets in /proc/<pid>/cmdline!)
    if (!p.httpHeaders.isEmpty()) {
        m_headerCfgPath = runtimeDir + QStringLiteral("/lumacinema-direct-%1-hdr.conf").arg(pid);
        QFile cfg(m_headerCfgPath);
        if (cfg.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
#ifdef Q_OS_UNIX
            ::chmod(m_headerCfgPath.toUtf8().constData(), 0600);
#endif
            const QString joined = p.httpHeaders.join(QLatin1Char(','));
            cfg.write(("http-header-fields=" + joined + "\n").toUtf8());
            cfg.close();
            args << QStringLiteral("--include=%1").arg(m_headerCfgPath);
        }
    }

    if (p.activeAudioTrack > 0) args << QStringLiteral("--aid=%1").arg(p.activeAudioTrack);
    if (p.activeSubtitleTrack > 0) args << QStringLiteral("--sid=%1").arg(p.activeSubtitleTrack);
    else args << QStringLiteral("--sid=no");

    if (!p.audioDevice.isEmpty() && p.audioDevice != QStringLiteral("auto")) {
        args << QStringLiteral("--audio-device=pipewire/%1").arg(p.audioDevice);
    }
    if (!p.spdifOption.isEmpty()) args << QStringLiteral("--audio-spdif=%1").arg(p.spdifOption);
    if (!p.audioFilter.isEmpty()) args << QStringLiteral("--af=%1").arg(p.audioFilter);

    if (!p.shaderFile.isEmpty() && QFileInfo::exists(p.shaderFile)) {
        args << QStringLiteral("--glsl-shaders=%1").arg(p.shaderFile)
             << QStringLiteral("--glsl-shader-opts=%1").arg(p.shaderOpts);
    }

    // Never pass embedded credentials on command line
    args << UrlSanitizer::redact(p.mediaPath);

    m_lastSyncedPos = p.startPosition;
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
        if (wasActive) {
            emit activeChanged(false);
        }

        // Always restore the last synced timestamp when the external mpv window closes!
        if (m_lastSyncedPos >= 0.0) {
            emit positionSynced(m_lastSyncedPos, true);
        }

        // Surface real errors when mpv crashes or exits abnormally (exitCode 0 or 4=quit-watch-later are normal)
        if (exitStatus != QProcess::NormalExit || (exitCode != 0 && exitCode != 4)) {
            QString summary = stderrText.section(QLatin1Char('\n'), -2).trimmed();
            if (summary.isEmpty()) {
                summary = QStringLiteral("退出码 %1").arg(exitCode);
            }
            emit processError(QStringLiteral("Cinema Direct HDR 异常退出：%1").arg(summary));
        }
    });

    m_proc->start(mpvBin, args);
    m_active = m_proc->waitForStarted(3000);
    if (!m_active) {
        const QString msg = QStringLiteral("无法启动 Cinema Direct HDR (%1)").arg(mpvBin);
        cleanupTempFiles();
        m_proc->deleteLater();
        m_proc = nullptr;
        if (errorOut) *errorOut = msg;
        emit processError(msg);
        return false;
    }

    m_pollTimer->start();
    emit activeChanged(true);
    return true;
}

void DirectHdrLauncher::stop() {
    m_pollTimer->stop();
    if (m_proc) {
        // Grab final position synchronously ONLY during explicit user stop (quick local IPC <=50ms)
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
            }
        }
        m_proc->disconnect(this);
        m_proc->terminate();
        if (!m_proc->waitForFinished(1500)) {
            m_proc->kill();
            m_proc->waitForFinished(500);
        }
        m_proc->deleteLater();
        m_proc = nullptr;
    }
    cleanupTempFiles();
    if (m_active) {
        m_active = false;
        emit activeChanged(false);
        if (m_lastSyncedPos >= 0.0) {
            emit positionSynced(m_lastSyncedPos, true);
        }
    }
}

void DirectHdrLauncher::pollPositionAsync() {
    if (!m_active || m_ipcPath.isEmpty()) return;
    const QString ipc = m_ipcPath;
    auto emitter = m_emitter;
    QThreadPool::globalInstance()->start([emitter, ipc]() {
        if (!QFileInfo::exists(ipc)) return;
        QLocalSocket sock;
        sock.connectToServer(ipc);
        if (!sock.waitForConnected(50)) return;
        sock.write("{\"command\":[\"get_property\",\"time-pos\"]}\n");
        sock.flush();
        if (sock.waitForReadyRead(80)) {
            const QJsonDocument doc = QJsonDocument::fromJson(sock.readLine());
            const double pos = doc.object().value(QStringLiteral("data")).toDouble(-1.0);
            if (pos >= 0.0) {
                emitter->post([pos](DirectHdrLauncher *self) {
                    self->m_lastSyncedPos = pos;
                    emit self->positionSynced(pos, false);
                });
            }
        }
    });
}

void DirectHdrLauncher::pushShaderOptsAsync(const QString &shaderOpts) {
    if (!m_active || m_ipcPath.isEmpty()) return;
    const QString ipc = m_ipcPath;
    QThreadPool::globalInstance()->start([ipc, shaderOpts]() {
        if (!QFileInfo::exists(ipc)) return;
        QLocalSocket sock;
        sock.connectToServer(ipc);
        if (!sock.waitForConnected(40)) return;
        const QJsonObject cmd{
            {QStringLiteral("command"), QJsonArray{QStringLiteral("set_property"),
                                                   QStringLiteral("glsl-shader-opts"),
                                                   shaderOpts}}
        };
        QByteArray line = QJsonDocument(cmd).toJson(QJsonDocument::Compact);
        line.append('\n');
        sock.write(line);
        sock.flush();
        sock.waitForBytesWritten(40);
    });
}

} // namespace luma
