#include "audio/PipeWireController.hpp"
#include "audio/TicketAudioPlayer.hpp"
#include "backend/MpvPlayerController.hpp"
#if LUMA_HAS_NATIVE_PLACEBO
#include "video/native/NativeVulkanContext.hpp"
#endif
#include "core/AppFonts.hpp"
#include "core/DesktopBridge.hpp"
#include "core/DisplayColorProbe.hpp"
#include "core/PipelineDiagnostics.hpp"
#include "core/RoundedImageProvider.hpp"
#include "core/SingleInstanceGuard.hpp"
#include "core/WaylandNativeBridge.hpp"
#include "display/HeadlessDisplayAdapter.hpp"
#include "display/VideoViewportItem.hpp"
#include "display/X11DisplayAdapter.hpp"
#include "gpu/VulkanTelemetry.hpp"
#include "gpu/VulkanWsiProbe.hpp"
#include "ipc/HubClient.hpp"
#include "ipc/MprisService.hpp"
#include "platform/CapabilityProbe.hpp"
#include "platform/IdleInhibitCoordinator.hpp"
#include "platform/PortalAdapter.hpp"
#include "ui/RhineArchiveItem.hpp"
#include "verify/VerificationServer.hpp"

#include <QCommandLineParser>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QLocalSocket>
#include <QProcess>
#include <QProcessEnvironment>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlError>
#include <QQuickGraphicsConfiguration>
#include <QQuickGraphicsDevice>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QSurfaceFormat>
#include <QTimer>
#include <functional>
#include <QVariantMap>
#include <qqml.h>

#include <algorithm>
#include <clocale>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>
#include <vulkan/vulkan.h>

#ifdef Q_OS_UNIX
#include <csignal>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace {

struct VulkanProbeResult {
    bool anyPhysicalDevice = false;
    bool hardwareExternalMem = false;
    QByteArrayList candidateInteropExtensions;
    VkInstance instance = VK_NULL_HANDLE;

    VulkanProbeResult() = default;
    ~VulkanProbeResult() {
        if (instance != VK_NULL_HANDLE) {
            vkDestroyInstance(instance, nullptr);
            instance = VK_NULL_HANDLE;
        }
    }
    VulkanProbeResult(const VulkanProbeResult &) = delete;
    VulkanProbeResult &operator=(const VulkanProbeResult &) = delete;
    VulkanProbeResult(VulkanProbeResult &&other) noexcept
        : anyPhysicalDevice(other.anyPhysicalDevice),
          hardwareExternalMem(other.hardwareExternalMem),
          candidateInteropExtensions(std::move(other.candidateInteropExtensions)),
          instance(other.instance) {
        other.instance = VK_NULL_HANDLE;
    }
    VulkanProbeResult &operator=(VulkanProbeResult &&other) noexcept {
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

    VkInstance takeInstance() noexcept {
        VkInstance out = instance;
        instance = VK_NULL_HANDLE;
        return out;
    }
};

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

#ifdef Q_OS_UNIX
int g_unixSignalPipe[2] = {-1, -1};

void unixTerminationSignalHandler(int sig) {
    if (g_unixSignalPipe[0] >= 0) {
        const char b = static_cast<char>(sig);
        const ssize_t ignored = ::write(g_unixSignalPipe[0], &b, 1);
        (void)ignored;
    }
}

class UnixSignalGuard {
public:
    explicit UnixSignalGuard(QCoreApplication &app) {
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, g_unixSignalPipe) != 0) {
            g_unixSignalPipe[0] = -1;
            g_unixSignalPipe[1] = -1;
            return;
        }
        m_notifier = std::make_unique<QSocketNotifier>(g_unixSignalPipe[1], QSocketNotifier::Read);
        QObject::connect(m_notifier.get(), &QSocketNotifier::activated, &app, [this]() {
            if (m_notifier) m_notifier->setEnabled(false);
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
        m_installed = true;
    }

    ~UnixSignalGuard() {
        if (m_installed) {
            struct sigaction sa{};
            sa.sa_handler = SIG_DFL;
            sigemptyset(&sa.sa_mask);
            ::sigaction(SIGTERM, &sa, nullptr);
            ::sigaction(SIGINT, &sa, nullptr);
        }
        m_notifier.reset();
        for (int &fd : g_unixSignalPipe) {
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        }
    }

private:
    std::unique_ptr<QSocketNotifier> m_notifier;
    bool m_installed = false;
};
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

std::jthread maybeAutoStartHub(const QString &hubSockPath) {
    if (qEnvironmentVariableIntValue("LUMA_NO_AUTOSPAWN_HUB") == 1) {
        return {};
    }
    QString sockPath = hubSockPath;
    QString appDir = QCoreApplication::applicationDirPath();
    return std::jthread([sockPath = std::move(sockPath), appDir = std::move(appDir)](std::stop_token stopToken) {
        if (stopToken.stop_requested()) {
            return;
        }
        if (QFileInfo::exists(sockPath)) {
            QLocalSocket probe;
            probe.connectToServer(sockPath);
            if (probe.waitForConnected(80)) {
                probe.disconnectFromServer();
                return;
            }
        }
        if (stopToken.stop_requested()) {
            return;
        }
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
            if (stopToken.stop_requested()) {
                return;
            }
            const QFileInfo fi(bin);
            if (fi.exists() && fi.isExecutable()) {
                QProcess::startDetached(bin, {});
                return;
            }
        }
    });
}

} // namespace

