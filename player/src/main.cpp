#include "audio/PipeWireController.hpp"
#include "audio/TicketAudioPlayer.hpp"
#include "backend/MpvPlayerController.hpp"
#include "backend/MpvVideoItem.hpp"
#include "ui/RhineArchiveItem.hpp"
#include "core/AppFonts.hpp"
#include "core/DesktopBridge.hpp"
#include "core/DisplayColorProbe.hpp"
#include "core/RoundedImageProvider.hpp"
#include "core/SingleInstanceGuard.hpp"
#include "core/WaylandNativeBridge.hpp"
#include "gpu/VulkanTelemetry.hpp"
#include "ipc/HubClient.hpp"
#include "ipc/MprisService.hpp"
#include "verify/VerificationServer.hpp"

#include <QCommandLineParser>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QLocalSocket>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <qqml.h>
#include <QQmlContext>
#include <QQuickGraphicsConfiguration>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QSurfaceFormat>
#include <QTimer>
#include <QVariantMap>
#include <clocale>
#include <cstring>
#include <memory>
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
};

VulkanProbeResult probeVulkanDevices() {
    VulkanProbeResult out;
    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "LumaCinema";
    appInfo.apiVersion = VK_API_VERSION_1_1;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &appInfo;

    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&ci, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        return out;
    }

    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(instance, &count, nullptr) == VK_SUCCESS && count > 0) {
        std::vector<VkPhysicalDevice> devs(count);
        if (vkEnumeratePhysicalDevices(instance, &count, devs.data()) == VK_SUCCESS && count > 0) {
            out.anyPhysicalDevice = true;
            for (uint32_t i = 0; i < count; ++i) {
                VkPhysicalDeviceProperties props{};
                vkGetPhysicalDeviceProperties(devs[i], &props);
                if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
                    continue;
                }
                uint32_t extCount = 0;
                if (vkEnumerateDeviceExtensionProperties(devs[i], nullptr, &extCount, nullptr) != VK_SUCCESS
                    || extCount == 0) {
                    continue;
                }
                std::vector<VkExtensionProperties> exts(extCount);
                if (vkEnumerateDeviceExtensionProperties(devs[i], nullptr, &extCount, exts.data()) != VK_SUCCESS) {
                    continue;
                }
                for (const auto &ext : exts) {
                    if (std::strcmp(ext.extensionName, "VK_KHR_external_memory_fd") == 0) {
                        out.hardwareExternalMem = true;
                        break;
                    }
                }
                if (out.hardwareExternalMem) break;
            }
        }
    }

    vkDestroyInstance(instance, nullptr);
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

QString pickInstalledFont(const QStringList &candidates, const QString &fallback) {
    const QStringList available = QFontDatabase::families();
    for (const QString &c : candidates) {
        if (available.contains(c, Qt::CaseInsensitive)) {
            return c;
        }
    }
    return fallback;
}

void maybeAutoStartHub(const QString &hubSockPath) {
    if (qEnvironmentVariableIntValue("LUMA_NO_AUTOSPAWN_HUB") == 1) {
        return;
    }
    // Check if luma-hub is already listening before trying to spawn
    if (QFileInfo::exists(hubSockPath)) {
        QLocalSocket probe;
        probe.connectToServer(hubSockPath);
        if (probe.waitForConnected(80)) {
            probe.disconnectFromServer();
            return;
        }
    }
    const QString appDir = QCoreApplication::applicationDirPath();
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
        const QFileInfo fi(bin);
        if (fi.exists() && fi.isExecutable()) {
            QProcess::startDetached(bin, {});
            return;
        }
    }
}

} // namespace

