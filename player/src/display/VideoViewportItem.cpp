#define GL_GLEXT_PROTOTYPES 1
#include "display/VideoViewportItem.hpp"
#include "gpu/VulkanRingInterop.hpp"
#if LUMA_HAS_NATIVE_PLACEBO
#include "video/native/NativePlaceboRenderer.hpp"
#include "video/native/NativeVulkanRing.hpp"
#endif

#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>

#include <QDebug>
#include <QFile>
#include <QImage>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFramebufferObjectFormat>
#include <QQuickOpenGLUtils>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGImageNode>
#include <QSGMaterial>
#include <QSGMaterialShader>
#include <QSGTexture>
#include <QTimer>
#include <QVulkanInstance>
#include <GL/gl.h>

#include <rhi/qrhi.h>
#include <rhi/qrhi_platform.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <tuple>

namespace luma {

namespace {

struct CallbackContext {
    std::weak_ptr<VideoRenderBridge> bridge;
};

void *getQtGlProcAddress(void *, const char *name) {
    QOpenGLContext *glctx = QOpenGLContext::currentContext();
    if (!glctx) return nullptr;
    return reinterpret_cast<void *>(glctx->getProcAddress(QByteArray(name)));
}

void *getEglGlProcAddress(void *, const char *name) {
    return VulkanRingInterop::glProcAddress(name);
}

void onMpvRenderUpdate(void *ctx) {
    auto *cb = static_cast<CallbackContext *>(ctx);
    if (!cb) return;
    if (auto br = cb->bridge.lock()) {
        if (!br->alive.load(std::memory_order_acquire)) return;
        if (br->emitter && !br->updateQueued.exchange(true, std::memory_order_acq_rel)) {
            br->emitter->post([](VideoViewportItem *item) { item->onMpvUpdateRequested(); });
        }
    }
}

// Exact std140 layout matching player/shaders/luma_post.frag (128 bytes total)
struct alignas(16) LumaPostUniforms {
    float qt_Matrix[16];     // offset 0   (64 bytes)
    float qt_Opacity;        // offset 64  (4 bytes)
    float abActive;          // offset 68  (4 bytes)
    float abSplitX;          // offset 72  (4 bytes)
    float toneLift;          // offset 76  (4 bytes)
    float casStrength;       // offset 80  (4 bytes)
    float sdrBoost;          // offset 84  (4 bytes)
    float hdrSat;            // offset 88  (4 bytes)
    float hdrAnalysisMode;   // offset 92  (4 bytes)
    float outPrimaries;      // offset 96  (4 bytes)
    float _pad0;             // offset 100 (4 bytes, std140 vec2 align -> 104)
    float texSize[2];        // offset 104 (8 bytes)
    float vidRect[4];        // offset 112 (16 bytes)
};
static_assert(sizeof(LumaPostUniforms) == 128, "LumaPostUniforms must match std140 layout (128 bytes)");

class VideoPostMaterial;

class VideoPostMaterialShader final : public QSGMaterialShader {
public:
    VideoPostMaterialShader() {
        setShaderFileName(VertexStage, QStringLiteral(":/luma/luma_post.vert.qsb"));
        setShaderFileName(FragmentStage, QStringLiteral(":/luma/luma_post.frag.qsb"));
    }

    bool updateUniformData(RenderState &state, QSGMaterial *newMaterial, QSGMaterial *oldMaterial) override;
    void updateSampledImage(RenderState &state, int binding, QSGTexture **texture,
                            QSGMaterial *newMaterial, QSGMaterial *oldMaterial) override;
};

class VideoPostMaterial final : public QSGMaterial {
public:
    VideoPostMaterial() {
        setFlag(Blending, false);
    }

    QSGMaterialType *type() const override {
        static QSGMaterialType kType;
        return &kType;
    }

    QSGMaterialShader *createShader(QSGRendererInterface::RenderMode) const override {
        return new VideoPostMaterialShader();
    }

    int compare(const QSGMaterial *other) const override {
        const auto *o = static_cast<const VideoPostMaterial *>(other);
        const auto key = [](const VideoPostMaterial *m) {
            return std::make_tuple(
                m->texture,
                m->pixelSize.width(),
                m->pixelSize.height(),
                m->params.enabled,
                m->params.abSplitEnabled,
                m->params.abSplitPos,
                m->params.toneLift,
                m->params.casStrength,
                m->params.sdrBoost,
                m->params.hdrSat,
                m->params.hdrAnalysisMode,
                m->params.outPrimaries,
                m->params.videoRect.x(),
                m->params.videoRect.y(),
                m->params.videoRect.width(),
                m->params.videoRect.height());
        };
        const auto a = key(this);
        const auto b = key(o);
        if (a < b) return -1;
        if (b < a) return 1;
        return 0;
    }

    QSGTexture *texture = nullptr;
    QSize pixelSize{1, 1};
    VideoPostParams params;
};

bool VideoPostMaterialShader::updateUniformData(RenderState &state,
                                                QSGMaterial *newMaterial,
                                                QSGMaterial * /*oldMaterial*/) {
    auto *mat = static_cast<VideoPostMaterial *>(newMaterial);
    QByteArray *buf = state.uniformData();
    if (!mat || !buf || buf->size() < static_cast<qsizetype>(sizeof(LumaPostUniforms))) {
        return false;
    }

    LumaPostUniforms u{};
    const QMatrix4x4 m = state.combinedMatrix();
    std::memcpy(u.qt_Matrix, m.constData(), sizeof(u.qt_Matrix));
    u.qt_Opacity = state.opacity();
    u.abActive = mat->params.abSplitEnabled ? 1.0f : 0.0f;
    u.abSplitX = mat->params.abSplitPos;
    u.toneLift = mat->params.toneLift;
    u.casStrength = mat->params.casStrength;
    u.sdrBoost = mat->params.sdrBoost;
    u.hdrSat = mat->params.hdrSat;
    u.hdrAnalysisMode = static_cast<float>(mat->params.hdrAnalysisMode);
    u.outPrimaries = static_cast<float>(mat->params.outPrimaries);
    u._pad0 = 0.0f;
    u.texSize[0] = static_cast<float>(std::max(1, mat->pixelSize.width()));
    u.texSize[1] = static_cast<float>(std::max(1, mat->pixelSize.height()));
    u.vidRect[0] = static_cast<float>(mat->params.videoRect.x());
    u.vidRect[1] = static_cast<float>(mat->params.videoRect.y());
    u.vidRect[2] = static_cast<float>(std::max(0.01, mat->params.videoRect.width()));
    u.vidRect[3] = static_cast<float>(std::max(0.01, mat->params.videoRect.height()));

    std::memcpy(buf->data(), &u, sizeof(u));
    return true;
}

void VideoPostMaterialShader::updateSampledImage(RenderState & /*state*/,
                                                 int binding,
                                                 QSGTexture **texture,
                                                 QSGMaterial *newMaterial,
                                                 QSGMaterial * /*oldMaterial*/) {
    if (binding != 1 || !texture) return;
    auto *mat = static_cast<VideoPostMaterial *>(newMaterial);
    *texture = mat ? mat->texture : nullptr;
}

QRhiTexture::Format ringFormatToRhi(VulkanRingInterop::SurfaceFormat f) {
    switch (f) {
    case VulkanRingInterop::SurfaceFormat::RGBA16F: return QRhiTexture::RGBA16F;
    case VulkanRingInterop::SurfaceFormat::RGB10A2: return QRhiTexture::RGB10A2;
    case VulkanRingInterop::SurfaceFormat::RGBA8: return QRhiTexture::RGBA8;
    }
    return QRhiTexture::RGBA8;
}

// Root scenegraph node owned by Qt Quick's render thread.
// Manages either 3-slot VulkanRingInterop OR 3-slot OpenGL FBO ring + direct QSGImageNode
// (passthrough) or fused QSGGeometryNode + VideoPostMaterial (post-processing) — 0 extra FBOs!
class VideoStageNode final : public QSGNode {
public:
    static constexpr int kRingSlots = VulkanRingInterop::kSlotCount;

    explicit VideoStageNode(std::shared_ptr<VideoRenderBridge> bridge)
        : m_bridge(std::move(bridge)),
          m_traceFramesRemaining(qEnvironmentVariableIntValue("LUMA_SURFACE_TRACE") == 1 ? 64 : 0) {}

    ~VideoStageNode() override {
        cleanupAll();
    }

