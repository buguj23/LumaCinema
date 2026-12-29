#include "platform/PortalAdapter.hpp"

#include <QCoreApplication>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusUnixFileDescriptor>
#include <QDBusVariant>
#include <QDebug>
#include <QFileInfo>
#include <algorithm>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <unistd.h>
#endif

namespace luma {

struct DbusShortcutEntry {
    QString id;
    QVariantMap options;

    friend QDBusArgument &operator<<(QDBusArgument &arg, const DbusShortcutEntry &entry) {
        arg.beginStructure();
        arg << entry.id << entry.options;
        arg.endStructure();
        return arg;
    }

    friend const QDBusArgument &operator>>(const QDBusArgument &arg, DbusShortcutEntry &entry) {
        arg.beginStructure();
        arg >> entry.id >> entry.options;
        arg.endStructure();
        return arg;
    }
};

namespace {

constexpr const char *kPortalService = "org.freedesktop.portal.Desktop";
constexpr const char *kPortalPath = "/org/freedesktop/portal/desktop";
constexpr const char *kRequestIface = "org.freedesktop.portal.Request";
constexpr const char *kSessionIface = "org.freedesktop.portal.Session";

} // namespace

} // namespace luma

Q_DECLARE_METATYPE(luma::DbusShortcutEntry)
Q_DECLARE_METATYPE(QList<luma::DbusShortcutEntry>)

namespace luma {

PortalAdapter::PortalAdapter(QObject *parent)
    : QObject(parent) {
    static const bool kMetaRegistered = []() {
        qRegisterMetaType<luma::PortalVersionInfo>("luma::PortalVersionInfo");
        qDBusRegisterMetaType<luma::DbusShortcutEntry>();
        qDBusRegisterMetaType<QList<luma::DbusShortcutEntry>>();
        return true;
    }();
    Q_UNUSED(kMetaRegistered);
}

PortalAdapter::~PortalAdapter() {
    m_wantInhibit = false;
    releaseInhibit(true);
    disconnectBgRequest();
    closeGlobalShortcutsSession();
}

QString PortalAdapter::predictRequestPath(const QString &handleToken) {
    QString sender = QDBusConnection::sessionBus().baseService();
    if (sender.startsWith(QLatin1Char(':'))) {
        sender.remove(0, 1);
    }
    sender.replace(QLatin1Char('.'), QLatin1Char('_'));
    if (sender.isEmpty() || handleToken.isEmpty()) {
        return {};
    }
    return QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2").arg(sender, handleToken);
}

void PortalAdapter::disconnectBgRequest() {
    if (!m_bgRequestPath.isEmpty()) {
        QDBusConnection::sessionBus().disconnect(
            QString::fromLatin1(kPortalService),
            m_bgRequestPath,
            QString::fromLatin1(kRequestIface),
            QStringLiteral("Response"),
            this,
            SLOT(onBackgroundResponse(uint32_t,QVariantMap)));
        m_bgRequestPath.clear();
    }
}

QString PortalAdapter::nextToken(const QString &prefix) {
    return QStringLiteral("luma_%1_%2_%3")
        .arg(prefix)
        .arg(QCoreApplication::applicationPid())
        .arg(++m_tokenSeq);
}

uint32_t PortalAdapter::queryInterfaceVersion(const QString &iface, int timeoutMs) {
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return 0;
    QDBusMessage msg = QDBusMessage::createMethodCall(
        QString::fromLatin1(kPortalService),
        QString::fromLatin1(kPortalPath),
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("Get"));
    msg << iface << QStringLiteral("version");
    const QDBusMessage reply = bus.call(msg, QDBus::Block, std::clamp(timeoutMs, 50, 1000));
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        return 0;
    }
    const QDBusVariant dv = reply.arguments().first().value<QDBusVariant>();
    bool ok = false;
    const uint32_t ver = dv.variant().toUInt(&ok);
    return ok ? ver : 0;
}

