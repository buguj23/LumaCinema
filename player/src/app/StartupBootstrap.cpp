#include "app/StartupBootstrap.hpp"

#include "audio/PipeWireController.hpp"
#include "backend/MpvPlayerController.hpp"
#if LUMA_HAS_NATIVE_PLACEBO
#include "video/native/NativeVulkanContext.hpp"
#endif
#include "display/VideoViewportItem.hpp"
#include "display/WaylandSubsurfaceMpvHost.hpp"
#include "gpu/VulkanTelemetry.hpp"
#include "gpu/VulkanWsiProbe.hpp"

#include <QCommandLineParser>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QLocalSocket>
#include <QProcess>
#include <QProcessEnvironment>
#include <QQuickGraphicsConfiguration>
#include <QQuickGraphicsDevice>
#include <QSGRendererInterface>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QSurfaceFormat>
#include <QTimer>

#include <algorithm>
#include <cstring>
#include <vector>

#ifdef Q_OS_UNIX
#include <csignal>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace luma {

namespace {

#ifdef Q_OS_UNIX
int g_unixSignalPipe[2] = {-1, -1};

void unixTerminationSignalHandler(int sig) {
    if (g_unixSignalPipe[0] >= 0) {
        const char b = static_cast<char>(sig);
        const ssize_t ignored = ::write(g_unixSignalPipe[0], &b, 1);
        (void)ignored;
    }
}
#endif

QString pickInstalledFont(const QStringList &available,
                          const QStringList &candidates,
                          const QString &fallback) {
    for (const QString &c : candidates) {
        if (available.contains(c, Qt::CaseInsensitive)) {
            return c;
        }
    }
    return fallback;
}

} // namespace

VulkanProbeResult::~VulkanProbeResult() {
    if (instance != VK_NULL_HANDLE) {
        vkDestroyInstance(instance, nullptr);
        instance = VK_NULL_HANDLE;
    }
}

VulkanProbeResult::VulkanProbeResult(VulkanProbeResult &&other) noexcept
    : anyPhysicalDevice(other.anyPhysicalDevice),
      hardwareExternalMem(other.hardwareExternalMem),
      candidateInteropExtensions(std::move(other.candidateInteropExtensions)),
      instance(other.instance) {
    other.instance = VK_NULL_HANDLE;
}

VulkanProbeResult &VulkanProbeResult::operator=(VulkanProbeResult &&other) noexcept {
    if (this != &other) {
        if (instance != VK_NULL_HANDLE) {
            vkDestroyInstance(instance, nullptr);
        }
        anyPhysicalDevice = other.anyPhysicalDevice;
        hardwareExternalMem = other.hardwareExternalMem;
        candidateInteropExtensions = std::move(other.candidateInteropExtensions);
        instance = other.instance;
        other.instance = VK_NULL_HANDLE;
    }
    return *this;
}

VkInstance VulkanProbeResult::takeInstance() noexcept {
    VkInstance out = instance;
    instance = VK_NULL_HANDLE;
    return out;
}

#ifdef Q_OS_UNIX
class UnixSignalGuard::Impl {
public:
    std::unique_ptr<QSocketNotifier> notifier;
    bool installed = false;
};

UnixSignalGuard::UnixSignalGuard(QCoreApplication &app) : m_impl(std::make_unique<Impl>()) {
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, g_unixSignalPipe) != 0) {
        g_unixSignalPipe[0] = -1;
        g_unixSignalPipe[1] = -1;
        return;
    }
    m_impl->notifier = std::make_unique<QSocketNotifier>(g_unixSignalPipe[1], QSocketNotifier::Read);
    QObject::connect(m_impl->notifier.get(), &QSocketNotifier::activated, &app, [this]() {
        if (m_impl && m_impl->notifier) m_impl->notifier->setEnabled(false);
        char buf[32];
        while (g_unixSignalPipe[1] >= 0 && ::read(g_unixSignalPipe[1], buf, sizeof(buf)) > 0) {}
        QCoreApplication::quit();
    });

    struct sigaction sa{};
    sa.sa_handler = unixTerminationSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGINT, &sa, nullptr);
    m_impl->installed = true;
}

UnixSignalGuard::~UnixSignalGuard() {
    if (m_impl && m_impl->installed) {
        struct sigaction sa{};
        sa.sa_handler = SIG_DFL;
        sigemptyset(&sa.sa_mask);
        ::sigaction(SIGTERM, &sa, nullptr);
        ::sigaction(SIGINT, &sa, nullptr);
    }
    if (m_impl) {
        m_impl->notifier.reset();
    }
    for (int &fd : g_unixSignalPipe) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
}
#endif

void configureProcessLimits() {
#ifdef __GLIBC__
    ::mallopt(M_ARENA_MAX, 4);
    ::mallopt(M_MMAP_THRESHOLD, 256 * 1024);
#endif
#ifdef Q_OS_UNIX
    struct rlimit rl{};
    if (::getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 65536) {
        const rlim_t target = (rl.rlim_max == RLIM_INFINITY)
                                  ? static_cast<rlim_t>(65536)
                                  : std::min<rlim_t>(rl.rlim_max, 65536);
        if (target > rl.rlim_cur) {
            rl.rlim_cur = target;
            ::setrlimit(RLIMIT_NOFILE, &rl);
        }
    }
#endif
}

