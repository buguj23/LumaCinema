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
};

} // namespace luma