PortalVersionInfo PortalAdapter::probeVersions(int timeoutMs) {
    PortalVersionInfo info;
    auto bus = QDBusConnection::sessionBus();
    info.busConnected = bus.isConnected();
    if (info.busConnected && bus.interface()) {
        const auto reg = bus.interface()->isServiceRegistered(QString::fromLatin1(kPortalService));
        // Even if not yet activated, probing Inhibit activates xdg-desktop-portal if installed on D-Bus
        const bool knownActive = reg.isValid() && reg.value();
        info.inhibitVersion = queryInterfaceVersion(QStringLiteral("org.freedesktop.portal.Inhibit"), timeoutMs);
        info.portalServiceAvailable = knownActive || info.inhibitVersion > 0;
        if (info.portalServiceAvailable) {
            info.openUriVersion = queryInterfaceVersion(QStringLiteral("org.freedesktop.portal.OpenURI"), timeoutMs);
            info.globalShortcutsVersion = queryInterfaceVersion(QStringLiteral("org.freedesktop.portal.GlobalShortcuts"), timeoutMs);
            info.backgroundVersion = queryInterfaceVersion(QStringLiteral("org.freedesktop.portal.Background"), timeoutMs);
            info.fileChooserVersion = queryInterfaceVersion(QStringLiteral("org.freedesktop.portal.FileChooser"), timeoutMs);
            info.secretVersion = queryInterfaceVersion(QStringLiteral("org.freedesktop.portal.Secret"), timeoutMs);
        }
    }
    m_versions = info;
    m_probed = true;
    emit versionsProbed(m_versions);
    return m_versions;
}

void PortalAdapter::sendRequestClose(const QString &requestPath, bool blocking) {
    if (requestPath.isEmpty()) return;
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return;
    QDBusMessage call = QDBusMessage::createMethodCall(
        QString::fromLatin1(kPortalService),
        requestPath,
        QString::fromLatin1(kRequestIface),
        QStringLiteral("Close"));
    if (blocking) {
        bus.call(call, QDBus::Block, 250);
    } else {
        bus.asyncCall(call);
    }
}

bool PortalAdapter::requestInhibit(uint32_t flags, const QString &reason, const QString &parentWindow) {
    m_wantInhibit = true;
    if (!m_activeInhibitHandle.isEmpty() || m_inhibitInFlight) {
        return true;
    }
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        emit inhibitFailed(QStringLiteral("D-Bus session bus disconnected"));
        return false;
    }

    QVariantMap options;
    options[QStringLiteral("handle_token")] = nextToken(QStringLiteral("inhibit"));
    options[QStringLiteral("reason")] = reason.isEmpty() ? QStringLiteral("Playing video") : reason;

    QDBusMessage call = QDBusMessage::createMethodCall(
        QString::fromLatin1(kPortalService),
        QString::fromLatin1(kPortalPath),
        QStringLiteral("org.freedesktop.portal.Inhibit"),
        QStringLiteral("Inhibit"));
    call << parentWindow << static_cast<uint>(flags) << options;

    m_inhibitInFlight = true;
    QDBusPendingCall pending = bus.asyncCall(call, 1500);
    auto *watcher = new QDBusPendingCallWatcher(pending, this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        QDBusPendingReply<QDBusObjectPath> reply = *w;
        w->deleteLater();
        m_inhibitInFlight = false;

        if (!reply.isValid()) {
            emit inhibitFailed(reply.error().message());
            return;
        }
        const QString handlePath = reply.value().path();
        if (!m_wantInhibit) {
            // Playback already stopped while request was in-flight -> close handle immediately!
            sendRequestClose(handlePath, false);
            return;
        }
        m_activeInhibitHandle = handlePath;
        emit inhibitStateChanged(true);
    });
    return true;
}

void PortalAdapter::releaseInhibit(bool blocking) {
    m_wantInhibit = false;
    if (m_activeInhibitHandle.isEmpty()) {
        return;
    }
    const QString handle = m_activeInhibitHandle;
    m_activeInhibitHandle.clear();
    sendRequestClose(handle, blocking);
    emit inhibitStateChanged(false);
}

