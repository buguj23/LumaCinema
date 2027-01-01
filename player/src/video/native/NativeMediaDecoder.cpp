#include "NativeMediaDecoder.hpp"
#include "NativeVulkanContext.hpp"

#include <QDebug>
#include <QFile>
#include <QCryptographicHash>
#include <QSet>
#include <QThread>
#include <QUrl>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <set>
#include <vector>
#include <new>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <ass/ass.h>
}

namespace luma {
namespace {
using SteadyClock = std::chrono::steady_clock;

struct SharedVulkanDeviceBridge {
    std::shared_ptr<NativeVulkanContext> context;
    QByteArrayList instExtStorage;
    std::vector<const char *> instExtPtrs;
    NativeVulkanFeatureChain featureChain;
};

bool hasMatchingVideoDecodeQueue(const QVector<NativeVulkanQueueFamilyInfo> &families, uint32_t requiredOp) {
    if (requiredOp == 0) return false;
#ifdef VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME
    for (const auto &fam : families) {
        if ((fam.flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) != 0
            && fam.count > 0
            && (fam.videoCodecOps & requiredOp) != 0) {
            return true;
        }
    }
#else
    (void)families;
#endif
    return false;
}

void freeSharedVulkanDevice(AVHWDeviceContext *ctx) {
    delete static_cast<SharedVulkanDeviceBridge *>(ctx->user_opaque);
    ctx->user_opaque = nullptr;
}

void lockSharedVulkanQueue(AVHWDeviceContext *ctx, uint32_t queueFamily, uint32_t queueIndex) {
    if (const auto *bridge = static_cast<const SharedVulkanDeviceBridge *>(ctx->user_opaque)) {
        if (bridge->context) bridge->context->lockQueue(queueFamily, queueIndex);
    }
}

void unlockSharedVulkanQueue(AVHWDeviceContext *ctx, uint32_t queueFamily, uint32_t queueIndex) {
    if (const auto *bridge = static_cast<const SharedVulkanDeviceBridge *>(ctx->user_opaque)) {
        if (bridge->context) bridge->context->unlockQueue(queueFamily, queueIndex);
    }
}

template <typename VkCtx>
void populateVulkanDeviceQueues(VkCtx &vkctx, const NativeVulkanContext &context, pl_vulkan vk) {
    const auto families = context.queueFamilies();
    const uint32_t supportedVideoOps = context.supportedVideoDecodeOps();
    if constexpr (requires { vkctx.qf; vkctx.nb_qf; }) {
        vkctx.nb_qf = 0;
        for (const auto &fam : families) {
            if (vkctx.nb_qf >= 64) break;
            const uint32_t alignedCount = NativeVulkanContext::clampQueueFamilyCount(fam.flags, fam.count, fam.count);
            if (alignedCount == 0) continue;
            auto &dst = vkctx.qf[vkctx.nb_qf++];
            dst.idx = static_cast<int>(fam.index);
            dst.num = static_cast<int>(alignedCount);
            dst.flags = static_cast<VkQueueFlagBits>(fam.flags);
#ifdef VK_KHR_VIDEO_QUEUE_EXTENSION_NAME
            dst.video_caps = static_cast<VkVideoCodecOperationFlagBitsKHR>(fam.videoCodecOps & supportedVideoOps);
#endif
        }
    } else if constexpr (requires { vkctx.queue_family_index; vkctx.queue_family_decode_index; }) {
        vkctx.queue_family_index = static_cast<int>(vk->queue_graphics.index);
        vkctx.nb_graphics_queues = static_cast<int>(vk->queue_graphics.count);
        vkctx.queue_family_tx_index = vk->queue_transfer.count > 0
            ? static_cast<int>(vk->queue_transfer.index) : vkctx.queue_family_index;
        vkctx.nb_tx_queues = vk->queue_transfer.count > 0
            ? static_cast<int>(vk->queue_transfer.count) : vkctx.nb_graphics_queues;
        vkctx.queue_family_comp_index = vk->queue_compute.count > 0
            ? static_cast<int>(vk->queue_compute.index) : vkctx.queue_family_index;
        vkctx.nb_comp_queues = vk->queue_compute.count > 0
            ? static_cast<int>(vk->queue_compute.count) : vkctx.nb_graphics_queues;
        vkctx.queue_family_encode_index = -1;
        vkctx.nb_encode_queues = 0;
        vkctx.queue_family_decode_index = -1;
        vkctx.nb_decode_queues = 0;
#ifdef VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME
        for (const auto &fam : families) {
            if ((fam.flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) != 0
                && fam.count > 0
                && (fam.videoCodecOps & supportedVideoOps) != 0) {
                vkctx.queue_family_decode_index = static_cast<int>(fam.index);
                vkctx.nb_decode_queues = static_cast<int>(
                    NativeVulkanContext::clampQueueFamilyCount(fam.flags, fam.count, 1));
                break;
            }
        }
#endif
    }
}

AVBufferRef *createSharedFfmpegVulkanDevice(const std::shared_ptr<NativeVulkanContext> &context, QString *errorOut) {
    if (!context || !context->ready() || !context->vulkan() || !context->vulkanVideoDecodeSupported()) {
        if (errorOut) *errorOut = QStringLiteral("Shared Vulkan Video decode context unavailable");
        return nullptr;
    }
    AVBufferRef *ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN);
    if (!ref) {
        if (errorOut) *errorOut = QStringLiteral("FFmpeg Vulkan hwdevice allocation failed");
        return nullptr;
    }
    auto *hwdev = reinterpret_cast<AVHWDeviceContext *>(ref->data);
    auto *vkctx = reinterpret_cast<AVVulkanDeviceContext *>(hwdev->hwctx);
    auto *bridge = new (std::nothrow) SharedVulkanDeviceBridge{};
    if (!bridge) {
        av_buffer_unref(&ref);
        if (errorOut) *errorOut = QStringLiteral("Vulkan device bridge allocation failed");
        return nullptr;
    }
    bridge->context = context;
    bridge->instExtStorage = context->instanceExtensions();
    bridge->instExtPtrs.reserve(static_cast<size_t>(bridge->instExtStorage.size()));
    for (const auto &ext : bridge->instExtStorage) bridge->instExtPtrs.push_back(ext.constData());
    hwdev->user_opaque = bridge;
    hwdev->free = freeSharedVulkanDevice;

    const pl_vulkan vk = context->vulkan();
    vkctx->alloc = nullptr;
    vkctx->get_proc_addr = vk->get_proc_addr ? vk->get_proc_addr : &vkGetInstanceProcAddr;
    vkctx->inst = vk->instance;
    vkctx->phys_dev = vk->phys_device;
    vkctx->act_dev = vk->device;
    bridge->featureChain.copyFrom(vk->features, &context->enabledFeatures());
    vkctx->device_features = bridge->featureChain.features2;
    vkctx->enabled_inst_extensions = bridge->instExtPtrs.empty() ? nullptr : bridge->instExtPtrs.data();
    vkctx->nb_enabled_inst_extensions = static_cast<int>(bridge->instExtPtrs.size());
    vkctx->enabled_dev_extensions = vk->extensions;
    vkctx->nb_enabled_dev_extensions = vk->num_extensions;
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
    if constexpr (requires { vkctx->lock_queue; vkctx->unlock_queue; }) {
        vkctx->lock_queue = lockSharedVulkanQueue;
        vkctx->unlock_queue = unlockSharedVulkanQueue;
    }
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
    populateVulkanDeviceQueues(*vkctx, *context, vk);