void configureOpenGlSurfaceFormat() {
    if (qEnvironmentVariableIntValue("LIBGL_ALWAYS_SOFTWARE") != 1) {
        QSurfaceFormat glFmt = QSurfaceFormat::defaultFormat();
        glFmt.setRenderableType(QSurfaceFormat::OpenGL);
        glFmt.setVersion(4, 5);
        glFmt.setProfile(QSurfaceFormat::CompatibilityProfile);
        glFmt.setAlphaBufferSize(8);
        QSurfaceFormat::setDefaultFormat(glFmt);
    }
}

VulkanProbeResult probeVulkanDevices() {
    VulkanProbeResult out;
    uint32_t loaderApi = VK_API_VERSION_1_2;
    if (auto enumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
            vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"))) {
        enumVer(&loaderApi);
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "LumaCinema";
    appInfo.apiVersion = loaderApi;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &appInfo;

    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&ci, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        return out;
    }
    out.instance = instance;

    static const char *kDesiredExts[] = {
        "VK_KHR_external_memory_fd",
        "VK_EXT_external_memory_dma_buf",
        "VK_EXT_image_drm_format_modifier",
        "VK_KHR_external_semaphore_fd",
    };

    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(instance, &count, nullptr) == VK_SUCCESS && count > 0) {
        std::vector<VkPhysicalDevice> devs(count);
        if (vkEnumeratePhysicalDevices(instance, &count, devs.data()) == VK_SUCCESS && count > 0) {
            out.anyPhysicalDevice = true;
            for (uint32_t i = 0; i < count; ++i) {
                VkPhysicalDeviceProperties props{};
                vkGetPhysicalDeviceProperties(devs[i], &props);
                uint32_t extCount = 0;
                if (vkEnumerateDeviceExtensionProperties(devs[i], nullptr, &extCount, nullptr) != VK_SUCCESS) {
                    continue;
                }
                std::vector<VkExtensionProperties> exts(extCount);
                if (extCount > 0) {
                    vkEnumerateDeviceExtensionProperties(devs[i], nullptr, &extCount, exts.data());
                }

                QByteArrayList found;
                for (const char *want : kDesiredExts) {
                    for (const auto &ext : exts) {
                        if (std::strcmp(ext.extensionName, want) == 0) {
                            found.append(QByteArray(want));
                            break;
                        }
                    }
                }

                const bool isHw = (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU);
                if (isHw && found.contains("VK_KHR_external_memory_fd")) {
                    out.hardwareExternalMem = true;
                }

                for (const QByteArray &extension : found) {
                    if (!out.candidateInteropExtensions.contains(extension)) {
                        out.candidateInteropExtensions.append(extension);
                    }
                }
            }
        }
    }

    return out;
}

RhiBootstrapPlan selectInitialRhi() {
    RhiBootstrapPlan plan;
    const QString lumaReq = qEnvironmentVariable("LUMA_RHI_BACKEND").trimmed().toLower();
    const QByteArray qsgReq = qgetenv("QSG_RHI_BACKEND").trimmed().toLower();
    const QByteArray qtQuickReq = qgetenv("QT_QUICK_BACKEND").trimmed().toLower();

    if (qEnvironmentVariable(SceneGraphErrorFallbackGuard::kRetriedEnvVar).trimmed() == QLatin1String("1")) {
        plan.fallbackReason = qEnvironmentVariable(SceneGraphErrorFallbackGuard::kReasonEnvVar).trimmed();
        if (plan.fallbackReason.isEmpty()) {
            plan.fallbackReason = QStringLiteral("sceneGraphError OpenGL fallback retry");
        }
    }

    if (lumaReq == QStringLiteral("software")
        || qsgReq == "software"
        || qtQuickReq == "software") {
        if (qEnvironmentVariableIntValue("LUMA_FORCE_QT_SOFTWARE") == 1) {
            plan.choice = RhiChoice::Software;
            plan.reason = QStringLiteral("explicit LUMA_FORCE_QT_SOFTWARE=1");
        } else {
            plan.choice = RhiChoice::OpenGL;
            plan.reason = QStringLiteral("software OpenGL (llvmpipe) compatible with VideoViewportItem");
            qputenv("LIBGL_ALWAYS_SOFTWARE", "1");
            qunsetenv("QT_QUICK_BACKEND");
        }
    } else if (lumaReq == QStringLiteral("opengl") || lumaReq == QStringLiteral("gl")
               || qsgReq == "opengl" || qsgReq == "gl") {
        plan.choice = RhiChoice::OpenGL;
        plan.reason = plan.fallbackReason.isEmpty()
                          ? QStringLiteral("requested OpenGL fallback")
                          : plan.fallbackReason;
        if (qtQuickReq == "software") {
            qunsetenv("QT_QUICK_BACKEND");
            qputenv("LIBGL_ALWAYS_SOFTWARE", "1");
        }
    } else {
        plan.explicitVulkan = (lumaReq == QStringLiteral("vulkan") || qsgReq == "vulkan");
        plan.vkProbe = probeVulkanDevices();
        const bool canUseVulkan = plan.explicitVulkan
                                      ? plan.vkProbe.anyPhysicalDevice
                                      : plan.vkProbe.hardwareExternalMem;
        if (!canUseVulkan) {
            plan.choice = RhiChoice::OpenGL;
            plan.reason = plan.vkProbe.anyPhysicalDevice
                              ? QStringLiteral("auto-fallback (no hardware Vulkan GPU with VK_KHR_external_memory_fd)")
                              : QStringLiteral("auto-fallback (no Vulkan physical devices found)");
            plan.fallbackReason = plan.reason;
            qWarning().noquote()
                << "[LumaCinema] Vulkan RHI unavailable (" << plan.reason
                << "); falling back cleanly to OpenGL RHI backend.";
        }
    }

    if (plan.choice == RhiChoice::Software) {
        qunsetenv("QSG_RHI_BACKEND");
        qputenv("QT_QUICK_BACKEND", "software");
    } else if (plan.choice == RhiChoice::OpenGL) {
        qputenv("QSG_RHI_BACKEND", "opengl");
        configureOpenGlSurfaceFormat();
    }

    return plan;
}

