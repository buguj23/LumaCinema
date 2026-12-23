#include "ipc/MprisService.hpp"
#include "backend/MpvPlayerController.hpp"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QUrl>

namespace luma {

class MprisRootAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2")
    Q_PROPERTY(bool CanQuit READ canQuit CONSTANT)
    Q_PROPERTY(bool CanRaise READ canRaise CONSTANT)
    Q_PROPERTY(bool HasTrackList READ hasTrackList CONSTANT)
    Q_PROPERTY(QString Identity READ identity CONSTANT)
    Q_PROPERTY(QString DesktopEntry READ desktopEntry CONSTANT)
    Q_PROPERTY(QStringList SupportedUriSchemes READ supportedUriSchemes CONSTANT)
    Q_PROPERTY(QStringList SupportedMimeTypes READ supportedMimeTypes CONSTANT)

public:
    explicit MprisRootAdaptor(MprisService *svc) : QDBusAbstractAdaptor(svc), m_svc(svc) {}
    bool canQuit() const { return true; }
    bool canRaise() const { return true; }
    bool hasTrackList() const { return false; }
    QString identity() const { return QStringLiteral("LumaCinema"); }
    QString desktopEntry() const { return QStringLiteral("lumacinema"); }
    QStringList supportedUriSchemes() const {
        return {QStringLiteral("file"), QStringLiteral("http"), QStringLiteral("https"),
                QStringLiteral("smb"), QStringLiteral("dav"), QStringLiteral("davs")};
    }
    QStringList supportedMimeTypes() const {
        return {QStringLiteral("video/x-matroska"), QStringLiteral("video/mp4"),
                QStringLiteral("video/webm"), QStringLiteral("audio/flac")};
    }

public slots:
    void Raise() { if (m_svc) m_svc->raiseWindow(); }
    void Quit() { if (m_svc) m_svc->quitApplication(); }

private:
    MprisService *m_svc = nullptr;
};

class MprisPlayerAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2.Player")
    Q_PROPERTY(QString PlaybackStatus READ playbackStatus)
    Q_PROPERTY(double Rate READ rate WRITE setRate)
    Q_PROPERTY(QVariantMap Metadata READ metadata)
    Q_PROPERTY(double Volume READ volume WRITE setVolume)
    Q_PROPERTY(qlonglong Position READ position)
    Q_PROPERTY(bool CanGoNext READ canControl CONSTANT)
    Q_PROPERTY(bool CanGoPrevious READ canControl CONSTANT)
    Q_PROPERTY(bool CanPlay READ canControl CONSTANT)
    Q_PROPERTY(bool CanPause READ canControl CONSTANT)
    Q_PROPERTY(bool CanSeek READ canControl CONSTANT)
    Q_PROPERTY(bool CanControl READ canControl CONSTANT)

public:
    explicit MprisPlayerAdaptor(MpvPlayerController *player, QObject *parent)
        : QDBusAbstractAdaptor(parent), m_player(player) {}

    QString playbackStatus() const {
        if (!m_player || !m_player->hasMedia()) return QStringLiteral("Stopped");
        return m_player->paused() ? QStringLiteral("Paused") : QStringLiteral("Playing");
    }

    double rate() const { return m_player ? m_player->speed() : 1.0; }
    void setRate(double r) { if (m_player) m_player->setSpeed(r); }

    QVariantMap metadata() const {
        QVariantMap meta;
        if (!m_player || !m_player->hasMedia()) return meta;
        meta[QStringLiteral("mpris:trackid")] = QVariant::fromValue(QDBusObjectPath(QStringLiteral("/org/lumacinema/track/1")));
        meta[QStringLiteral("mpris:length")] = static_cast<qlonglong>(m_player->duration() * 1e6);
        meta[QStringLiteral("xesam:title")] = m_player->mediaTitle();
        const QString p = m_player->currentPath();
        const QString uri = p.contains(QStringLiteral("://")) ? p : QUrl::fromLocalFile(p).toString();
        meta[QStringLiteral("xesam:url")] = uri;
        return meta;
    }

    double volume() const { return m_player ? (m_player->volume() / 100.0) : 1.0; }
    void setVolume(double v) { if (m_player) m_player->setVolume(v * 100.0); }

    qlonglong position() const { return m_player ? static_cast<qlonglong>(m_player->position() * 1e6) : 0; }
    bool canControl() const { return true; }

public slots:
    void Next() { if (m_player) m_player->nextChapter(); }
    void Previous() { if (m_player) m_player->prevChapter(); }
    void Pause() { if (m_player) m_player->setPaused(true); }
    void PlayPause() { if (m_player) m_player->togglePause(); }
    void Stop() { if (m_player) m_player->stop(); }
    void Play() { if (m_player) m_player->setPaused(false); }
    void Seek(qlonglong offsetUs) { if (m_player) m_player->seekRelative(static_cast<double>(offsetUs) / 1e6); }
    void SetPosition(const QDBusObjectPath &, qlonglong posUs) {
        if (m_player) m_player->seekAbsolute(static_cast<double>(posUs) / 1e6);
    }
    void OpenUri(const QString &uri) { if (m_player) m_player->loadMedia(uri); }

