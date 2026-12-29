#pragma once

#include "core/QmlSingletonSupport.hpp"
#include "display/WaylandDisplayAdapter.hpp"

#include <QObject>
#include <QVariantList>
#include <memory>

class QQuickWindow;

namespace luma {

// Backward-compatible QML/C++ facade (`WaylandBridge`) delegating all Wayland protocol
// lifecycle to WaylandDisplayAdapter (single wl_registry, global_remove cleanup, strict
// WSI surface ownership compliance, wp_color_management_output_v1, wp_presentation,
// zwp_linux_dmabuf_v1 v4, zwp_idle_inhibit_v1, wp_content_type_v1, blur).
class WaylandNativeBridge : public QObject {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(WaylandBridge)
    Q_PROPERTY(bool active READ active NOTIFY capabilitiesChanged)
    Q_PROPERTY(bool nativeBlurAvailable READ nativeBlurAvailable NOTIFY capabilitiesChanged)
    Q_PROPERTY(bool nativeBlurActive READ nativeBlurActive NOTIFY capabilitiesChanged)
    Q_PROPERTY(bool idleInhibitAvailable READ idleInhibitAvailable NOTIFY capabilitiesChanged)
    Q_PROPERTY(bool contentTypeAvailable READ contentTypeAvailable NOTIFY capabilitiesChanged)
    Q_PROPERTY(bool colorManagementAvailable READ colorManagementAvailable NOTIFY capabilitiesChanged)
    Q_PROPERTY(bool presentationTimeAvailable READ presentationTimeAvailable NOTIFY capabilitiesChanged)

public:
    LUMA_QML_SINGLETON_INSTANCE(WaylandNativeBridge)
    explicit WaylandNativeBridge(QObject *parent);
    ~WaylandNativeBridge() override;

    void attachWindow(QQuickWindow *window);

    bool active() const;
    bool nativeBlurAvailable() const;
    bool nativeBlurActive() const;
    bool idleInhibitAvailable() const;
    bool contentTypeAvailable() const;
    bool colorManagementAvailable() const;
    bool presentationTimeAvailable() const;

    // Accessor & hooks for Wave 2B integration (IdleInhibitCoordinator, DisplayColorProbe, FramePacer)
    WaylandDisplayAdapter *adapter() const { return m_adapter.get(); }
    WaylandCapabilities waylandCapabilities() const;
    DisplayOutputMetrics outputMetrics() const;
    bool setIdleInhibit(bool active);
    void setExternalIdleCoordinatorActive(bool externalOwned) { m_externalIdleCoordinator = externalOwned; }
    void requestPresentationFeedback();

    Q_INVOKABLE void setVideoPlaybackActive(bool playing);
    Q_INVOKABLE void setBlurRegions(const QVariantList &rects);
    Q_INVOKABLE void clearBlurRegions();

signals:
    void capabilitiesChanged();
    void outputMetricsChanged();
    void presentationFeedback(const luma::PresentationFeedbackEvent &event);

private:
    std::unique_ptr<WaylandDisplayAdapter> m_adapter;
    bool m_externalIdleCoordinator = false;
    bool m_videoPlaying = false;
};

} // namespace luma