void validateVulkanWsiAndFinalizeRhi(const QGuiApplication &app, RhiBootstrapPlan &plan) {
    if (plan.choice == RhiChoice::Vulkan) {
        const VulkanWsiEvaluation wsiEval = probeVulkanWsi(app.platformName(), plan.explicitVulkan);
        if (!wsiEval.usable) {
            plan.choice = RhiChoice::OpenGL;
            plan.reason = wsiEval.reason;
            plan.fallbackReason = wsiEval.reason;
            qputenv("QSG_RHI_BACKEND", "opengl");
            configureOpenGlSurfaceFormat();
            qWarning().noquote()
                << "[LumaCinema] Vulkan WSI validation rejected (" << plan.reason
                << "); falling back cleanly to OpenGL RHI backend.";
        } else {
            plan.vkProbe.candidateInteropExtensions = wsiEval.candidateInteropExtensions;
            plan.vkProbe.hardwareExternalMem = plan.vkProbe.hardwareExternalMem || wsiEval.hardwareExternalMem;
        }
    }

    if (plan.choice == RhiChoice::Vulkan) {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
    } else if (plan.choice == RhiChoice::OpenGL) {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    } else {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    }
    QQuickWindow::setTextRenderType(QQuickWindow::NativeTextRendering);
}

QVariantMap configureAppFonts(QGuiApplication &app) {
    const QStringList availableFonts = QFontDatabase::families();
    const QString sansFont = pickInstalledFont(
        availableFonts,
        {
            QStringLiteral("Noto Sans CJK SC"),
            QStringLiteral("Source Han Sans SC"),
            QStringLiteral("MiSans"),
            QStringLiteral("HarmonyOS Sans SC"),
            QStringLiteral("WenQuanYi Micro Hei"),
            QStringLiteral("Inter"),
            QStringLiteral("DejaVu Sans"),
        },
        QStringLiteral("sans-serif"));

    const QString monoFont = pickInstalledFont(
        availableFonts,
        {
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
        },
        sansFont);

    QFont appFont;
    appFont.setFamilies({
        sansFont,
        QStringLiteral("Noto Sans CJK SC"),
        QStringLiteral("Source Han Sans SC"),
        QStringLiteral("DejaVu Sans"),
    });
    appFont.setStyleHint(QFont::SansSerif);
    appFont.setPixelSize(14);
    app.setFont(appFont);

    QVariantMap appFonts;
    appFonts[QStringLiteral("sans")] = sansFont;
    appFonts[QStringLiteral("mono")] = monoFont;
    return appFonts;
}

