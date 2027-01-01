#include "audio/AlsaDeviceReserver.hpp"

#include <QDBusAbstractAdaptor>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusReply>
#include <QDebug>
#include <algorithm>

namespace luma {

namespace {
constexpr quint32 kDbusNameFlagAllowReplacement = 0x1u;
constexpr quint32 kDbusNameFlagReplaceExisting = 0x2u;
constexpr quint32 kDbusRequestNameReplyPrimaryOwner = 1u;
constexpr quint32 kDbusRequestNameReplyInQueue = 2u;
constexpr quint32 kDbusRequestNameReplyAlreadyOwner = 4u;
} // namespace

class ReserveDevice1Adaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.ReserveDevice1")
    Q_PROPERTY(int Priority READ priority CONSTANT)
    Q_PROPERTY(QString ApplicationName READ applicationName CONSTANT)
    Q_PROPERTY(QString ApplicationDeviceName READ applicationDeviceName CONSTANT)

public:
    explicit ReserveDevice1Adaptor(AlsaDeviceReserver *owner, QObject *host)
        : QDBusAbstractAdaptor(host), m_owner(owner) {}

    int priority() const { return m_owner ? static_cast<int>(m_owner->priority()) : 0; }
    QString applicationName() const { return QStringLiteral("LumaCinema"); }
    QString applicationDeviceName() const { return m_owner ? m_owner->reservedDeviceName() : QString(); }

public slots:
    bool RequestRelease(int requesterPriority) {
        return m_owner ? m_owner->handleIncomingReleaseRequest(static_cast<int32_t>(requesterPriority)) : true;
    }

private:
    AlsaDeviceReserver *m_owner = nullptr;
};

AlsaDeviceReserver::AlsaDeviceReserver(QObject *parent)
    : QObject(parent) {
    m_pauseGraceTimer.setSingleShot(true);
    m_pauseGraceTimer.setInterval(m_pauseReleaseGraceMs);
    connect(&m_pauseGraceTimer, &QTimer::timeout, this, &AlsaDeviceReserver::onPauseGraceTimeout);

    m_acquireTimeoutTimer.setSingleShot(true);
    connect(&m_acquireTimeoutTimer, &QTimer::timeout, this, &AlsaDeviceReserver::onAcquireTimeout);
}

AlsaDeviceReserver::~AlsaDeviceReserver() {
    cancelPendingAcquisition();
    m_pauseGraceTimer.stop();
    unregisterDbusObjects(true);
}

QDBusConnection AlsaDeviceReserver::dbusConnection() const {
    return m_testBus.has_value() ? *m_testBus : QDBusConnection::sessionBus();
}

void AlsaDeviceReserver::setDbusConnectionForTest(const QDBusConnection &connection) {
    m_testBus = connection;
}

void AlsaDeviceReserver::clearDbusConnectionForTest() {
    m_testBus.reset();
}

void AlsaDeviceReserver::setSandboxed(bool sandboxed) {
    if (m_sandboxed == sandboxed) return;
    m_sandboxed = sandboxed;
    if (m_sandboxed) {
        releaseNow();
        setState(ReserveDeviceState::BlockedSandbox);
    } else if (m_state == ReserveDeviceState::BlockedSandbox) {
        setState(ReserveDeviceState::Inactive);
    }
}

void AlsaDeviceReserver::setPauseReleaseGraceMs(int ms) {
    m_pauseReleaseGraceMs = std::clamp(ms, 250, 60000);
    m_pauseGraceTimer.setInterval(m_pauseReleaseGraceMs);
}

QString AlsaDeviceReserver::serviceNameForCard(int cardIndex) {
    return QStringLiteral("org.freedesktop.ReserveDevice1.Audio%1").arg(cardIndex);
}

QString AlsaDeviceReserver::objectPathForCard(int cardIndex) {
    return QStringLiteral("/org/freedesktop/ReserveDevice1/Audio%1").arg(cardIndex);
}

void AlsaDeviceReserver::setState(ReserveDeviceState next) {
    if (m_state != next) {
        m_state = next;
        emit stateChanged(m_state);
    }
}

void AlsaDeviceReserver::cancelPendingAcquisition() {
    ++m_requestGen;
    m_acquireTimeoutTimer.stop();
    if (m_pendingWatcher) {
        m_pendingWatcher->disconnect(this);
        m_pendingWatcher->deleteLater();
        m_pendingWatcher = nullptr;
    }
    m_pendingCardIndex = -1;
    m_pendingDeviceName.clear();
    m_pendingServiceName.clear();
    m_pendingObjectPath.clear();
    m_acquireTimeoutMs = 1200;
}

