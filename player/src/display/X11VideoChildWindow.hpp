#pragma once

#include <QObject>
#include <QRect>
#include <QRectF>
#include <QtGlobal>

class QQuickWindow;

namespace luma {

// Tier 1 X11 native child window host for stock mpv embedding
// (`--vo=gpu-next --gpu-api=vulkan --gpu-context=x11vk --wid=<XID>`).
// Guarded by LUMA_HAS_X11 so Wayland-only and offscreen builds remain clean.
class X11VideoChildWindow : public QObject {
    Q_OBJECT

public:
    explicit X11VideoChildWindow(QObject *parent = nullptr);
    ~X11VideoChildWindow() override;

    static bool isSupportedOnCurrentPlatform();
    static QRect computePixelRect(const QRectF &logicalRect, qreal devicePixelRatio);

    bool ensureCreated(QQuickWindow *parentWindow);
    void syncGeometry(const QRectF &logicalRect, qreal devicePixelRatio, bool visible);
    void destroy();

    quint64 windowId() const { return m_childXid; }
    bool isValid() const { return m_childXid != 0; }
    bool isVisible() const { return m_visible; }
    QRect lastSyncedPixelRect() const { return m_lastPixelRect; }

signals:
    void windowIdChanged(quint64 xid);

private:
    quint64 m_parentXid = 0;
    quint64 m_childXid = 0;
    void *m_display = nullptr; // X11 Display* when LUMA_HAS_X11 is defined
    QRect m_lastPixelRect;
    bool m_visible = false;
};

} // namespace luma
