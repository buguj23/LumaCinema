#pragma once

#include "core/QmlSingletonSupport.hpp"
#include "core/UrlSanitizer.hpp"
#include "platform/PortalAdapter.hpp"

#include <QClipboard>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHash>
#include <QImage>
#include <QObject>
#include <QPixmapCache>
#include <QPointer>
#include <QQuickItem>
#include <QQuickItemGrabResult>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QStyleHints>
#include <QThreadPool>
#include <QUrl>

#include <atomic>
#include <memory>

namespace luma {

// Lightweight desktop integration helper exposed to QML as `Desktop`:
// - Clipboard copy (text + grabbed QQuickItem PNG for Cinema Ticket sharing)
// - Save QQuickItem as high-DPI PNG (Ticket PNG export)
// - Reveal file/folder in system file manager:
//     * Sandboxed (Flatpak / Snap): `org.freedesktop.portal.OpenURI.OpenDirectory` via PortalAdapter
//     * Native packages: `org.freedesktop.FileManager1.ShowItems` -> `QDesktopServices` fallback
// - Live system light/dark colorScheme tracking (for `theme: system`)
// - Non-blocking cached fileRevision() for artwork URL cache keys (async stat off GUI thread)
// - Bounded QPixmapCache / QML_PIXMAP_CACHE_SIZE startup sizing & route-transition trimming
class DesktopBridge : public QObject {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(Desktop)
    Q_PROPERTY(bool systemDark READ systemDark NOTIFY systemDarkChanged)
    Q_PROPERTY(bool isWayland READ isWayland CONSTANT)
    Q_PROPERTY(QString displayServer READ displayServer CONSTANT)
    Q_PROPERTY(QString defaultVideosDir READ defaultVideosDir CONSTANT)
    Q_PROPERTY(int artworkColorGeneration READ artworkColorGeneration NOTIFY artworkColorGenerationChanged)

public:
    static constexpr int kMinPixmapCacheLimitKiB = 32 * 1024;
    static constexpr int kMaxPixmapCacheLimitKiB = 64 * 1024;
    static constexpr int kMaxRevisionCacheEntries = 4096;
    static constexpr qint64 kRevisionTtlMs = 30000;

    LUMA_QML_SINGLETON_INSTANCE(DesktopBridge)
    explicit DesktopBridge(QObject *parent = nullptr);
    ~DesktopBridge() override;

    static int computePixmapCacheLimitKiB(double dpr);
    static int configurePixmapCacheLimit(double dpr);

    // Optional Wave 2B injection of the shared PortalAdapter & sandbox state from CapabilityProbe.
    void setPortalAdapter(PortalAdapter *portal, bool sandboxed) {
        m_portal = portal;
        m_sandboxed = sandboxed;
    }

    void setWindow(QQuickWindow *window) {
        m_window = window;
    }

    bool systemDark() const { return m_systemDark; }
    int artworkColorGeneration() const { return m_artworkColorGeneration; }
    Q_INVOKABLE void setArtworkColorTarget(bool displayP3) {
        if (m_artworkColorP3 == displayP3 && m_artworkColorGeneration > 0) return;
        m_artworkColorP3 = displayP3;
        ++m_artworkColorGeneration;
        emit artworkColorGenerationChanged();
    }

    // Immediate non-blocking cache-busting revision for image://rounded URLs.
    // Never performs synchronous QFileInfo disk stats on the GUI thread; schedules
    // background stat refreshes and emits fileRevisionChanged(path, revision) on change.
    Q_INVOKABLE QString fileRevision(const QString &path);
    Q_INVOKABLE void invalidateFileRevision(const QString &path);
    Q_INVOKABLE void refreshCachedFileRevisions();
    Q_INVOKABLE void trimPixmapCache();

    // Testing/diagnostics helper: waits for queued background stat tasks (never called from QML).
    void waitForPendingFileRevisions(int timeoutMs = 2000);
    bool hasPendingFileRevisions() const;
    bool isWayland() const {
        return QGuiApplication::platformName().contains(QStringLiteral("wayland"), Qt::CaseInsensitive);
    }
    QString displayServer() const {
        return isWayland() ? QStringLiteral("Wayland") : QStringLiteral("X11");
    }
    QString defaultVideosDir() const {
        const QString movies = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
        if (!movies.isEmpty() && QDir(movies).exists()) return movies;
        const QString home = QDir::homePath();
        for (const QString &cand : {QStringLiteral("/视频"), QStringLiteral("/Videos")}) {
            if (QDir(home + cand).exists()) return home + cand;
        }
        return home;
    }

    Q_INVOKABLE QString picturesDir() const {
        const QString pics = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
        if (!pics.isEmpty() && QDir(pics).exists()) return pics;
        const QString home = QDir::homePath();
        for (const QString &cand : {QStringLiteral("/图片"), QStringLiteral("/Pictures")}) {
            if (QDir(home + cand).exists()) return home + cand;
        }
        return home;
    }

    static QString sanitizeFileBaseName(const QString &baseName) {
        return UrlSanitizer::sanitizeFileBaseName(baseName);
    }

    Q_INVOKABLE void copyText(const QString &text, const QString &toast = QString()) {
        if (auto *cb = QGuiApplication::clipboard()) {
            cb->setText(text);
            if (!toast.isEmpty()) {
                emit actionMessage(toast, false);
            }
        }
    }

