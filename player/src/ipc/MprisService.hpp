#pragma once

#include <QDBusAbstractAdaptor>
#include <QDBusObjectPath>
#include <QObject>
#include <QPointer>
#include <QQuickWindow>
#include <QVariantMap>

namespace luma {

class MpvPlayerController;

class MprisService : public QObject {
    Q_OBJECT

public:
    explicit MprisService(MpvPlayerController *player, QObject *parent = nullptr);
    ~MprisService() override;

    void setWindow(QQuickWindow *window);
    void raiseWindow();
    void openUriInPlayer(const QString &uri);
    void quitApplication();

private slots:
    void onPlaybackChanged();
    void onMediaChanged();
    void onAudioChanged();

private:
    void updateScreenSaverInhibit(bool playing);
    void sendUnInhibit(uint32_t cookie);
    void emitPropertiesChanged(const QString &iface, const QVariantMap &changed);

    MpvPlayerController *m_player = nullptr;
    QPointer<QQuickWindow> m_window;
    uint32_t m_inhibitCookie = 0;
    bool m_inhibitInFlight = false;
    bool m_wantInhibit = false;
    bool m_registered = false;
};

} // namespace luma
