#pragma once

#include "platform/CapabilityProbe.hpp"

#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QVector>
#include <QWindow>
#include <cstdint>
#include <functional>

namespace luma {

class PortalAdapter;

// Plain environment descriptors (ZERO circular include of CapabilityProbe.hpp or WaylandDisplayAdapter.hpp!).
struct IdleEnvironmentFlags {
    bool isWayland = false;
    bool isX11 = false;
    bool isFlatpak = false;
    bool isSandboxed = false;
    bool hasSessionDbus = false;
    bool hasPortalInhibit = false;
    QString xdgCurrentDesktop;
};

// Single-Owner Sleep/Idle Inhibition Coordinator (enforces ADR-001 `noDoubleInhibit` invariant!):
// Strict priority ladder (activates AT MOST ONE backend at any time):
//   1. Wayland `zwp_idle_inhibit_manager_v1` via injected callback `waylandInhibitFn`
//   2. XDG Desktop Portal `org.freedesktop.portal.Inhibit` via `PortalAdapter` (sandbox-safe!)
//   3. Legacy D-Bus ScreenSaver chain (`org.freedesktop.ScreenSaver` -> KDE legacy -> XFCE -> GNOME)
//      (unsandboxed sessions only)
//   4. X11 `xdg-screensaver reset` periodic timer (X11 unsandboxed fallback only)
class IdleInhibitCoordinator : public QObject {
    Q_OBJECT

public:
    struct DbusInhibitTarget {
        QString name;
        QString service;
        QString path;
        QString interface;
        QString inhibitMethod;
        QString uninhibitMethod;
        bool gnomeSignature = false;
    };

    explicit IdleInhibitCoordinator(QObject *parent = nullptr);
    ~IdleInhibitCoordinator() override;

    void configure(const IdleEnvironmentFlags &env,
                   std::function<bool(bool)> waylandInhibitFn = {},
                   PortalAdapter *portal = nullptr,
                   QWindow *window = nullptr);

    // Convenience overload consuming shared CapabilityProbe::probeEnvironment() directly.
    void configure(const EnvironmentCapabilities &env,
                   std::function<bool(bool)> waylandInhibitFn = {},
                   PortalAdapter *portal = nullptr,
                   QWindow *window = nullptr) {
        IdleEnvironmentFlags flags;
        flags.isWayland = env.isWayland();
        flags.isX11 = env.isX11();
        flags.isFlatpak = env.isFlatpak();
        flags.isSandboxed = env.isSandboxed();
        flags.hasSessionDbus = env.portals.sessionDbusAvailable;
        flags.hasPortalInhibit = env.portals.inhibitVersion > 0;
        flags.xdgCurrentDesktop = env.desktop;
        configure(flags, std::move(waylandInhibitFn), portal, window);
    }

    void setWindow(QWindow *window) { m_window = window; }
    void setWaylandInhibitCallback(std::function<bool(bool)> fn) { m_waylandInhibitFn = std::move(fn); }
    void setPortalAdapter(PortalAdapter *portal);

    // Master toggle: call with `true` during active video playback, `false` when paused/stopped/audio-only.
    void setInhibitRequested(bool inhibit, const QString &reason = QStringLiteral("Playing video"));

    bool isInhibitRequested() const { return m_wantInhibit; }
    bool isActive() const { return activeBackendCount() > 0; }
    QString activeBackend() const { return m_activeBackend; }

    // Hard ADR-001 invariant check: strictly <= 1 active backend at all times!
    int activeBackendCount() const;
    bool noDoubleInhibitInvariant() const { return activeBackendCount() <= 1; }

    static QVector<DbusInhibitTarget> buildDbusInhibitChain(const QString &xdgCurrentDesktop);

signals:
    void stateChanged(bool active, const QString &backend);

private slots:
    void onPortalInhibitStateChanged(bool active);
    void onPortalInhibitFailed(const QString &error);
    void onXdgScreensaverTick();

private:
    void releaseAll(bool blocking);
    void tryPortalOrFallback();
    void tryNextDbusTarget(int targetIndex);
    void sendDbusUninhibit(int targetIndex, uint32_t cookie, bool blocking);
    void startXdgScreensaverFallback();
    void stopXdgScreensaverFallback();
    void updateActiveBackend(const QString &backend);

    IdleEnvironmentFlags m_env;
    std::function<bool(bool)> m_waylandInhibitFn;
    QPointer<PortalAdapter> m_portal;
    QPointer<QWindow> m_window;
    QVector<DbusInhibitTarget> m_dbusChain;

    bool m_wantInhibit = false;
    QString m_reason = QStringLiteral("Playing video");
    QString m_activeBackend = QStringLiteral("none");

    // Per-backend live ownership flags (enforces strict mutual exclusion)
    bool m_waylandActive = false;
    bool m_portalActive = false;
    bool m_portalPending = false;
    int m_activeDbusTarget = -1;
    uint32_t m_dbusCookie = 0;
    bool m_dbusInFlight = false;
    bool m_xdgFallbackActive = false;
    bool m_loggedFailure = false;
    QTimer m_xdgResetTimer;
};

} // namespace luma