    void syncAndRender(QQuickWindow *win,
                       const QSizeF &logicalSize,
                       qreal dpr,
                       const VideoPostParams &post) {
        if (!win) return;
        attachWindowHooks(win);
        QRhi *rhi = win->rhi();
        if (!rhi) {
#if LUMA_HAS_NATIVE_PLACEBO
            if (const auto native = m_bridge->nativeBridge()) {
                const auto snapshot = native->snapshot();
                if (snapshot.probeEnabled && m_nativeProbeRevision != snapshot.probeRevision) {
                    native->reportSurfaceCapability(snapshot.probeRevision, false, VideoEngineKind::PlaceboOpenGlNative,
                        QStringLiteral("Native engine requires a usable Qt OpenGL or shared Vulkan RHI"));
                    m_nativeProbeRevision = snapshot.probeRevision;
                }
            }
#endif
            return;
        }

        // Multi-window / graphics context recreation safety: release all GPU/FD objects tied
        // to the previous QRhi before initializing against a new QRhi / VkDevice!
        if (m_rhi && m_rhi != rhi) {
            cleanupGraphicsResources();
        }
        m_rhi = rhi;
        m_isVulkan = (rhi->backend() == QRhi::Vulkan);

        const bool sharesQtGlContext = rhi->backend() == QRhi::OpenGLES2;
        if (sharesQtGlContext) {
            win->beginExternalCommands();
            QQuickOpenGLUtils::resetOpenGLState();
            if (m_traceFramesRemaining > 0) m_traceInheritedCull = glIsEnabled(GL_CULL_FACE);
            glDisable(GL_CULL_FACE);
            glCullFace(GL_BACK);
            glFrontFace(GL_CCW);
        }
        const auto restoreGlState = qScopeGuard([win, sharesQtGlContext] {
            if (sharesQtGlContext) {
                QQuickOpenGLUtils::resetOpenGLState();
                // Qt's reset helper omits culling. Restore its baseline on both
                // sides of the external render, including face/winding state;
                // merely disabling the test is insufficient when QRhi enables
                // culling again without changing a cached face selection.
                glDisable(GL_CULL_FACE);
                glCullFace(GL_BACK);
                glFrontFace(GL_CCW);
                win->endExternalCommands();
            }
        });

        const int backendKind = m_isVulkan ? 1 : ((rhi->backend() == QRhi::OpenGLES2) ? 2 : 3);
        if (m_lastBackendKind != backendKind) {
            m_lastBackendKind = backendKind;
            if (m_bridge && m_bridge->emitter) {
                m_bridge->emitter->post([backendKind](VideoViewportItem *item) {
                    item->notifyRenderBackendKind(backendKind);
                });
            }
        }

        attachWindowHooks(win);

        const QSize pxSize(std::max(1, qRound(logicalSize.width() * dpr)),
                           std::max(1, qRound(logicalSize.height() * dpr)));

#if LUMA_HAS_NATIVE_PLACEBO
        if (const auto native = m_bridge->nativeBridge()) {
            const auto snapshot = native->snapshot();
            if (snapshot.probeEnabled && (m_nativeProbeRevision != snapshot.probeRevision || m_nativeProbeRhi != rhi))
                probeNativeSurface(win, native, snapshot);
            if (m_bridge->probeOnly.load(std::memory_order_acquire)) return;
            if (snapshot.active) {
                renderNativeFrame(win, logicalSize, pxSize, post, native, snapshot);
                return;
            }
        }
        if (m_nativeRenderer) cleanupNativeResources();
#endif

        if (rhi->isDeviceLost()) {
            const QString lostReason = QStringLiteral("Qt QRhi reported device lost");
            if (m_isVulkan && m_vkRing && !m_vkRing->isDeviceLost()) {
                m_vkRing->notifyDeviceLost(lostReason);
            }
            degradeToSoftwareFallback(lostReason);
            publishStats(pxSize);
            return;
        }

        // Guard against presenting or submitting GPU commands into an invalidated swapchain
        // (e.g. after a failed fullscreen resize / depth-stencil allocation under NV_ERR_NO_MEMORY).
        if (QRhiSwapChain *sc = win->swapChain()) {
            if (sc->currentPixelSize().isEmpty() || !sc->renderPassDescriptor()) {
                qWarning() << "[LumaCinema] VideoViewportItem: swapchain invalidated during resize (low VRAM); skipping frame submission";
                dropQsgTextures();
                m_activeReadSlot = -1;
                m_lastRenderedSize = QSize();
                m_latchedLowVramWarning = QStringLiteral("显存不足：窗口缩放重建交换链失败，已安全跳过当前帧以防止崩溃");
                publishStats(pxSize);
                return;
            }
        }

        const bool surfaceOk = m_isVulkan ? ensureVulkanRing(pxSize) : ensureGlRing(pxSize);
        if (!surfaceOk) {
            // Software Vulkan (lavapipe / headless CI) or device-lost fallback:
            // degrade cleanly to MPV_RENDER_API_TYPE_SW -> QSGTexture upload with zero FD/VRAM leaks!
            presentSoftwareFallback(win, pxSize, logicalSize, post);
            return;
        }

        const QSize renderSize = (m_isVulkan && m_vkRing) ? m_vkRing->size() : pxSize;
        int renderedSlot = -1;
        const FrameRenderOutcome outcome = renderMpvFrame(renderSize, &renderedSlot);
        if (outcome == FrameRenderOutcome::DeviceLost) {
            const QString reason = (m_vkRing && !m_vkRing->fallbackReason().isEmpty())
                                       ? m_vkRing->fallbackReason()
                                       : QStringLiteral("Vulkan interop device lost");
            degradeToSoftwareFallback(reason);
            presentSoftwareFallback(win, pxSize, logicalSize, post);
            return;
        }

        const int displaySlot = (outcome == FrameRenderOutcome::RenderedSlot)
                                    ? renderedSlot
                                    : m_activeReadSlot;
        if (displaySlot < 0 || displaySlot >= kRingSlots) {
            publishStats(pxSize);
            return;
        }
        m_activeReadSlot = displaySlot;
        if (m_isVulkan && m_vkRing) {
            m_vkRing->markSlotPresented(displaySlot);
        }

        QSGTexture *tex = ensureSlotQsgTexture(win, displaySlot, renderSize);
        if (!tex) {
            publishStats(pxSize);
            return;
        }

        // Inform QRhi of external GL write so QRhi emits exact layout/memory barrier on main swapchain pass!
        if (m_isVulkan && m_slotRhiTextures[static_cast<size_t>(displaySlot)]) {
            m_slotRhiTextures[static_cast<size_t>(displaySlot)]->setNativeLayout(VK_IMAGE_LAYOUT_GENERAL);
        }

        const bool usePost = post.enabled
                             && QFile::exists(QStringLiteral(":/luma/luma_post.vert.qsb"))
                             && QFile::exists(QStringLiteral(":/luma/luma_post.frag.qsb"));
        if (!usePost) {
            ensurePassthroughNode(win, tex, logicalSize);
        } else {
            ensurePostNode(tex, logicalSize, renderSize, post);
        }

        publishStats(pxSize);
    }

private:
    enum class FrameRenderOutcome {
        RenderedSlot,
        ReusedSlot,
        DeviceLost,
        Failed,
    };

#if LUMA_HAS_NATIVE_PLACEBO
    void probeNativeSurface(QQuickWindow *window, const std::shared_ptr<NativeVideoBridge> &native,
                            const NativeRenderSnapshot &snapshot) {
        m_nativeProbeRevision = snapshot.probeRevision;
        m_nativeProbeRhi = m_rhi;
        const auto kind = m_isVulkan ? VideoEngineKind::PlaceboVulkanNative : VideoEngineKind::PlaceboOpenGlNative;
        const auto unavailable = [&](const QString &reason) {
            native->reportSurfaceCapability(snapshot.probeRevision, false, kind, reason);
        };
        if (m_rhi->isDeviceLost()) { unavailable(QStringLiteral("Qt RHI device is lost")); return; }
        if (m_isVulkan) {
            const auto *handles = static_cast<const QRhiVulkanNativeHandles *>(m_rhi->nativeHandles());
            if (!snapshot.vulkan || !snapshot.vulkan->ready() || !handles
                || snapshot.vulkan->vulkan()->device != handles->dev
                || snapshot.vulkan->vulkan()->phys_device != handles->physDev
                || snapshot.vulkan->vulkan()->queue_graphics.index != handles->gfxQueueFamilyIdx
                || handles->gfxQueueIdx != 0 || snapshot.vulkan->queue() != handles->gfxQueue) {
                unavailable(QStringLiteral("Native Vulkan requires the actual shared device at startup; restart with --native-video-engine"));
                return;
            }
        } else if (m_rhi->backend() != QRhi::OpenGLES2 || !QOpenGLContext::currentContext()) {
            unavailable(QStringLiteral("Native engine requires a current Qt OpenGL or shared Vulkan RHI"));
            return;
        }
        NativePlaceboRenderer renderer;
        if (!(m_isVulkan ? renderer.initializeVulkan(snapshot.vulkan) : renderer.initializeOpenGl())) {
            unavailable(renderer.error());
            return;
        }
        std::unique_ptr<NativeVulkanRing> vulkanProbe;
        std::unique_ptr<QOpenGLFramebufferObject> openGlProbe;
        QRhiTexture::Format format = QRhiTexture::RGBA16F;
        quint64 handle = 0;
        const QSize size(16, 16);
        if (m_isVulkan) {
            vulkanProbe = std::make_unique<NativeVulkanRing>(snapshot.vulkan);
            if (!vulkanProbe->ensure(size, m_rhi->resourceLimit(QRhi::FramesInFlight))) {
                unavailable(vulkanProbe->error());
                return;
            }
            handle = quint64(vulkanProbe->image(0));
        } else {
            QOpenGLFramebufferObjectFormat parameters;
            parameters.setAttachment(QOpenGLFramebufferObject::NoAttachment);
            parameters.setInternalTextureFormat(GL_RGBA16F);
            openGlProbe = std::make_unique<QOpenGLFramebufferObject>(size, parameters);
            if (!openGlProbe->isValid()) {
                parameters.setInternalTextureFormat(GL_RGBA8);
                openGlProbe = std::make_unique<QOpenGLFramebufferObject>(size, parameters);
                format = QRhiTexture::RGBA8;
            }
            if (!openGlProbe->isValid()) { unavailable(QStringLiteral("Native Qt OpenGL target allocation failed")); return; }
            handle = openGlProbe->texture();
        }
        std::unique_ptr<QRhiTexture> imported(m_rhi->newTexture(format, size, 1, {}));
        if (!handle || !imported || !imported->createFrom({handle, m_isVulkan ? int(VK_IMAGE_LAYOUT_UNDEFINED) : 0})) {
            unavailable(QStringLiteral("Native target cannot be imported into actual Qt RHI"));
            return;
        }
        std::unique_ptr<QSGTexture> texture(window->createTextureFromRhiTexture(imported.get(), QQuickWindow::TextureIsOpaque));
        if (!texture) { unavailable(QStringLiteral("Native target cannot be wrapped by actual Qt scenegraph")); return; }
        imported.release();
        auto details = renderer.diagnostics();
        details.insert(QStringLiteral("textureImportProbed"), true);
        details.insert(QStringLiteral("outputColorSpace"), QStringLiteral("rec709_bt1886_100nits_sdr"));
        details.insert(QStringLiteral("physicalHdrAvailable"), false);
        if (m_isVulkan) {
            details.insert(QStringLiteral("deviceName"), snapshot.vulkan->deviceName());
            details.insert(QStringLiteral("deviceUuid"), QString::fromLatin1(snapshot.vulkan->deviceUuid().toHex()));
            details.insert(QStringLiteral("softwareDevice"), snapshot.vulkan->softwareDevice());
            details.insert(QStringLiteral("hardwareDevice"), snapshot.vulkan->hardwareDevice());
        } else {
            const auto *name = glGetString(GL_RENDERER);
            const auto *vendor = glGetString(GL_VENDOR);
            const auto *version = glGetString(GL_VERSION);
            details.insert(QStringLiteral("deviceName"), name ? QString::fromLatin1(reinterpret_cast<const char *>(name)) : QString());
            details.insert(QStringLiteral("vendor"), vendor ? QString::fromLatin1(reinterpret_cast<const char *>(vendor)) : QString());
            details.insert(QStringLiteral("apiVersion"), version ? QString::fromLatin1(reinterpret_cast<const char *>(version)) : QString());
        }
        native->reportSurfaceCapability(snapshot.probeRevision, true, kind, QString(), std::move(details));
    }

