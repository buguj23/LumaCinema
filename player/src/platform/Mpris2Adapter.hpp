#pragma once

#include <QDBusConnection>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVariantMap>
#include <cstdint>
#include <optional>

namespace luma {

class IdleInhibitCoordinator;
class PortalAdapter;

// Engine-agnostic playback state snapshot fed into Mpris2Adapter (decoupled from MpvPlayerController
// so both MpvVideoEngine and future PlaceboCinemaEngine work identically and unit tests stay lean).
struct MprisPlaybackState {
    bool hasMedia = false;
    bool paused = true;
    bool isLiveStream = false;
    double positionSec = 0.0;
    double durationSec = 0.0;
    double rate = 1.0;
    double volume = 1.0;            // 0.0 .. 1.5
    QString loopStatus = QStringLiteral("None"); // "None" | "Track" | "Playlist"
    bool shuffle = false;
    bool canGoNext = false;
    bool canGoPrevious = false;
    QString pathOrUri;              // Automatically redacted via UrlSanitizer before publishing!
    QString title;
    QString artist;
    QString album;
    QString artUrl;                 // file:// or safe https:// artwork URI
};

// First-class pure MPRIS2 D-Bus service (completely decoupled from idle inhibition!):
// - Spec-compliant multi-instance registration (LNX-17): registers `/org/mpris/MediaPlayer2` first,
//   claims `org.mpris.MediaPlayer2.lumacinema` or `.instance<pid>`.
// - Implements `Seeked(qlonglong positionUs)` signal, `LoopStatus`, `Shuffle`, `MinimumRate` (0.25),
//   `MaximumRate` (4.0), and `mpris:artUrl`.
class Mpris2Adapter : public QObject {
    Q_OBJECT

public:
    static constexpr double kMinRate = 0.25;
    static constexpr double kMaxRate = 4.0;

    explicit Mpris2Adapter(QObject *parent = nullptr);
    ~Mpris2Adapter() override;

    // Idempotently registers /org/mpris/MediaPlayer2 BEFORE claiming the MPRIS2 D-Bus service name (LNX-17).
    // Deferred out of the constructor so startup never blocks on session bus IPC before first paint.
    bool registerOnSessionBus();
    void setDbusConnectionForTest(const QDBusConnection &bus);

    bool isRegistered() const { return m_registered && !m_serviceName.isEmpty(); }
    QString registeredServiceName() const { return m_serviceName; }
    const MprisPlaybackState &state() const { return m_state; }

    // Push updated playback state and emit batched org.freedesktop.DBus.Properties.PropertiesChanged.
    void updateState(const MprisPlaybackState &next);

    // Emits the mandatory MPRIS2 `org.mpris.MediaPlayer2.Player.Seeked(x)` signal so KDE/GNOME
    // desktop progress bars stay synchronized after user seeks!
    void notifySeeked(double positionSec);

    // Builds ADR-001 canonical `desktop` JSON section.
    QJsonObject toDesktopJson(const IdleInhibitCoordinator *idleInhibit = nullptr,
                              const PortalAdapter *portal = nullptr,
                              int landlockAbi = -1) const;

    static QVariantMap buildMetadataMap(const MprisPlaybackState &st);
    static QString normalizeLoopStatus(const QString &raw);

signals:
    void raiseRequested();
    void quitRequested();
    void playRequested();
    void pauseRequested();
    void playPauseRequested();
    void stopRequested();
    void nextRequested();
    void previousRequested();
    void seekRelativeRequested(double offsetSec);
    void setPositionRequested(double positionSec);
    void openUriRequested(const QString &uri);
    void rateChangeRequested(double rate);
    void volumeChangeRequested(double volume01);
    void loopStatusChangeRequested(const QString &loopStatus);
    void shuffleChangeRequested(bool shuffle);

private:
    class RootAdaptor;
    class PlayerAdaptor;

    QDBusConnection activeBus() const;
    void emitPropertiesChanged(const QString &iface, const QVariantMap &changed);

    MprisPlaybackState m_state;
    RootAdaptor *m_rootAdaptor = nullptr;
    PlayerAdaptor *m_playerAdaptor = nullptr;
    std::optional<QDBusConnection> m_testBus;
    bool m_registered = false;
    QString m_serviceName;
};

} // namespace luma
