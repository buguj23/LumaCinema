#pragma once

#include "platform/CapabilityProbe.hpp"

#include <QDBusObjectPath>
#include <QJsonObject>
#include <QMetaType>
#include <QObject>
#include <QString>
#include <QVariantMap>
#include <QVector>
#include <cstdint>

namespace luma {

struct PortalShortcutSpec {
    QString id;                  // e.g. "play-pause", "next", "previous", "stop"
    QString description;         // Human-readable label shown in compositor shortcut dialog
    QString preferredTrigger;    // XDG shortcut trigger hint, e.g. "XF86AudioPlay"
};

struct PortalVersionInfo {
    bool busConnected = false;
    bool portalServiceAvailable = false;
    uint32_t inhibitVersion = 0;
    uint32_t openUriVersion = 0;
    uint32_t globalShortcutsVersion = 0;
    uint32_t backgroundVersion = 0;
    uint32_t fileChooserVersion = 0;
    uint32_t secretVersion = 0;

    bool hasInhibit() const { return inhibitVersion > 0; }
    bool hasOpenUri() const { return openUriVersion > 0; }
    bool hasGlobalShortcuts() const { return globalShortcutsVersion > 0; }
    bool hasBackground() const { return backgroundVersion > 0; }
    bool hasFileChooser() const { return fileChooserVersion > 0; }
    bool hasSecret() const { return secretVersion > 0; }

    QJsonObject toJson() const {
        return QJsonObject{
            {QStringLiteral("available"), portalServiceAvailable},
            {QStringLiteral("inhibit"), static_cast<qint64>(inhibitVersion)},
            {QStringLiteral("openUri"), static_cast<qint64>(openUriVersion)},
            {QStringLiteral("globalShortcuts"), static_cast<qint64>(globalShortcutsVersion)},
            {QStringLiteral("background"), static_cast<qint64>(backgroundVersion)},
            {QStringLiteral("fileChooser"), static_cast<qint64>(fileChooserVersion)},
            {QStringLiteral("secret"), static_cast<qint64>(secretVersion)},
        };
    }
};

// Clean Qt6 D-Bus adapter for XDG Desktop Portals (`org.freedesktop.portal.Desktop`):
// - `org.freedesktop.portal.Inhibit` (sandbox-safe screen-idle & suspend inhibition)
// - `org.freedesktop.portal.OpenURI.OpenDirectory` (O_PATH FD sandbox-safe reveal in file manager)
// - `org.freedesktop.portal.GlobalShortcuts` (Wayland background media hotkeys)
// - `org.freedesktop.portal.Background` (sandbox background audio permission)
// Note: `FileChooser` continues to use Qt6's built-in `xdgdesktopportal` platform theme directly.
// All calls gracefully no-op when session bus or specific portal backend is absent.
class PortalAdapter : public QObject {
    Q_OBJECT

public:
    static constexpr uint32_t kInhibitLogout = 1u;
    static constexpr uint32_t kInhibitUserSwitch = 2u;
    static constexpr uint32_t kInhibitSuspend = 4u;
    static constexpr uint32_t kInhibitIdle = 8u;

    explicit PortalAdapter(QObject *parent = nullptr);
    ~PortalAdapter() override;

    // Probes and caches available portal interface versions (bounded non-hanging D-Bus calls).
    PortalVersionInfo probeVersions(int timeoutMs = 250);
    // Resolves portal versions synchronously if called before post-paint async seeding completes.
    const PortalVersionInfo &ensureProbed(int timeoutMs = 150) {
        if (!m_probed) {
            probeVersions(timeoutMs);
        }
        return m_versions;
    }
    // Seeds cached portal versions from shared CapabilityProbe::probeEnvironment() or async post-paint probe.
    void seedFromCapabilities(const PortalCapabilities &caps) {
        m_versions.busConnected = caps.sessionDbusAvailable;
        m_versions.portalServiceAvailable = caps.desktopPortalAvailable;
        m_versions.inhibitVersion = caps.inhibitVersion;
        m_versions.openUriVersion = caps.openUriVersion;
        m_versions.globalShortcutsVersion = caps.globalShortcutsVersion;
        m_versions.backgroundVersion = caps.backgroundVersion;
        m_versions.fileChooserVersion = caps.fileChooserVersion;
        m_versions.secretVersion = caps.secretVersion;
        m_probed = true;
        emit versionsProbed(m_versions);
    }
    const PortalVersionInfo &versions() const { return m_versions; }
    bool isProbed() const { return m_probed; }

    // --- Inhibit Portal ---
    // Requests idle/suspend inhibition asynchronously; emits inhibitStateChanged(true) on success.
    // Returns true if the D-Bus request was dispatched (or already active).
    bool requestInhibit(uint32_t flags, const QString &reason, const QString &parentWindow = QString());
    void releaseInhibit(bool blocking = false);
    bool inhibitActive() const { return !m_activeInhibitHandle.isEmpty(); }
    bool inhibitInFlight() const { return m_inhibitInFlight; }

    // --- OpenURI Portal ---
    // Opens parent directory highlighting `localPath` via FD (works inside Flatpak!).
    bool openDirectory(const QString &localPath, const QString &parentWindow = QString());

    // --- Background Portal ---
    bool requestBackground(const QString &reason,
                           bool autostart = false,
                           const QString &parentWindow = QString());

    // --- GlobalShortcuts Portal ---
    bool startGlobalShortcutsSession(const QVector<PortalShortcutSpec> &shortcuts,
                                     const QString &parentWindow = QString());
    void closeGlobalShortcutsSession();
    bool globalShortcutsActive() const { return !m_shortcutsSessionHandle.isEmpty(); }

    QJsonObject toJson() const { return m_versions.toJson(); }

signals:
    void versionsProbed(const luma::PortalVersionInfo &versions);
    void inhibitStateChanged(bool active);
    void inhibitFailed(const QString &error);
    void openDirectoryFinished(bool ok, const QString &error);
    void backgroundPermissionFinished(bool granted);
    void globalShortcutsReady(bool ok);
    void globalShortcutActivated(const QString &shortcutId);

private slots:
    void onBackgroundResponse(uint32_t response, const QVariantMap &results);
    void onShortcutsCreateResponse(uint32_t response, const QVariantMap &results);
    void onShortcutsActivated(const QDBusObjectPath &sessionHandle,
                              const QString &shortcutId,
                              qulonglong timestamp,
                              const QVariantMap &options);

private:
    static uint32_t queryInterfaceVersion(const QString &iface, int timeoutMs);
    static QString predictRequestPath(const QString &handleToken);
    QString nextToken(const QString &prefix);
    void sendRequestClose(const QString &requestPath, bool blocking);
    void disconnectBgRequest();

    PortalVersionInfo m_versions;
    bool m_probed = false;
    uint64_t m_tokenSeq = 0;

    bool m_wantInhibit = false;
    bool m_inhibitInFlight = false;
    QString m_activeInhibitHandle;

    QString m_bgRequestPath;

    QString m_shortcutsCreateReqPath;
    QString m_shortcutsSessionHandle;
    QString m_shortcutsParentWindow;
    QVector<PortalShortcutSpec> m_pendingShortcuts;
};

} // namespace luma

Q_DECLARE_METATYPE(luma::PortalVersionInfo)