    const int initResult = av_hwdevice_ctx_init(ref);
    if (initResult < 0) {
        char buf[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(initResult, buf, sizeof(buf));
        if (errorOut) *errorOut = QString::fromUtf8(buf);
        qWarning().noquote() << "[LumaCinema NativeVulkan] av_hwdevice_ctx_init failed:" << buf;
        av_buffer_unref(&ref);
        return nullptr;
    }
    return ref;
}

QString avError(int result) {
    char buffer[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(result, buffer, sizeof(buffer));
    return QString::fromUtf8(buffer);
}

QString metadataValue(const AVDictionary *metadata, const char *key) {
    const auto *entry = av_dict_get(metadata, key, nullptr, 0);
    return entry ? QString::fromUtf8(entry->value).left(512) : QString();
}

size_t frameBytes(const AVFrame *frame) {
    size_t bytes = 0;
    std::set<const uint8_t *> buffers;
    for (const auto *buffer : frame->buf) {
        if (buffer && buffers.insert(buffer->data).second) bytes += buffer->size;
    }
    for (int index = 0; index < frame->nb_extended_buf; ++index) {
        const auto *buffer = frame->extended_buf[index];
        if (buffer && buffers.insert(buffer->data).second) bytes += buffer->size;
    }
    return bytes;
}

void discardAssMessage(int, const char *, va_list, void *) {}
struct FrameLeaseOwner {
    std::shared_ptr<NativeFrameBudget::Lease> lease;
};
}

QVariantMap NativeFrameColor::diagnostics() const {
    return {
        {QStringLiteral("primaries"), QString::fromLatin1(av_color_primaries_name(static_cast<AVColorPrimaries>(primaries)))},
        {QStringLiteral("transfer"), QString::fromLatin1(av_color_transfer_name(static_cast<AVColorTransferCharacteristic>(transfer)))},
        {QStringLiteral("matrix"), QString::fromLatin1(av_color_space_name(static_cast<AVColorSpace>(matrix)))},
        {QStringLiteral("range"), QString::fromLatin1(av_color_range_name(static_cast<AVColorRange>(range)))},
    };
}

NativeFrameColor NativeVideoFrame::color() const {
    return {frame->color_primaries, frame->color_trc, frame->colorspace, frame->color_range};
}

bool NativeVideoFrame::attachLease(std::shared_ptr<NativeFrameBudget::Lease> value) {
    if (!frame || !value || frame->opaque_ref) return false;
    auto *owner = new (std::nothrow) FrameLeaseOwner{value};
    if (!owner) return false;
    auto *buffer = av_buffer_create(reinterpret_cast<uint8_t *>(owner), sizeof(*owner),
        [](void *, uint8_t *data) { delete reinterpret_cast<FrameLeaseOwner *>(data); }, nullptr, AV_BUFFER_FLAG_READONLY);
    if (!buffer) { delete owner; return false; }
    frame->opaque_ref = buffer;
    lease = std::move(value);
    return true;
}

struct NativeMediaDecoder::State {
    explicit State(std::atomic<bool> &flag) : cancelled(flag) {}
    ~State() {
        if (assTrack) ass_free_track(assTrack);
        if (assRenderer) ass_renderer_done(assRenderer);
        if (assLibrary) ass_library_done(assLibrary);
        swr_free(&resampler);
        avcodec_free_context(&subtitleCodec);
        avcodec_free_context(&audioCodec);
        avcodec_free_context(&videoCodec);
        av_packet_free(&packet);
        avformat_close_input(&format);
    }

    static int interrupt(void *opaque) {
        const auto *state = static_cast<State *>(opaque);
        return state->cancelled.load(std::memory_order_acquire)
            || SteadyClock::now() >= state->deadline;
    }

    bool fail(const QString &message) { error = message; return false; }

    static bool isHardwarePixelFormat(AVPixelFormat format) {
        const auto *desc = av_pix_fmt_desc_get(format);
        return desc && (desc->flags & AV_PIX_FMT_FLAG_HWACCEL);
    }

    static AVPixelFormat selectVideoFormat(AVCodecContext *context, const AVPixelFormat *pixFmts) {
        auto *state = static_cast<State *>(context->opaque);
        if (!pixFmts) return AV_PIX_FMT_NONE;
        const bool allowVulkan = state && state->vulkanRequested && state->vulkanCodecCapable
            && context->hw_device_ctx != nullptr;
        if (allowVulkan) {
            for (const AVPixelFormat *fmt = pixFmts; *fmt != AV_PIX_FMT_NONE; ++fmt) {
                if (*fmt == AV_PIX_FMT_VULKAN) {
                    state->vulkanNegotiated = true;
                    state->vaapiNegotiated = false;
                    state->hwdecFallbackReason.clear();
                    return AV_PIX_FMT_VULKAN;
                }
            }
            state->vulkanNegotiated = false;
            if (state->hwdecFallbackReason.isEmpty()) {
                state->hwdecFallbackReason = QStringLiteral("Vulkan Video pixel format unavailable for stream; falling back");
            }
        } else if (state) {
            state->vulkanNegotiated = false;
        }
        const bool allowVaapi = state && state->vaapiRequested && context->hw_device_ctx != nullptr;
        if (allowVaapi) {
            for (const AVPixelFormat *fmt = pixFmts; *fmt != AV_PIX_FMT_NONE; ++fmt) {
                if (*fmt == AV_PIX_FMT_VAAPI) {
                    state->vaapiNegotiated = true;
                    state->hwdecFallbackReason.clear();
                    return AV_PIX_FMT_VAAPI;
                }
            }
            state->vaapiNegotiated = false;
            if (state->hwdecFallbackReason.isEmpty()) {
                state->hwdecFallbackReason = QStringLiteral("VA-API pixel format unavailable for stream; falling back to software decode");
            }
        } else if (state) {
            state->vaapiNegotiated = false;
        }
        for (const AVPixelFormat *fmt = pixFmts; *fmt != AV_PIX_FMT_NONE; ++fmt) {
            if (!isHardwarePixelFormat(*fmt)) return *fmt;
        }
        return avcodec_default_get_format(context, pixFmts);
    }

    static int allocateVideoBuffer(AVCodecContext *context, AVFrame *frame, int flags) {
        auto *state = static_cast<State *>(context->opaque);
        if (state->cancelled.load(std::memory_order_acquire)) return AVERROR_EXIT;
        if (frame->width < 1 || frame->height < 1 || frame->width > 8192 || frame->height > 8192) {
            state->allocationRejected.store(true, std::memory_order_release);
            return AVERROR(ENOMEM);
        }
        const auto pixelFormat = static_cast<AVPixelFormat>(frame->format);
        if (isHardwarePixelFormat(pixelFormat)) {
            return avcodec_default_get_buffer2(context, frame, flags);
        }
        int width = frame->width;
        int height = frame->height;
        int alignment[AV_NUM_DATA_POINTERS]{};
        avcodec_align_dimensions2(context, &width, &height, alignment);
        const int bytes = av_image_get_buffer_size(pixelFormat, width, height, 64);
        if (bytes < 0 || static_cast<size_t>(bytes) > maxFrameBytes) {
            state->allocationRejected.store(true, std::memory_order_release);
            return AVERROR(ENOMEM);
        }
        return avcodec_default_get_buffer2(context, frame, flags);
    }

