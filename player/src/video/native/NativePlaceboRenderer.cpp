#include "NativePlaceboRenderer.hpp"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QSaveFile>
#include <QScopeGuard>
#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <vector>

extern "C" {
#include <libavutil/pixdesc.h>
#include <libplacebo/cache.h>
#include <libplacebo/filters.h>
#include <libplacebo/opengl.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/dithering.h>
#include <libplacebo/shaders/lut.h>
#include <libplacebo/shaders/sampling.h>
#define PL_LIBAV_IMPLEMENTATION 0
#include <libplacebo/utils/libav.h>
}

namespace luma {

struct NativePlaceboRenderer::State {
    State() {
        pl_log_params parameters{};
        parameters.log_cb = logMessage;
        parameters.log_priv = this;
        parameters.log_level = PL_LOG_WARN;
        log = pl_log_create(PL_API_VER, &parameters);
    }
    ~State() {
        clearGraphics();
        if (log) pl_log_destroy(&log);
    }
    static void logMessage(void *opaque, pl_log_level level, const char *message) {
        if (level <= PL_LOG_ERR) static_cast<State *>(opaque)->fail(QString::fromUtf8(message));
    }
    static pl_voidfunc_t getGlProc(const char *name) {
        const auto *context = QOpenGLContext::currentContext();
        return context ? reinterpret_cast<pl_voidfunc_t>(context->getProcAddress(name)) : nullptr;
    }
    bool fail(const QString &message) {
        std::lock_guard lock(errorMutex);
        lastError = message.left(512);
        return false;
    }
    QString error() const {
        std::lock_guard lock(errorMutex);
        return lastError;
    }
    void clearError() {
        std::lock_guard lock(errorMutex);
        lastError.clear();
    }
    void saveAndDestroyCache() {
        if (gpu && cache) {
            pl_gpu_set_cache(gpu, nullptr);
        }
        if (!cache) return;
        const size_t totalBytes = pl_cache_save(cache, nullptr, 0);
        const int objectCount = pl_cache_objects(cache);
        if (totalBytes > 0 && objectCount > 0 && !cachePath.isEmpty()) {
            const QString parentDir = QFileInfo(cachePath).absolutePath();
            if (!QDir().mkpath(parentDir)) {
                qWarning().noquote() << "[LumaCinema NativePlacebo] Unable to create pl_cache directory:" << parentDir;
            } else {
                std::vector<uint8_t> buffer(totalBytes);
                const size_t written = pl_cache_save(cache, buffer.data(), buffer.size());
                QSaveFile saveFile(cachePath);
                if (!saveFile.open(QIODevice::WriteOnly)) {
                    qWarning().noquote() << "[LumaCinema NativePlacebo] Unable to open pl_cache for atomic write:"
                                         << cachePath << saveFile.errorString();
                } else {
                    const qint64 n = saveFile.write(reinterpret_cast<const char *>(buffer.data()),
                                                    static_cast<qint64>(std::min(written, buffer.size())));
                    if (n != static_cast<qint64>(std::min(written, buffer.size())) || !saveFile.commit()) {
                        qWarning().noquote() << "[LumaCinema NativePlacebo] Failed to commit pl_cache:"
                                             << cachePath << saveFile.errorString();
                        saveFile.cancelWriting();
                    }
                }
            }
        }
        pl_cache_destroy(&cache);
        cacheLoadedObjects = 0;
    }
    void clearGraphics() {
        if (gpu) {
            if (mapped) pl_unmap_avframe(gpu, &source);
            mapped = false;
            for (auto &hook : hooks) pl_mpv_user_shader_destroy(&hook);
            hooks.clear();
            if (renderer) pl_renderer_destroy(&renderer);
            pl_icc_close(&targetIcc);
            pl_lut_free(&customLut);
            for (auto &texture : sourceTextures) pl_tex_destroy(gpu, &texture);
            pl_tex_destroy(gpu, &subtitleTexture);
            pl_tex_destroy(gpu, &glTarget);
            pl_tex_destroy(gpu, &downloadTarget);
        }
        saveAndDestroyCache();
        pl_icc_close(&targetIcc);
        pl_lut_free(&customLut);
        if (gl) pl_opengl_destroy(&gl);
        if (ownedVulkan) pl_vulkan_destroy(&ownedVulkan);
        sharedVulkan.reset();
        offscreenDp4aSupported = false;
        gpu = nullptr;
        source = {};
        renderParameters = {};
        debandParams = pl_deband_default_params;
        ditherParams = pl_dither_default_params;
        appliedDitherMethod = QStringLiteral("fruit");
        appliedDitherDepth = 8;
        generation = serial = settingsRevision = 0;
        mappedDovi = false;
        settingsApplied = false;
        lastFrameZeroCopyImport = false;
        lastFramePixelFormat.clear();
        retained.reset();
    }
    bool setupRenderer() {
        if (!gpu) return fail(QStringLiteral("Native libplacebo GPU unavailable"));
        constexpr size_t kMaxCacheObjectBytes = 16 * 1024 * 1024;
        constexpr size_t kMaxCacheTotalBytes = 64 * 1024 * 1024;
        pl_cache_params cacheParams = pl_cache_default_params;
        cacheParams.log = log;
        cacheParams.max_object_size = kMaxCacheObjectBytes;
        cacheParams.max_total_size = kMaxCacheTotalBytes;
        cache = pl_cache_create(&cacheParams);
        cachePath = NativePlaceboRenderer::resolveCachePath();
        cacheLoadedObjects = 0;
        if (cache) {
            if (QFile::exists(cachePath)) {
                QFile file(cachePath);
                if (!file.open(QIODevice::ReadOnly)) {
                    qWarning().noquote() << "[LumaCinema NativePlacebo] Unable to read pl_cache:"
                                         << cachePath << file.errorString();
                } else {
                    const QByteArray bytes = file.read(static_cast<qint64>(kMaxCacheTotalBytes + 1));
                    if (bytes.isEmpty() || static_cast<size_t>(bytes.size()) > kMaxCacheTotalBytes) {
                        qWarning().noquote() << "[LumaCinema NativePlacebo] Ignoring empty/oversized pl_cache:" << cachePath;
                    } else {
                        const int loaded = pl_cache_load(
                            cache,
                            reinterpret_cast<const uint8_t *>(bytes.constData()),
                            static_cast<size_t>(bytes.size()));
                        if (loaded < 0) {
                            qWarning().noquote() << "[LumaCinema NativePlacebo] Ignoring corrupt pl_cache:" << cachePath;
                            pl_cache_reset(cache);
                        } else {
                            cacheLoadedObjects = loaded;
                        }
                    }
                }
            }
            pl_gpu_set_cache(gpu, cache);
        }
        renderer = pl_renderer_create(log, gpu);
        if (!renderer) {
            saveAndDestroyCache();
            return fail(QStringLiteral("Native libplacebo renderer creation failed: %1").arg(error()));
        }
        return true;
    }
    bool applySettings(const NativeRenderSettings &settings) {
        constexpr qsizetype kMaxColorAssetBytes = 8 * 1024 * 1024;
        if (settingsRevision == settings.revision && settingsApplied) return true;
        if (settings.shaderPaths.size() > 16 || settings.iccProfile.size() > kMaxColorAssetBytes)
            return fail(QStringLiteral("Native shader/ICC budget exceeded"));
        if (settings.lutCubeData.size() > kMaxColorAssetBytes)
            return fail(QStringLiteral("Native 3D .cube LUT exceeds 8 MiB size limit"));
        if (settings.ditherDepth < 0 || settings.ditherDepth > 16)
            return fail(QStringLiteral("Native dither depth %1 is outside supported range (0..16)").arg(settings.ditherDepth));
        const QString ditherNorm = settings.ditherMethod.trimmed().toLower();
        bool candidateDitherEnabled = true;
        pl_dither_method candidateDitherMethod = PL_DITHER_BLUE_NOISE;
        QString candidateDitherName = QStringLiteral("fruit");
        if (ditherNorm.isEmpty() || ditherNorm == QLatin1String("fruit")
            || ditherNorm == QLatin1String("blue_noise") || ditherNorm == QLatin1String("blue-noise")) {
            candidateDitherMethod = PL_DITHER_BLUE_NOISE;
            candidateDitherName = QStringLiteral("fruit");
        } else if (ditherNorm == QLatin1String("ordered")
                   || ditherNorm == QLatin1String("ordered_lut") || ditherNorm == QLatin1String("ordered-lut")) {
            candidateDitherMethod = PL_DITHER_ORDERED_LUT;
            candidateDitherName = QStringLiteral("ordered");
        } else if (ditherNorm == QLatin1String("ordered_fixed") || ditherNorm == QLatin1String("ordered-fixed")) {
            candidateDitherMethod = PL_DITHER_ORDERED_FIXED;
            candidateDitherName = QStringLiteral("ordered_fixed");
        } else if (ditherNorm == QLatin1String("white_noise") || ditherNorm == QLatin1String("white-noise")
                   || ditherNorm == QLatin1String("white")) {
            candidateDitherMethod = PL_DITHER_WHITE_NOISE;
            candidateDitherName = QStringLiteral("white_noise");
        } else if (ditherNorm == QLatin1String("no") || ditherNorm == QLatin1String("none")
                   || ditherNorm == QLatin1String("off")) {
            candidateDitherEnabled = false;
            candidateDitherName = QStringLiteral("none");
        } else {
            return fail(QStringLiteral("Native dither method '%1' is unsupported").arg(settings.ditherMethod));
        }
        const auto *tone = pl_find_tone_map_function(settings.toneMapping.toUtf8().constData());
        const auto *gamut = pl_find_gamut_map_function(settings.gamutMapping.toUtf8().constData());
        if (!tone || !gamut) return fail(QStringLiteral("Native tone/gamut mapping algorithm unavailable"));
        std::vector<const pl_hook *> candidateHooks;
        const auto discard = qScopeGuard([&candidateHooks] {
            for (auto &hook : candidateHooks) pl_mpv_user_shader_destroy(&hook);
        });
        pl_icc_object candidateIcc = nullptr;
        const auto discardIcc = qScopeGuard([&candidateIcc] { pl_icc_close(&candidateIcc); });
        pl_custom_lut *candidateLut = nullptr;
        const auto discardLut = qScopeGuard([&candidateLut] { pl_lut_free(&candidateLut); });
        QByteArray candidateIccBytes = settings.iccProfile;
        QByteArray candidateLutBytes = settings.lutCubeData;
        if (candidateLutBytes.isEmpty() && !settings.lutCubePath.isEmpty()) {
            QFile lutFile(settings.lutCubePath);
            if (!lutFile.open(QIODevice::ReadOnly))
                return fail(QStringLiteral("Native 3D .cube LUT file could not be opened"));
            if (lutFile.size() > kMaxColorAssetBytes)
                return fail(QStringLiteral("Native 3D .cube LUT exceeds 8 MiB size limit"));
            candidateLutBytes = lutFile.read(kMaxColorAssetBytes + 1);
            if (candidateLutBytes.size() > kMaxColorAssetBytes)
                return fail(QStringLiteral("Native 3D .cube LUT exceeds 8 MiB size limit"));
        }
        size_t shaderBytes = 0;
        for (const auto &path : settings.shaderPaths) {
            QFile shader(path);
            if (!shader.open(QIODevice::ReadOnly) || shader.size() > 1024 * 1024)
                return fail(QStringLiteral("Native shader read/size validation failed"));
            const QByteArray content = shader.read(1024 * 1024 + 1);
            shaderBytes += static_cast<size_t>(content.size());
            if (shaderBytes > 4 * 1024 * 1024) return fail(QStringLiteral("Native shader chain exceeds 4 MiB"));
            const auto *hook = pl_mpv_user_shader_parse(gpu, content.constData(), static_cast<size_t>(content.size()));
            if (!hook) return fail(QStringLiteral("Native libplacebo shader parsing failed"));
            if (hook->stages == 0) {
                auto *emptyHook = hook;
                pl_mpv_user_shader_destroy(&emptyHook);
                return fail(QStringLiteral("Native shader contains no executable hook stages"));
            }
            candidateHooks.push_back(hook);
        }
        if (!candidateIccBytes.isEmpty()) {
            pl_icc_profile profile{};
            profile.data = candidateIccBytes.constData();
            profile.len = static_cast<size_t>(candidateIccBytes.size());
            pl_icc_profile_compute_signature(&profile);
            if (!pl_icc_update(log, &candidateIcc, &profile, nullptr))
                return fail(QStringLiteral("Native display ICC profile parsing/support failed"));
        }
        if (!candidateLutBytes.isEmpty()) {
            candidateLut = pl_lut_parse_cube(log, candidateLutBytes.constData(), static_cast<size_t>(candidateLutBytes.size()));
            if (!candidateLut)
                return fail(QStringLiteral("Native 3D .cube LUT parsing failed"));
        }
        for (auto &hook : hooks) pl_mpv_user_shader_destroy(&hook);
        hooks.swap(candidateHooks);
        pl_icc_close(&targetIcc);
        std::swap(targetIcc, candidateIcc);
        iccBytes = std::move(candidateIccBytes);
        pl_lut_free(&customLut);
        std::swap(customLut, candidateLut);
        colorMapping = pl_color_map_default_params;
        colorMapping.tone_mapping_function = tone;
        colorMapping.gamut_mapping = gamut;
        colorMapping.contrast_recovery = std::isfinite(settings.contrastRecovery)
            ? std::clamp(settings.contrastRecovery, 0.0f, 3.0f) : 0.0f;
        peakDetect = pl_peak_detect_default_params;
        debandParams = pl_deband_default_params;
        ditherParams = pl_dither_default_params;
        ditherParams.method = candidateDitherMethod;
        appliedDitherMethod = candidateDitherName;
        appliedDitherDepth = candidateDitherEnabled ? settings.ditherDepth : 0;
        const bool dynamicToneMapping = (tone != &pl_tone_map_clip);
        const bool canPeakDetect = gpu && gpu->glsl.compute && gpu->glsl.max_shmem_size > 0 && gpu->limits.max_ssbo_size > 0;
        renderParameters = pl_render_default_params;
        renderParameters.upscaler = &pl_filter_ewa_lanczos;
        renderParameters.downscaler = &pl_filter_hermite;
        renderParameters.disable_linear_scaling = !settings.linearDownscaling;
        renderParameters.deband_params = settings.deband ? &debandParams : nullptr;
        renderParameters.dither_params = candidateDitherEnabled ? &ditherParams : nullptr;
        renderParameters.color_map_params = &colorMapping;
        renderParameters.peak_detect_params = (settings.peakDetection && dynamicToneMapping && canPeakDetect)
            ? &peakDetect : nullptr;
        renderParameters.lut = customLut;
        renderParameters.lut_type = customLut ? PL_LUT_NATIVE : PL_LUT_UNKNOWN;
        renderParameters.hooks = hooks.data();
        renderParameters.num_hooks = static_cast<int>(hooks.size());
        settingsRevision = settings.revision;
        settingsApplied = true;
        pl_renderer_flush_cache(renderer);
        pl_renderer_reset_errors(renderer, nullptr);
        return true;
    }
    bool mapFrame(const NativeRenderSnapshot &snapshot) {
        if (!snapshot.active || !snapshot.frame || !snapshot.frame->frame
            || snapshot.generation != snapshot.frame->generation)
            return fail(QStringLiteral("Native renderer received inactive/stale frame"));
        if (mapped && generation == snapshot.generation && serial == snapshot.frame->serial
            && mappedDovi == snapshot.settings.mapDovi) return true;
        if (mapped) pl_unmap_avframe(gpu, &source);
        mapped = false;
        retained.reset();
        source = {};
        if (generation != snapshot.generation) pl_renderer_flush_cache(renderer);
        const AVFrame *avFrame = snapshot.frame->frame.get();
        const bool isDmaBufImport = avFrame->format == AV_PIX_FMT_VAAPI || avFrame->format == AV_PIX_FMT_DRM_PRIME;
        const bool isVulkanZeroCopy = avFrame->format == AV_PIX_FMT_VULKAN;
        if (isDmaBufImport && !(gpu->import_caps.tex & PL_HANDLE_DMA_BUF)) {
            lastFrameZeroCopyImport = false;
            return fail(QStringLiteral("Native libplacebo GPU lacks DMA-BUF texture import capability"));
        }
        if (isVulkanZeroCopy && !pl_vulkan_get(gpu)) {
            lastFrameZeroCopyImport = false;
            return fail(QStringLiteral("Native libplacebo GPU is not backed by Vulkan for AV_PIX_FMT_VULKAN wrap"));
        }
        pl_avframe_params parameters{};
        parameters.frame = avFrame;
        parameters.tex = (isDmaBufImport || isVulkanZeroCopy) ? nullptr : sourceTextures.data();
        parameters.map_dovi = snapshot.settings.mapDovi;
        if (!pl_map_avframe_ex(gpu, &source, &parameters)) {
            lastFrameZeroCopyImport = false;
            return fail(isVulkanZeroCopy
                ? QStringLiteral("Native libplacebo Vulkan Video zero-copy wrap failed")
                : (isDmaBufImport
                    ? QStringLiteral("Native libplacebo VA-API DMA-BUF zero-copy import failed")
                    : QStringLiteral("Native libplacebo AVFrame upload/format mapping failed")));
        }
        mapped = true;
        mappedDovi = snapshot.settings.mapDovi;
        bool zeroCopy = false;
        if (isVulkanZeroCopy) {
            zeroCopy = source.num_planes > 0;
            for (int plane = 0; plane < source.num_planes; ++plane) {
                const pl_tex tex = source.planes[plane].texture;
                if (!tex || tex == sourceTextures[static_cast<size_t>(plane)]) {
                    zeroCopy = false;
                    break;
                }
            }
            if (!zeroCopy) {
                pl_unmap_avframe(gpu, &source);
                mapped = false;
                source = {};
                lastFrameZeroCopyImport = false;
                return fail(QStringLiteral("Native libplacebo Vulkan Video frame did not wrap zero-copy VkImage planes"));
            }
        } else if (isDmaBufImport) {
            zeroCopy = source.num_planes > 0;
            for (int plane = 0; plane < source.num_planes; ++plane) {
                const pl_tex tex = source.planes[plane].texture;
                if (!tex || tex->params.import_handle != PL_HANDLE_DMA_BUF
                    || tex == sourceTextures[static_cast<size_t>(plane)]) {
                    zeroCopy = false;
                    break;
                }
            }
            if (!zeroCopy) {
                pl_unmap_avframe(gpu, &source);
                mapped = false;
                source = {};
                lastFrameZeroCopyImport = false;
                return fail(QStringLiteral("Native libplacebo VA-API frame did not import via zero-copy DMA-BUF"));
            }
        }
        lastFrameZeroCopyImport = zeroCopy;
        if (const char *pixFmtName = av_get_pix_fmt_name(static_cast<AVPixelFormat>(avFrame->format))) {
            lastFramePixelFormat = QString::fromLatin1(pixFmtName);
        } else {
            lastFramePixelFormat.clear();
        }
        if (!pl_color_transfer_is_hdr(source.color.transfer) && source.color.hdr.max_luma == 0.0f)
            source.color.hdr.max_luma = 100.0f;
        retained = snapshot.frame;
        source.overlays = nullptr;
        source.num_overlays = 0;
        if (!snapshot.frame->subtitle.isNull()) {
            const auto &bitmap = snapshot.frame->subtitle;
            const auto format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 0,
                static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
            if (!format || format->texel_size != 4) return fail(QStringLiteral("Native subtitle RGBA texture format unavailable"));
            pl_tex_params textureParameters{};
            textureParameters.w = bitmap.width();
            textureParameters.h = bitmap.height();
            textureParameters.format = format;
            textureParameters.sampleable = true;
            textureParameters.host_writable = true;
            if (!pl_tex_recreate(gpu, &subtitleTexture, &textureParameters))
                return fail(QStringLiteral("Native subtitle GPU allocation failed"));
            pl_tex_transfer_params upload{};
            upload.tex = subtitleTexture;
            upload.row_pitch = static_cast<size_t>(bitmap.bytesPerLine());
            upload.ptr = const_cast<uchar *>(bitmap.constBits());
            if (!pl_tex_upload(gpu, &upload)) return fail(QStringLiteral("Native subtitle GPU upload failed"));
            overlay = {};
            overlay.tex = subtitleTexture;
            overlay.mode = PL_OVERLAY_NORMAL;
            overlay.coords = PL_OVERLAY_COORDS_SRC_FRAME;
            overlay.repr = pl_color_repr_rgb;
            overlay.repr.alpha = PL_ALPHA_PREMULTIPLIED;
            overlay.color = pl_color_space_srgb;
            overlayPart = {};
            overlayPart.src = {0, 0, static_cast<float>(bitmap.width()), static_cast<float>(bitmap.height())};
            const auto &rectangle = snapshot.frame->subtitleRect;
            overlayPart.dst = {static_cast<float>(rectangle.x()), static_cast<float>(rectangle.y()),
                static_cast<float>(rectangle.x() + rectangle.width()), static_cast<float>(rectangle.y() + rectangle.height())};
            overlay.parts = &overlayPart;
            overlay.num_parts = 1;
            source.overlays = &overlay;
            source.num_overlays = 1;
        }
        generation = snapshot.generation;
        serial = snapshot.frame->serial;
        return true;
    }
    bool render(const NativeRenderSnapshot &snapshot, pl_tex texture) {
        if (!renderer || !gpu || !texture) return fail(QStringLiteral("Native render target unavailable"));
        if (!applySettings(snapshot.settings) || !mapFrame(snapshot)) return false;
        pl_frame target{};
        target.num_planes = 1;
        target.planes[0].texture = texture;
        target.planes[0].components = 4;
        for (int component = 0; component < 4; ++component) target.planes[0].component_mapping[component] = component;
        target.repr = pl_color_repr_rgb;
        if (renderParameters.dither_params && appliedDitherDepth > 0) {
            target.repr.bits.color_depth = appliedDitherDepth;
        }
        target.color = pl_color_space_bt709;
        target.color.hdr.max_luma = (std::isfinite(snapshot.settings.targetMaxLuma) && snapshot.settings.targetMaxLuma > 0.0f)
            ? snapshot.settings.targetMaxLuma : 100.0f;
        switch (snapshot.settings.targetColorSpace) {
        case NativeTargetColorSpace::SdrBt709:
            appliedOutputColorSpace = QStringLiteral("bt709_bt1886_100nits");
            appliedHdrScanout = false;
            break;
        case NativeTargetColorSpace::SdrDisplayP3:
            target.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
            target.color.transfer = PL_COLOR_TRC_BT_1886;
            appliedOutputColorSpace = QStringLiteral("display_p3_bt1886");
            appliedHdrScanout = false;
            break;
        case NativeTargetColorSpace::Hdr10Pq:
            target.color = pl_color_space_hdr10;
            if (snapshot.settings.targetMaxLuma > 100.0f) target.color.hdr.max_luma = snapshot.settings.targetMaxLuma;
            appliedOutputColorSpace = QStringLiteral("bt2020_pq_hdr10");
            appliedHdrScanout = snapshot.settings.hdrScanoutActive;
            break;
        case NativeTargetColorSpace::HdrHlg:
            target.color = pl_color_space_bt2020_hlg;
            if (snapshot.settings.targetMaxLuma > 100.0f) target.color.hdr.max_luma = snapshot.settings.targetMaxLuma;
            appliedOutputColorSpace = QStringLiteral("bt2020_hlg");
            appliedHdrScanout = snapshot.settings.hdrScanoutActive;
            break;
        }
        target.crop = {0, 0, static_cast<float>(texture->params.w), static_cast<float>(texture->params.h)};
        target.icc = appliedHdrScanout ? nullptr : targetIcc;
        if (!pl_render_image(renderer, &source, &target, &renderParameters))
            return fail(QStringLiteral("Native libplacebo render failed: %1").arg(error()));
        const auto errors = pl_renderer_get_errors(renderer);
        if (errors.errors != PL_RENDER_ERR_NONE)
            return fail(QStringLiteral("Native libplacebo disabled render stages (mask %1)").arg(static_cast<int>(errors.errors)));
        ++renderedFrames;
        clearError();
        return true;
    }