extern void qml_register_types_LumaCinema();
int main(int argc, char *argv[]) {
#ifdef __GLIBC__
    // Bound glibc's per-thread arena cache and dynamic mmap threshold. libmpv creates
    // short-lived decode/filter threads whose freed buffers otherwise leave dozens of
    // 64 MiB arenas resident (observed ~1 GB RSS growth over 60 load/seek cycles).
    ::mallopt(M_ARENA_MAX, 4);
    ::mallopt(M_MMAP_THRESHOLD, 256 * 1024);
#endif
#ifdef Q_OS_UNIX
    // Raise soft RLIMIT_NOFILE from legacy 1024 -> min(hard, 65536) to prevent Vulkan/ORT/large-library FD exhaustion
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
    // Embedded video uses QQuickRhiItem with a real Vulkan QRhi backend by default when a usable
    // Vulkan GPU is present; otherwise automatically falls back to Desktop OpenGL instead of aborting.
    // Explicit overrides:
    //   LUMA_RHI_BACKEND / QSG_RHI_BACKEND / QT_QUICK_BACKEND = software -> Qt Quick Software backend
    //   LUMA_RHI_BACKEND / QSG_RHI_BACKEND = opengl|gl                  -> Desktop OpenGL 4.5 fallback
    //   LUMA_RHI_BACKEND / QSG_RHI_BACKEND = vulkan                     -> Vulkan (still falls back if 0 devices)
    enum class RhiChoice { Vulkan, OpenGL, Software };
    const QString lumaReq = qEnvironmentVariable("LUMA_RHI_BACKEND").trimmed().toLower();
    const QByteArray qsgReq = qgetenv("QSG_RHI_BACKEND").trimmed().toLower();
    const QByteArray qtQuickReq = qgetenv("QT_QUICK_BACKEND").trimmed().toLower();

    RhiChoice rhiChoice = RhiChoice::Vulkan;
    QString rhiReason = QStringLiteral("default Vulkan");

    if (lumaReq == QStringLiteral("software")
        || qsgReq == "software"
        || qtQuickReq == "software") {
        // LNX-05: Qt's software scenegraph adaptation disables QQuickRhiItem (causing video
        // playback to stall permanently at pos=0). Unless explicitly overridden with
        // LUMA_FORCE_QT_SOFTWARE=1, route software requests cleanly to Mesa llvmpipe OpenGL RHI
        // so both GPU-less machines AND MpvVideoItem video rendering work 100%!
        if (qEnvironmentVariableIntValue("LUMA_FORCE_QT_SOFTWARE") == 1) {
            rhiChoice = RhiChoice::Software;
            rhiReason = QStringLiteral("explicit LUMA_FORCE_QT_SOFTWARE=1");
        } else {
            rhiChoice = RhiChoice::OpenGL;
            rhiReason = QStringLiteral("software OpenGL (llvmpipe) compatible with QQuickRhiItem");
            qputenv("LIBGL_ALWAYS_SOFTWARE", "1");
            qunsetenv("QT_QUICK_BACKEND");
            qWarning().noquote()
                << "[LumaCinema] Software backend requested; routing to Mesa llvmpipe OpenGL RHI so QQuickRhiItem video playback remains functional.";
        }
    } else if (lumaReq == QStringLiteral("opengl") || lumaReq == QStringLiteral("gl")
               || qsgReq == "opengl" || qsgReq == "gl") {
        rhiChoice = RhiChoice::OpenGL;
        rhiReason = QStringLiteral("requested OpenGL fallback");
        if (qtQuickReq == "software") {
            qunsetenv("QT_QUICK_BACKEND");
            qputenv("LIBGL_ALWAYS_SOFTWARE", "1");
        }
    } else {
        const bool explicitVulkan = (lumaReq == QStringLiteral("vulkan") || qsgReq == "vulkan");
        const VulkanProbeResult vkProbe = probeVulkanDevices();
        const bool canUseVulkan = explicitVulkan ? vkProbe.anyPhysicalDevice : vkProbe.hardwareExternalMem;
        if (!canUseVulkan) {
            rhiChoice = RhiChoice::OpenGL;
            rhiReason = vkProbe.anyPhysicalDevice
                            ? QStringLiteral("auto-fallback (no hardware Vulkan GPU with VK_KHR_external_memory_fd)")
                            : QStringLiteral("auto-fallback (no Vulkan physical devices found)");
            qWarning().noquote()
                << "[LumaCinema] Vulkan RHI unavailable (" << rhiReason
                << "); falling back cleanly to OpenGL RHI backend.";
        }
    }

    if (rhiChoice == RhiChoice::Software) {
        qunsetenv("QSG_RHI_BACKEND");
        qputenv("QT_QUICK_BACKEND", "software");
    } else if (rhiChoice == RhiChoice::OpenGL) {
        // Desktop OpenGL (not OpenGL ES 3.2) so libmpv unlocks compute shaders and full GLSL.
        qputenv("QSG_RHI_BACKEND", "opengl");
        QSurfaceFormat glFmt = QSurfaceFormat::defaultFormat();
        glFmt.setRenderableType(QSurfaceFormat::OpenGL);
        glFmt.setVersion(4, 5);
        glFmt.setProfile(QSurfaceFormat::CompatibilityProfile);
        QSurfaceFormat::setDefaultFormat(glFmt);
    }

    QGuiApplication app(argc, argv);
#ifdef Q_OS_UNIX
    UnixSignalGuard unixSignalGuard(app);
#endif
    if (rhiChoice == RhiChoice::Vulkan) {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
    } else if (rhiChoice == RhiChoice::OpenGL) {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    } else {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    }
    // Use crisp FreeType native glyph rendering (same as KDE Plasma 6): sharper CJK UI text
    // AND eliminates Qt Quick's massive 40-120 MB CJK DistanceField SDF glyph atlas bloat!
    QQuickWindow::setTextRenderType(QQuickWindow::NativeTextRendering);

    app.setApplicationName(QStringLiteral("LumaCinema"));
    app.setOrganizationName(QStringLiteral("LumaCinema"));
    app.setDesktopFileName(QStringLiteral("io.lumacinema.LumaCinema"));
    app.setApplicationVersion(QStringLiteral(LUMA_APP_VERSION));

    // Probe real modern sans-serif and monospace fonts so CJK Linux NEVER falls back to NSimSun (新宋体)!
    const QString sansFont = pickInstalledFont(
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
    QCommandLineOption newInstanceOpt(QStringLiteral("new-instance"),
                                      QStringLiteral("Launch an independent window instead of forwarding to an existing instance"));
    QCommandLineOption enableVerifyOpt(QStringLiteral("enable-verify"),
                                       QStringLiteral("Enable local Agent Self-Verification IPC server (disabled by default)"));
    QCommandLineOption verifySockOpt(QStringLiteral("verify-sock"),
                                     QStringLiteral("Custom Verification IPC socket path"),
                                     QStringLiteral("path"));
    parser.addOption(directHdrOpt);
    parser.addOption(newInstanceOpt);
    parser.addOption(enableVerifyOpt);
    parser.addOption(verifySockOpt);
    parser.addPositionalArgument(QStringLiteral("media"), QStringLiteral("Optional media file or URL to play immediately"));
    parser.process(app);

    const bool verifyEnabled = parser.isSet(enableVerifyOpt) || qEnvironmentVariableIntValue("LUMA_ENABLE_VERIFY") == 1;
    const QStringList posArgs = parser.positionalArguments();
    QStringList normalizedMediaArgs;
    normalizedMediaArgs.reserve(posArgs.size());
    for (const QString &raw : posArgs) {
        const QString norm = luma::SingleInstanceGuard::normalizeMediaArg(raw);
        if (!norm.isEmpty()) normalizedMediaArgs << norm;
    }
    const QString firstMedia = normalizedMediaArgs.isEmpty() ? QString() : normalizedMediaArgs.first();
    const bool launchDirect = parser.isSet(directHdrOpt);

    // Single-instance desktop handoff: double-clicking a video in Dolphin/Nautilus
    // reuses & raises the existing LumaCinema window instead of spawning duplicate instances.
    // Bypassed automatically in --enable-verify and --new-instance modes.
    luma::SingleInstanceGuard instanceGuard;
    if (!verifyEnabled && !parser.isSet(newInstanceOpt)) {
        if (instanceGuard.tryForwardToPrimary(firstMedia, launchDirect)) {
            return 0;
        }
        instanceGuard.startPrimary();
    }

    // CRITICAL LIFETIME ORDER (LOG-01): declare `hub` BEFORE `player` so when main() exits,
    // `~MpvPlayerController()` runs while `hub` is STILL alive to receive flushProgress()!
    luma::VulkanTelemetry vulkan(nullptr);
    luma::PipeWireController pipewire(nullptr);
    luma::DisplayColorProbe displayColor(nullptr);
    luma::HubClient hub(nullptr);
    luma::MpvPlayerController player(&vulkan, &pipewire, &displayColor);
    luma::TicketAudioPlayer ticketAudio(nullptr);
    luma::MprisService mpris(&player);
    luma::DesktopBridge desktop(nullptr);
    luma::WaylandNativeBridge waylandBridge(nullptr);
    luma::VerificationServer verifyServer(&player, verifyEnabled, parser.value(verifySockOpt));
    luma::AppFonts appFontsSingleton(appFonts);

    // Auto-start luma-hub daemon on demand when launched outside systemd/run.sh (E2E-01)
    maybeAutoStartHub(hub.socketPath());

    QObject::connect(&player, &luma::MpvPlayerController::progressSnapshot,
                     &hub, [&hub](const QString &path, const QString &title, double pos, double dur, int sourceId) {
                         hub.saveProgress(path, title, pos, dur, sourceId);
                     });
    QObject::connect(&player, &luma::MpvPlayerController::playbackFinished,
                     &hub, [&hub, &player](const QString &path, double pos, double dur, int sourceId) {
                         hub.saveProgress(path, player.mediaTitle(), pos, dur, sourceId, true);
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

    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [&player, &hub, &ticketAudio]() {
        ticketAudio.stop();
        player.flushProgress();
        hub.flushPending(800);
    });

    QQmlApplicationEngine engine;
    auto *roundedProvider = new luma::RoundedImageProvider();
    auto syncArtworkColorSpace = [&displayColor, &player, roundedProvider, &desktop]() {
        // Use Display P3 artwork conversion ONLY on unmanaged wide-gamut displays (never double-profile under Wayland ICC!)
        const bool unmanagedP3 = !displayColor.compositorManagesColor()
                                 && (player.effectiveTargetPrimaries().contains(QStringLiteral("p3"), Qt::CaseInsensitive));
        desktop.setArtworkColorTarget(unmanagedP3);
        roundedProvider->setTargetDisplayP3(unmanagedP3);
    };
    syncArtworkColorSpace();
    QObject::connect(&displayColor, &luma::DisplayColorProbe::profileChanged, &app, syncArtworkColorSpace);
    QObject::connect(&player, &luma::MpvPlayerController::colorManagementChanged, &app, syncArtworkColorSpace);
    engine.addImageProvider(QStringLiteral("rounded"), roundedProvider);
    // Statically-typed QML singletons (replaces legacy root-context properties so
    // qmllint resolves every reference and QML has zero unqualified context lookups).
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
                     &app, []() { QCoreApplication::exit(-1); }, Qt::QueuedConnection);

    // Ensure C++ singleton/type registrations from qmltyperegistrations.cpp are live before loadFromModule.
    qml_register_types_LumaCinema();
    engine.loadFromModule(QStringLiteral("LumaCinema"), QStringLiteral("Main"));

    QQuickWindow *mainWindow = nullptr;
    if (!engine.rootObjects().isEmpty()) {
        if (auto *win = qobject_cast<QQuickWindow *>(engine.rootObjects().first())) {
            mainWindow = win;
            if (rhiChoice == RhiChoice::Vulkan) {
                // Enable opaque-fd export on Qt's Vulkan device for the libmpv GL<->Vulkan image.
                QQuickGraphicsConfiguration gfxCfg = win->graphicsConfiguration();
                QByteArrayList exts = gfxCfg.deviceExtensions();
                for (const char *ext : {"VK_KHR_external_memory_fd",
                                        "VK_EXT_external_memory_dma_buf",
                                        "VK_EXT_image_drm_format_modifier"}) {
                    if (!exts.contains(QByteArray(ext))) {
                        exts.append(ext);
                    }
                }
                gfxCfg.setDeviceExtensions(exts);
                win->setGraphicsConfiguration(gfxCfg);
                qInfo().noquote() << "[LumaCinema] Qt Quick RHI backend: Vulkan; device extensions:"
                                  << exts.join(", ");
            } else if (rhiChoice == RhiChoice::OpenGL) {
                qInfo().noquote() << "[LumaCinema] Qt Quick RHI backend: OpenGL (" << rhiReason << ")";
            } else {
                qInfo().noquote() << "[LumaCinema] Qt Quick RHI backend: Software (" << rhiReason << ")";
            }
            displayColor.attachWindow(win);
            waylandBridge.attachWindow(win);
            verifyServer.setWindow(win);
            mpris.setWindow(win);

            // LNX-14: Align VulkanTelemetry & HwDecRouter vendor selection with Qt Quick's actual scene-graph GPU
            if (rhiChoice == RhiChoice::Vulkan) {
                QObject::connect(win, &QQuickWindow::sceneGraphInitialized, win, [win, &vulkan]() {
                    auto *ri = win->rendererInterface();
                    if (!ri) return;
                    auto *physPtr = static_cast<VkPhysicalDevice *>(
                        ri->getResource(win, QSGRendererInterface::PhysicalDeviceResource));
                    if (physPtr && *physPtr != VK_NULL_HANDLE) {
                        VkPhysicalDeviceProperties props{};
                        vkGetPhysicalDeviceProperties(*physPtr, &props);
                        const uint32_t vid = props.vendorID;
                        const uint32_t did = props.deviceID;
                        const QString name = QString::fromUtf8(props.deviceName);
                        QMetaObject::invokeMethod(&vulkan, [&vulkan, vid, did, name]() {
                            vulkan.syncActiveSceneGraphDevice(vid, did, name);
                        }, Qt::QueuedConnection);
                    }
                }, Qt::DirectConnection);
            }

            // LNX-19: Main.qml starts with visible: false so QQuickWindow::setGraphicsConfiguration()
            // and all window bridges are installed strictly BEFORE the first show() call.
            win->show();
        }
    }

    auto syncWaylandPlaybackHints = [&player, &waylandBridge]() {
        const bool activeVideo = player.hasMedia() && !player.paused() && !player.isAudioOnly() && !player.directHdrActive();
        waylandBridge.setVideoPlaybackActive(activeVideo);
    };
    QObject::connect(&player, &luma::MpvPlayerController::playbackStateChanged, &waylandBridge, syncWaylandPlaybackHints);
    QObject::connect(&player, &luma::MpvPlayerController::mediaStateChanged, &waylandBridge, syncWaylandPlaybackHints);
    QObject::connect(&player, &luma::MpvPlayerController::backendChanged, &waylandBridge, syncWaylandPlaybackHints);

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
