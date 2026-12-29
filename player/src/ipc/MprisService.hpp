#pragma once

#include "platform/IdleInhibitCoordinator.hpp"
#include "platform/Mpris2Adapter.hpp"

#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QQuickWindow>
#include <QString>
#include <QVector>
#include <cstdint>

namespace luma {

class MpvPlayerController;
class PortalAdapter;

// Thin facade bridging MpvPlayerController to the decoupled pure Mpris2Adapter and
// single-owner IdleInhibitCoordinator (eliminates legacy Wayland+D-Bus double inhibition,
// enforcing ADR-001 `noDoubleInhibit`!).
class MprisService : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString screenInhibitState READ screenInhibitState NOTIFY screenInhibitStateChanged)

public:
    using InhibitTarget = IdleInhibitCoordinator::DbusInhibitTarget;

    explicit MprisService(MpvPlayerController *player, QObject *parent = nullptr);
    ~MprisService() override;

    // Preserved static compatibility helper forwarding to IdleInhibitCoordinator
    static QVector<InhibitTarget> buildInhibitChain(const QString &xdgCurrentDesktop) {
        return IdleInhibitCoordinator::buildDbusInhibitChain(xdgCurrentDesktop);
    }

    // Wire the application-wide single-owner IdleInhibitCoordinator (Wave 2B in main.cpp).
    void setIdleInhibitCoordinator(IdleInhibitCoordinator *coordinator);
    IdleInhibitCoordinator *idleInhibitCoordinator() const { return m_idleCoordinator; }

    Mpris2Adapter *adapter() { return &m_adapter; }
    const Mpris2Adapter *adapter() const { return &m_adapter; }

    QString screenInhibitState() const { return m_inhibitState; }
    uint32_t activeInhibitCookie() const { return 0; }
    QString registeredServiceName() const { return m_adapter.registeredServiceName(); }
    bool isRegistered() const { return m_adapter.isRegistered(); }

    QJsonObject toDesktopJson(const PortalAdapter *portal = nullptr, int landlockAbi = -1) const {
        return m_adapter.toDesktopJson(m_idleCoordinator, portal, landlockAbi);
    }

    void setWindow(QQuickWindow *window);
    void raiseWindow();
    void openUriInPlayer(const QString &uri);
    void quitApplication();

signals:
    void screenInhibitStateChanged();

private slots:
    void syncMprisState();
    void onSeekPendingChanged();

private:
    MprisPlaybackState snapshotPlayerState() const;
    void setInhibitState(const QString &state);

    MpvPlayerController *m_player = nullptr;
    QPointer<QQuickWindow> m_window;
    QPointer<IdleInhibitCoordinator> m_idleCoordinator;
    Mpris2Adapter m_adapter;
    bool m_wasSeekPending = false;
    QString m_inhibitState = QStringLiteral("idle");
};

} // namespace luma
