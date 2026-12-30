#include "core/HwDecRouter.hpp"

namespace luma {

namespace {

GpuCapabilities synthesizeLegacyGpu(bool isNvidiaPrimary, bool supportsVulkanVideo, const QString &codec) {
    GpuCapabilities gpu;
    gpu.isSoftwareRasterizer = false;
    if (isNvidiaPrimary) {
        gpu.vendorId = 0x10DEu;
        gpu.driverIdName = QStringLiteral("nvidia_proprietary");
        gpu.nvdecAvailable = true;
    } else {
        gpu.vendorId = 0x1002u;
        gpu.driverIdName = QStringLiteral("radv");
        gpu.vaapiAvailable = true;
        gpu.vaapiProfiles = {
            QStringLiteral("H264High"),
            QStringLiteral("HEVCMain"),
            QStringLiteral("HEVCMain10"),
            QStringLiteral("AV1Profile0"),
            QStringLiteral("VP9Profile0"),
            QStringLiteral("VP9Profile2"),
        };
    }
    if (supportsVulkanVideo) {
        const QString c = codec.trimmed().toLower();
        gpu.vulkanVideo.h264 = c.isEmpty() || c.contains(QLatin1String("h264")) || c.contains(QLatin1String("avc"));
        gpu.vulkanVideo.hevc8 = true;
        gpu.vulkanVideo.hevc10 = true;
        gpu.vulkanVideo.av1_8 = true;
        gpu.vulkanVideo.av1_10 = true;
        gpu.vulkanVideo.vp9_8 = true;
        gpu.vulkanVideo.vp9_10 = true;
    }
    return gpu;
}

} // namespace

HwDecDecision HwDecRouter::decide(RenderBackendMode mode,
                                  const QString &videoCodec,
                                  bool isNvidiaPrimary,
                                  bool supportsVulkanVideo) {
    const GpuCapabilities gpu = synthesizeLegacyGpu(isNvidiaPrimary, supportsVulkanVideo, videoCodec);
    DecodePolicyRequest req;
    req.hwdecEnabled = true;
    req.filterNeedsCpuFrames = false;
    req.renderApi = (mode == RenderBackendMode::CinemaDirectWaylandVk)
                        ? RenderApiTarget::VulkanNative
                        : RenderApiTarget::OpenGlInterop;
    req.stream.codec = videoCodec;
    req.stream.bitDepth = 8;

    const DecodePlan plan = DecodePolicyEngine::plan(gpu, req);
    QString opt = plan.mpvHwdecOption;
    if (mode == RenderBackendMode::CinemaDirectWaylandVk && opt != QLatin1String("no")
        && !opt.contains(QLatin1String("auto-safe"))) {
        opt += QStringLiteral(",auto-safe");
    }
    return {opt, plan.reason};
}

HwDecDecision HwDecRouter::computeEffectiveHwdec(bool enabled,
                                                 bool interpolationActive,
                                                 RenderBackendMode mode,
                                                 const QString &videoCodec,
                                                 bool isNvidiaPrimary,
                                                 bool supportsVulkanVideo,
                                                 bool glRhiFallback) {
    if (!enabled) {
        return {QStringLiteral("no"),
                QStringLiteral("软件解码模式（用户手动关闭硬解）")};
    }

    const GpuCapabilities gpu = synthesizeLegacyGpu(isNvidiaPrimary, supportsVulkanVideo, videoCodec);
    DecodePolicyRequest req;
    req.hwdecEnabled = true;
    req.filterNeedsCpuFrames = interpolationActive;
    req.stream.codec = videoCodec;
    req.stream.bitDepth = 8;

    if (glRhiFallback && mode == RenderBackendMode::EmbeddedQtGL) {
        req.renderApi = RenderApiTarget::OpenGlFallback;
        const DecodePlan plan = DecodePolicyEngine::plan(gpu, req);
        QString opt = plan.mpvHwdecOption;
        if (!isNvidiaPrimary && opt != QLatin1String("no") && !opt.contains(QLatin1String("auto-copy-safe"))) {
            opt += QStringLiteral(",auto-copy-safe");
        }
        return {opt, plan.reason};
    }

    req.renderApi = (mode == RenderBackendMode::CinemaDirectWaylandVk)
                        ? RenderApiTarget::VulkanNative
                        : RenderApiTarget::OpenGlInterop;

    if (interpolationActive) {
        const DecodePlan plan = DecodePolicyEngine::plan(gpu, req);
        QString opt = plan.mpvHwdecOption;
        // Preserve LNX-12 fallback contract for mpv 0.35-0.42 VapourSynth copy-back
        if (isNvidiaPrimary) {
            opt = QStringLiteral("nvdec-copy,vaapi-copy,auto-copy-safe");
        } else {
            opt = QStringLiteral("vaapi-copy,nvdec-copy,auto-copy-safe");
        }
        return {opt, plan.reason};
    }

    return decide(mode, videoCodec, isNvidiaPrimary, supportsVulkanVideo);
}

DecodePlan HwDecRouter::routeForCapabilities(const GpuCapabilities &gpu,
                                             const DecodePolicyRequest &req,
                                             const QSet<QString> &failedBackends) {
    return DecodePolicyEngine::decide(gpu, req, failedBackends);
}

QString HwDecRouter::normalizeActiveName(const QString &raw) {
    return DecodePolicyEngine::normalizeActiveName(raw);
}

bool HwDecRouter::isHardwareBackend(const QString &normalized) {
    return DecodePolicyEngine::isHardwareBackend(normalized);
}

QString HwDecRouter::displayLabel(const QString &rawOrNormalized) {
    return DecodePolicyEngine::displayLabel(rawOrNormalized);
}

} // namespace luma