    Q_INVOKABLE void revealInFileManager(const QString &path) {
        if (path.trimmed().isEmpty() || path.contains(QStringLiteral("://"))) return;
        QFileInfo fi(path);
        const QString dirPath = fi.isDir() ? fi.absoluteFilePath() : fi.absolutePath();

        // Sandboxed sessions (Flatpak/Snap): route via org.freedesktop.portal.OpenURI.OpenDirectory
        // (avoids calling host org.freedesktop.FileManager1 which is blocked inside sandboxes).
        if (m_sandboxed) {
            PortalAdapter *portal = ensurePortalAdapter();
            if (portal && portal->openDirectory(fi.absoluteFilePath())) {
                return;
            }
            if (!dirPath.isEmpty()) {
                QDesktopServices::openUrl(QUrl::fromLocalFile(dirPath));
            }
            return;
        }

        if (fi.isFile()) {
            // Native packages: freedesktop.org FileManager1.ShowItems highlights the exact file in Dolphin/Nautilus/Thunar;
            // asynchronously verify D-Bus reply and reliably fall back to xdg-open on minimal WMs (Hyprland/Sway)!
            auto bus = QDBusConnection::sessionBus();
            if (bus.isConnected()) {
                QDBusMessage call = QDBusMessage::createMethodCall(
                    QStringLiteral("org.freedesktop.FileManager1"),
                    QStringLiteral("/org/freedesktop/FileManager1"),
                    QStringLiteral("org.freedesktop.FileManager1"),
                    QStringLiteral("ShowItems"));
                call << QStringList{QUrl::fromLocalFile(fi.absoluteFilePath()).toString()}
                     << QString();
                QDBusPendingCall pending = bus.asyncCall(call);
                auto *watcher = new QDBusPendingCallWatcher(pending, this);
                connect(watcher, &QDBusPendingCallWatcher::finished, this, [dirPath](QDBusPendingCallWatcher *w) {
                    if (w->isError() && !dirPath.isEmpty()) {
                        QDesktopServices::openUrl(QUrl::fromLocalFile(dirPath));
                    }
                    w->deleteLater();
                });
                return;
            }
        }
        if (!dirPath.isEmpty()) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(dirPath));
        }
    }

    Q_INVOKABLE void exportItemToPng(QQuickItem *item, const QString &baseName, bool alsoCopyClipboard = false) {
        if (!item) return;
        const QSize targetSize(std::max(1, static_cast<int>(item->width() * 2.0)),
                               std::max(1, static_cast<int>(item->height() * 2.0)));
        auto result = item->grabToImage(targetSize);
        if (!result) return;
        connect(result.data(), &QQuickItemGrabResult::ready, this, [this, result, baseName, alsoCopyClipboard]() {
            const QImage img = result->image();
            if (img.isNull()) {
                emit actionMessage(QStringLiteral("导出图片失败"), true);
                emit itemGrabFinished();
                return;
            }
            if (alsoCopyClipboard && QGuiApplication::clipboard()) {
                QGuiApplication::clipboard()->setImage(img);
            }
            const QString picDir = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation)
                                   + QStringLiteral("/LumaCinema/Tickets");
            QDir().mkpath(picDir);
            const QString safe = sanitizeFileBaseName(baseName);
            const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"));
            const QString outPath = picDir + QStringLiteral("/%1_%2.png").arg(safe, stamp);
            if (img.save(outPath, "PNG")) {
                emit actionMessage(
                    alsoCopyClipboard
                        ? QStringLiteral("票根已导出至 %1 并复制到剪贴板").arg(QFileInfo(outPath).fileName())
                        : QStringLiteral("高清票根已保存至 %1").arg(QFileInfo(outPath).fileName()),
                    false);
            } else {
                emit actionMessage(QStringLiteral("保存票根图片失败"), true);
            }
            emit itemGrabFinished();
        }, Qt::SingleShotConnection);
    }

    Q_INVOKABLE void copyItemImage(QQuickItem *item) {
        if (!item) return;
        const QSize targetSize(std::max(1, static_cast<int>(item->width() * 2.0)),
                               std::max(1, static_cast<int>(item->height() * 2.0)));
        auto result = item->grabToImage(targetSize);
        if (!result) return;
        connect(result.data(), &QQuickItemGrabResult::ready, this, [this, result]() {
            const QImage img = result->image();
            if (!img.isNull() && QGuiApplication::clipboard()) {
                QGuiApplication::clipboard()->setImage(img);
                emit actionMessage(QStringLiteral("高清票根已复制到剪贴板"), false);
            } else {
                emit actionMessage(QStringLiteral("复制票根图片失败"), true);
            }
            emit itemGrabFinished();
        }, Qt::SingleShotConnection);
    }

signals:
    void systemDarkChanged();
    void artworkColorGenerationChanged();
    void fileRevisionChanged(const QString &path, const QString &revision);
    void actionMessage(const QString &msg, bool isError);
    void itemGrabFinished();

private:
    struct CachedFileRevision {
        QString token = QStringLiteral("0");
        QString diskSignature;
        qint64 lastCheckedMs = 0;
        bool hasStat = false;
        bool pending = false;
        bool dirty = false;
    };

    void evictRevisionCacheIfNeeded();
    void scheduleAsyncStat(const QString &path);
    void applyAsyncStatResult(const QString &path, const QString &diskSig);

    PortalAdapter *ensurePortalAdapter() {
        if (!m_portal) {
            m_ownedPortal = new PortalAdapter(this);
            m_portal = m_ownedPortal;
        }
        return m_portal;
    }

    QPointer<PortalAdapter> m_portal;
    QPointer<QQuickWindow> m_window;
    PortalAdapter *m_ownedPortal = nullptr;
    bool m_sandboxed = false;
    bool m_systemDark = false;
    bool m_artworkColorP3 = false;
    int m_artworkColorGeneration = 0;
    QElapsedTimer m_clock;
    QHash<QString, CachedFileRevision> m_fileRevisionCache;
    QThreadPool m_statPool;
    std::shared_ptr<std::atomic<bool>> m_shuttingDown;
};

} // namespace luma