StartupCliOptions parseStartupCli(const QCoreApplication &app) {
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("LumaCinema — Linux-First HDR Cinema Player & Media Library"));
    parser.addHelpOption();
    parser.addVersionOption();

    QCommandLineOption directHdrOpt(QStringLiteral("direct-hdr"),
                                    QStringLiteral("Launch opened file directly in Wayland/Vulkan gpu-next HDR mode"));
    QCommandLineOption nativeVideoOpt(QStringLiteral("native-video-engine"),
                                      QStringLiteral("Enable experimental FFmpeg/libplacebo video engine (default off, diagnosed mpv fallback)"));
    QCommandLineOption newInstanceOpt(QStringLiteral("new-instance"),
                                      QStringLiteral("Launch an independent window instead of forwarding to an existing instance"));
    QCommandLineOption enableVerifyOpt(QStringLiteral("enable-verify"),
                                       QStringLiteral("Enable local Agent Self-Verification IPC server (disabled by default)"));
    QCommandLineOption verifySockOpt(QStringLiteral("verify-sock"),
                                     QStringLiteral("Custom Verification IPC socket path"),
                                     QStringLiteral("path"));
    QCommandLineOption selfTestOpt(QStringLiteral("self-test"),
                                   QStringLiteral("Run non-interactive bottom-layer pipeline self-test and exit"));
    QCommandLineOption dumpPipelineJsonOpt(QStringLiteral("dump-pipeline-json"),
                                           QStringLiteral("Write ADR-001 schemaVersion=1 pipeline diagnostics JSON to file or '-' for stdout"),
                                           QStringLiteral("path"));
    QCommandLineOption mediaOpt(QStringLiteral("media"),
                                QStringLiteral("Media file or URL to test/open"),
                                QStringLiteral("path"));
    QCommandLineOption selfTestDurationOpt(QStringLiteral("self-test-duration-ms"),
                                           QStringLiteral("Duration in milliseconds to run playback during --self-test"),
                                           QStringLiteral("ms"),
                                           QStringLiteral("2000"));
    QCommandLineOption selfTestProfileOpt(QStringLiteral("self-test-profile"),
                                          QStringLiteral("Self-test profile: probe-only | video | hdr | audio | subsurface"),
                                          QStringLiteral("profile"),
                                          QStringLiteral("probe-only"));
    QCommandLineOption unmuteOpt(QStringLiteral("unmute"),
                                 QStringLiteral("Do not mute audio during --self-test"));

    parser.addOption(directHdrOpt);
    parser.addOption(nativeVideoOpt);
    parser.addOption(newInstanceOpt);
    parser.addOption(enableVerifyOpt);
    parser.addOption(verifySockOpt);
    parser.addOption(selfTestOpt);
    parser.addOption(dumpPipelineJsonOpt);
    parser.addOption(mediaOpt);
    parser.addOption(selfTestDurationOpt);
    parser.addOption(selfTestProfileOpt);
    parser.addOption(unmuteOpt);
    parser.addPositionalArgument(QStringLiteral("media"), QStringLiteral("Optional media file or URL to play immediately"));
    parser.process(app);

    StartupCliOptions cli;
    cli.nativeVideoRequested = parser.isSet(nativeVideoOpt)
                               || qEnvironmentVariableIntValue("LUMA_NATIVE_VIDEO_ENGINE") == 1;
    cli.selfTestMode = parser.isSet(selfTestOpt);
    cli.dumpJsonPath = parser.value(dumpPipelineJsonOpt);
    cli.selfTestDurationMs = std::clamp(parser.value(selfTestDurationOpt).toInt(), 200, 30000);
    cli.selfTestProfile = parser.value(selfTestProfileOpt).trimmed().toLower();
    cli.selfTestUnmute = parser.isSet(unmuteOpt);
    cli.verifyEnabled = !cli.selfTestMode
                        && (parser.isSet(enableVerifyOpt)
                            || qEnvironmentVariableIntValue("LUMA_ENABLE_VERIFY") == 1);
    cli.verifySockPath = parser.value(verifySockOpt);
    cli.newInstance = parser.isSet(newInstanceOpt);

    const QStringList posArgs = parser.positionalArguments();
    cli.normalizedMediaArgs.reserve(posArgs.size() + 1);
    if (!parser.value(mediaOpt).trimmed().isEmpty()) {
        const QString norm = SingleInstanceGuard::normalizeMediaArg(parser.value(mediaOpt));
        if (!norm.isEmpty()) cli.normalizedMediaArgs << norm;
    }
    for (const QString &raw : posArgs) {
        const QString norm = SingleInstanceGuard::normalizeMediaArg(raw);
        if (!norm.isEmpty() && !cli.normalizedMediaArgs.contains(norm)) {
            cli.normalizedMediaArgs << norm;
        }
    }
    cli.firstMedia = cli.normalizedMediaArgs.isEmpty() ? QString() : cli.normalizedMediaArgs.first();
    cli.launchDirect = parser.isSet(directHdrOpt) && !cli.selfTestMode;

    if (cli.selfTestMode && !cli.firstMedia.isEmpty()
        && cli.selfTestProfile == QLatin1String("probe-only")
        && !parser.isSet(selfTestProfileOpt)) {
        cli.selfTestProfile = QStringLiteral("video");
    }

    return cli;
}

std::jthread maybeAutoStartHub(const QString &hubSockPath) {
    if (qEnvironmentVariableIntValue("LUMA_NO_AUTOSPAWN_HUB") == 1) {
        return {};
    }
    QString sockPath = hubSockPath;
    QString appDir = QCoreApplication::applicationDirPath();
    return std::jthread([sockPath = std::move(sockPath), appDir = std::move(appDir)](std::stop_token stopToken) {
        if (stopToken.stop_requested()) return;
        if (QFileInfo::exists(sockPath)) {
            QLocalSocket probe;
            probe.connectToServer(sockPath);
            if (probe.waitForConnected(80)) {
                probe.disconnectFromServer();
                return;
            }
        }
        if (stopToken.stop_requested()) return;
        QStringList candidates = {
            appDir + QStringLiteral("/luma-hub"),
            appDir + QStringLiteral("/../hub/target/release/luma-hub"),
            QStringLiteral("/usr/local/bin/luma-hub"),
            QStringLiteral("/usr/bin/luma-hub"),
        };
        const QString inPath = QStandardPaths::findExecutable(QStringLiteral("luma-hub"));
        if (!inPath.isEmpty() && !candidates.contains(inPath)) {
            candidates << inPath;
        }
        for (const QString &bin : candidates) {
            if (stopToken.stop_requested()) return;
            const QFileInfo fi(bin);
            if (fi.exists() && fi.isExecutable()) {
                QProcess::startDetached(bin, {});
                return;
            }
        }
    });
}