    void nativeFailure(const std::shared_ptr<NativeVideoBridge> &native, uint64_t generation, const QString &reason) {
        if (m_nativeFailedGeneration == generation) return;
        m_nativeFailedGeneration = generation;
        ++m_renderFailures;
        m_lastRenderError = reason.isEmpty() ? QStringLiteral("Native video rendering failed") : reason;
        native->reportFailure(generation, m_lastRenderError);
        if (m_bridge->emitter) m_bridge->emitter->post([](VideoViewportItem *item) { item->notifyStatsUpdated(); });
    }

    void publishNativeStats(const QSize &size, bool presented = false, bool reused = false) {
        SurfaceHostStats stats;
        stats.hostKind = SurfaceHostKind::UnifiedSceneGraph;
        stats.syncMode = m_isVulkan ? InteropSyncMode::SharedVulkanQueue : InteropSyncMode::SharedOpenGlContext;
        const int activeOverlayPasses = m_bridge
            ? m_bridge->offscreenOverlayPasses.load(std::memory_order_acquire)
            : 0;
        stats.fboCopiesPerFrame = computeSurfaceFboCopiesPerFrame(
            /*useSwFallback=*/false, /*directSceneGraphNode=*/true, activeOverlayPasses);
        stats.zeroGlFinishStall = computeSurfaceZeroGlFinishStall(
            stats.syncMode, /*useSwFallback=*/false, /*usedGlFinishFallback=*/false);
        stats.ringSlotCount = kRingSlots;
        stats.surfacePixelSize = size;
        stats.pixelFormatName = (m_isVulkan || m_glInternalFmt == GL_RGBA16F) ? QStringLiteral("RGBA16F") : QStringLiteral("RGBA8");
        stats.rendererName = m_isVulkan ? QStringLiteral("libplacebo_vulkan") : QStringLiteral("libplacebo_opengl");
        stats.modifierInfo = m_isVulkan ? QStringLiteral("same-device-native-image") : QStringLiteral("same-context-native-fbo");
        stats.renderFailures = m_renderFailures;
        stats.lastRenderError = m_lastRenderError;
        if (m_nativeVulkanRing) {
            const auto telemetry = m_nativeVulkanRing->telemetry();
            stats.busyBackpressureCount = telemetry.busyBackpressureCount;
            stats.fenceTimeoutCount = telemetry.fenceTimeoutCount;
            stats.deviceLostCount = telemetry.deviceLostCount;
            stats.retiredFrameSeq = telemetry.retiredFrameSeq;
            stats.fallbackReason = telemetry.fallbackReason;
        }
        m_bridge->updateNativeStats(stats, presented, reused);
        const bool notifyNeeded = !m_notifiedInitialStats
            || stats.syncMode != m_lastPublishedSyncMode
            || stats.fboCopiesPerFrame != m_lastPublishedFboCopies
            || stats.zeroGlFinishStall != m_lastPublishedZeroGlFinishStall
            || stats.deviceLostCount != m_lastPublishedDeviceLostCount
            || stats.fallbackReason != m_lastPublishedFallbackReason;
        if (notifyNeeded && m_bridge->emitter) {
            m_notifiedInitialStats = true;
            m_lastPublishedSyncMode = stats.syncMode;
            m_lastPublishedFboCopies = stats.fboCopiesPerFrame;
            m_lastPublishedZeroGlFinishStall = stats.zeroGlFinishStall;
            m_lastPublishedDeviceLostCount = stats.deviceLostCount;
            m_lastPublishedFallbackReason = stats.fallbackReason;
            m_bridge->emitter->post([](VideoViewportItem *item) { item->notifyStatsUpdated(); });
        }
    }

    void cleanupNativeResources() {
        if (!m_nativeRenderer && !m_nativeVulkanRing) return;
        if (const auto native = m_bridge->nativeBridge()) native->reportInvalidated(m_nativeGeneration);
        dropQsgTextures();
        m_nativeRenderer.reset();
        if (m_nativeVulkanRing) {
            const auto telemetry = m_nativeVulkanRing->telemetry();
            m_latchedBusyBackpressureCount = std::max(m_latchedBusyBackpressureCount, telemetry.busyBackpressureCount);
            m_latchedFenceTimeoutCount = std::max(m_latchedFenceTimeoutCount, telemetry.fenceTimeoutCount);
            m_latchedDeviceLostCount = std::max(m_latchedDeviceLostCount, telemetry.deviceLostCount);
            m_latchedRetiredFrameSeq = std::max(m_latchedRetiredFrameSeq, telemetry.retiredFrameSeq);
            m_nativeVulkanRing.reset();
        }
        m_activeReadSlot = -1;
        m_nativeLastSerial = m_nativeGeneration = m_nativeSettingsRevision = m_nativeFailedGeneration = 0;
        m_nativeLastSize = {};
    }

    void renderNativeFrame(QQuickWindow *window, const QSizeF &logicalSize, const QSize &size,
                           const VideoPostParams &post, const std::shared_ptr<NativeVideoBridge> &native,
                           const NativeRenderSnapshot &snapshot) {
        if (m_rhi->isDeviceLost()) {
            nativeFailure(native, snapshot.generation, QStringLiteral("Qt RHI device lost during native playback"));
            publishNativeStats(size);
            return;
        }
        if (!m_nativeRenderer) {
            if (m_isVulkan) {
                const auto *handles = static_cast<const QRhiVulkanNativeHandles *>(m_rhi->nativeHandles());
                if (!snapshot.vulkan || !snapshot.vulkan->ready() || !handles
                    || snapshot.vulkan->vulkan()->device != handles->dev
                    || snapshot.vulkan->vulkan()->phys_device != handles->physDev
                    || snapshot.vulkan->vulkan()->queue_graphics.index != handles->gfxQueueFamilyIdx
                    || handles->gfxQueueIdx != 0 || snapshot.vulkan->queue() != handles->gfxQueue) {
                    nativeFailure(native, snapshot.generation, QStringLiteral("Native Vulkan requires an opted-in shared device at startup; restart with --native-video-engine"));
                    publishNativeStats(size);
                    return;
                }
            } else if (m_rhi->backend() != QRhi::OpenGLES2) {
                nativeFailure(native, snapshot.generation, QStringLiteral("Native rendering requires a usable Qt OpenGL or shared Vulkan RHI"));
                publishNativeStats(size);
                return;
            }
            freeMpvRenderContext();
            dropQsgTextures();
            if (m_vkRing) { m_vkRing->shutdown(); m_vkRing.reset(); }
            m_activeReadSlot = -1;
            m_nativeRenderer = std::make_unique<NativePlaceboRenderer>();
            const bool initialized = m_isVulkan ? m_nativeRenderer->initializeVulkan(snapshot.vulkan)
                                                : m_nativeRenderer->initializeOpenGl();
            if (!initialized) {
                nativeFailure(native, snapshot.generation, m_nativeRenderer->error());
                publishNativeStats(size);
                return;
            }
            if (m_isVulkan) m_nativeVulkanRing = std::make_unique<NativeVulkanRing>(snapshot.vulkan);
        }
        if (!snapshot.frame || m_nativeFailedGeneration == snapshot.generation) {
            publishNativeStats(size);
            return;
        }
        const bool fresh = snapshot.generation != m_nativeGeneration || snapshot.frame->serial != m_nativeLastSerial;
        const bool redraw = fresh || size != m_nativeLastSize || snapshot.settings.revision != m_nativeSettingsRevision || m_activeReadSlot < 0;
        bool rendered = false;
        if (redraw) {
            int slot = -1;
            if (m_isVulkan) {
                if (m_nativeVulkanRing->size() != size) {
                    dropQsgTextures();
                    m_activeReadSlot = -1;
                }
                if (!m_nativeVulkanRing->ensure(size, m_rhi->resourceLimit(QRhi::FramesInFlight))) {
                    nativeFailure(native, snapshot.generation, m_nativeVulkanRing->error());
                    publishNativeStats(size);
                    return;
                }
                const auto acquired = m_nativeVulkanRing->acquire(slot);
                if (acquired == RingAcquireStatus::Busy) {
                    if (m_activeReadSlot < 0) native->reportInvalidated(m_nativeGeneration);
                    if (m_bridge->emitter) m_bridge->emitter->post([](VideoViewportItem *item) { item->scheduleBackoffRetry(4); });
                } else if (acquired == RingAcquireStatus::Acquired) {
                    rendered = m_nativeVulkanRing->releaseForRender(slot)
                        && m_nativeRenderer->renderToTexture(snapshot, m_nativeVulkanRing->texture(slot))
                        && m_nativeVulkanRing->finishRender(slot);
                    if (!rendered) m_nativeVulkanRing->abort(slot);
                } else {
                    nativeFailure(native, snapshot.generation, m_nativeVulkanRing->error());
                }
                m_ringGeneration = m_nativeVulkanRing->generation();
            } else {
                if (size != m_nativeLastSize) m_nativeRenderer->invalidateTargets();
                if (!ensureGlRing(size)) {
                    nativeFailure(native, snapshot.generation, QStringLiteral("Native OpenGL FBO ring initialization failed"));
                    publishNativeStats(size);
                    return;
                }
                slot = m_glNextWrite;
                const auto *framebuffer = m_glFbos[static_cast<size_t>(slot)];
                rendered = m_nativeRenderer->renderToGlFramebuffer(snapshot, framebuffer->handle(), framebuffer->texture(), size, m_glInternalFmt);
                if (rendered) m_glNextWrite = (m_glNextWrite + 1) % kRingSlots;
            }
            if (slot >= 0 && !rendered) {
                const QString reason = !m_nativeRenderer->error().isEmpty() ? m_nativeRenderer->error()
                    : (m_nativeVulkanRing ? m_nativeVulkanRing->error() : QStringLiteral("Native render submission failed"));
                nativeFailure(native, snapshot.generation, reason);
            }
            if (rendered) {
                m_activeReadSlot = slot;
                m_nativeLastSerial = snapshot.frame->serial;
                m_nativeGeneration = snapshot.generation;
                m_nativeSettingsRevision = snapshot.settings.revision;
                m_nativeFrameColor = snapshot.frame->color();
                m_nativeLastSize = size;
                m_lastRenderError.clear();
            }
        }
        if (m_activeReadSlot >= 0) {
            auto *texture = ensureSlotQsgTexture(window, m_activeReadSlot, size);
            if (!texture) nativeFailure(native, snapshot.generation, QStringLiteral("Native Qt texture import failed"));
            else {
                if (m_isVulkan && m_slotRhiTextures[static_cast<size_t>(m_activeReadSlot)])
                    m_slotRhiTextures[static_cast<size_t>(m_activeReadSlot)]->setNativeLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                const bool usePost = post.enabled && QFile::exists(QStringLiteral(":/luma/luma_post.vert.qsb"))
                    && QFile::exists(QStringLiteral(":/luma/luma_post.frag.qsb"));
                if (usePost) ensurePostNode(texture, logicalSize, size, post);
                else ensurePassthroughNode(window, texture, logicalSize);
                if (m_nativeVulkanRing) m_nativeVulkanRing->markPresented(m_activeReadSlot);
                if (m_nativeGeneration == snapshot.generation && m_nativeFailedGeneration != snapshot.generation) {
                    bool presented = false;
                    bool published = false;
                    const bool becameReady = native->reportRendered(snapshot.generation, m_nativeLastSerial,
                        m_nativeSettingsRevision,
                        m_isVulkan ? VideoEngineKind::PlaceboVulkanNative : VideoEngineKind::PlaceboOpenGlNative,
                        m_nativeFrameColor,
                        [&](bool freshFrame) {
                            presented = freshFrame;
                            publishNativeStats(size, freshFrame, !freshFrame);
                            published = true;
                        },
                        m_nativeRenderer && m_nativeRenderer->lastFrameZeroCopyImport());
                    if (presented) m_bridge->notifyFramePresented(true);
                    if (becameReady && m_bridge->emitter)
                        m_bridge->emitter->post([](VideoViewportItem *item) { item->notifyRenderReady(); });
                    if (published) return;
                }
            }
        }
        publishNativeStats(size);
    }
#endif