bool PortalAdapter::openDirectory(const QString &localPath, const QString &parentWindow) {
#ifdef Q_OS_UNIX
    if (localPath.trimmed().isEmpty()) {
        return false;
    }
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        return false;
    }

    const QFileInfo fi(localPath);
    if (!fi.exists()) {
        return false;
    }
    const QByteArray utf8Path = fi.absoluteFilePath().toUtf8();
    int rawFd = ::open(utf8Path.constData(), O_RDONLY | O_CLOEXEC);
#ifdef O_PATH
    if (rawFd < 0) {
        rawFd = ::open(utf8Path.constData(), O_PATH | O_CLOEXEC);
    }
#endif
    if (rawFd < 0) {
        return false;
    }

    // QDBusUnixFileDescriptor duplicates rawFd internally; close our descriptor immediately
    QDBusUnixFileDescriptor dbusFd(rawFd);
    ::close(rawFd);
    if (!dbusFd.isValid()) {
        return false;
    }

    QVariantMap options;
    options[QStringLiteral("handle_token")] = nextToken(QStringLiteral("opendir"));

    QDBusMessage call = QDBusMessage::createMethodCall(
        QString::fromLatin1(kPortalService),
        QString::fromLatin1(kPortalPath),
        QStringLiteral("org.freedesktop.portal.OpenURI"),
        QStringLiteral("OpenDirectory"));
    call << parentWindow << QVariant::fromValue(dbusFd) << options;

    QDBusPendingCall pending = bus.asyncCall(call, 2000);
    auto *watcher = new QDBusPendingCallWatcher(pending, this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        QDBusPendingReply<QDBusObjectPath> reply = *w;
        w->deleteLater();
        if (reply.isValid()) {
            emit openDirectoryFinished(true, QString());
        } else {
            emit openDirectoryFinished(false, reply.error().message());
        }
    });
    return true;
#else
    Q_UNUSED(localPath);
    Q_UNUSED(parentWindow);
    return false;
#endif
}

bool PortalAdapter::requestBackground(const QString &reason, bool autostart, const QString &parentWindow) {
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        return false;
    }

    disconnectBgRequest();
    const QString token = nextToken(QStringLiteral("bg"));
    const QString predictedPath = predictRequestPath(token);

    // Subscribe to Request.Response BEFORE asyncCall so fast portal replies never race!
    if (!predictedPath.isEmpty()) {
        m_bgRequestPath = predictedPath;
        bus.connect(
            QString::fromLatin1(kPortalService),
            m_bgRequestPath,
            QString::fromLatin1(kRequestIface),
            QStringLiteral("Response"),
            this,
            SLOT(onBackgroundResponse(uint32_t,QVariantMap)));
    }

    QVariantMap options;
    options[QStringLiteral("handle_token")] = token;
    options[QStringLiteral("reason")] = reason.isEmpty() ? QStringLiteral("Continue audio playback in background") : reason;
    options[QStringLiteral("autostart")] = autostart;

    QDBusMessage call = QDBusMessage::createMethodCall(
        QString::fromLatin1(kPortalService),
        QString::fromLatin1(kPortalPath),
        QStringLiteral("org.freedesktop.portal.Background"),
        QStringLiteral("RequestBackground"));
    call << parentWindow << options;

    QDBusPendingCall pending = bus.asyncCall(call, 2000);
    auto *watcher = new QDBusPendingCallWatcher(pending, this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        QDBusPendingReply<QDBusObjectPath> reply = *w;
        w->deleteLater();
        if (!reply.isValid()) {
            disconnectBgRequest();
            emit backgroundPermissionFinished(false);
            return;
        }
        const QString actualPath = reply.value().path();
        // If Response already arrived via predicted path, m_bgRequestPath is already cleared
        if (!actualPath.isEmpty() && !m_bgRequestPath.isEmpty() && actualPath != m_bgRequestPath) {
            disconnectBgRequest();
            m_bgRequestPath = actualPath;
            QDBusConnection::sessionBus().connect(
                QString::fromLatin1(kPortalService),
                m_bgRequestPath,
                QString::fromLatin1(kRequestIface),
                QStringLiteral("Response"),
                this,
                SLOT(onBackgroundResponse(uint32_t,QVariantMap)));
        }
    });
    return true;
}

