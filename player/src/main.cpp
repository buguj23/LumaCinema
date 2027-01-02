#include "app/StartupBootstrap.hpp"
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
#include "display/X11DisplayAdapter.hpp"
#include "gpu/VulkanTelemetry.hpp"
#include "ipc/HubClient.hpp"
#include "platform/CapabilityProbe.hpp"
#include "platform/IdleInhibitCoordinator.hpp"
#include "platform/Mpris2Adapter.hpp"
#include "platform/PortalAdapter.hpp"
#include "verify/VerificationServer.hpp"

#include <QElapsedTimer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QMetaObject>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQmlError>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTimer>

#include <algorithm>
#include <clocale>
#include <memory>
#include <mutex>
#include <thread>

extern void qml_register_types_LumaCinema();

namespace {

luma::MprisPlaybackState snapshotMprisPlaybackState(const luma::MpvPlayerController &player) {
    luma::MprisPlaybackState st;
    st.hasMedia = player.hasMedia();
    st.paused = player.paused();
    st.isLiveStream = player.isLiveStream();
    st.positionSec = player.position();
    st.durationSec = player.duration();
    st.rate = player.speed();
    st.volume = player.volume() / 100.0;

    const QString loop = player.queueLoopMode();
    st.shuffle = (loop == QStringLiteral("shuffle"));
    if (loop == QStringLiteral("one")) st.loopStatus = QStringLiteral("Track");
    else if (loop == QStringLiteral("all")) st.loopStatus = QStringLiteral("Playlist");
    else st.loopStatus = QStringLiteral("None");

    st.canGoNext = player.hasNextInQueue() || player.chapters().size() > 1
                || (loop == QStringLiteral("all") && player.queueCount() > 1)
                || (st.shuffle && player.queueCount() > 1);
    st.canGoPrevious = (player.queueCount() > 1 && player.queueIndex() > 0)
                    || player.chapters().size() > 1;
    st.pathOrUri = player.currentPath();
    st.title = player.mediaTitle();

    const QVariantMap info = player.mediaInfo();
    st.artist = info.value(QStringLiteral("audioArtist")).toString();
    st.album = info.value(QStringLiteral("audioAlbum")).toString();
    st.artUrl = info.value(QStringLiteral("artUrl")).toString();
    return st;
}

void connectMpris2ToPlayer(luma::Mpris2Adapter &mpris,
                           luma::MpvPlayerController &player,
                           QPointer<QQuickWindow> &windowRef) {
    auto raiseWindow = [&windowRef]() {
        if (windowRef) {
            windowRef->show();
            windowRef->raise();
            windowRef->requestActivate();
        }
    };

    QObject::connect(&mpris, &luma::Mpris2Adapter::raiseRequested, &mpris, raiseWindow);
    QObject::connect(&mpris, &luma::Mpris2Adapter::quitRequested, &mpris, []() {
        QCoreApplication::quit();
    });
    QObject::connect(&mpris, &luma::Mpris2Adapter::openUriRequested, &player,
                     [&player, &windowRef, raiseWindow](const QString &uri) {
                         if (windowRef) {
                             windowRef->setProperty("currentRoute", QStringLiteral("player"));
                             raiseWindow();
                         }
                         player.loadMedia(uri);
                     });

    QObject::connect(&mpris, &luma::Mpris2Adapter::playRequested, &player, [&player]() {
        player.setPaused(false);
    });
    QObject::connect(&mpris, &luma::Mpris2Adapter::pauseRequested, &player, [&player]() {
        player.setPaused(true);
    });
    QObject::connect(&mpris, &luma::Mpris2Adapter::playPauseRequested,
                     &player, &luma::MpvPlayerController::togglePause);
    QObject::connect(&mpris, &luma::Mpris2Adapter::stopRequested,
                     &player, &luma::MpvPlayerController::stop);
    QObject::connect(&mpris, &luma::Mpris2Adapter::nextRequested, &player, [&player]() {
        if (player.hasNextInQueue()) player.playNextInQueue();
        else player.nextChapter();
    });
    QObject::connect(&mpris, &luma::Mpris2Adapter::previousRequested, &player, [&player]() {
        if (player.queueCount() > 1 && player.queueIndex() > 0) player.playPrevInQueue();
        else player.prevChapter();
    });
    QObject::connect(&mpris, &luma::Mpris2Adapter::seekRelativeRequested, &player,
                     [&player, &mpris](double offsetSec) {
                         player.seekRelative(offsetSec);
                         mpris.notifySeeked(std::max(0.0, player.position() + offsetSec));
                     });
    QObject::connect(&mpris, &luma::Mpris2Adapter::setPositionRequested, &player,
                     [&player, &mpris](double posSec) {
                         player.seekAbsolute(posSec);
                         mpris.notifySeeked(posSec);
                     });
    QObject::connect(&mpris, &luma::Mpris2Adapter::rateChangeRequested,
                     &player, &luma::MpvPlayerController::setSpeed);
    QObject::connect(&mpris, &luma::Mpris2Adapter::volumeChangeRequested, &player,
                     [&player](double vol01) {
                         player.setVolume(vol01 * 100.0);
                     });
    QObject::connect(&mpris, &luma::Mpris2Adapter::loopStatusChangeRequested, &player,
                     [&player](const QString &loopStatus) {
                         if (loopStatus == QStringLiteral("Track")) player.setQueueLoopMode(QStringLiteral("one"));
                         else if (loopStatus == QStringLiteral("Playlist")) player.setQueueLoopMode(QStringLiteral("all"));
                         else player.setQueueLoopMode(QStringLiteral("off"));
                     });
    QObject::connect(&mpris, &luma::Mpris2Adapter::shuffleChangeRequested, &player,
                     [&player](bool shuffle) {
                         if (shuffle) player.setQueueLoopMode(QStringLiteral("shuffle"));
                         else if (player.queueLoopMode() == QStringLiteral("shuffle")) {
                             player.setQueueLoopMode(QStringLiteral("off"));
                         }
                     });

    auto syncMprisState = [&mpris, &player]() {
        if (player.hasMedia() && !mpris.isRegistered()) {
            mpris.registerOnSessionBus();
        }
        mpris.updateState(snapshotMprisPlaybackState(player));
    };
    QObject::connect(&player, &luma::MpvPlayerController::playbackStateChanged, &mpris, syncMprisState);
    QObject::connect(&player, &luma::MpvPlayerController::mediaStateChanged, &mpris, syncMprisState);
    QObject::connect(&player, &luma::MpvPlayerController::mediaInfoChanged, &mpris, syncMprisState);
    QObject::connect(&player, &luma::MpvPlayerController::queueChanged, &mpris, syncMprisState);
    QObject::connect(&player, &luma::MpvPlayerController::tracksChanged, &mpris, syncMprisState);
    QObject::connect(&player, &luma::MpvPlayerController::audioStateChanged, &mpris, syncMprisState);

    auto wasSeekPending = std::make_shared<bool>(false);
    QObject::connect(&player, &luma::MpvPlayerController::seekPendingChanged, &mpris,
                     [&player, &mpris, wasSeekPending]() {
                         const bool pending = player.seekPending();
                         if (*wasSeekPending && !pending) {
                             mpris.notifySeeked(player.position());
                         }
                         *wasSeekPending = pending;
                     });

    syncMprisState();
}

} // namespace