    void attachWindowHooks(QQuickWindow *win) {
        if (win == m_attachedWindow) return;
        disconnectWindowHooks();
        m_attachedWindow = win;
        if (win) {
            m_swapConn = QObject::connect(win, &QQuickWindow::frameSwapped, win, [this]() {
                if (m_renderCtx && m_pendingSwapReport.exchange(false, std::memory_order_acq_rel)) {
                    mpv_render_context_report_swap(m_renderCtx);
                }
            }, Qt::DirectConnection);

            // Real frame-read lifecycle hook: runs on Qt's render thread right AFTER QRhi::endFrame()
            // submits the swapchain command buffer to the Vulkan graphics queue!
            m_afterFrameEndConn = QObject::connect(win, &QQuickWindow::afterFrameEnd, win, [this]() {
                onWindowFrameEnded();
            }, Qt::DirectConnection);

            // Guarantees Vulkan child resources are freed BEFORE Qt tears down QRhi/VkDevice.
            m_sgInvalidatedConn = QObject::connect(win, &QQuickWindow::sceneGraphInvalidated, win, [this]() {
                cleanupGraphicsResources();
            }, Qt::DirectConnection);
        }
    }

    void disconnectWindowHooks() {
        if (m_swapConn) {
            QObject::disconnect(m_swapConn);
            m_swapConn = {};
        }
        if (m_afterFrameEndConn) {
            QObject::disconnect(m_afterFrameEndConn);
            m_afterFrameEndConn = {};
        }
        if (m_sgInvalidatedConn) {
            QObject::disconnect(m_sgInvalidatedConn);
            m_sgInvalidatedConn = {};
        }
        m_attachedWindow = nullptr;
    }

    void onWindowFrameEnded() {
        if (m_renderCtx && m_pendingSwapReport.exchange(false, std::memory_order_acq_rel)) {
            mpv_render_context_report_swap(m_renderCtx);
        }
        if (!m_rhi || m_rhi->isDeviceLost()) {
            return;
        }
        if (m_attachedWindow) {
            if (QRhiSwapChain *sc = m_attachedWindow->swapChain()) {
                if (sc->currentPixelSize().isEmpty() || !sc->renderPassDescriptor()) {
                    return;
                }
            }
        }
#if LUMA_HAS_NATIVE_PLACEBO
        if (m_nativeVulkanRing) {
            const auto result = m_nativeVulkanRing->frameEnded();
            if (!result.ok || result.retryAction == RetryScheduleAction::FallbackRequired) {
                if (const auto native = m_bridge->nativeBridge())
                    nativeFailure(native, native->snapshot().generation, m_nativeVulkanRing->error());
            } else if (result.retryAction == RetryScheduleAction::WakeNextFrame) {
                if (m_bridge->emitter && !m_bridge->updateQueued.exchange(true, std::memory_order_acq_rel))
                    m_bridge->emitter->post([](VideoViewportItem *item) { item->onMpvUpdateRequested(); });
            } else if (result.retryAction == RetryScheduleAction::BackoffTimer && m_bridge->emitter) {
                const int delay = result.backoffDelayMs;
                m_bridge->emitter->post([delay](VideoViewportItem *item) { item->scheduleBackoffRetry(delay); });
            }
            return;
        }
#endif
        if (m_isVulkan && m_vkRing) {
            const RingFrameEndResult frameRes = m_vkRing->onFrameEnded();
            if (m_vkRing->isDeviceLost() || frameRes.retryAction == RetryScheduleAction::FallbackRequired) {
                captureRingTelemetryBeforeTeardown();
                if (m_bridge) {
                    m_bridge->backpressureActive.store(false, std::memory_order_release);
                    if (m_bridge->emitter && !m_bridge->updateQueued.exchange(true, std::memory_order_acq_rel)) {
                        m_bridge->emitter->post([](VideoViewportItem *item) { item->onMpvUpdateRequested(); });
                    }
                }
                return;
            }
            if (frameRes.retryAction == RetryScheduleAction::WakeNextFrame) {
                if (m_bridge) {
                    m_bridge->backpressureActive.store(false, std::memory_order_release);
                    if (m_bridge->emitter && !m_bridge->updateQueued.exchange(true, std::memory_order_acq_rel)) {
                        m_bridge->emitter->post([](VideoViewportItem *item) { item->onMpvUpdateRequested(); });
                    }
                }
            } else if (frameRes.retryAction == RetryScheduleAction::BackoffTimer) {
                // Slow GPU still holds all slots: schedule ONE bounded backoff timer on GUI thread
                // instead of an immediate GUI retry busy-loop!
                const int delayMs = frameRes.backoffDelayMs;
                if (m_bridge && m_bridge->emitter) {
                    m_bridge->emitter->post([delayMs](VideoViewportItem *item) {
                        item->scheduleBackoffRetry(delayMs);
                    });
                }
            }
            return;
        }
        ++m_nonVkRetiredFrameSeq;
    }

    void captureRingTelemetryBeforeTeardown() {
        if (!m_vkRing) return;
        const auto t = m_vkRing->telemetry();
        m_latchedBusyBackpressureCount = std::max(m_latchedBusyBackpressureCount, t.busyBackpressureCount);
        m_latchedFenceTimeoutCount = std::max(m_latchedFenceTimeoutCount, t.fenceTimeoutCount);
        m_latchedDeviceLostCount = std::max(m_latchedDeviceLostCount, t.deviceLostCount);
        m_latchedRetiredFrameSeq = std::max(m_latchedRetiredFrameSeq, t.retiredFrameSeq);
        if (!t.fallbackReason.isEmpty()) {
            m_interopFallbackReason = t.fallbackReason;
        }
        if (!m_vkRing->lowVramWarning().isEmpty()) {
            m_latchedLowVramWarning = m_vkRing->lowVramWarning();
        }
    }

    void freeMpvRenderContext() {
        if (!m_renderCtx) return;
        if (m_bridge && m_bridge->emitter) {
            m_bridge->emitter->post([](VideoViewportItem *item) { item->notifyMpvContextReady(false); });
        }
        mpv_render_context_set_update_callback(m_renderCtx, nullptr, nullptr);
        const bool needEglMakeCurrent = (!m_renderCtxIsSw && m_isVulkan && m_vkRing
                                         && !m_vkRing->isDeviceLost());
        if (needEglMakeCurrent) {
            m_vkRing->makeCurrent();
        }
        mpv_render_context_free(m_renderCtx);
        m_renderCtx = nullptr;
        m_renderCtxIsSw = false;
        if (needEglMakeCurrent && m_vkRing) {
            m_vkRing->doneCurrent();
        }
        delete m_cbCtx;
        m_cbCtx = nullptr;
    }

    void degradeToSoftwareFallback(const QString &reason) {
        captureRingTelemetryBeforeTeardown();
        if (!reason.isEmpty()) {
            m_interopFallbackReason = reason;
        }
        dropQsgTextures();
        if (m_renderCtx && !m_renderCtxIsSw) {
            freeMpvRenderContext();
        }
        if (m_vkRing) {
            m_vkRing->shutdown();
            m_vkRing.reset();
        }
        m_vkFailed = true;
        m_useSwFallback = true;
        m_mpvFailed = false;
        m_activeReadSlot = -1;
        m_lastRenderedSize = QSize();
        if (m_bridge) {
            m_bridge->backpressureActive.store(false, std::memory_order_release);
            m_bridge->backoffWakeQueued.store(false, std::memory_order_release);
        }
    }

    void presentSoftwareFallback(QQuickWindow *win,
                                 const QSize &pxSize,
                                 const QSizeF &logicalSize,
                                 const VideoPostParams &post) {
        m_useSwFallback = true;
        if (!m_rhi || m_rhi->isDeviceLost()) {
            publishStats(pxSize);
            return;
        }
        if (!renderMpvSwFrame(win, pxSize) || !m_swQsgTexture) {
            publishStats(pxSize);
            return;
        }
        const bool usePost = post.enabled
                             && QFile::exists(QStringLiteral(":/luma/luma_post.vert.qsb"))
                             && QFile::exists(QStringLiteral(":/luma/luma_post.frag.qsb"));
        if (!usePost) ensurePassthroughNode(win, m_swQsgTexture, logicalSize);
        else ensurePostNode(m_swQsgTexture, logicalSize, pxSize, post);
        publishStats(pxSize);
    }

