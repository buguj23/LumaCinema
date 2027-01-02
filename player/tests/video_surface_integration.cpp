#define GL_GLEXT_PROTOTYPES 1
#include "display/VideoViewportItem.hpp"
#include "video/MpvRenderPolicy.hpp"

#include <mpv/client.h>

#include <QDir>
#include <QDebug>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QThread>
#include <GL/gl.h>

#include <atomic>
#include <cmath>
#include <functional>
#include <memory>
#include <stdexcept>
#include <utility>

namespace {

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

void requireMpv(int result) {
    if (result < 0) throw std::runtime_error(mpv_error_string(result));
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

class PollutedVideoViewport final : public luma::VideoViewportItem {
public:
    using luma::VideoViewportItem::VideoViewportItem;
    std::atomic<unsigned int> pollutedFrames{0};

protected:
    QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *data) override {
        glEnable(GL_CULL_FACE);
        glCullFace(GL_FRONT_AND_BACK);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, 1, 1);
        glEnable(GL_DEPTH_TEST);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ZERO, GL_ZERO);
        pollutedFrames.fetch_add(1, std::memory_order_relaxed);
        return VideoViewportItem::updatePaintNode(oldNode, data);
    }
};

bool isCalibrationImage(const QImage &image) {
    if (image.isNull() || image.width() < 64 || image.height() < 64) return false;
    const int topY = image.height() / 4;
    const int botY = (image.height() * 3) / 4;
    const QColor topRef = image.pixelColor(image.width() / 2, topY);
    const QColor botRef = image.pixelColor(image.width() / 2, botY);
    if (topRef.red() < 160 || topRef.green() < 160 || topRef.blue() < 160) return false;
    if (botRef.red() > 95 || botRef.green() > 95 || botRef.blue() > 95) return false;
    if (topRef.red() - botRef.red() < 80) return false;
    for (int column = image.width() / 4; column < (image.width() * 3) / 4; column += 8) {
        const QColor tp = image.pixelColor(column, topY);
        const QColor bp = image.pixelColor(column, botY);
        if (tp.alpha() != 255 || bp.alpha() != 255) return false;
        if (std::abs(tp.red() - topRef.red()) > 10 || std::abs(bp.red() - botRef.red()) > 10) return false;
    }
    return true;
}

int openFdCount() {
    return QDir(QStringLiteral("/proc/self/fd"))
        .entryList(QDir::AllEntries | QDir::NoDotAndDotDot)
        .size();
}

void writeCalibrationVideo(const QString &path) {
    QFile file(path);
    require(file.open(QIODevice::WriteOnly), "Cannot create real YUV4MPEG fixture");
    const QByteArray header("YUV4MPEG2 W192 H128 F24:1 Ip A1:1 C420jpeg\n");
    require(file.write(header) == header.size(), "Cannot write video header");
    // Top half bright (Y=210), bottom half dark (Y=45) so vertical inversion fails immediately.
    const QByteArray frame = QByteArray("FRAME\n")
        + QByteArray(192 * 64, char(210))
        + QByteArray(192 * 64, char(45))
        + QByteArray(192 * 128 / 2, char(128));
    for (int index = 0; index < 24; ++index) {
        require(file.write(frame) == frame.size(), "Cannot write video frame");
    }
    require(file.flush(), "Cannot flush video fixture");
}