    pl_log log = nullptr;
    pl_gpu gpu = nullptr;
    pl_cache cache = nullptr;
    pl_opengl gl = nullptr;
    pl_vulkan ownedVulkan = nullptr;
    std::shared_ptr<NativeVulkanContext> sharedVulkan;
    NativeVulkanFeatureChain offscreenFeatureChain;
    pl_renderer renderer = nullptr;
    QString cachePath;
    int cacheLoadedObjects = 0;
    bool offscreenDp4aSupported = false;
    pl_icc_object targetIcc = nullptr;
    pl_custom_lut *customLut = nullptr;
    std::array<pl_tex, 4> sourceTextures{};
    pl_tex subtitleTexture = nullptr;
    pl_tex glTarget = nullptr;
    pl_tex downloadTarget = nullptr;
    pl_frame source{};
    pl_overlay overlay{};
    pl_overlay_part overlayPart{};
    pl_color_map_params colorMapping{};
    pl_peak_detect_params peakDetect = pl_peak_detect_default_params;
    pl_deband_params debandParams = pl_deband_default_params;
    pl_dither_params ditherParams = pl_dither_default_params;
    pl_render_params renderParameters{};
    std::vector<const pl_hook *> hooks;
    QByteArray iccBytes;
    QString appliedDitherMethod = QStringLiteral("fruit");
    int appliedDitherDepth = 8;
    std::shared_ptr<const NativeVideoFrame> retained;
    mutable std::mutex errorMutex;
    QString lastError;
    uint64_t generation = 0;
    uint64_t serial = 0;
    uint64_t settingsRevision = 0;
    uint64_t renderedFrames = 0;
    unsigned int glTargetTexture = 0;
    unsigned int glTargetFramebuffer = 0;
    bool mapped = false;
    bool mappedDovi = false;
    bool settingsApplied = false;
    bool lastFrameZeroCopyImport = false;
    bool appliedHdrScanout = false;
    QString appliedOutputColorSpace = QStringLiteral("bt709_bt1886_100nits");
    QString lastFramePixelFormat;
};

NativePlaceboRenderer::NativePlaceboRenderer() : m_state(std::make_unique<State>()) {}
NativePlaceboRenderer::~NativePlaceboRenderer() = default;

QString NativePlaceboRenderer::resolveCachePath() {
    const QString xdgCache = qEnvironmentVariable("XDG_CACHE_HOME").trimmed();
    QString baseDir;
    if (!xdgCache.isEmpty()) {
        baseDir = xdgCache;
    } else {
        const QString home = qEnvironmentVariable("HOME").trimmed();
        baseDir = !home.isEmpty()
            ? QDir(home).filePath(QStringLiteral(".cache"))
            : QDir::homePath() + QStringLiteral("/.cache");
    }
    return QDir(baseDir).filePath(QStringLiteral("luma-cinema/pl_cache"));
}

bool NativePlaceboRenderer::initializeOpenGl() {
    auto &state = *m_state;
    if (state.renderer) return state.gl != nullptr;
    const auto *context = QOpenGLContext::currentContext();
    if (!context) return state.fail(QStringLiteral("Native OpenGL context not current"));
    const auto *rendererName = context->functions()->glGetString(GL_RENDERER);
    const QByteArray name = rendererName ? QByteArray(reinterpret_cast<const char *>(rendererName)).toLower() : QByteArray();
    pl_opengl_params parameters = pl_opengl_default_params;
    parameters.get_proc_addr = State::getGlProc;
    parameters.allow_software = name.contains("llvmpipe") || name.contains("softpipe") || name.contains("software");
    state.gl = pl_opengl_create(state.log, &parameters);
    state.gpu = state.gl ? state.gl->gpu : nullptr;
    return state.setupRenderer();
}

bool NativePlaceboRenderer::initializeVulkan(std::shared_ptr<NativeVulkanContext> context) {
    auto &state = *m_state;
    if (state.renderer) return state.sharedVulkan == context;
    if (!context || !context->ready()) return state.fail(QStringLiteral("Native shared Vulkan device unavailable"));
    state.sharedVulkan = std::move(context);
    state.gpu = state.sharedVulkan->gpu();
    return state.setupRenderer();
}

bool NativePlaceboRenderer::initializeOffscreenVulkan(bool allowSoftware) {
    auto &state = *m_state;
    if (state.renderer) return state.ownedVulkan != nullptr;
    static const char *const kOffscreenExtensions[] = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
#ifdef VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME
        VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME,
#endif
    };
    state.offscreenFeatureChain = NativeVulkanFeatureChain{};
    state.offscreenFeatureChain.hasVk13 = true;
    state.offscreenFeatureChain.vk13.synchronization2 = VK_TRUE;
    state.offscreenFeatureChain.vk13.shaderIntegerDotProduct = VK_TRUE;
    state.offscreenFeatureChain.relink();