void configureMainWindowGraphics(QQuickWindow *win,
                                 RhiBootstrapPlan &rhiPlan,
                                 std::shared_ptr<NativeVulkanContext> &nativeVulkanContext,
                                 MpvPlayerController &player,
                                 VulkanTelemetry &vulkan) {
    // Enable root window alpha so the transparent video-hole cutout cleanly
    // reveals the underlying Wayland subsurface / X11 child window without an
    // opaque Qt background clear.
    if (win) {
        win->setColor(Qt::transparent);
    }
    if (rhiPlan.choice == RhiChoice::Vulkan) {
        QQuickGraphicsConfiguration gfxCfg = win->graphicsConfiguration();
        QByteArrayList exts = gfxCfg.deviceExtensions();
        for (const QByteArray &ext : rhiPlan.vkProbe.candidateInteropExtensions) {
            if (!exts.contains(ext)) {
                exts.append(ext);
            }
        }
        gfxCfg.setDeviceExtensions(exts);
        win->setGraphicsConfiguration(gfxCfg);
#if LUMA_HAS_NATIVE_PLACEBO
        if (nativeVulkanContext && !nativeVulkanContext->prepareForWindow(win, exts)) {
            const QString nativeErr = nativeVulkanContext->error();
            win->destroy();
            win->setVulkanInstance(nullptr);
            win->setGraphicsDevice(QQuickGraphicsDevice());
            nativeVulkanContext.reset();
            player.setNativeVideoVulkanContext(nullptr);
            rhiPlan.choice = RhiChoice::OpenGL;
            rhiPlan.reason = QStringLiteral("NativeVulkanContext::prepareForWindow failed: %1").arg(nativeErr);
            rhiPlan.fallbackReason = rhiPlan.reason;
            qputenv("QSG_RHI_BACKEND", "opengl");
            configureOpenGlSurfaceFormat();
            QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
            win->setSurfaceType(QSurface::OpenGLSurface);
            if (qEnvironmentVariableIntValue("LIBGL_ALWAYS_SOFTWARE") != 1) {
                win->setFormat(QSurfaceFormat::defaultFormat());
            }
            qWarning().noquote()
                << "[LumaCinema] Native Vulkan startup unavailable (" << nativeErr
                << "); falling back cleanly to OpenGL RHI backend.";
        }
#else
        Q_UNUSED(nativeVulkanContext);
        Q_UNUSED(player);
#endif
        if (rhiPlan.choice == RhiChoice::Vulkan) {
            qInfo().noquote() << "[LumaCinema] Qt Quick RHI backend: Vulkan; device extensions:"
                              << exts.join(", ");
            QObject::connect(win, &QQuickWindow::sceneGraphInitialized, win, [win, &vulkan]() {
                auto *ri = win->rendererInterface();
                if (!ri) return;
                auto *physPtr = static_cast<VkPhysicalDevice *>(
                    ri->getResource(win, QSGRendererInterface::PhysicalDeviceResource));
                if (physPtr && *physPtr != VK_NULL_HANDLE) {
                    VkPhysicalDeviceIDProperties idProps{};
                    idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
                    VkPhysicalDeviceProperties2 props2{};
                    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
                    props2.pNext = &idProps;
                    vkGetPhysicalDeviceProperties2(*physPtr, &props2);
                    const uint32_t vid = props2.properties.vendorID;
                    const uint32_t did = props2.properties.deviceID;
                    const QString name = QString::fromUtf8(props2.properties.deviceName);
                    const QByteArray uuid(reinterpret_cast<const char *>(idProps.deviceUUID), VK_UUID_SIZE);
                    QMetaObject::invokeMethod(&vulkan, [&vulkan, vid, did, name, uuid]() {
                        vulkan.syncActiveSceneGraphDevice(vid, did, name, uuid);
                    }, Qt::QueuedConnection);
                }
            }, Qt::DirectConnection);
        } else {
            qInfo().noquote() << "[LumaCinema] Qt Quick RHI backend: OpenGL (" << rhiPlan.reason << ")";
        }
    } else if (rhiPlan.choice == RhiChoice::OpenGL) {
        qInfo().noquote() << "[LumaCinema] Qt Quick RHI backend: OpenGL (" << rhiPlan.reason << ")";
    } else {
        qInfo().noquote() << "[LumaCinema] Qt Quick RHI backend: Software (" << rhiPlan.reason << ")";
    }
}