void PortalAdapter::onBackgroundResponse(uint32_t response, const QVariantMap &results) {
    disconnectBgRequest();
    const bool granted = (response == 0u) && results.value(QStringLiteral("background"), true).toBool();
    emit backgroundPermissionFinished(granted);
}

bool PortalAdapter::startGlobalShortcutsSession(const QVector<PortalShortcutSpec> &shortcuts,
                                                const QString &parentWindow) {
    if (shortcuts.isEmpty()) return false;
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return false;
    if (m_probed && !m_versions.hasGlobalShortcuts()) return false;

    closeGlobalShortcutsSession();
    m_pendingShortcuts = shortcuts;
    m_shortcutsParentWindow = parentWindow;

    const QString reqToken = nextToken(QStringLiteral("gs_req"));
    const QString predictedPath = predictRequestPath(reqToken);
    if (!predictedPath.isEmpty()) {
        m_shortcutsCreateReqPath = predictedPath;
        bus.connect(
            QString::fromLatin1(kPortalService),
            m_shortcutsCreateReqPath,
            QString::fromLatin1(kRequestIface),
            QStringLiteral("Response"),
            this,
            SLOT(onShortcutsCreateResponse(uint32_t,QVariantMap)));
    }

    QVariantMap options;
    options[QStringLiteral("handle_token")] = reqToken;
    options[QStringLiteral("session_handle_token")] = nextToken(QStringLiteral("gs_sess"));

    QDBusMessage call = QDBusMessage::createMethodCall(
        QString::fromLatin1(kPortalService),
        QString::fromLatin1(kPortalPath),
        QStringLiteral("org.freedesktop.portal.GlobalShortcuts"),
        QStringLiteral("CreateSession"));
    call << options;

    QDBusPendingCall pending = bus.asyncCall(call, 2000);
    auto *watcher = new QDBusPendingCallWatcher(pending, this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        QDBusPendingReply<QDBusObjectPath> reply = *w;
        w->deleteLater();
        if (!reply.isValid()) {
            if (!m_shortcutsCreateReqPath.isEmpty()) {
                QDBusConnection::sessionBus().disconnect(
                    QString::fromLatin1(kPortalService),
                    m_shortcutsCreateReqPath,
                    QString::fromLatin1(kRequestIface),
                    QStringLiteral("Response"),
                    this,
                    SLOT(onShortcutsCreateResponse(uint32_t,QVariantMap)));
                m_shortcutsCreateReqPath.clear();
            }
            emit globalShortcutsReady(false);
            return;
        }
        const QString actualPath = reply.value().path();
        if (!actualPath.isEmpty() && !m_shortcutsCreateReqPath.isEmpty() && actualPath != m_shortcutsCreateReqPath) {
            auto sessBus = QDBusConnection::sessionBus();
            sessBus.disconnect(
                QString::fromLatin1(kPortalService),
                m_shortcutsCreateReqPath,
                QString::fromLatin1(kRequestIface),
                QStringLiteral("Response"),
                this,
                SLOT(onShortcutsCreateResponse(uint32_t,QVariantMap)));
            m_shortcutsCreateReqPath = actualPath;
            sessBus.connect(
                QString::fromLatin1(kPortalService),
                m_shortcutsCreateReqPath,
                QString::fromLatin1(kRequestIface),
                QStringLiteral("Response"),
                this,
                SLOT(onShortcutsCreateResponse(uint32_t,QVariantMap)));
        }
    });
    return true;
}

