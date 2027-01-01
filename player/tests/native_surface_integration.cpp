#define GL_GLEXT_PROTOTYPES 1
#include "display/VideoViewportItem.hpp"
#include "video/native/NativeMediaDecoder.hpp"
#include "video/native/NativeVideoBridge.hpp"
#include "video/native/NativeVulkanContext.hpp"

#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QProcess>
#include <QProcessEnvironment>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QThread>
#include <GL/gl.h>
#include <array>
#include <atomic>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace {
int checks = 0;
void require(bool condition, const char *message) {
    ++checks;
    if (!condition) throw std::runtime_error(message);
}
bool waitUntil(const std::function<bool()> &predicate, int timeoutMs = 15000) {
    QElapsedTimer elapsed;
    elapsed.start();
    while (elapsed.elapsed() < timeoutMs) {
        QCoreApplication::processEvents();
        if (predicate()) return true;
        QThread::msleep(5);
    }
    return false;
}

class PollutedViewport final : public luma::VideoViewportItem {
public:
    PollutedViewport(QQuickItem *parent, bool openGl) : VideoViewportItem(parent), m_openGl(openGl) {}
    std::atomic<unsigned int> synchronized{0};
protected:
    QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *data) override {
        if (m_openGl) {
            glEnable(GL_CULL_FACE);
            glCullFace(GL_FRONT_AND_BACK);
            glEnable(GL_SCISSOR_TEST);
            glScissor(0, 0, 1, 1);
            glEnable(GL_DEPTH_TEST);
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
            glEnable(GL_BLEND);
            glBlendFunc(GL_ZERO, GL_ZERO);
        }
        synchronized.fetch_add(1, std::memory_order_relaxed);
        return VideoViewportItem::updatePaintNode(oldNode, data);
    }
private:
    bool m_openGl;
};

void writeFixture(const QString &path) {
    const QString source = path + QStringLiteral(".y4m");
    QFile file(source);
    require(file.open(QIODevice::WriteOnly), "Real native YUV4MPEG fixture opens");
    const QByteArray header("YUV4MPEG2 W192 H128 F24:1 Ip A1:1 C420jpeg\n");
    require(file.write(header) == header.size(), "Fixture header is written");
    QByteArray pixels(192 * 128, Qt::Uninitialized);
    for (int row = 0; row < 128; ++row)
        for (int column = 0; column < 192; ++column)
            pixels[row * 192 + column] = static_cast<char>(48 + (row >= 64 ? 96 : 0) + (column >= 96 ? 48 : 0));
    const QByteArray frame = QByteArray("FRAME\n") + pixels + QByteArray(192 * 128 / 2, char(128));
    for (int index = 0; index < 24; ++index) require(file.write(frame) == frame.size(), "Real decoded frame is written");
    require(file.flush(), "Fixture flush succeeds");
    file.close();
    QProcess process;
    QProcessEnvironment environment;
    environment.insert(QStringLiteral("PATH"), QStringLiteral("/usr/local/bin:/usr/bin:/bin"));
    process.setProcessEnvironment(environment);
    process.start(QStringLiteral("ffmpeg"), {QStringLiteral("-v"), QStringLiteral("error"),
        QStringLiteral("-nostdin"), QStringLiteral("-y"), QStringLiteral("-i"), source,
        QStringLiteral("-c:v"), QStringLiteral("ffv1"), QStringLiteral("-threads"), QStringLiteral("1"), path});
    require(process.waitForFinished(30000) && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0,
            "Surface fixture is losslessly encoded real Matroska, not a whitelist bypass");
}

bool calibrated(const QImage &image) {
    if (image.isNull() || image.width() < 64 || image.height() < 64) return false;
    const std::array<int, 4> reference{37, 93, 149, 205};
    for (int quadrant = 0; quadrant < 4; ++quadrant) {
        const auto pixel = image.pixelColor(image.width() * (quadrant % 2 == 0 ? 1 : 3) / 4,
                                            image.height() * (quadrant < 2 ? 1 : 3) / 4);
        if (std::abs(pixel.red() - reference[static_cast<size_t>(quadrant)]) > 14
            || std::abs(pixel.red() - pixel.green()) > 5 || std::abs(pixel.green() - pixel.blue()) > 5
            || pixel.alpha() != 255) return false;
    }
    return true;
}

