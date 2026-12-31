#include "core/AppFonts.hpp"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QLocalSocket>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QThread>
#include <QVariantMap>

#include <csignal>
#include <cstring>
#include <iostream>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

int g_failures = 0;

void expect(bool cond, const char *msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    } else {
        std::cout << "[PASS] " << msg << "\n";
    }
}

QString pickInstalledFontFromSnapshot(const QStringList &available,
                                      const QStringList &candidates,
                                      const QString &fallback) {
    for (const QString &c : candidates) {
        if (available.contains(c, Qt::CaseInsensitive)) {
            return c;
        }
    }
    return fallback;
}

QString pickInstalledFontDirect(const QStringList &candidates, const QString &fallback) {
    const QStringList available = QFontDatabase::families();
    for (const QString &c : candidates) {
        if (available.contains(c, Qt::CaseInsensitive)) {
            return c;
        }
    }
    return fallback;
}

void testSingleFontScanMatchesDirectLookups() {
    const QStringList sansCandidates = {
        QStringLiteral("Noto Sans CJK SC"),
        QStringLiteral("Source Han Sans SC"),
        QStringLiteral("MiSans"),
        QStringLiteral("HarmonyOS Sans SC"),
        QStringLiteral("WenQuanYi Micro Hei"),
        QStringLiteral("Inter"),
        QStringLiteral("DejaVu Sans"),
    };
    const QStringList monoCandidates = {
        QStringLiteral("JetBrains Mono"),
        QStringLiteral("JetBrainsMono Nerd Font Mono"),
        QStringLiteral("JetBrainsMono Nerd Font"),
        QStringLiteral("Fira Code"),
        QStringLiteral("Cascadia Mono"),
        QStringLiteral("CaskaydiaCove Nerd Font Mono"),
        QStringLiteral("Adwaita Mono"),
        QStringLiteral("Noto Sans Mono"),
        QStringLiteral("DejaVu Sans Mono"),
        QStringLiteral("Liberation Mono"),
        QStringLiteral("Hack"),
        QStringLiteral("Ubuntu Mono"),
        QStringLiteral("Bitstream Vera Sans Mono"),
        QStringLiteral("Consolas"),
    };

    const QStringList available = QFontDatabase::families();
    const QString sansFromSnapshot =
        pickInstalledFontFromSnapshot(available, sansCandidates, QStringLiteral("sans-serif"));
    const QString monoFromSnapshot =
        pickInstalledFontFromSnapshot(available, monoCandidates, sansFromSnapshot);

    const QString sansDirect =
        pickInstalledFontDirect(sansCandidates, QStringLiteral("sans-serif"));
    const QString monoDirect =
        pickInstalledFontDirect(monoCandidates, sansDirect);

    expect(sansFromSnapshot == sansDirect,
           "Single QFontDatabase::families() snapshot resolves identical sansFont");
    expect(monoFromSnapshot == monoDirect,
           "Single QFontDatabase::families() snapshot resolves identical monoFont");

    QVariantMap fonts;
    fonts.insert(QStringLiteral("sans"), sansFromSnapshot);
    fonts.insert(QStringLiteral("mono"), monoFromSnapshot);
    luma::AppFonts appFonts(fonts);
    expect(appFonts.sans() == sansDirect && appFonts.mono() == monoDirect,
           "AppFonts singleton exposes identical sans and mono properties");
}

bool writeFakeHubScript(const QString &scriptPath, const QString &markerPath) {
    QFile f(scriptPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    const QByteArray body = QStringLiteral("#!/bin/sh\nprintf 'spawned\\n' > \"%1\"\n")
                                .arg(markerPath)
                                .toUtf8();
    if (f.write(body) != body.size()) {
        return false;
    }
    f.close();
    return f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner |
                            QFileDevice::ReadGroup | QFileDevice::ExeGroup |
                            QFileDevice::ReadOther | QFileDevice::ExeOther);
}

bool createStaleUnixSocket(const QString &sockPath) {
    QFile::remove(sockPath);
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const QByteArray encoded = QFile::encodeName(sockPath);
    if (encoded.size() >= static_cast<qsizetype>(sizeof(addr.sun_path))) {
        ::close(fd);
        return false;
    }
    std::memcpy(addr.sun_path, encoded.constData(), static_cast<size_t>(encoded.size()));
    const int rc = ::bind(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr));
    ::close(fd); // Leave bound socket path behind with no listener (stale socket).
    return rc == 0 && QFileInfo::exists(sockPath);
}

