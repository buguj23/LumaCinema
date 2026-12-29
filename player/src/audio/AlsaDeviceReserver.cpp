#include "audio/AlsaDeviceReserver.hpp"

#include <QDBusAbstractAdaptor>
#include <QDBusConnectionInterface>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDebug>
#include <algorithm>

namespace luma {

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
}

AlsaDeviceReserver::~AlsaDeviceReserver() {
    m_pauseGraceTimer.stop();
    unregisterDbusObjects();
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

void AlsaDeviceReserver::unregisterDbusObjects() {
    auto bus = QDBusConnection::sessionBus();
    if (bus.isConnected()) {
        if (!m_registeredObjectPath.isEmpty()) {
            bus.unregisterObject(m_registeredObjectPath);
        }
        if (!m_registeredService.isEmpty()) {
            bus.unregisterService(m_registeredService);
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
        m_lastError = QStringLiteral("ALSA exclusive reservation is unavailable inside sandbox");
        setState(ReserveDeviceState::BlockedSandbox);
        return false;
    }
    if (cardIndex < 0) {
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

    // Release any previously reserved different card first
    if (!m_registeredService.isEmpty()) {
        unregisterDbusObjects();
    }

    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected() || !bus.interface()) {
        m_lastError = QStringLiteral("D-Bus session bus unavailable for ReserveDevice1");
        setState(ReserveDeviceState::Unavailable);
        return false;
    }

    setState(ReserveDeviceState::Acquiring);
    const QString svcName = serviceNameForCard(cardIndex);
    const QString objPath = objectPathForCard(cardIndex);
    const int boundedTimeout = std::clamp(timeoutMs, 150, 5000);

    // 1. If WirePlumber / PulseAudio currently holds the card, politely ask it via RequestRelease
    const QDBusReply<bool> registeredReply = bus.interface()->isServiceRegistered(svcName);
    if (registeredReply.isValid() && registeredReply.value()) {
        QDBusMessage req = QDBusMessage::createMethodCall(
            svcName, objPath, QStringLiteral("org.freedesktop.ReserveDevice1"), QStringLiteral("RequestRelease"));
        req << static_cast<int>(m_priority);
        const QDBusMessage resp = bus.call(req, QDBus::Block, boundedTimeout);
        if (resp.type() == QDBusMessage::ErrorMessage) {
            // Holder may have exited or lacked object path; still attempt service claim below
            qWarning().noquote() << "[LumaCinema][ReserveDevice1] RequestRelease error on"
                                 << svcName << ":" << resp.errorName() << resp.errorMessage();
        } else if (!resp.arguments().isEmpty() && !resp.arguments().first().toBool()) {
            m_lastError = QStringLiteral("Current holder declined ReserveDevice1.RequestRelease for Audio%1").arg(cardIndex);
            setState(ReserveDeviceState::Error);
            return false;
        }
    }

    // 2. Register our ReserveDevice1 adaptor object before claiming the well-known name
    m_cardIndex = cardIndex;
    m_deviceName = deviceName.isEmpty() ? QStringLiteral("hw:%1").arg(cardIndex) : deviceName;
    m_adaptorHost = new QObject(this);
    new ReserveDevice1Adaptor(this, m_adaptorHost);

    if (!bus.registerObject(objPath, m_adaptorHost)) {
        m_lastError = QStringLiteral("Failed to register ReserveDevice1 object at %1").arg(objPath);
        unregisterDbusObjects();
        setState(ReserveDeviceState::Error);
        return false;
    }
    m_registeredObjectPath = objPath;

    const QDBusReply<QDBusConnectionInterface::RegisterServiceReply> claim =
        bus.interface()->registerService(
            svcName,
            QDBusConnectionInterface::ReplaceExistingService,
            QDBusConnectionInterface::AllowReplacement);
    if (!claim.isValid()
        || (claim.value() != QDBusConnectionInterface::ServiceRegistered
            && claim.value() != QDBusConnectionInterface::ServiceQueued)) {
        m_lastError = QStringLiteral("Failed to claim %1: %2")
                          .arg(svcName, claim.error().message());
        unregisterDbusObjects();
        setState(ReserveDeviceState::Error);
        return false;
    }
    if (claim.value() == QDBusConnectionInterface::ServiceQueued) {
        m_lastError = QStringLiteral("Service %1 is still busy (queued behind higher-priority owner)").arg(svcName);
        unregisterDbusObjects();
        setState(ReserveDeviceState::Error);
        return false;
    }

    m_registeredService = svcName;
    setState(ReserveDeviceState::Acquired);
    return true;
}

void AlsaDeviceReserver::releaseNow() {
    m_pauseGraceTimer.stop();
    unregisterDbusObjects();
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
    unregisterDbusObjects();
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
    unregisterDbusObjects();
    setState(ReserveDeviceState::Inactive);
    return true;
}

} // namespace luma

#include "AlsaDeviceReserver.moc"
