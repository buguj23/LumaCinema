#define GL_GLEXT_PROTOTYPES 1
#include "display/VideoStageNodePrivate.hpp"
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

#include "display/VideoPostMaterial.hpp"

namespace luma {

namespace {

void *getQtGlProcAddress(void *, const char *name) {
    QOpenGLContext *glctx = QOpenGLContext::currentContext();
    if (!glctx) return nullptr;
    return reinterpret_cast<void *>(glctx->getProcAddress(QByteArray(name)));
}

void *getEglGlProcAddress(void *, const char *name) {
    return VulkanRingInterop::glProcAddress(name);
}

void onMpvRenderUpdate(void *ctx) {
    auto *cb = static_cast<detail::CallbackContext *>(ctx);
    if (!cb) return;
    if (auto br = cb->bridge.lock()) {
        if (!br->alive.load(std::memory_order_acquire)) return;
        if (br->emitter && !br->updateQueued.exchange(true, std::memory_order_acq_rel)) {
            br->emitter->post([](VideoViewportItem *item) { item->onMpvUpdateRequested(); });
        }
    }
}

QRhiTexture::Format ringFormatToRhi(VulkanRingInterop::SurfaceFormat f) {
    switch (f) {
    case VulkanRingInterop::SurfaceFormat::RGBA16F: return QRhiTexture::RGBA16F;
    case VulkanRingInterop::SurfaceFormat::RGB10A2: return QRhiTexture::RGB10A2;
    case VulkanRingInterop::SurfaceFormat::RGBA8: return QRhiTexture::RGBA8;
    }
    return QRhiTexture::RGBA8;
}


} // namespace

namespace detail {

class SwUploadQsgTexture final : public QSGTexture {
public:
    SwUploadQsgTexture(std::unique_ptr<QRhiTexture> rhiTex, const QSize &size)
        : m_rhiTex(std::move(rhiTex)), m_size(size) {
        setFiltering(QSGTexture::Linear);
        setHorizontalWrapMode(QSGTexture::ClampToEdge);
        setVerticalWrapMode(QSGTexture::ClampToEdge);
    }

    qint64 comparisonKey() const override {
        return reinterpret_cast<qint64>(m_rhiTex.get());
    }

    QRhiTexture *rhiTexture() const override {
        return m_rhiTex.get();
    }

    QSize textureSize() const override {
        return m_size;
    }

    bool hasAlphaChannel() const override {
        return false;
    }

    bool hasMipmaps() const override {
        return false;
    }

    void queueUpload(const QImage &image) {
        m_pendingImage = image;
        m_uploadPending = true;
    }