int openFdCount() {
    return QDir(QStringLiteral("/proc/self/fd"))
        .entryList(QDir::AllEntries | QDir::NoDotAndDotDot)
        .size();
}

std::shared_ptr<luma::NativeVideoFrame> nextFrame(luma::NativeMediaDecoder &decoder, uint64_t generation) {
    auto frame = std::make_shared<luma::NativeVideoFrame>();
    luma::NativeAudioChunk audio;
    require(decoder.next(*frame, audio) == luma::NativeMediaDecoder::Result::Video, "Native surface uses actual FFmpeg decoded frame");
    frame->generation = generation;
    return frame;
}

void probeSurface(bool openGl, bool sharedVulkan, const QString &output) {
    std::shared_ptr<luma::NativeVulkanContext> context;
    if (!openGl && sharedVulkan) context = std::make_shared<luma::NativeVulkanContext>();
    auto bridge = std::make_shared<luma::NativeVideoBridge>();
    bridge->setVulkanContext(context);
    std::atomic<int> changes{0};
    std::atomic<bool> callbackReentrant{true};
    bridge->setSurfaceCapabilityCallback([&](const luma::NativeSurfaceCapability &capability) {
        if (bridge->surfaceCapability().revision < capability.revision) callbackReentrant.store(false, std::memory_order_release);
        changes.fetch_add(1, std::memory_order_release);
    });
    QQuickWindow window;
    window.setPersistentSceneGraph(false);
    window.setPersistentGraphics(false);
    window.resize(192, 128);
    if (context) require(context->prepareForWindow(&window, {}), "Probe uses actual preinstalled libplacebo Vulkan device");
    auto *surface = new PollutedViewport(window.contentItem(), openGl);
    surface->setSize(QSizeF(192, 128));
    surface->attachNativeBridge(bridge);
    window.show();
    require(waitUntil([&] { window.grabWindow(); return surface->synchronized.load() > 0; }), "Dormant bridge is synchronized against an actual Qt window");
    require(!bridge->surfaceCapability().enabled && !bridge->surfaceCapability().probed && changes.load() == 0, "Default-off surface does not initialize or advertise native capability");
    bridge->setProbeEnabled(true);
    surface->requestFrameUpdate();
    require(waitUntil([&] { window.grabWindow(); return bridge->surfaceCapability().probed && changes.load() >= 2; }), "Opt-in runs an actual render-thread surface capability probe");
    require(callbackReentrant.load(std::memory_order_acquire), "Actual capability callback reenters the bridge outside its mutex");
    const auto capability = bridge->surfaceCapability();
    require(capability.available == (openGl || sharedVulkan), "Availability requires the real GL context or same Vulkan device/queue");
    require(!bridge->renderReady() && !bridge->snapshot().active && !bridge->snapshot().frame
        && surface->stats().presentedFrames == 0, "Probe never fabricates a playback frame or active surface");
    if (capability.available) {
        require(capability.details.value(QStringLiteral("textureImportProbed")).toBool(), "Actual native target is imported into Qt RHI and wrapped by QSG");
        require(capability.details.value(QStringLiteral("renderedFrames")).toULongLong() == 0, "Capability initialization is not reported as rendering");
        require(!capability.details.value(QStringLiteral("deviceName")).toString().isEmpty(), "Probe reports the actual graphics device");
        if (context) {
            require(capability.details.value(QStringLiteral("hardwareDevice")) == QVariant(context->hardwareDevice())
                && capability.details.value(QStringLiteral("softwareDevice")) == QVariant(context->softwareDevice()),
                "Vulkan probe reports both hardware and software device classification");
        } else {
            require(!capability.details.contains(QStringLiteral("hardwareDevice")), "OpenGL probe has no Vulkan device classification");
        }
        require(capability.kind == (openGl ? luma::VideoEngineKind::PlaceboOpenGlNative : luma::VideoEngineKind::PlaceboVulkanNative), "Probed engine identity follows actual Qt graphics API");
    } else require(capability.reason.contains(QStringLiteral("startup")), "Late Vulkan opt-in reports the shared-device startup boundary");
    QFile evidence(output + (openGl ? QStringLiteral("/probe-opengl.json")
        : sharedVulkan ? QStringLiteral("/probe-vulkan.json") : QStringLiteral("/probe-vulkan-late.json")));
    require(evidence.open(QIODevice::WriteOnly), "Actual capability evidence opens");
    require(evidence.write(QJsonDocument::fromVariant(capability.diagnostics()).toJson()) > 0, "Actual capability evidence is written");
    const auto changesBefore = changes.load();
    for (int repaint = 0; repaint < 6; ++repaint) { surface->requestFrameUpdate(); window.grabWindow(); QCoreApplication::processEvents(); }
    require(changes.load() == changesBefore, "Repeated repaint does not rerun the capability probe");
    bridge->setProbeEnabled(false);
    surface->requestFrameUpdate();
    window.grabWindow();
    require(!bridge->surfaceCapability().available && !bridge->surfaceCapability().probed, "Runtime opt-out revokes native capability without reconfiguring Qt");
    if (capability.available) {
        bridge->setProbeEnabled(true);
        surface->requestFrameUpdate();
        require(waitUntil([&] { window.grabWindow(); return bridge->surfaceCapability().available; }), "Runtime opt-in probes the current surface again");
        const auto previousRevision = bridge->surfaceCapability().revision;
        window.hide();
        window.releaseResources();
        require(waitUntil([&] { return !window.isSceneGraphInitialized(); }), "Probe resources retire before Qt device teardown");
        require(bridge->surfaceCapability().revision > previousRevision && !bridge->surfaceCapability().available, "Scenegraph invalidation revokes the old probe generation");
        window.show();
        require(waitUntil([&] { surface->requestFrameUpdate(); window.grabWindow(); return bridge->surfaceCapability().available; }), "Scenegraph rebuild obtains a new actual capability result");
    }
    bridge->setSurfaceCapabilityCallback({});
    window.hide();
    window.releaseResources();
    waitUntil([&] { return !window.isSceneGraphInitialized(); });
}

