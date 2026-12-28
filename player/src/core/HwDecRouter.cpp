#include "core/HwDecRouter.hpp"

namespace luma {

HwDecDecision HwDecRouter::decide(RenderBackendMode mode,
                                  const QString &videoCodec,
                                  bool isNvidiaPrimary,
                                  bool supportsVulkanVideo) {
    const QString codec = videoCodec.trimmed().toLower();
    const bool isH264 = codec.contains(QStringLiteral("h264")) || codec.contains(QStringLiteral("avc"));
    // Modern 2026 NVIDIA/AMD/Intel Vulkan Video supports HEVC, AV1, and dynamically probed VK_KHR_video_decode_vp9!
    const bool isModernVkCodec = codec.contains(QStringLiteral("hevc")) || codec.contains(QStringLiteral("h265"))
                                 || codec.contains(QStringLiteral("av1"))
                                 || codec.contains(QStringLiteral("vp9"));

    if (mode == RenderBackendMode::CinemaDirectWaylandVk) {
        if (isNvidiaPrimary) {
            if (isH264) {
                return {QStringLiteral("nvdec,nvdec-copy,auto-safe"),
                        QStringLiteral("NVIDIA H.264 routed to NVDEC to avoid Linux Vulkan Video H.264 artifacts")};
            }
            if (supportsVulkanVideo && isModernVkCodec) {
                return {QStringLiteral("vulkan,nvdec,auto-safe"),
                        QStringLiteral("Zero-copy Vulkan Video decode (HEVC/AV1/VP9) on gpu-next")};
            }
            return {QStringLiteral("nvdec,auto-safe"),
                    QStringLiteral("Default NVIDIA Wayland/Vulkan decode via NVDEC")};
        }
        return {supportsVulkanVideo ? QStringLiteral("vulkan,vaapi,auto-safe")
                                    : QStringLiteral("vaapi,auto-safe"),
                QStringLiteral("Intel/AMD VA-API / Vulkan Video decode")};
    }

    if (isNvidiaPrimary) {
        return {QStringLiteral("nvdec,nvdec-copy"),
                QStringLiteral("NVIDIA CUDA/NVDEC zero-copy OpenGL interop")};
    }
    return {QStringLiteral("vaapi,vaapi-copy"),
            QStringLiteral("Intel/AMD VA-API EGL interop")};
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

    if (glRhiFallback && mode == RenderBackendMode::EmbeddedQtGL) {
        if (isNvidiaPrimary) {
            // Qt's OpenGL QRhi context corrupts NVIDIA NVDEC/CUDA surfaces after initial presents.
            return {QStringLiteral("no"),
                    QStringLiteral("OpenGL 兼容回退：已禁用 NVDEC 防止花屏，当前使用 CPU 软解（Vulkan 路径保留硬解）")};
        }
        // LNX-14: Intel/AMD VA-API copy works safely in OpenGL RHI without NVDEC corruption!
        return {QStringLiteral("vaapi-copy,auto-copy-safe"),
                interpolationActive
                    ? QStringLiteral("OpenGL 兼容 + 补帧模式：使用 VA-API Copy 硬件解码")
                    : QStringLiteral("OpenGL 兼容回退：使用 VA-API Copy 硬件解码")};
    }

    if (interpolationActive) {
        // LNX-12: VapourSynth / copy-back interpolation ALWAYS requires -copy hwdec regardless of toggle order;
        // use auto-copy-safe so mpv 0.35/0.37 never fall into non-whitelisted decoders (e.g. vdpau wrapper).
        if (isNvidiaPrimary) {
            return {QStringLiteral("nvdec-copy,vaapi-copy,auto-copy-safe"),
                    QStringLiteral("补帧模式 (NVIDIA)：强制 Copy 回读硬解以供 VapourSynth 处理")};
        }
        return {QStringLiteral("vaapi-copy,nvdec-copy,auto-copy-safe"),
                QStringLiteral("补帧模式 (VA-API)：强制 Copy 回读硬解以供 VapourSynth 处理")};
    }

    return decide(mode, videoCodec, isNvidiaPrimary, supportsVulkanVideo);
}

QString HwDecRouter::normalizeActiveName(const QString &raw) {
    const QString norm = raw.trimmed().toLower();
    if (norm.isEmpty()
        || norm == QStringLiteral("no")
        || norm == QStringLiteral("false")
        || norm == QStringLiteral("none")
        || norm == QStringLiteral("sw")
        || norm == QStringLiteral("software")
        || norm.startsWith(QStringLiteral("auto"))) {
        return QStringLiteral("software");
    }
    return norm;
}

bool HwDecRouter::isHardwareBackend(const QString &normalized) {
    return normalizeActiveName(normalized) != QStringLiteral("software");
}

QString HwDecRouter::displayLabel(const QString &rawOrNormalized) {
    const QString norm = normalizeActiveName(rawOrNormalized);
    if (norm == QStringLiteral("software")) {
        return QStringLiteral("软件解码");
    }
    if (norm.startsWith(QStringLiteral("vaapi"))) {
        return QStringLiteral("VAAPI 硬解");
    }
    if (norm.startsWith(QStringLiteral("nvdec")) || norm.startsWith(QStringLiteral("cuda"))) {
        return QStringLiteral("NVDEC 硬解");
    }
    if (norm.startsWith(QStringLiteral("vulkan"))) {
        return QStringLiteral("Vulkan 硬解");
    }
    if (norm.startsWith(QStringLiteral("vdpau"))) {
        return QStringLiteral("VDPAU 硬解");
    }
    if (norm.startsWith(QStringLiteral("drm"))) {
        return QStringLiteral("DRM 硬解");
    }
    return norm.toUpper() + QStringLiteral(" 硬解");
}

} // namespace luma