bool waitForVerifyServerReady(const QString &verifySock, int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (QFileInfo::exists(verifySock)) {
            QLocalSocket sock;
            sock.connectToServer(verifySock);
            if (sock.waitForConnected(100)) {
                sock.write("{\"id\":1,\"method\":\"ping\",\"params\":{}}\n");
                sock.flush();
                if (sock.waitForReadyRead(300)) {
                    sock.disconnectFromServer();
                    return true;
                }
                sock.disconnectFromServer();
            }
        }
        QThread::msleep(25);
    }
    return false;
}

void terminateCleanly(QProcess &proc) {
    if (proc.state() == QProcess::NotRunning) {
        return;
    }
    const qint64 pid = proc.processId();
    if (pid > 0) {
        ::kill(static_cast<pid_t>(pid), SIGTERM);
    }
    if (!proc.waitForFinished(4000)) {
        proc.kill();
        proc.waitForFinished(2000);
    }
}

void testPlayerStartupHubAutostart(const QString &playerBin) {
    expect(QFileInfo::exists(playerBin) && QFileInfo(playerBin).isExecutable(),
           "luma-cinema executable exists for startup tests");
    if (!QFileInfo::exists(playerBin)) {
        return;
    }

    QTemporaryDir tmp;
    expect(tmp.isValid(), "QTemporaryDir created for startup hub autostart tests");
    if (!tmp.isValid()) {
        return;
    }

    const QString binDir = tmp.filePath(QStringLiteral("bin"));
    QDir().mkpath(binDir);
    const QString fakeHub = binDir + QStringLiteral("/luma-hub");
    const QString runtimeDir = tmp.filePath(QStringLiteral("run"));
    QDir().mkpath(runtimeDir);

    auto makeBaseEnv = [&](const QString &hubSock) {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("PATH"), binDir + QLatin1Char(':') + env.value(QStringLiteral("PATH")));
        env.insert(QStringLiteral("XDG_RUNTIME_DIR"), runtimeDir);
        env.insert(QStringLiteral("LUMA_HUB_SOCKET"), hubSock);
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        env.insert(QStringLiteral("LIBGL_ALWAYS_SOFTWARE"), QStringLiteral("1"));
        env.insert(QStringLiteral("QSG_RHI_BACKEND"), QStringLiteral("opengl"));
        env.remove(QStringLiteral("LUMA_NO_AUTOSPAWN_HUB"));
        return env;
    };

    // 1. --self-test must never auto-spawn luma-hub even when LUMA_NO_AUTOSPAWN_HUB is unset.
    {
        const QString marker = tmp.filePath(QStringLiteral("self_test_spawned.flag"));
        const QString hubSock = tmp.filePath(QStringLiteral("self_test_hub.sock"));
        expect(writeFakeHubScript(fakeHub, marker), "Created fake luma-hub script for --self-test check");

        QProcess proc;
        proc.setProgram(playerBin);
        proc.setArguments({
            QStringLiteral("--self-test"),
            QStringLiteral("--self-test-profile"), QStringLiteral("probe-only"),
            QStringLiteral("--self-test-duration-ms"), QStringLiteral("200"),
        });
        proc.setProcessEnvironment(makeBaseEnv(hubSock));
        proc.start();
        const bool finished = proc.waitForFinished(15000);
        expect(finished && proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0,
               "luma-cinema --self-test probe-only exits cleanly with code 0");
        QThread::msleep(150);
        expect(!QFileInfo::exists(marker),
               "--self-test preserves !selfTestMode guard and does not spawn luma-hub");
    }

    // 2. LUMA_NO_AUTOSPAWN_HUB=1 must skip spawning luma-hub on the main thread.
    {
        const QString marker = tmp.filePath(QStringLiteral("no_autospawn.flag"));
        const QString hubSock = tmp.filePath(QStringLiteral("no_autospawn_hub.sock"));
        const QString verifySock = tmp.filePath(QStringLiteral("no_autospawn_verify.sock"));
        expect(writeFakeHubScript(fakeHub, marker), "Created fake luma-hub script for LUMA_NO_AUTOSPAWN_HUB=1 check");
        expect(createStaleUnixSocket(hubSock), "Created stale hub socket for LUMA_NO_AUTOSPAWN_HUB=1 check");

        QProcessEnvironment env = makeBaseEnv(hubSock);
        env.insert(QStringLiteral("LUMA_NO_AUTOSPAWN_HUB"), QStringLiteral("1"));

        QProcess proc;
        proc.setProgram(playerBin);
        proc.setArguments({
            QStringLiteral("--new-instance"),
            QStringLiteral("--enable-verify"),
            QStringLiteral("--verify-sock"), verifySock,
        });
        proc.setProcessEnvironment(env);
        proc.start();
        const bool ready = waitForVerifyServerReady(verifySock, 10000);
        expect(ready, "luma-cinema starts event loop cleanly with LUMA_NO_AUTOSPAWN_HUB=1");
        QThread::msleep(250);
        terminateCleanly(proc);
        expect(!QFileInfo::exists(marker),
               "LUMA_NO_AUTOSPAWN_HUB=1 prevents spawning luma-hub");
    }

    // 3. Stale hub socket does not stall pre-window startup and triggers async hub auto-start.
    {
        const QString marker = tmp.filePath(QStringLiteral("stale_spawned.flag"));
        const QString hubSock = tmp.filePath(QStringLiteral("stale_hub.sock"));
        const QString verifySock = tmp.filePath(QStringLiteral("stale_verify.sock"));
        expect(writeFakeHubScript(fakeHub, marker), "Created fake luma-hub script for stale socket check");
        expect(createStaleUnixSocket(hubSock), "Created stale hub socket for async auto-start check");

        QProcess proc;
        proc.setProgram(playerBin);
        proc.setArguments({
            QStringLiteral("--new-instance"),
            QStringLiteral("--enable-verify"),
            QStringLiteral("--verify-sock"), verifySock,
        });
        proc.setProcessEnvironment(makeBaseEnv(hubSock));
        proc.start();
        const bool ready = waitForVerifyServerReady(verifySock, 10000);
        expect(ready, "luma-cinema enters event loop without stalling on stale hub socket");

        const QString appDir = QFileInfo(playerBin).absolutePath();
        const QStringList higherPriorityHubs = {
            appDir + QStringLiteral("/luma-hub"),
            appDir + QStringLiteral("/../hub/target/release/luma-hub"),
            QStringLiteral("/usr/local/bin/luma-hub"),
            QStringLiteral("/usr/bin/luma-hub"),
        };
        bool hasHigherPriorityHub = false;
        for (const QString &candidate : higherPriorityHubs) {
            const QFileInfo fi(candidate);
            if (fi.exists() && fi.isExecutable()) {
                hasHigherPriorityHub = true;
                break;
            }
        }

        if (!hasHigherPriorityHub) {
            QElapsedTimer waitSpawn;
            waitSpawn.start();
            while (waitSpawn.elapsed() < 3000 && !QFileInfo::exists(marker)) {
                QThread::msleep(25);
            }
            expect(QFileInfo::exists(marker),
                   "Async hub auto-start probes stale socket and spawns luma-hub in background");
        }
        terminateCleanly(proc);
    }

    // 4. Immediate exit right after startup joins hub auto-start worker cleanly before Qt teardown.
    {
        const QString marker = tmp.filePath(QStringLiteral("early_exit_spawned.flag"));
        const QString hubSock = tmp.filePath(QStringLiteral("early_exit_hub.sock"));
        const QString verifySock = tmp.filePath(QStringLiteral("early_exit_verify.sock"));
        expect(writeFakeHubScript(fakeHub, marker), "Created fake luma-hub script for early-exit lifecycle check");
        expect(createStaleUnixSocket(hubSock), "Created stale hub socket for early-exit lifecycle check");

        QProcess proc;
        proc.setProgram(playerBin);
        proc.setArguments({
            QStringLiteral("--new-instance"),
            QStringLiteral("--enable-verify"),
            QStringLiteral("--verify-sock"), verifySock,
        });
        proc.setProcessEnvironment(makeBaseEnv(hubSock));
        proc.start();
        const bool ready = waitForVerifyServerReady(verifySock, 10000);
        expect(ready, "luma-cinema enters event loop for early-exit lifecycle check");
        terminateCleanly(proc);
        expect(proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0,
               "Immediate shutdown after startup joins hub auto-start thread cleanly with exit code 0");
    }
}

} // namespace

int main(int argc, char *argv[]) {
    QGuiApplication app(argc, argv);
    testSingleFontScanMatchesDirectLookups();
    if (argc > 1) {
        testPlayerStartupHubAutostart(QString::fromLocal8Bit(argv[1]));
    }
    return g_failures == 0 ? 0 : 1;
}