    pl_vulkan_params parameters = pl_vulkan_default_params;
    parameters.allow_software = allowSoftware;
    parameters.async_compute = false;
    parameters.async_transfer = false;
    parameters.queue_count = 1;
    parameters.opt_extensions = kOffscreenExtensions;
    parameters.num_opt_extensions = static_cast<int>(std::size(kOffscreenExtensions));
    parameters.features = &state.offscreenFeatureChain.features2;
    state.ownedVulkan = pl_vulkan_create(state.log, &parameters);
    if (!state.ownedVulkan) {
        // Fall back cleanly on Vulkan 1.2-only drivers that reject the 1.3 feature struct.
        state.clearError();
        parameters.features = nullptr;
        state.ownedVulkan = pl_vulkan_create(state.log, &parameters);
    }
    state.offscreenDp4aSupported = state.ownedVulkan
        && NativeVulkanContext::isLogicalDp4aEnabled(state.ownedVulkan->features);
    state.gpu = state.ownedVulkan ? state.ownedVulkan->gpu : nullptr;
    return state.setupRenderer();
}

bool NativePlaceboRenderer::ready() const { return m_state->renderer && m_state->gpu; }
bool NativePlaceboRenderer::isVulkan() const { return m_state->sharedVulkan || m_state->ownedVulkan; }
pl_gpu NativePlaceboRenderer::gpu() const { return m_state->gpu; }
QString NativePlaceboRenderer::error() const { return m_state->error(); }
bool NativePlaceboRenderer::lastFrameZeroCopyImport() const { return m_state->lastFrameZeroCopyImport; }
void NativePlaceboRenderer::reset() { m_state = std::make_unique<State>(); }
void NativePlaceboRenderer::invalidateTargets() {
    if (!m_state->gpu) return;
    pl_tex_destroy(m_state->gpu, &m_state->glTarget);
    pl_tex_destroy(m_state->gpu, &m_state->downloadTarget);
}
bool NativePlaceboRenderer::renderToTexture(const NativeRenderSnapshot &snapshot, pl_tex target) { return m_state->render(snapshot, target); }

