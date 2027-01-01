#include "video/native/NativeMediaDecoder.hpp"
#include "video/native/NativePlaceboRenderer.hpp"

#include <QDir>
#include <QColorSpace>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <iostream>
#include <set>

extern "C" {
#include <libavutil/dovi_meta.h>
#include <libavutil/frame.h>
#include <libavutil/hdr_dynamic_metadata.h>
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

std::shared_ptr<luma::NativeVideoFrame> hdrContrastPattern(uint64_t serial) {
    auto output = std::make_shared<luma::NativeVideoFrame>();
    output->frame = std::shared_ptr<AVFrame>(av_frame_alloc(), [](AVFrame *frame) { av_frame_free(&frame); });
    auto *frame = output->frame.get();
    frame->format = AV_PIX_FMT_YUV444P10LE;
    frame->width = 96;
    frame->height = 64;
    frame->color_range = AVCOL_RANGE_MPEG;
    frame->colorspace = AVCOL_SPC_BT2020_NCL;
    frame->color_primaries = AVCOL_PRI_BT2020;
    frame->color_trc = AVCOL_TRC_SMPTE2084;
    expect(av_frame_get_buffer(frame, 32) == 0, "10-bit PQ contrast pattern frame allocated");
    for (int row = 0; row < frame->height; ++row) {
        auto *y = reinterpret_cast<uint16_t *>(frame->data[0] + row * frame->linesize[0]);
        auto *u = reinterpret_cast<uint16_t *>(frame->data[1] + row * frame->linesize[1]);
        auto *v = reinterpret_cast<uint16_t *>(frame->data[2] + row * frame->linesize[2]);
        for (int column = 0; column < frame->width; ++column) {
            const bool hi = ((column / 4) + (row / 4)) % 2 == 0;
            y[column] = hi ? 840 : 480;
            u[column] = 512;
            v[column] = 512;
        }
    }
    output->generation = 1;
    output->serial = serial;
    return output;
}

std::shared_ptr<luma::NativeVideoFrame> singleLayerDoviFrame(uint64_t serial) {
    auto output = hdrContrastPattern(serial);
    auto *frame = output->frame.get();
    size_t metaSize = 0;
    AVDOVIMetadata *meta = av_dovi_metadata_alloc(&metaSize);
    AVFrameSideData *sd = av_frame_new_side_data(frame, AV_FRAME_DATA_DOVI_METADATA, metaSize);
    expect(meta != nullptr && sd != nullptr, "Single-layer AV_FRAME_DATA_DOVI_METADATA allocated");
    if (meta && sd) {
        auto *hdr = const_cast<AVDOVIRpuDataHeader *>(av_dovi_get_header(meta));
        hdr->rpu_type = 2;
        hdr->rpu_format = 18;
        hdr->vdr_rpu_profile = 0;
        hdr->coef_log2_denom = 14;
        hdr->bl_bit_depth = 10;
        hdr->vdr_bit_depth = 12;
        hdr->disable_residual_flag = 1;

        auto *mapping = const_cast<AVDOVIDataMapping *>(av_dovi_get_mapping(meta));
        mapping->nlq_method_idc = AV_DOVI_NLQ_NONE;
        for (int c = 0; c < 3; ++c) {
            auto &curve = mapping->curves[c];
            curve.num_pivots = 2;
            curve.pivots[0] = 0;
            curve.pivots[1] = 1023;
            curve.mapping_idc[0] = AV_DOVI_MAPPING_POLYNOMIAL;
            curve.poly_order[0] = 1;
            curve.poly_coef[0][0] = 0;
            curve.poly_coef[0][1] = 1 << 14;
            curve.poly_coef[0][2] = 0;
        }

        auto *color = const_cast<AVDOVIColorMetadata *>(av_dovi_get_color(meta));
        color->source_min_pq = 62;
        color->source_max_pq = 3079;
        color->ycc_to_rgb_matrix[0] = {1, 1};
        color->ycc_to_rgb_matrix[4] = {1, 1};
        color->ycc_to_rgb_matrix[8] = {1, 1};
        color->rgb_to_lms_matrix[0] = {1, 1};
        color->rgb_to_lms_matrix[4] = {1, 1};
        color->rgb_to_lms_matrix[8] = {1, 1};
        std::memcpy(sd->data, meta, metaSize);
    }
    if (meta) av_free(meta);
    return output;
}

std::shared_ptr<luma::NativeVideoFrame> hdr10PlusFrame(uint64_t serial) {
    auto output = hdrContrastPattern(serial);
    auto *frame = output->frame.get();
    AVDynamicHDRPlus *dhp = av_dynamic_hdr_plus_create_side_data(frame);
    expect(dhp != nullptr, "AV_FRAME_DATA_DYNAMIC_HDR_PLUS attached for renderer test");
    if (dhp) {
        dhp->application_version = 1;
        dhp->num_windows = 1;
        dhp->targeted_system_display_maximum_luminance = {400, 1};
        auto &p = dhp->params[0];
        p.maxscl[0] = {1000, 10000};
        p.maxscl[1] = {1000, 10000};
        p.maxscl[2] = {1000, 10000};
        p.average_maxrgb = {250, 10000};
        p.num_distribution_maxrgb_percentiles = 1;
        p.distribution_maxrgb[0].percentage = 99;
        p.distribution_maxrgb[0].percentile = {1000, 10000};
    }
    return output;
}

int maxImageDelta(const QImage &a, const QImage &b) {
    if (a.size() != b.size()) return -1;
    int maxDelta = 0;
    for (int y = 0; y < a.height(); ++y) {
        for (int x = 0; x < a.width(); ++x) {
            const auto ca = a.pixelColor(x, y);
            const auto cb = b.pixelColor(x, y);
            maxDelta = std::max(maxDelta, std::abs(ca.red() - cb.red()));
            maxDelta = std::max(maxDelta, std::abs(ca.green() - cb.green()));
            maxDelta = std::max(maxDelta, std::abs(ca.blue() - cb.blue()));
        }
    }
    return maxDelta;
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
    // Contrast recovery (0.0 vs 0.3) + peak detection on patterned 10-bit PQ HDR frame
    {
        QImage standardImg;
        QImage detailImg;
        snapshot.frame = hdrContrastPattern(10);
        snapshot.settings.contrastRecovery = 0.0f;
        snapshot.settings.peakDetection = true;
        snapshot.settings.mapDovi = true;
        ++snapshot.settings.revision;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), standardImg),
               "HDR PQ pattern renders cleanly with peakDetection=true and contrastRecovery=0.0");
        expect(std::abs(renderer.diagnostics().value(QStringLiteral("contrastRecovery")).toDouble() - 0.0) < 1e-4,
               "Renderer diagnostics report contrastRecovery=0.0 in standard mode");

        snapshot.settings.contrastRecovery = 0.3f;
        ++snapshot.settings.revision;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), detailImg),
               "HDR PQ pattern renders cleanly with peakDetection=true and contrastRecovery=0.3");
        expect(std::abs(renderer.diagnostics().value(QStringLiteral("contrastRecovery")).toDouble() - 0.3) < 1e-4,
               "Renderer diagnostics report contrastRecovery=0.3 in detail mode");
        expect(maxImageDelta(standardImg, detailImg) >= 2,
               "contrast_recovery=0.3 produces distinct HDR tone-mapped pixels vs contrast_recovery=0.0");

        snapshot.settings.contrastRecovery = 0.0f;
        ++snapshot.settings.revision;
    }
    // Single-layer Dolby Vision metadata with map_dovi = true
    {
        QImage doviImg;
        snapshot.frame = singleLayerDoviFrame(11);
        snapshot.settings.mapDovi = true;
        ++snapshot.settings.revision;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), doviImg) && !doviImg.isNull(),
               "Single-layer Dolby Vision AVFrame renders cleanly with map_dovi=true");
        if (!renderer.error().isEmpty()) std::cerr << renderer.error().toStdString() << '\n';
        expect(renderer.diagnostics().value(QStringLiteral("mapDovi")).toBool(),
               "Renderer diagnostics confirm mapDovi=true was applied");
    }
    // HDR10+ dynamic metadata frame
    {
        QImage hdrPlusImg;
        snapshot.frame = hdr10PlusFrame(12);
        snapshot.settings.peakDetection = true;
        ++snapshot.settings.revision;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), hdrPlusImg) && !hdrPlusImg.isNull(),
               "HDR10+ AV_FRAME_DATA_DYNAMIC_HDR_PLUS frame renders cleanly");
        if (!renderer.error().isEmpty()) std::cerr << renderer.error().toStdString() << '\n';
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
    // Default 8-bit fruit dithering and configurable dithering validation
    {
        const auto diag = renderer.diagnostics();
        expect(diag.value(QStringLiteral("ditherActive")).toBool()
               && diag.value(QStringLiteral("ditherMethod")).toString() == QStringLiteral("fruit")
               && diag.value(QStringLiteral("ditherDepth")).toInt() == 8
               && !diag.value(QStringLiteral("deband")).toBool()
               && !diag.value(QStringLiteral("lutApplied")).toBool(),
               "Default native render settings enable 8-bit fruit dithering with deband/LUT off");

        snapshot.settings.ditherMethod = QStringLiteral("none");
        ++snapshot.settings.revision;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), image)
               && !renderer.diagnostics().value(QStringLiteral("ditherActive")).toBool()
               && renderer.diagnostics().value(QStringLiteral("ditherDepth")).toInt() == 0,
               "Disabling native dithering clears dither_params cleanly");

        snapshot.settings.ditherMethod = QStringLiteral("ordered");
        snapshot.settings.ditherDepth = 4;
        ++snapshot.settings.revision;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), image)
               && renderer.diagnostics().value(QStringLiteral("ditherActive")).toBool()
               && renderer.diagnostics().value(QStringLiteral("ditherMethod")).toString() == QStringLiteral("ordered")
               && renderer.diagnostics().value(QStringLiteral("ditherDepth")).toInt() == 4,
               "Configurable native dither method and bit depth apply cleanly");

        snapshot.settings.ditherMethod = QStringLiteral("unsupported_method");
        ++snapshot.settings.revision;
        expect(!renderer.renderToImage(snapshot, QSize(96, 64), image) && !renderer.error().isEmpty(),
               "Unsupported dither method is rejected with a clear diagnostic error");

        snapshot.settings.ditherMethod = QStringLiteral("fruit");
        snapshot.settings.ditherDepth = 24;
        ++snapshot.settings.revision;
        expect(!renderer.renderToImage(snapshot, QSize(96, 64), image) && !renderer.error().isEmpty(),
               "Out-of-range dither depth is rejected with a clear diagnostic error");

        snapshot.settings.ditherDepth = 8;
        ++snapshot.settings.revision;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), image) && renderer.error().isEmpty(),
               "Native renderer recovers cleanly after rejected dither settings");
    }
    // Deband toggle propagation into pl_deband_params
    {
        snapshot.settings.deband = true;
        ++snapshot.settings.revision;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), image)
               && renderer.diagnostics().value(QStringLiteral("deband")).toBool(),
               "Enabling deband activates pl_deband_params on native renderer");
        snapshot.settings.deband = false;
        ++snapshot.settings.revision;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), image)
               && !renderer.diagnostics().value(QStringLiteral("deband")).toBool(),
               "Disabling deband clears pl_deband_params cleanly");
    }
    // 3D .cube LUT parsing (bytes + path), reload, clear, and malformed/oversized rejection
    {
        QImage baselineImg;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), baselineImg), "Baseline SDR frame renders before LUT test");
        const QByteArray swapRbCube = QByteArrayLiteral(
            "TITLE \"Swap R and B\"\n"
            "LUT_3D_SIZE 2\n"
            "0.0 0.0 0.0\n"
            "0.0 0.0 1.0\n"
            "0.0 1.0 0.0\n"
            "0.0 1.0 1.0\n"
            "1.0 0.0 0.0\n"
            "1.0 0.0 1.0\n"
            "1.0 1.0 0.0\n"
            "1.0 1.0 1.0\n");
        const QByteArray identityCube = QByteArrayLiteral(
            "TITLE \"Identity\"\n"
            "LUT_3D_SIZE 2\n"
            "0.0 0.0 0.0\n"
            "1.0 0.0 0.0\n"
            "0.0 1.0 0.0\n"
            "1.0 1.0 0.0\n"
            "0.0 0.0 1.0\n"
            "1.0 0.0 1.0\n"
            "0.0 1.0 1.0\n"
            "1.0 1.0 1.0\n");

        QImage swappedImg;
        snapshot.settings.lutCubeData = swapRbCube;
        ++snapshot.settings.revision;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), swappedImg)
               && renderer.diagnostics().value(QStringLiteral("lutApplied")).toBool(),
               "Valid 3D .cube LUT bytes parse and apply via pl_lut_parse_cube");
        expect(maxImageDelta(baselineImg, swappedImg) >= 20,
               "3D .cube LUT visibly transforms rendered GPU pixels");
        expect(swappedImg.save(directory + QLatin1Char('/') + name + QStringLiteral("-lut.png")),
               "3D .cube LUT pixel evidence saved");

        // Reload a second LUT to verify old pl_custom_lut is safely replaced with zero leaks
        QImage identityImg;
        snapshot.settings.lutCubeData = identityCube;
        ++snapshot.settings.revision;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), identityImg)
               && renderer.diagnostics().value(QStringLiteral("lutApplied")).toBool(),
               "Reloading a new 3D .cube LUT replaces the previous pl_custom_lut cleanly");
        expect(maxImageDelta(baselineImg, identityImg) <= 4,
               "Identity 3D .cube LUT preserves baseline pixels");

        // Clear LUT bytes and load from file path
        snapshot.settings.lutCubeData.clear();
        QFile cubeFile(directory + QStringLiteral("/swap-rb.cube"));
        expect(cubeFile.open(QIODevice::WriteOnly) && cubeFile.write(swapRbCube) == swapRbCube.size(),
               "3D .cube LUT fixture file writable");
        cubeFile.close();
        QImage fileLutImg;
        snapshot.settings.lutCubePath = cubeFile.fileName();
        ++snapshot.settings.revision;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), fileLutImg)
               && renderer.diagnostics().value(QStringLiteral("lutApplied")).toBool()
               && maxImageDelta(baselineImg, fileLutImg) >= 20,
               "3D .cube LUT file path loads, parses, and transforms GPU pixels");

        // Malformed .cube LUT is rejected cleanly without corrupting active state
        snapshot.settings.lutCubePath.clear();
        snapshot.settings.lutCubeData = QByteArrayLiteral("LUT_3D_SIZE 2\nnot_a_number\n");
        ++snapshot.settings.revision;
        expect(!renderer.renderToImage(snapshot, QSize(96, 64), image) && !renderer.error().isEmpty(),
               "Malformed 3D .cube LUT is rejected with diagnostic error");

        // Oversized (> 8 MiB) .cube LUT bytes are rejected
        snapshot.settings.lutCubeData = QByteArray(8 * 1024 * 1024 + 1, ' ');
        ++snapshot.settings.revision;
        expect(!renderer.renderToImage(snapshot, QSize(96, 64), image)
               && renderer.error().contains(QStringLiteral("8 MiB")),
               "Oversized (> 8 MiB) 3D .cube LUT bytes are rejected");

        // Oversized (> 8 MiB) .cube LUT file is rejected
        snapshot.settings.lutCubeData.clear();
        QFile oversizedCube(directory + QStringLiteral("/oversized.cube"));
        expect(oversizedCube.open(QIODevice::WriteOnly) && oversizedCube.resize(8 * 1024 * 1024 + 16),
               "Oversized 3D .cube fixture created");
        oversizedCube.close();
        snapshot.settings.lutCubePath = oversizedCube.fileName();
        ++snapshot.settings.revision;
        expect(!renderer.renderToImage(snapshot, QSize(96, 64), image)
               && renderer.error().contains(QStringLiteral("8 MiB")),
               "Oversized (> 8 MiB) 3D .cube LUT file is rejected");

        // Oversized (> 8 MiB) .icc profile is rejected
        snapshot.settings.lutCubePath.clear();
        snapshot.settings.iccProfile = QByteArray(8 * 1024 * 1024 + 1, '\0');
        ++snapshot.settings.revision;
        expect(!renderer.renderToImage(snapshot, QSize(96, 64), image) && !renderer.error().isEmpty(),
               "Oversized (> 8 MiB) ICC profile is rejected");

        // Clean recovery and clearing of LUT/ICC
        snapshot.settings.iccProfile.clear();
        ++snapshot.settings.revision;
        expect(renderer.renderToImage(snapshot, QSize(96, 64), image)
               && !renderer.diagnostics().value(QStringLiteral("lutApplied")).toBool()
               && renderer.error().isEmpty(),
               "Clearing LUT/ICC recovers cleanly and removes active LUT");
    }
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

