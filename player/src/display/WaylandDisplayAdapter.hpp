#pragma once

#include "display/IDisplayAdapter.hpp"

#include <QPointer>
#include <memory>

struct wl_display;
struct wl_compositor;
struct wl_subcompositor;
struct wl_surface;
struct wp_fractional_scale_manager_v1;
struct wp_viewporter;

namespace luma {

// Native Wayland Display Adapter built around a single wl_registry listener with full
// global_remove cleanup and strict surface protocol ownership compliance:
//  - Always records ALL advertised Wayland globals + versions (even if build-time XML absent).
//  - Read-only probing via wp_color_management_output_v1 (NEVER calls get_surface on Qt's
//    wl_surface, preventing fatal protocol error `already_exists` on Qt 6.10+!).
//  - Optional wp_color_representation_manager_v1 global binding when protocol XML is present.
//  - Real hardware VBlank + ZERO_COPY Direct Scanout feedback via wp_presentation.
//  - Scanout format/modifier tranche feedback via zwp_linux_dmabuf_v1 v4+.
//  - Native zwp_idle_inhibit_v1 (for IdleInhibitCoordinator), wp_content_type_v1, and
//    ext_background_effect_v1.
class WaylandDisplayAdapter final : public IDisplayAdapter {
    Q_OBJECT

public:
    explicit WaylandDisplayAdapter(QObject *parent = nullptr);
    ~WaylandDisplayAdapter() override;

    DisplayServerKind kind() const override { return DisplayServerKind::Wayland; }
    bool isConnected() const override { return m_connected; }
    void attachWindow(QQuickWindow *window) override;

    bool setIdleInhibit(bool active) override;
    void setVideoContentType(bool isVideo) override;
    void setBlurRegions(const QVariantList &rects) override;
    void requestPresentationFeedback() override;

    DisplayOutputMetrics outputMetrics() const override { return m_metrics; }
    WaylandCapabilities waylandCapabilities() const override { return m_caps; }

    bool nativeBlurAvailable() const { return m_nativeBlurAvailable; }
    bool nativeBlurActive() const { return m_nativeBlurActive; }
    bool idleInhibitAvailable() const { return m_caps.hasIdleInhibit; }
    bool contentTypeAvailable() const { return m_caps.hasContentType; }

    // Read-only Wayland scaling protocol handles for LumaCinema-owned video subsurfaces ONLY.
    // NEVER call wp_fractional_scale_manager_v1_get_fractional_scale or wp_viewporter_get_viewport
    // on Qt's top-level wl_surface (QtWayland owns those surface extensions on Qt 6.10+).
    wp_fractional_scale_manager_v1 *fractionalScaleManager() const;
    wp_viewporter *viewporter() const;

    // Shared host Wayland handles for WaylandSubsurfaceMpvHost child subsurface attachment.
    wl_display *nativeDisplay() const;
    wl_compositor *compositor() const;
    wl_subcompositor *subcompositor() const;
    wl_surface *parentSurface() const;
    QQuickWindow *attachedWindow() const;

    // Binds this adapter to an externally owned wl_display and optional parent wl_surface
    // (used by in-process mock-compositor CTest suites without requiring an external display server).
    bool connectExternalDisplay(wl_display *display, wl_surface *parentSurface = nullptr);

    // True once the non-blocking chained wl_display_sync initialization state machine has completed.
    bool isInitialSyncComplete() const;

    // True when bound via connectExternalDisplay() rather than Qt's shared Wayland QPA display.
    bool isExternalDisplay() const;

private:
    void recomputeCapabilities(bool emitSignal = true);
    void syncOutputMetricsFromActiveScreen();

    struct Impl;
    std::unique_ptr<Impl> m_impl;

    WaylandCapabilities m_caps;
    DisplayOutputMetrics m_metrics;
    bool m_connected = false;
    bool m_nativeBlurAvailable = false;
    bool m_nativeBlurActive = false;
    bool m_idleInhibitActive = false;
    bool m_videoContentActive = false;
    bool m_hasPresentationRefresh = false;
};

} // namespace luma
