#include "ipc/MprisService.hpp"
#include "backend/MpvPlayerController.hpp"
#include "core/UrlSanitizer.hpp"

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
    QString desktopEntry() const { return QStringLiteral("io.lumacinema.LumaCinema"); }
    QStringList supportedUriSchemes() const {
        return {QStringLiteral("file"), QStringLiteral("http"), QStringLiteral("https"),
                QStringLiteral("dav"), QStringLiteral("davs")};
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
    Q_PROPERTY(bool CanGoNext READ canGoNext)
    Q_PROPERTY(bool CanGoPrevious READ canGoPrevious)
    Q_PROPERTY(bool CanPlay READ canPlay)
    Q_PROPERTY(bool CanPause READ canPause)
    Q_PROPERTY(bool CanSeek READ canSeek)
    Q_PROPERTY(bool CanControl READ canControl CONSTANT)

public:
    explicit MprisPlayerAdaptor(MpvPlayerController *player, MprisService *svc)
        : QDBusAbstractAdaptor(svc), m_player(player), m_svc(svc) {}

    QString playbackStatus() const {
        if (!m_player || !m_player->hasMedia()) return QStringLiteral("Stopped");
        return m_player->paused() ? QStringLiteral("Paused") : QStringLiteral("Playing");
    }

    double rate() const { return m_player ? m_player->speed() : 1.0; }
    void setRate(double r) { if (m_player) m_player->setSpeed(r); }

    QVariantMap metadata() const {
        QVariantMap meta;
        if (!m_player || !m_player->hasMedia()) return meta;
        const QString p = UrlSanitizer::redact(m_player->currentPath());
        const uint h = qHash(p);
        meta[QStringLiteral("mpris:trackid")] = QVariant::fromValue(
            QDBusObjectPath(QStringLiteral("/org/lumacinema/track/%1").arg(h)));
        meta[QStringLiteral("mpris:length")] = static_cast<qlonglong>(m_player->duration() * 1e6);
        meta[QStringLiteral("xesam:title")] = m_player->mediaTitle();
        const QString uri = p.contains(QStringLiteral("://")) ? p : QUrl::fromLocalFile(p).toString();
        meta[QStringLiteral("xesam:url")] = uri;

        const QVariantMap info = m_player->mediaInfo();
        const QString artist = info.value(QStringLiteral("audioArtist")).toString().trimmed();
        if (!artist.isEmpty()) {
            meta[QStringLiteral("xesam:artist")] = QStringList{artist};
        }
        const QString album = info.value(QStringLiteral("audioAlbum")).toString().trimmed();
        if (!album.isEmpty()) {
            meta[QStringLiteral("xesam:album")] = album;
        }
        const QString art = info.value(QStringLiteral("artUrl")).toString().trimmed();
        if (!art.isEmpty()) {
            meta[QStringLiteral("mpris:artUrl")] = art;
        }
        return meta;
    }

    double volume() const { return m_player ? (m_player->volume() / 100.0) : 1.0; }
    void setVolume(double v) { if (m_player) m_player->setVolume(v * 100.0); }

    qlonglong position() const { return m_player ? static_cast<qlonglong>(m_player->position() * 1e6) : 0; }
    bool canGoNext() const {
        return m_player && (m_player->hasNextInQueue() || m_player->chapters().size() > 1);
    }
    bool canGoPrevious() const {
        return m_player && ((m_player->queueCount() > 1 && m_player->queueIndex() > 0) || m_player->chapters().size() > 1);
    }
    bool canPlay() const { return m_player && m_player->hasMedia(); }
    bool canPause() const { return m_player && m_player->hasMedia(); }
    bool canSeek() const { return m_player && m_player->hasMedia() && !m_player->isLiveStream() && m_player->duration() > 1.0; }
    bool canControl() const { return true; }

public slots:
    void Next() {
        if (!m_player) return;
        if (m_player->hasNextInQueue()) m_player->playNextInQueue();
        else m_player->nextChapter();
    }
    void Previous() {
        if (!m_player) return;
        if (m_player->queueCount() > 1 && m_player->queueIndex() > 0) m_player->playPrevInQueue();
        else m_player->prevChapter();
    }
    void Pause() { if (m_player) m_player->setPaused(true); }
    void PlayPause() { if (m_player) m_player->togglePause(); }
    void Stop() { if (m_player) m_player->stop(); }
    void Play() { if (m_player) m_player->setPaused(false); }
    void Seek(qlonglong offsetUs) { if (m_player) m_player->seekRelative(static_cast<double>(offsetUs) / 1e6); }
    void SetPosition(const QDBusObjectPath &, qlonglong posUs) {
        if (m_player) m_player->seekAbsolute(static_cast<double>(posUs) / 1e6);
    }
    void OpenUri(const QString &uri) {
        if (!m_player || uri.trimmed().isEmpty()) return;
        if (m_svc) m_svc->openUriInPlayer(uri);
    }

private:
    MpvPlayerController *m_player = nullptr;
    MprisService *m_svc = nullptr;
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
        connect(m_player, &MpvPlayerController::mediaInfoChanged, this, &MprisService::onMediaChanged);
        connect(m_player, &MpvPlayerController::queueChanged, this, &MprisService::onPlaybackChanged);
        connect(m_player, &MpvPlayerController::tracksChanged, this, &MprisService::onPlaybackChanged);
        connect(m_player, &MpvPlayerController::audioStateChanged, this, &MprisService::onAudioChanged);
    }
}

