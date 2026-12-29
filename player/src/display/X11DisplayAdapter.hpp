#pragma once

#include "display/IDisplayAdapter.hpp"

#include <QPointer>
#include <memory>

namespace luma {

// Strictly isolated X11 display backend (guarded by LUMA_HAS_X11).
// Reads XRandR active output refresh rate and _ICC_PROFILE root window atom without
// leaking any Xlib/XRandR headers or symbols into Wayland codepaths.
class X11DisplayAdapter final : public IDisplayAdapter {
    Q_OBJECT

public:
    explicit X11DisplayAdapter(QObject *parent = nullptr);
    ~X11DisplayAdapter() override;

    DisplayServerKind kind() const override { return DisplayServerKind::X11; }
    bool isConnected() const override { return m_connected; }
    void attachWindow(QQuickWindow *window) override;

    bool setIdleInhibit(bool active) override;
    void setVideoContentType(bool isVideo) override;
    void setBlurRegions(const QVariantList &rects) override;
    void requestPresentationFeedback() override;

    DisplayOutputMetrics outputMetrics() const override { return m_metrics; }

    void refreshOutputMetrics();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    QPointer<QQuickWindow> m_window;
    DisplayOutputMetrics m_metrics;
    bool m_connected = false;
    bool m_inhibited = false;
};

} // namespace luma
