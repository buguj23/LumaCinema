#pragma once

#include <QQuickFramebufferObject>
#include <atomic>
#include <memory>

struct mpv_handle;

namespace luma {

class MpvPlayerController;

// Thread-safe bridge shared between GUI-thread MpvVideoItem, Qt Render-thread
// MpvFboRenderer, and mpv internal wakeup thread — eliminates all raw-pointer UAF!
struct MpvRenderBridge {
    std::atomic<mpv_handle *> mpv{nullptr};
    std::atomic<bool> alive{true};
    std::atomic<bool> paused{true};
    std::atomic<bool> hasNewFrame{false};
};

class MpvVideoItem : public QQuickFramebufferObject {
    Q_OBJECT
    Q_PROPERTY(QObject *controller READ controller WRITE setController NOTIFY controllerChanged)
    Q_PROPERTY(bool renderReady READ renderReady NOTIFY renderReadyChanged)

public:
    explicit MpvVideoItem(QQuickItem *parent = nullptr);
    ~MpvVideoItem() override;

    Renderer *createRenderer() const override;

    QObject *controller() const;
    void setController(QObject *ctrl);
    bool renderReady() const { return m_renderReady; }

    std::shared_ptr<MpvRenderBridge> bridge() const { return m_bridge; }
    void notifyRenderReady();
    void recordFrameRendered();

signals:
    void controllerChanged();
    void renderReadyChanged();
    void mpvFrameReady();

public slots:
    void onMpvUpdateRequested();

private:
    MpvPlayerController *m_controller = nullptr;
    std::shared_ptr<MpvRenderBridge> m_bridge;
    bool m_renderReady = false;
};

} // namespace luma
