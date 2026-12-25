#include "audio/PipeWireController.hpp"
#include "audio/TicketAudioPlayer.hpp"
#include "backend/MpvPlayerController.hpp"
#include "backend/MpvVideoItem.hpp"
#include "ui/RhineArchiveItem.hpp"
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
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QSurfaceFormat>
#include <QTimer>
#include <QVariantMap>
#include <clocale>

#ifdef Q_OS_UNIX
#include <sys/resource.h>
#endif

namespace {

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

int main(int argc, char *argv[]) {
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
    // Embedded libmpv QQuickFramebufferObject requires OpenGL QRhi backend.
    // Force Desktop OpenGL (not OpenGL ES 3.2!) so libmpv unlocks compute shaders
    // (ArtCNN / CuNNy / hdr-compute-peak) and full desktop GLSL for user shaders.
    qputenv("QSG_RHI_BACKEND", "opengl");
    QSurfaceFormat glFmt = QSurfaceFormat::defaultFormat();
    glFmt.setRenderableType(QSurfaceFormat::OpenGL);
    glFmt.setVersion(4, 5);
    glFmt.setProfile(QSurfaceFormat::CompatibilityProfile);
    QSurfaceFormat::setDefaultFormat(glFmt);

    QGuiApplication app(argc, argv);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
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

    qmlRegisterType<luma::MpvVideoItem>("LumaCinema", 1, 0, "MpvVideoItem");
    qmlRegisterType<luma::RhineArchiveItem>("LumaCinema", 1, 0, "RhineArchiveItem");

    // CRITICAL LIFETIME ORDER (LOG-01): declare `hub` BEFORE `player` so when main() exits,
    // `~MpvPlayerController()` runs while `hub` is STILL alive to receive flushProgress()!
    luma::VulkanTelemetry vulkan;
    luma::PipeWireController pipewire;
    luma::DisplayColorProbe displayColor;
    luma::HubClient hub;
    luma::MpvPlayerController player(&vulkan, &pipewire, &displayColor);
    luma::TicketAudioPlayer ticketAudio;
    luma::MprisService mpris(&player);
    luma::DesktopBridge desktop;
    luma::WaylandNativeBridge waylandBridge;
    luma::VerificationServer verifyServer(&player, verifyEnabled, parser.value(verifySockOpt));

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
        hub.flushPending(350);
    });

    QQmlApplicationEngine engine;
    auto *roundedProvider = new luma::RoundedImageProvider();
    auto syncArtworkColorSpace = [&displayColor, &player, roundedProvider]() {
        // Use Display P3 artwork conversion ONLY on unmanaged wide-gamut displays (never double-profile under Wayland ICC!)
        const bool unmanagedP3 = !displayColor.compositorManagesColor()
                                 && (player.effectiveTargetPrimaries().contains(QStringLiteral("p3"), Qt::CaseInsensitive));
        roundedProvider->setTargetDisplayP3(unmanagedP3);
    };
    syncArtworkColorSpace();
    QObject::connect(&displayColor, &luma::DisplayColorProbe::profileChanged, &app, syncArtworkColorSpace);
    QObject::connect(&player, &luma::MpvPlayerController::colorManagementChanged, &app, syncArtworkColorSpace);
    engine.addImageProvider(QStringLiteral("rounded"), roundedProvider);
    engine.rootContext()->setContextProperty(QStringLiteral("appFonts"), appFonts);
    engine.rootContext()->setContextProperty(QStringLiteral("displayColor"), &displayColor);
    engine.rootContext()->setContextProperty(QStringLiteral("player"), &player);
    engine.rootContext()->setContextProperty(QStringLiteral("vulkan"), &vulkan);
    engine.rootContext()->setContextProperty(QStringLiteral("pipewire"), &pipewire);
    engine.rootContext()->setContextProperty(QStringLiteral("hub"), &hub);
    engine.rootContext()->setContextProperty(QStringLiteral("ticketAudio"), &ticketAudio);
    engine.rootContext()->setContextProperty(QStringLiteral("desktop"), &desktop);
    engine.rootContext()->setContextProperty(QStringLiteral("waylandBridge"), &waylandBridge);
    engine.rootContext()->setContextProperty(QStringLiteral("verifyServer"), &verifyServer);

    QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed,
                     &app, []() { QCoreApplication::exit(-1); }, Qt::QueuedConnection);

    engine.loadFromModule(QStringLiteral("LumaCinema"), QStringLiteral("Main"));

    QQuickWindow *mainWindow = nullptr;
    if (!engine.rootObjects().isEmpty()) {
        if (auto *win = qobject_cast<QQuickWindow *>(engine.rootObjects().first())) {
            mainWindow = win;
            displayColor.attachWindow(win);
            waylandBridge.attachWindow(win);
            verifyServer.setWindow(win);
            mpris.setWindow(win);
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