int AlsaDeviceReserver::remainingTimeoutMs() const {
    const qint64 elapsed = m_acquireElapsed.isValid() ? m_acquireElapsed.elapsed() : 0;
    const qint64 remaining = static_cast<qint64>(m_acquireTimeoutMs) - elapsed;
    return static_cast<int>(std::clamp<qint64>(remaining, 50, m_acquireTimeoutMs));
}

void AlsaDeviceReserver::unregisterDbusObjects(bool synchronous) {
    auto bus = dbusConnection();
    if (bus.isConnected()) {
        if (!m_registeredObjectPath.isEmpty()) {
            bus.unregisterObject(m_registeredObjectPath);
        }
        if (!m_registeredService.isEmpty()) {
            if (synchronous) {
                bus.unregisterService(m_registeredService);
            } else {
                QDBusMessage rel = QDBusMessage::createMethodCall(
                    QStringLiteral("org.freedesktop.DBus"),
                    QStringLiteral("/org/freedesktop/DBus"),
                    QStringLiteral("org.freedesktop.DBus"),
                    QStringLiteral("ReleaseName"));
                rel << m_registeredService;
                bus.asyncCall(rel, 500);
            }
        }
    }
    m_registeredObjectPath.clear();
    m_registeredService.clear();
    if (m_adaptorHost) {
        m_adaptorHost->deleteLater();
        m_adaptorHost = nullptr;
    }
}

bool AlsaDeviceReserver::acquire(int cardIndex, const QString &deviceName, int timeoutMs) {
    m_pauseGraceTimer.stop();
    m_lastError.clear();

    if (m_sandboxed) {
        cancelPendingAcquisition();
        m_lastError = QStringLiteral("ALSA exclusive reservation is unavailable inside sandbox");
        setState(ReserveDeviceState::BlockedSandbox);
        return false;
    }
    if (cardIndex < 0) {
        cancelPendingAcquisition();
        m_lastError = QStringLiteral("Invalid ALSA card index");
        setState(ReserveDeviceState::Unavailable);
        return false;
    }

    // Already holding this exact card
    if (m_cardIndex == cardIndex
        && (m_state == ReserveDeviceState::Acquired || m_state == ReserveDeviceState::PausedGrace)) {
        if (!deviceName.isEmpty()) m_deviceName = deviceName;
        setState(ReserveDeviceState::Acquired);
        return true;
    }

    cancelPendingAcquisition();

    // Release any previously reserved different card first (non-blocking)
    if (!m_registeredService.isEmpty() || !m_registeredObjectPath.isEmpty()) {
        unregisterDbusObjects(false);
    }

    auto bus = dbusConnection();
    if (!bus.isConnected()) {
        m_lastError = QStringLiteral("D-Bus session bus unavailable for ReserveDevice1");
        setState(ReserveDeviceState::Unavailable);
        return false;
    }

    const uint64_t gen = m_requestGen;
    m_pendingCardIndex = cardIndex;
    m_pendingDeviceName = deviceName.isEmpty() ? QStringLiteral("hw:%1").arg(cardIndex) : deviceName;
    m_pendingServiceName = serviceNameForCard(cardIndex);
    m_pendingObjectPath = objectPathForCard(cardIndex);
    m_acquireTimeoutMs = std::clamp(timeoutMs, 150, 5000);
    m_acquireElapsed.restart();
    m_acquireTimeoutTimer.start(m_acquireTimeoutMs);

    setState(ReserveDeviceState::Acquiring);

    // Step 1: Check asynchronously whether WirePlumber / PulseAudio / another client currently owns the card
    QDBusMessage hasOwnerMsg = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("NameHasOwner"));
    hasOwnerMsg << m_pendingServiceName;

    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(hasOwnerMsg, remainingTimeoutMs()), this);
    m_pendingWatcher = watcher;
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, gen](QDBusPendingCallWatcher *w) {
        onNameHasOwnerFinished(gen, w);
    });
    return true;
}

