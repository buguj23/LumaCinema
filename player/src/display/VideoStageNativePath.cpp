#define GL_GLEXT_PROTOTYPES 1
#include "display/VideoStageNodePrivate.hpp"

#if LUMA_HAS_NATIVE_PLACEBO

#include <QDebug>
#include <QFile>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFramebufferObjectFormat>
#include <QQuickWindow>
#include <QSGTexture>
#include <QVulkanInstance>
#include <GL/gl.h>

#include <rhi/qrhi.h>
#include <rhi/qrhi_platform.h>

#include <algorithm>
#include <cstring>

namespace luma::detail {

void VideoStageNode::probeNativeSurface(QQuickWindow *window, const std::shared_ptr<NativeVideoBridge> &native,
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

void VideoStageNode::nativeFailure(const std::shared_ptr<NativeVideoBridge> &native, uint64_t generation, const QString &reason) {
    if (m_nativeFailedGeneration == generation) return;
    m_nativeFailedGeneration = generation;
    ++m_renderFailures;
    m_lastRenderError = reason.isEmpty() ? QStringLiteral("Native video rendering failed") : reason;
    native->reportFailure(generation, m_lastRenderError);
    if (m_bridge->emitter) m_bridge->emitter->post([](VideoViewportItem *item) { item->notifyStatsUpdated(); });
}

void VideoStageNode::publishNativeStats(const QSize &size, bool presented, bool reused) {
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

void VideoStageNode::cleanupNativeResources() {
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

void VideoStageNode::renderNativeFrame(QQuickWindow *window, const QSizeF &logicalSize, const QSize &size,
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

} // namespace luma::detail

#endif // LUMA_HAS_NATIVE_PLACEBO