void exercise(bool openGl, const QString &path, const QString &output, bool full) {
    std::shared_ptr<luma::NativeVulkanContext> context;
    if (!openGl) context = std::make_shared<luma::NativeVulkanContext>();
    std::atomic<bool> cancelled{false};
    luma::NativeMediaDecoder decoder(cancelled);
    luma::MediaOpenRequest request;
    request.targetUri = path;
    require(decoder.open(request), "Native fixture opens");
    auto bridge = std::make_shared<luma::NativeVideoBridge>();
    bridge->setVulkanContext(context);
    bridge->reset(1, true);
    const auto firstFrame = nextFrame(decoder, 1);
    const auto firstColor = firstFrame->color().diagnostics();
    bridge->setFrame(firstFrame);
    const auto frameColorKey = QStringLiteral("sceneGraphFrameColor");
    require(!bridge->renderSettingsDiagnostics().contains(frameColorKey), "Decoded frame alone has no presentation metadata");
    std::atomic<int> failures{0};
    std::mutex errorMutex;
    QString failure;
    bridge->setFailureCallback([&](uint64_t, const QString &reason) {
        std::lock_guard lock(errorMutex);
        failure = reason;
        failures.fetch_add(1, std::memory_order_release);
    });
    QQuickWindow window;
    window.setPersistentSceneGraph(false);
    window.setPersistentGraphics(false);
    window.setColor(Qt::magenta);
    window.resize(192, 128);
    if (context) {
        const bool prepared = context->prepareForWindow(&window, {});
        if (!prepared) qCritical() << context->error();
        require(prepared, "Actual libplacebo Vulkan device is shared with Qt before initialization");
    }
    auto *surface = new PollutedViewport(window.contentItem(), openGl);
    surface->setSize(QSizeF(192, 128));
    surface->setPausedState(true);
    std::atomic<int> bridgePresented{0};
    std::atomic<int> bridgeReadyAgain{0};
    std::atomic<bool> statsBeforeReady{true};
    bridge->setPresentationCallback([&](uint64_t, uint64_t, bool freshFrame) {
        const auto seenFrames = freshFrame ? bridgePresented.fetch_add(1) + 1 : bridgePresented.load();
        if (surface->stats().presentedFrames != static_cast<uint64_t>(seenFrames) || !bridge->renderReady())
            statsBeforeReady.store(false);
        if (!freshFrame) bridgeReadyAgain.fetch_add(1);
    });
    surface->attachNativeBridge(bridge);
    std::atomic<int> presented{0};
    surface->setFramePresentedCallback([&](bool fresh) { if (fresh) presented.fetch_add(1); });
    window.show();
    QImage capture;
    const bool initial = waitUntil([&] {
        surface->requestFrameUpdate();
        capture = window.grabWindow();
        return failures.load(std::memory_order_acquire) > 0 || (bridge->renderReady() && calibrated(capture));
    });
    if (!capture.isNull()) capture.save(output + QStringLiteral("/native-initial.png"));
    { std::lock_guard lock(errorMutex); if (!failure.isEmpty()) qCritical() << failure; }
    if (!calibrated(capture) && !capture.isNull()) {
        for (int quadrant = 0; quadrant < 4; ++quadrant) qCritical() << "Native quadrant" << quadrant
            << capture.pixelColor(capture.width() * (quadrant % 2 == 0 ? 1 : 3) / 4,
                                  capture.height() * (quadrant < 2 ? 1 : 3) / 4);
    }
    require(initial && failures.load() == 0 && calibrated(capture), "Native Qt surface contains real, correctly oriented FFmpeg/libplacebo pixels");
    require(presented.load() == 1 && bridgePresented.load() == 1 && surface->stats().presentedFrames == 1, "Ready/presentation follows actual texture import");
    require(bridge->renderSettingsDiagnostics().value(frameColorKey).toMap() == firstColor,
            "Native Qt texture import publishes the decoded AVFrame color labels");
    require(statsBeforeReady.load(), "First readiness callback observes published import stats outside the bridge lock");
    require(surface->stats().rendererName == (openGl ? QStringLiteral("libplacebo_opengl") : QStringLiteral("libplacebo_vulkan")), "Native backend identity is real");
    require(surface->stats().syncMode == (openGl ? luma::InteropSyncMode::SharedOpenGlContext : luma::InteropSyncMode::SharedVulkanQueue), "Shared context/queue synchronization is explicit");
    if (full) {
        for (bool post : {false, true}) {
            surface->setPostEnabled(post);
            const auto before = surface->stats();
            for (int repaint = 0; repaint < 10; ++repaint) {
                const auto reuse = surface->stats().reusedRenderFrames;
                surface->requestFrameUpdate();
                require(waitUntil([&] { capture = window.grabWindow(); return surface->stats().reusedRenderFrames > reuse; }), "Paused native repaint reuses a surface");
                require(calibrated(capture), "Poisoned GL state/post transition retains native pixels");
            }
            require(surface->stats().presentedFrames == before.presentedFrames, "Paused repaint does not decode/render a fresh frame");
        }
        for (const QSize size : {QSize(256, 160), QSize(128, 96), QSize(192, 128)}) {
            window.resize(size);
            surface->setSize(QSizeF(size));
            require(waitUntil([&] {
                surface->requestFrameUpdate();
                capture = window.grabWindow();
                return surface->stats().surfacePixelSize == size && capture.size() == size && calibrated(capture);
            }), "Paused native resize recreates safe imported targets");
            require(surface->stats().presentedFrames == 1, "Resize does not pretend to be a new decoded frame");
            require(capture.save(output + QStringLiteral("/native-%1x%2.png").arg(size.width()).arg(size.height())), "Real resize evidence is saved");
        }
        // 6-step Niri/Hyprland rapid paused column-width resize sequence with FD leak check.
        constexpr int kMaxFdGrowth = 4;
        const int rapidFdBefore = openFdCount();
        int rapidStep = 0;
        for (const QSize size : {QSize(1280, 800), QSize(960, 800), QSize(640, 800),
                                 QSize(1440, 800), QSize(800, 600), QSize(1280, 800)}) {
            ++rapidStep;
            window.resize(size);
            surface->setSize(QSizeF(size));
            require(waitUntil([&] {
                surface->requestFrameUpdate();
                capture = window.grabWindow();
                const auto stats = surface->stats();
                return stats.surfacePixelSize == size && capture.size() == size && calibrated(capture);
            }), "Rapid paused native column-width resize produces calibrated pixels at exact target size");
            const auto stats = surface->stats();
            require(stats.surfacePixelSize == size && capture.size() == size,
                    "Rapid paused native resize dimensions match target");
            require(stats.renderFailures == 0, "Rapid paused native resize has zero render failures");
            require(stats.deviceLostCount == 0, "Rapid paused native resize has zero device loss");
            require(stats.lastRenderError.isEmpty(), "Rapid paused native resize has empty lastRenderError");
            require(stats.presentedFrames == 1, "Rapid paused native resize does not pretend to be a new decoded frame");
            require(capture.save(output + QStringLiteral("/native-rapid-step%1-%2x%3.png")
                .arg(rapidStep).arg(size.width()).arg(size.height())), "Rapid native resize evidence is saved");
        }
        const int rapidFdAfter = openFdCount();
        qInfo() << "[native surface]" << (openGl ? "OpenGL" : "Vulkan")
                << "rapid paused resize FD count:" << rapidFdBefore << "->" << rapidFdAfter;
        require(rapidFdAfter <= rapidFdBefore + kMaxFdGrowth,
                "Rapid paused native column-width resize leaks no file descriptors");
        window.resize(192, 128);
        surface->setSize(QSizeF(192, 128));
        require(waitUntil([&] {
            surface->requestFrameUpdate();
            capture = window.grabWindow();
            return surface->stats().surfacePixelSize == QSize(192, 128) && capture.size() == QSize(192, 128) && calibrated(capture);
        }), "Native surface restores baseline size after rapid paused resize sequence");
        for (int index = 1; index < 24; ++index) {
            const auto frame = nextFrame(decoder, 1);
            bridge->setFrame(frame);
            surface->requestFrameUpdate();
            require(waitUntil([&] { return bridge->renderedSerial() == frame->serial || failures.load() > 0; }), "Actual native frames advance through GPU retirement");
            require(failures.load() == 0, "Native frame ring never overwrites a busy slot");
        }
        require(surface->stats().presentedFrames == 24 && presented.load() == 24 && bridgePresented.load() == 24, "Every native decoded frame is truly imported once");
        require(decoder.seek(0.5), "Native seek changes the decoder generation");
        const auto oldFrame = bridge->snapshot().frame;
        bridge->reset(2, true);
        bridge->setFrame(oldFrame);
        require(!bridge->snapshot().frame && !bridge->renderReady(), "Seek rejects stale render-held frames");
        require(!bridge->renderSettingsDiagnostics().contains(frameColorKey), "Seek revokes the prior generation's frame color labels");
        bridge->setFrame(nextFrame(decoder, 2));
        surface->requestFrameUpdate();
        require(waitUntil([&] { return bridge->renderReady() || failures.load() > 0; }), "New generation becomes ready only after actual import");
        require(failures.load() == 0, "Seek retirement succeeds");
        require(calibrated(window.grabWindow()), "Seek keeps actual native pixels");
        const auto synchronized = surface->synchronized.load();
        QElapsedTimer idle;
        idle.start();
        while (idle.elapsed() < 120) { QCoreApplication::processEvents(); QThread::msleep(5); }
        require(surface->synchronized.load() <= synchronized + 1, "Paused native surface has no perpetual update timer");
        window.hide();
        window.releaseResources();
        require(waitUntil([&] { return !window.isSceneGraphInitialized(); }), "Native scenegraph invalidation deterministically retires resources");
        require(!bridge->renderReady(), "Invalidated scenegraph revokes import readiness");
        require(!bridge->renderSettingsDiagnostics().contains(frameColorKey), "Invalidated scenegraph revokes presented frame color labels");
        window.show();
        require(waitUntil([&] {
            surface->requestFrameUpdate();
            const auto image = window.grabWindow();
            return (bridge->renderReady() && calibrated(image)) || failures.load() > 0;
        }), "Native surface reinitializes after hide/show");
        require(failures.load() == 0, "Native reinitialization preserves ownership");
        require(surface->stats().presentedFrames == 25 && presented.load() == 25 && bridgePresented.load() == 25,
                "Reimporting the held frame after scenegraph rebuild does not publish a second presentation");
        require(bridgeReadyAgain.load() == 1 && statsBeforeReady.load(), "A rebuilt surface wakes the engine with current stats");
        luma::NativeRenderSettings invalidSettings;
        invalidSettings.shaderPaths = {output + QStringLiteral("/missing-native-shader.glsl")};
        bridge->setSettings(invalidSettings);
        surface->requestFrameUpdate();
        require(waitUntil([&] { return failures.load() > 0; }), "Native renderer failure reaches the engine bridge");
        require(!bridge->renderReady(), "A failed redraw cannot re-publish the old texture as a ready native engine");
        require(!bridge->renderSettingsDiagnostics().contains(frameColorKey), "A failed redraw revokes presented frame color labels");
        const auto failuresBefore = failures.load();
        for (int repaint = 0; repaint < 5; ++repaint) {
            surface->requestFrameUpdate();
            window.grabWindow();
            QCoreApplication::processEvents();
        }
        require(failures.load() == failuresBefore && surface->stats().renderFailures == 1, "Native failure notification is bounded once per generation");
        bridge->setSettings({});
        bridge->reset(3, true);
        require(decoder.seek(0.0), "Fresh native generation can recover after failure");
        bridge->setFrame(nextFrame(decoder, 3));
        surface->requestFrameUpdate();
        require(waitUntil([&] { return bridge->renderReady() && calibrated(window.grabWindow()); }), "Native renderer recovers only after a genuine new-generation render");
    }
    window.hide();
    window.releaseResources();
    waitUntil([&] { return !window.isSceneGraphInitialized(); });
    qInfo() << "[native surface]" << (openGl ? "OpenGL" : "Vulkan") << surface->stats().presentedFrames
            << "presented," << surface->stats().reusedRenderFrames << "reused, retirement" << surface->stats().retiredFrameSeq;
}
}

