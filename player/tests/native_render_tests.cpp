#include "video/native/NativeMediaDecoder.hpp"
#include "video/native/NativePlaceboRenderer.hpp"

#include <QDir>
#include <QColorSpace>
#include <QFile>
#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <iostream>
#include <set>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

namespace {
int checks = 0;
int failures = 0;
void expect(bool condition, const char *description) {
    ++checks;
    if (!condition) { ++failures; std::cerr << "FAIL: " << description << '\n'; }
}

std::shared_ptr<luma::NativeVideoFrame> decodedFixture(const QString &path) {
    QProcess process;
    QProcessEnvironment environment;
    environment.insert(QStringLiteral("PATH"), QStringLiteral("/usr/local/bin:/usr/bin:/bin"));
    process.setProcessEnvironment(environment);
    process.start(QStringLiteral("ffmpeg"), {QStringLiteral("-v"), QStringLiteral("error"),
        QStringLiteral("-nostdin"), QStringLiteral("-y"), QStringLiteral("-f"), QStringLiteral("lavfi"),
        QStringLiteral("-i"), QStringLiteral("testsrc2=size=96x64:rate=24:duration=1"),
        QStringLiteral("-c:v"), QStringLiteral("ffv1"), QStringLiteral("-threads"), QStringLiteral("1"), path});
    expect(process.waitForFinished(30000) && process.exitCode() == 0, "Native rendering fixture is real FFmpeg media");
    std::atomic<bool> cancelled{false};
    luma::NativeMediaDecoder decoder(cancelled);
    luma::MediaOpenRequest request;
    request.targetUri = path;
    expect(decoder.open(request), "Native renderer source opens through real decoder");
    auto frame = std::make_shared<luma::NativeVideoFrame>();
    luma::NativeAudioChunk audio;
    expect(decoder.next(*frame, audio) == luma::NativeMediaDecoder::Result::Video, "Native renderer receives actual decoded frame");
    frame->generation = 1;
    return frame;
}

std::shared_ptr<luma::NativeVideoFrame> hdrGradient(AVColorTransferCharacteristic transfer) {
    auto output = std::make_shared<luma::NativeVideoFrame>();
    output->frame = std::shared_ptr<AVFrame>(av_frame_alloc(), [](AVFrame *frame) { av_frame_free(&frame); });
    auto *frame = output->frame.get();
    frame->format = AV_PIX_FMT_YUV444P10LE;
    frame->width = 96;
    frame->height = 64;
    frame->color_range = AVCOL_RANGE_MPEG;
    frame->colorspace = AVCOL_SPC_BT2020_NCL;
    frame->color_primaries = AVCOL_PRI_BT2020;
    frame->color_trc = transfer;
    expect(av_frame_get_buffer(frame, 32) == 0, "10-bit HDR gradient frame allocated");
    for (int plane = 0; plane < 3; ++plane) {
        for (int row = 0; row < frame->height; ++row) {
            auto *pixels = reinterpret_cast<uint16_t *>(frame->data[plane] + row * frame->linesize[plane]);
            for (int column = 0; column < frame->width; ++column) pixels[column] = plane == 0 ? 64 + column * 876 / 95 : 512;
        }
    }
    output->generation = 1;
    output->serial = transfer == AVCOL_TRC_SMPTE2084 ? 2 : 3;
    return output;
}

void verifyPixels(const QImage &image) {
    expect(!image.isNull() && image.size() == QSize(96, 64), "Native rendered image has real dimensions");
    if (image.isNull()) return;
    std::set<QRgb> colors;
    int nonBlack = 0;
    for (int row = 0; row < image.height(); ++row) {
        for (int column = 0; column < image.width(); ++column) {
            const auto pixel = image.pixel(column, row);
            colors.insert(pixel & 0xffffffU);
            if (qRed(pixel) + qGreen(pixel) + qBlue(pixel) > 16) ++nonBlack;
        }
    }
    expect(colors.size() > 32, "Native pixels contain real pattern, not a stub/solid surface");
    expect(nonBlack > image.width() * image.height() / 2, "Native surface is not black");
}

void exerciseRenderer(luma::NativePlaceboRenderer &renderer, const luma::NativeRenderSnapshot &original,
                      const QString &directory, const QString &name) {
    auto snapshot = original;
    QImage image;
    expect(renderer.renderToImage(snapshot, QSize(96, 64), image), "Native libplacebo renders decoded SDR frame");
    if (!renderer.error().isEmpty()) std::cerr << renderer.error().toStdString() << '\n';
    expect(!renderer.lastFrameZeroCopyImport()
        && !renderer.diagnostics().value(QStringLiteral("zeroCopyImport")).toBool(),
        "Software-uploaded AVFrame never claims zero-copy DMA-BUF import");
    verifyPixels(image);
    expect(image.save(directory + QLatin1Char('/') + name + QStringLiteral("-sdr.png")), "SDR evidence saved");
    for (const auto transfer : {AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67}) {
        snapshot.frame = hdrGradient(transfer);
        expect(renderer.renderToImage(snapshot, QSize(96, 64), image), "Native libplacebo tone-maps real 10-bit HDR frame");
        if (image.isNull()) continue;
        int previous = -1;
        for (int column = 2; column < image.width() - 2; ++column) {
            const auto color = image.pixelColor(column, 32);
            expect(color.red() + 4 >= previous, "PQ/HLG output gradient remains monotonic");
            expect(std::abs(color.red() - color.green()) < 6 && std::abs(color.green() - color.blue()) < 6,
                   "HDR neutral gradient does not acquire false color");
            previous = color.red();
        }
        expect(image.pixelColor(2, 32).red() < 40 && image.pixelColor(93, 32).red() > 200, "HDR tone map retains dark and bright endpoints");
        expect(image.save(directory + QLatin1Char('/') + name + (transfer == AVCOL_TRC_SMPTE2084
            ? QStringLiteral("-pq.png") : QStringLiteral("-hlg.png"))), "HDR pixel evidence saved");
    }
    snapshot = original;
    expect(renderer.renderToImage(snapshot, QSize(128, 72), image) && image.size() == QSize(128, 72),
           "Paused source can be rendered at a new surface size");
    QFile shader(directory + QStringLiteral("/red.glsl"));
    expect(shader.open(QIODevice::WriteOnly), "Native shader fixture writable");
    shader.write("//!HOOK MAIN\n//!BIND HOOKED\nvec4 hook() { return vec4(1.0, 0.0, 0.0, 1.0); }\n");
    shader.close();
    snapshot.settings.shaderPaths = {shader.fileName()};
    ++snapshot.settings.revision;
    expect(renderer.renderToImage(snapshot, QSize(96, 64), image), "Native custom shader compiles and executes");
    const auto red = image.pixelColor(40, 32);
    expect(red.red() > 200 && red.green() < 25 && red.blue() < 25, "Shader changes actual native GPU pixels");
    expect(renderer.diagnostics().value(QStringLiteral("shaderHookCount")).toInt() == 1, "Only successfully parsed executable shader hook reported");
    snapshot.settings.shaderPaths.clear();
    snapshot.settings.iccProfile = QByteArray("invalid ICC profile");
    ++snapshot.settings.revision;
    expect(!renderer.renderToImage(snapshot, QSize(96, 64), image) && !renderer.error().isEmpty(), "Invalid ICC cannot pretend to be applied");
    snapshot.settings.iccProfile.clear();
    ++snapshot.settings.revision;
    expect(renderer.renderToImage(snapshot, QSize(96, 64), image), "Native renderer recovers after rejected color configuration");
    expect(renderer.error().isEmpty(), "Successful native recovery clears the previous diagnostic error");
    snapshot.settings.iccProfile = QColorSpace(QColorSpace::SRgb).iccProfile();
    ++snapshot.settings.revision;
    expect(!snapshot.settings.iccProfile.isEmpty() && renderer.renderToImage(snapshot, QSize(96, 64), image),
           "Native display ICC profile is actually parsed and rendered");
    expect(renderer.diagnostics().value(QStringLiteral("iccApplied")).toBool(), "Native ICC activation reflects a real libplacebo ICC object");
    snapshot.settings.iccProfile.clear();
    ++snapshot.settings.revision;
    expect(renderer.renderToImage(snapshot, QSize(96, 64), image)
           && !renderer.diagnostics().value(QStringLiteral("iccApplied")).toBool(), "Clearing native ICC removes the active transform");
    auto subtitled = std::make_shared<luma::NativeVideoFrame>(*original.frame);
    ++subtitled->serial;
    subtitled->subtitle = QImage(12, 12, QImage::Format_RGBA8888_Premultiplied);
    subtitled->subtitle.fill(Qt::white);
    subtitled->subtitleRect = QRect(30, 25, 12, 12);
    snapshot.frame = subtitled;
    expect(renderer.renderToImage(snapshot, QSize(96, 64), image), "Native subtitle bitmap is composited by libplacebo");
    const auto white = image.pixelColor(36, 31);
    expect(white.red() > 235 && white.green() > 235 && white.blue() > 235, "Native subtitle overlay changes actual GPU pixels");
    snapshot.generation = 2;
    expect(!renderer.renderToImage(snapshot, QSize(96, 64), image), "Stale generation never reaches GPU rendering");
}
}

