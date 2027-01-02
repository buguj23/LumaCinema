#include "platform/Mpris2Adapter.hpp"
#include "core/UrlSanitizer.hpp"
#include "platform/IdleInhibitCoordinator.hpp"
#include "platform/PortalAdapter.hpp"

#include <QCoreApplication>
#include <QDBusAbstractAdaptor>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDebug>
#include <QUrl>
#include <algorithm>
#include <cmath>

namespace luma {

class Mpris2Adapter::RootAdaptor : public QDBusAbstractAdaptor {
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
    explicit RootAdaptor(Mpris2Adapter *owner) : QDBusAbstractAdaptor(owner), m_owner(owner) {}

    bool canQuit() const { return true; }
    bool canRaise() const { return true; }
    bool hasTrackList() const { return false; }
    QString identity() const { return QStringLiteral("LumaCinema"); }
    QString desktopEntry() const { return QStringLiteral("io.github.buguj23.LumaCinema"); }
    QStringList supportedUriSchemes() const {
        return {QStringLiteral("file"), QStringLiteral("http"), QStringLiteral("https"),
                QStringLiteral("dav"), QStringLiteral("davs"), QStringLiteral("rtsp")};
    }
    QStringList supportedMimeTypes() const {
        return {QStringLiteral("video/x-matroska"), QStringLiteral("video/mp4"),
                QStringLiteral("video/webm"), QStringLiteral("audio/flac"),
                QStringLiteral("audio/mpeg"), QStringLiteral("audio/opus"),
                QStringLiteral("audio/x-dsf")};
    }

public slots:
    void Raise() { if (m_owner) emit m_owner->raiseRequested(); }
    void Quit() { if (m_owner) emit m_owner->quitRequested(); }

private:
    Mpris2Adapter *m_owner = nullptr;
};

class Mpris2Adapter::PlayerAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2.Player")
    Q_PROPERTY(QString PlaybackStatus READ playbackStatus)
    Q_PROPERTY(QString LoopStatus READ loopStatus WRITE setLoopStatus)
    Q_PROPERTY(double Rate READ rate WRITE setRate)
    Q_PROPERTY(bool Shuffle READ shuffle WRITE setShuffle)
    Q_PROPERTY(QVariantMap Metadata READ metadata)
    Q_PROPERTY(double Volume READ volume WRITE setVolume)
    Q_PROPERTY(qlonglong Position READ position)
    Q_PROPERTY(double MinimumRate READ minimumRate CONSTANT)
    Q_PROPERTY(double MaximumRate READ maximumRate CONSTANT)
    Q_PROPERTY(bool CanGoNext READ canGoNext)
    Q_PROPERTY(bool CanGoPrevious READ canGoPrevious)
    Q_PROPERTY(bool CanPlay READ canPlay)
    Q_PROPERTY(bool CanPause READ canPause)
    Q_PROPERTY(bool CanSeek READ canSeek)
    Q_PROPERTY(bool CanControl READ canControl CONSTANT)

public:
    explicit PlayerAdaptor(Mpris2Adapter *owner) : QDBusAbstractAdaptor(owner), m_owner(owner) {}

    QString playbackStatus() const {
        if (!m_owner || !m_owner->state().hasMedia) return QStringLiteral("Stopped");
        return m_owner->state().paused ? QStringLiteral("Paused") : QStringLiteral("Playing");
    }

    QString loopStatus() const {
        return m_owner ? m_owner->state().loopStatus : QStringLiteral("None");
    }
    void setLoopStatus(const QString &status) {
        if (m_owner) emit m_owner->loopStatusChangeRequested(Mpris2Adapter::normalizeLoopStatus(status));
    }

    double rate() const { return m_owner ? m_owner->state().rate : 1.0; }
    void setRate(double r) {
        if (m_owner) emit m_owner->rateChangeRequested(std::clamp(r, Mpris2Adapter::kMinRate, Mpris2Adapter::kMaxRate));
    }

    bool shuffle() const { return m_owner && m_owner->state().shuffle; }
    void setShuffle(bool s) {
        if (m_owner) emit m_owner->shuffleChangeRequested(s);
    }

    QVariantMap metadata() const {
        return m_owner ? Mpris2Adapter::buildMetadataMap(m_owner->state()) : QVariantMap{};
    }

    double volume() const { return m_owner ? m_owner->state().volume : 1.0; }
    void setVolume(double v) {
        if (m_owner) emit m_owner->volumeChangeRequested(std::clamp(v, 0.0, 1.5));
    }

    qlonglong position() const {
        return m_owner ? static_cast<qlonglong>(std::llround(std::max(0.0, m_owner->state().positionSec) * 1e6)) : 0;
    }