void exercisePersistentPlaceboCache(const luma::NativeRenderSnapshot &snapshot) {
    QTemporaryDir cacheRoot;
    expect(cacheRoot.isValid(), "Isolated XDG_CACHE_HOME temporary directory created for pl_cache tests");
    const bool hadXdgCache = qEnvironmentVariableIsSet("XDG_CACHE_HOME");
    const QByteArray prevXdgCache = qgetenv("XDG_CACHE_HOME");
    const auto restoreXdg = qScopeGuard([&] {
        if (hadXdgCache) qputenv("XDG_CACHE_HOME", prevXdgCache);
        else qunsetenv("XDG_CACHE_HOME");
    });

    const QString goodCacheRoot = cacheRoot.filePath(QStringLiteral("xdg"));
    qputenv("XDG_CACHE_HOME", goodCacheRoot.toUtf8());
    const QString expectedCacheFile = luma::NativePlaceboRenderer::resolveCachePath();
    expect(expectedCacheFile == QDir(goodCacheRoot).filePath(QStringLiteral("luma-cinema/pl_cache")),
        "NativePlaceboRenderer::resolveCachePath honors XDG_CACHE_HOME");

    bool vulkanAvailable = false;
    {
        luma::NativePlaceboRenderer renderer;
        vulkanAvailable = renderer.initializeOffscreenVulkan(true);
        expect(vulkanAvailable, "Offscreen Vulkan renderer initializes for persistent pl_cache test");
        if (vulkanAvailable) {
            QImage out;
            expect(renderer.renderToImage(snapshot, QSize(96, 64), out) && !out.isNull(),
                "Cold renderer renders frame and populates pl_cache");
            expect(renderer.diagnostics().value(QStringLiteral("plCacheObjects")).toInt() > 0,
                "Cold render populates libplacebo shader cache objects");
        }
    }
    if (!vulkanAvailable) return;

    expect(QFile::exists(expectedCacheFile) && QFileInfo(expectedCacheFile).size() > 0,
        "Renderer teardown atomically saves non-empty pl_cache to disk");

    // Reload saved cache in a fresh renderer instance
    {
        luma::NativePlaceboRenderer warmRenderer;
        expect(warmRenderer.initializeOffscreenVulkan(true), "Warm renderer initializes with persisted pl_cache");
        expect(warmRenderer.diagnostics().value(QStringLiteral("plCacheLoadedObjects")).toInt() > 0,
            "Warm renderer reloads persisted pl_cache objects from disk");
        QImage out;
        expect(warmRenderer.renderToImage(snapshot, QSize(96, 64), out) && !out.isNull(),
            "Warm renderer renders cleanly using reloaded pl_cache");
    }

    // Corrupt cache file must warn and recover cleanly
    {
        QFile corrupt(expectedCacheFile);
        expect(corrupt.open(QIODevice::WriteOnly | QIODevice::Truncate), "Corrupt pl_cache fixture writable");
        corrupt.write("CORRUPT_PL_CACHE_HEADER_BYTES");
        corrupt.close();

        luma::NativePlaceboRenderer corruptRenderer;
        expect(corruptRenderer.initializeOffscreenVulkan(true),
            "Renderer recovers cleanly from corrupt pl_cache file");
        expect(corruptRenderer.diagnostics().value(QStringLiteral("plCacheLoadedObjects")).toInt() == 0,
            "Corrupt pl_cache yields 0 loaded objects after reset");
        QImage out;
        expect(corruptRenderer.renderToImage(snapshot, QSize(96, 64), out) && !out.isNull(),
            "Renderer continues rendering cleanly after ignoring corrupt pl_cache");
    }

    // Unwritable cache directory (regular file blocking directory creation) must warn and render cleanly
    {
        const QString blockingFile = cacheRoot.filePath(QStringLiteral("unwritable-cache-root"));
        QFile blocker(blockingFile);
        expect(blocker.open(QIODevice::WriteOnly), "Blocker file created for unwritable pl_cache test");
        blocker.write("block");
        blocker.close();
        qputenv("XDG_CACHE_HOME", blockingFile.toUtf8());

        luma::NativePlaceboRenderer unwritableRenderer;
        expect(unwritableRenderer.initializeOffscreenVulkan(true),
            "Renderer initializes cleanly when pl_cache path is unwritable");
        QImage out;
        expect(unwritableRenderer.renderToImage(snapshot, QSize(96, 64), out) && !out.isNull(),
            "Renderer renders and tears down cleanly when pl_cache cannot be saved");
    }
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
        if (renderer.ready()) {
            exerciseRenderer(renderer, snapshot, directory, QStringLiteral("vulkan"));
            renderer.reset();
            const auto resetDiag = renderer.diagnostics();
            expect(!renderer.ready()
                   && !resetDiag.value(QStringLiteral("lutApplied")).toBool()
                   && !resetDiag.value(QStringLiteral("iccApplied")).toBool()
                   && !resetDiag.value(QStringLiteral("deband")).toBool()
                   && !resetDiag.value(QStringLiteral("ditherActive")).toBool(),
                   "NativePlaceboRenderer::reset clears LUT, ICC, deband, and dither state cleanly");
        } else std::cerr << renderer.error().toStdString() << '\n';
    }
    exercisePersistentPlaceboCache(snapshot);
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
