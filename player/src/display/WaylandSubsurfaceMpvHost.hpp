#pragma once

#include "display/IVideoSurfaceHost.hpp"

#include <QObject>
#include <QRectF>
#include <QSize>
#include <QStringList>
#include <cstdint>
#include <memory>

class QQuickWindow;

namespace luma {

class WaylandDisplayAdapter;

// Route A in-process Wayland subsurface proxy hosting unmodified stock mpv 0.42+
// inside LumaCinema's main Qt Quick window via WAYLAND_SOCKET.
//
// Design & Guardrails:
//  - Runs an in-process wayland-server event loop integrated into Qt via QSocketNotifier.
//  - Forwards all 9 zero-copy globals (wl_compositor, wl_shm, zwp_linux_dmabuf_v1,
//    wp_linux_drm_syncobj_manager_v1, wp_color_manager_v1, wp_color_representation_manager_v1,
//    wp_viewporter, wp_presentation, wp_fractional_scale_manager_v1) plus wl_output.
//  - Strict SOCK_CLOEXEC / MSG_CMSG_CLOEXEC + immediate FD close after send (zero leaked FDs).
//  - Intercepts xdg_wm_base.get_xdg_surface / xdg_surface.get_toplevel to attach mpv's host
//    wl_surface below Qt's parent wl_surface via wl_subcompositor with an empty input region.
//  - NEVER calls wp_color_manager_v1.get_surface on Qt's parent wl_surface (Qt 6.10+ owns it).
//  - Zero compositor-name / XDG_CURRENT_DESKTOP branching.
class WaylandSubsurfaceMpvHost final : public QObject, public IVideoSurfaceHost {
    Q_OBJECT

public:
    explicit WaylandSubsurfaceMpvHost(WaylandDisplayAdapter *adapter = nullptr,
                                      QObject *parent = nullptr);
    ~WaylandSubsurfaceMpvHost() override;

    // IVideoSurfaceHost
    SurfaceHostKind hostKind() const override { return SurfaceHostKind::WaylandSubsurface; }
    bool isReady() const override;
    void requestFrameUpdate() override;
    void setPostParams(const VideoPostParams &params) override;
    SurfaceHostStats stats() const override;

    // Configuration & lifecycle
    void setDisplayAdapter(WaylandDisplayAdapter *adapter);
    void setResizeDebounceMs(int ms);
    int resizeDebounceMs() const;

    // Starts the private in-process wl_display server, creates a SOCK_CLOEXEC Unix socketpair,
    // registers the server FD on the private wl_display, and integrates it into Qt via QSocketNotifier.
    bool start();

    // Transfers ownership of the SOCK_CLOEXEC client socket FD to the caller (-1 if unavailable).
    int takeClientSocketFd();

    // Private listening socket name bound in $XDG_RUNTIME_DIR via wl_display_add_socket
    // (0600 permissions, safe for multi-connection Wayland clients such as mpv + Vulkan WSI).
    QString waylandSocketName() const;

    // Cleanly destroys subsurface, proxy objects, server wl_display, and closes any open FDs.
    void teardown();

    // Synchronized resize + wp_viewporter physical-pixel destination sizing.
    void setViewportGeometry(const QRectF &logicalRect, double devicePixelRatio);
    void handleParentWindowHidden();

    // Introspection & diagnostics
    bool isServerRunning() const;
    bool isHostGlobalsReady() const;
    bool isSubsurfaceAttached() const;
    bool isPlacedBelowParent() const;
    bool hasEmptyInputRegion() const;
    bool isColorManagementForwarded() const;
    bool isSyncResizeActive() const;
    int completedSyncResizeCount() const;
    QSize currentLogicalSize() const;
    uint32_t lastSentConfigureSerial() const;
    uint32_t lastAckedConfigureSerial() const;
    uint64_t serverClientFlushCount() const;
    QStringList forwardedGlobalNames() const;
    static QStringList supportedForwardedGlobals();

signals:
    void readyChanged(bool ready);
    void clientDisconnected();
    void surfaceLost(const QString &reason);
    void statsChanged();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace luma
