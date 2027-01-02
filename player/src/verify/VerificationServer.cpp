#include "verify/VerificationServer.hpp"
#include "audio/PipeWireController.hpp"
#include "backend/MpvPlayerController.hpp"
#include "core/UrlSanitizer.hpp"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QPainter>
#include <QPointer>
#include <QTimer>
#include <QMouseEvent>
#include <QQuickItem>
#include <QQuickWindow>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>
#include <functional>

namespace luma {

namespace {

double srgbToLinear(double s) {
    return (s <= 0.04045) ? (s / 12.92) : std::pow((s + 0.055) / 1.055, 2.4);
}

struct ProcStats {
    qint64 rssKB = 0;
    qint64 pssKB = 0;
    int threads = 0;
    int fdCount = 0;
};

ProcStats readProcessStats() {
    ProcStats st;
    QFile fStatus(QStringLiteral("/proc/self/status"));
    if (fStatus.open(QIODevice::ReadOnly)) {
        for (const QByteArray &line : fStatus.readAll().split('\n')) {
            if (line.startsWith("VmRSS:")) {
                const QByteArray rest = line.mid(6).trimmed();
                const int sp = rest.indexOf(' ');
                st.rssKB = (sp > 0 ? rest.left(sp) : rest).toLongLong();
            } else if (line.startsWith("Threads:")) {
                st.threads = line.mid(8).trimmed().toInt();
            }
        }
    }
    QFile fSmaps(QStringLiteral("/proc/self/smaps_rollup"));
    if (fSmaps.open(QIODevice::ReadOnly)) {
        for (const QByteArray &line : fSmaps.readAll().split('\n')) {
            if (line.startsWith("Pss:")) {
                const QByteArray rest = line.mid(4).trimmed();
                const int sp = rest.indexOf(' ');
                st.pssKB = (sp > 0 ? rest.left(sp) : rest).toLongLong();
                break;
            }
        }
    }
    QDir fdDir(QStringLiteral("/proc/self/fd"));
    if (fdDir.exists()) {
        st.fdCount = static_cast<int>(fdDir.entryList(QDir::NoDotAndDotDot | QDir::AllEntries).size());
    }
    return st;
}

} // namespace

VerificationServer::VerificationServer(MpvPlayerController *player,
                                       bool enabled,
                                       const QString &socketPath,
                                       QObject *parent)
    : QObject(parent), m_player(player),
      m_server([this](const QString &method, const QJsonObject &params) {
          return handleRequest(method, params);
      }), m_enabled(enabled) {
    QString outDir = qEnvironmentVariable("LUMA_VERIFY_OUT_DIR");
    if (outDir.isEmpty()) {
        outDir = UrlSanitizer::privateRuntimeDir() + QStringLiteral("/lumacinema-verify");
    }
    m_sandboxDir = QDir::cleanPath(outDir);

    if (!m_enabled) {
        return;
    }

    if (!socketPath.isEmpty()) {
        m_socketPath = socketPath;
    } else {
        m_socketPath = UrlSanitizer::privateRuntimeDir() + QStringLiteral("/lumacinema-verify.sock");
    }
}

VerificationServer::~VerificationServer() {
    if (m_enabled) {
        m_server.close();
        QFile::remove(m_socketPath);
    }
}

void VerificationServer::startListening() {
    if (!m_enabled || m_server.isListening() || m_socketPath.isEmpty()) {
        return;
    }
    QDir().mkpath(m_sandboxDir);
    QLocalServer::removeServer(m_socketPath);
    if (!m_server.listen(m_socketPath)) {
        qWarning().noquote() << "[LumaCinema] VerificationServer failed to listen on"
                             << m_socketPath << ":" << m_server.errorString();
    }
}

void VerificationServer::setWindow(QQuickWindow *window) {
    m_window = window;
    if (!m_enabled) {
        return;
    }
    if (!window || window->isSceneGraphInitialized()) {
        startListening();
        return;
    }
    connect(window, &QQuickWindow::sceneGraphInitialized,
            this, &VerificationServer::startListening,
            Qt::QueuedConnection);
    if (QGuiApplication::platformName() == QStringLiteral("offscreen")) {
        QTimer::singleShot(150, this, &VerificationServer::startListening);
    }
}

QJsonObject VerificationServer::captureCompositedFrame(const QJsonObject &params) {
    QJsonObject out;
    if (!m_window) {
        out[QStringLiteral("ok")] = false;
        out[QStringLiteral("error")] = QStringLiteral("No active QQuickWindow");
        return out;
    }

    // Strict basename-only sandboxing inside m_sandboxDir
    QString rawName = params.value(QStringLiteral("filename")).toString();
    if (rawName.isEmpty()) rawName = params.value(QStringLiteral("path")).toString();
    QString safeBase = QFileInfo(rawName).fileName();
    if (safeBase.isEmpty() || safeBase == QStringLiteral(".") || safeBase == QStringLiteral("..")) {
        safeBase = QStringLiteral("frame.png");
    }
    if (!safeBase.endsWith(QStringLiteral(".png"), Qt::CaseInsensitive)) {
        safeBase.append(QStringLiteral(".png"));
    }
    QDir().mkpath(m_sandboxDir);
    const QString savePath = m_sandboxDir + QLatin1Char('/') + safeBase;

    const QImage img = m_window->grabWindow();
    if (img.isNull()) {
        out[QStringLiteral("ok")] = false;
        out[QStringLiteral("error")] = QStringLiteral("grabWindow returned null image");
        return out;
    }

    QImage rgb = img.convertToFormat(QImage::Format_RGBA8888);
    if (m_player && m_player->videoHoleActive()) {
        static uint64_t directCapSeq = 0;
        const QString directTmp = m_sandboxDir + QStringLiteral("/.direct_frame_%1_%2.png")
                                      .arg(QCoreApplication::applicationPid())
                                      .arg(++directCapSeq);
        QFile::remove(directTmp);
        if (m_player->captureDirectVideoFrame(directTmp, 25000)) {
            const QImage videoImg(directTmp);
            QFile::remove(directTmp);
            if (!videoImg.isNull()) {
                QImage composited(rgb.size(), QImage::Format_RGBA8888);
                composited.fill(Qt::black);
                QPainter painter(&composited);
                QRectF targetRect(QPointF(0.0, 0.0), QSizeF(rgb.size()));
                const QRectF logicalVp = m_player->videoViewportGeometryInWindow();
                if (logicalVp.width() > 1.0 && logicalVp.height() > 1.0) {
                    const qreal dpr = m_window->effectiveDevicePixelRatio() > 0.0
                                          ? m_window->effectiveDevicePixelRatio()
                                          : 1.0;
                    targetRect = QRectF(logicalVp.x() * dpr, logicalVp.y() * dpr,
                                        logicalVp.width() * dpr, logicalVp.height() * dpr);
                }
                painter.drawImage(targetRect, videoImg);
                painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
                painter.drawImage(0, 0, rgb);
                painter.end();
                rgb = std::move(composited);
            }
        }
    }
    const bool saved = rgb.save(savePath, "PNG");

    double lumaSum = 0.0, linLumaSum = 0.0, leftLuma = 0.0, rightLuma = 0.0;
    uint64_t nonBlack = 0, samples = 0, leftN = 0, rightN = 0;
    const int step = std::max(1, rgb.width() / 240);
    const int midX = rgb.width() / 2;
    for (int y = 0; y < rgb.height(); y += step) {
        const uchar *row = rgb.constScanLine(y);
        for (int x = 0; x < rgb.width(); x += step) {
            const double r = row[x * 4 + 0] / 255.0;
            const double g = row[x * 4 + 1] / 255.0;
            const double b = row[x * 4 + 2] / 255.0;
            const double yLuma = 0.2126 * r + 0.7152 * g + 0.0722 * b;
            const double yLin = 0.2126 * srgbToLinear(r) + 0.7152 * srgbToLinear(g) + 0.0722 * srgbToLinear(b);
            lumaSum += yLuma;
            linLumaSum += yLin;
            if (y > rgb.height() * 0.15 && y < rgb.height() * 0.80) {
                if (x < midX - 20) { leftLuma += yLuma; ++leftN; }
                else if (x > midX + 20) { rightLuma += yLuma; ++rightN; }
            }
            if (yLuma > 0.02) ++nonBlack;
            ++samples;
        }
    }

    out[QStringLiteral("ok")] = saved;
    out[QStringLiteral("path")] = savePath;
    out[QStringLiteral("width")] = rgb.width();
    out[QStringLiteral("height")] = rgb.height();
    out[QStringLiteral("meanLuminance")] = samples > 0 ? (lumaSum / static_cast<double>(samples)) : 0.0;
    out[QStringLiteral("linearMeanLuminance")] = samples > 0 ? (linLumaSum / static_cast<double>(samples)) : 0.0;
    out[QStringLiteral("leftMeanLuminance")] = leftN > 0 ? (leftLuma / static_cast<double>(leftN)) : 0.0;
    out[QStringLiteral("rightMeanLuminance")] = rightN > 0 ? (rightLuma / static_cast<double>(rightN)) : 0.0;
    out[QStringLiteral("nonBlackRatio")] = samples > 0 ? (static_cast<double>(nonBlack) / static_cast<double>(samples)) : 0.0;
    return out;
}

QJsonObject VerificationServer::handleRequest(const QString &method, const QJsonObject &params) {
    if (method == QStringLiteral("capture_composited_frame")) {
        return captureCompositedFrame(params);
    }
    if (method == QStringLiteral("dump_frame_timings")) {
        return m_player ? QJsonObject::fromVariantMap(m_player->dumpFrameTimings()) : QJsonObject{};
    }
    if (method == QStringLiteral("inspect_color_pipeline")) {
        return m_player ? QJsonObject::fromVariantMap(m_player->inspectColorPipeline()) : QJsonObject{};
    }
    if (method == QStringLiteral("pipeline_json") || method == QStringLiteral("get_pipeline_json")) {
        if (m_pipelineProvider) {
            return m_pipelineProvider();
        }
        return m_player ? PipelineDiagnostics::serialize(m_player->collectDiagnosticsReport()) : QJsonObject{};
    }
    if (method == QStringLiteral("dump_ui_state")) {
        if (!m_window) return QJsonObject{{QStringLiteral("ok"), false}};
        QJsonObject out{
            {QStringLiteral("ok"), true},
            {QStringLiteral("route"), m_window->property("currentRoute").toString()},
            {QStringLiteral("settingsSection"), m_window->property("activeSettingsSection").toString()},
        };
        const auto *settings = m_window->findChild<QQuickItem *>(QStringLiteral("settingsView"));
        out[QStringLiteral("settingsLoaded")] = settings != nullptr;
        if (settings) {
            out[QStringLiteral("viewSettingsSection")] = settings->property("activeSection").toString();
            QJsonObject categories;
            const QString prefix = QStringLiteral("settingsSection_");
            int visitedItems = 0;
            std::function<void(const QQuickItem *)> collect = [&](const QQuickItem *item) {
                if (++visitedItems > 4096) return;
                const QString name = item->objectName();
                if (name.startsWith(prefix)) {
                    const QPointF center = item->mapToScene(QPointF(item->width() / 2.0, item->height() / 2.0));
                    categories[name.sliced(prefix.length())] = QJsonObject{
                        {QStringLiteral("x"), center.x()}, {QStringLiteral("y"), center.y()},
                        {QStringLiteral("visible"), item->isVisible()},
                    };
                } else if (name == QLatin1String("nativeEngineToggle")) {
                    const QPointF center = item->mapToScene(QPointF(item->width() / 2.0, item->height() / 2.0));
                    out[QStringLiteral("nativeEngineToggle")] = QJsonObject{
                        {QStringLiteral("x"), center.x()}, {QStringLiteral("y"), center.y()},
                        {QStringLiteral("visible"), item->isVisible()},
                        {QStringLiteral("checked"), item->property("checked").toBool()},
                    };
                }
                for (const auto *child : item->childItems()) collect(child);
            };
            collect(settings);
            out[QStringLiteral("settingsCategories")] = categories;
        }
        return out;
    }
    if (method == QStringLiteral("dump_process_stats")) {
        const ProcStats st = readProcessStats();
        QJsonObject out{
            {QStringLiteral("ok"), true},
            {QStringLiteral("rssMB"), static_cast<double>(st.rssKB) / 1024.0},
            {QStringLiteral("pssMB"), static_cast<double>(st.pssKB) / 1024.0},
            {QStringLiteral("threads"), st.threads},
            {QStringLiteral("fdCount"), st.fdCount},
            {QStringLiteral("verificationClientsActive"), m_server.activeClientCount()},
            {QStringLiteral("verificationClientLimit"), m_server.limits().clients},
            {QStringLiteral("engineActive"), m_player ? m_player->engineActive() : false},
        };
        if (m_player) {
            const QVariantMap ft = m_player->dumpFrameTimings();
            const QVariantMap vk = ft.value(QStringLiteral("vulkan")).toMap();
            if (vk.contains(QStringLiteral("vramTotalMB"))) {
                out[QStringLiteral("vramTotalMB")] = vk.value(QStringLiteral("vramTotalMB")).toDouble();
                out[QStringLiteral("vramUsedMB")] = vk.value(QStringLiteral("vramUsedMB")).toDouble();
                out[QStringLiteral("vramBudgetMB")] = vk.value(QStringLiteral("vramBudgetMB")).toDouble();
                out[QStringLiteral("vramAvailableMB")] = vk.value(QStringLiteral("vramAvailableMB")).toDouble();
            }
        }
        return out;
    }
    if (method == QStringLiteral("player_command") && m_player) {
        const QString action = params.value(QStringLiteral("action")).toString();
        bool recognized = true;

        if (action == QStringLiteral("load") || action == QStringLiteral("open")) {
            const auto load = params.value(QStringLiteral("directHdr")).toBool()
                                  ? &MpvPlayerController::loadMediaDirectHdr : &MpvPlayerController::loadMedia;
            (m_player->*load)(params.value(QStringLiteral("path")).toString(),
                              params.value(QStringLiteral("resume")).toDouble(0.0),
                              params.value(QStringLiteral("title")).toString(), {},
                              params.value(QStringLiteral("sourceId")).toInt(), false,
                              params.value(QStringLiteral("clipStartSec")).toDouble(0.0),
                              params.value(QStringLiteral("clipEndSec")).toDouble(0.0),
                              params.value(QStringLiteral("logicalPath")).toString());
        } else if (action == QStringLiteral("load_live")) {
            m_player->loadLiveChannel(params.value(QStringLiteral("path")).toString(),
                                      params.value(QStringLiteral("title")).toString(),
                                      params.value(QStringLiteral("userAgent")).toString(),
                                      params.value(QStringLiteral("referrer")).toString());
        } else if (action == QStringLiteral("play")) {
            m_player->setPaused(false);
        } else if (action == QStringLiteral("pause")) {
            m_player->setPaused(true);
        } else if (action == QStringLiteral("stop")) {
            m_player->stop();
        } else if (action == QStringLiteral("toggle_pause")) {
            m_player->togglePause();
        } else if (action == QStringLiteral("seek")) {
            m_player->seekAbsolute(params.value(QStringLiteral("position")).toDouble());
        } else if (action == QStringLiteral("set_volume")) {
            m_player->setVolume(params.value(QStringLiteral("value")).toDouble(100.0));
        } else if (action == QStringLiteral("set_speed")) {
            m_player->setSpeed(params.value(QStringLiteral("value")).toDouble(1.0));
        } else if (action == QStringLiteral("tone_mode") || action == QStringLiteral("set_hdr_tone_mode")) {
            m_player->setToneMode(params.value(QStringLiteral("mode")).toString());
        } else if (action == QStringLiteral("hdr_analysis") || action == QStringLiteral("set_hdr_analysis_mode")) {
            const int m = params.contains(QStringLiteral("value")) ? params.value(QStringLiteral("value")).toInt()
                                                                   : params.value(QStringLiteral("mode")).toInt();
            m_player->setHdrAnalysisMode(m);
        } else if (action == QStringLiteral("ab_split") || action == QStringLiteral("set_ab_compare")) {
            m_player->setAbSplitEnabled(params.value(QStringLiteral("enabled")).toBool());
            if (params.contains(QStringLiteral("pos"))) {
                m_player->setAbSplitPos(params.value(QStringLiteral("pos")).toDouble());
            } else if (params.contains(QStringLiteral("position"))) {
                m_player->setAbSplitPos(params.value(QStringLiteral("position")).toDouble());
            }
        } else if (action == QStringLiteral("enhance") || action == QStringLiteral("set_cas_strength")) {
            if (params.contains(QStringLiteral("enabled"))) {
                m_player->setEnhanceEnabled(params.value(QStringLiteral("enabled")).toBool());
            }
            if (params.contains(QStringLiteral("strength"))) {
                m_player->setEnhanceStrength(params.value(QStringLiteral("strength")).toDouble());
            } else if (params.contains(QStringLiteral("value"))) {
                m_player->setEnhanceEnabled(params.value(QStringLiteral("value")).toDouble() > 0.01);
                m_player->setEnhanceStrength(params.value(QStringLiteral("value")).toDouble());
            }
        } else if (action == QStringLiteral("set_shader_preset")) {
            m_player->setShaderPreset(params.value(QStringLiteral("mode")).toString());
        } else if (action == QStringLiteral("set_interpolation_mode")) {
            m_player->setInterpolationMode(params.value(QStringLiteral("mode")).toString());
        } else if (action == QStringLiteral("refresh_custom_shaders")) {
            m_player->refreshCustomShaders();
        } else if (action == QStringLiteral("toggle_custom_shader")) {
            m_player->toggleCustomShader(params.value(QStringLiteral("name")).toString());
        } else if (action == QStringLiteral("clear_custom_shaders")) {
            m_player->clearCustomShaders();
        } else if (action == QStringLiteral("cycle_ab_loop")) {
            m_player->cycleAbLoop();
        } else if (action == QStringLiteral("set_aspect_mode")) {
            m_player->setAspectMode(params.value(QStringLiteral("mode")).toString());
        } else if (action == QStringLiteral("select_audio")) {
            m_player->selectAudioTrack(params.value(QStringLiteral("id")).toInt());
        } else if (action == QStringLiteral("select_sub")) {
            m_player->selectSubtitleTrack(params.value(QStringLiteral("id")).toInt());
        } else if (action == QStringLiteral("set_native_video_engine")) {
            m_player->setNativeVideoEngineEnabled(params.value(QStringLiteral("enabled")).toBool());
        } else if (action == QStringLiteral("set_night_mode")) {
            if (auto *pw = m_player->pipewireController()) {
                pw->setNightModeEnabled(params.value(QStringLiteral("enabled")).toBool());
            }
        } else if (action == QStringLiteral("set_soxr")) {
            if (auto *pw = m_player->pipewireController()) {
                pw->setSoxrEnabled(params.value(QStringLiteral("enabled")).toBool());
            }
        } else if (action == QStringLiteral("set_sub_font")) {
            m_player->setSubFont(params.value(QStringLiteral("value")).toString());
        } else if (action == QStringLiteral("tone_mapping")) {
            const QString curve = params.contains(QStringLiteral("curve"))
                                      ? params.value(QStringLiteral("curve")).toString()
                                      : params.value(QStringLiteral("mode")).toString();
            m_player->setToneMapping(curve);
        } else if (action == QStringLiteral("gamut_mapping")) {
            m_player->setGamutMode(params.value(QStringLiteral("mode")).toString());
        } else if (action == QStringLiteral("direct_hdr")) {
            if (params.value(QStringLiteral("enabled")).toBool(true)) m_player->launchCinemaDirectHdr();
            else m_player->stopCinemaDirectHdr();
        } else if (action == QStringLiteral("ui_route") || action == QStringLiteral("set_route")) {
            emit uiRouteRequested(params.value(QStringLiteral("route")).toString());
        } else if (action == QStringLiteral("ui_overlay") || action == QStringLiteral("set_overlay") || action == QStringLiteral("set_drawer")) {
            emit uiOverlayRequested(params.value(QStringLiteral("overlay")).toString(),
                                    params.value(QStringLiteral("visible")).toBool(true));
        } else if (action == QStringLiteral("set_theme")) {
            emit uiThemeRequested(params.value(QStringLiteral("mode")).toString());
        } else if (action == QStringLiteral("toggle_stats")) {
            emit uiOverlayRequested(QStringLiteral("stats"), params.value(QStringLiteral("visible")).toBool(true));
        } else if (action == QStringLiteral("resize_window") && m_window) {
            m_window->resize(params.value(QStringLiteral("width")).toInt(1280),
                             params.value(QStringLiteral("height")).toInt(780));
        } else if (action == QStringLiteral("set_window_opacity") && m_window) {
            m_window->setOpacity(params.value(QStringLiteral("value")).toDouble(1.0));
        } else if (action == QStringLiteral("inject_mouse_move") && m_window) {
            const QPointF pos(params.value(QStringLiteral("x")).toDouble(),
                              params.value(QStringLiteral("y")).toDouble());
            QMouseEvent ev(QEvent::MouseMove, pos, m_window->mapToGlobal(pos),
                           Qt::NoButton, Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(m_window, &ev);
        } else if (action == QStringLiteral("inject_key") && m_window) {
            const QString k = params.value(QStringLiteral("key")).toString();
            int keyCode = -1;
            if (k.compare(QLatin1String("Escape"), Qt::CaseInsensitive) == 0) keyCode = Qt::Key_Escape;
            else if (k.compare(QLatin1String("Left"), Qt::CaseInsensitive) == 0) keyCode = Qt::Key_Left;
            else if (k.compare(QLatin1String("Right"), Qt::CaseInsensitive) == 0) keyCode = Qt::Key_Right;
            else if (k.compare(QLatin1String("Return"), Qt::CaseInsensitive) == 0) keyCode = Qt::Key_Return;
            else if (k.compare(QLatin1String("Space"), Qt::CaseInsensitive) == 0) keyCode = Qt::Key_Space;
            else if (k.length() == 1) keyCode = k.at(0).toUpper().unicode();
            if (keyCode > 0) {
                const int mod = params.value(QStringLiteral("shift")).toBool(false) ? Qt::ShiftModifier : Qt::NoModifier;
                QKeyEvent pressEv(QEvent::KeyPress, keyCode, static_cast<Qt::KeyboardModifiers>(mod));
                QKeyEvent releaseEv(QEvent::KeyRelease, keyCode, static_cast<Qt::KeyboardModifiers>(mod));
                QCoreApplication::sendEvent(m_window, &pressEv);
                QCoreApplication::sendEvent(m_window, &releaseEv);
            }
        } else if (action == QStringLiteral("inject_mouse_click") && m_window) {
            const QPointF pos(params.value(QStringLiteral("x")).toDouble(),
                              params.value(QStringLiteral("y")).toDouble());
            const Qt::MouseButton btn = params.value(QStringLiteral("button")).toString() == QLatin1String("right")
                                            ? Qt::RightButton
                                            : Qt::LeftButton;
            const QPointF globalPos = m_window->mapToGlobal(pos);
            QMouseEvent moveEv(QEvent::MouseMove, pos, globalPos, Qt::NoButton, Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(m_window, &moveEv);
            QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
            QMouseEvent pressEv(QEvent::MouseButtonPress, pos, globalPos, btn, btn, Qt::NoModifier);
            QCoreApplication::sendEvent(m_window, &pressEv);
            QEventLoop clickLoop;
            QTimer::singleShot(40, &clickLoop, &QEventLoop::quit);
            clickLoop.exec();
            QMouseEvent releaseEv(QEvent::MouseButtonRelease, pos, globalPos, btn, Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(m_window, &releaseEv);
            QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
        } else if (action == QStringLiteral("invoke_home") && m_window) {
            const QString fn = params.value(QStringLiteral("fn")).toString();
            std::function<bool(QQuickItem*)> walk = [&](QQuickItem *it) -> bool {
                if (!it) return false;
                if (it->metaObject()->indexOfMethod("switchToLegacy()") >= 0) {
                    if (fn == QStringLiteral("legacy")) QMetaObject::invokeMethod(it, "switchToLegacy", Qt::DirectConnection);
                    else if (fn == QStringLiteral("scrollToLibrary")) QMetaObject::invokeMethod(it, "scrollToLibrary", Qt::DirectConnection);
                    else if (fn == QStringLiteral("scrollToHeroTop")) QMetaObject::invokeMethod(it, "scrollToHeroTop", Qt::DirectConnection);
                    else if (fn == QStringLiteral("openActiveArchive")) QMetaObject::invokeMethod(it, "openActiveArchive", Qt::DirectConnection);
                    else if (fn == QStringLiteral("showArchiveStage")) QMetaObject::invokeMethod(it, "showArchiveStage", Qt::DirectConnection);
                    else if (fn == QStringLiteral("storyboard")) {
                        QString a, b;
                        QMetaObject::invokeMethod(it, "openFilmStoryboardStage", Qt::DirectConnection,
                                                  QGenericArgument("QString", &a), QGenericArgument("QString", &b));
                    } else if (fn == QStringLiteral("filter")) {
                        const QString f = params.value(QStringLiteral("value")).toString();
                        it->setProperty("activeFilter", f);
                        it->setProperty("selectedIndex", 0);
                    }
                    return true;
                }
                for (QQuickItem *c : it->childItems()) if (walk(c)) return true;
                return false;
            };
            walk(m_window->contentItem());
        } else if (action == QStringLiteral("inject_wheel") && m_window) {
            const QPointF pos(params.value(QStringLiteral("x")).toDouble(m_window->width() * 0.5),
                              params.value(QStringLiteral("y")).toDouble(m_window->height() * 0.5));
            const QPoint pixelDelta(params.value(QStringLiteral("pixelX")).toInt(0),
                                    params.value(QStringLiteral("pixelY")).toInt(0));
            const QPoint angleDelta(params.value(QStringLiteral("angleX")).toInt(0),
                                    params.value(QStringLiteral("angleY")).toInt(-120));
            QWheelEvent ev(pos, m_window->mapToGlobal(pos), pixelDelta, angleDelta,
                           Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(m_window, &ev);
        } else if (action != QStringLiteral("status")) {
            recognized = false;
        }

        if (!recognized) {
            return QJsonObject{
                {QStringLiteral("ok"), false},
                {QStringLiteral("error"), QStringLiteral("Unknown player_command action: ") + action},
            };
        }

        return QJsonObject{
            {QStringLiteral("ok"), true},
            {QStringLiteral("engineActive"), m_player->engineActive()},
            {QStringLiteral("hasMedia"), m_player->hasMedia()},
            {QStringLiteral("hasVideoFrame"), m_player->hasVideoFrame()},
            {QStringLiteral("eofReached"), m_player->eofReached()},
            {QStringLiteral("nativeVideoEngineEnabled"), m_player->nativeVideoEngineEnabled()},
            {QStringLiteral("nativeVideoEngineSelected"), m_player->nativePlaybackSelected()},
            {QStringLiteral("nightModeEnabled"), m_player->pipewireController() ? m_player->pipewireController()->nightModeEnabled() : false},
            {QStringLiteral("lastError"), UrlSanitizer::redact(m_player->lastError())},
            {QStringLiteral("paused"), m_player->paused()},
            {QStringLiteral("position"), m_player->position()},
            {QStringLiteral("duration"), m_player->duration()},
            {QStringLiteral("title"), m_player->mediaTitle()},
            {QStringLiteral("currentPath"), UrlSanitizer::redact(m_player->currentPath())},
            {QStringLiteral("settingsRestored"), m_player->settingsRestored()},
            {QStringLiteral("activeProxyRevision"), static_cast<qint64>(m_player->activeProxyRevision())},
            {QStringLiteral("speed"), m_player->speed()},
            {QStringLiteral("activeAudioTrack"), m_player->activeAudioTrack()},
            {QStringLiteral("activeSubtitleTrack"), m_player->activeSubtitleTrack()},
            {QStringLiteral("shaderPreset"), m_player->shaderPreset()},
            {QStringLiteral("aspectMode"), m_player->aspectMode()},
            {QStringLiteral("subFont"), m_player->subFont()},
            {QStringLiteral("toneMode"), m_player->toneMode()},
            {QStringLiteral("toneLiftFactor"), m_player->toneLiftFactor()},
        };
    }

    return QJsonObject{{QStringLiteral("ok"), false}, {QStringLiteral("error"), QStringLiteral("Unknown method: ") + method}};
}

} // namespace luma