    double minimumRate() const { return Mpris2Adapter::kMinRate; }
    double maximumRate() const { return Mpris2Adapter::kMaxRate; }
    bool canGoNext() const { return m_owner && m_owner->state().canGoNext; }
    bool canGoPrevious() const { return m_owner && m_owner->state().canGoPrevious; }
    bool canPlay() const { return m_owner && m_owner->state().hasMedia; }
    bool canPause() const { return m_owner && m_owner->state().hasMedia; }
    bool canSeek() const {
        return m_owner && m_owner->state().hasMedia && !m_owner->state().isLiveStream && m_owner->state().durationSec > 1.0;
    }
    bool canControl() const { return true; }

public slots:
    void Next() { if (m_owner) emit m_owner->nextRequested(); }
    void Previous() { if (m_owner) emit m_owner->previousRequested(); }
    void Pause() { if (m_owner) emit m_owner->pauseRequested(); }
    void PlayPause() { if (m_owner) emit m_owner->playPauseRequested(); }
    void Stop() { if (m_owner) emit m_owner->stopRequested(); }
    void Play() { if (m_owner) emit m_owner->playRequested(); }
    void Seek(qlonglong offsetUs) {
        if (m_owner) emit m_owner->seekRelativeRequested(static_cast<double>(offsetUs) / 1e6);
    }
    void SetPosition(const QDBusObjectPath & /*trackId*/, qlonglong posUs) {
        if (m_owner) emit m_owner->setPositionRequested(std::max(0.0, static_cast<double>(posUs) / 1e6));
    }
    void OpenUri(const QString &uri) {
        if (m_owner && !uri.trimmed().isEmpty()) emit m_owner->openUriRequested(uri.trimmed());
    }

signals:
    void Seeked(qlonglong Position);

private:
    Mpris2Adapter *m_owner = nullptr;
};

