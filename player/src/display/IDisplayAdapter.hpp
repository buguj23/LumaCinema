#pragma once

#include "platform/CapabilityProbe.hpp"

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <cstdint>

class QQuickWindow;

namespace luma {

struct PresentationFeedbackEvent {
    uint64_t presentedNs = 0;
    uint64_t refreshNs = 0;
    uint64_t sequence = 0;
    bool zeroCopy = false;
    bool vsync = false;
    bool hwClock = false;
    bool discarded = false;
};

struct DisplayOutputMetrics {
    QString connectorName;
    double refreshHz = 60.0;
    uint64_t refreshNs = 16666667ULL;
    bool compositorManagesColor = false;
    bool hdrEnabled = false;
    bool wideColorGamut = false;
    QByteArray iccProfileBytes;
    WaylandColorOutputInfo waylandColor;
};

// Abstract display-system boundary strictly isolating Wayland, X11, and Headless backends.
// Zero X11 symbols leak into Wayland code and zero Wayland protocols touch X11.
class IDisplayAdapter : public QObject {
    Q_OBJECT

public:
    explicit IDisplayAdapter(QObject *parent = nullptr) : QObject(parent) {}
    ~IDisplayAdapter() override = default;

    virtual DisplayServerKind kind() const = 0;
    virtual bool isConnected() const = 0;
    virtual void attachWindow(QQuickWindow *window) = 0;

    // Single-owner idle-inhibit hook invoked ONLY by IdleInhibitCoordinator.
    // Returns true if this native display adapter actively owns the inhibitor.
    virtual bool setIdleInhibit(bool active) = 0;

    virtual void setVideoContentType(bool isVideo) = 0;
    virtual void setBlurRegions(const QVariantList &rects) = 0;
    virtual void requestPresentationFeedback() = 0;

    virtual DisplayOutputMetrics outputMetrics() const = 0;
    virtual WaylandCapabilities waylandCapabilities() const { return {}; }

signals:
    void capabilitiesChanged();
    void outputMetricsChanged();
    void presentationFeedback(const luma::PresentationFeedbackEvent &event);
};

} // namespace luma
