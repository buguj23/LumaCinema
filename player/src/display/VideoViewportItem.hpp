#pragma once

#include "core/SafeDispatch.hpp"
#include "display/IVideoSurfaceHost.hpp"
#include "platform/CapabilityProbe.hpp"
#include "video/FrameCallback.hpp"

#include <QQuickItem>
#include <QRectF>
#include <QString>
#include <QVector>
#include <qqmlregistration.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>

struct mpv_handle;

namespace luma {

class NativeVideoBridge;

// Lock-free / mutex-safe render bridge shared between GUI-thread VideoViewportItem,
// Qt Quick render-thread VideoStageNode, and mpv's internal wakeup thread.
struct VideoRenderBridge {
    std::atomic<bool> probeOnly{false};
    std::atomic<mpv_handle *> mpv{nullptr};
    std::atomic<bool> alive{true};
    std::atomic<bool> paused{true};
    std::atomic<bool> updateQueued{false};
    std::atomic<bool> backoffWakeQueued{false};
    std::atomic<bool> backpressureActive{false};
    std::atomic<bool> pendingMpvWakeWhileBusy{false};
    std::atomic<bool> mpvContextReadyReconfirmRequested{false};
    std::atomic<bool> sceneGraphFailed{false};
    std::atomic<int> offscreenOverlayPasses{0};
    std::shared_ptr<SafeEmitter<class VideoViewportItem>> emitter;

    void setScanoutFormatHints(const QVector<WaylandDmabufFormat> &hints) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_scanoutHints = hints;
    }

    QVector<WaylandDmabufFormat> scanoutFormatHints() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_scanoutHints;
    }

    void setFramePresentedCallback(std::function<void(bool freshFrame)> cb) {
        m_frameCb.set(std::move(cb));
    }

    void notifyFramePresented(bool freshFrame) const {
        m_frameCb.notify(freshFrame);
    }

    void updateStats(const SurfaceHostStats &s) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stats = s;
    }

    void updateNativeStats(SurfaceHostStats &stats, bool presented = false, bool reused = false) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (presented) ++m_nativePresentedFrames;
        if (reused) ++m_nativeReusedFrames;
        stats.presentedFrames = m_nativePresentedFrames;
        stats.reusedRenderFrames = m_nativeReusedFrames;
        m_stats = stats;
    }

    SurfaceHostStats stats() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_stats;
    }

    void setNativeBridge(std::shared_ptr<NativeVideoBridge> bridge) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_nativeBridge = std::move(bridge);
    }

    std::shared_ptr<NativeVideoBridge> nativeBridge() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_nativeBridge;
    }

private:
    mutable std::mutex m_mutex;
    QVector<WaylandDmabufFormat> m_scanoutHints;
    FrameCallback m_frameCb;
    SurfaceHostStats m_stats;
    uint64_t m_nativePresentedFrames = 0;
    uint64_t m_nativeReusedFrames = 0;
    std::shared_ptr<NativeVideoBridge> m_nativeBridge;
};

// Route B Unified SceneGraph Video Surface Host (Qt 6.7–6.12 compatible):
//  - Subclasses QQuickItem (NOT QQuickRhiItem!), eliminating QQuickRhiItem's extra
//    full-resolution RGBA16F offscreen FBO copy!
//  - Passthrough mode renders directly via QSGImageNode over the 3-slot VulkanRingInterop
//    VkImage (0 intermediate FBO copies, 0 glFinish() stalls, read-retirement protected!).
//  - Post-processing / A-B split / HDR scope mode renders directly via a fused
//    QSGMaterialShader (luma_post.frag.qsb) into Qt's main swapchain render pass,
//    eliminating QML's ShaderEffectSource + ShaderEffect extra FBO copy as well!
class VideoViewportItem : public QQuickItem, public IVideoSurfaceHost {
    Q_OBJECT
    QML_NAMED_ELEMENT(VideoViewportItem)
    Q_PROPERTY(bool renderReady READ renderReady NOTIFY renderReadyChanged)
    Q_PROPERTY(bool postEnabled READ postEnabled WRITE setPostEnabled NOTIFY postParamsChanged)
    Q_PROPERTY(bool abSplitEnabled READ abSplitEnabled WRITE setAbSplitEnabled NOTIFY postParamsChanged)
    Q_PROPERTY(double abSplitPos READ abSplitPos WRITE setAbSplitPos NOTIFY postParamsChanged)
    Q_PROPERTY(double toneLift READ toneLift WRITE setToneLift NOTIFY postParamsChanged)
    Q_PROPERTY(double casStrength READ casStrength WRITE setCasStrength NOTIFY postParamsChanged)
    Q_PROPERTY(double sdrBoost READ sdrBoost WRITE setSdrBoost NOTIFY postParamsChanged)
    Q_PROPERTY(double hdrSat READ hdrSat WRITE setHdrSat NOTIFY postParamsChanged)
    Q_PROPERTY(int hdrAnalysisMode READ hdrAnalysisMode WRITE setHdrAnalysisMode NOTIFY postParamsChanged)
    Q_PROPERTY(int outPrimaries READ outPrimaries WRITE setOutPrimaries NOTIFY postParamsChanged)
    Q_PROPERTY(QRectF videoRect READ videoRect WRITE setVideoRect NOTIFY postParamsChanged)
    Q_PROPERTY(QString interopSyncMode READ interopSyncMode NOTIFY statsChanged)
    Q_PROPERTY(int fboCopiesPerFrame READ fboCopiesPerFrame NOTIFY statsChanged)
    Q_PROPERTY(int offscreenOverlayPasses READ offscreenOverlayPasses WRITE setOffscreenOverlayPasses NOTIFY offscreenOverlayPassesChanged)
    Q_PROPERTY(bool videoHoleMode READ videoHoleMode WRITE setVideoHoleMode NOTIFY videoHoleModeChanged)

public:
    using VideoHoleGeometryCallback = std::function<void(const QRectF &windowRect, qreal dpr, bool visible)>;

