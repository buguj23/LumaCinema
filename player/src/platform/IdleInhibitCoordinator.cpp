#include "platform/IdleInhibitCoordinator.hpp"
#include "platform/PortalAdapter.hpp"

#include <QDebug>
#include <QProcess>
#include <QStandardPaths>

namespace luma {

IdleInhibitCoordinator::IdleInhibitCoordinator(QObject *parent)
    : QObject(parent) {
    m_xdgResetTimer.setInterval(45000);
    m_xdgResetTimer.setSingleShot(false);
    connect(&m_xdgResetTimer, &QTimer::timeout, this, &IdleInhibitCoordinator::onXdgScreensaverTick);
}

IdleInhibitCoordinator::~IdleInhibitCoordinator() {
    m_wantInhibit = false;
    releaseAll(true);
}

void IdleInhibitCoordinator::setPortalAdapter(PortalAdapter *portal) {
    if (m_portal == portal) return;
    if (m_portal) {
        disconnect(m_portal, nullptr, this, nullptr);
    }
    m_portal = portal;
    if (m_portal) {
        connect(m_portal, &PortalAdapter::inhibitStateChanged,
                this, &IdleInhibitCoordinator::onPortalInhibitStateChanged);
        connect(m_portal, &PortalAdapter::inhibitFailed,
                this, &IdleInhibitCoordinator::onPortalInhibitFailed);
    }
}

void IdleInhibitCoordinator::configure(const IdleEnvironmentFlags &env,
                                       std::function<bool(bool)> waylandInhibitFn,
                                       PortalAdapter *portal,
                                       QWindow *window) {
    const bool wasRequested = m_wantInhibit;
    if (wasRequested) {
        releaseAll(false);
    }
    m_env = env;
    m_waylandInhibitFn = std::move(waylandInhibitFn);
    setPortalAdapter(portal);
    m_window = window;
    if (wasRequested) {
        setInhibitRequested(true, m_reason);
    }
}

void IdleInhibitCoordinator::updatePortalCapabilities(const PortalCapabilities &portals) {
    m_env.hasSessionDbus = portals.sessionDbusAvailable;
    m_env.hasPortalInhibit = portals.inhibitVersion > 0;

    if (!m_wantInhibit || !m_env.hasPortalInhibit) {
        return;
    }
    // ADR-001: Never stack a second backend when Wayland or Portal inhibit is already active/pending.
    if (m_waylandActive || m_portalActive || m_portalPending) {
        return;
    }
    if (m_xdgFallbackActive) {
        stopXdgScreensaverFallback();
    }
    tryPortalOrFallback();
}

int IdleInhibitCoordinator::activeBackendCount() const {
    int count = 0;
    if (m_waylandActive) ++count;
    if (m_portalActive) ++count;
    if (m_xdgFallbackActive) ++count;
    return count;
}

void IdleInhibitCoordinator::updateActiveBackend(const QString &backend) {
    if (m_activeBackend != backend) {
        m_activeBackend = backend;
        emit stateChanged(isActive(), m_activeBackend);
    }
}

void IdleInhibitCoordinator::setInhibitRequested(bool inhibit, const QString &reason) {
    m_reason = reason.isEmpty() ? QStringLiteral("Playing video") : reason;
    if (inhibit == m_wantInhibit && (!inhibit || isActive() || m_portalPending)) {
        return;
    }
    m_wantInhibit = inhibit;

    if (!inhibit) {
        releaseAll(false);
        return;
    }

    // Already holding an inhibitor or waiting for an async reply -> never stack a second one!
    if (isActive() || m_portalPending) {
        return;
    }

    // Priority 1: Native Wayland `zwp_idle_inhibit_manager_v1` (surface-bound, sandbox-safe!)
    if (m_env.isWayland && m_waylandInhibitFn) {
        if (m_waylandInhibitFn(true)) {
            m_waylandActive = true;
            m_loggedFailure = false;
            updateActiveBackend(QStringLiteral("wayland:zwp_idle_inhibit_v1"));
            return;
        }
    }

    // Priority 2+: Portal -> X11 xdg-screensaver
    tryPortalOrFallback();
}

void IdleInhibitCoordinator::tryPortalOrFallback() {
    if (!m_wantInhibit || isActive()) return;

    // Priority 2: XDG Desktop Portal `org.freedesktop.portal.Inhibit` (primary inside Flatpak!)
    if (m_portal && (m_env.hasPortalInhibit || m_env.isFlatpak || m_env.isSandboxed || m_portal->versions().hasInhibit())) {
        m_portalPending = true;
        if (m_portal->requestInhibit(PortalAdapter::kInhibitIdle, m_reason)) {
            return;
        }
        m_portalPending = false;
    }

    // Priority 3: X11 xdg-screensaver fallback (unsandboxed X11 sessions only)
    startXdgScreensaverFallback();
}

void IdleInhibitCoordinator::onPortalInhibitStateChanged(bool active) {
    if (active) {
        m_portalPending = false;
        if (!m_wantInhibit || activeBackendCount() > 0) {
            if (m_portal) m_portal->releaseInhibit(false);
            return;
        }
        m_portalActive = true;
        m_loggedFailure = false;
        updateActiveBackend(QStringLiteral("portal:org.freedesktop.portal.Inhibit"));
    } else if (m_portalActive) {
        m_portalActive = false;
        updateActiveBackend(QStringLiteral("none"));
    }
}

void IdleInhibitCoordinator::onPortalInhibitFailed(const QString & /*error*/) {
    if (!m_portalPending) return;
    m_portalPending = false;
    if (!m_wantInhibit || isActive()) return;

    startXdgScreensaverFallback();
}

void IdleInhibitCoordinator::startXdgScreensaverFallback() {
    if (!m_wantInhibit || isActive()) return;
    if (!m_env.isX11 || m_env.isSandboxed || m_env.isFlatpak) {
        if (!m_loggedFailure) {
            m_loggedFailure = true;
            qWarning() << "[LumaCinema][IdleInhibit] No available sleep inhibitor backend in current session.";
        }
        updateActiveBackend(QStringLiteral("unavailable"));
        return;
    }
    const QString exe = QStandardPaths::findExecutable(QStringLiteral("xdg-screensaver"));
    if (exe.isEmpty()) {
        updateActiveBackend(QStringLiteral("unavailable"));
        return;
    }
    QProcess::startDetached(exe, {QStringLiteral("reset")});
    m_xdgResetTimer.start();
    m_xdgFallbackActive = true;
    updateActiveBackend(QStringLiteral("x11:xdg-screensaver"));
}

void IdleInhibitCoordinator::stopXdgScreensaverFallback() {
    if (m_xdgResetTimer.isActive()) {
        m_xdgResetTimer.stop();
    }
    m_xdgFallbackActive = false;
}

void IdleInhibitCoordinator::onXdgScreensaverTick() {
    if (!m_wantInhibit || !m_xdgFallbackActive) {
        stopXdgScreensaverFallback();
        return;
    }
    const QString exe = QStandardPaths::findExecutable(QStringLiteral("xdg-screensaver"));
    if (exe.isEmpty()) {
        stopXdgScreensaverFallback();
        updateActiveBackend(QStringLiteral("unavailable"));
        return;
    }
    QProcess::startDetached(exe, {QStringLiteral("reset")});
}

void IdleInhibitCoordinator::releaseAll(bool blocking) {
    const bool hadPortal = m_portalActive || m_portalPending;
    m_portalPending = false;

    if (m_waylandActive) {
        m_waylandActive = false;
        if (m_waylandInhibitFn) {
            m_waylandInhibitFn(false);
        }
    }
    if (hadPortal) {
        m_portalActive = false;
        if (m_portal) {
            // Also cancels any in-flight PortalAdapter::m_wantInhibit before reply returns!
            m_portal->releaseInhibit(blocking);
        }
    }
    stopXdgScreensaverFallback();
    updateActiveBackend(QStringLiteral("none"));
}

} // namespace luma
