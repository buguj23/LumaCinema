#include "audio/PipeWireController.hpp"
#include "backend/MpvPlayerController.hpp"
#include "backend/MpvVideoItem.hpp"
#include "core/DesktopBridge.hpp"
#include "core/RoundedImageProvider.hpp"
#include "gpu/VulkanTelemetry.hpp"
#include "ipc/HubClient.hpp"
#include "ipc/MprisService.hpp"
#include "verify/VerificationServer.hpp"

#include <QCommandLineParser>
#include <QFont>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTimer>
#include <QVariantMap>
#include <clocale>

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

} // namespace

int main(int argc, char *argv[]) {
    // Embedded libmpv QQuickFramebufferObject requires OpenGL QRhi backend.
    // KDE plasma-integration reads ~/.config/kdeglobals during QGuiApplication ctor,
    // so QQuickWindow::setGraphicsApi(OpenGL) MUST run AFTER QGuiApplication ctor.
    qputenv("QSG_RHI_BACKEND", "opengl");

    QGuiApplication app(argc, argv);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    // Use crisp FreeType native glyph rendering (same as KDE Plasma 6): sharper CJK UI text
    // AND eliminates Qt Quick's massive 40-120 MB CJK DistanceField SDF glyph atlas bloat!
    QQuickWindow::setTextRenderType(QQuickWindow::NativeTextRendering);

    app.setApplicationName(QStringLiteral("LumaCinema"));
    app.setOrganizationName(QStringLiteral("LumaCinema"));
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
    QCommandLineOption enableVerifyOpt(QStringLiteral("enable-verify"),
                                       QStringLiteral("Enable local Agent Self-Verification IPC server (disabled by default)"));
    QCommandLineOption verifySockOpt(QStringLiteral("verify-sock"),
                                     QStringLiteral("Custom Verification IPC socket path"),
                                     QStringLiteral("path"));
    parser.addOption(directHdrOpt);
    parser.addOption(enableVerifyOpt);
    parser.addOption(verifySockOpt);
    parser.addPositionalArgument(QStringLiteral("media"), QStringLiteral("Optional media file or URL to play immediately"));
    parser.process(app);

    qmlRegisterType<luma::MpvVideoItem>("LumaCinema", 1, 0, "MpvVideoItem");

    const bool verifyEnabled = parser.isSet(enableVerifyOpt) || qEnvironmentVariableIntValue("LUMA_ENABLE_VERIFY") == 1;

    luma::VulkanTelemetry vulkan;
    luma::PipeWireController pipewire;
    luma::MpvPlayerController player(&vulkan, &pipewire);
    luma::MprisService mpris(&player);
    luma::HubClient hub;
    luma::DesktopBridge desktop;
    luma::VerificationServer verifyServer(&player, verifyEnabled, parser.value(verifySockOpt));

    QObject::connect(&player, &luma::MpvPlayerController::progressSnapshot,
                     &hub, [&hub](const QString &path, const QString &title, double pos, double dur, int sourceId) {
                         hub.saveProgress(path, title, pos, dur, sourceId);
                     });
    QObject::connect(&player, &luma::MpvPlayerController::playbackFinished,
                     &hub, [&hub, &player](const QString &path, double pos, double dur, int sourceId) {
                         hub.saveProgress(path, player.mediaTitle(), pos, dur, sourceId);
                     });

    QQmlApplicationEngine engine;
    engine.addImageProvider(QStringLiteral("rounded"), new luma::RoundedImageProvider());
    engine.rootContext()->setContextProperty(QStringLiteral("appFonts"), appFonts);
    engine.rootContext()->setContextProperty(QStringLiteral("player"), &player);
    engine.rootContext()->setContextProperty(QStringLiteral("vulkan"), &vulkan);
    engine.rootContext()->setContextProperty(QStringLiteral("pipewire"), &pipewire);
    engine.rootContext()->setContextProperty(QStringLiteral("hub"), &hub);
    engine.rootContext()->setContextProperty(QStringLiteral("desktop"), &desktop);
    engine.rootContext()->setContextProperty(QStringLiteral("verifyServer"), &verifyServer);

    QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed,
                     &app, []() { QCoreApplication::exit(-1); }, Qt::QueuedConnection);

    engine.loadFromModule(QStringLiteral("LumaCinema"), QStringLiteral("Main"));

    if (!engine.rootObjects().isEmpty()) {
        if (auto *win = qobject_cast<QQuickWindow *>(engine.rootObjects().first())) {
            verifyServer.setWindow(win);
            mpris.setWindow(win);
        }
    }

    QTimer::singleShot(120, &hub, &luma::HubClient::ping);

    const QStringList posArgs = parser.positionalArguments();
    if (!posArgs.isEmpty()) {
        const QString firstMedia = posArgs.first();
        const bool launchDirect = parser.isSet(directHdrOpt);
        QTimer::singleShot(150, &player, [&player, firstMedia, launchDirect]() {
            player.loadMedia(firstMedia);
            if (launchDirect) {
                // launchCinemaDirectHdr immediately clears any pending embedded load — zero dual-playback race!
                player.launchCinemaDirectHdr();
            }
        });
    }

    return app.exec();
}
