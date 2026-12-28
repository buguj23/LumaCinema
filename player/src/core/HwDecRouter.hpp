#pragma once

#include <QString>

namespace luma {

enum class RenderBackendMode {
    EmbeddedQtGL,
    CinemaDirectWaylandVk
};

struct HwDecDecision {
    QString hwdecOption;
    QString reason;
};

class HwDecRouter {
public:
    // Codec-aware Linux NVIDIA anti-corruption decode routing:
    // - Wayland/Vulkan gpu-next: HEVC/AV1/VP9 -> vulkan zero-copy; H.264 -> nvdec (avoids driver H.264 VkVideo artifacts)
    // - Embedded Qt OpenGL libmpv: nvdec / auto-safe zero-copy CUDA->GL interop
    static HwDecDecision decide(RenderBackendMode mode,
                                const QString &videoCodec,
                                bool isNvidiaPrimary,
                                bool supportsVulkanVideo);

    // LNX-12 & LNX-14: Single authoritative pure function synthesizing the exact mpv `hwdec`
    // option from ALL active state (hwdec toggle, VapourSynth interpolation, backend, GPU vendor,
    // Vulkan Video support, OpenGL RHI fallback). Guarantees final `hwdec` never depends on
    // toggle order and preserves Intel/AMD VA-API under OpenGL fallback!
    static HwDecDecision computeEffectiveHwdec(bool enabled,
                                               bool interpolationActive,
                                               RenderBackendMode mode,
                                               const QString &videoCodec,
                                               bool isNvidiaPrimary,
                                               bool supportsVulkanVideo,
                                               bool glRhiFallback);

    // P2-08: Single canonical normalizer for mpv `hwdec-current` values.
    // Maps "", "no", "false", "none", "auto*" -> "software" so UI never displays raw "no" or "auto".
    static QString normalizeActiveName(const QString &raw);
    static bool isHardwareBackend(const QString &normalized);
    static QString displayLabel(const QString &rawOrNormalized);
};

} // namespace luma