    void dropQsgTextures() {
        // Clear child node references before deleting QSGTextures
        if (m_imageNode) {
            removeChildNode(m_imageNode);
            delete m_imageNode;
            m_imageNode = nullptr;
        }
        if (m_postNode) {
            removeChildNode(m_postNode);
            delete m_postNode;
            m_postNode = nullptr;
            m_postMat = nullptr;
        }
        for (int i = 0; i < kRingSlots; ++i) {
            // QQuickWindow::createTextureFromRhiTexture() transfers ownership of QRhiTexture
            // to QSGTexture! Deleting m_slotQsgTextures[i] frees its QRhiTexture automatically.
            delete m_slotQsgTextures[static_cast<size_t>(i)];
            m_slotQsgTextures[static_cast<size_t>(i)] = nullptr;
            m_slotRhiTextures[static_cast<size_t>(i)] = nullptr; // non-owning observer
            m_slotGen[static_cast<size_t>(i)] = 0;
        }
        delete m_swQsgTexture;
        m_swQsgTexture = nullptr;
    }

    bool ensureVulkanRing(const QSize &size) {
        if (m_vkFailed) return false;
        const QSize clamped(std::max(128, size.width()), std::max(128, size.height()));
        if (!m_vkRing) {
            auto *nh = const_cast<QRhiVulkanNativeHandles *>(
                static_cast<const QRhiVulkanNativeHandles *>(m_rhi->nativeHandles()));
            if (!nh || nh->dev == VK_NULL_HANDLE || nh->physDev == VK_NULL_HANDLE || !nh->inst) {
                degradeToSoftwareFallback(QStringLiteral("Qt Vulkan device handles unavailable"));
                return false;
            }
            m_vkRing = std::make_unique<VulkanRingInterop>();
            const int rhiFramesInFlight = m_rhi ? m_rhi->resourceLimit(QRhi::FramesInFlight) : 2;
            m_vkRing->setMaxFramesInFlight(std::max(2, rhiFramesInFlight));
            const auto hints = m_bridge ? m_bridge->scanoutFormatHints() : QVector<WaylandDmabufFormat>{};
            QString err;
            if (!m_vkRing->initialize(nh->inst->vkInstance(), nh->physDev, nh->dev,
                                      nh->gfxQueueFamilyIdx, nh->gfxQueueIdx, clamped, hints, &err)) {
                degradeToSoftwareFallback(err);
                return false;
            }
            m_ringGeneration = m_vkRing->generation();
            return true;
        }
        if (m_vkRing->isDeviceLost()) {
            degradeToSoftwareFallback(m_vkRing->fallbackReason());
            return false;
        }
        if (m_vkRing->size() != clamped) {
            dropQsgTextures();
            m_activeReadSlot = -1;
            m_lastRenderedSize = QSize();
            QString err;
            if (!m_vkRing->resize(clamped, &err)) {
                degradeToSoftwareFallback(err);
                return false;
            }
            m_ringGeneration = m_vkRing->generation();
        }
        return true;
    }

    bool ensureGlRing(const QSize &size) {
        if (m_glFbos[0] && m_glFbos[0]->size() == size) {
            return true;
        }
        dropQsgTextures();
        m_activeReadSlot = -1;
        m_lastRenderedSize = QSize();
        for (auto &fbo : m_glFbos) {
            if (fbo && QOpenGLContext::currentContext()) {
                delete fbo;
            }
            fbo = nullptr;
        }
        if (!QOpenGLContext::currentContext()) return false;

        auto allocateRing = [&](int internalFmt) -> bool {
            QOpenGLFramebufferObjectFormat fmt;
            fmt.setAttachment(QOpenGLFramebufferObject::NoAttachment);
            fmt.setInternalTextureFormat(internalFmt);
            for (int i = 0; i < kRingSlots; ++i) {
                auto *fbo = new QOpenGLFramebufferObject(size, fmt);
                if (!fbo->isValid()) {
                    delete fbo;
                    for (auto &prev : m_glFbos) {
                        delete prev;
                        prev = nullptr;
                    }
                    return false;
                }
                m_glFbos[static_cast<size_t>(i)] = fbo;
            }
            m_glInternalFmt = internalFmt;
            return true;
        };

        if (!allocateRing(GL_RGBA16F)) {
            if (!allocateRing(GL_RGBA8)) {
                return false;
            }
            m_latchedLowVramWarning = QStringLiteral("显存不足：OpenGL 渲染环已自动降级为 RGBA8");
        }
        ++m_ringGeneration;
        m_glNextWrite = 0;
        return true;
    }

    bool ensureMpvContext() {
        if (m_renderCtx && !m_renderCtxIsSw) {
            if (m_bridge && m_bridge->mpvContextReadyReconfirmRequested.exchange(false, std::memory_order_acq_rel)
                && m_bridge->emitter) {
                m_bridge->emitter->post([](VideoViewportItem *item) {
                    item->notifyRenderReady();
                    item->notifyMpvContextReady(true);
                });
            }
            return true;
        }
        if (m_renderCtx && m_renderCtxIsSw) {
            freeMpvRenderContext();
        }
        if (m_mpvFailed || !m_bridge) return false;
        mpv_handle *mpv = m_bridge->mpv.load(std::memory_order_acquire);
        if (!mpv) return false;

        if (m_isVulkan) {
            if (!m_vkRing || m_vkRing->isDeviceLost() || !m_vkRing->makeCurrent()) {
                if (!m_vkRing || !m_vkRing->isDeviceLost()) {
                    m_mpvFailed = true;
                }
                return false;
            }
        } else if (!QOpenGLContext::currentContext()) {
            return false;
        }

        mpv_opengl_init_params glParams{
            m_isVulkan ? getEglGlProcAddress : getQtGlProcAddress,
            nullptr,
        };
        int advanced = 0; // Keep ADVANCED_CONTROL=0 to guarantee zero 3-thread deadlock
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, const_cast<char *>(MPV_RENDER_API_TYPE_OPENGL)},
            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glParams},
            {MPV_RENDER_PARAM_ADVANCED_CONTROL, &advanced},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        const int rc = mpv_render_context_create(&m_renderCtx, mpv, params);
        if (m_isVulkan && m_vkRing) {
            m_vkRing->doneCurrent();
        }
        if (rc >= 0) {
            m_renderCtxIsSw = false;
            m_cbCtx = new CallbackContext{m_bridge};
            mpv_render_context_set_update_callback(m_renderCtx, onMpvRenderUpdate, m_cbCtx);
            m_bridge->mpvContextReadyReconfirmRequested.store(false, std::memory_order_release);
            if (m_bridge->emitter) {
                m_bridge->emitter->post([](VideoViewportItem *item) {
                    item->notifyRenderReady();
                    item->notifyMpvContextReady(true);
                });
            }
            return true;
        }
        m_mpvFailed = true;
        qWarning() << "[LumaCinema] VideoViewportItem mpv_render_context_create failed:"
                   << rc << mpv_error_string(rc);
        return false;
    }