private:
    MpvPlayerController *m_player = nullptr;
};

MprisService::MprisService(MpvPlayerController *player, QObject *parent)
    : QObject(parent), m_player(player) {
    new MprisRootAdaptor(this);
    new MprisPlayerAdaptor(player, this);

    auto bus = QDBusConnection::sessionBus();
    if (bus.isConnected()) {
        if (bus.registerService(QStringLiteral("org.mpris.MediaPlayer2.lumacinema"))) {
            m_registered = bus.registerObject(QStringLiteral("/org/mpris/MediaPlayer2"), this);
        }
    }

    if (m_player) {
        connect(m_player, &MpvPlayerController::playbackStateChanged, this, &MprisService::onPlaybackChanged);
        connect(m_player, &MpvPlayerController::mediaStateChanged, this, &MprisService::onMediaChanged);
        connect(m_player, &MpvPlayerController::audioStateChanged, this, &MprisService::onAudioChanged);
    }
}

MprisService::~MprisService() {
    updateScreenSaverInhibit(false);
    if (m_registered) {
        auto bus = QDBusConnection::sessionBus();
        bus.unregisterObject(QStringLiteral("/org/mpris/MediaPlayer2"));
        bus.unregisterService(QStringLiteral("org.mpris.MediaPlayer2.lumacinema"));
    }
}

void MprisService::setWindow(QQuickWindow *window) {
    m_window = window;
}

void MprisService::raiseWindow() {
    if (m_window) {
        m_window->show();
        m_window->raise();
        m_window->requestActivate();
    }
}

void MprisService::quitApplication() {
    QCoreApplication::quit();
}

void MprisService::onPlaybackChanged() {
    const bool playing = m_player && m_player->hasMedia() && !m_player->paused();
    updateScreenSaverInhibit(playing);

    QVariantMap changed;
    changed[QStringLiteral("PlaybackStatus")] =
        (!m_player || !m_player->hasMedia()) ? QStringLiteral("Stopped")
                                             : (m_player->paused() ? QStringLiteral("Paused") : QStringLiteral("Playing"));
    if (m_player) {
        changed[QStringLiteral("Rate")] = m_player->speed();
    }
    emitPropertiesChanged(QStringLiteral("org.mpris.MediaPlayer2.Player"), changed);
}

void MprisService::onMediaChanged() {
    QVariantMap changed;
    if (m_player && m_player->hasMedia()) {
        QVariantMap meta;
        meta[QStringLiteral("mpris:trackid")] = QVariant::fromValue(QDBusObjectPath(QStringLiteral("/org/lumacinema/track/1")));
        meta[QStringLiteral("mpris:length")] = static_cast<qlonglong>(m_player->duration() * 1e6);
        meta[QStringLiteral("xesam:title")] = m_player->mediaTitle();
        const QString p = m_player->currentPath();
        meta[QStringLiteral("xesam:url")] = p.contains(QStringLiteral("://")) ? p : QUrl::fromLocalFile(p).toString();
        changed[QStringLiteral("Metadata")] = meta;
    } else {
        changed[QStringLiteral("Metadata")] = QVariantMap{};
    }
    emitPropertiesChanged(QStringLiteral("org.mpris.MediaPlayer2.Player"), changed);
    onPlaybackChanged();
}

void MprisService::onAudioChanged() {
    if (!m_player) return;
    QVariantMap changed;
    changed[QStringLiteral("Volume")] = m_player->volume() / 100.0;
    emitPropertiesChanged(QStringLiteral("org.mpris.MediaPlayer2.Player"), changed);
}

void MprisService::updateScreenSaverInhibit(bool playing) {
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return;

    // 100% async non-blocking D-Bus calls (ZERO GUI thread stall!)
    if (playing && m_inhibitCookie == 0) {
        QDBusMessage call = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("/ScreenSaver"),
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("Inhibit"));
        call << QStringLiteral("LumaCinema") << QStringLiteral("Playing video");
        QDBusPendingCall pending = bus.asyncCall(call);
        auto *watcher = new QDBusPendingCallWatcher(pending, this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
            QDBusPendingReply<uint32_t> reply = *w;
            if (reply.isValid()) {
                m_inhibitCookie = reply.value();
            }
            w->deleteLater();
        });
    } else if (!playing && m_inhibitCookie != 0) {
        QDBusMessage call = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("/ScreenSaver"),
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("UnInhibit"));
        call << m_inhibitCookie;
        bus.asyncCall(call);
        m_inhibitCookie = 0;
    }
}

void MprisService::emitPropertiesChanged(const QString &iface, const QVariantMap &changed) {
    if (!m_registered) return;
    QDBusMessage sig = QDBusMessage::createSignal(
        QStringLiteral("/org/mpris/MediaPlayer2"),
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("PropertiesChanged"));
    sig << iface << changed << QStringList{};
    QDBusConnection::sessionBus().send(sig);
}

} // namespace luma

#include "MprisService.moc"