int main(int argc, char *argv[]) {
    QElapsedTimer startupTimer;
    startupTimer.start();
    luma::StartupLatencyLatch startupLatencyLatch;

    luma::configureProcessLimits();
    luma::RhiBootstrapPlan rhiPlan = luma::selectInitialRhi();

    QGuiApplication app(argc, argv);
    struct ProbeInstanceGuard {
        luma::RhiBootstrapPlan &plan;
        ~ProbeInstanceGuard() { plan.releaseProbeVulkanInstance(); }
    } probeInstanceGuard{rhiPlan};
    const int pixmapCacheLimitKiB = luma::DesktopBridge::configurePixmapCacheLimit(app.devicePixelRatio());
    qInfo().noquote() << "[LumaCinema] Bounded pixmap cache limit:" << pixmapCacheLimitKiB
                      << "KiB (DPR=" << app.devicePixelRatio()
                      << ", QML_PIXMAP_CACHE_SIZE=" << qEnvironmentVariable("QML_PIXMAP_CACHE_SIZE") << ")";
    std::shared_ptr<luma::NativeVulkanContext> nativeVulkanContext;
#ifdef Q_OS_UNIX
    luma::UnixSignalGuard unixSignalGuard(app);
#endif
    luma::validateVulkanWsiAndFinalizeRhi(app, rhiPlan);

    app.setApplicationName(QStringLiteral("LumaCinema"));
    app.setOrganizationName(QStringLiteral("LumaCinema"));
    app.setDesktopFileName(qEnvironmentVariable("FLATPAK_ID", QStringLiteral("io.github.buguj23.LumaCinema")));
    app.setApplicationVersion(QStringLiteral(LUMA_APP_VERSION));

    const QVariantMap appFonts = luma::configureAppFonts(app);
    std::setlocale(LC_NUMERIC, "C");
    QQuickStyle::setStyle(QStringLiteral("Basic"));

    const luma::StartupCliOptions cli = luma::parseStartupCli(app);
#if LUMA_HAS_NATIVE_PLACEBO
    if (cli.nativeVideoRequested && rhiPlan.choice == luma::RhiChoice::Vulkan) {
        nativeVulkanContext = std::make_shared<luma::NativeVulkanContext>();
    }
#endif

    // Single-instance desktop handoff (always bypassed in --self-test, --enable-verify, --new-instance)
    luma::SingleInstanceGuard instanceGuard;
    if (!cli.selfTestMode && !cli.verifyEnabled && !cli.newInstance) {
        if (instanceGuard.tryForwardToPrimary(cli.firstMedia, cli.launchDirect)) {
            return 0;
        }
        instanceGuard.startPrimary();
    }

    // Unified Runtime Environment Capability Probe (fast local checks only pre-paint;
    // D-Bus portal & colord probes run asynchronously after first paint).
    luma::EnvironmentCapabilities envCaps = luma::CapabilityProbe::probeEnvironment(QString(), false);

    // CRITICAL LIFETIME ORDER (LOG-01): declare `hub` BEFORE `player` so ~MpvPlayerController() flushes cleanly.
    luma::PortalAdapter portalAdapter(&app);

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
    if (rhiPlan.choice == luma::RhiChoice::Vulkan) {
        vulkan.adoptVulkanInstance(rhiPlan.vkProbe.takeInstance());
    } else {
        rhiPlan.vkProbe.resetInstance();
        rhiPlan.releaseProbeVulkanInstance();
    }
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
    if (cli.nativeVideoRequested) {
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
    luma::Mpris2Adapter mpris(&app);
    QPointer<QQuickWindow> mprisWindow;
    connectMpris2ToPlayer(mpris, player, mprisWindow);

    auto syncIdleInhibit = [&player, &idleInhibit]() {
        const bool playingVideo = player.hasMedia() && !player.paused() && !player.isAudioOnly();
        idleInhibit.setInhibitRequested(playingVideo, QStringLiteral("Playing video"));
    };
    QObject::connect(&player, &luma::MpvPlayerController::playbackStateChanged, &idleInhibit, syncIdleInhibit);
    QObject::connect(&player, &luma::MpvPlayerController::mediaStateChanged, &idleInhibit, syncIdleInhibit);
    QObject::connect(&player, &luma::MpvPlayerController::tracksChanged, &idleInhibit, syncIdleInhibit);
    syncIdleInhibit();

    luma::DesktopBridge desktop(nullptr);
    desktop.setPortalAdapter(&portalAdapter, envCaps.isSandboxed());
    QObject::connect(&hub, &luma::HubClient::thumbStatusChanged,
                     &desktop, &luma::DesktopBridge::refreshCachedFileRevisions);
    QObject::connect(&hub, &luma::HubClient::libraryChanged,
                     &desktop, &luma::DesktopBridge::refreshCachedFileRevisions);

    luma::VerificationServer verifyServer(&player, cli.verifyEnabled, cli.verifySockPath);
    luma::AppFonts appFontsSingleton(appFonts);

    const bool selfTestMode = cli.selfTestMode;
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

    // Owned in main() after QGuiApplication so they are always stopped and joined before Qt teardown.
    std::jthread hubAutoStartThread;
    std::jthread portalProbeThread;

    struct DeferredPortalProbeState {
        std::mutex mutex;
        bool completed = false;
        bool applied = false;
        luma::PortalCapabilities result;
    };
    auto portalProbeState = std::make_shared<DeferredPortalProbeState>();
    bool postPaintDeferredStarted = false;

    auto applyProbedPortals = [&envCaps, &portalAdapter, &idleInhibit, &player, portalProbeState]() {
        luma::PortalCapabilities caps;
        {
            std::lock_guard<std::mutex> lock(portalProbeState->mutex);
            if (!portalProbeState->completed || portalProbeState->applied) {
                return;
            }
            caps = portalProbeState->result;
            portalProbeState->applied = true;
        }
        envCaps.portals = caps;
        portalAdapter.seedFromCapabilities(caps);
        idleInhibit.updatePortalCapabilities(caps);
        player.setEnvironmentCapabilities(envCaps);
    };

    auto startPostPaintDeferredInit = [&app, &mpris, &portalProbeThread, portalProbeState, applyProbedPortals, &postPaintDeferredStarted]() {
        if (postPaintDeferredStarted) {
            return;
        }
        postPaintDeferredStarted = true;
        mpris.registerOnSessionBus();
        portalProbeThread = std::jthread([&app, portalProbeState, applyProbedPortals](std::stop_token stopToken) {
            const luma::PortalCapabilities probed = luma::CapabilityProbe::probePortalsFast(150, stopToken);
            if (stopToken.stop_requested()) {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(portalProbeState->mutex);
                portalProbeState->result = probed;
                portalProbeState->completed = true;
            }
            QMetaObject::invokeMethod(&app, [applyProbedPortals]() {
                applyProbedPortals();
            }, Qt::QueuedConnection);
        });
    };

    auto ensurePortalsResolvedForReport = [&portalProbeThread, &portalAdapter, &mpris, portalProbeState, applyProbedPortals, &postPaintDeferredStarted]() {
        postPaintDeferredStarted = true;
        mpris.registerOnSessionBus();
        bool alreadyApplied = false;
        {
            std::lock_guard<std::mutex> lock(portalProbeState->mutex);
            alreadyApplied = portalProbeState->applied;
        }
        if (!alreadyApplied) {
            if (portalProbeThread.joinable()) {
                portalProbeThread.join();
            }
            bool needsSyncProbe = false;
            {
                std::lock_guard<std::mutex> lock(portalProbeState->mutex);
                needsSyncProbe = !portalProbeState->completed;
            }
            if (needsSyncProbe) {
                const luma::PortalCapabilities probed = luma::CapabilityProbe::probePortalsFast(150);
                std::lock_guard<std::mutex> lock(portalProbeState->mutex);
                portalProbeState->result = probed;
                portalProbeState->completed = true;
            }
            applyProbedPortals();
        }
        portalAdapter.ensureProbed(150);
    };

    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [&player, &hub, &ticketAudio, &vulkan, &idleInhibit, &hubAutoStartThread, &portalProbeThread, selfTestMode]() {
        hubAutoStartThread.request_stop();
        portalProbeThread.request_stop();
        idleInhibit.setInhibitRequested(false);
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
            luma::configureMainWindowGraphics(win, rhiPlan, nativeVulkanContext, player, vulkan);

            displayColor.attachWindow(win);
            player.setNativeVideoWindow(win);
            waylandBridge.attachWindow(win);
            if (fallbackDisplayAdapter) {
                fallbackDisplayAdapter->attachWindow(win);
            }
            idleInhibit.setWindow(win);
            verifyServer.setWindow(win);
            desktop.setWindow(win);
            mprisWindow = win;

            if (cli.selfTestMode && cli.selfTestProfile != QLatin1String("probe-only") && !cli.firstMedia.isEmpty()) {
                win->setProperty("currentRoute", QStringLiteral("player"));
            }

            luma::installSceneGraphFallbackHandler(app, win, rhiPlan, instanceGuard, cli.selfTestMode);

            QObject::connect(win, &QQuickWindow::frameSwapped, &app,
                             [&startupLatencyLatch, &startupTimer]() {
                                 startupLatencyLatch.latchOnce(startupTimer.elapsed());
                             },
                             Qt::DirectConnection);
            QObject::connect(win, &QQuickWindow::frameSwapped, &app,
                             [startPostPaintDeferredInit]() {
                                 startPostPaintDeferredInit();
                             },
                             static_cast<Qt::ConnectionType>(Qt::QueuedConnection | Qt::SingleShotConnection));

            // LNX-19: Main.qml starts with visible: false so QQuickWindow::setGraphicsConfiguration()
            // and all window bridges are installed strictly BEFORE the first show() call.
            win->show();
            QTimer::singleShot(250, &app, [startPostPaintDeferredInit]() {
                startPostPaintDeferredInit();
            });
            if (!cli.selfTestMode) {
                hubAutoStartThread = luma::maybeAutoStartHub(hub.socketPath());
            }
        }
    }

    if (cli.selfTestMode && !mainWindow) {
        return 2;
    }

    int64_t firstFrameMs = -1;
    QObject::connect(&player, &luma::MpvPlayerController::firstFrameRendered, &app, [&firstFrameMs, &startupTimer]() {
        if (firstFrameMs < 0) firstFrameMs = startupTimer.elapsed();
    });
    auto buildFullReport = [&]() -> luma::PipelineDiagnosticReport {
        ensurePortalsResolvedForReport();
        vulkan.ensureInitialized();
        vulkan.waitForPendingProbes();
        const QJsonObject desktopObj = mpris.toDesktopJson(&idleInhibit, &portalAdapter, -1);
        auto rep = player.collectDiagnosticsReport(
            desktopObj,
            startupLatencyLatch.valueOr(startupTimer.elapsed()),
            firstFrameMs,
            qmlErrorCount);
        if (rhiPlan.choice == luma::RhiChoice::Vulkan) {
            rep.system.gpu.rhiBackend = QStringLiteral("vulkan");
        } else if (rhiPlan.choice == luma::RhiChoice::OpenGL) {
            rep.system.gpu.rhiBackend = QStringLiteral("opengl");
        } else {
            rep.system.gpu.rhiBackend = QStringLiteral("software");
        }
        rep.system.gpu.rhiFallbackReason = rhiPlan.fallbackReason;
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

    if (cli.selfTestMode) {
        return luma::runSelfTestMode(app, mainWindow, player, pipewire, cli, buildFullReport);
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

    if (!cli.normalizedMediaArgs.isEmpty()) {
        const QStringList normalizedMediaArgs = cli.normalizedMediaArgs;
        const QString firstMedia = cli.firstMedia;
        const bool launchDirect = cli.launchDirect;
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