    void commitTextureOperations(QRhi * /*rhi*/, QRhiResourceUpdateBatch *resourceUpdates) override {
        if (!m_uploadPending || !m_rhiTex || !resourceUpdates || m_pendingImage.isNull()) {
            return;
        }
        resourceUpdates->uploadTexture(m_rhiTex.get(), m_pendingImage);
        m_pendingImage = QImage();
        m_uploadPending = false;
    }

private:
    std::unique_ptr<QRhiTexture> m_rhiTex;
    QSize m_size;
    QImage m_pendingImage;
    bool m_uploadPending = false;
};

bool VideoStageNode::hasPostShaders() {
    static const bool kAvailable = QFile::exists(QStringLiteral(":/luma/luma_post.vert.qsb"))
                                   && QFile::exists(QStringLiteral(":/luma/luma_post.frag.qsb"));
    return kAvailable;
}

void VideoStageNode::resetImageNodeCache() {
    m_lastImageTexture = nullptr;
    m_lastImageLogicalSize = QSizeF();
}

void VideoStageNode::resetPostNodeCache() {
    m_lastPostTexture = nullptr;
    m_lastPostLogicalSize = QSizeF();
    m_lastPostPixelSize = QSize();
    m_lastPostParams = VideoPostParams{};
    m_hasPostState = false;
}

VideoStageNode::VideoStageNode(std::shared_ptr<VideoRenderBridge> bridge)
    : m_bridge(std::move(bridge)),
      m_traceFramesRemaining(qEnvironmentVariableIntValue("LUMA_SURFACE_TRACE") == 1 ? 64 : 0) {}

VideoStageNode::~VideoStageNode() {
    cleanupAll();
}

void VideoStageNode::syncAndRender(QQuickWindow *win,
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

    const QSize pxSize(static_cast<int>(std::max<long>(1L, std::lround(logicalSize.width() * dpr))),
                       static_cast<int>(std::max<long>(1L, std::lround(logicalSize.height() * dpr))));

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

    // Defer Tier-2 VulkanRingInterop (3x RGBA16F DMA-BUF + MESA-EGL probe), GL FBO ring,
    // and SW fallback allocation until an embedded libmpv handle is actually attached.
    if (!m_bridge || !m_bridge->mpv.load(std::memory_order_acquire)) {
        return;
    }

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

    const bool usePost = post.enabled && hasPostShaders();
    if (!usePost) {
        ensurePassthroughNode(win, tex, logicalSize);
    } else {
        ensurePostNode(tex, logicalSize, renderSize, post);
    }

    publishStats(pxSize);
}

void VideoStageNode::attachWindowHooks(QQuickWindow *win) {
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

void VideoStageNode::disconnectWindowHooks() {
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

void VideoStageNode::onWindowFrameEnded() {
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
    if (m_nativeVulkanRing && m_nativeVulkanRing->ready()) {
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

void VideoStageNode::captureRingTelemetryBeforeTeardown() {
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

void VideoStageNode::freeMpvRenderContext() {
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

void VideoStageNode::degradeToSoftwareFallback(const QString &reason) {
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

void VideoStageNode::presentSoftwareFallback(QQuickWindow *win,
                             const QSize &pxSize,
                             const QSizeF &logicalSize,
                             const VideoPostParams &post) {
    m_useSwFallback = true;
    if (!m_rhi || m_rhi->isDeviceLost()) {
        publishStats(pxSize);
        return;
    }
    bool uploaded = false;
    if (!renderMpvSwFrame(win, pxSize, &uploaded) || !m_swQsgTexture) {
        publishStats(pxSize);
        return;
    }
    const bool usePost = post.enabled && hasPostShaders();
    if (!usePost) ensurePassthroughNode(win, m_swQsgTexture, logicalSize, uploaded);
    else ensurePostNode(m_swQsgTexture, logicalSize, pxSize, post, uploaded);
    publishStats(pxSize);
}

void VideoStageNode::dropQsgTextures() {
    // Clear child node references before deleting QSGTextures
    if (m_imageNode) {
        removeChildNode(m_imageNode);
        delete m_imageNode;
        m_imageNode = nullptr;
    }
    resetImageNodeCache();
    if (m_postNode) {
        removeChildNode(m_postNode);
        delete m_postNode;
        m_postNode = nullptr;
        m_postMat = nullptr;
    }
    resetPostNodeCache();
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
    m_swTextureSize = QSize();
}

bool VideoStageNode::ensureVulkanRing(const QSize &size) {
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

bool VideoStageNode::ensureGlRing(const QSize &size) {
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

bool VideoStageNode::ensureMpvContext() {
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

bool VideoStageNode::ensureMpvSwContext() {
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

bool VideoStageNode::renderMpvSwFrame(QQuickWindow * /*win*/, const QSize &size, bool *uploadedOut) {
    if (uploadedOut) *uploadedOut = false;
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
    if (!isFreshFrame && m_swQsgTexture && m_swTextureSize == size && m_lastRenderedSize == size) {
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

    if (!m_swQsgTexture || m_swTextureSize != size) {
        if (!m_rhi) return false;
        std::unique_ptr<QRhiTexture> rhiTex(m_rhi->newTexture(QRhiTexture::RGBA8, size, 1, {}));
        if (!rhiTex || !rhiTex->create()) {
            return false;
        }
        auto *nextTex = new SwUploadQsgTexture(std::move(rhiTex), size);
        nextTex->queueUpload(m_swImage);
        if (m_imageNode && m_imageNode->texture() == m_swQsgTexture) {
            m_imageNode->setTexture(nextTex);
        }
        if (m_postMat && m_postMat->texture == m_swQsgTexture) {
            m_postMat->texture = nextTex;
        }
        delete m_swQsgTexture;
        m_swQsgTexture = nextTex;
        m_swTextureSize = size;
    } else {
        m_swQsgTexture->queueUpload(m_swImage);
    }
    m_lastRenderedSize = size;
    if (uploadedOut) *uploadedOut = true;

    ++m_presentedFrames;
    if (!m_bridge->paused.load(std::memory_order_relaxed)) {
        m_bridge->notifyFramePresented(isFreshFrame);
    }
    return true;
}

VideoStageNode::FrameRenderOutcome VideoStageNode::renderMpvFrame(const QSize &size, int *renderedSlotOut) {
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

void VideoStageNode::traceRenderTarget(unsigned int framebuffer, const QSize &size) {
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

bool VideoStageNode::renderMpvInto(mpv_render_param *params, const QSize &size) {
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

QSGTexture *VideoStageNode::ensureSlotQsgTexture(QQuickWindow *win, int slotIdx, const QSize &size) {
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
            resetImageNodeCache();
        }
        if (m_postNode && m_postMat && m_postMat->texture == m_slotQsgTextures[idx]) {
            removeChildNode(m_postNode);
            delete m_postNode;
            m_postNode = nullptr;
            m_postMat = nullptr;
            resetPostNodeCache();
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

void VideoStageNode::ensurePassthroughNode(QQuickWindow *win, QSGTexture *tex,
                                           const QSizeF &logicalSize,
                                           bool textureContentUpdated) {
    if (m_postNode) {
        removeChildNode(m_postNode);
        delete m_postNode;
        m_postNode = nullptr;
        m_postMat = nullptr;
        resetPostNodeCache();
    }
    bool created = false;
    if (!m_imageNode) {
        m_imageNode = win->createImageNode();
        m_imageNode->setOwnsTexture(false);
        m_imageNode->setFiltering(QSGTexture::Linear);
        // libmpv renders with flipY = 0, matching standard top-down QSG UVs (0..1)
        m_imageNode->setTextureCoordinatesTransform(QSGImageNode::NoTransform);
        appendChildNode(m_imageNode);
        created = true;
    }

    QSGNode::DirtyState dirty;
    if (created || m_lastImageTexture != tex || textureContentUpdated) {
        if (created || m_imageNode->texture() != tex) {
            m_imageNode->setTexture(tex);
        }
        m_lastImageTexture = tex;
        dirty |= QSGNode::DirtyMaterial;
    }
    if (created || m_lastImageLogicalSize != logicalSize) {
        m_imageNode->setRect(0.0, 0.0, logicalSize.width(), logicalSize.height());
        m_lastImageLogicalSize = logicalSize;
        dirty |= QSGNode::DirtyGeometry;
    }
    if (dirty) {
        m_imageNode->markDirty(dirty);
    }
}

void VideoStageNode::ensurePostNode(QSGTexture *tex, const QSizeF &logicalSize,
                    const QSize &pxSize, const VideoPostParams &post,
                    bool textureContentUpdated) {
    if (m_imageNode) {
        removeChildNode(m_imageNode);
        delete m_imageNode;
        m_imageNode = nullptr;
        resetImageNodeCache();
    }
    bool created = false;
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
        created = true;
    }

    QSGNode::DirtyState dirty;
    if (created || m_lastPostLogicalSize != logicalSize) {
        // Standard top-down UVs (0.0=top .. 1.0=bottom) matching flipY=0 & luma_post.frag vidRect/scopes!
        auto *v = m_postNode->geometry()->vertexDataAsTexturedPoint2D();
        const float w = static_cast<float>(logicalSize.width());
        const float h = static_cast<float>(logicalSize.height());
        v[0].set(0.0f, 0.0f, 0.0f, 0.0f);
        v[1].set(0.0f, h,    0.0f, 1.0f);
        v[2].set(w,    0.0f, 1.0f, 0.0f);
        v[3].set(w,    h,    1.0f, 1.0f);
        m_lastPostLogicalSize = logicalSize;
        dirty |= QSGNode::DirtyGeometry;
    }

    if (created || !m_hasPostState || m_lastPostTexture != tex
        || m_lastPostPixelSize != pxSize || m_lastPostParams != post
        || textureContentUpdated) {
        m_postMat->texture = tex;
        m_postMat->pixelSize = pxSize;
        m_postMat->params = post;
        m_lastPostTexture = tex;
        m_lastPostPixelSize = pxSize;
        m_lastPostParams = post;
        m_hasPostState = true;
        dirty |= QSGNode::DirtyMaterial;
    }

    if (dirty) {
        m_postNode->markDirty(dirty);
    }
}

void VideoStageNode::publishStats(const QSize &pxSize) {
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

void VideoStageNode::cleanupGraphicsResources() {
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

void VideoStageNode::cleanupAll() {
    disconnectWindowHooks();
    cleanupGraphicsResources();
}

} // namespace detail

QSGNode *syncVideoStageNode(QSGNode *oldNode,
                            const std::shared_ptr<VideoRenderBridge> &bridge,
                            QQuickWindow *win,
                            const QSizeF &logicalSize,
                            qreal dpr,
                            const VideoPostParams &params) {
    auto *stageNode = static_cast<detail::VideoStageNode *>(oldNode);
    if (!stageNode) {
        stageNode = new detail::VideoStageNode(bridge);
    }
    stageNode->syncAndRender(win, logicalSize, dpr, params);
    return stageNode;
}

} // namespace luma
