#pragma once

#include <QRectF>
#include <QSize>
#include <QString>
#include <QVariantMap>
#include <algorithm>
#include <cstdint>

namespace luma {

enum class SurfaceHostKind {
    UnifiedSceneGraph, // Route B: direct QSGImageNode / fused QSGMaterialShader (0 extra FBOs)
    WaylandSubsurface, // Route A: dedicated wl_subsurface + Vulkan/libplacebo swapchain (Phase D)
    ExternalWindow,    // Isolated external process window (DirectHdrLauncher legacy fallback)
    Headless,          // Offscreen / CI / --self-test verification target
};

enum class InteropSyncMode {
    None,
    ExternalSemaphoreFd,
    DmabufSyncFile,
    GlFenceRing,
    SharedVulkanQueue,
    SharedOpenGlContext,
};

inline QString surfaceHostKindToString(SurfaceHostKind kind) {
    switch (kind) {
    case SurfaceHostKind::UnifiedSceneGraph: return QStringLiteral("unified_scenegraph");
    case SurfaceHostKind::WaylandSubsurface: return QStringLiteral("wl_subsurface");
    case SurfaceHostKind::ExternalWindow: return QStringLiteral("external_window");
    case SurfaceHostKind::Headless: return QStringLiteral("headless");
    }
    return QStringLiteral("unknown");
}

inline QString interopSyncModeToString(InteropSyncMode mode) {
    switch (mode) {
    case InteropSyncMode::ExternalSemaphoreFd: return QStringLiteral("external_semaphore_fd");
    case InteropSyncMode::DmabufSyncFile: return QStringLiteral("dmabuf_sync_file");
    case InteropSyncMode::GlFenceRing: return QStringLiteral("gl_fence_ring");
    case InteropSyncMode::SharedVulkanQueue: return QStringLiteral("shared_vulkan_queue");
    case InteropSyncMode::SharedOpenGlContext: return QStringLiteral("shared_opengl_context");
    case InteropSyncMode::None: return QStringLiteral("none");
    }
    return QStringLiteral("none");
}

inline int computeSurfaceFboCopiesPerFrame(bool useSwFallback,
                                           bool directSceneGraphNode,
                                           int activeOffscreenOverlayPasses = 0) {
    const int baseCopies = (useSwFallback || !directSceneGraphNode) ? 1 : 0;
    return baseCopies + std::max(0, activeOffscreenOverlayPasses);
}

inline bool computeSurfaceZeroGlFinishStall(InteropSyncMode syncMode,
                                            bool useSwFallback,
                                            bool usedGlFinishFallback = false) {
    if (usedGlFinishFallback) return false;
    switch (syncMode) {
    case InteropSyncMode::ExternalSemaphoreFd:
    case InteropSyncMode::DmabufSyncFile:
    case InteropSyncMode::GlFenceRing:
    case InteropSyncMode::SharedVulkanQueue:
    case InteropSyncMode::SharedOpenGlContext:
        return true;
    case InteropSyncMode::None:
        return useSwFallback;
    }
    return false;
}

// Post-processing parameters fused directly into VideoViewportItem's QSGMaterialShader
// (eliminates QML ShaderEffectSource + ShaderEffect offscreen FBO copy!).
struct VideoPostParams {
    bool enabled = false;
    bool abSplitEnabled = false;
    float abSplitPos = 0.5f;
    float toneLift = 1.0f;
    float casStrength = 0.0f;
    float sdrBoost = 0.0f;
    float hdrSat = 0.0f;
    int hdrAnalysisMode = 0;
    int outPrimaries = 0;
    QRectF videoRect{0.0, 0.0, 1.0, 1.0};

    bool operator==(const VideoPostParams &o) const = default;
};

struct SurfaceHostStats {
    SurfaceHostKind hostKind = SurfaceHostKind::UnifiedSceneGraph;
    InteropSyncMode syncMode = InteropSyncMode::None;
    int fboCopiesPerFrame = 0;
    int ringSlotCount = 0;
    QSize surfacePixelSize;
    QString pixelFormatName;
    QString rendererName;
    QString modifierInfo;
    bool zeroGlFinishStall = true;
    uint64_t presentedFrames = 0;
    uint64_t reusedRenderFrames = 0;
    uint64_t renderFailures = 0;
    QString lastRenderError;
    QString interopFallbackReason;
    uint64_t busyBackpressureCount = 0;
    uint64_t fenceTimeoutCount = 0;
    uint64_t deviceLostCount = 0;
    uint64_t retiredFrameSeq = 0;
    QString fallbackReason;
    QString lowVramWarning;
};

// Abstract presentation host decoupling video decoding/rendering from Qt QML & windowing.
class IVideoSurfaceHost {
public:
    virtual ~IVideoSurfaceHost() = default;

    virtual SurfaceHostKind hostKind() const = 0;
    virtual bool isReady() const = 0;
    virtual void requestFrameUpdate() = 0;
    virtual void setPostParams(const VideoPostParams &params) = 0;
    virtual SurfaceHostStats stats() const = 0;
};

} // namespace luma