    explicit VideoViewportItem(QQuickItem *parent = nullptr);
    ~VideoViewportItem() override;

    // IVideoSurfaceHost
    SurfaceHostKind hostKind() const override { return m_hostKind; }
    bool isReady() const override { return m_videoHoleMode || m_renderReady; }
    void requestFrameUpdate() override;
    void setPostParams(const VideoPostParams &params) override;
    SurfaceHostStats stats() const override;

    // Transparent video-hole mode (WaylandSubsurface / X11 --wid)
    bool videoHoleMode() const { return m_videoHoleMode; }
    void setVideoHoleMode(bool enabled);
    void setHostKind(SurfaceHostKind kind);
    void setVideoHoleGeometryCallback(VideoHoleGeometryCallback cb);
    QRectF currentWindowGeometry() const;
    qreal currentDevicePixelRatio() const;
    void syncVideoHoleGeometry();

    // Decoupled C++ engine hooks (zero circular dependency on MpvPlayerController)
    void attachMpvHandle(mpv_handle *mpv);
    void attachNativeBridge(std::shared_ptr<NativeVideoBridge> bridge);
    void setNativeProbeOnly(bool probeOnly);
    void setMpvContextReadyCallback(std::function<void(bool)> callback);
    void requestMpvContextConfirmation();
    void setPausedState(bool paused);
    void setScanoutFormatHints(const QVector<WaylandDmabufFormat> &hints);
    void setFramePresentedCallback(std::function<void(bool freshFrame)> cb);

    bool renderReady() const { return m_renderReady; }
    bool postEnabled() const { return m_postParams.enabled; }
    bool abSplitEnabled() const { return m_postParams.abSplitEnabled; }
    double abSplitPos() const { return m_postParams.abSplitPos; }
    double toneLift() const { return m_postParams.toneLift; }
    double casStrength() const { return m_postParams.casStrength; }
    double sdrBoost() const { return m_postParams.sdrBoost; }
    double hdrSat() const { return m_postParams.hdrSat; }
    int hdrAnalysisMode() const { return m_postParams.hdrAnalysisMode; }
    int outPrimaries() const { return m_postParams.outPrimaries; }
    QRectF videoRect() const { return m_postParams.videoRect; }
    QString interopSyncMode() const;
    int fboCopiesPerFrame() const;
    int offscreenOverlayPasses() const { return m_offscreenOverlayPasses; }

    void setPostEnabled(bool v);
    void setAbSplitEnabled(bool v);
    void setAbSplitPos(double v);
    void setToneLift(double v);
    void setCasStrength(double v);
    void setSdrBoost(double v);
    void setHdrSat(double v);
    void setHdrAnalysisMode(int v);
    void setOutPrimaries(int v);
    void setVideoRect(const QRectF &r);
    void setOffscreenOverlayPasses(int count);

    std::shared_ptr<VideoRenderBridge> bridge() const { return m_bridge; }
    void notifyRenderReady();
    void notifyRenderBackendKind(int kind);
    void notifyStatsUpdated();
    void notifyLowVramWarning(const QString &warning);
    void notifyMpvContextReady(bool ready);
    void scheduleBackoffRetry(int delayMs);

signals:
    void renderReadyChanged();
    void renderBackendKindChanged(int kind);
    void postParamsChanged();
    void offscreenOverlayPassesChanged();
    void statsChanged();
    void lowVramWarningChanged(const QString &warning);
    void frameReady();
    void videoHoleModeChanged();
    void videoHoleGeometryChanged(const QRectF &windowRect, qreal devicePixelRatio, bool visible);

public slots:
    void onMpvUpdateRequested();
    void onBackoffRetryTriggered();

protected:
    QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *data) override;
    void geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) override;
    void itemChange(ItemChange change, const ItemChangeData &value) override;
    void releaseResources() override;

private:
    std::shared_ptr<VideoRenderBridge> m_bridge;
    VideoPostParams m_postParams;
    SurfaceHostKind m_hostKind = SurfaceHostKind::UnifiedSceneGraph;
    bool m_videoHoleMode = false;
    int m_offscreenOverlayPasses = 0;
    bool m_renderReady = false;
    QMetaObject::Connection m_windowSgErrorConn;
    QMetaObject::Connection m_windowScreenConn;
    QMetaObject::Connection m_windowVisConn;
    std::function<void(bool)> m_mpvContextReadyCallback;
    VideoHoleGeometryCallback m_videoHoleGeometryCallback;
};

} // namespace luma