    static bool decoderAdvertisesHwConfig(const AVCodec *decoder, AVHWDeviceType deviceType, AVPixelFormat pixFmt) {
        for (int index = 0; const auto *config = avcodec_get_hw_config(decoder, index); ++index) {
            if (config->device_type == deviceType
                && config->pix_fmt == pixFmt
                && (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) {
                return true;
            }
        }
        return false;
    }

    enum class HwBackend { None, Vulkan, Vaapi };

    AVCodecContext *openCodec(int streamIndex, const HwdecOptions &hwdec = {}) {
        const auto *parameters = format->streams[streamIndex]->codecpar;
        const auto *decoder = avcodec_find_decoder(parameters->codec_id);
        if (!decoder) { fail(QStringLiteral("FFmpeg decoder unavailable")); return nullptr; }

        auto tryOpen = [&](HwBackend backend) -> AVCodecContext * {
            auto *context = avcodec_alloc_context3(decoder);
            if (!context) { fail(QStringLiteral("FFmpeg decoder allocation failed")); return nullptr; }
            int result = avcodec_parameters_to_context(context, parameters);
            context->thread_count = (backend == HwBackend::None && context->codec_type == AVMEDIA_TYPE_VIDEO)
                ? std::clamp(QThread::idealThreadCount(), 2, 8)
                : 2;
            context->max_pixels = 8192LL * 8192;
            context->log_level_offset = (qEnvironmentVariableIntValue("LUMA_NATIVE_DEBUG") == 1) ? 0 : 128;
            if (context->codec_type == AVMEDIA_TYPE_VIDEO) {
                context->opaque = this;
                context->get_buffer2 = allocateVideoBuffer;
                vulkanRequested = false;
                vulkanCodecCapable = false;
                vulkanNegotiated = false;
                vaapiRequested = false;
                vaapiNegotiated = false;
                if (backend == HwBackend::Vulkan) {
                    const uint32_t requiredOp = NativeMediaDecoder::vulkanVideoDecodeOpForCodec(parameters->codec_id);
                    const bool codecSupported = hwdec.vulkanContext
                        && hwdec.vulkanContext->supportsVideoDecodeOp(requiredOp)
                        && hasMatchingVideoDecodeQueue(hwdec.vulkanContext->queueFamilies(), requiredOp);
                    if (!codecSupported) {
                        hwdecFallbackReason = QStringLiteral("Vulkan Video decode queue/extensions do not support codec '%1'; falling back")
                            .arg(QString::fromLatin1(decoder->name));
                        avcodec_free_context(&context);
                        return nullptr;
                    }
                    QString vkErr;
                    AVBufferRef *hwDevice = createSharedFfmpegVulkanDevice(hwdec.vulkanContext, &vkErr);
                    if (!hwDevice) {
                        hwdecFallbackReason = QStringLiteral("Vulkan Video device initialization failed (%1); falling back")
                            .arg(vkErr);
                        avcodec_free_context(&context);
                        return nullptr;
                    }
                    context->hw_device_ctx = hwDevice;
                    context->get_format = selectVideoFormat;
                    vulkanRequested = true;
                    vulkanCodecCapable = true;
                } else if (backend == HwBackend::Vaapi) {
                    AVBufferRef *hwDevice = nullptr;
                    const QByteArray devicePath = hwdec.vaapiDevice.toUtf8();
                    const char *deviceArg = devicePath.isEmpty() ? nullptr : devicePath.constData();
                    const int hwResult = av_hwdevice_ctx_create(&hwDevice, AV_HWDEVICE_TYPE_VAAPI, deviceArg, nullptr, 0);
                    if (hwResult < 0 || !hwDevice) {
                        hwdecFallbackReason = QStringLiteral("VA-API device creation failed (%1); falling back to software decode")
                            .arg(avError(hwResult));
                    } else {
                        context->hw_device_ctx = hwDevice;
                        context->get_format = selectVideoFormat;
                        vaapiRequested = true;
                    }
                }
            }
            if (result >= 0) result = avcodec_open2(context, decoder, nullptr);
            if (result < 0) {
                fail(QStringLiteral("FFmpeg decoder initialization: %1").arg(avError(result)));
                avcodec_free_context(&context);
            }
            return context;
        };

        if (parameters->codec_type == AVMEDIA_TYPE_VIDEO) {
            hwdecOptions = hwdec;
            hwdecFallbackReason.clear();
            vulkanRequested = false;
            vulkanNegotiated = false;
            vulkanActive = false;
            vaapiRequested = false;
            vaapiNegotiated = false;
            vaapiActive = false;
            if (hwdec.policy == HwdecPolicy::Auto || hwdec.policy == HwdecPolicy::Vulkan) {
                const uint32_t requiredOp = NativeMediaDecoder::vulkanVideoDecodeOpForCodec(parameters->codec_id);
                const bool vkSupported = hwdec.vulkanContext
                    && hwdec.vulkanContext->vulkanVideoDecodeSupported()
                    && hwdec.vulkanContext->supportsVideoDecodeOp(requiredOp)
                    && hasMatchingVideoDecodeQueue(hwdec.vulkanContext->queueFamilies(), requiredOp);
                if (vkSupported && decoderAdvertisesHwConfig(decoder, AV_HWDEVICE_TYPE_VULKAN, AV_PIX_FMT_VULKAN)) {
                    auto *context = tryOpen(HwBackend::Vulkan);
                    if (context) return context;
                    qWarning().noquote() << "[LumaCinema NativeVulkan] Vulkan decode open failed:" << hwdecFallbackReason << error;
                    if (hwdecFallbackReason.isEmpty()) {
                        hwdecFallbackReason = QStringLiteral("Vulkan Video decoder initialization failed (%1); falling back")
                            .arg(error);
                    }
                    error.clear();
                } else if (hwdec.policy == HwdecPolicy::Vulkan) {
                    hwdecFallbackReason = !vkSupported
                        ? QStringLiteral("Vulkan Video decode queue/extensions unavailable on this GPU; falling back to software decode")
                        : QStringLiteral("Codec '%1' does not advertise Vulkan Video hardware decode; falling back to software decode")
                              .arg(QString::fromLatin1(decoder->name));
                }
            }
            const bool skipAutoVaapiOnNvidia = (hwdec.policy == HwdecPolicy::Auto)
                && hwdec.vulkanContext && hwdec.vulkanContext->isNvidia();
            if ((hwdec.policy == HwdecPolicy::Auto && !skipAutoVaapiOnNvidia) || hwdec.policy == HwdecPolicy::Vaapi) {
                if (!decoderAdvertisesHwConfig(decoder, AV_HWDEVICE_TYPE_VAAPI, AV_PIX_FMT_VAAPI)) {
                    if (hwdecFallbackReason.isEmpty()) {
                        hwdecFallbackReason = QStringLiteral("Codec '%1' does not advertise VA-API hardware decode; using software decode")
                            .arg(QString::fromLatin1(decoder->name));
                    }
                } else {
                    auto *context = tryOpen(HwBackend::Vaapi);
                    if (context) return context;
                    hwdecFallbackReason = QStringLiteral("VA-API decoder initialization failed (%1); falling back to software decode")
                        .arg(error);
                    error.clear();
                }
            }
        }
        return tryOpen(HwBackend::None);
    }

    void updateVideoDecoderInfo(const AVFrame *frame = nullptr) {
        if (!videoCodec || !videoCodec->codec) return;
        const auto *decoder = videoCodec->codec;
        const auto *parameters = format->streams[videoIndex]->codecpar;
        QString pixFmtName = QString::fromLatin1(av_get_pix_fmt_name(static_cast<AVPixelFormat>(parameters->format)));
        QString swPixFmtName = pixFmtName;
        if (frame) {
            const auto fmt = static_cast<AVPixelFormat>(frame->format);
            vulkanActive = (fmt == AV_PIX_FMT_VULKAN);
            vaapiActive = (fmt == AV_PIX_FMT_VAAPI);
            if (const char *name = av_get_pix_fmt_name(fmt)) pixFmtName = QString::fromLatin1(name);
            if ((vulkanActive || vaapiActive) && frame->hw_frames_ctx) {
                const auto *hwFrames = reinterpret_cast<const AVHWFramesContext *>(frame->hw_frames_ctx->data);
                if (const char *swName = av_get_pix_fmt_name(hwFrames->sw_format)) {
                    swPixFmtName = QString::fromLatin1(swName);
                }
            } else {
                swPixFmtName = pixFmtName;
            }
        } else {
            vulkanActive = false;
            vaapiActive = false;
        }
        QVariantList hardwareConfigs;
        for (int index = 0; const auto *config = avcodec_get_hw_config(decoder, index); ++index) {
            hardwareConfigs.append(QVariantMap{
                {QStringLiteral("deviceType"), QString::fromLatin1(av_hwdevice_get_type_name(config->device_type))},
                {QStringLiteral("pixelFormat"), QString::fromLatin1(av_get_pix_fmt_name(config->pix_fmt))},
                {QStringLiteral("deviceContext"), bool(config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)},
                {QStringLiteral("framesContext"), bool(config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_FRAMES_CTX)},
                {QStringLiteral("internal"), bool(config->methods & AV_CODEC_HW_CONFIG_METHOD_INTERNAL)},
                {QStringLiteral("adHoc"), bool(config->methods & AV_CODEC_HW_CONFIG_METHOD_AD_HOC)},
            });
        }
        const QString mode = vulkanActive ? QStringLiteral("vulkan_video")
            : (vaapiActive ? QStringLiteral("vaapi_dmabuf") : QStringLiteral("software"));
        const bool hwActive = vulkanActive || vaapiActive;
        info.videoDecoder = {
            {QStringLiteral("name"), QString::fromLatin1(decoder->name)},
            {QStringLiteral("mode"), mode},
            {QStringLiteral("requestedPolicy"), NativeMediaDecoder::hwdecPolicyName(hwdecOptions.policy)},
            {QStringLiteral("vulkanRequested"), vulkanRequested},
            {QStringLiteral("vulkanNegotiated"), vulkanNegotiated},
            {QStringLiteral("vulkanActive"), vulkanActive},
            {QStringLiteral("vaapiRequested"), vaapiRequested},
            {QStringLiteral("vaapiNegotiated"), vaapiNegotiated},
            {QStringLiteral("vaapiActive"), vaapiActive},
            {QStringLiteral("pixelFormat"), pixFmtName},
            {QStringLiteral("swPixelFormat"), swPixFmtName},
            {QStringLiteral("fallbackReason"), hwdecFallbackReason},
            {QStringLiteral("hardwareConfigs"), hardwareConfigs},
        };
        if (!info.mediaInfo.isEmpty()) {
            info.mediaInfo[QStringLiteral("nativeCpuDecode")] = !hwActive;
            info.mediaInfo[QStringLiteral("pixelFormat")] = swPixFmtName.isEmpty() ? pixFmtName : swPixFmtName;
        }
    }

    double timestamp(const AVFrame *frame, int streamIndex, double fallback) const {
        const int64_t value = frame->best_effort_timestamp;
        if (value == AV_NOPTS_VALUE) return fallback;
        return value * av_q2d(format->streams[streamIndex]->time_base) - origin;
    }

    bool setupAudio(int streamIndex) {
        if (streamIndex < 0) {
            avcodec_free_context(&audioCodec);
            swr_free(&resampler);
            info.audioTrack = -1;
            return true;
        }
        if (streamIndex >= static_cast<int>(format->nb_streams)
            || format->streams[streamIndex]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
            return fail(QStringLiteral("Invalid native audio track"));
        auto *context = openCodec(streamIndex);
        if (!context) return false;
        if (context->sample_rate < 8000 || context->sample_rate > 384000
            || context->ch_layout.nb_channels < 1 || context->ch_layout.nb_channels > 16) {
            avcodec_free_context(&context);
            return fail(QStringLiteral("Native PCM input format outside supported limits"));
        }
        AVChannelLayout outputLayout = AV_CHANNEL_LAYOUT_STEREO;
        SwrContext *candidate = nullptr;
        int result = swr_alloc_set_opts2(&candidate, &outputLayout, AV_SAMPLE_FMT_S16, audioSampleRate,
                                        &context->ch_layout, context->sample_fmt, context->sample_rate, 0, nullptr);
        if (result >= 0) result = swr_init(candidate);
        if (result < 0) {
            swr_free(&candidate);
            avcodec_free_context(&context);
            return fail(QStringLiteral("Native PCM resampling initialization: %1").arg(avError(result)));
        }
        avcodec_free_context(&audioCodec);
        swr_free(&resampler);
        audioCodec = context;
        resampler = candidate;
        info.audioTrack = streamIndex;
        const auto *stream = format->streams[streamIndex];
        info.audioStartPosition = stream->start_time == AV_NOPTS_VALUE ? 0.0
            : stream->start_time * av_q2d(stream->time_base) - origin;
        return true;
    }

    bool setupSubtitle(int streamIndex) {
        if (streamIndex >= 0) {
            if (streamIndex >= static_cast<int>(format->nb_streams)
                || format->streams[streamIndex]->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE)
                return fail(QStringLiteral("Invalid native subtitle track"));
            const auto codec = format->streams[streamIndex]->codecpar->codec_id;
            if (codec != AV_CODEC_ID_ASS && codec != AV_CODEC_ID_SSA && codec != AV_CODEC_ID_SUBRIP
                && codec != AV_CODEC_ID_WEBVTT && codec != AV_CODEC_ID_TEXT)
                return fail(QStringLiteral("Native bitmap/unsupported subtitles require mpv"));
        }
        avcodec_free_context(&subtitleCodec);
        if (assTrack) ass_free_track(assTrack);
        assTrack = nullptr;
        subtitleBytes = 0;
        subtitlePackets.clear();
        subtitleHistoryPosition = 0.0;
        info.subtitleTrack = streamIndex;
        if (streamIndex < 0) return true;
        if (!assLibrary) {
            assLibrary = ass_library_init();
            if (!assLibrary) return fail(QStringLiteral("libass library initialization failed"));
            ass_set_message_cb(assLibrary, discardAssMessage, nullptr);
            assRenderer = ass_renderer_init(assLibrary);
            if (!assRenderer) return fail(QStringLiteral("libass renderer initialization failed"));
            ass_set_fonts(assRenderer, nullptr, "sans-serif", ASS_FONTPROVIDER_AUTODETECT, nullptr, 1);
        }
        subtitleCodec = openCodec(streamIndex);
        if (!subtitleCodec) return false;
        assTrack = ass_new_track(assLibrary);
        if (!assTrack) return fail(QStringLiteral("libass track allocation failed"));
        if (subtitleCodec->subtitle_header_size > 0) {
            ass_process_codec_private(assTrack, reinterpret_cast<char *>(subtitleCodec->subtitle_header),
                                      subtitleCodec->subtitle_header_size);
        } else if (subtitleCodec->extradata_size > 0) {
            ass_process_codec_private(assTrack, reinterpret_cast<char *>(subtitleCodec->extradata),
                                      subtitleCodec->extradata_size);
        }
        return true;
    }

    bool decodeSubtitle() {
        if (!subtitleCodec || !assTrack) return true;
        QByteArray fingerprint = QCryptographicHash::hash(
            QByteArrayView(reinterpret_cast<const char *>(packet->data), packet->size), QCryptographicHash::Sha256);
        fingerprint.append(QByteArray::number(static_cast<qlonglong>(packet->pts))).append('/')
            .append(QByteArray::number(static_cast<qlonglong>(packet->duration)));
        if (subtitlePackets.contains(fingerprint)) return true;
        if (subtitlePackets.size() >= 4096) return fail(QStringLiteral("Native subtitle packet history exceeds 4096 events"));
        AVSubtitle subtitle{};
        int produced = 0;
        const int result = avcodec_decode_subtitle2(subtitleCodec, &subtitle, &produced, packet);
        if (result < 0) return fail(QStringLiteral("Native subtitle decode: %1").arg(avError(result)));
        bool valid = true;
        if (produced) {
            const double pts = subtitle.pts != AV_NOPTS_VALUE
                ? subtitle.pts / static_cast<double>(AV_TIME_BASE) - origin
                : (packet->pts == AV_NOPTS_VALUE ? videoNextPts
                    : packet->pts * av_q2d(format->streams[info.subtitleTrack]->time_base) - origin);
            const int64_t start = static_cast<int64_t>(std::llround(pts * 1000.0)) + subtitle.start_display_time;
            const int64_t packetDuration = static_cast<int64_t>(std::llround(
                packet->duration * av_q2d(format->streams[info.subtitleTrack]->time_base) * 1000.0));
            const int64_t declaredDuration = subtitle.end_display_time != UINT32_MAX
                ? static_cast<int64_t>(subtitle.end_display_time) - subtitle.start_display_time : 0;
            const int64_t duration = std::max<int64_t>(1, declaredDuration > 0 ? declaredDuration : packetDuration);
            for (unsigned index = 0; index < subtitle.num_rects; ++index) {
                const auto *rectangle = subtitle.rects[index];
                const char *text = rectangle->ass;
                if (!text) { valid = false; break; }
                const size_t length = strnlen(text, 512 * 1024 + 1);
                if (length > 512 * 1024 || subtitleBytes + length > 8 * 1024 * 1024
                    || assTrack->n_events >= 4096) { valid = false; break; }
                subtitleBytes += length;
                ass_process_chunk(assTrack, const_cast<char *>(text), static_cast<int>(length), start, duration);
            }
        }
        avsubtitle_free(&subtitle);
        if (valid && produced) subtitlePackets.insert(std::move(fingerprint));
        return valid || fail(QStringLiteral("Native subtitle content/budget requires mpv"));
    }

    bool renderSubtitles(NativeVideoFrame &video) {
        if (!assTrack || !assRenderer) return true;
        ass_set_frame_size(assRenderer, video.frame->width, video.frame->height);
        ass_set_storage_size(assRenderer, video.frame->width, video.frame->height);
        int changed = 0;
        auto *images = ass_render_frame(assRenderer, assTrack, static_cast<int64_t>(std::llround(video.pts * 1000)), &changed);
        QRect bounds;
        int imageCount = 0;
        const QRect frameRect(0, 0, video.frame->width, video.frame->height);
        for (auto *image = images; image; image = image->next) {
            if (++imageCount > 1024 || image->w < 0 || image->h < 0
                || image->w > 8192 || image->h > 8192 || image->stride < image->w)
                return fail(QStringLiteral("Native subtitle geometry outside supported limits"));
            bounds = bounds.united(QRect(image->dst_x, image->dst_y, image->w, image->h).intersected(frameRect));
        }
        if (bounds.isEmpty()) return true;
        if (static_cast<int64_t>(bounds.width()) * bounds.height() * 4 > 16 * 1024 * 1024)
            return fail(QStringLiteral("Native subtitle bitmap exceeds 16 MiB"));
        video.subtitle = QImage(bounds.size(), QImage::Format_RGBA8888_Premultiplied);
        if (video.subtitle.isNull()) return fail(QStringLiteral("Native subtitle image allocation failed"));
        video.subtitle.fill(Qt::transparent);
        for (auto *image = images; image; image = image->next) {
            const QRect area = QRect(image->dst_x, image->dst_y, image->w, image->h).intersected(bounds);
            const int red = (image->color >> 24) & 255;
            const int green = (image->color >> 16) & 255;
            const int blue = (image->color >> 8) & 255;
            const int opacity = 255 - (image->color & 255);
            for (int row = area.top(); row <= area.bottom(); ++row) {
                auto *destination = video.subtitle.scanLine(row - bounds.top()) + (area.left() - bounds.left()) * 4;
                const auto *source = image->bitmap + (row - image->dst_y) * image->stride + area.left() - image->dst_x;
                for (int column = 0; column < area.width(); ++column) {
                    const int alpha = source[column] * opacity / 255;
                    destination[0] = static_cast<uint8_t>((red * alpha + destination[0] * (255 - alpha)) / 255);
                    destination[1] = static_cast<uint8_t>((green * alpha + destination[1] * (255 - alpha)) / 255);
                    destination[2] = static_cast<uint8_t>((blue * alpha + destination[2] * (255 - alpha)) / 255);
                    destination[3] = static_cast<uint8_t>(alpha + destination[3] * (255 - alpha) / 255);
                    destination += 4;
                }
            }
        }
        video.subtitleRect = bounds;
        video.bytes += static_cast<size_t>(video.subtitle.sizeInBytes());
        return true;
    }

    std::atomic<bool> &cancelled;
    std::atomic<bool> allocationRejected{false};
    SteadyClock::time_point deadline = SteadyClock::time_point::max();
    AVFormatContext *format = nullptr;
    AVCodecContext *videoCodec = nullptr;
    AVCodecContext *audioCodec = nullptr;
    AVCodecContext *subtitleCodec = nullptr;
    AVCodecContext *receiving = nullptr;
    AVPacket *packet = nullptr;
    SwrContext *resampler = nullptr;
    ASS_Library *assLibrary = nullptr;
    ASS_Renderer *assRenderer = nullptr;
    ASS_Track *assTrack = nullptr;
    HwdecOptions hwdecOptions;
    QString hwdecFallbackReason;
    bool vulkanRequested = false;
    bool vulkanCodecCapable = false;
    bool vulkanNegotiated = false;
    bool vulkanActive = false;
    bool vaapiRequested = false;
    bool vaapiNegotiated = false;
    bool vaapiActive = false;
    bool doviSingleLayerAdmitted = false;
    int doviProfile = -1;
    int lastVideoFrameFormat = AV_PIX_FMT_NONE;
    NativeMediaInfo info;
    QString error;
    int videoIndex = -1;
    bool draining = false;
    bool videoDrained = false;
    bool audioDrained = false;
    bool resamplerDrained = false;
    double origin = 0.0;
    double videoNextPts = 0.0;
    double audioNextPts = 0.0;
    uint64_t serial = 0;
    size_t subtitleBytes = 0;
    QSet<QByteArray> subtitlePackets;
    double subtitleHistoryPosition = 0.0;
};

NativeMediaDecoder::NativeMediaDecoder(std::atomic<bool> &cancelled) : m_state(std::make_unique<State>(cancelled)) {}
NativeMediaDecoder::~NativeMediaDecoder() = default;

QString NativeMediaDecoder::hwdecPolicyName(HwdecPolicy policy) {
    switch (policy) {
    case HwdecPolicy::Disabled: return QStringLiteral("no");
    case HwdecPolicy::Auto: return QStringLiteral("auto");
    case HwdecPolicy::Vulkan: return QStringLiteral("vulkan");
    case HwdecPolicy::Vaapi: return QStringLiteral("vaapi");
    }
    return QStringLiteral("no");
}

uint32_t NativeMediaDecoder::vulkanVideoDecodeOpForCodec(int avCodecId) {
    switch (static_cast<AVCodecID>(avCodecId)) {
    case AV_CODEC_ID_H264: return NativeVulkanContext::kVideoDecodeOpH264;
    case AV_CODEC_ID_HEVC: return NativeVulkanContext::kVideoDecodeOpH265;
    case AV_CODEC_ID_AV1:  return NativeVulkanContext::kVideoDecodeOpAv1;
    case AV_CODEC_ID_VP9:  return NativeVulkanContext::kVideoDecodeOpVp9;
    default:               return 0;
    }
}

int NativeMediaDecoder::selectPixelFormat(const int *formats, bool vaapiEnabled, bool vulkanEnabled) {
    if (!formats) return static_cast<int>(AV_PIX_FMT_NONE);
    if (vulkanEnabled) {
        for (const int *fmt = formats; *fmt != static_cast<int>(AV_PIX_FMT_NONE); ++fmt) {
            if (*fmt == static_cast<int>(AV_PIX_FMT_VULKAN)) return static_cast<int>(AV_PIX_FMT_VULKAN);
        }
    }
    if (vaapiEnabled) {
        for (const int *fmt = formats; *fmt != static_cast<int>(AV_PIX_FMT_NONE); ++fmt) {
            if (*fmt == static_cast<int>(AV_PIX_FMT_VAAPI)) return static_cast<int>(AV_PIX_FMT_VAAPI);
        }
    }
    for (const int *fmt = formats; *fmt != static_cast<int>(AV_PIX_FMT_NONE); ++fmt) {
        if (!State::isHardwarePixelFormat(static_cast<AVPixelFormat>(*fmt))) return *fmt;
    }
    return formats[0];
}

bool NativeMediaDecoder::admitDolbyVisionConfig(const void *data, size_t size, int *profileOut, QString *reasonOut) {
    if (profileOut) *profileOut = -1;
    if (reasonOut) reasonOut->clear();
    if (!data || size < sizeof(AVDOVIDecoderConfigurationRecord)) {
        if (reasonOut) *reasonOut = QStringLiteral("Native Dolby Vision configuration record is malformed; requires mpv gpu-next");
        return false;
    }
    const auto *dovi = static_cast<const AVDOVIDecoderConfigurationRecord *>(data);
    if (profileOut) *profileOut = static_cast<int>(dovi->dv_profile);
    if (dovi->dv_profile == 7) {
        if (reasonOut) *reasonOut = QStringLiteral("Native Dolby Vision Profile 7 (FEL/enhancement layer) is unsupported; requires mpv gpu-next");
        return false;
    }
    if (dovi->el_present_flag != 0) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("Native dual-layer Dolby Vision (Profile %1, enhancement layer present) is unsupported; requires mpv gpu-next")
                .arg(static_cast<int>(dovi->dv_profile));
        }
        return false;
    }
    if (dovi->dv_profile == 5 || dovi->dv_profile == 8) {
        return true;
    }
    if (reasonOut) {
        *reasonOut = QStringLiteral("Native Dolby Vision Profile %1 is unsupported (only single-layer Profile 5 and Profile 8 are admitted); requires mpv gpu-next")
            .arg(static_cast<int>(dovi->dv_profile));
    }
    return false;
}

bool NativeMediaDecoder::inspectFrameHdrSideData(const AVFrame *frame, bool doviSingleLayerAdmitted,
                                                 QString &hdrFormat, QString *rejectReason) {
    if (rejectReason) rejectReason->clear();
    if (!frame) return true;
    const AVFrameSideData *doviRpu = av_frame_get_side_data(frame, AV_FRAME_DATA_DOVI_RPU_BUFFER);
    const AVFrameSideData *doviMeta = av_frame_get_side_data(frame, AV_FRAME_DATA_DOVI_METADATA);
    if (doviRpu || doviMeta) {
        if (!doviSingleLayerAdmitted) {
            if (rejectReason) *rejectReason = QStringLiteral("Native Dolby Vision layer/RPU path requires mpv gpu-next");
            return false;
        }
        if (doviMeta) {
            if (!doviMeta->data || doviMeta->size < sizeof(AVDOVIMetadata)) {
                if (rejectReason) *rejectReason = QStringLiteral("Native Dolby Vision frame metadata is malformed; requires mpv gpu-next");
                return false;
            }
            const auto *metadata = reinterpret_cast<const AVDOVIMetadata *>(doviMeta->data);
            const auto *header = av_dovi_get_header(metadata);
            if (!header || header->disable_residual_flag == 0) {
                if (rejectReason) *rejectReason = QStringLiteral("Native Dolby Vision frame requires enhancement/residual layer; requires mpv gpu-next");
                return false;
            }
        }
        hdrFormat = QStringLiteral("Dolby Vision");
        return true;
    }
    if (av_frame_get_side_data(frame, AV_FRAME_DATA_DYNAMIC_HDR_PLUS)) {
        if (hdrFormat != QLatin1String("Dolby Vision")) {
            hdrFormat = QStringLiteral("HDR10+");
        }
    }
    return true;
}

bool NativeMediaDecoder::open(const MediaOpenRequest &request) {
    return open(request, HwdecOptions{});
}

bool NativeMediaDecoder::open(const MediaOpenRequest &request, const HwdecOptions &hwdec) {
    auto &state = *m_state;
    if (state.format) return state.fail(QStringLiteral("Native decoder already open"));
    if (!std::isfinite(request.startPositionSec) || request.startPositionSec < 0.0)
        return state.fail(QStringLiteral("Invalid native start position"));
    const QUrl url(request.targetUri);
    const bool remote = !url.scheme().isEmpty() && !url.isLocalFile();
    if (remote && (!request.confinedProxy || url.scheme() != QLatin1String("http")
                   || (url.host() != QLatin1String("127.0.0.1") && url.host() != QLatin1String("::1"))))
        return state.fail(QStringLiteral("Native network input requires a confined hub proxy"));
    if (request.liveStream || !request.httpHeaders.isEmpty())
        return state.fail(QStringLiteral("Native live/header-bearing input requires mpv"));
    state.format = avformat_alloc_context();
    if (!state.format) return state.fail(QStringLiteral("Native demux allocation failed"));
    state.format->interrupt_callback = {State::interrupt, &state};
    state.format->probesize = 8 * 1024 * 1024;
    state.format->max_analyze_duration = 5 * AV_TIME_BASE;
    state.deadline = SteadyClock::now() + std::chrono::seconds(10);
    AVDictionary *options = nullptr;
    av_dict_set(&options, "protocol_whitelist", remote ? "http,tcp" : "file", 0);
    av_dict_set(&options, "rw_timeout", "10000000", 0);
    av_dict_set(&options, "format_whitelist", "mov,matroska,webm,avi,mpegts,mpeg,mpegvideo,h264,hevc,av1,ivf,ogg,flv,asf,rm,nut", 0);
    const QByteArray target = remote ? request.targetUri.toUtf8()
        : QByteArray("file:") + QFile::encodeName(url.isLocalFile() ? url.toLocalFile() : request.targetUri);
    int result = avformat_open_input(&state.format, target.constData(), nullptr, &options);
    av_dict_free(&options);
    if (result >= 0) result = avformat_find_stream_info(state.format, nullptr);
    state.deadline = SteadyClock::time_point::max();
    if (result < 0) return state.fail(QStringLiteral("Native demux initialization: %1").arg(avError(result)));
    if (state.format->nb_streams > 128) return state.fail(QStringLiteral("Native input exceeds 128 streams"));
    const QString demuxer = QString::fromUtf8(state.format->iformat->name);
    if (demuxer.contains(QStringLiteral("hls")) || demuxer.contains(QStringLiteral("concat"))
        || demuxer.contains(QStringLiteral("image2")))
        return state.fail(QStringLiteral("Native nested/playlist demuxer requires mpv"));
    state.videoIndex = av_find_best_stream(state.format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (state.videoIndex < 0) return state.fail(QStringLiteral("Native engine requires a video stream"));
    auto *stream = state.format->streams[state.videoIndex];
    const auto *parameters = stream->codecpar;
    if (parameters->width < 1 || parameters->height < 1 || parameters->width > 8192 || parameters->height > 8192)
        return state.fail(QStringLiteral("Native coded extent outside 1..8192"));
    if (const auto *doviConf = av_packet_side_data_get(parameters->coded_side_data, parameters->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF)) {
        QString doviReason;
        int profile = -1;
        if (!admitDolbyVisionConfig(doviConf->data, doviConf->size, &profile, &doviReason)) {
            return state.fail(doviReason);
        }
        state.doviSingleLayerAdmitted = true;
        state.doviProfile = profile;
    }
    if (av_packet_side_data_get(parameters->coded_side_data, parameters->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX))
        return state.fail(QStringLiteral("Native container rotation requires mpv"));
    state.videoCodec = state.openCodec(state.videoIndex, hwdec);
    if (!state.videoCodec) return false;
    state.lastVideoFrameFormat = AV_PIX_FMT_NONE;
    state.updateVideoDecoderInfo();
    state.packet = av_packet_alloc();
    if (!state.packet) return state.fail(QStringLiteral("Native packet allocation failed"));
    state.origin = state.format->start_time == AV_NOPTS_VALUE ? 0.0
        : state.format->start_time / static_cast<double>(AV_TIME_BASE);
    state.info.duration = state.format->duration > 0 ? state.format->duration / static_cast<double>(AV_TIME_BASE) : 0.0;
    auto &video = state.info.video;
    video.codec = QString::fromUtf8(avcodec_get_name(parameters->codec_id));
    video.width = parameters->width;
    video.height = parameters->height;
    video.fps = av_q2d(av_guess_frame_rate(state.format, stream, nullptr));
    if (!std::isfinite(video.fps) || video.fps <= 0.0) video.fps = 24.0;
    const auto *description = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(parameters->format));
    if (description) {
        video.bitDepth = description->comp[0].depth;
        video.pixelFormat = QString::fromUtf8(description->name);
        video.chroma = description->log2_chroma_w == 0 ? QStringLiteral("444")
            : (description->log2_chroma_h == 0 ? QStringLiteral("422") : QStringLiteral("420"));
    }
    video.primaries = parameters->color_primaries == AVCOL_PRI_BT2020 ? QStringLiteral("bt.2020") : QStringLiteral("bt.709");
    video.gamma = parameters->color_trc == AVCOL_TRC_SMPTE2084 ? QStringLiteral("pq")
        : (parameters->color_trc == AVCOL_TRC_ARIB_STD_B67 ? QStringLiteral("hlg") : QStringLiteral("bt.1886"));
    video.isHdr = state.doviSingleLayerAdmitted || video.gamma == QLatin1String("pq") || video.gamma == QLatin1String("hlg");
    video.hdrFormat = state.doviSingleLayerAdmitted
        ? QStringLiteral("Dolby Vision")
        : (video.isHdr ? (video.gamma == QLatin1String("pq") ? QStringLiteral("HDR10") : QStringLiteral("HLG")) : QString());
    state.info.sourceColor = NativeFrameColor{parameters->color_primaries, parameters->color_trc,
        parameters->color_space, parameters->color_range}.diagnostics();
    state.info.mediaInfo = {
        {QStringLiteral("videoCodec"), video.codec}, {QStringLiteral("width"), video.width},
        {QStringLiteral("height"), video.height}, {QStringLiteral("fps"), video.fps},
        {QStringLiteral("bitDepth"), video.bitDepth}, {QStringLiteral("pixelFormat"), video.pixelFormat},
        {QStringLiteral("primaries"), video.primaries}, {QStringLiteral("gamma"), video.gamma},
        {QStringLiteral("isHdr"), video.isHdr}, {QStringLiteral("hdrFormatTag"), video.hdrFormat},
        {QStringLiteral("nativeCpuDecode"), true},
    };
    int defaultSubtitle = -1;
    for (unsigned index = 0; index < state.format->nb_streams; ++index) {
        const auto *track = state.format->streams[index];
        const auto type = track->codecpar->codec_type;
        if (type != AVMEDIA_TYPE_AUDIO && type != AVMEDIA_TYPE_SUBTITLE) continue;
        QVariantMap entry{
            {QStringLiteral("id"), static_cast<int>(index)},
            {QStringLiteral("title"), metadataValue(track->metadata, "title")},
            {QStringLiteral("lang"), metadataValue(track->metadata, "language")},
            {QStringLiteral("codec"), QString::fromUtf8(avcodec_get_name(track->codecpar->codec_id))},
            {QStringLiteral("default"), bool(track->disposition & AV_DISPOSITION_DEFAULT)},
            {QStringLiteral("forced"), bool(track->disposition & AV_DISPOSITION_FORCED)},
        };
        if (type == AVMEDIA_TYPE_AUDIO) state.info.audioTracks.append(entry);
        else {
            state.info.subtitleTracks.append(entry);
            if (defaultSubtitle < 0 && (track->disposition & AV_DISPOSITION_DEFAULT)) defaultSubtitle = static_cast<int>(index);
        }
    }
    const int audioIndex = av_find_best_stream(state.format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    state.info.hasAudio = audioIndex >= 0;
    if (!state.setupAudio(audioIndex < 0 ? -1 : audioIndex) || !state.setupSubtitle(defaultSubtitle)) return false;
    if (audioIndex >= 0) {
        const auto *audio = state.format->streams[audioIndex]->codecpar;
        state.info.mediaInfo[QStringLiteral("audioCodec")] = QString::fromUtf8(avcodec_get_name(audio->codec_id));
        state.info.mediaInfo[QStringLiteral("audioSampleRate")] = audio->sample_rate;
        state.info.mediaInfo[QStringLiteral("audioChannels")] = audio->ch_layout.nb_channels;
        state.info.mediaInfo[QStringLiteral("audioBitDepth")] = audio->bits_per_raw_sample;
    }
    for (unsigned index = 0; index < std::min(state.format->nb_chapters, 512U); ++index) {
        const auto *chapter = state.format->chapters[index];
        state.info.chapters.append(QVariantMap{
            {QStringLiteral("id"), static_cast<int>(index)},
            {QStringLiteral("title"), metadataValue(chapter->metadata, "title")},
            {QStringLiteral("time"), chapter->start * av_q2d(chapter->time_base) - state.origin},
        });
    }
    return request.startPositionSec == 0.0 || seek(request.startPositionSec);
}

NativeMediaDecoder::Result NativeMediaDecoder::next(NativeVideoFrame &video, NativeAudioChunk &audio) {
    auto &state = *m_state;
    if (!state.format || !state.videoCodec) { state.fail(QStringLiteral("Native decoder not open")); return Result::Error; }
    for (;;) {
        if (state.cancelled.load(std::memory_order_acquire)) return Result::Cancelled;
        if (state.receiving) {
            auto frame = std::shared_ptr<AVFrame>(av_frame_alloc(), [](AVFrame *value) { av_frame_free(&value); });
            if (!frame) { state.fail(QStringLiteral("Native frame allocation failed")); return Result::Error; }
            const int result = avcodec_receive_frame(state.receiving, frame.get());
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
                if (result == AVERROR_EOF) {
                    if (state.receiving == state.videoCodec) state.videoDrained = true;
                    else state.audioDrained = true;
                }
                state.receiving = nullptr;
            } else if (result < 0) {
                state.fail(state.allocationRejected.load(std::memory_order_acquire)
                    ? QStringLiteral("Native decoder frame allocation exceeds the 128 MiB/extent budget")
                    : QStringLiteral("Native frame decode: %1").arg(avError(result)));
                return Result::Error;
            } else if (state.receiving == state.videoCodec) {
                video = {};
                QString updatedHdrFormat = state.info.video.hdrFormat;
                QString hdrRejectReason;
                if (!inspectFrameHdrSideData(frame.get(), state.doviSingleLayerAdmitted, updatedHdrFormat, &hdrRejectReason)) {
                    state.fail(hdrRejectReason);
                    return Result::Error;
                }
                if (updatedHdrFormat != state.info.video.hdrFormat) {
                    state.info.video.hdrFormat = updatedHdrFormat;
                    if (!updatedHdrFormat.isEmpty()) state.info.video.isHdr = true;
                    state.info.mediaInfo[QStringLiteral("isHdr")] = state.info.video.isHdr;
                    state.info.mediaInfo[QStringLiteral("hdrFormatTag")] = state.info.video.hdrFormat;
                }
                video.frame = std::move(frame);
                const bool hwSurface = State::isHardwarePixelFormat(static_cast<AVPixelFormat>(video.frame->format));
                video.hardwareSurface = hwSurface;
                video.bytes = hwSurface ? 0 : frameBytes(video.frame.get());
                if ((!hwSurface && video.bytes > maxFrameBytes) || video.frame->width > 8192 || video.frame->height > 8192
                    || video.frame->width < 1 || video.frame->height < 1 || (video.frame->flags & AV_FRAME_FLAG_INTERLACED)) {
                    state.fail(QStringLiteral("Native frame budget/extent/interlacing requires mpv"));
                    return Result::Error;
                }
                if (video.frame->format != state.lastVideoFrameFormat) {
                    state.lastVideoFrameFormat = video.frame->format;
                    state.updateVideoDecoderInfo(video.frame.get());
                }
                video.pts = state.timestamp(video.frame.get(), state.videoIndex, state.videoNextPts);
                video.duration = video.frame->duration > 0
                    ? video.frame->duration * av_q2d(state.format->streams[state.videoIndex]->time_base)
                    : 1.0 / state.info.video.fps;
                if (!std::isfinite(video.pts) || !std::isfinite(video.duration) || video.duration <= 0) {
                    state.fail(QStringLiteral("Native invalid video timestamp")); return Result::Error;
                }
                state.videoNextPts = video.pts + video.duration;
                video.serial = ++state.serial;
                if (!state.renderSubtitles(video)) return Result::Error;
                return Result::Video;
            } else {
                const int64_t delayed = swr_get_delay(state.resampler, state.audioCodec->sample_rate);
                const int64_t samples = av_rescale_rnd(delayed + frame->nb_samples, audioSampleRate,
                                                      state.audioCodec->sample_rate, AV_ROUND_UP);
                if (samples < 0 || samples > 262144 || frame->sample_rate != state.audioCodec->sample_rate
                    || frame->format != state.audioCodec->sample_fmt
                    || av_channel_layout_compare(&frame->ch_layout, &state.audioCodec->ch_layout) != 0) {
                    state.fail(QStringLiteral("Native audio format change/budget requires mpv")); return Result::Error;
                }
                audio.pcm.resize(static_cast<qsizetype>(samples * audioBytesPerFrame));
                auto *destination = reinterpret_cast<uint8_t *>(audio.pcm.data());
                const int converted = swr_convert(state.resampler, &destination, static_cast<int>(samples),
                    const_cast<const uint8_t **>(frame->extended_data), frame->nb_samples);
                if (converted < 0) { state.fail(QStringLiteral("Native PCM conversion: %1").arg(avError(converted))); return Result::Error; }
                audio.pcm.resize(converted * audioBytesPerFrame);
                audio.pts = state.timestamp(frame.get(), state.info.audioTrack, state.audioNextPts)
                    - delayed / static_cast<double>(state.audioCodec->sample_rate);
                state.audioNextPts = audio.pts + converted / static_cast<double>(audioSampleRate);
                return Result::Audio;
            }
        }
        if (state.draining) {
            if (!state.videoDrained) { state.receiving = state.videoCodec; continue; }
            if (state.audioCodec && !state.audioDrained) { state.receiving = state.audioCodec; continue; }
            if (state.resampler && !state.resamplerDrained) {
                audio.pcm.resize(4096 * audioBytesPerFrame);
                auto *destination = reinterpret_cast<uint8_t *>(audio.pcm.data());
                const int converted = swr_convert(state.resampler, &destination, 4096, nullptr, 0);
                if (converted < 0) { state.fail(QStringLiteral("Native PCM drain failed")); return Result::Error; }
                if (converted > 0) {
                    audio.pcm.resize(converted * audioBytesPerFrame);
                    audio.pts = state.audioNextPts;
                    state.audioNextPts += converted / static_cast<double>(audioSampleRate);
                    return Result::Audio;
                }
                state.resamplerDrained = true;
            }
            return Result::End;
        }
        state.deadline = SteadyClock::now() + std::chrono::seconds(10);
        const int result = av_read_frame(state.format, state.packet);
        state.deadline = SteadyClock::time_point::max();
        if (result == AVERROR_EOF) {
            state.draining = true;
            avcodec_send_packet(state.videoCodec, nullptr);
            if (state.audioCodec) avcodec_send_packet(state.audioCodec, nullptr);
            continue;
        }
        if (result < 0) {
            if (state.cancelled.load(std::memory_order_acquire)) return Result::Cancelled;
            state.fail(QStringLiteral("Native demux read: %1").arg(avError(result))); return Result::Error;
        }
        AVCodecContext *codec = nullptr;
        if (state.packet->size < 0 || state.packet->size > 8 * 1024 * 1024) {
            av_packet_unref(state.packet);
            state.fail(QStringLiteral("Native packet exceeds 8 MiB budget"));
            return Result::Error;
        }
        if (state.packet->stream_index == state.videoIndex || state.packet->stream_index == state.info.audioTrack) {
            const auto stamp = state.packet->dts == AV_NOPTS_VALUE ? state.packet->pts : state.packet->dts;
            if (stamp != AV_NOPTS_VALUE) {
                const double position = stamp * av_q2d(state.format->streams[state.packet->stream_index]->time_base) - state.origin;
                if (std::isfinite(position)) state.subtitleHistoryPosition = std::max(state.subtitleHistoryPosition, position);
            }
        }
        if (state.packet->stream_index == state.videoIndex) codec = state.videoCodec;
        else if (state.packet->stream_index == state.info.audioTrack) codec = state.audioCodec;
        else if (state.packet->stream_index == state.info.subtitleTrack && !state.decodeSubtitle()) {
            av_packet_unref(state.packet); return Result::Error;
        }
        if (codec) {
            const int sent = avcodec_send_packet(codec, state.packet);
            av_packet_unref(state.packet);
            if (sent < 0) {
                state.fail(state.allocationRejected.load(std::memory_order_acquire)
                    ? QStringLiteral("Native decoder frame allocation exceeds the 128 MiB/extent budget")
                    : QStringLiteral("Native packet decode: %1").arg(avError(sent)));
                return Result::Error;
            }
            state.receiving = codec;
        } else av_packet_unref(state.packet);
    }
}

bool NativeMediaDecoder::seek(double seconds) {
    auto &state = *m_state;
    if (!state.format || !std::isfinite(seconds) || seconds < 0.0
        || seconds + state.origin > static_cast<double>(INT64_MAX / AV_TIME_BASE))
        return state.fail(QStringLiteral("Invalid native seek target"));
    double anchor = seconds;
    if (state.info.subtitleTrack >= 0 && seconds > state.subtitleHistoryPosition) {
        anchor = state.subtitleHistoryPosition;
        if (seconds - anchor > 5.0) return state.fail(QStringLiteral("Native forward subtitle seek beyond cached history requires mpv"));
    }
    if (state.format->pb && state.format->pb->error == AVERROR_EXIT) {
        state.format->pb->error = 0;
        state.format->pb->eof_reached = 0;
    }
    state.deadline = SteadyClock::now() + std::chrono::seconds(10);
    const int64_t target = static_cast<int64_t>(std::llround((anchor + state.origin) * AV_TIME_BASE));
    const int result = avformat_seek_file(state.format, -1, INT64_MIN, target, target, 0);
    state.deadline = SteadyClock::time_point::max();
    if (result < 0) return state.fail(QStringLiteral("Native seek: %1").arg(avError(result)));
    state.error.clear();
    avcodec_flush_buffers(state.videoCodec);
    if (state.audioCodec) avcodec_flush_buffers(state.audioCodec);
    if (state.subtitleCodec) avcodec_flush_buffers(state.subtitleCodec);
    if (state.resampler) {
        swr_close(state.resampler);
        if (swr_init(state.resampler) < 0) return state.fail(QStringLiteral("Native resampler reset failed"));
    }
    state.receiving = nullptr;
    state.allocationRejected.store(false, std::memory_order_release);
    state.draining = state.videoDrained = state.audioDrained = state.resamplerDrained = false;
    state.videoNextPts = state.audioNextPts = anchor;
    av_packet_unref(state.packet);
    return true;
}

bool NativeMediaDecoder::reconfigureVideoHwdec(const HwdecOptions &hwdec) {
    auto &state = *m_state;
    if (!state.format || state.videoIndex < 0) return state.fail(QStringLiteral("Native decoder not open"));
    auto *candidate = state.openCodec(state.videoIndex, hwdec);
    if (!candidate) return false;
    if (state.receiving == state.videoCodec) state.receiving = nullptr;
    avcodec_free_context(&state.videoCodec);
    state.videoCodec = candidate;
    state.lastVideoFrameFormat = AV_PIX_FMT_NONE;
    state.updateVideoDecoderInfo();
    return true;
}

bool NativeMediaDecoder::selectAudio(int streamIndex) { return m_state->setupAudio(streamIndex); }
bool NativeMediaDecoder::selectSubtitle(int streamIndex) { return m_state->setupSubtitle(streamIndex); }
const NativeMediaInfo &NativeMediaDecoder::info() const { return m_state->info; }
QString NativeMediaDecoder::error() const { return m_state->error; }

} // namespace luma