    bool ensureMpvSwContext() {
        if (m_renderCtx && m_renderCtxIsSw) {
            if (m_bridge && m_bridge->mpvContextReadyReconfirmRequested.exchange(false, std::memory_order_acq_rel)
                && m_bridge->emitter) {
                m_bridge->emitter->post([](VideoViewportItem *item) {
                    item->notifyRenderReady();
                    item->notifyMpvContextReady(true);
                });
            }
            return true;
        }
        if (m_renderCtx && !m_renderCtxIsSw) {
            freeMpvRenderContext();
        }
        if (m_mpvFailed || !m_bridge) return false;
        mpv_handle *mpv = m_bridge->mpv.load(std::memory_order_acquire);
        if (!mpv) return false;
        int advanced = 0;
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, const_cast<char *>(MPV_RENDER_API_TYPE_SW)},
            {MPV_RENDER_PARAM_ADVANCED_CONTROL, &advanced},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        const int rc = mpv_render_context_create(&m_renderCtx, mpv, params);
        if (rc >= 0) {
            m_renderCtxIsSw = true;
            m_cbCtx = new CallbackContext{m_bridge};
            mpv_render_context_set_update_callback(m_renderCtx, onMpvRenderUpdate, m_cbCtx);
            m_bridge->mpvContextReadyReconfirmRequested.store(false, std::memory_order_release);
            if (m_bridge->emitter) {
                m_bridge->emitter->post([](VideoViewportItem *item) {
                    item->notifyRenderReady();
                    item->notifyMpvContextReady(true);
                });
            }
            return true;
        }
        m_mpvFailed = true;
        qWarning() << "[LumaCinema] VideoViewportItem SW render context failed:"
                   << rc << mpv_error_string(rc);
        return false;
    }

    bool renderMpvSwFrame(QQuickWindow *win, const QSize &size) {
        if (!ensureMpvSwContext() || !m_renderCtx || !m_bridge
            || !m_bridge->alive.load(std::memory_order_acquire)) {
            return false;
        }
        if (m_swImage.size() != size || m_swImage.format() != QImage::Format_RGBA8888) {
            m_swImage = QImage(size, QImage::Format_RGBA8888);
            m_swImage.fill(Qt::black);
        }

        const uint64_t flags = mpv_render_context_update(m_renderCtx);
        const bool isFreshFrame = (flags & MPV_RENDER_UPDATE_FRAME) != 0;
        if (!isFreshFrame && m_swQsgTexture && m_lastRenderedSize == size) {
            ++m_reusedRenderFrames;
            return true;
        }

        int swSize[2] = {size.width(), size.height()};
        size_t stride = static_cast<size_t>(m_swImage.bytesPerLine());
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_SW_SIZE, swSize},
            {MPV_RENDER_PARAM_SW_FORMAT, const_cast<char *>("rgba")},
            {MPV_RENDER_PARAM_SW_STRIDE, &stride},
            {MPV_RENDER_PARAM_SW_POINTER, m_swImage.bits()},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };
        if (!renderMpvInto(params, size)) return false;

        if (m_swapConn) {
            m_pendingSwapReport.store(true, std::memory_order_release);
        } else {
            mpv_render_context_report_swap(m_renderCtx);
        }

        QSGTexture *nextTex = win->createTextureFromImage(m_swImage, QQuickWindow::TextureIsOpaque);
        if (!nextTex) return false;
        nextTex->setFiltering(QSGTexture::Linear);
        nextTex->setHorizontalWrapMode(QSGTexture::ClampToEdge);
        nextTex->setVerticalWrapMode(QSGTexture::ClampToEdge);
        if (m_imageNode) m_imageNode->setTexture(nextTex);
        if (m_postMat) m_postMat->texture = nextTex;
        delete m_swQsgTexture;
        m_swQsgTexture = nextTex;
        m_lastRenderedSize = size;

        ++m_presentedFrames;
        if (!m_bridge->paused.load(std::memory_order_relaxed)) {
            m_bridge->notifyFramePresented(isFreshFrame);
        }
        return true;
    }

    FrameRenderOutcome renderMpvFrame(const QSize &size, int *renderedSlotOut) {
        if (renderedSlotOut) *renderedSlotOut = -1;
        if (m_isVulkan && (!m_vkRing || m_vkRing->isDeviceLost())) {
            return FrameRenderOutcome::DeviceLost;
        }
        if (!ensureMpvContext() || !m_renderCtx || !m_bridge
            || !m_bridge->alive.load(std::memory_order_acquire)) {
            if (m_isVulkan && m_vkRing && m_vkRing->isDeviceLost()) {
                return FrameRenderOutcome::DeviceLost;
            }
            return FrameRenderOutcome::Failed;
        }
        if (m_isVulkan && !m_vkRing->makeCurrent()) {
            return m_vkRing->isDeviceLost() ? FrameRenderOutcome::DeviceLost : FrameRenderOutcome::Failed;
        }

        const uint64_t flags = mpv_render_context_update(m_renderCtx);
        // The callback only requests update(); only UPDATE_FRAME authorizes a
        // new frame. Administrative wakeups must not rerender paused textures.
        const bool isFreshFrame = (flags & MPV_RENDER_UPDATE_FRAME) != 0;
        if (!isFreshFrame && m_activeReadSlot >= 0 && m_lastRenderedSize == size) {
            ++m_reusedRenderFrames;
            if (m_isVulkan) m_vkRing->doneCurrent();
            return FrameRenderOutcome::ReusedSlot;
        }

        int slotIdx = -1;
        unsigned int glFbo = 0;
        int glInternalFmt = m_glInternalFmt;
        int depth = 8;

        if (m_isVulkan) {
            const auto acq = m_vkRing->acquireWriteSlot();
            if (acq.status == VulkanRingInterop::AcquireStatus::DeviceLost) {
                m_vkRing->doneCurrent();
                return FrameRenderOutcome::DeviceLost;
            }
            if (acq.status == VulkanRingInterop::AcquireStatus::Busy) {
                // Slow GPU / all 3 slots in flight: NEVER overwrite an in-flight slot and
                // NEVER spin in an immediate GUI retry loop! Reuse last ready texture and
                // let afterFrameEnd() schedule the next wake cleanly.
                m_vkRing->doneCurrent();
                return FrameRenderOutcome::ReusedSlot;
            }
            if (acq.status != VulkanRingInterop::AcquireStatus::Acquired
                || acq.slot.index < 0 || acq.slot.glFramebuffer == 0) {
                m_vkRing->doneCurrent();
                return FrameRenderOutcome::Failed;
            }
            slotIdx = acq.slot.index;
            glFbo = acq.slot.glFramebuffer;
            glInternalFmt = acq.slot.glInternalFormat;
            depth = acq.slot.bitDepth;
        } else {
            slotIdx = m_glNextWrite;
            auto *fbo = m_glFbos[static_cast<size_t>(slotIdx)];
            if (!fbo) return FrameRenderOutcome::Failed;
            glFbo = fbo->handle();
            glInternalFmt = m_glInternalFmt;
            depth = (glInternalFmt == GL_RGBA16F) ? 16 : 8;
        }

        mpv_opengl_fbo mpvFbo{
            .fbo = static_cast<int>(glFbo),
            .w = size.width(),
            .h = size.height(),
            .internal_format = glInternalFmt,
        };
        // Render with flipY = 0: in libmpv's OpenGL render API,
        // flipY = 0 matches upright top-down QSG UVs (0.0=top .. 1.0=bottom) on both Vulkan
        // dma-buf (VulkanRingInterop) and OpenGL FBO paths; flipY = 1 upside-downs the video.
        int flipY = 0;
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &mpvFbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flipY},
            {MPV_RENDER_PARAM_DEPTH, &depth},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };

        if (!renderMpvInto(params, size)) {
            if (m_isVulkan) {
                m_vkRing->abortWriteSlot(slotIdx);
                m_vkRing->doneCurrent();
            }
            return FrameRenderOutcome::Failed;
        }
        traceRenderTarget(glFbo, size);

        if (m_isVulkan) {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            // Zero-glFinish explicit GPU sync commit + non-blocking GPU queue wait!
            const bool committed = m_vkRing->commitWriteSlot(slotIdx);
            m_vkRing->doneCurrent();
            if (!committed || m_vkRing->isDeviceLost()) {
                return FrameRenderOutcome::DeviceLost;
            }
            const bool waited = m_vkRing->submitGpuWaitForSlot(slotIdx);
            if (!waited || m_vkRing->isDeviceLost()) {
                return m_vkRing->isDeviceLost() ? FrameRenderOutcome::DeviceLost
                                                : FrameRenderOutcome::Failed;
            }
            m_bridge->backpressureActive.store(false, std::memory_order_release);
        } else {
            // Zero glFinish(): same GL context / 3-slot ring FBO flush + Qt state reset
            glFlush();
            m_glNextWrite = (slotIdx + 1) % kRingSlots;
        }

        if (m_swapConn) {
            m_pendingSwapReport.store(true, std::memory_order_release);
        } else {
            mpv_render_context_report_swap(m_renderCtx);
        }

        ++m_presentedFrames;
        m_lastRenderedSize = size;
        if (!m_bridge->paused.load(std::memory_order_relaxed)) {
            m_bridge->notifyFramePresented(isFreshFrame);
        }
        if (renderedSlotOut) *renderedSlotOut = slotIdx;
        return FrameRenderOutcome::RenderedSlot;
    }

    void traceRenderTarget(unsigned int framebuffer, const QSize &size) {
        if (m_traceFramesRemaining <= 0) return;
        --m_traceFramesRemaining;
        GLint majorVersion = 0;
        glGetIntegerv(GL_MAJOR_VERSION, &majorVersion);
        if (majorVersion < 3) {
            m_traceFramesRemaining = 0;
            qInfo() << "[LumaCinema surface trace] Readback requires OpenGL 3 or later";
            return;
        }
        GLint previousFramebuffer = 0;
        GLint previousPackBuffer = 0;
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousFramebuffer);
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &previousPackBuffer);
        const std::array<GLenum, 4> packParameters{
            GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_PIXELS, GL_PACK_SKIP_ROWS,
        };
        std::array<GLint, 4> previousPackParameters{};
        for (size_t index = 0; index < packParameters.size(); ++index) {
            glGetIntegerv(packParameters[index], &previousPackParameters[index]);
            glPixelStorei(packParameters[index], index == 0 ? 1 : 0);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
        std::array<GLubyte, 4> pixel{};
        glReadPixels(size.width() / 2, size.height() / 2, 1, 1,
                     GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
        const GLenum error = glGetError();
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previousFramebuffer));
        glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(previousPackBuffer));
        for (size_t index = 0; index < packParameters.size(); ++index) {
            glPixelStorei(packParameters[index], previousPackParameters[index]);
        }
        qInfo() << "[LumaCinema surface trace]" << m_presentedFrames << framebuffer << size
                << pixel[0] << pixel[1] << pixel[2] << pixel[3] << "glError" << error
                << "inheritedCull" << m_traceInheritedCull;
    }

    bool renderMpvInto(mpv_render_param *params, const QSize &size) {
        const int result = mpv_render_context_render(m_renderCtx, params);
        if (result >= 0) {
            m_lastRenderError.clear();
            return true;
        }
        ++m_renderFailures;
        const QString error = QString::fromUtf8(mpv_error_string(result));
        if (error != m_lastRenderError) {
            qWarning() << "[LumaCinema] Video surface render failed:" << result << error;
        }
        m_lastRenderError = error;
        publishStats(size);
        return false;
    }

    QSGTexture *ensureSlotQsgTexture(QQuickWindow *win, int slotIdx, const QSize &size) {
        const auto idx = static_cast<size_t>(slotIdx);
        if (m_slotQsgTextures[idx] && m_slotGen[idx] == m_ringGeneration) {
            return m_slotQsgTextures[idx];
        }
        // Detach any scene-graph child nodes referencing this slot's texture BEFORE deleting it,
        // so that an OOM failure in createFrom / createTextureFromRhiTexture never leaves a
        // dangling QSGTexture* bound during QRhi::endFrame().
        if (m_slotQsgTextures[idx]) {
            if (m_imageNode && m_imageNode->texture() == m_slotQsgTextures[idx]) {
                removeChildNode(m_imageNode);
                delete m_imageNode;
                m_imageNode = nullptr;
            }
            if (m_postNode && m_postMat && m_postMat->texture == m_slotQsgTextures[idx]) {
                removeChildNode(m_postNode);
                delete m_postNode;
                m_postNode = nullptr;
                m_postMat = nullptr;
            }
        }
        // QSGTexture owns the wrapped QRhiTexture; never double-delete m_slotRhiTextures[idx]!
        delete m_slotQsgTextures[idx];
        m_slotQsgTextures[idx] = nullptr;
        m_slotRhiTextures[idx] = nullptr;

        QRhiTexture::Format rhiFmt = QRhiTexture::RGBA8;
        quint64 nativeHandle = 0;
        int nativeLayout = 0;

#if LUMA_HAS_NATIVE_PLACEBO
        if (m_isVulkan && m_nativeVulkanRing) {
            rhiFmt = QRhiTexture::RGBA16F;
            nativeHandle = quint64(m_nativeVulkanRing->image(slotIdx));
            nativeLayout = int(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            if (!nativeHandle) return nullptr;
        } else
#endif
        if (m_isVulkan && m_vkRing) {
            const auto slot = m_vkRing->slotInfo(slotIdx);
            if (slot.index != slotIdx || slot.vkImage == VK_NULL_HANDLE) return nullptr;
            rhiFmt = ringFormatToRhi(m_vkRing->surfaceFormat());
            nativeHandle = quint64(slot.vkImage);
            nativeLayout = int(VK_IMAGE_LAYOUT_GENERAL);
        } else if (!m_isVulkan && m_glFbos[idx]) {
            rhiFmt = (m_glInternalFmt == GL_RGBA16F) ? QRhiTexture::RGBA16F : QRhiTexture::RGBA8;
            nativeHandle = quint64(m_glFbos[idx]->texture());
            nativeLayout = 0;
        } else {
            return nullptr;
        }

        QRhiTexture *rhiTex = m_rhi->newTexture(rhiFmt, size, 1, {});
        if (!rhiTex) {
            return nullptr;
        }
        rhiTex->setPixelSize(size);
        if (!rhiTex->createFrom({nativeHandle, nativeLayout})) {
            delete rhiTex;
            return nullptr;
        }

        QSGTexture *qsgTex = win->createTextureFromRhiTexture(rhiTex, QQuickWindow::TextureIsOpaque);
        if (!qsgTex) {
            delete rhiTex;
            return nullptr;
        }
        qsgTex->setFiltering(QSGTexture::Linear);
        qsgTex->setHorizontalWrapMode(QSGTexture::ClampToEdge);
        qsgTex->setVerticalWrapMode(QSGTexture::ClampToEdge);

        m_slotRhiTextures[idx] = rhiTex;
        m_slotQsgTextures[idx] = qsgTex;
        m_slotGen[idx] = m_ringGeneration;
        return qsgTex;
    }

    void ensurePassthroughNode(QQuickWindow *win, QSGTexture *tex, const QSizeF &logicalSize) {
        if (m_postNode) {
            removeChildNode(m_postNode);
            delete m_postNode;
            m_postNode = nullptr;
            m_postMat = nullptr;
        }
        if (!m_imageNode) {
            m_imageNode = win->createImageNode();
            m_imageNode->setOwnsTexture(false);
            m_imageNode->setFiltering(QSGTexture::Linear);
            // libmpv renders with flipY = 0, matching standard top-down QSG UVs (0..1)
            m_imageNode->setTextureCoordinatesTransform(QSGImageNode::NoTransform);
            appendChildNode(m_imageNode);
        }
        m_imageNode->setTexture(tex);
        m_imageNode->setRect(0.0, 0.0, logicalSize.width(), logicalSize.height());
        m_imageNode->markDirty(QSGNode::DirtyMaterial | QSGNode::DirtyGeometry);
    }

    void ensurePostNode(QSGTexture *tex, const QSizeF &logicalSize,
                        const QSize &pxSize, const VideoPostParams &post) {
        if (m_imageNode) {
            removeChildNode(m_imageNode);
            delete m_imageNode;
            m_imageNode = nullptr;
        }
        if (!m_postNode) {
            m_postNode = new QSGGeometryNode();
            auto *geom = new QSGGeometry(QSGGeometry::defaultAttributes_TexturedPoint2D(), 4);
            geom->setDrawingMode(QSGGeometry::DrawTriangleStrip);
            m_postNode->setGeometry(geom);
            m_postNode->setFlag(QSGNode::OwnsGeometry, true);

            m_postMat = new VideoPostMaterial();
            m_postNode->setMaterial(m_postMat);
            m_postNode->setFlag(QSGNode::OwnsMaterial, true);
            appendChildNode(m_postNode);
        }

        // Standard top-down UVs (0.0=top .. 1.0=bottom) matching flipY=0 & luma_post.frag vidRect/scopes!
        auto *v = m_postNode->geometry()->vertexDataAsTexturedPoint2D();
        const float w = static_cast<float>(logicalSize.width());
        const float h = static_cast<float>(logicalSize.height());
        v[0].set(0.0f, 0.0f, 0.0f, 0.0f);
        v[1].set(0.0f, h,    0.0f, 1.0f);
        v[2].set(w,    0.0f, 1.0f, 0.0f);
        v[3].set(w,    h,    1.0f, 1.0f);

        m_postMat->texture = tex;
        m_postMat->pixelSize = pxSize;
        m_postMat->params = post;
        m_postNode->markDirty(QSGNode::DirtyGeometry | QSGNode::DirtyMaterial);
    }

    void publishStats(const QSize &pxSize) {
        if (!m_bridge) return;
        SurfaceHostStats s;
        s.hostKind = SurfaceHostKind::UnifiedSceneGraph;
        s.syncMode = m_useSwFallback
                         ? InteropSyncMode::None
                         : (m_isVulkan
                                ? (m_vkRing ? m_vkRing->syncMode() : InteropSyncMode::None)
                                : InteropSyncMode::GlFenceRing);
        const bool directSceneGraphNode = !m_useSwFallback && (m_imageNode != nullptr || m_postNode != nullptr || !m_isVulkan || m_vkRing != nullptr);
        const int activeOverlayPasses = m_bridge->offscreenOverlayPasses.load(std::memory_order_acquire);
        s.fboCopiesPerFrame = computeSurfaceFboCopiesPerFrame(
            m_useSwFallback, directSceneGraphNode, activeOverlayPasses);
        s.ringSlotCount = m_useSwFallback
                              ? 1
                              : ((m_isVulkan && m_vkRing) ? m_vkRing->telemetry().ringSlotCount : kRingSlots);
        s.surfacePixelSize = pxSize;
        s.pixelFormatName = m_useSwFallback
                                ? QStringLiteral("RGBA8-SW")
                                : ((m_isVulkan && m_vkRing)
                                       ? m_vkRing->surfaceFormatName()
                                       : ((m_glInternalFmt == GL_RGBA16F) ? QStringLiteral("RGBA16F") : QStringLiteral("RGBA8")));
        s.modifierInfo = m_useSwFallback
                             ? QStringLiteral("sw-vulkan-upload")
                             : ((m_isVulkan && m_vkRing) ? m_vkRing->modifierInfo() : QStringLiteral("gl-ring-fbo"));
        s.zeroGlFinishStall = computeSurfaceZeroGlFinishStall(
            s.syncMode, m_useSwFallback, /*usedGlFinishFallback=*/false);
        s.presentedFrames = m_presentedFrames;
        s.reusedRenderFrames = m_reusedRenderFrames;
        s.renderFailures = m_renderFailures;
        s.lastRenderError = m_lastRenderError;

        if (m_isVulkan && m_vkRing) {
            const auto t = m_vkRing->telemetry();
            s.busyBackpressureCount = std::max(m_latchedBusyBackpressureCount, t.busyBackpressureCount);
            s.fenceTimeoutCount = std::max(m_latchedFenceTimeoutCount, t.fenceTimeoutCount);
            s.deviceLostCount = std::max(m_latchedDeviceLostCount, t.deviceLostCount);
            s.retiredFrameSeq = std::max(m_latchedRetiredFrameSeq, t.retiredFrameSeq);
            const QString reason = !t.fallbackReason.isEmpty() ? t.fallbackReason : m_interopFallbackReason;
            s.interopFallbackReason = reason;
            s.fallbackReason = reason;
            s.lowVramWarning = !m_vkRing->lowVramWarning().isEmpty()
                                   ? m_vkRing->lowVramWarning()
                                   : m_latchedLowVramWarning;
        } else {
            s.busyBackpressureCount = m_latchedBusyBackpressureCount;
            s.fenceTimeoutCount = m_latchedFenceTimeoutCount;
            s.deviceLostCount = m_latchedDeviceLostCount;
            s.retiredFrameSeq = std::max(m_latchedRetiredFrameSeq, m_nonVkRetiredFrameSeq);
            s.interopFallbackReason = m_interopFallbackReason;
            s.fallbackReason = m_interopFallbackReason;
            s.lowVramWarning = m_latchedLowVramWarning;
        }

        const bool lowVramChanged = (s.lowVramWarning != m_lastPublishedLowVramWarning);
        const bool notifyNeeded = !m_notifiedInitialStats
                                  || (s.syncMode != m_lastPublishedSyncMode)
                                  || (s.fboCopiesPerFrame != m_lastPublishedFboCopies)
                                  || (s.zeroGlFinishStall != m_lastPublishedZeroGlFinishStall)
                                  || (s.deviceLostCount != m_lastPublishedDeviceLostCount)
                                  || (s.fallbackReason != m_lastPublishedFallbackReason)
                                  || lowVramChanged;
        m_bridge->updateStats(s);

        if (notifyNeeded && m_bridge->emitter) {
            m_notifiedInitialStats = true;
            m_lastPublishedSyncMode = s.syncMode;
            m_lastPublishedFboCopies = s.fboCopiesPerFrame;
            m_lastPublishedZeroGlFinishStall = s.zeroGlFinishStall;
            m_lastPublishedDeviceLostCount = s.deviceLostCount;
            m_lastPublishedFallbackReason = s.fallbackReason;
            const QString warning = s.lowVramWarning;
            if (lowVramChanged) {
                m_lastPublishedLowVramWarning = warning;
            }
            m_bridge->emitter->post([lowVramChanged, warning](VideoViewportItem *item) {
                item->notifyStatsUpdated();
                if (lowVramChanged && !warning.isEmpty()) {
                    item->notifyLowVramWarning(warning);
                }
            });
        }
    }

    void cleanupGraphicsResources() {
#if LUMA_HAS_NATIVE_PLACEBO
        if (const auto native = m_bridge->nativeBridge()) native->invalidateSurfaceCapability();
        m_nativeProbeRevision = 0;
        m_nativeProbeRhi = nullptr;
        cleanupNativeResources();
#endif
        captureRingTelemetryBeforeTeardown();
        dropQsgTextures();
        freeMpvRenderContext();
        if (m_vkRing) {
            m_vkRing->shutdown();
            m_vkRing.reset();
        }
        for (auto &fbo : m_glFbos) {
            if (fbo && QOpenGLContext::currentContext()) {
                delete fbo;
            }
            fbo = nullptr;
        }
        m_vkFailed = false;
        m_useSwFallback = false;
        m_mpvFailed = false;
        m_activeReadSlot = -1;
        m_glNextWrite = 0;
        m_lastRenderedSize = QSize();
        m_rhi = nullptr;
        if (m_bridge) {
            m_bridge->backpressureActive.store(false, std::memory_order_release);
            m_bridge->backoffWakeQueued.store(false, std::memory_order_release);
        }
    }

    void cleanupAll() {
        disconnectWindowHooks();
        cleanupGraphicsResources();
    }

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
    QSGTexture *m_swQsgTexture = nullptr;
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

} // namespace

