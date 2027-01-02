#pragma once

#include "display/VideoViewportItem.hpp"
#include "gpu/VulkanRingInterop.hpp"
#if LUMA_HAS_NATIVE_PLACEBO
#include "video/native/NativePlaceboRenderer.hpp"
#include "video/native/NativeVulkanRing.hpp"
#endif

#include <mpv/render.h>

#include <QImage>
#include <QMetaObject>
#include <QSGNode>
#include <QSize>
#include <QSizeF>
#include <QString>
#include <GL/gl.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>

class QOpenGLFramebufferObject;
class QQuickWindow;
class QRhi;
class QRhiTexture;
class QSGGeometryNode;
class QSGImageNode;
class QSGTexture;

namespace luma {

class VideoPostMaterial;

namespace detail {

class SwUploadQsgTexture;

struct CallbackContext {
    std::weak_ptr<VideoRenderBridge> bridge;
};

// Root scenegraph node owned by Qt Quick's render thread.
// Manages either 3-slot VulkanRingInterop OR 3-slot OpenGL FBO ring + direct QSGImageNode
// (passthrough) or fused QSGGeometryNode + VideoPostMaterial (post-processing) — 0 extra FBOs!
class VideoStageNode final : public QSGNode {
public:
    static constexpr int kRingSlots = VulkanRingInterop::kSlotCount;

    explicit VideoStageNode(std::shared_ptr<VideoRenderBridge> bridge);
    ~VideoStageNode() override;

    void syncAndRender(QQuickWindow *win,
                       const QSizeF &logicalSize,
                       qreal dpr,
                       const VideoPostParams &post);

private:
    enum class FrameRenderOutcome {
        RenderedSlot,
        ReusedSlot,
        DeviceLost,
        Failed,
    };

#if LUMA_HAS_NATIVE_PLACEBO
    void probeNativeSurface(QQuickWindow *window, const std::shared_ptr<NativeVideoBridge> &native,
                            const NativeRenderSnapshot &snapshot);
    void nativeFailure(const std::shared_ptr<NativeVideoBridge> &native, uint64_t generation, const QString &reason);
    void publishNativeStats(const QSize &size, bool presented = false, bool reused = false);
    void cleanupNativeResources();
    void renderNativeFrame(QQuickWindow *window, const QSizeF &logicalSize, const QSize &size,
                           const VideoPostParams &post, const std::shared_ptr<NativeVideoBridge> &native,
                           const NativeRenderSnapshot &snapshot);
#endif

    static bool hasPostShaders();
    void resetImageNodeCache();
    void resetPostNodeCache();
    void attachWindowHooks(QQuickWindow *win);
    void disconnectWindowHooks();
    void onWindowFrameEnded();
    void captureRingTelemetryBeforeTeardown();
    void freeMpvRenderContext();
    void degradeToSoftwareFallback(const QString &reason);
    void presentSoftwareFallback(QQuickWindow *win,
                                 const QSize &pxSize,
                                 const QSizeF &logicalSize,
                                 const VideoPostParams &post);
    void dropQsgTextures();
    bool ensureVulkanRing(const QSize &size);
    bool ensureGlRing(const QSize &size);
    bool ensureMpvContext();
    bool ensureMpvSwContext();
    bool renderMpvSwFrame(QQuickWindow *win, const QSize &size, bool *uploadedOut = nullptr);
    FrameRenderOutcome renderMpvFrame(const QSize &size, int *renderedSlotOut);
    void traceRenderTarget(unsigned int framebuffer, const QSize &size);
    bool renderMpvInto(mpv_render_param *params, const QSize &size);
    QSGTexture *ensureSlotQsgTexture(QQuickWindow *win, int slotIndex, const QSize &size);
    void ensurePassthroughNode(QQuickWindow *win, QSGTexture *tex, const QSizeF &logicalSize,
                               bool textureContentUpdated = false);
    void ensurePostNode(QSGTexture *tex, const QSizeF &logicalSize, const QSize &renderSize,
                        const VideoPostParams &post, bool textureContentUpdated = false);
    void publishStats(const QSize &pxSize);
    void cleanupGraphicsResources();
    void cleanupAll();

