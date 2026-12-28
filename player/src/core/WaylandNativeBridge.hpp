#pragma once

#include "core/QmlSingletonSupport.hpp"

#include <QObject>
#include <QRect>
#include <QVariantList>
#include <memory>

class QQuickWindow;

namespace luma {

// Additive 2026 Native Wayland Protocol Bridge (zero-overhead graceful fallback on X11/offscreen):
// - ext_background_effect_manager_v1 (with KWin org_kde_kwin_blur_manager fallback) for TRUE compositor blur
// - zwp_idle_inhibit_manager_v1 for 100% cross-compositor screen-saver inhibition during playback
// - wp_content_type_manager_v1 to tag active video playback as WP_CONTENT_TYPE_V1_TYPE_VIDEO
class WaylandNativeBridge : public QObject {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(WaylandBridge)
    Q_PROPERTY(bool active READ active NOTIFY capabilitiesChanged)
    Q_PROPERTY(bool nativeBlurAvailable READ nativeBlurAvailable NOTIFY capabilitiesChanged)
    Q_PROPERTY(bool nativeBlurActive READ nativeBlurActive NOTIFY capabilitiesChanged)
    Q_PROPERTY(bool idleInhibitAvailable READ idleInhibitAvailable NOTIFY capabilitiesChanged)
    Q_PROPERTY(bool contentTypeAvailable READ contentTypeAvailable NOTIFY capabilitiesChanged)

public:
    LUMA_QML_SINGLETON_INSTANCE(WaylandNativeBridge)
    explicit WaylandNativeBridge(QObject *parent);
    ~WaylandNativeBridge() override;

    void attachWindow(QQuickWindow *window);

    bool active() const { return m_active; }
    bool nativeBlurAvailable() const { return m_nativeBlurAvailable; }
    bool nativeBlurActive() const { return m_nativeBlurActive; }
    bool idleInhibitAvailable() const { return m_idleInhibitAvailable; }
    bool contentTypeAvailable() const { return m_contentTypeAvailable; }

    Q_INVOKABLE void setVideoPlaybackActive(bool playing);
    Q_INVOKABLE void setBlurRegions(const QVariantList &rects);
    Q_INVOKABLE void clearBlurRegions();

signals:
    void capabilitiesChanged();

private:
    void recomputeCapabilities(bool emitSignal = true);
    struct Impl;
    std::unique_ptr<Impl> m_impl;

    bool m_active = false;
    bool m_nativeBlurAvailable = false;
    bool m_nativeBlurActive = false;
    bool m_idleInhibitAvailable = false;
    bool m_contentTypeAvailable = false;
    bool m_videoPlaying = false;
};

} // namespace luma
