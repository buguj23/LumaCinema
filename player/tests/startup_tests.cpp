#include "app/StartupBootstrap.hpp"
#include "core/AppFonts.hpp"
#include "gpu/VulkanWsiProbe.hpp"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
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

void testLazyAppFontsConfiguration(QGuiApplication &app) {
    const QVariantMap fonts = luma::AppFonts::configure(app);
    const QStringList expectedSans = luma::AppFonts::defaultSansFamilies();
    const QStringList expectedMono = luma::AppFonts::defaultMonoFamilies();

    expect(!expectedSans.isEmpty() && !expectedMono.isEmpty(),
           "AppFonts defines non-empty ordered CJK/sans and monospace fallback lists");
    expect(fonts.value(QStringLiteral("sans")).toString() == expectedSans.first(),
           "configureAppFonts exposes primary CJK/sans family via 'sans' key");
    expect(fonts.value(QStringLiteral("mono")).toString() == expectedMono.first(),
           "configureAppFonts exposes primary monospace family via 'mono' key");

    expect(app.font().families() == expectedSans,
           "QGuiApplication default font uses ordered CJK/sans fallback list via QFont::setFamilies()");
    expect(app.font().styleHint() == QFont::SansSerif && app.font().pixelSize() == 14,
           "QGuiApplication default font preserves SansSerif style hint and 14px size");

    auto matchesCaseInsensitiveOrder = [](const QStringList &actual, const QStringList &expected) {
        if (actual.size() != expected.size()) {
            return false;
        }
        for (qsizetype i = 0; i < actual.size(); ++i) {
            if (actual.at(i).compare(expected.at(i), Qt::CaseInsensitive) != 0) {
                return false;
            }
        }
        return true;
    };

    expect(matchesCaseInsensitiveOrder(QFont::substitutes(expectedSans.first()), expectedSans.mid(1)),
           "Lazy sans substitution chain preserves ordered CJK and sans-serif fallbacks");
    expect(matchesCaseInsensitiveOrder(QFont::substitutes(expectedMono.first()), expectedMono.mid(1)),
           "Lazy monospace substitution chain preserves ordered monospace fallbacks");

    // Re-running configure() must stay idempotent without duplicating substitution entries.
    const QVariantMap fontsSecond = luma::AppFonts::configure(app);
    expect(fontsSecond == fonts
               && matchesCaseInsensitiveOrder(QFont::substitutes(expectedSans.first()), expectedSans.mid(1))
               && matchesCaseInsensitiveOrder(QFont::substitutes(expectedMono.first()), expectedMono.mid(1)),
           "Repeated AppFonts::configure() calls remain idempotent");

    luma::AppFonts appFonts(fonts);
    expect(appFonts.sans() == expectedSans.first() && appFonts.mono() == expectedMono.first(),
           "AppFonts QML singleton preserves sans and mono ABI properties");
}