MprisService::~MprisService() {
    m_wantInhibit = false;
    if (m_inhibitCookie != 0) {
        sendUnInhibit(m_inhibitCookie);
        m_inhibitCookie = 0;
    }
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

void MprisService::openUriInPlayer(const QString &uri) {
    if (m_window) {
        m_window->setProperty("currentRoute", QStringLiteral("player"));
        raiseWindow();
    }
    if (m_player) {
        m_player->loadMedia(uri);
    }
}

void MprisService::quitApplication() {
    QCoreApplication::quit();
}

void MprisService::onPlaybackChanged() {
    // Only inhibit screen saver during VIDEO playback (let the display sleep when listening to pure audio!)
    const bool playingVideo = m_player && m_player->hasMedia() && !m_player->paused() && !m_player->isAudioOnly();
    updateScreenSaverInhibit(playingVideo);

    QVariantMap changed;
    changed[QStringLiteral("PlaybackStatus")] =
        (!m_player || !m_player->hasMedia()) ? QStringLiteral("Stopped")
                                             : (m_player->paused() ? QStringLiteral("Paused") : QStringLiteral("Playing"));
    if (m_player) {
        changed[QStringLiteral("Rate")] = m_player->speed();
        changed[QStringLiteral("CanGoNext")] = m_player->hasNextInQueue() || m_player->chapters().size() > 1;
        changed[QStringLiteral("CanGoPrevious")] = (m_player->queueCount() > 1 && m_player->queueIndex() > 0) || m_player->chapters().size() > 1;
        changed[QStringLiteral("CanPlay")] = m_player->hasMedia();
        changed[QStringLiteral("CanPause")] = m_player->hasMedia();
        changed[QStringLiteral("CanSeek")] = m_player->hasMedia() && !m_player->isLiveStream() && m_player->duration() > 1.0;
    }
    emitPropertiesChanged(QStringLiteral("org.mpris.MediaPlayer2.Player"), changed);
}

void MprisService::onMediaChanged() {
    QVariantMap changed;
    if (m_player && m_player->hasMedia()) {
        QVariantMap meta;
        const QString p = UrlSanitizer::redact(m_player->currentPath());
        meta[QStringLiteral("mpris:trackid")] = QVariant::fromValue(
            QDBusObjectPath(QStringLiteral("/org/lumacinema/track/%1").arg(qHash(p))));
        meta[QStringLiteral("mpris:length")] = static_cast<qlonglong>(m_player->duration() * 1e6);
        meta[QStringLiteral("xesam:title")] = m_player->mediaTitle();
        meta[QStringLiteral("xesam:url")] = p.contains(QStringLiteral("://")) ? p : QUrl::fromLocalFile(p).toString();
        const QVariantMap info = m_player->mediaInfo();
        const QString artist = info.value(QStringLiteral("audioArtist")).toString().trimmed();
        if (!artist.isEmpty()) meta[QStringLiteral("xesam:artist")] = QStringList{artist};
        const QString album = info.value(QStringLiteral("audioAlbum")).toString().trimmed();
        if (!album.isEmpty()) meta[QStringLiteral("xesam:album")] = album;
        const QString art = info.value(QStringLiteral("artUrl")).toString().trimmed();
        if (!art.isEmpty()) meta[QStringLiteral("mpris:artUrl")] = art;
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

void MprisService::sendUnInhibit(uint32_t cookie) {
    if (cookie == 0) return;
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return;
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("/ScreenSaver"),
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("UnInhibit"));
    call << cookie;
    bus.asyncCall(call);
}

void MprisService::updateScreenSaverInhibit(bool playing) {
    m_wantInhibit = playing;
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return;

    // Proper in-flight state machine: NEVER issues duplicate concurrent Inhibit calls
    // and immediately UnInhibits if paused before the async reply arrives!
    if (playing) {
        if (m_inhibitCookie != 0 || m_inhibitInFlight) {
            return;
        }
        m_inhibitInFlight = true;
        QDBusMessage call = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("/ScreenSaver"),
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("Inhibit"));
        call << QStringLiteral("LumaCinema") << QStringLiteral("Playing video");
        QDBusPendingCall pending = bus.asyncCall(call);
        auto *watcher = new QDBusPendingCallWatcher(pending, this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
            m_inhibitInFlight = false;
            QDBusPendingReply<uint32_t> reply = *w;
            if (reply.isValid()) {
                const uint32_t cookie = reply.value();
                if (m_wantInhibit) {
                    m_inhibitCookie = cookie;
                } else {
                    // User already paused/stopped while Inhibit was in-flight -> release immediately!
                    sendUnInhibit(cookie);
                }
            }
            w->deleteLater();
        });
    } else if (m_inhibitCookie != 0) {
        const uint32_t cookie = m_inhibitCookie;
        m_inhibitCookie = 0;
        sendUnInhibit(cookie);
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