void PortalAdapter::onShortcutsCreateResponse(uint32_t response, const QVariantMap &results) {
    auto bus = QDBusConnection::sessionBus();
    if (!m_shortcutsCreateReqPath.isEmpty()) {
        bus.disconnect(
            QString::fromLatin1(kPortalService),
            m_shortcutsCreateReqPath,
            QString::fromLatin1(kRequestIface),
            QStringLiteral("Response"),
            this,
            SLOT(onShortcutsCreateResponse(uint32_t,QVariantMap)));
        m_shortcutsCreateReqPath.clear();
    }
    if (response != 0u) {
        emit globalShortcutsReady(false);
        return;
    }

    const QString sessionHandle = results.value(QStringLiteral("session_handle")).toString();
    if (sessionHandle.isEmpty()) {
        emit globalShortcutsReady(false);
        return;
    }
    m_shortcutsSessionHandle = sessionHandle;

    bus.connect(
        QString::fromLatin1(kPortalService),
        QString::fromLatin1(kPortalPath),
        QStringLiteral("org.freedesktop.portal.GlobalShortcuts"),
        QStringLiteral("Activated"),
        this,
        SLOT(onShortcutsActivated(QDBusObjectPath,QString,qulonglong,QVariantMap)));

    QList<DbusShortcutEntry> entries;
    entries.reserve(m_pendingShortcuts.size());
    for (const auto &s : m_pendingShortcuts) {
        QVariantMap opts;
        opts[QStringLiteral("description")] = s.description;
        if (!s.preferredTrigger.isEmpty()) {
            opts[QStringLiteral("preferred_trigger")] = s.preferredTrigger;
        }
        entries.append(DbusShortcutEntry{s.id, opts});
    }

    QVariantMap bindOpts;
    bindOpts[QStringLiteral("handle_token")] = nextToken(QStringLiteral("gs_bind"));

    QDBusMessage bindCall = QDBusMessage::createMethodCall(
        QString::fromLatin1(kPortalService),
        QString::fromLatin1(kPortalPath),
        QStringLiteral("org.freedesktop.portal.GlobalShortcuts"),
        QStringLiteral("BindShortcuts"));
    bindCall << QVariant::fromValue(QDBusObjectPath(m_shortcutsSessionHandle))
             << QVariant::fromValue(entries)
             << m_shortcutsParentWindow
             << bindOpts;

    QDBusPendingCall pending = bus.asyncCall(bindCall, 2000);
    auto *watcher = new QDBusPendingCallWatcher(pending, this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        QDBusPendingReply<QDBusObjectPath> reply = *w;
        w->deleteLater();
        emit globalShortcutsReady(reply.isValid());
    });
}

void PortalAdapter::onShortcutsActivated(const QDBusObjectPath &sessionHandle,
                                         const QString &shortcutId,
                                         qulonglong /*timestamp*/,
                                         const QVariantMap & /*options*/) {
    if (sessionHandle.path() == m_shortcutsSessionHandle && !shortcutId.isEmpty()) {
        emit globalShortcutActivated(shortcutId);
    }
}

void PortalAdapter::closeGlobalShortcutsSession() {
    auto bus = QDBusConnection::sessionBus();
    if (!m_shortcutsCreateReqPath.isEmpty()) {
        bus.disconnect(
            QString::fromLatin1(kPortalService),
            m_shortcutsCreateReqPath,
            QString::fromLatin1(kRequestIface),
            QStringLiteral("Response"),
            this,
            SLOT(onShortcutsCreateResponse(uint32_t,QVariantMap)));
        m_shortcutsCreateReqPath.clear();
    }
    if (!m_shortcutsSessionHandle.isEmpty()) {
        bus.disconnect(
            QString::fromLatin1(kPortalService),
            QString::fromLatin1(kPortalPath),
            QStringLiteral("org.freedesktop.portal.GlobalShortcuts"),
            QStringLiteral("Activated"),
            this,
            SLOT(onShortcutsActivated(QDBusObjectPath,QString,qulonglong,QVariantMap)));
        if (bus.isConnected()) {
            QDBusMessage closeCall = QDBusMessage::createMethodCall(
                QString::fromLatin1(kPortalService),
                m_shortcutsSessionHandle,
                QString::fromLatin1(kSessionIface),
                QStringLiteral("Close"));
            bus.asyncCall(closeCall);
        }
        m_shortcutsSessionHandle.clear();
    }
}

} // namespace luma