bool NativePlaceboRenderer::renderToGlFramebuffer(const NativeRenderSnapshot &snapshot, unsigned int framebuffer,
                                                 unsigned int texture, const QSize &size, int internalFormat) {
    auto &state = *m_state;
    if (!state.gl) return state.fail(QStringLiteral("Native OpenGL renderer unavailable"));
    if (!state.glTarget || state.glTargetTexture != texture || state.glTargetFramebuffer != framebuffer
        || state.glTarget->params.w != size.width() || state.glTarget->params.h != size.height()) {
        pl_tex_destroy(state.gpu, &state.glTarget);
        pl_opengl_wrap_params parameters{};
        parameters.texture = texture;
        parameters.framebuffer = framebuffer;
        parameters.width = size.width();
        parameters.height = size.height();
        parameters.target = GL_TEXTURE_2D;
        parameters.iformat = internalFormat;
        state.glTarget = pl_opengl_wrap(state.gpu, &parameters);
        state.glTargetTexture = texture;
        state.glTargetFramebuffer = framebuffer;
        if (!state.glTarget) return state.fail(QStringLiteral("Native OpenGL target wrapping failed"));
    }
    return state.render(snapshot, state.glTarget);
}

bool NativePlaceboRenderer::renderToImage(const NativeRenderSnapshot &snapshot, const QSize &size, QImage &image) {
    auto &state = *m_state;
    if (!state.gpu || size.width() < 1 || size.height() < 1 || size.width() > 4096 || size.height() > 4096)
        return state.fail(QStringLiteral("Native readback surface outside supported limits"));
    const auto format = pl_find_fmt(state.gpu, PL_FMT_UNORM, 4, 8, 0,
        static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE | PL_FMT_CAP_SAMPLEABLE));
    if (!format || format->texel_size != 4) return state.fail(QStringLiteral("Native RGBA8 readback format unavailable"));
    pl_tex_params parameters{};
    parameters.w = size.width();
    parameters.h = size.height();
    parameters.format = format;
    parameters.renderable = true;
    parameters.sampleable = true;
    parameters.host_readable = true;
    if (!pl_tex_recreate(state.gpu, &state.downloadTarget, &parameters))
        return state.fail(QStringLiteral("Native readback target allocation failed"));
    if (!state.render(snapshot, state.downloadTarget)) return false;
    image = QImage(size, QImage::Format_RGBA8888);
    if (image.isNull()) return state.fail(QStringLiteral("Native readback image allocation failed"));
    pl_tex_transfer_params transfer{};
    transfer.tex = state.downloadTarget;
    transfer.ptr = image.bits();
    transfer.row_pitch = static_cast<size_t>(image.bytesPerLine());
    return pl_tex_download(state.gpu, &transfer) || state.fail(QStringLiteral("Native GPU pixel readback failed"));
}