int main(int argc, char **argv) {
    QGuiApplication application(argc, argv);
    QTemporaryDir temporary;
    const QString directory = argc > 1 ? QString::fromLocal8Bit(argv[1]) : temporary.path();
    expect(QDir().mkpath(directory), "Native pixel evidence directory exists");
    luma::NativeRenderSnapshot snapshot;
    snapshot.active = true;
    snapshot.generation = 1;
    snapshot.frame = decodedFixture(directory + QStringLiteral("/source.mkv"));
    {
        luma::NativePlaceboRenderer renderer;
        expect(renderer.initializeOffscreenVulkan(true), "Actual headless Vulkan/libplacebo device initializes");
        if (renderer.ready()) exerciseRenderer(renderer, snapshot, directory, QStringLiteral("vulkan"));
        else std::cerr << renderer.error().toStdString() << '\n';
    }
    QOpenGLContext context;
    expect(context.create(), "Actual OpenGL context initializes");
    QOffscreenSurface surface;
    surface.setFormat(context.format());
    surface.create();
    expect(context.makeCurrent(&surface), "OpenGL context becomes current");
    {
        luma::NativePlaceboRenderer renderer;
        expect(renderer.initializeOpenGl(), "Actual OpenGL/libplacebo renderer initializes");
        if (renderer.ready()) {
            exerciseRenderer(renderer, snapshot, directory, QStringLiteral("opengl"));
            QOpenGLFramebufferObject framebuffer(QSize(96, 64));
            expect(renderer.renderToGlFramebuffer(snapshot, framebuffer.handle(), framebuffer.texture(), QSize(96, 64), GL_RGBA8),
                   "Native libplacebo renders directly to caller-owned OpenGL FBO");
            verifyPixels(framebuffer.toImage());
        } else std::cerr << renderer.error().toStdString() << '\n';
    }
    context.doneCurrent();
    std::cout << checks - failures << '/' << checks << " native render checks passed\n";
    return failures == 0 ? 0 : 1;
}