extern void qml_register_types_LumaCinema();

int main(int argc, char *argv[]) {
    QElapsedTimer startupTimer;
    startupTimer.start();
    luma::StartupLatencyLatch startupLatencyLatch;

#ifdef __GLIBC__
    ::mallopt(M_ARENA_MAX, 4);
    ::mallopt(M_MMAP_THRESHOLD, 256 * 1024);
#endif
#ifdef Q_OS_UNIX
    struct rlimit rl{};
    if (::getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 65536) {
        const rlim_t target = (rl.rlim_max == RLIM_INFINITY) ? static_cast<rlim_t>(65536)
                                                             : std::min<rlim_t>(rl.rlim_max, 65536);
        if (target > rl.rlim_cur) {
            rl.rlim_cur = target;
            ::setrlimit(RLIMIT_NOFILE, &rl);
        }
    }
#endif

    enum class RhiChoice { Vulkan, OpenGL, Software };
    const QString lumaReq = qEnvironmentVariable("LUMA_RHI_BACKEND").trimmed().toLower();
    const QByteArray qsgReq = qgetenv("QSG_RHI_BACKEND").trimmed().toLower();
    const QByteArray qtQuickReq = qgetenv("QT_QUICK_BACKEND").trimmed().toLower();

    RhiChoice rhiChoice = RhiChoice::Vulkan;
    QString rhiReason = QStringLiteral("default Vulkan");
    QString rhiFallbackReason;
    bool explicitVulkan = false;
    VulkanProbeResult vkProbe;

    if (qEnvironmentVariable(luma::SceneGraphErrorFallbackGuard::kRetriedEnvVar).trimmed() == QLatin1String("1")) {
        rhiFallbackReason = qEnvironmentVariable(luma::SceneGraphErrorFallbackGuard::kReasonEnvVar).trimmed();
        if (rhiFallbackReason.isEmpty()) {
            rhiFallbackReason = QStringLiteral("sceneGraphError OpenGL fallback retry");
        }
    }

    auto configureOpenGlSurfaceFormat = []() {
        if (qEnvironmentVariableIntValue("LIBGL_ALWAYS_SOFTWARE") != 1) {
            QSurfaceFormat glFmt = QSurfaceFormat::defaultFormat();
            glFmt.setRenderableType(QSurfaceFormat::OpenGL);
            glFmt.setVersion(4, 5);
            glFmt.setProfile(QSurfaceFormat::CompatibilityProfile);
            QSurfaceFormat::setDefaultFormat(glFmt);
        }
    };

    if (lumaReq == QStringLiteral("software")
        || qsgReq == "software"
        || qtQuickReq == "software") {
        if (qEnvironmentVariableIntValue("LUMA_FORCE_QT_SOFTWARE") == 1) {
            rhiChoice = RhiChoice::Software;
            rhiReason = QStringLiteral("explicit LUMA_FORCE_QT_SOFTWARE=1");
        } else {
            rhiChoice = RhiChoice::OpenGL;
            rhiReason = QStringLiteral("software OpenGL (llvmpipe) compatible with VideoViewportItem");
            qputenv("LIBGL_ALWAYS_SOFTWARE", "1");
            qunsetenv("QT_QUICK_BACKEND");
        }
    } else if (lumaReq == QStringLiteral("opengl") || lumaReq == QStringLiteral("gl")
               || qsgReq == "opengl" || qsgReq == "gl") {
        rhiChoice = RhiChoice::OpenGL;
        rhiReason = rhiFallbackReason.isEmpty()
                        ? QStringLiteral("requested OpenGL fallback")
                        : rhiFallbackReason;
        if (qtQuickReq == "software") {
            qunsetenv("QT_QUICK_BACKEND");
            qputenv("LIBGL_ALWAYS_SOFTWARE", "1");
        }
    } else {
        explicitVulkan = (lumaReq == QStringLiteral("vulkan") || qsgReq == "vulkan");
        vkProbe = probeVulkanDevices();
        const bool canUseVulkan = explicitVulkan ? vkProbe.anyPhysicalDevice : vkProbe.hardwareExternalMem;
        if (!canUseVulkan) {
            rhiChoice = RhiChoice::OpenGL;
            rhiReason = vkProbe.anyPhysicalDevice
                            ? QStringLiteral("auto-fallback (no hardware Vulkan GPU with VK_KHR_external_memory_fd)")
                            : QStringLiteral("auto-fallback (no Vulkan physical devices found)");
            rhiFallbackReason = rhiReason;
            qWarning().noquote()
                << "[LumaCinema] Vulkan RHI unavailable (" << rhiReason
                << "); falling back cleanly to OpenGL RHI backend.";
        }
    }

    if (rhiChoice == RhiChoice::Software) {
        qunsetenv("QSG_RHI_BACKEND");
        qputenv("QT_QUICK_BACKEND", "software");
    } else if (rhiChoice == RhiChoice::OpenGL) {
        qputenv("QSG_RHI_BACKEND", "opengl");
        configureOpenGlSurfaceFormat();
    }

    QGuiApplication app(argc, argv);
    const int pixmapCacheLimitKiB = luma::DesktopBridge::configurePixmapCacheLimit(app.devicePixelRatio());
    qInfo().noquote() << "[LumaCinema] Bounded QPixmapCache limit:" << pixmapCacheLimitKiB << "KiB (DPR=" << app.devicePixelRatio() << ")";
    std::shared_ptr<luma::NativeVulkanContext> nativeVulkanContext;
#ifdef Q_OS_UNIX
    UnixSignalGuard unixSignalGuard(app);
#endif
    if (rhiChoice == RhiChoice::Vulkan) {
        // Validate real WSI surface presentation (VK_KHR_swapchain, surface support,
        // formats, present modes, capabilities) before locking QSGRendererInterface::Vulkan.
        // Applies to both automatic and explicit Vulkan requests; skips on headless/offscreen QPA.
        const luma::VulkanWsiEvaluation wsiEval = luma::probeVulkanWsi(app.platformName(), explicitVulkan);
        if (!wsiEval.usable) {
            rhiChoice = RhiChoice::OpenGL;
            rhiReason = wsiEval.reason;
            rhiFallbackReason = wsiEval.reason;
            qputenv("QSG_RHI_BACKEND", "opengl");
            configureOpenGlSurfaceFormat();
            qWarning().noquote()
                << "[LumaCinema] Vulkan WSI validation rejected (" << rhiReason
                << "); falling back cleanly to OpenGL RHI backend.";
        } else {
            vkProbe.candidateInteropExtensions = wsiEval.candidateInteropExtensions;
            vkProbe.hardwareExternalMem = vkProbe.hardwareExternalMem || wsiEval.hardwareExternalMem;
        }
    }
    if (rhiChoice == RhiChoice::Vulkan) {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
    } else if (rhiChoice == RhiChoice::OpenGL) {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    } else {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    }
    QQuickWindow::setTextRenderType(QQuickWindow::NativeTextRendering);

    app.setApplicationName(QStringLiteral("LumaCinema"));
    app.setOrganizationName(QStringLiteral("LumaCinema"));
    app.setDesktopFileName(qEnvironmentVariable("FLATPAK_ID", QStringLiteral("io.lumacinema.LumaCinema")));
    app.setApplicationVersion(QStringLiteral(LUMA_APP_VERSION));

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

    std::setlocale(LC_NUMERIC, "C");
    QQuickStyle::setStyle(QStringLiteral("Basic"));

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
                                          QStringLiteral("Self-test profile: probe-only | video | hdr | audio"),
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
    const bool nativeVideoRequested = parser.isSet(nativeVideoOpt) || qEnvironmentVariableIntValue("LUMA_NATIVE_VIDEO_ENGINE") == 1;
#if LUMA_HAS_NATIVE_PLACEBO
    if (nativeVideoRequested && rhiChoice == RhiChoice::Vulkan) nativeVulkanContext = std::make_shared<luma::NativeVulkanContext>();
#endif

    const bool selfTestMode = parser.isSet(selfTestOpt);
    const QString dumpJsonPath = parser.value(dumpPipelineJsonOpt);
    const int selfTestDurationMs = std::clamp(parser.value(selfTestDurationOpt).toInt(), 200, 30000);
    QString selfTestProfile = parser.value(selfTestProfileOpt).trimmed().toLower();
    const bool selfTestUnmute = parser.isSet(unmuteOpt);

    const bool verifyEnabled = !selfTestMode
                               && (parser.isSet(enableVerifyOpt)
                                   || qEnvironmentVariableIntValue("LUMA_ENABLE_VERIFY") == 1);
    const QStringList posArgs = parser.positionalArguments();
    QStringList normalizedMediaArgs;
    normalizedMediaArgs.reserve(posArgs.size() + 1);
    if (!parser.value(mediaOpt).trimmed().isEmpty()) {
        const QString norm = luma::SingleInstanceGuard::normalizeMediaArg(parser.value(mediaOpt));
        if (!norm.isEmpty()) normalizedMediaArgs << norm;
    }
    for (const QString &raw : posArgs) {
        const QString norm = luma::SingleInstanceGuard::normalizeMediaArg(raw);
        if (!norm.isEmpty() && !normalizedMediaArgs.contains(norm)) normalizedMediaArgs << norm;
    }
    const QString firstMedia = normalizedMediaArgs.isEmpty() ? QString() : normalizedMediaArgs.first();
    const bool launchDirect = parser.isSet(directHdrOpt) && !selfTestMode;

    if (selfTestMode && !firstMedia.isEmpty() && selfTestProfile == QLatin1String("probe-only")
        && !parser.isSet(selfTestProfileOpt)) {
        selfTestProfile = QStringLiteral("video");
    }

    // Single-instance desktop handoff (always bypassed in --self-test, --enable-verify, --new-instance)
    luma::SingleInstanceGuard instanceGuard;
    if (!selfTestMode && !verifyEnabled && !parser.isSet(newInstanceOpt)) {
        if (instanceGuard.tryForwardToPrimary(firstMedia, launchDirect)) {
            return 0;
        }
        instanceGuard.startPrimary();
    }

    // Unified Runtime Environment Capability Probe (zero distro/DE hardcoding!)
    const luma::EnvironmentCapabilities envCaps = luma::CapabilityProbe::probeEnvironment();

    // CRITICAL LIFETIME ORDER (LOG-01): declare `hub` BEFORE `player` so ~MpvPlayerController() flushes cleanly.
    luma::PortalAdapter portalAdapter(&app);
    portalAdapter.seedFromCapabilities(envCaps.portals);

    luma::WaylandNativeBridge waylandBridge(nullptr);
    std::unique_ptr<luma::IDisplayAdapter> fallbackDisplayAdapter;
    if (!waylandBridge.active()) {
        if (envCaps.isX11()) {
            fallbackDisplayAdapter = std::make_unique<luma::X11DisplayAdapter>(&app);
        } else {
            fallbackDisplayAdapter = std::make_unique<luma::HeadlessDisplayAdapter>(60.0, &app);
        }
    }

    luma::VulkanTelemetry vulkan(nullptr);
    vulkan.adoptVulkanInstance(vkProbe.takeInstance());
    luma::PipeWireController pipewire(nullptr);
    pipewire.applyEnvironment(envCaps);

    luma::DisplayColorProbe displayColor(nullptr);
    displayColor.setDisplayAdapter(waylandBridge.active()
                                       ? static_cast<luma::IDisplayAdapter *>(waylandBridge.adapter())
                                       : fallbackDisplayAdapter.get());

    luma::HubClient hub(nullptr);
    luma::MpvPlayerController player(&vulkan, &pipewire, &displayColor);
    player.setHubClient(&hub);
    player.setWaylandBridge(&waylandBridge);
    player.setEnvironmentCapabilities(envCaps);
    player.setNativeVideoVulkanContext(nativeVulkanContext);
    if (nativeVideoRequested) {
        player.setNativeVideoEngineCliOverride(true);
    } else {
        player.setNativeVideoEngineEnabled(false);
    }

    // Single-owner IdleInhibitCoordinator (enforces ADR-001 noDoubleInhibit invariant!)
    luma::IdleInhibitCoordinator idleInhibit(&app);
    waylandBridge.setExternalIdleCoordinatorActive(true);
    idleInhibit.configure(
        envCaps,
        [&waylandBridge](bool active) { return waylandBridge.setIdleInhibit(active); },
        &portalAdapter,
        nullptr);

    luma::TicketAudioPlayer ticketAudio(nullptr);
    luma::MprisService mpris(&player);
    mpris.setIdleInhibitCoordinator(&idleInhibit);

    luma::DesktopBridge desktop(nullptr);
    desktop.setPortalAdapter(&portalAdapter, envCaps.isSandboxed());
    QObject::connect(&hub, &luma::HubClient::thumbStatusChanged,
                     &desktop, &luma::DesktopBridge::refreshCachedFileRevisions);
    QObject::connect(&hub, &luma::HubClient::libraryChanged,
                     &desktop, &luma::DesktopBridge::refreshCachedFileRevisions);

    luma::VerificationServer verifyServer(&player, verifyEnabled, parser.value(verifySockOpt));
    luma::AppFonts appFontsSingleton(appFonts);

    QObject::connect(&player, &luma::MpvPlayerController::progressSnapshot,
                     &hub, [&hub, selfTestMode](const QString &path, const QString &title, double pos, double dur, int sourceId) {
                         if (!selfTestMode) hub.saveProgress(path, title, pos, dur, sourceId);
                     });
    QObject::connect(&player, &luma::MpvPlayerController::playbackFinished,
                     &hub, [&hub, &player, selfTestMode](const QString &path, double pos, double dur, int sourceId) {
                         if (!selfTestMode) hub.saveProgress(path, player.mediaTitle(), pos, dur, sourceId, true);
                     });
    auto stopTicketAudioOnMoviePlay = [&player, &ticketAudio]() {
        if (player.hasMedia() && !player.paused() && ticketAudio.playing()) {
            ticketAudio.stop();
        }
    };
    QObject::connect(&player, &luma::MpvPlayerController::mediaStateChanged,
                     &ticketAudio, stopTicketAudioOnMoviePlay);
    QObject::connect(&player, &luma::MpvPlayerController::playbackStateChanged,
                     &ticketAudio, stopTicketAudioOnMoviePlay);

    // Owned in main() after QGuiApplication so it is always stopped and joined before Qt teardown.
    std::jthread hubAutoStartThread;

    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [&player, &hub, &ticketAudio, &vulkan, &hubAutoStartThread, selfTestMode]() {
        hubAutoStartThread.request_stop();
        vulkan.shutdownWorker();
        ticketAudio.stop();
        player.stop(); // Release the stream lease while the hub event loop is alive.
        if (!selfTestMode) {
            hub.flushPending(800);
        }
    });

    QQmlApplicationEngine engine;
    int qmlErrorCount = 0;
    QObject::connect(&engine, &QQmlApplicationEngine::warnings, &app, [&qmlErrorCount](const QList<QQmlError> &warns) {
        qmlErrorCount += static_cast<int>(warns.size());
    });

    auto *roundedProvider = new luma::RoundedImageProvider();
    auto syncArtworkColorSpace = [&displayColor, &player, roundedProvider, &desktop]() {
        const bool unmanagedP3 = !displayColor.compositorManagesColor()
                                 && (player.effectiveTargetPrimaries().contains(QStringLiteral("p3"), Qt::CaseInsensitive));
        desktop.setArtworkColorTarget(unmanagedP3);
        roundedProvider->setTargetDisplayP3(unmanagedP3);
    };
    syncArtworkColorSpace();
    QObject::connect(&displayColor, &luma::DisplayColorProbe::profileChanged, &app, syncArtworkColorSpace);
    QObject::connect(&player, &luma::MpvPlayerController::colorManagementChanged, &app, syncArtworkColorSpace);
    engine.addImageProvider(QStringLiteral("rounded"), roundedProvider);

    appFontsSingleton.setQmlInstance(&appFontsSingleton);
    displayColor.setQmlInstance(&displayColor);
    player.setQmlInstance(&player);
    vulkan.setQmlInstance(&vulkan);
    pipewire.setQmlInstance(&pipewire);
    hub.setQmlInstance(&hub);
    ticketAudio.setQmlInstance(&ticketAudio);
    desktop.setQmlInstance(&desktop);
    waylandBridge.setQmlInstance(&waylandBridge);
    verifyServer.setQmlInstance(&verifyServer);

    QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed,
                     &app, [selfTestMode]() { QCoreApplication::exit(selfTestMode ? 2 : -1); }, Qt::QueuedConnection);

    qml_register_types_LumaCinema();
    engine.loadFromModule(QStringLiteral("LumaCinema"), QStringLiteral("Main"));

    QQuickWindow *mainWindow = nullptr;
    if (!engine.rootObjects().isEmpty()) {
        if (auto *win = qobject_cast<QQuickWindow *>(engine.rootObjects().first())) {
            mainWindow = win;
            if (rhiChoice == RhiChoice::Vulkan) {
                QQuickGraphicsConfiguration gfxCfg = win->graphicsConfiguration();
                QByteArrayList exts = gfxCfg.deviceExtensions();
                for (const QByteArray &ext : vkProbe.candidateInteropExtensions) {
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
                    rhiChoice = RhiChoice::OpenGL;
                    rhiReason = QStringLiteral("NativeVulkanContext::prepareForWindow failed: %1").arg(nativeErr);
                    rhiFallbackReason = rhiReason;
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
#endif
                if (rhiChoice == RhiChoice::Vulkan) {
                    qInfo().noquote() << "[LumaCinema] Qt Quick RHI backend: Vulkan; device extensions:"
                                      << exts.join(", ");
                } else {
                    qInfo().noquote() << "[LumaCinema] Qt Quick RHI backend: OpenGL (" << rhiReason << ")";
                }
            } else if (rhiChoice == RhiChoice::OpenGL) {
                qInfo().noquote() << "[LumaCinema] Qt Quick RHI backend: OpenGL (" << rhiReason << ")";
            } else {
                qInfo().noquote() << "[LumaCinema] Qt Quick RHI backend: Software (" << rhiReason << ")";
            }

            displayColor.attachWindow(win);
            player.setNativeVideoWindow(win);
            waylandBridge.attachWindow(win);
            if (fallbackDisplayAdapter) {
                fallbackDisplayAdapter->attachWindow(win);
            }
            idleInhibit.setWindow(win);
            verifyServer.setWindow(win);
            mpris.setWindow(win);

            if (rhiChoice == RhiChoice::Vulkan) {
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
            }

            // In --self-test with video/hdr/audio media, mount PlayerView BEFORE the first show()
            // so slow headless Wayland compositors (kwin_wayland --virtual / mutter) enter the
            // player route on frame 1 while deferring libmpv initialization until videoEngine.openMedia()
            // runs after app.exec() starts.
            if (selfTestMode && selfTestProfile != QLatin1String("probe-only") && !firstMedia.isEmpty()) {
                win->setProperty("currentRoute", QStringLiteral("player"));
            }

            // Guard late Vulkan swapchain / scene graph creation failures with a single-retry OpenGL fallback.
            auto sgErrorRetryTriggered = std::make_shared<bool>(false);
            QObject::connect(win, &QQuickWindow::sceneGraphError, &app,
                             [&rhiChoice, &rhiFallbackReason, &instanceGuard, &app, win, selfTestMode,
                              sgErrorRetryTriggered](QQuickWindow::SceneGraphError error, const QString &message) {
                                 const QString errReason = QStringLiteral("sceneGraphError(%1): %2")
                                                               .arg(static_cast<int>(error))
                                                               .arg(message.trimmed());
                                 rhiFallbackReason = errReason;
                                 qWarning().noquote() << "[LumaCinema] Qt Quick sceneGraphError:" << errReason;
                                 const QString envRetried =
                                     qEnvironmentVariable(luma::SceneGraphErrorFallbackGuard::kRetriedEnvVar);
                                 if (!luma::SceneGraphErrorFallbackGuard::shouldRetryWithOpenGl(
                                         rhiChoice == RhiChoice::Vulkan, *sgErrorRetryTriggered, envRetried)) {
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
                                     luma::SceneGraphErrorFallbackGuard::buildRetryEnvironment(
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

            // Latch cold-start latency once on the first presented window frame swap so
            // repeated diagnostics queries report initial presentation latency rather than uptime.
            QObject::connect(win, &QQuickWindow::frameSwapped, &app,
                             [&startupLatencyLatch, &startupTimer]() {
                                 startupLatencyLatch.latchOnce(startupTimer.elapsed());
                             },
                             Qt::DirectConnection);

            // LNX-19: Main.qml starts with visible: false so QQuickWindow::setGraphicsConfiguration()
            // and all window bridges are installed strictly BEFORE the first show() call.
            win->show();
            if (!selfTestMode) {
                hubAutoStartThread = maybeAutoStartHub(hub.socketPath());
            }
        }
    }

    if (selfTestMode && !mainWindow) {
        return 2;
    }

    // Build shared ADR-001 pipeline report lambda for both VerificationServer & --self-test
    int64_t firstFrameMs = -1;
    QObject::connect(&player, &luma::MpvPlayerController::firstFrameRendered, &app, [&firstFrameMs, &startupTimer]() {
        if (firstFrameMs < 0) firstFrameMs = startupTimer.elapsed();
    });
    auto buildFullReport = [&]() -> luma::PipelineDiagnosticReport {
        vulkan.ensureInitialized();
        vulkan.waitForPendingProbes();
        const QJsonObject desktopObj = mpris.toDesktopJson(&portalAdapter, -1);
        auto rep = player.collectDiagnosticsReport(
            desktopObj,
            startupLatencyLatch.valueOr(startupTimer.elapsed()),
            firstFrameMs,
            qmlErrorCount);
        if (rhiChoice == RhiChoice::Vulkan) {
            rep.system.gpu.rhiBackend = QStringLiteral("vulkan");
        } else if (rhiChoice == RhiChoice::OpenGL) {
            rep.system.gpu.rhiBackend = QStringLiteral("opengl");
        } else {
            rep.system.gpu.rhiBackend = QStringLiteral("software");
        }
        rep.system.gpu.rhiFallbackReason = rhiFallbackReason;
        return rep;
    };

    verifyServer.setPipelineReportProvider([&buildFullReport]() {
        return luma::PipelineDiagnostics::serialize(buildFullReport());
    });

    auto syncWaylandPlaybackHints = [&player, &waylandBridge]() {
        const bool activeVideo = player.hasMedia() && !player.paused() && !player.isAudioOnly() && !player.directHdrActive();
        waylandBridge.setVideoPlaybackActive(activeVideo);
    };
    QObject::connect(&player, &luma::MpvPlayerController::playbackStateChanged, &waylandBridge, syncWaylandPlaybackHints);
    QObject::connect(&player, &luma::MpvPlayerController::mediaStateChanged, &waylandBridge, syncWaylandPlaybackHints);
    QObject::connect(&player, &luma::MpvPlayerController::backendChanged, &waylandBridge, syncWaylandPlaybackHints);

    // =========================================================================
    // NON-INTERACTIVE HEADLESS / HIL SELF-TEST MODE (ADR-001 --self-test)
    // =========================================================================
    if (selfTestMode) {
        if (!selfTestUnmute) {
            player.setMuted(true);
            player.setVolume(0.0);
        }

        auto finalized = std::make_shared<bool>(false);
        auto deferredForAudio = std::make_shared<bool>(false);
        auto deferredForFirstFrame = std::make_shared<bool>(false);
        auto finishSelfTestFn = std::make_shared<std::function<void(int)>>();
        *finishSelfTestFn = [&, finalized, deferredForAudio, deferredForFirstFrame, finishSelfTestFn](int forcedExitCode) {
            if (*finalized) return;
            const bool requiresVideoFrame =
                (selfTestProfile == QLatin1String("video") || selfTestProfile == QLatin1String("hdr"))
                && !firstMedia.isEmpty();
            if (forcedExitCode < 0 && requiresVideoFrame && player.lastError().isEmpty()
                && player.decodedFrameCount() == 0 && !*deferredForFirstFrame) {
                *deferredForFirstFrame = true;
                auto resumed = std::make_shared<bool>(false);
                auto conn = std::make_shared<QMetaObject::Connection>();
                auto resume = [finishSelfTestFn, forcedExitCode, conn, resumed]() {
                    if (*resumed) return;
                    *resumed = true;
                    QObject::disconnect(*conn);
                    (*finishSelfTestFn)(forcedExitCode);
                };
                *conn = QObject::connect(
                    &player,
                    &luma::MpvPlayerController::firstFrameRendered,
                    &app,
                    resume);
                QTimer::singleShot(3000, &app, resume);
                return;
            }
            if (forcedExitCode != 3 && !pipewire.audioProbeReady() && !*deferredForAudio) {
                *deferredForAudio = true;
                auto conn = std::make_shared<QMetaObject::Connection>();
                *conn = QObject::connect(
                    &pipewire,
                    &luma::PipeWireController::capabilitiesProbed,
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

            const auto rep = buildFullReport();
            const auto evaluated = luma::PipelineDiagnostics::evaluateInvariants(rep);
            QString writeErr;
            if (!dumpJsonPath.isEmpty()) {
                luma::PipelineDiagnostics::writeJsonToFileOrStdout(rep, dumpJsonPath, &writeErr);
                if (!writeErr.isEmpty()) {
                    qWarning().noquote() << "[LumaCinema self-test] JSON write error:" << writeErr;
                }
            }

            int exitCode = forcedExitCode;
            if (exitCode < 0) {
                bool ok = evaluated.allPassed();
                if (!player.lastError().isEmpty()) ok = false;
                if ((selfTestProfile == QLatin1String("video") || selfTestProfile == QLatin1String("hdr"))
                    && rep.video.decodedFrames == 0) {
                    ok = false;
                }
                if (selfTestProfile == QLatin1String("hdr") && rep.video.hdrFormat.trimmed().isEmpty()) {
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

        // Safety watchdog timeout -> exit 3
        QTimer::singleShot(selfTestDurationMs + 15000, &app, [finishSelfTest]() {
            finishSelfTest(3);
        });

        QObject::connect(&player, &luma::MpvPlayerController::errorOccurred, &app, [finishSelfTest](const QString &msg) {
            if (!msg.isEmpty()) {
                // Corrupt stream or unplayable file: emit diagnostics JSON and exit cleanly with code 1!
                QTimer::singleShot(100, [finishSelfTest]() { finishSelfTest(1); });
            }
        });

        if (selfTestProfile == QLatin1String("probe-only") || firstMedia.isEmpty()) {
            QTimer::singleShot(std::min(selfTestDurationMs, 400), &app, [finishSelfTest]() {
                finishSelfTest(-1);
            });
        } else {
            if (mainWindow) {
                mainWindow->setProperty("currentRoute", QStringLiteral("player"));
            }
            // Keep headless compositors pumping frames until at least 1 video frame renders
            auto *pumpTimer = new QTimer(&app);
            pumpTimer->setInterval(120);
            QObject::connect(pumpTimer, &QTimer::timeout, &app, [mainWindow, &player]() {
                if (mainWindow && player.hasMedia() && !player.isAudioOnly()) {
                    if (auto *vp = mainWindow->findChild<luma::VideoViewportItem *>()) {
                        if (vp->isVisible()) {
                            vp->update();
                        }
                    }
                    mainWindow->requestUpdate();
                }
            });
            pumpTimer->start();

            QTimer::singleShot(100, &player, [&player, firstMedia]() {
                luma::MediaOpenRequest request;
                request.targetUri = firstMedia;
                request.muted = player.muted();
                luma::IVideoEngine &videoEngine = player;
                videoEngine.openMedia(request);
            });
            QTimer::singleShot(selfTestDurationMs + 600, &app, [finishSelfTest]() {
                finishSelfTest(-1);
            });
        }

        return app.exec();
    }

    QObject::connect(&instanceGuard, &luma::SingleInstanceGuard::activationRequested,
                     &player, [&player, mainWindow](const QString &media, bool directHdr) {
                         if (mainWindow) {
                             if (mainWindow->visibility() == QWindow::Minimized) {
                                 mainWindow->showNormal();
                             }
                             mainWindow->raise();
                             mainWindow->requestActivate();
                         }
                         if (!media.isEmpty()) {
                             if (mainWindow) {
                                 mainWindow->setProperty("currentRoute", QStringLiteral("player"));
                             }
                             if (directHdr) {
                                 player.loadMediaDirectHdr(media);
                             } else {
                                 player.loadMedia(media);
                             }
                         }
                     });

    QTimer::singleShot(120, &hub, &luma::HubClient::ping);

    if (!normalizedMediaArgs.isEmpty()) {
        QTimer::singleShot(150, &player, [&player, mainWindow, normalizedMediaArgs, firstMedia, launchDirect]() {
            if (mainWindow) {
                mainWindow->setProperty("currentRoute", QStringLiteral("player"));
            }
            if (normalizedMediaArgs.size() > 1) {
                QStringList titles;
                titles.reserve(normalizedMediaArgs.size());
                for (const QString &p : normalizedMediaArgs) {
                    titles << QFileInfo(p).completeBaseName();
                }
                player.setQueue(normalizedMediaArgs, titles, 0);
            }
            if (launchDirect) {
                player.loadMediaDirectHdr(firstMedia);
            } else {
                player.loadMedia(firstMedia);
            }
        });
    }

    return app.exec();
}