void installSceneGraphFallbackHandler(QGuiApplication &app,
                                      QQuickWindow *win,
                                      RhiBootstrapPlan &rhiPlan,
                                      SingleInstanceGuard &instanceGuard,
                                      bool selfTestMode) {
    auto sgErrorRetryTriggered = std::make_shared<bool>(false);
    QObject::connect(win, &QQuickWindow::sceneGraphError, &app,
                     [&rhiPlan, &instanceGuard, &app, win, selfTestMode,
                      sgErrorRetryTriggered](QQuickWindow::SceneGraphError error, const QString &message) {
                         const QString errReason = QStringLiteral("sceneGraphError(%1): %2")
                                                       .arg(static_cast<int>(error))
                                                       .arg(message.trimmed());
                         rhiPlan.fallbackReason = errReason;
                         qWarning().noquote() << "[LumaCinema] Qt Quick sceneGraphError:" << errReason;
                         const QString envRetried =
                             qEnvironmentVariable(SceneGraphErrorFallbackGuard::kRetriedEnvVar);
                         if (!SceneGraphErrorFallbackGuard::shouldRetryWithOpenGl(
                                 rhiPlan.choice == RhiChoice::Vulkan, *sgErrorRetryTriggered, envRetried)) {
                             qCritical().noquote()
                                 << "[LumaCinema] OpenGL fallback retry suppressed (already retried or non-Vulkan backend); exiting cleanly.";
                             QCoreApplication::exit(selfTestMode ? 1 : -1);
                             return;
                         }
                         *sgErrorRetryTriggered = true;
                         instanceGuard.releasePrimary();
                         win->hide();
                         const QString program = QCoreApplication::applicationFilePath();
                         const QStringList args = QCoreApplication::arguments().mid(1);
                         const QProcessEnvironment retryEnv =
                             SceneGraphErrorFallbackGuard::buildRetryEnvironment(
                                 QProcessEnvironment::systemEnvironment(), errReason);
                         qWarning().noquote()
                             << "[LumaCinema] Retrying once with OpenGL RHI fallback after sceneGraphError.";
                         if (selfTestMode) {
                             auto *retryProc = new QProcess(&app);
                             retryProc->setProgram(program);
                             retryProc->setArguments(args);
                             retryProc->setProcessEnvironment(retryEnv);
                             retryProc->setProcessChannelMode(QProcess::ForwardedChannels);
                             QObject::connect(retryProc,
                                              qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
                                              &app, [](int code, QProcess::ExitStatus status) {
                                                  QCoreApplication::exit(status == QProcess::NormalExit ? code : 1);
                                              });
                             QObject::connect(retryProc, &QProcess::errorOccurred, &app,
                                              [](QProcess::ProcessError) { QCoreApplication::exit(1); });
                             retryProc->start();
                         } else {
                             QProcess retryProc;
                             retryProc.setProgram(program);
                             retryProc.setArguments(args);
                             retryProc.setProcessEnvironment(retryEnv);
                             if (!retryProc.startDetached()) {
                                 qCritical().noquote()
                                     << "[LumaCinema] Failed to launch OpenGL fallback retry process.";
                                 QCoreApplication::exit(-1);
                                 return;
                             }
                             QCoreApplication::exit(0);
                         }
                     });
}

