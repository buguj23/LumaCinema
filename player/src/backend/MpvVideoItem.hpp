#pragma once

#include "core/SafeDispatch.hpp"

#include <QQuickRhiItem>
#include <qqmlregistration.h>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>

struct mpv_handle;

namespace luma {

class FrameTimingBuffer;
class MpvPlayerController;

// Thread-safe bridge shared between GUI-thread MpvVideoItem, Qt Render-thread
// MpvRhiRenderer, and mpv internal wakeup thread — ZERO cross-thread QPointer, ZERO std::function data race!
struct MpvRenderBridge {
    std::atomic<mpv_handle *> mpv{nullptr};
    std::atomic<bool> alive{true};
    std::atomic<bool> paused{true};
    std::atomic<bool> hasNewFrame{false};
    std::atomic<bool> sceneGraphFailed{false};
    std::shared_ptr<SafeEmitter<class MpvVideoItem>> emitter;

    void setTimingBuffer(std::shared_ptr<FrameTimingBuffer> buf) {
        std::lock_guard<std::mutex> lock(m_timingMutex);
        m_timingBuf = std::move(buf);
    }

    std::shared_ptr<FrameTimingBuffer> timingBuffer() const {
        std::lock_guard<std::mutex> lock(m_timingMutex);
        return m_timingBuf;
    }

private:
    mutable std::mutex m_timingMutex;
    std::shared_ptr<FrameTimingBuffer> m_timingBuf;
};

// Embedded video item built on QQuickRhiItem instead of QQuickFramebufferObject.
//
// Default render path (Qt Quick Vulkan RHI backend):
//   libmpv OpenGL render API -> dedicated EGL/OpenGL 4.5 context on the same GPU
//   -> GL_EXT_memory_object_fd import of an exportable Vulkan RGBA16F VkImage
//   -> QRhiTexture::createFrom(VkImage) sampled zero-copy by a QRhi graphics
//      pipeline into QQuickRhiItem's RGBA16F color buffer.
//   No CPU readback and no intermediate copy exist in this path.
//
// OpenGL RHI fallback (LUMA_RHI_BACKEND=opengl):
//   libmpv renders into a Qt-context RGBA16F FBO; QRhiTexture::createFrom(GLuint)
//   wrapped by the same fullscreen present pipeline.
class MpvVideoItem : public QQuickRhiItem {
    Q_OBJECT
    QML_NAMED_ELEMENT(MpvVideoItem)
    Q_PROPERTY(QObject *controller READ controller WRITE setController NOTIFY controllerChanged)
    Q_PROPERTY(bool renderReady READ renderReady NOTIFY renderReadyChanged)

public:
    explicit MpvVideoItem(QQuickItem *parent = nullptr);
    ~MpvVideoItem() override;

    QObject *controller() const;
    void setController(QObject *ctrl);
    bool renderReady() const { return m_renderReady; }

    std::shared_ptr<MpvRenderBridge> bridge() const { return m_bridge; }
    void notifyRenderReady();
    void notifyRenderBackendKind(int kind);

signals:
    void controllerChanged();
    void renderReadyChanged();
    void mpvFrameReady();

public slots:
    void onMpvUpdateRequested();

protected:
    QQuickRhiItemRenderer *createRenderer() override;

private:
    MpvPlayerController *m_controller = nullptr;
    std::shared_ptr<MpvRenderBridge> m_bridge;
    bool m_renderReady = false;
    QMetaObject::Connection m_windowSgErrorConn;
};

} // namespace luma