void AlsaDeviceReserver::onNameHasOwnerFinished(uint64_t gen, QDBusPendingCallWatcher *watcher) {
    if (watcher) {
        if (m_pendingWatcher == watcher) {
            m_pendingWatcher = nullptr;
        }
        watcher->deleteLater();
    }
    if (gen != m_requestGen || m_state != ReserveDeviceState::Acquiring) {
        return;
    }

    const QDBusMessage reply = watcher ? watcher->reply() : QDBusMessage();
    const bool hasOwner = (reply.type() == QDBusMessage::ReplyMessage
                           && !reply.arguments().isEmpty()
                           && reply.arguments().first().toBool());
    if (hasOwner) {
        auto bus = dbusConnection();
        if (!bus.isConnected()) {
            finishAcquisitionFailure(gen, QStringLiteral("D-Bus session bus disconnected during ReserveDevice1"),
                                     ReserveDeviceState::Unavailable);
            return;
        }
        // Step 2: Politely ask current holder via async RequestRelease
        QDBusMessage req = QDBusMessage::createMethodCall(
            m_pendingServiceName,
            m_pendingObjectPath,
            QStringLiteral("org.freedesktop.ReserveDevice1"),
            QStringLiteral("RequestRelease"));
        req << static_cast<int>(m_priority);

        auto *relWatcher = new QDBusPendingCallWatcher(bus.asyncCall(req, remainingTimeoutMs()), this);
        m_pendingWatcher = relWatcher;
        connect(relWatcher, &QDBusPendingCallWatcher::finished, this, [this, gen](QDBusPendingCallWatcher *w) {
            onRequestReleaseFinished(gen, w);
        });
        return;
    }

    beginClaimServiceName(gen);
}

void AlsaDeviceReserver::onRequestReleaseFinished(uint64_t gen, QDBusPendingCallWatcher *watcher) {
    if (watcher) {
        if (m_pendingWatcher == watcher) {
            m_pendingWatcher = nullptr;
        }
        watcher->deleteLater();
    }
    if (gen != m_requestGen || m_state != ReserveDeviceState::Acquiring) {
        return;
    }

    const QDBusMessage resp = watcher ? watcher->reply() : QDBusMessage();
    if (resp.type() == QDBusMessage::ErrorMessage) {
        // Holder may have exited or lacked object path; still attempt service claim below
        qWarning().noquote() << "[LumaCinema][ReserveDevice1] RequestRelease error on"
                             << m_pendingServiceName << ":" << resp.errorName() << resp.errorMessage();
    } else if (!resp.arguments().isEmpty() && !resp.arguments().first().toBool()) {
        finishAcquisitionFailure(
            gen,
            QStringLiteral("Current holder declined ReserveDevice1.RequestRelease for Audio%1")
                .arg(m_pendingCardIndex),
            ReserveDeviceState::Error);
        return;
    }

    beginClaimServiceName(gen);
}

void AlsaDeviceReserver::beginClaimServiceName(uint64_t gen) {
    if (gen != m_requestGen || m_state != ReserveDeviceState::Acquiring) {
        return;
    }

    auto bus = dbusConnection();
    if (!bus.isConnected()) {
        finishAcquisitionFailure(gen, QStringLiteral("D-Bus session bus disconnected before service claim"),
                                 ReserveDeviceState::Unavailable);
        return;
    }

    // Step 3: Register our ReserveDevice1 adaptor object on the GUI thread before claiming the well-known name
    m_cardIndex = m_pendingCardIndex;
    m_deviceName = m_pendingDeviceName;
    if (m_adaptorHost) {
        m_adaptorHost->deleteLater();
        m_adaptorHost = nullptr;
    }
    m_adaptorHost = new QObject(this);
    new ReserveDevice1Adaptor(this, m_adaptorHost);

    if (!bus.registerObject(m_pendingObjectPath, m_adaptorHost)) {
        const QString err = QStringLiteral("Failed to register ReserveDevice1 object at %1").arg(m_pendingObjectPath);
        unregisterDbusObjects(false);
        finishAcquisitionFailure(gen, err, ReserveDeviceState::Error);
        return;
    }
    m_registeredObjectPath = m_pendingObjectPath;

    QDBusMessage claimMsg = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("RequestName"));
    claimMsg << m_pendingServiceName
             << static_cast<quint32>(kDbusNameFlagAllowReplacement | kDbusNameFlagReplaceExisting);

    auto *claimWatcher = new QDBusPendingCallWatcher(bus.asyncCall(claimMsg, remainingTimeoutMs()), this);
    m_pendingWatcher = claimWatcher;
    connect(claimWatcher, &QDBusPendingCallWatcher::finished, this, [this, gen](QDBusPendingCallWatcher *w) {
        onRequestNameFinished(gen, w);
    });
}