void verifySurface(QQuickWindow &window, PollutedVideoViewport &surface, const QString &output) {
    QImage capture;
    const bool calibrated = waitUntil([&] {
        surface.requestFrameUpdate();
        capture = window.grabWindow();
        return isCalibrationImage(capture);
    });
    if (!capture.isNull()) {
        require(capture.save(output + QStringLiteral("/calibration.png")), "Cannot save pixel evidence");
        qInfo() << "[surface regression] calibration center"
                << capture.pixelColor(capture.width() / 2, capture.height() / 2);
    }
    require(calibrated, "Actual libmpv calibration pixels are absent or corrupted");

    for (bool postEnabled : {false, true}) {
        surface.setPostEnabled(postEnabled);
        require(waitUntil([&] {
            surface.requestFrameUpdate();
            return isCalibrationImage(window.grabWindow());
        }), "Post-material transition corrupted the paused frame");
        const auto before = surface.stats();
        for (int repaint = 0; repaint < 10; ++repaint) {
            const auto reuseBefore = surface.stats().reusedRenderFrames;
            surface.requestFrameUpdate();
            require(waitUntil([&] {
                capture = window.grabWindow();
                return surface.stats().reusedRenderFrames > reuseBefore;
            }), "Paused repaint did not reuse the actual surface");
            require(isCalibrationImage(capture), "Inherited GL state damaged a paused repaint");
        }
        const auto after = surface.stats();
        require(after.presentedFrames == before.presentedFrames, "Paused UI repaint rerendered libmpv");
        require(after.reusedRenderFrames >= before.reusedRenderFrames + 10, "Missing reuse telemetry");
        require(after.renderFailures == 0 && after.lastRenderError.isEmpty(), "libmpv render failed");
        qInfo() << "[surface regression] post" << postEnabled
                << "rendered" << after.presentedFrames << "reused" << after.reusedRenderFrames;
    }

    for (const QSize size : {QSize(256, 160), QSize(128, 96), QSize(192, 128)}) {
        const auto beforeResize = surface.stats().presentedFrames;
        window.resize(size);
        surface.setSize(QSizeF(size));
        const bool resized = waitUntil([&] {
            surface.requestFrameUpdate();
            capture = window.grabWindow();
            const auto stats = surface.stats();
            return stats.presentedFrames > beforeResize
                && stats.surfacePixelSize == size && isCalibrationImage(capture);
        });
        require(capture.save(output + QStringLiteral("/resized-%1x%2.png")
            .arg(size.width()).arg(size.height())), "Cannot save resize evidence");
        const auto resizedStats = surface.stats();
        qInfo() << "[surface regression] resize" << capture.size()
                << resizedStats.surfacePixelSize << "rendered" << resizedStats.presentedFrames
                << "before" << beforeResize << "failures" << resizedStats.renderFailures
                << resizedStats.lastRenderError;
        require(resized, "Paused resize did not produce a valid new surface");
    }

    // 6-step Niri/Hyprland rapid paused column-width resize sequence with FD leak check.
    constexpr int kMaxFdGrowth = 4;
    const int fdBefore = openFdCount();
    int rapidStep = 0;
    for (const QSize size : {QSize(1280, 800), QSize(960, 800), QSize(640, 800),
                             QSize(1440, 800), QSize(800, 600), QSize(1280, 800)}) {
        ++rapidStep;
        const auto beforeResize = surface.stats().presentedFrames;
        window.resize(size);
        surface.setSize(QSizeF(size));
        const bool resized = waitUntil([&] {
            surface.requestFrameUpdate();
            capture = window.grabWindow();
            const auto stats = surface.stats();
            return stats.presentedFrames > beforeResize
                && stats.surfacePixelSize == size
                && capture.size() == size
                && isCalibrationImage(capture);
        });
        require(capture.save(output + QStringLiteral("/rapid-step%1-%2x%3.png")
            .arg(rapidStep).arg(size.width()).arg(size.height())), "Cannot save rapid resize evidence");
        const auto resizedStats = surface.stats();
        qInfo() << "[surface regression] rapid step" << rapidStep << capture.size()
                << resizedStats.surfacePixelSize << "failures" << resizedStats.renderFailures
                << "deviceLost" << resizedStats.deviceLostCount
                << resizedStats.lastRenderError;
        require(resized, "Rapid paused column-width resize did not produce calibrated pixels at exact target size");
        require(resizedStats.surfacePixelSize == size && capture.size() == size,
                "Rapid paused resize dimensions mismatch");
        require(resizedStats.renderFailures == 0, "Rapid paused resize incurred render failures");
        require(resizedStats.deviceLostCount == 0, "Rapid paused resize incurred RHI/Vulkan device loss");
        require(resizedStats.lastRenderError.isEmpty(), "Rapid paused resize reported a render error");
    }
    const int fdAfter = openFdCount();
    qInfo() << "[surface regression] rapid paused resize FD count:" << fdBefore << "->" << fdAfter;
    require(fdAfter <= fdBefore + kMaxFdGrowth,
            "Rapid paused column-width resize leaked file descriptors");

    require(surface.pollutedFrames.load(std::memory_order_relaxed) >= 20, "State pollution hook did not run");
}

}

int main(int argc, char **argv) {
    QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    QGuiApplication app(argc, argv);
    try {
        const QString output = argc > 1 ? QString::fromLocal8Bit(argv[1])
                                        : QStringLiteral("video-surface-evidence");
        require(QDir().mkpath(output), "Cannot create evidence directory");
        QTemporaryDir fixture;
        require(fixture.isValid(), "Cannot create fixture directory");
        const QString videoPath = fixture.filePath(QStringLiteral("calibration.y4m"));
        writeCalibrationVideo(videoPath);
        std::unique_ptr<mpv_handle, decltype(&mpv_terminate_destroy)> mpv(mpv_create(), mpv_terminate_destroy);
        require(bool(mpv), "mpv_create failed");
        for (const auto &[name, value] : {
                 std::pair{"config", "no"}, {"vo", "libmpv"}, {"ao", "null"},
                 {"hwdec", "no"}, {"pause", "yes"}, {"keep-open", "yes"},
                 {"idle", "yes"}, {"terminal", "no"}, {"osd-level", "0"}}) {
            requireMpv(mpv_set_option_string(mpv.get(), name, value));
        }
        requireMpv(mpv_set_option_string(mpv.get(), "scale", luma::kEmbeddedScalingKernel));
        requireMpv(mpv_set_option_string(mpv.get(), "cscale", luma::kEmbeddedChromaScalingKernel));
        requireMpv(mpv_set_option_string(mpv.get(), "dscale", luma::kEmbeddedDownscalingKernel));
        requireMpv(mpv_set_option_string(mpv.get(), "correct-downscaling", "no"));
        requireMpv(mpv_initialize(mpv.get()));
        QQuickWindow window;
        window.setPersistentSceneGraph(false);
        window.setPersistentGraphics(false);
        window.setColor(Qt::magenta);
        window.resize(192, 128);
        auto *surface = new PollutedVideoViewport(window.contentItem());
        surface->setSize(QSizeF(192, 128));
        window.show();
        for (int i = 0; i < 3; ++i) {
            surface->requestFrameUpdate();
            (void)window.grabWindow();
            QCoreApplication::processEvents();
        }
        require(!surface->renderReady(), "VideoStageNode must not initialize render context while mpv handle is null");
        require(surface->stats().presentedFrames == 0, "VideoStageNode must not present frames while mpv handle is null");
        surface->attachMpvHandle(mpv.get());
        require(waitUntil([&] { return surface->renderReady(); }), "Render context did not initialize");
        const QByteArray encodedPath = QFile::encodeName(videoPath);
        const char *command[] = {"loadfile", encodedPath.constData(), nullptr};
        requireMpv(mpv_command(mpv.get(), command));
        verifySurface(window, *surface, output);
        qInfo() << "[surface regression] real pixels, poisoned state, paused reuse and resize passed";
        return 0;
    } catch (const std::exception &error) {
        qCritical() << "[surface regression]" << error.what();
        return 1;
    }
}
