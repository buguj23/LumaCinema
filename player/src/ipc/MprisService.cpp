#include "ipc/MprisService.hpp"
#include "backend/MpvPlayerController.hpp"
#include "core/UrlSanitizer.hpp"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDebug>
#include <QGuiApplication>
#include <QProcess>
#include <QStandardPaths>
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

QVector<MprisService::InhibitTarget> MprisService::buildInhibitChain(const QString &xdgCurrentDesktop) {
    const InhibitTarget freedesktop{
        QStringLiteral("freedesktop"),
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("/org/freedesktop/ScreenSaver"),
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("Inhibit"),
        QStringLiteral("UnInhibit"),
        false,
    };
    const InhibitTarget kdeLegacy{
        QStringLiteral("kde-legacy"),
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("/ScreenSaver"),
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("Inhibit"),
        QStringLiteral("UnInhibit"),
        false,
    };
    const InhibitTarget xfce{
        QStringLiteral("xfce"),
        QStringLiteral("org.xfce.ScreenSaver"),
        QStringLiteral("/org/xfce/ScreenSaver"),
        QStringLiteral("org.xfce.ScreenSaver"),
        QStringLiteral("Inhibit"),
        QStringLiteral("UnInhibit"),
        false,
    };
    const InhibitTarget gnome{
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
    // Canonical freedesktop v0.1 path FIRST (works on KDE Plasma, GNOME, MATE, Cinnamon, Sway/Hyprland/Niri proxies),
    // followed by legacy KDE <4.11.8 path, XFCE native, and GNOME SessionManager.
    return {freedesktop, kdeLegacy, xfce, gnome};
}

MprisService::MprisService(MpvPlayerController *player, QObject *parent)
    : QObject(parent)
    , m_player(player)
    , m_inhibitChain(buildInhibitChain(qEnvironmentVariable("XDG_CURRENT_DESKTOP"))) {
    new MprisRootAdaptor(this);
    new MprisPlayerAdaptor(player, this);

    m_xdgResetTimer.setInterval(45000);
    m_xdgResetTimer.setSingleShot(false);
    connect(&m_xdgResetTimer, &QTimer::timeout, this, &MprisService::onXdgScreensaverTick);

    auto bus = QDBusConnection::sessionBus();
    if (bus.isConnected()) {
        // LNX-17: ALWAYS register the /org/mpris/MediaPlayer2 object FIRST regardless of well-known
        // name contention, then claim org.mpris.MediaPlayer2.lumacinema (primary) or
        // org.mpris.MediaPlayer2.lumacinema.instance<pid> (MPRIS v2 multi-instance spec) so
        // --new-instance windows stay controllable even after the primary window exits!
        m_registered = bus.registerObject(QStringLiteral("/org/mpris/MediaPlayer2"), this);
        if (m_registered) {
            const QString primaryName = QStringLiteral("org.mpris.MediaPlayer2.lumacinema");
            if (bus.registerService(primaryName)) {
                m_serviceName = primaryName;
            } else {
                const QString instName = QStringLiteral("org.mpris.MediaPlayer2.lumacinema.instance%1")
                                             .arg(QCoreApplication::applicationPid());
                if (bus.registerService(instName)) {
                    m_serviceName = instName;
                } else {
                    qWarning() << "[LumaCinema][MPRIS] Failed to claim D-Bus service name:"
                               << primaryName << "or" << instName;
                }
            }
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
    stopXdgScreensaverFallback();
    if (m_inhibitCookie != 0 && m_activeInhibitTarget >= 0) {
        sendUnInhibit(m_activeInhibitTarget, m_inhibitCookie, true);
        m_inhibitCookie = 0;
        m_activeInhibitTarget = -1;
    }
    if (m_registered) {
        auto bus = QDBusConnection::sessionBus();
        bus.unregisterObject(QStringLiteral("/org/mpris/MediaPlayer2"));
        if (!m_serviceName.isEmpty()) {
            bus.unregisterService(m_serviceName);
        }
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

void MprisService::setInhibitState(const QString &state) {
    if (m_inhibitState != state) {
        m_inhibitState = state;
        emit screenInhibitStateChanged();
    }
}

void MprisService::sendUnInhibit(int targetIndex, uint32_t cookie, bool blocking) {
    if (cookie == 0 || targetIndex < 0 || targetIndex >= m_inhibitChain.size()) return;
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return;
    const InhibitTarget &target = m_inhibitChain.at(targetIndex);
    QDBusMessage call = QDBusMessage::createMethodCall(
        target.service, target.path, target.interface, target.uninhibitMethod);
    call << cookie;
    if (blocking) {
        bus.call(call, QDBus::Block, 300);
    } else {
        bus.asyncCall(call);
    }
}

void MprisService::onXdgScreensaverTick() {
    if (!m_wantInhibit) {
        stopXdgScreensaverFallback();
        return;
    }
    const QString exe = QStandardPaths::findExecutable(QStringLiteral("xdg-screensaver"));
    if (exe.isEmpty()) {
        stopXdgScreensaverFallback();
        setInhibitState(QStringLiteral("unavailable"));
        return;
    }
    QProcess::startDetached(exe, {QStringLiteral("reset")});
}

void MprisService::startXdgScreensaverFallback() {
    const QString platform = QGuiApplication::platformName();
    const bool isX11 = platform == QStringLiteral("xcb")
        || (!qEnvironmentVariableIsEmpty("DISPLAY") && qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY"));
    if (!isX11) {
        setInhibitState(QStringLiteral("unavailable"));
        return;
    }
    const QString exe = QStandardPaths::findExecutable(QStringLiteral("xdg-screensaver"));
    if (exe.isEmpty()) {
        setInhibitState(QStringLiteral("unavailable"));
        return;
    }
    if (!m_xdgResetTimer.isActive()) {
        QProcess::startDetached(exe, {QStringLiteral("reset")});
        m_xdgResetTimer.start();
    }
    setInhibitState(QStringLiteral("inhibited:xdg-screensaver"));
}

void MprisService::stopXdgScreensaverFallback() {
    if (m_xdgResetTimer.isActive()) {
        m_xdgResetTimer.stop();
    }
}

void MprisService::tryNextInhibitTarget(int targetIndex) {
    if (!m_wantInhibit) {
        m_inhibitInFlight = false;
        setInhibitState(QStringLiteral("idle"));
        return;
    }
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected() || targetIndex < 0 || targetIndex >= m_inhibitChain.size()) {
        m_inhibitInFlight = false;
        if (!m_loggedAllTargetsFailed) {
            m_loggedAllTargetsFailed = true;
            qWarning() << "[LumaCinema][IdleInhibit] All D-Bus ScreenSaver inhibit targets failed;"
                       << "trying X11 xdg-screensaver fallback (Wayland relies on zwp_idle_inhibit_manager_v1).";
        }
        startXdgScreensaverFallback();
        return;
    }

    m_inhibitInFlight = true;
    const InhibitTarget &target = m_inhibitChain.at(targetIndex);
    QDBusMessage call = QDBusMessage::createMethodCall(
        target.service, target.path, target.interface, target.inhibitMethod);
    if (target.gnomeSignature) {
        // org.gnome.SessionManager.Inhibit(app_id, toplevel_xid, reason, flags=8 [GSM_INHIBITOR_FLAG_IDLE])
        const uint32_t xid = m_window ? static_cast<uint32_t>(m_window->winId()) : 0u;
        call << QStringLiteral("io.lumacinema.LumaCinema")
             << xid
             << QStringLiteral("Playing video")
             << static_cast<uint32_t>(8u);
    } else {
        call << QStringLiteral("LumaCinema") << QStringLiteral("Playing video");
    }

    QDBusPendingCall pending = bus.asyncCall(call);
    auto *watcher = new QDBusPendingCallWatcher(pending, this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, targetIndex](QDBusPendingCallWatcher *w) {
        QDBusPendingReply<uint32_t> reply = *w;
        w->deleteLater();

        if (reply.isValid()) {
            const uint32_t cookie = reply.value();
            m_inhibitInFlight = false;
            if (m_wantInhibit && cookie != 0) {
                m_inhibitCookie = cookie;
                m_activeInhibitTarget = targetIndex;
                m_loggedAllTargetsFailed = false;
                stopXdgScreensaverFallback();
                setInhibitState(QStringLiteral("inhibited:") + m_inhibitChain.at(targetIndex).name);
            } else if (cookie != 0) {
                // User already paused/stopped while Inhibit was in-flight -> release on the EXACT target that issued it!
                sendUnInhibit(targetIndex, cookie);
                setInhibitState(QStringLiteral("idle"));
            } else {
                tryNextInhibitTarget(targetIndex + 1);
            }
            return;
        }

        const QDBusError err = reply.error();
        if (!m_loggedAllTargetsFailed) {
            qWarning() << "[LumaCinema][IdleInhibit] D-Bus inhibit failed on"
                       << m_inhibitChain.at(targetIndex).name
                       << "(" << m_inhibitChain.at(targetIndex).service
                       << m_inhibitChain.at(targetIndex).path << "):"
                       << err.name() << err.message();
        }
        tryNextInhibitTarget(targetIndex + 1);
    });
}

void MprisService::updateScreenSaverInhibit(bool playing) {
    m_wantInhibit = playing;

    // Proper in-flight state machine: NEVER issues duplicate concurrent Inhibit calls,
    // walks the multi-DE D-Bus chain (standard freedesktop -> KDE legacy -> XFCE -> GNOME),
    // falls back to X11 xdg-screensaver reset timer if all D-Bus targets fail,
    // and immediately UnInhibits on the exact issuing target if paused before reply arrives.
    if (playing) {
        if (m_inhibitCookie != 0 || m_inhibitInFlight || m_xdgResetTimer.isActive()) {
            return;
        }
        auto bus = QDBusConnection::sessionBus();
        if (!bus.isConnected()) {
            startXdgScreensaverFallback();
            return;
        }
        tryNextInhibitTarget(0);
    } else {
        stopXdgScreensaverFallback();
        if (m_inhibitCookie != 0 && m_activeInhibitTarget >= 0) {
            const uint32_t cookie = m_inhibitCookie;
            const int targetIdx = m_activeInhibitTarget;
            m_inhibitCookie = 0;
            m_activeInhibitTarget = -1;
            sendUnInhibit(targetIdx, cookie);
        }
        setInhibitState(QStringLiteral("idle"));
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
