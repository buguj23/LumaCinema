#include "display/VideoViewportItem.hpp"
#include "display/VideoStageNode.hpp"
#include "gpu/VulkanRingLifecycle.hpp"

#include <QQuickWindow>
#include <QTimer>

#include <algorithm>

namespace luma {

VideoViewportItem::VideoViewportItem(QQuickItem *parent)
    : QQuickItem(parent), m_bridge(std::make_shared<VideoRenderBridge>()) {
    m_bridge->emitter = std::make_shared<SafeEmitter<VideoViewportItem>>(this);
    setFlag(ItemHasContents, true);
    connect(this, &QQuickItem::visibleChanged, this, [this]() {
        if (isVisible()) {
            update();
        }
        if (m_videoHoleMode) {
            syncVideoHoleGeometry();
        }
    });
    connect(this, &QQuickItem::xChanged, this, [this]() {
        if (m_videoHoleMode) syncVideoHoleGeometry();
    });
    connect(this, &QQuickItem::yChanged, this, [this]() {
        if (m_videoHoleMode) syncVideoHoleGeometry();
    });
    connect(this, &QQuickItem::windowChanged, this, [this](QQuickWindow *win) {
        if (m_windowSgErrorConn) {
            QObject::disconnect(m_windowSgErrorConn);
            m_windowSgErrorConn = {};
        }
        if (m_windowScreenConn) {
            QObject::disconnect(m_windowScreenConn);
            m_windowScreenConn = {};
        }
        if (m_windowVisConn) {
            QObject::disconnect(m_windowVisConn);
            m_windowVisConn = {};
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
            m_windowScreenConn = connect(
                win, &QWindow::screenChanged, this, [this](QScreen *) {
                    if (m_videoHoleMode) syncVideoHoleGeometry();
                });
            m_windowVisConn = connect(
                win, &QWindow::visibilityChanged, this, [this](QWindow::Visibility) {
                    if (m_videoHoleMode) syncVideoHoleGeometry();
                });
        }
        if (m_videoHoleMode) {
            syncVideoHoleGeometry();
        }
    });
}

VideoViewportItem::~VideoViewportItem() {
    if (m_windowSgErrorConn) {
        QObject::disconnect(m_windowSgErrorConn);
        m_windowSgErrorConn = {};
    }
    if (m_windowScreenConn) {
        QObject::disconnect(m_windowScreenConn);
        m_windowScreenConn = {};
    }
    if (m_windowVisConn) {
        QObject::disconnect(m_windowVisConn);
        m_windowVisConn = {};
    }
    m_bridge->alive.store(false, std::memory_order_release);
    if (m_bridge->emitter) {
        m_bridge->emitter->invalidate();
    }
}

void VideoViewportItem::setVideoHoleMode(bool enabled) {
    const SurfaceHostKind nextKind = enabled ? SurfaceHostKind::WaylandSubsurface
                                             : SurfaceHostKind::UnifiedSceneGraph;
    if (m_videoHoleMode == enabled && m_hostKind == nextKind) return;
    m_videoHoleMode = enabled;
    m_hostKind = nextKind;
    emit videoHoleModeChanged();
    if (m_videoHoleMode) {
        syncVideoHoleGeometry();
    } else {
        const QRectF rect = currentWindowGeometry();
        const qreal dpr = currentDevicePixelRatio();
        emit videoHoleGeometryChanged(rect, dpr, false);
        if (m_videoHoleGeometryCallback) {
            m_videoHoleGeometryCallback(rect, dpr, false);
        }
    }
    update();
}

void VideoViewportItem::setHostKind(SurfaceHostKind kind) {
    const bool hole = (kind == SurfaceHostKind::WaylandSubsurface);
    if (m_hostKind == kind && m_videoHoleMode == hole) return;
    m_hostKind = kind;
    m_videoHoleMode = hole;
    emit videoHoleModeChanged();
    if (m_videoHoleMode) {
        syncVideoHoleGeometry();
    } else {
        const QRectF rect = currentWindowGeometry();
        const qreal dpr = currentDevicePixelRatio();
        emit videoHoleGeometryChanged(rect, dpr, false);
        if (m_videoHoleGeometryCallback) {
            m_videoHoleGeometryCallback(rect, dpr, false);
        }
    }
    update();
}

void VideoViewportItem::setVideoHoleGeometryCallback(VideoHoleGeometryCallback cb) {
    m_videoHoleGeometryCallback = std::move(cb);
    if (m_videoHoleMode && m_videoHoleGeometryCallback) {
        syncVideoHoleGeometry();
    }
}

QRectF VideoViewportItem::currentWindowGeometry() const {
    const QPointF topLeft = mapToScene(QPointF(0.0, 0.0));
    return QRectF(topLeft.x(), topLeft.y(), std::max(0.0, width()), std::max(0.0, height()));
}

qreal VideoViewportItem::currentDevicePixelRatio() const {
    if (QQuickWindow *win = window()) {
        const qreal dpr = win->effectiveDevicePixelRatio();
        if (dpr > 0.0) return dpr;
    }
    return 1.0;
}

void VideoViewportItem::syncVideoHoleGeometry() {
    const QRectF rect = currentWindowGeometry();
    const qreal dpr = currentDevicePixelRatio();
    const QQuickWindow *win = window();
    const bool winVisible = !win || win->isVisible();
    const bool effVisible = m_videoHoleMode && isVisible() && winVisible
                            && rect.width() > 0.0 && rect.height() > 0.0;
    emit videoHoleGeometryChanged(rect, dpr, effVisible);
    if (m_videoHoleGeometryCallback) {
        m_videoHoleGeometryCallback(rect, dpr, effVisible);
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
    SurfaceHostStats s = m_bridge->stats();
    if (m_videoHoleMode) {
        s.hostKind = m_hostKind;
        s.fboCopiesPerFrame = 0;
    }
    return s;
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
    if (m_videoHoleMode) {
        delete oldNode;
        return nullptr;
    }
    QQuickWindow *win = window();
    if (!win || width() <= 0.0 || height() <= 0.0 || m_bridge->sceneGraphFailed.load(std::memory_order_acquire)) {
        delete oldNode;
        return nullptr;
    }

    const int effectivePasses = m_offscreenOverlayPasses + (isTextureProvider() ? 1 : 0);
    m_bridge->offscreenOverlayPasses.store(effectivePasses, std::memory_order_release);

    return syncVideoStageNode(
        oldNode, m_bridge, win, QSizeF(width(), height()), win->effectiveDevicePixelRatio(), m_postParams);
}

void VideoViewportItem::geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) {
    QQuickItem::geometryChange(newGeometry, oldGeometry);
    if (m_videoHoleMode && newGeometry != oldGeometry) {
        syncVideoHoleGeometry();
    }
}

void VideoViewportItem::itemChange(ItemChange change, const ItemChangeData &value) {
    QQuickItem::itemChange(change, value);
    if (!m_videoHoleMode) return;
    if (change == ItemVisibleHasChanged || change == ItemSceneChange || change == ItemDevicePixelRatioHasChanged) {
        syncVideoHoleGeometry();
    }
}

void VideoViewportItem::releaseResources() {
    // Qt Quick destroys VideoStageNode automatically on the render thread when resources release.
}

} // namespace luma
