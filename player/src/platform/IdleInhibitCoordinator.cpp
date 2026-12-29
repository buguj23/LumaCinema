#include "platform/IdleInhibitCoordinator.hpp"
#include "platform/PortalAdapter.hpp"

#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDebug>
#include <QProcess>
#include <QStandardPaths>

namespace luma {

QVector<IdleInhibitCoordinator::DbusInhibitTarget>
IdleInhibitCoordinator::buildDbusInhibitChain(const QString &xdgCurrentDesktop) {
    const DbusInhibitTarget freedesktop{
        QStringLiteral("freedesktop"),
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("/org/freedesktop/ScreenSaver"),
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("Inhibit"),
        QStringLiteral("UnInhibit"),
        false,
    };
    const DbusInhibitTarget kdeLegacy{
        QStringLiteral("kde-legacy"),
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("/ScreenSaver"),
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("Inhibit"),
        QStringLiteral("UnInhibit"),
        false,
    };
    const DbusInhibitTarget xfce{
        QStringLiteral("xfce"),
        QStringLiteral("org.xfce.ScreenSaver"),
        QStringLiteral("/org/xfce/ScreenSaver"),
        QStringLiteral("org.xfce.ScreenSaver"),
        QStringLiteral("Inhibit"),
        QStringLiteral("UnInhibit"),
        false,
    };
    const DbusInhibitTarget gnome{
        QStringLiteral("gnome"),
        QStringLiteral("org.gnome.SessionManager"),
        QStringLiteral("/org/gnome/SessionManager"),
        QStringLiteral("org.gnome.SessionManager"),
        QStringLiteral("Inhibit"),
        QStringLiteral("Uninhibit"),
        true,
    };

    const QString desktop = xdgCurrentDesktop.toUpper();
    if (desktop.contains(QStringLiteral("XFCE"))) {
        return {xfce, freedesktop, kdeLegacy, gnome};
    }
    if (desktop.contains(QStringLiteral("GNOME"))
        || desktop.contains(QStringLiteral("UNITY"))
        || desktop.contains(QStringLiteral("CINNAMON"))
        || desktop.contains(QStringLiteral("BUDGIE"))
        || desktop.contains(QStringLiteral("COSMIC"))) {
        return {freedesktop, gnome, kdeLegacy, xfce};
    }
    return {freedesktop, kdeLegacy, xfce, gnome};
}

IdleInhibitCoordinator::IdleInhibitCoordinator(QObject *parent)
    : QObject(parent),
      m_dbusChain(buildDbusInhibitChain(qEnvironmentVariable("XDG_CURRENT_DESKTOP"))) {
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
    const QString desktop = env.xdgCurrentDesktop.isEmpty()
                                ? qEnvironmentVariable("XDG_CURRENT_DESKTOP")
                                : env.xdgCurrentDesktop;
    m_dbusChain = buildDbusInhibitChain(desktop);
    if (wasRequested) {
        setInhibitRequested(true, m_reason);
    }
}

int IdleInhibitCoordinator::activeBackendCount() const {
    int count = 0;
    if (m_waylandActive) ++count;
    if (m_portalActive) ++count;
    if (m_dbusCookie != 0 && m_activeDbusTarget >= 0) ++count;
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
    if (inhibit == m_wantInhibit && (!inhibit || isActive() || m_portalPending || m_dbusInFlight)) {
        return;
    }
    m_wantInhibit = inhibit;

    if (!inhibit) {
        releaseAll(false);
        return;
    }

    // Already holding an inhibitor or waiting for an async reply -> never stack a second one!
    if (isActive() || m_portalPending || m_dbusInFlight) {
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

    // Priority 2+: Portal -> legacy D-Bus ScreenSaver -> X11 xdg-screensaver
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

    // Priority 3: Legacy D-Bus ScreenSaver chain (unsandboxed sessions only)
    if (!m_env.isSandboxed && !m_env.isFlatpak && m_env.hasSessionDbus) {
        tryNextDbusTarget(0);
        return;
    }

    // Priority 4: X11 xdg-screensaver fallback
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

    if (!m_env.isSandboxed && !m_env.isFlatpak && m_env.hasSessionDbus) {
        tryNextDbusTarget(0);
    } else {
        startXdgScreensaverFallback();
    }
}

void IdleInhibitCoordinator::tryNextDbusTarget(int targetIndex) {
    if (!m_wantInhibit || isActive()) {
        m_dbusInFlight = false;
        return;
    }
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected() || targetIndex < 0 || targetIndex >= m_dbusChain.size()) {
        m_dbusInFlight = false;
        startXdgScreensaverFallback();
        return;
    }

    m_dbusInFlight = true;
    const DbusInhibitTarget &target = m_dbusChain.at(targetIndex);
    QDBusMessage call = QDBusMessage::createMethodCall(
        target.service, target.path, target.interface, target.inhibitMethod);
    if (target.gnomeSignature) {
        const uint32_t xid = m_window ? static_cast<uint32_t>(m_window->winId()) : 0u;
        call << QStringLiteral("io.lumacinema.LumaCinema")
             << xid
             << m_reason
             << static_cast<uint32_t>(8u);
    } else {
        call << QStringLiteral("LumaCinema") << m_reason;
    }

    QDBusPendingCall pending = bus.asyncCall(call, 1500);
    auto *watcher = new QDBusPendingCallWatcher(pending, this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, targetIndex](QDBusPendingCallWatcher *w) {
        QDBusPendingReply<uint32_t> reply = *w;
        w->deleteLater();

        if (reply.isValid()) {
            const uint32_t cookie = reply.value();
            m_dbusInFlight = false;
            if (m_wantInhibit && cookie != 0 && activeBackendCount() == 0) {
                m_dbusCookie = cookie;
                m_activeDbusTarget = targetIndex;
                m_loggedFailure = false;
                updateActiveBackend(QStringLiteral("dbus:") + m_dbusChain.at(targetIndex).name);
            } else if (cookie != 0) {
                sendDbusUninhibit(targetIndex, cookie, false);
            } else {
                tryNextDbusTarget(targetIndex + 1);
            }
            return;
        }
        tryNextDbusTarget(targetIndex + 1);
    });
}

void IdleInhibitCoordinator::sendDbusUninhibit(int targetIndex, uint32_t cookie, bool blocking) {
    if (cookie == 0 || targetIndex < 0 || targetIndex >= m_dbusChain.size()) return;
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return;
    const DbusInhibitTarget &target = m_dbusChain.at(targetIndex);
    QDBusMessage call = QDBusMessage::createMethodCall(
        target.service, target.path, target.interface, target.uninhibitMethod);
    call << cookie;
    if (blocking) {
        bus.call(call, QDBus::Block, 250);
    } else {
        bus.asyncCall(call);
    }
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
    m_dbusInFlight = false;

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
    if (m_dbusCookie != 0 && m_activeDbusTarget >= 0) {
        const uint32_t cookie = m_dbusCookie;
        const int idx = m_activeDbusTarget;
        m_dbusCookie = 0;
        m_activeDbusTarget = -1;
        sendDbusUninhibit(idx, cookie, blocking);
    }
    stopXdgScreensaverFallback();
    updateActiveBackend(QStringLiteral("none"));
}

} // namespace luma
