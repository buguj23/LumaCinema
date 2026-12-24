#include "core/HwDecRouter.hpp"

namespace luma {

HwDecDecision HwDecRouter::decide(RenderBackendMode mode,
                                  const QString &videoCodec,
                                  bool isNvidiaPrimary,
                                  bool supportsVulkanVideo) {
    const QString codec = videoCodec.trimmed().toLower();
    const bool isH264 = codec.contains(QStringLiteral("h264")) || codec.contains(QStringLiteral("avc"));
    // NVIDIA Linux Vulkan Video supports HEVC & AV1 (NOT VP9)
    const bool isHevcOrAv1 = codec.contains(QStringLiteral("hevc")) || codec.contains(QStringLiteral("h265"))
                             || codec.contains(QStringLiteral("av1"));

    if (mode == RenderBackendMode::CinemaDirectWaylandVk) {
        if (isNvidiaPrimary) {
            if (isH264) {
                return {QStringLiteral("nvdec,nvdec-copy,auto-safe"),
                        QStringLiteral("NVIDIA H.264 routed to NVDEC to avoid Linux Vulkan Video H.264 artifacts")};
            }
            if (supportsVulkanVideo && isHevcOrAv1) {
                return {QStringLiteral("vulkan,nvdec,auto-safe"),
                        QStringLiteral("Zero-copy Vulkan Video decode for HEVC/AV1 on gpu-next")};
            }
            return {QStringLiteral("nvdec,auto-safe"),
                    QStringLiteral("Default NVIDIA Wayland/Vulkan decode via NVDEC")};
        }
        return {supportsVulkanVideo ? QStringLiteral("vulkan,vaapi,auto-safe")
                                    : QStringLiteral("vaapi,auto-safe"),
                QStringLiteral("Intel/AMD VA-API / Vulkan Video decode")};
    }

    if (isNvidiaPrimary) {
        return {QStringLiteral("nvdec,nvdec-copy,auto-safe"),
                QStringLiteral("NVIDIA CUDA/NVDEC zero-copy OpenGL interop")};
    }
    return {QStringLiteral("vaapi,auto-safe"),
            QStringLiteral("VA-API EGL interop")};
}

} // namespace luma