VideoViewportItem::VideoViewportItem(QQuickItem *parent)
    : QQuickItem(parent), m_bridge(std::make_shared<VideoRenderBridge>()) {
    m_bridge->emitter = std::make_shared<SafeEmitter<VideoViewportItem>>(this);
    setFlag(ItemHasContents, true);
    connect(this, &QQuickItem::visibleChanged, this, [this]() {
        if (isVisible()) {
            update();
        }
    });
    connect(this, &QQuickItem::windowChanged, this, [this](QQuickWindow *win) {
        if (m_windowSgErrorConn) {
            QObject::disconnect(m_windowSgErrorConn);
            m_windowSgErrorConn = {};
        }
        if (win) {
            m_bridge->sceneGraphFailed.store(false, std::memory_order_release);
            m_windowSgErrorConn = connect(
                win, &QQuickWindow::sceneGraphError, this,
                [this](QQuickWindow::SceneGraphError /*error*/, const QString &message) {
                    m_bridge->sceneGraphFailed.store(true, std::memory_order_release);
                    SurfaceHostStats s = m_bridge->stats();
                    s.lastRenderError = message.trimmed();
                    if (s.interopFallbackReason.isEmpty()) {
                        s.interopFallbackReason = QStringLiteral("sceneGraphError fallback: %1").arg(s.lastRenderError);
                    }
                    m_bridge->updateStats(s);
                    emit statsChanged();
                });
        }
    });
}