    std::shared_ptr<VideoRenderBridge> m_bridge;
#if LUMA_HAS_NATIVE_PLACEBO
    std::unique_ptr<NativePlaceboRenderer> m_nativeRenderer;
    std::unique_ptr<NativeVulkanRing> m_nativeVulkanRing;
    uint64_t m_nativeProbeRevision = 0;
    QRhi *m_nativeProbeRhi = nullptr;
    uint64_t m_nativeLastSerial = 0;
    uint64_t m_nativeGeneration = 0;
    uint64_t m_nativeSettingsRevision = 0;
    NativeFrameColor m_nativeFrameColor{};
    uint64_t m_nativeFailedGeneration = 0;
    QSize m_nativeLastSize;
#endif
    QRhi *m_rhi = nullptr;
    bool m_isVulkan = false;
    int m_lastBackendKind = -1;
    bool m_notifiedInitialStats = false;
    InteropSyncMode m_lastPublishedSyncMode = InteropSyncMode::None;
    int m_lastPublishedFboCopies = -1;
    bool m_lastPublishedZeroGlFinishStall = true;
    uint64_t m_lastPublishedDeviceLostCount = 0;
    QString m_lastPublishedFallbackReason;
    QString m_latchedLowVramWarning;
    QString m_lastPublishedLowVramWarning;

    std::unique_ptr<VulkanRingInterop> m_vkRing;
    bool m_vkFailed = false;
    QString m_interopFallbackReason;
    bool m_useSwFallback = false;
    QImage m_swImage;
    SwUploadQsgTexture *m_swQsgTexture = nullptr;
    QSize m_swTextureSize;
    std::array<QOpenGLFramebufferObject *, kRingSlots> m_glFbos{};
    int m_glInternalFmt = GL_RGBA16F;
    int m_glNextWrite = 0;

    std::array<QRhiTexture *, kRingSlots> m_slotRhiTextures{};
    std::array<QSGTexture *, kRingSlots> m_slotQsgTextures{};
    std::array<quint64, kRingSlots> m_slotGen{};
    quint64 m_ringGeneration = 0;
    int m_activeReadSlot = -1;

    QSGImageNode *m_imageNode = nullptr;
    QSGGeometryNode *m_postNode = nullptr;
    VideoPostMaterial *m_postMat = nullptr;
    QSGTexture *m_lastImageTexture = nullptr;
    QSizeF m_lastImageLogicalSize;
    QSGTexture *m_lastPostTexture = nullptr;
    QSizeF m_lastPostLogicalSize;
    QSize m_lastPostPixelSize;
    VideoPostParams m_lastPostParams;
    bool m_hasPostState = false;

    mpv_render_context *m_renderCtx = nullptr;
    bool m_renderCtxIsSw = false;
    bool m_mpvFailed = false;
    CallbackContext *m_cbCtx = nullptr;
    QQuickWindow *m_attachedWindow = nullptr;
    QMetaObject::Connection m_swapConn;
    QMetaObject::Connection m_afterFrameEndConn;
    QMetaObject::Connection m_sgInvalidatedConn;
    std::atomic<bool> m_pendingSwapReport{false};
    uint64_t m_presentedFrames = 0;
    uint64_t m_reusedRenderFrames = 0;
    uint64_t m_renderFailures = 0;
    uint64_t m_latchedBusyBackpressureCount = 0;
    uint64_t m_latchedFenceTimeoutCount = 0;
    uint64_t m_latchedDeviceLostCount = 0;
    uint64_t m_latchedRetiredFrameSeq = 0;
    uint64_t m_nonVkRetiredFrameSeq = 0;
    int m_traceFramesRemaining = 0;
    bool m_traceInheritedCull = false;
    QString m_lastRenderError;
    QSize m_lastRenderedSize;
};

} // namespace detail

} // namespace luma