void testVulkanWsiSelectionOrderShortCircuitAndIdentity() {
    auto makeCandidate = [](uint32_t idx,
                            const QString &name,
                            VkPhysicalDeviceType type,
                            uint32_t vendorId,
                            uint32_t deviceId,
                            uint8_t uuidTag) {
        luma::VulkanWsiDeviceCandidate c;
        c.physicalDeviceIndex = idx;
        c.vendorId = vendorId;
        c.deviceId = deviceId;
        c.deviceUuid = QByteArray(VK_UUID_SIZE, static_cast<char>(uuidTag));
        c.deviceName = name;
        c.deviceType = type;
        c.hasSwapchainExtension = true;
        c.hasExternalMemoryFd = true;
        c.hasGraphicsQueue = true;
        c.hasPresentQueue = true;
        c.surfaceCapabilitiesValid = true;
        c.minImageCount = 2;
        c.maxImageCount = 8;
        c.maxImageExtentWidth = 4096;
        c.maxImageExtentHeight = 4096;
        c.supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        c.surfaceFormatCount = 4;
        c.presentModeCount = 2;
        c.interopExtensions = {"VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf"};
        return c;
    };

    // 1. Candidate ordering prioritizes integrated GPU ahead of discrete GPU (even when dGPU is index 0),
    //    and preserves original enumeration order within the same device type tier.
    {
        const auto dgpu0 = makeCandidate(0, QStringLiteral("NVIDIA RTX 4060 Laptop"),
                                         VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x10DEu, 0x28E0u, 0x11);
        const auto cpu1 = makeCandidate(1, QStringLiteral("llvmpipe"),
                                        VK_PHYSICAL_DEVICE_TYPE_CPU, 0x10005u, 0x0000u, 0x22);
        const auto igpu2 = makeCandidate(2, QStringLiteral("Intel Iris Xe"),
                                         VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x8086u, 0x46A6u, 0x33);
        const auto igpu3 = makeCandidate(3, QStringLiteral("AMD Radeon 780M"),
                                         VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x1002u, 0x15BFu, 0x44);

        const std::vector<size_t> order = luma::orderVulkanWsiCandidateIndices({dgpu0, cpu1, igpu2, igpu3});
        expect(order.size() == 4 && order[0] == 2 && order[1] == 3 && order[2] == 0 && order[3] == 1,
               "orderVulkanWsiCandidateIndices prioritizes iGPU before dGPU before CPU and preserves tie order");

        const auto eval = luma::evaluateVulkanWsiCandidates({dgpu0, igpu2}, false);
        expect(eval.usable
                   && eval.selectedDeviceName == QStringLiteral("Intel Iris Xe")
                   && eval.selectedPhysicalDeviceIndex == 2u
                   && eval.selectedVendorId == 0x8086u
                   && eval.selectedDeviceId == 0x46A6u
                   && eval.selectedDeviceUuid == igpu2.deviceUuid,
               "evaluateVulkanWsiCandidates selects iGPU over dGPU and propagates full device identity");
    }

    // 2. Short-circuit swapchain smoke check stops on first working iGPU without waking sleeping dGPU.
    {
        const auto dgpu0 = makeCandidate(0, QStringLiteral("NVIDIA RTX 4060 Laptop"),
                                         VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x10DEu, 0x28E0u, 0x51);
        const auto igpu1 = makeCandidate(1, QStringLiteral("Intel Arc Graphics"),
                                         VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x8086u, 0x7D55u, 0x52);

        std::vector<uint32_t> probedIndices;
        const auto eval = luma::evaluateVulkanWsiWithSwapchainProbe(
            {dgpu0, igpu1},
            false,
            [&probedIndices](luma::VulkanWsiDeviceCandidate &cand) {
                probedIndices.push_back(cand.physicalDeviceIndex);
                cand.swapchainCreateResult = VK_SUCCESS;
                cand.swapchainCreationSucceeded = true;
                return true;
            });

        expect(probedIndices.size() == 1 && probedIndices[0] == 1u,
               "Swapchain smoke check probes iGPU first and short-circuits without waking dGPU");
        expect(eval.usable
                   && eval.selectedPhysicalDeviceIndex == 1u
                   && eval.selectedVendorId == 0x8086u
                   && eval.selectedDeviceId == 0x7D55u
                   && eval.selectedDeviceUuid == igpu1.deviceUuid
                   && eval.selectedDeviceName == QStringLiteral("Intel Arc Graphics"),
               "Short-circuited WSI evaluation propagates verified iGPU identity");
    }

    // 3. When iGPU fails swapchain creation, probe advances to first working dGPU and short-circuits
    //    before any remaining lower-priority GPUs; verified identity propagates into RhiBootstrapPlan.
    {
        const auto igpu0 = makeCandidate(0, QStringLiteral("Intel UHD Broken"),
                                         VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 0x8086u, 0xA780u, 0x61);
        auto dgpu1 = makeCandidate(1, QStringLiteral("NVIDIA RTX 4070 Laptop"),
                                   VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x10DEu, 0x2860u, 0x62);
        dgpu1.interopExtensions = {"VK_KHR_external_memory_fd", "VK_KHR_external_semaphore_fd"};
        const auto dgpu2 = makeCandidate(2, QStringLiteral("AMD Radeon RX 7700S"),
                                         VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 0x1002u, 0x7480u, 0x63);

        std::vector<uint32_t> probedIndices;
        const auto eval = luma::evaluateVulkanWsiWithSwapchainProbe(
            {igpu0, dgpu1, dgpu2},
            false,
            [&probedIndices](luma::VulkanWsiDeviceCandidate &cand) {
                probedIndices.push_back(cand.physicalDeviceIndex);
                if (cand.physicalDeviceIndex == 0u) {
                    cand.swapchainCreateResult = -1;
                    cand.swapchainCreationSucceeded = false;
                    return false;
                }
                cand.swapchainCreateResult = VK_SUCCESS;
                cand.swapchainCreationSucceeded = true;
                return true;
            });

        expect(probedIndices.size() == 2 && probedIndices[0] == 0u && probedIndices[1] == 1u,
               "Swapchain smoke check falls back from failing iGPU to first working dGPU and short-circuits remaining GPUs");

        luma::RhiBootstrapPlan plan;
        plan.choice = luma::RhiChoice::Vulkan;
        luma::applyVulkanWsiEvaluationToPlan(plan, eval);
        expect(plan.choice == luma::RhiChoice::Vulkan
                   && plan.vkProbe.anyPhysicalDevice
                   && plan.vkProbe.hardwareExternalMem
                   && plan.vkProbe.selectedPhysicalDeviceIndex == 1u
                   && plan.vkProbe.selectedVendorId == 0x10DEu
                   && plan.vkProbe.selectedDeviceId == 0x2860u
                   && plan.vkProbe.selectedDeviceUuid == dgpu1.deviceUuid
                   && plan.vkProbe.selectedDeviceName == QStringLiteral("NVIDIA RTX 4070 Laptop")
                   && plan.vkProbe.candidateInteropExtensions == dgpu1.interopExtensions,
               "applyVulkanWsiEvaluationToPlan propagates verified device identity and extensions into RhiBootstrapPlan");
    }

    // 4. Failed WSI evaluation transitions RhiBootstrapPlan cleanly to OpenGL with cleared device identity.
    {
        luma::VulkanWsiEvaluation failedEval;
        failedEval.usable = false;
        failedEval.reason = QStringLiteral("Vulkan WSI validation failed: synthetic failure");

        luma::RhiBootstrapPlan plan;
        plan.choice = luma::RhiChoice::Vulkan;
        plan.vkProbe.selectedPhysicalDeviceIndex = 1u;
        plan.vkProbe.selectedVendorId = 0x10DEu;
        plan.vkProbe.selectedDeviceId = 0x2860u;
        plan.vkProbe.selectedDeviceUuid = QByteArray(VK_UUID_SIZE, '\x77');
        plan.vkProbe.selectedDeviceName = QStringLiteral("Stale GPU");
        luma::applyVulkanWsiEvaluationToPlan(plan, failedEval);

        expect(plan.choice == luma::RhiChoice::OpenGL
                   && plan.fallbackReason == failedEval.reason
                   && plan.vkProbe.selectedPhysicalDeviceIndex == UINT32_MAX
                   && plan.vkProbe.selectedVendorId == 0u
                   && plan.vkProbe.selectedDeviceId == 0u
                   && plan.vkProbe.selectedDeviceUuid.isEmpty()
                   && plan.vkProbe.selectedDeviceName.isEmpty()
                   && plan.vkProbe.instance == VK_NULL_HANDLE
                   && plan.probeVulkanInstance == nullptr,
               "applyVulkanWsiEvaluationToPlan falls back to OpenGL and clears device identity and probe instances");
    }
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

void verifyAdr001GpuAndAudioFields(const QJsonObject &root, const char *label) {
    const std::string prefix = std::string(label) + ": ";
    expect(root.value(QStringLiteral("schemaVersion")).toInt() == 1,
           (prefix + "schemaVersion == 1").c_str());

    const QJsonObject gpu = root.value(QStringLiteral("gpu")).toObject();
    expect(!gpu.isEmpty()
               && !gpu.value(QStringLiteral("rhiBackend")).toString().isEmpty()
               && !gpu.value(QStringLiteral("renderPath")).toString().isEmpty()
               && !gpu.value(QStringLiteral("vulkanDevice")).toString().isEmpty()
               && !gpu.value(QStringLiteral("vulkanDeviceType")).toString().isEmpty()
               && gpu.value(QStringLiteral("vulkanVideoDetails")).isObject(),
           (prefix + "gpu section has complete ADR-001 fields").c_str());

    const QJsonObject audio = root.value(QStringLiteral("audio")).toObject();
    expect(!audio.isEmpty()
               && !audio.value(QStringLiteral("backend")).toString().isEmpty()
               && !audio.value(QStringLiteral("activeSink")).toString().isEmpty()
               && !audio.value(QStringLiteral("sessionMode")).toString().isEmpty()
               && audio.value(QStringLiteral("detectedSinks")).isArray()
               && audio.value(QStringLiteral("camillaDspAvailable")).isBool()
               && !audio.value(QStringLiteral("reserveDeviceState")).toString().isEmpty(),
           (prefix + "audio section has complete ADR-001 fields").c_str());

    const QJsonObject invariants = root.value(QStringLiteral("invariants")).toObject();
    expect(invariants.value(QStringLiteral("zeroCrash")).toBool(false),
           (prefix + "invariants.zeroCrash is true").c_str());

    const QJsonObject process = root.value(QStringLiteral("process")).toObject();
    expect(process.value(QStringLiteral("startupMs")).toInteger(-1) >= 0,
           (prefix + "process.startupMs >= 0").c_str());

    const QJsonObject desktop = root.value(QStringLiteral("desktop")).toObject();
    const QJsonObject portals = desktop.value(QStringLiteral("portals")).toObject();
    expect(!desktop.isEmpty()
               && desktop.value(QStringLiteral("mprisRegistered")).isBool()
               && !desktop.value(QStringLiteral("idleInhibitBackend")).toString().isEmpty()
               && portals.value(QStringLiteral("available")).isBool()
               && portals.contains(QStringLiteral("inhibit"))
               && portals.contains(QStringLiteral("openUri"))
               && portals.contains(QStringLiteral("fileChooser"))
               && portals.contains(QStringLiteral("background"))
               && portals.contains(QStringLiteral("globalShortcuts"))
               && portals.contains(QStringLiteral("secret")),
           (prefix + "desktop section has complete ADR-001 portals and MPRIS fields").c_str());
}

void testSelfTestDeferredProbes(const QString &playerBin) {
    if (!QFileInfo::exists(playerBin) || !QFileInfo(playerBin).isExecutable()) {
        return;
    }

    QTemporaryDir tmp;
    expect(tmp.isValid(), "QTemporaryDir created for self-test deferred-probe checks");
    if (!tmp.isValid()) {
        return;
    }

    const QString runtimeDir = tmp.filePath(QStringLiteral("run"));
    QDir().mkpath(runtimeDir);

    auto makeEnv = [&]() {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("XDG_RUNTIME_DIR"), runtimeDir);
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        env.insert(QStringLiteral("LIBGL_ALWAYS_SOFTWARE"), QStringLiteral("1"));
        env.insert(QStringLiteral("QSG_RHI_BACKEND"), QStringLiteral("opengl"));
        env.insert(QStringLiteral("LUMA_NO_AUTOSPAWN_HUB"), QStringLiteral("1"));
        return env;
    };

    // 1. probe-only self-test dumps complete ADR-001 schemaVersion=1 JSON to stdout ('-').
    {
        QProcess proc;
        proc.setProgram(playerBin);
        proc.setArguments({
            QStringLiteral("--self-test"),
            QStringLiteral("--self-test-profile"), QStringLiteral("probe-only"),
            QStringLiteral("--self-test-duration-ms"), QStringLiteral("200"),
            QStringLiteral("--dump-pipeline-json"), QStringLiteral("-"),
        });
        proc.setProcessEnvironment(makeEnv());
        proc.start();
        const bool finished = proc.waitForFinished(15000);
        expect(finished && proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0,
               "probe-only --dump-pipeline-json - exits cleanly with code 0");

        QJsonParseError parseErr{};
        const QJsonDocument doc = QJsonDocument::fromJson(proc.readAllStandardOutput(), &parseErr);
        expect(parseErr.error == QJsonParseError::NoError && doc.isObject(),
               "probe-only --dump-pipeline-json - produces valid JSON object on stdout");
        if (doc.isObject()) {
            verifyAdr001GpuAndAudioFields(doc.object(), "probe-only");
            const QJsonObject process = doc.object().value(QStringLiteral("process")).toObject();
            expect(process.value(QStringLiteral("qmlErrorCount")).toInt(-1) == 0,
                   "probe-only: process.qmlErrorCount == 0");
        }
    }

    // 2. Non-probe-only media self-test early error path (errorOccurred) still populates
    //    complete ADR-001 GPU and audio diagnostics via buildFullReport() without eager
    //    pre-show player.ensureInitialized().
    {
        const QString jsonOut = tmp.filePath(QStringLiteral("early_error_report.json"));
        const QString missingMedia = tmp.filePath(QStringLiteral("nonexistent_selftest_media.mp4"));

        QProcess proc;
        proc.setProgram(playerBin);
        proc.setArguments({
            QStringLiteral("--self-test"),
            QStringLiteral("--self-test-profile"), QStringLiteral("video"),
            QStringLiteral("--media"), missingMedia,
            QStringLiteral("--self-test-duration-ms"), QStringLiteral("500"),
            QStringLiteral("--dump-pipeline-json"), jsonOut,
        });
        proc.setProcessEnvironment(makeEnv());
        proc.start();
        const bool finished = proc.waitForFinished(15000);
        expect(finished && proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 1,
               "video self-test on missing media exits cleanly with code 1");

        QFile f(jsonOut);
        const bool opened = f.open(QIODevice::ReadOnly);
        expect(opened, "video self-test early-error path wrote diagnostics JSON file");
        if (opened) {
            QJsonParseError parseErr{};
            const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &parseErr);
            expect(parseErr.error == QJsonParseError::NoError && doc.isObject(),
                   "video self-test early-error diagnostics JSON is valid");
            if (doc.isObject()) {
                verifyAdr001GpuAndAudioFields(doc.object(), "media-early-error");
            }
        }
    }

    // 3. Auto-Vulkan on headless/offscreen QPA skips WSI probing and falls back cleanly to OpenGL.
    {
        QProcessEnvironment autoEnv = makeEnv();
        autoEnv.remove(QStringLiteral("QSG_RHI_BACKEND"));
        autoEnv.remove(QStringLiteral("LUMA_RHI_BACKEND"));
        autoEnv.remove(QStringLiteral("QT_QUICK_BACKEND"));

        QProcess proc;
        proc.setProgram(playerBin);
        proc.setArguments({
            QStringLiteral("--self-test"),
            QStringLiteral("--self-test-profile"), QStringLiteral("probe-only"),
            QStringLiteral("--self-test-duration-ms"), QStringLiteral("200"),
            QStringLiteral("--dump-pipeline-json"), QStringLiteral("-"),
        });
        proc.setProcessEnvironment(autoEnv);
        proc.start();
        const bool finished = proc.waitForFinished(15000);
        expect(finished && proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0,
               "headless auto-Vulkan probe-only self-test exits cleanly with code 0");

        QJsonParseError parseErr{};
        const QJsonDocument doc = QJsonDocument::fromJson(proc.readAllStandardOutput(), &parseErr);
        expect(parseErr.error == QJsonParseError::NoError && doc.isObject(),
               "headless auto-Vulkan self-test produces valid diagnostics JSON");
        if (doc.isObject()) {
            const QJsonObject gpu = doc.object().value(QStringLiteral("gpu")).toObject();
            expect(gpu.value(QStringLiteral("rhiBackend")).toString() == QStringLiteral("opengl")
                       && gpu.value(QStringLiteral("rhiFallbackReason")).toString().contains(QStringLiteral("offscreen")),
                   "headless auto-Vulkan falls back cleanly to OpenGL with offscreen fallback reason");
        }
    }
}

} // namespace

int main(int argc, char *argv[]) {
    QGuiApplication app(argc, argv);
    testLazyAppFontsConfiguration(app);
    testVulkanWsiSelectionOrderShortCircuitAndIdentity();
    if (argc > 1) {
        const QString playerBin = QString::fromLocal8Bit(argv[1]);
        testPlayerStartupHubAutostart(playerBin);
        testSelfTestDeferredProbes(playerBin);
    }
    return g_failures == 0 ? 0 : 1;
}