void AlsaDeviceReserver::onRequestNameFinished(uint64_t gen, QDBusPendingCallWatcher *watcher) {
    if (watcher) {
        if (m_pendingWatcher == watcher) {
            m_pendingWatcher = nullptr;
        }
        watcher->deleteLater();
    }
    if (gen != m_requestGen || m_state != ReserveDeviceState::Acquiring) {
        return;
    }

    const QDBusMessage resp = watcher ? watcher->reply() : QDBusMessage();
    if (resp.type() != QDBusMessage::ReplyMessage || resp.arguments().isEmpty()) {
        const QString err = QStringLiteral("Failed to claim %1: %2")
                                .arg(m_pendingServiceName, resp.errorMessage());
        unregisterDbusObjects(false);
        finishAcquisitionFailure(gen, err, ReserveDeviceState::Error);
        return;
    }

    const quint32 replyCode = resp.arguments().first().toUInt();
    if (replyCode == kDbusRequestNameReplyInQueue) {
        m_registeredService = m_pendingServiceName;
        const QString err = QStringLiteral("Service %1 is still busy (queued behind higher-priority owner)")
                                .arg(m_pendingServiceName);
        unregisterDbusObjects(false);
        finishAcquisitionFailure(gen, err, ReserveDeviceState::Error);
        return;
    }
    if (replyCode != kDbusRequestNameReplyPrimaryOwner && replyCode != kDbusRequestNameReplyAlreadyOwner) {
        const QString err = QStringLiteral("Failed to claim %1 (reply=%2)")
                                .arg(m_pendingServiceName)
                                .arg(replyCode);
        unregisterDbusObjects(false);
        finishAcquisitionFailure(gen, err, ReserveDeviceState::Error);
        return;
    }

    const int card = m_pendingCardIndex;
    m_acquireTimeoutTimer.stop();
    m_registeredService = m_pendingServiceName;
    m_pendingCardIndex = -1;
    m_pendingDeviceName.clear();
    m_pendingServiceName.clear();
    m_pendingObjectPath.clear();
    setState(ReserveDeviceState::Acquired);
    emit acquisitionFinished(card, true, QString());
}

void AlsaDeviceReserver::onAcquireTimeout() {
    if (m_state != ReserveDeviceState::Acquiring) {
        return;
    }
    const uint64_t gen = m_requestGen;
    const QString err = QStringLiteral("Timed out reserving %1 after %2 ms")
                            .arg(m_pendingServiceName)
                            .arg(m_acquireTimeoutMs);
    unregisterDbusObjects(false);
    finishAcquisitionFailure(gen, err, ReserveDeviceState::Error);
}

void AlsaDeviceReserver::finishAcquisitionFailure(uint64_t gen, const QString &error, ReserveDeviceState failureState) {
    if (gen != m_requestGen) {
        return;
    }
    const int card = m_pendingCardIndex;
    cancelPendingAcquisition();
    m_lastError = error;
    setState(failureState);
    emit acquisitionFinished(card, false, m_lastError);
}

void AlsaDeviceReserver::releaseNow() {
    cancelPendingAcquisition();
    m_pauseGraceTimer.stop();
    unregisterDbusObjects(false);
    m_cardIndex = -1;
    m_deviceName.clear();
    if (!m_sandboxed) {
        setState(ReserveDeviceState::Inactive);
    }
}

void AlsaDeviceReserver::notifyPlaybackState(bool playing) {
    if (m_sandboxed) {
        return;
    }
    if (!playing) {
        if (m_state == ReserveDeviceState::Acquired) {
            setState(ReserveDeviceState::PausedGrace);
            m_pauseGraceTimer.start(m_pauseReleaseGraceMs);
        }
    } else {
        if (m_state == ReserveDeviceState::PausedGrace) {
            m_pauseGraceTimer.stop();
            setState(ReserveDeviceState::Acquired);
        } else if (m_state == ReserveDeviceState::ReleasedOnPause && m_cardIndex >= 0) {
            acquire(m_cardIndex, m_deviceName);
        }
    }
}

void AlsaDeviceReserver::onPauseGraceTimeout() {
    if (m_state != ReserveDeviceState::PausedGrace) {
        return;
    }
    const int card = m_cardIndex;
    // Notify Arbiter/Engine to close the ALSA PCM handle BEFORE dropping D-Bus reservation
    emit releaseForPauseRequested(card);
    unregisterDbusObjects(false);
    // Preserve m_cardIndex & m_deviceName so notifyPlaybackState(true) seamlessly re-acquires!
    setState(ReserveDeviceState::ReleasedOnPause);
}

bool AlsaDeviceReserver::handleIncomingReleaseRequest(int32_t requesterPriority) {
    if (m_state != ReserveDeviceState::Acquired && m_state != ReserveDeviceState::PausedGrace) {
        return true;
    }
    // Always yield while paused; during active playback yield only to strictly higher-priority callers
    if (m_state == ReserveDeviceState::Acquired && requesterPriority <= m_priority) {
        return false;
    }
    const int card = m_cardIndex;
    m_pauseGraceTimer.stop();
    emit releasedExternally(card, requesterPriority);
    unregisterDbusObjects(false);
    setState(ReserveDeviceState::Inactive);
    return true;
}

} // namespace luma

#include "AlsaDeviceReserver.moc"