QVariantMap NativePlaceboRenderer::diagnostics() const {
    const auto &state = *m_state;
    return {
        {QStringLiteral("backend"), isVulkan() ? QStringLiteral("libplacebo_vulkan") : QStringLiteral("libplacebo_opengl")},
        {QStringLiteral("ready"), ready()}, {QStringLiteral("renderedFrames"), static_cast<qulonglong>(state.renderedFrames)},
        {QStringLiteral("outputColorSpace"), state.appliedOutputColorSpace},
        {QStringLiteral("hdrScanout"), state.appliedHdrScanout}, {QStringLiteral("iccApplied"), state.targetIcc != nullptr},
        {QStringLiteral("lutApplied"), state.customLut != nullptr},
        {QStringLiteral("deband"), state.renderParameters.deband_params != nullptr},
        {QStringLiteral("ditherActive"), state.renderParameters.dither_params != nullptr},
        {QStringLiteral("ditherMethod"), state.appliedDitherMethod},
        {QStringLiteral("ditherDepth"), state.appliedDitherDepth},
        {QStringLiteral("contrastRecovery"), static_cast<double>(state.colorMapping.contrast_recovery)},
        {QStringLiteral("peakDetection"), state.renderParameters.peak_detect_params != nullptr},
        {QStringLiteral("mapDovi"), state.mappedDovi},
        {QStringLiteral("shaderHookCount"), static_cast<int>(state.hooks.size())},
        {QStringLiteral("dmaBufImportSupported"), state.gpu != nullptr && (state.gpu->import_caps.tex & PL_HANDLE_DMA_BUF) != 0},
        {QStringLiteral("dp4aSupported"), state.sharedVulkan ? state.sharedVulkan->dp4aSupported() : state.offscreenDp4aSupported},
        {QStringLiteral("plCacheObjects"), state.cache ? pl_cache_objects(state.cache) : 0},
        {QStringLiteral("plCacheLoadedObjects"), state.cacheLoadedObjects},
        {QStringLiteral("plCacheBytes"), static_cast<qulonglong>(state.cache ? pl_cache_size(state.cache) : 0)},
        {QStringLiteral("plCachePath"), state.cachePath},
        {QStringLiteral("zeroCopyImport"), state.lastFrameZeroCopyImport},
        {QStringLiteral("lastFramePixelFormat"), state.lastFramePixelFormat},
        {QStringLiteral("lastError"), state.error()},
    };
}

} // namespace luma
