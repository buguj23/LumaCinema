#pragma once

#include "audio/AudioTypes.hpp"

#include <QDBusConnection>
#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <cstdint>
#include <optional>

class QDBusPendingCallWatcher;

namespace luma {

// Implements the freedesktop `org.freedesktop.ReserveDevice1` D-Bus audio device reservation
// protocol (`org.freedesktop.ReserveDevice1.Audio<cardIndex>`):
// - Coordinates clean handoff with WirePlumber / PipeWire before opening raw ALSA `hw:`/`hdmi:`.
// - Auto-releases exclusive hardware after a configurable pause grace window (default 3000 ms)
//   so desktop audio/notifications immediately resume while paused, then re-acquires on play.
// - Respects incoming `RequestRelease(priority)` calls from higher-priority pro-audio apps.
// - Cleanly reports `BlockedSandbox` inside Flatpak/Snap without making futile D-Bus calls.
// - RAII destructor guarantees the ALSA card is never left stranded on exit.
class AlsaDeviceReserver : public QObject {
    Q_OBJECT

public:
    static constexpr int32_t kDefaultPriority = 1000000; // Above WirePlumber default (0), below JACK/DAW overrides
    static constexpr int kDefaultPauseReleaseGraceMs = 3000;

    explicit AlsaDeviceReserver(QObject *parent = nullptr);
    ~AlsaDeviceReserver() override;

    void setSandboxed(bool sandboxed);
    bool isSandboxed() const { return m_sandboxed; }

    void setPauseReleaseGraceMs(int ms);
    int pauseReleaseGraceMs() const { return m_pauseReleaseGraceMs; }

    void setPriority(int32_t priority) { m_priority = priority; }
    int32_t priority() const { return m_priority; }

    ReserveDeviceState state() const { return m_state; }
    int reservedCardIndex() const { return m_cardIndex; }
    QString reservedDeviceName() const { return m_deviceName; }
    QString lastError() const { return m_lastError; }

    static QString serviceNameForCard(int cardIndex);
    static QString objectPathForCard(int cardIndex);

    // Asynchronously (bounded timeout) requests release from any current holder and claims
    // `org.freedesktop.ReserveDevice1.Audio<cardIndex>`. Safe to call repeatedly for the same card.
    // Returns false only on immediate precondition failure (sandboxed, invalid card, no D-Bus);
    // otherwise returns true (either already Acquired or transitioning to Acquiring with completion
    // signaled via `acquisitionFinished`).
    bool acquire(int cardIndex, const QString &deviceName = QString(), int timeoutMs = 1200);

    // Releases any held reservation immediately and unregisters the D-Bus service & object.
    void releaseNow();

    // Drives the pause auto-release state machine:
    // - playing == false while Acquired -> PausedGrace -> after graceMs emits releaseForPauseRequested() & releases.
    // - playing == true while PausedGrace -> cancels timer and stays Acquired.
    // - playing == true while ReleasedOnPause -> asynchronously re-acquires the previously reserved card.
    void notifyPlaybackState(bool playing);

    // Called by the D-Bus adaptor when another client calls RequestRelease(theirPriority).
    bool handleIncomingReleaseRequest(int32_t requesterPriority);

    // Optional test hooks for exercising real D-Bus protocol flows against a private dbus-daemon.
    void setDbusConnectionForTest(const QDBusConnection &connection);
    void clearDbusConnectionForTest();

signals:
    void stateChanged(luma::ReserveDeviceState state);
    void acquisitionFinished(int cardIndex, bool acquired, const QString &error);
    // Emitted right before D-Bus release on pause timeout so the audio engine drops the ALSA PCM handle first!
    void releaseForPauseRequested(int cardIndex);
    // Emitted if a higher-priority app (e.g. JACK/DAW) preempted the card.
    void releasedExternally(int cardIndex, int32_t requesterPriority);

private:
    QDBusConnection dbusConnection() const;
    void setState(ReserveDeviceState next);
    void cancelPendingAcquisition();
    int remainingTimeoutMs() const;
    void onNameHasOwnerFinished(uint64_t gen, QDBusPendingCallWatcher *watcher);
    void onRequestReleaseFinished(uint64_t gen, QDBusPendingCallWatcher *watcher);
    void beginClaimServiceName(uint64_t gen);
    void onRequestNameFinished(uint64_t gen, QDBusPendingCallWatcher *watcher);
    void onAcquireTimeout();
    void finishAcquisitionFailure(uint64_t gen, const QString &error, ReserveDeviceState failureState);
    void onPauseGraceTimeout();
    void unregisterDbusObjects(bool synchronous = false);

    bool m_sandboxed = false;
    int32_t m_priority = kDefaultPriority;
    int m_pauseReleaseGraceMs = kDefaultPauseReleaseGraceMs;
    ReserveDeviceState m_state = ReserveDeviceState::Inactive;
    int m_cardIndex = -1;
    QString m_deviceName;
    QString m_registeredService;
    QString m_registeredObjectPath;
    QString m_lastError;
    QTimer m_pauseGraceTimer;
    QTimer m_acquireTimeoutTimer;
    QElapsedTimer m_acquireElapsed;
    uint64_t m_requestGen = 0;
    int m_pendingCardIndex = -1;
    QString m_pendingDeviceName;
    QString m_pendingServiceName;
    QString m_pendingObjectPath;
    int m_acquireTimeoutMs = 1200;
    QPointer<QDBusPendingCallWatcher> m_pendingWatcher;
    QObject *m_adaptorHost = nullptr;
    std::optional<QDBusConnection> m_testBus;
};

} // namespace luma