int main(int argc, char **argv) {
    const bool openGl = argc < 2 || QByteArray(argv[1]) == "opengl";
    QQuickWindow::setGraphicsApi(openGl ? QSGRendererInterface::OpenGL : QSGRendererInterface::Vulkan);
    QGuiApplication application(argc, argv);
    try {
        QTemporaryDir temporary;
        require(temporary.isValid(), "Native surface fixture directory exists");
        const QString output = argc > 2 ? QString::fromLocal8Bit(argv[2]) : temporary.path();
        require(QDir().mkpath(output), "Native surface evidence directory exists");
        const QString path = temporary.filePath(QStringLiteral("native.mkv"));
        writeFixture(path);
        probeSurface(openGl, true, output);
        if (!openGl) probeSurface(false, false, output);
        exercise(openGl, path, output, true);
        const auto descriptorCount = [] { return QDir(QStringLiteral("/proc/self/fd")).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size(); };
        const auto before = descriptorCount();
        for (int cycle = 0; cycle < 3; ++cycle) exercise(openGl, path, output, false);
        require(descriptorCount() == before, "Native Qt/GPU teardown leaks no file descriptors after warm-up");
        qInfo() << "[native surface]" << checks << "checks passed, FD" << before << "to" << descriptorCount();
        return 0;
    } catch (const std::exception &error) {
        qCritical() << "[native surface]" << error.what();
        return 1;
    }
}