QString Mpris2Adapter::normalizeLoopStatus(const QString &raw) {
    if (raw.compare(QStringLiteral("Track"), Qt::CaseInsensitive) == 0
        || raw.compare(QStringLiteral("one"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("Track");
    }
    if (raw.compare(QStringLiteral("Playlist"), Qt::CaseInsensitive) == 0
        || raw.compare(QStringLiteral("all"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("Playlist");
    }
    return QStringLiteral("None");
}

QVariantMap Mpris2Adapter::buildMetadataMap(const MprisPlaybackState &st) {
    QVariantMap meta;
    if (!st.hasMedia) {
        return meta;
    }
    const QString safePath = UrlSanitizer::redact(st.pathOrUri);
    const uint h = qHash(safePath);
    meta[QStringLiteral("mpris:trackid")] = QVariant::fromValue(
        QDBusObjectPath(QStringLiteral("/org/lumacinema/track/%1").arg(h)));
    meta[QStringLiteral("mpris:length")] = static_cast<qlonglong>(std::llround(std::max(0.0, st.durationSec) * 1e6));
    meta[QStringLiteral("xesam:title")] = st.title;
    const QString uri = safePath.contains(QStringLiteral("://"))
                            ? safePath
                            : QUrl::fromLocalFile(safePath).toString();
    meta[QStringLiteral("xesam:url")] = uri;

    if (!st.artist.trimmed().isEmpty()) {
        meta[QStringLiteral("xesam:artist")] = QStringList{st.artist.trimmed()};
    }
    if (!st.album.trimmed().isEmpty()) {
        meta[QStringLiteral("xesam:album")] = st.album.trimmed();
    }
    const QString cleanArt = UrlSanitizer::redact(st.artUrl.trimmed());
    if (!cleanArt.isEmpty()) {
        const QString artUri = cleanArt.contains(QStringLiteral("://"))
                                   ? cleanArt
                                   : QUrl::fromLocalFile(cleanArt).toString();
        meta[QStringLiteral("mpris:artUrl")] = artUri;
    }
    return meta;
}

Mpris2Adapter::Mpris2Adapter(QObject *parent)
    : QObject(parent) {
    m_rootAdaptor = new RootAdaptor(this);
    m_playerAdaptor = new PlayerAdaptor(this);
}

Mpris2Adapter::~Mpris2Adapter() {
    if (m_registered) {
        auto bus = activeBus();
        if (bus.isConnected()) {
            bus.unregisterObject(QStringLiteral("/org/mpris/MediaPlayer2"));
            if (!m_serviceName.isEmpty()) {
                bus.unregisterService(m_serviceName);
            }
        }
    }
}

void Mpris2Adapter::setDbusConnectionForTest(const QDBusConnection &bus) {
    m_testBus = bus;
}

QDBusConnection Mpris2Adapter::activeBus() const {
    if (m_testBus.has_value()) {
        return *m_testBus;
    }
    return QDBusConnection::sessionBus();
}

bool Mpris2Adapter::registerOnSessionBus() {
    if (isRegistered()) {
        return true;
    }

    auto bus = activeBus();
    if (!bus.isConnected()) {
        return false;
    }

    // LNX-17: Always register object FIRST, then claim primary or multi-instance name.
    if (!m_registered) {
        m_registered = bus.registerObject(QStringLiteral("/org/mpris/MediaPlayer2"), this);
    }
    if (!m_registered) {
        return false;
    }

    if (m_serviceName.isEmpty()) {
        const QString primaryName = QStringLiteral("org.mpris.MediaPlayer2.lumacinema");
        if (bus.registerService(primaryName)) {
            m_serviceName = primaryName;
        } else {
            const QString instName = QStringLiteral("org.mpris.MediaPlayer2.lumacinema.instance%1")
                                         .arg(QCoreApplication::applicationPid());
            if (bus.registerService(instName)) {
                m_serviceName = instName;
            } else {
                qWarning().noquote() << "[LumaCinema][MPRIS2] Failed to claim D-Bus name:"
                                     << primaryName << "or" << instName;
                return false;
            }
        }
    }
    return isRegistered();
}

void Mpris2Adapter::updateState(const MprisPlaybackState &nextRaw) {
    MprisPlaybackState next = nextRaw;
    next.loopStatus = normalizeLoopStatus(next.loopStatus);
    next.rate = std::clamp(next.rate, kMinRate, kMaxRate);
    next.volume = std::clamp(next.volume, 0.0, 1.5);

    const MprisPlaybackState prev = m_state;
    m_state = next;

    QVariantMap changed;
    const QString prevStatus = !prev.hasMedia ? QStringLiteral("Stopped")
                                              : (prev.paused ? QStringLiteral("Paused") : QStringLiteral("Playing"));
    const QString nextStatus = !next.hasMedia ? QStringLiteral("Stopped")
                                              : (next.paused ? QStringLiteral("Paused") : QStringLiteral("Playing"));
    if (prevStatus != nextStatus) {
        changed[QStringLiteral("PlaybackStatus")] = nextStatus;
    }
    if (prev.loopStatus != next.loopStatus) {
        changed[QStringLiteral("LoopStatus")] = next.loopStatus;
    }
    if (prev.shuffle != next.shuffle) {
        changed[QStringLiteral("Shuffle")] = next.shuffle;
    }
    if (std::abs(prev.rate - next.rate) > 1e-4) {
        changed[QStringLiteral("Rate")] = next.rate;
    }
    if (std::abs(prev.volume - next.volume) > 1e-4) {
        changed[QStringLiteral("Volume")] = next.volume;
    }
    if (prev.canGoNext != next.canGoNext) {
        changed[QStringLiteral("CanGoNext")] = next.canGoNext;
    }
    if (prev.canGoPrevious != next.canGoPrevious) {
        changed[QStringLiteral("CanGoPrevious")] = next.canGoPrevious;
    }
    if (prev.hasMedia != next.hasMedia) {
        changed[QStringLiteral("CanPlay")] = next.hasMedia;
        changed[QStringLiteral("CanPause")] = next.hasMedia;
    }
    const bool prevCanSeek = prev.hasMedia && !prev.isLiveStream && prev.durationSec > 1.0;
    const bool nextCanSeek = next.hasMedia && !next.isLiveStream && next.durationSec > 1.0;
    if (prevCanSeek != nextCanSeek) {
        changed[QStringLiteral("CanSeek")] = nextCanSeek;
    }

    const bool metaChanged = (prev.hasMedia != next.hasMedia)
                          || (prev.pathOrUri != next.pathOrUri)
                          || (prev.title != next.title)
                          || (prev.artist != next.artist)
                          || (prev.album != next.album)
                          || (prev.artUrl != next.artUrl)
                          || (std::abs(prev.durationSec - next.durationSec) > 0.25);
    if (metaChanged) {
        changed[QStringLiteral("Metadata")] = buildMetadataMap(next);
    }

    if (!changed.isEmpty()) {
        emitPropertiesChanged(QStringLiteral("org.mpris.MediaPlayer2.Player"), changed);
    }
}

void Mpris2Adapter::notifySeeked(double positionSec) {
    m_state.positionSec = std::max(0.0, positionSec);
    if (m_registered && m_playerAdaptor) {
        const qlonglong posUs = static_cast<qlonglong>(std::llround(m_state.positionSec * 1e6));
        emit m_playerAdaptor->Seeked(posUs);
    }
}

void Mpris2Adapter::emitPropertiesChanged(const QString &iface, const QVariantMap &changed) {
    if (!m_registered) return;
    auto bus = activeBus();
    if (!bus.isConnected()) return;
    QDBusMessage sig = QDBusMessage::createSignal(
        QStringLiteral("/org/mpris/MediaPlayer2"),
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("PropertiesChanged"));
    sig << iface << changed << QStringList{};
    bus.send(sig);
}

QJsonObject Mpris2Adapter::toDesktopJson(const IdleInhibitCoordinator *idleInhibit,
                                         const PortalAdapter *portal,
                                         int landlockAbi) const {
    return QJsonObject{
        {QStringLiteral("mprisBusName"), m_serviceName},
        {QStringLiteral("mprisRegistered"), isRegistered()},
        {QStringLiteral("idleInhibitBackend"), idleInhibit ? idleInhibit->activeBackend() : QStringLiteral("none")},
        {QStringLiteral("idleInhibitActive"), idleInhibit ? idleInhibit->isActive() : false},
        {QStringLiteral("portals"), portal ? portal->toJson() : QJsonObject{}},
        {QStringLiteral("landlockAbi"), landlockAbi},
    };
}

} // namespace luma

#include "Mpris2Adapter.moc"
