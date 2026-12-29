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
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QObject>
#include <QPointer>
#include <QQuickItem>
#include <QQuickItemGrabResult>
#include <QStandardPaths>
#include <QStyleHints>
#include <QUrl>

namespace luma {

// Lightweight desktop integration helper exposed to QML as `Desktop`:
// - Clipboard copy (text + grabbed QQuickItem PNG for Cinema Ticket sharing)
// - Save QQuickItem as high-DPI PNG (Ticket PNG export)
// - Reveal file/folder in system file manager:
//     * Sandboxed (Flatpak / Snap): `org.freedesktop.portal.OpenURI.OpenDirectory` via PortalAdapter
//     * Native packages: `org.freedesktop.FileManager1.ShowItems` -> `QDesktopServices` fallback
// - Live system light/dark colorScheme tracking (for `theme: system`)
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
    LUMA_QML_SINGLETON_INSTANCE(DesktopBridge)
    explicit DesktopBridge(QObject *parent) : QObject(parent) {
        m_sandboxed = QFileInfo::exists(QStringLiteral("/.flatpak-info"))
                   || !qEnvironmentVariableIsEmpty("FLATPAK_ID")
                   || !qEnvironmentVariableIsEmpty("SNAP");
        if (auto *hints = QGuiApplication::styleHints()) {
            m_systemDark = (hints->colorScheme() == Qt::ColorScheme::Dark);
            connect(hints, &QStyleHints::colorSchemeChanged, this, [this](Qt::ColorScheme scheme) {
                const bool dark = (scheme == Qt::ColorScheme::Dark);
                if (m_systemDark != dark) {
                    m_systemDark = dark;
                    emit systemDarkChanged();
                }
            });
        }
    }

    // Optional Wave 2B injection of the shared PortalAdapter & sandbox state from CapabilityProbe.
    void setPortalAdapter(PortalAdapter *portal, bool sandboxed) {
        m_portal = portal;
        m_sandboxed = sandboxed;
    }

    bool systemDark() const { return m_systemDark; }
    int artworkColorGeneration() const { return m_artworkColorGeneration; }
    void setArtworkColorTarget(bool displayP3) {
        if (m_artworkColorP3 == displayP3 && m_artworkColorGeneration > 0) return;
        m_artworkColorP3 = displayP3;
        ++m_artworkColorGeneration;
        emit artworkColorGenerationChanged();
    }
    // Cache-busting revision for image://rounded URLs; changes when the file is replaced.
    Q_INVOKABLE QString fileRevision(const QString &path) const {
        const QFileInfo fi(path);
        if (!fi.exists()) return QStringLiteral("0");
        return QString::number(fi.lastModified().toMSecsSinceEpoch())
             + QLatin1Char('-') + QString::number(fi.size());
    }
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
    void actionMessage(const QString &msg, bool isError);
    void itemGrabFinished();

private:
    PortalAdapter *ensurePortalAdapter() {
        if (!m_portal) {
            m_ownedPortal = new PortalAdapter(this);
            m_portal = m_ownedPortal;
        }
        return m_portal;
    }

    QPointer<PortalAdapter> m_portal;
    PortalAdapter *m_ownedPortal = nullptr;
    bool m_sandboxed = false;
    bool m_systemDark = false;
    bool m_artworkColorP3 = false;
    int m_artworkColorGeneration = 0;
};

} // namespace luma
