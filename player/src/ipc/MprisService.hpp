#pragma once

#include <QDBusAbstractAdaptor>
#include <QDBusObjectPath>
#include <QObject>
#include <QPointer>
#include <QQuickWindow>
#include <QString>
#include <QTimer>
#include <QVariantMap>
#include <QVector>

namespace luma {

class MpvPlayerController;

class MprisService : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString screenInhibitState READ screenInhibitState NOTIFY screenInhibitStateChanged)

public:
    struct InhibitTarget {
        QString name;
        QString service;
        QString path;
        QString interface;
        QString inhibitMethod;
        QString uninhibitMethod;
        bool gnomeSignature = false;
    };

    explicit MprisService(MpvPlayerController *player, QObject *parent = nullptr);
    ~MprisService() override;

    static QVector<InhibitTarget> buildInhibitChain(const QString &xdgCurrentDesktop);

    QString screenInhibitState() const { return m_inhibitState; }
    uint32_t activeInhibitCookie() const { return m_inhibitCookie; }
    QString registeredServiceName() const { return m_serviceName; }

    void setWindow(QQuickWindow *window);
    void raiseWindow();
    void openUriInPlayer(const QString &uri);
    void quitApplication();

signals:
    void screenInhibitStateChanged();

private slots:
    void onPlaybackChanged();
    void onMediaChanged();
    void onAudioChanged();
    void onXdgScreensaverTick();

private:
    void updateScreenSaverInhibit(bool playing);
    void tryNextInhibitTarget(int targetIndex);
    void sendUnInhibit(int targetIndex, uint32_t cookie, bool blocking = false);
    void startXdgScreensaverFallback();
    void stopXdgScreensaverFallback();
    void setInhibitState(const QString &state);
    void emitPropertiesChanged(const QString &iface, const QVariantMap &changed);

    MpvPlayerController *m_player = nullptr;
    QPointer<QQuickWindow> m_window;
    QVector<InhibitTarget> m_inhibitChain;
    int m_activeInhibitTarget = -1;
    uint32_t m_inhibitCookie = 0;
    bool m_inhibitInFlight = false;
    bool m_wantInhibit = false;
    bool m_registered = false;
    QString m_serviceName;
    bool m_loggedAllTargetsFailed = false;
    QString m_inhibitState = QStringLiteral("idle");
    QTimer m_xdgResetTimer;
};

} // namespace luma