VideoViewportItem::~VideoViewportItem() {
    if (m_windowSgErrorConn) {
        QObject::disconnect(m_windowSgErrorConn);
        m_windowSgErrorConn = {};
    }
    m_bridge->alive.store(false, std::memory_order_release);
    if (m_bridge->emitter) {
        m_bridge->emitter->invalidate();
    }
}

void VideoViewportItem::attachMpvHandle(mpv_handle *mpv) {
    m_bridge->mpv.store(mpv, std::memory_order_release);
    update();
}

void VideoViewportItem::setPausedState(bool paused) {
    m_bridge->paused.store(paused, std::memory_order_relaxed);
}

void VideoViewportItem::attachNativeBridge(std::shared_ptr<NativeVideoBridge> bridge) {
    m_bridge->setNativeBridge(std::move(bridge));
    update();
}

void VideoViewportItem::setNativeProbeOnly(bool probeOnly) {
    m_bridge->probeOnly.store(probeOnly, std::memory_order_release);
    update();
}

void VideoViewportItem::setMpvContextReadyCallback(std::function<void(bool)> callback) {
    m_mpvContextReadyCallback = std::move(callback);
}

void VideoViewportItem::requestMpvContextConfirmation() {
    m_bridge->mpvContextReadyReconfirmRequested.store(true, std::memory_order_release);
    requestFrameUpdate();
}

void VideoViewportItem::notifyMpvContextReady(bool ready) {
    if (m_mpvContextReadyCallback) m_mpvContextReadyCallback(ready);
}

void VideoViewportItem::setScanoutFormatHints(const QVector<WaylandDmabufFormat> &hints) {
    m_bridge->setScanoutFormatHints(hints);
}

void VideoViewportItem::setFramePresentedCallback(std::function<void(bool freshFrame)> cb) {
    m_bridge->setFramePresentedCallback(std::move(cb));
}

void VideoViewportItem::requestFrameUpdate() {
    if (isVisible()) {
        update();
    }
}

void VideoViewportItem::setPostParams(const VideoPostParams &params) {
    if (m_postParams == params) return;
    m_postParams = params;
    emit postParamsChanged();
    update();
}

SurfaceHostStats VideoViewportItem::stats() const {
    return m_bridge->stats();
}

QString VideoViewportItem::interopSyncMode() const {
    return interopSyncModeToString(m_bridge->stats().syncMode);
}

int VideoViewportItem::fboCopiesPerFrame() const {
    return m_bridge->stats().fboCopiesPerFrame;
}

void VideoViewportItem::setPostEnabled(bool v) {
    if (m_postParams.enabled == v) return;
    m_postParams.enabled = v;
    emit postParamsChanged();
    update();
}

void VideoViewportItem::setAbSplitEnabled(bool v) {
    if (m_postParams.abSplitEnabled == v) return;
    m_postParams.abSplitEnabled = v;
    emit postParamsChanged();
    update();
}

void VideoViewportItem::setAbSplitPos(double v) {
    const float clamped = static_cast<float>(std::clamp(v, 0.05, 0.95));
    if (std::abs(m_postParams.abSplitPos - clamped) < 1e-4f) return;
    m_postParams.abSplitPos = clamped;
    emit postParamsChanged();
    update();
}

void VideoViewportItem::setToneLift(double v) {
    const float f = static_cast<float>(v);
    if (std::abs(m_postParams.toneLift - f) < 1e-4f) return;
    m_postParams.toneLift = f;
    emit postParamsChanged();
    update();
}

void VideoViewportItem::setCasStrength(double v) {
    const float f = static_cast<float>(std::clamp(v, 0.0, 1.0));
    if (std::abs(m_postParams.casStrength - f) < 1e-4f) return;
    m_postParams.casStrength = f;
    emit postParamsChanged();
    update();
}

void VideoViewportItem::setSdrBoost(double v) {
    const float f = static_cast<float>(std::clamp(v, 0.0, 1.0));
    if (std::abs(m_postParams.sdrBoost - f) < 1e-4f) return;
    m_postParams.sdrBoost = f;
    emit postParamsChanged();
    update();
}

void VideoViewportItem::setHdrSat(double v) {
    const float f = static_cast<float>(std::clamp(v, 0.0, 0.35));
    if (std::abs(m_postParams.hdrSat - f) < 1e-4f) return;
    m_postParams.hdrSat = f;
    emit postParamsChanged();
    update();
}

void VideoViewportItem::setHdrAnalysisMode(int v) {
    if (m_postParams.hdrAnalysisMode == v) return;
    m_postParams.hdrAnalysisMode = v;
    emit postParamsChanged();
    update();
}

void VideoViewportItem::setOutPrimaries(int v) {
    if (m_postParams.outPrimaries == v) return;
    m_postParams.outPrimaries = v;
    emit postParamsChanged();
    update();
}

void VideoViewportItem::setVideoRect(const QRectF &r) {
    if (m_postParams.videoRect == r) return;
    m_postParams.videoRect = r;
    emit postParamsChanged();
    update();
}

void VideoViewportItem::setOffscreenOverlayPasses(int count) {
    const int clamped = std::max(0, count);
    if (m_offscreenOverlayPasses == clamped) return;
    m_offscreenOverlayPasses = clamped;
    const int effectivePasses = m_offscreenOverlayPasses + (isTextureProvider() ? 1 : 0);
    m_bridge->offscreenOverlayPasses.store(effectivePasses, std::memory_order_release);
    emit offscreenOverlayPassesChanged();
    update();
}

void VideoViewportItem::notifyRenderReady() {
    if (!m_renderReady) {
        m_renderReady = true;
        emit renderReadyChanged();
    }
}

void VideoViewportItem::notifyRenderBackendKind(int kind) {
    emit renderBackendKindChanged(kind);
}

void VideoViewportItem::notifyStatsUpdated() {
    emit statsChanged();
}

void VideoViewportItem::notifyLowVramWarning(const QString &warning) {
    emit lowVramWarningChanged(warning);
}

void VideoViewportItem::scheduleBackoffRetry(int delayMs) {
    if (!m_bridge || !m_bridge->alive.load(std::memory_order_acquire)) return;
    const int clampedMs = std::clamp(delayMs, VulkanRingLifecycle::kMinBackoffMs,
                                     VulkanRingLifecycle::kMaxBackoffMs);
    if (m_bridge->backoffWakeQueued.exchange(true, std::memory_order_acq_rel)) {
        return; // Coalesced: never stack multiple timers on a slow GPU.
    }
    m_bridge->backpressureActive.store(true, std::memory_order_release);
    auto weakEmitter = std::weak_ptr<SafeEmitter<VideoViewportItem>>(m_bridge->emitter);
    QTimer::singleShot(clampedMs, this, [weakEmitter]() {
        if (auto emitter = weakEmitter.lock()) {
            emitter->post([](VideoViewportItem *item) { item->onBackoffRetryTriggered(); });
        }
    });
}

void VideoViewportItem::onMpvUpdateRequested() {
    m_bridge->updateQueued.store(false, std::memory_order_release);
    if (m_bridge->sceneGraphFailed.load(std::memory_order_acquire)) {
        return;
    }
    if (m_bridge->backpressureActive.load(std::memory_order_acquire)) {
        // Defer wakeup while a bounded GPU-backpressure backoff timer is armed (ZERO GUI busy-loop!).
        m_bridge->pendingMpvWakeWhileBusy.store(true, std::memory_order_release);
        return;
    }
    if (isVisible()) {
        update();
    }
    emit frameReady();
}

void VideoViewportItem::onBackoffRetryTriggered() {
    m_bridge->backoffWakeQueued.store(false, std::memory_order_release);
    m_bridge->backpressureActive.store(false, std::memory_order_release);
    const bool hadPendingMpvWake =
        m_bridge->pendingMpvWakeWhileBusy.exchange(false, std::memory_order_acq_rel);
    if (isVisible()) {
        update();
    }
    if (hadPendingMpvWake) {
        emit frameReady();
    }
}

QSGNode *VideoViewportItem::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) {
    QQuickWindow *win = window();
    if (!win || width() <= 0.0 || height() <= 0.0 || m_bridge->sceneGraphFailed.load(std::memory_order_acquire)) {
        delete oldNode;
        return nullptr;
    }

    const int effectivePasses = m_offscreenOverlayPasses + (isTextureProvider() ? 1 : 0);
    m_bridge->offscreenOverlayPasses.store(effectivePasses, std::memory_order_release);

    auto *stageNode = static_cast<VideoStageNode *>(oldNode);
    if (!stageNode) {
        stageNode = new VideoStageNode(m_bridge);
    }
    stageNode->syncAndRender(win, QSizeF(width(), height()), win->effectiveDevicePixelRatio(), m_postParams);
    return stageNode;
}

void VideoViewportItem::releaseResources() {
    // Qt Quick destroys VideoStageNode automatically on the render thread when resources release.
}

} // namespace luma