int runSelfTestMode(QGuiApplication &app,
                    QQuickWindow *mainWindow,
                    MpvPlayerController &player,
                    PipeWireController &pipewire,
                    const StartupCliOptions &cli,
                    const std::function<PipelineDiagnosticReport()> &buildFullReport) {
    if (!cli.selfTestUnmute) {
        player.setMuted(true);
        player.setVolume(0.0);
    }

    struct SubsurfaceResizeBurstState {
        bool tested = false;
        bool completed = false;
        int steps = 0;
        int finalW = 0;
        int finalH = 0;
    };
    auto resizeBurst = std::make_shared<SubsurfaceResizeBurstState>();

    auto finalized = std::make_shared<bool>(false);
    auto deferredForAudio = std::make_shared<bool>(false);
    auto deferredForFirstFrame = std::make_shared<bool>(false);
    auto finishSelfTestFn = std::make_shared<std::function<void(int)>>();
    *finishSelfTestFn = [&, finalized, deferredForAudio, deferredForFirstFrame, resizeBurst, finishSelfTestFn](int forcedExitCode) {
        if (*finalized) return;
        const bool requiresVideoFrame =
            (cli.selfTestProfile == QLatin1String("video") || cli.selfTestProfile == QLatin1String("hdr"))
            && !cli.firstMedia.isEmpty();
        const bool missingHdrMetadata =
            (cli.selfTestProfile == QLatin1String("hdr") && player.hdrFormatTag().trimmed().isEmpty());
        if (forcedExitCode < 0 && requiresVideoFrame && player.lastError().isEmpty()
            && (player.decodedFrameCount() == 0 || missingHdrMetadata) && !*deferredForFirstFrame) {
            *deferredForFirstFrame = true;
            auto resumed = std::make_shared<bool>(false);
            auto connFrame = std::make_shared<QMetaObject::Connection>();
            auto connInfo = std::make_shared<QMetaObject::Connection>();
            auto tryResume = [&player, cli, finishSelfTestFn, forcedExitCode, connFrame, connInfo, resumed](bool force) {
                if (*resumed) return;
                const bool haveFrame = player.decodedFrameCount() > 0;
                const bool haveHdr = (cli.selfTestProfile != QLatin1String("hdr"))
                    || !player.hdrFormatTag().trimmed().isEmpty();
                if (!force && (!haveFrame || !haveHdr)) return;
                *resumed = true;
                QObject::disconnect(*connFrame);
                QObject::disconnect(*connInfo);
                (*finishSelfTestFn)(forcedExitCode);
            };
            *connFrame = QObject::connect(&player, &MpvPlayerController::firstFrameRendered, &app, [tryResume]() {
                tryResume(false);
            });
            *connInfo = QObject::connect(&player, &MpvPlayerController::mediaInfoChanged, &app, [tryResume]() {
                tryResume(false);
            });
            QTimer::singleShot(3000, &app, [tryResume]() { tryResume(true); });
            return;
        }
        if (forcedExitCode != 3 && !pipewire.audioProbeReady() && !*deferredForAudio) {
            *deferredForAudio = true;
            auto conn = std::make_shared<QMetaObject::Connection>();
            *conn = QObject::connect(
                &pipewire,
                &PipeWireController::capabilitiesProbed,
                &app,
                [finishSelfTestFn, forcedExitCode, conn]() {
                    QObject::disconnect(*conn);
                    (*finishSelfTestFn)(forcedExitCode);
                });
            pipewire.ensureAudioSubsystemInitialized();
            QTimer::singleShot(1500, &app, [finishSelfTestFn, forcedExitCode, conn]() {
                QObject::disconnect(*conn);
                (*finishSelfTestFn)(forcedExitCode);
            });
            return;
        }
        *finalized = true;

        auto rep = buildFullReport();
        if (resizeBurst->tested) {
            rep.subsurface.rapidPausedResizeTested = true;
            rep.subsurface.rapidPausedResizeCompleted = resizeBurst->completed;
            rep.subsurface.rapidPausedResizeSteps = resizeBurst->steps;
            if (rep.subsurface.finalLogicalWidth <= 0) {
                rep.subsurface.finalLogicalWidth = resizeBurst->finalW;
            }
            if (rep.subsurface.finalLogicalHeight <= 0) {
                rep.subsurface.finalLogicalHeight = resizeBurst->finalH;
            }
        }
        const auto evaluated = PipelineDiagnostics::evaluateInvariants(rep);
        QString writeErr;
        if (!cli.dumpJsonPath.isEmpty()) {
            PipelineDiagnostics::writeJsonToFileOrStdout(rep, cli.dumpJsonPath, &writeErr);
            if (!writeErr.isEmpty()) {
                qWarning().noquote() << "[LumaCinema self-test] JSON write error:" << writeErr;
            }
        }

        int exitCode = forcedExitCode;
        if (exitCode < 0) {
            bool ok = evaluated.allPassed();
            if (!player.lastError().isEmpty()) ok = false;
            if ((cli.selfTestProfile == QLatin1String("video") || cli.selfTestProfile == QLatin1String("hdr"))
                && rep.video.decodedFrames == 0) {
                ok = false;
            }
            if (cli.selfTestProfile == QLatin1String("hdr") && rep.video.hdrFormat.trimmed().isEmpty()) {
                ok = false;
            }
            if (cli.selfTestProfile == QLatin1String("subsurface")
                && (!rep.subsurface.rapidPausedResizeTested || !rep.subsurface.rapidPausedResizeCompleted)) {
                ok = false;
            }
            exitCode = ok ? 0 : 1;
        }
        player.stop();
        QCoreApplication::exit(exitCode);
    };
    auto finishSelfTest = [finishSelfTestFn](int forcedExitCode) {
        (*finishSelfTestFn)(forcedExitCode);
    };

    QTimer::singleShot(cli.selfTestDurationMs + 15000, &app, [finishSelfTest]() {
        finishSelfTest(3);
    });

    QObject::connect(&player, &MpvPlayerController::errorOccurred, &app, [finishSelfTest](const QString &msg) {
        if (!msg.isEmpty()) {
            QTimer::singleShot(100, [finishSelfTest]() { finishSelfTest(1); });
        }
    });

    if (cli.selfTestProfile == QLatin1String("probe-only") || cli.firstMedia.isEmpty()) {
        QTimer::singleShot(std::min(cli.selfTestDurationMs, 400), &app, [finishSelfTest]() {
            finishSelfTest(-1);
        });
    } else if (cli.selfTestProfile == QLatin1String("subsurface")) {
        if (mainWindow) {
            mainWindow->setProperty("currentRoute", QStringLiteral("player"));
        }
        const QString firstMedia = cli.firstMedia;
        const bool preferWaylandSubsurface = player.canUseWaylandSubsurface();
        QTimer::singleShot(100, &player, [&player, firstMedia, preferWaylandSubsurface]() {
            if (preferWaylandSubsurface) {
                player.loadMediaDirectHdr(firstMedia);
            } else {
                MediaOpenRequest request;
                request.targetUri = firstMedia;
                request.muted = player.muted();
                IVideoEngine &videoEngine = player;
                videoEngine.openMedia(request);
            }
        });

        auto burstStarted = std::make_shared<bool>(false);
        auto waitStart = std::make_shared<QElapsedTimer>();
        waitStart->start();
        auto *readyPoll = new QTimer(&app);
        readyPoll->setInterval(50);
        const int attachTimeoutMs = std::max(cli.selfTestDurationMs, 2500);
        QObject::connect(readyPoll, &QTimer::timeout, &app, [&, readyPoll, burstStarted, waitStart, resizeBurst, finishSelfTest, attachTimeoutMs]() {
            if (*burstStarted) return;
            const WaylandSubsurfaceMpvHost *subHost = player.subsurfaceHost();
            const bool subAttached = (subHost != nullptr && subHost->isSubsurfaceAttached());
            const bool fallbackDecoded = (!player.canUseWaylandSubsurface() && player.decodedFrameCount() > 0);
            const bool timedOut = (waitStart->elapsed() >= attachTimeoutMs);
            if (!subAttached && !fallbackDecoded && !timedOut) {
                return;
            }
            *burstStarted = true;
            readyPoll->stop();

            // Pause playback and execute a deterministic 12-step rapid paused resize burst.
            player.setPaused(true);
            static const std::vector<QSize> kBurstSizes = {
                {960, 540}, {1024, 576}, {1120, 630}, {800, 450},
                {1200, 675}, {896, 504}, {1280, 720}, {928, 522},
                {1152, 648}, {864, 486}, {1184, 666}, {1040, 585},
            };
            auto stepIdx = std::make_shared<size_t>(0);
            auto *burstTimer = new QTimer(&app);
            burstTimer->setInterval(12);
            QObject::connect(burstTimer, &QTimer::timeout, &app, [&, burstTimer, stepIdx, resizeBurst, finishSelfTest]() {
                if (*stepIdx < kBurstSizes.size()) {
                    const QSize sz = kBurstSizes[*stepIdx];
                    ++(*stepIdx);
                    if (mainWindow) {
                        mainWindow->resize(sz);
                        mainWindow->requestUpdate();
                    }
                    const double dpr = mainWindow ? mainWindow->devicePixelRatio() : 1.0;
                    if (player.subsurfaceHost() && player.subsurfaceHost()->isServerRunning()) {
                        player.syncDirectSubsurfaceGeometry(QRectF(0.0, 0.0, sz.width(), sz.height()), dpr, true);
                    }
                    return;
                }
                burstTimer->stop();
                resizeBurst->tested = true;
                resizeBurst->steps = static_cast<int>(kBurstSizes.size());
                resizeBurst->finalW = kBurstSizes.back().width();
                resizeBurst->finalH = kBurstSizes.back().height();

                auto settleStart = std::make_shared<QElapsedTimer>();
                settleStart->start();
                auto *settleTimer = new QTimer(&app);
                settleTimer->setInterval(25);
                QObject::connect(settleTimer, &QTimer::timeout, &app, [&, settleTimer, settleStart, resizeBurst, finishSelfTest]() {
                    const WaylandSubsurfaceMpvHost *host = player.subsurfaceHost();
                    const bool settled = (!host || !host->isSyncResizeActive());
                    if (settled || settleStart->elapsed() >= 1200) {
                        settleTimer->stop();
                        resizeBurst->completed = settled;
                        finishSelfTest(-1);
                    }
                });
                settleTimer->start();
            });
            burstTimer->start();
        });
        readyPoll->start();
    } else {
        if (mainWindow) {
            mainWindow->setProperty("currentRoute", QStringLiteral("player"));
        }
        auto *pumpTimer = new QTimer(&app);
        pumpTimer->setInterval(120);
        QObject::connect(pumpTimer, &QTimer::timeout, &app, [mainWindow, &player]() {
            if (mainWindow && player.hasMedia() && !player.isAudioOnly()) {
                if (auto *vp = mainWindow->findChild<VideoViewportItem *>()) {
                    if (vp->isVisible()) {
                        vp->update();
                    }
                }
                mainWindow->requestUpdate();
            }
        });
        pumpTimer->start();

        const QString firstMedia = cli.firstMedia;
        QTimer::singleShot(100, &player, [&player, firstMedia]() {
            MediaOpenRequest request;
            request.targetUri = firstMedia;
            request.muted = player.muted();
            IVideoEngine &videoEngine = player;
            videoEngine.openMedia(request);
        });
        const bool waitForVideoFrame =
            (cli.selfTestProfile == QLatin1String("video") || cli.selfTestProfile == QLatin1String("hdr"));
        if (waitForVideoFrame) {
            auto playbackTimerStarted = std::make_shared<bool>(false);
            QObject::connect(&player, &MpvPlayerController::firstFrameRendered, &app,
                             [playbackTimerStarted, durationMs = cli.selfTestDurationMs, &app, finishSelfTest]() {
                                 if (*playbackTimerStarted) return;
                                 *playbackTimerStarted = true;
                                 QTimer::singleShot(durationMs, &app, [finishSelfTest]() {
                                     finishSelfTest(-1);
                                 });
                             });
            QTimer::singleShot(cli.selfTestDurationMs + 8000, &app, [finishSelfTest]() {
                finishSelfTest(-1);
            });
        } else {
            QTimer::singleShot(cli.selfTestDurationMs + 600, &app, [finishSelfTest]() {
                finishSelfTest(-1);
            });
        }
    }

    return app.exec();
}

} // namespace luma
