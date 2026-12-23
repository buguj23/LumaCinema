#pragma once

#include <QClipboard>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QObject>
#include <QQuickItem>
#include <QQuickItemGrabResult>
#include <QStandardPaths>
#include <QStyleHints>
#include <QUrl>

namespace luma {

// Lightweight desktop integration helper exposed to QML as `desktop`:
// - Clipboard copy (text + grabbed QQuickItem PNG for Cinema Ticket sharing)
// - Save QQuickItem as high-DPI PNG (Ticket PNG export)
// - Reveal file/folder in system file manager (Dolphin/Nautilus via xdg-open)
// - Live system light/dark colorScheme tracking (for `theme: system`)
class DesktopBridge : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool systemDark READ systemDark NOTIFY systemDarkChanged)

public:
    explicit DesktopBridge(QObject *parent = nullptr) : QObject(parent) {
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

    bool systemDark() const { return m_systemDark; }

    Q_INVOKABLE void copyText(const QString &text) const {
        if (auto *cb = QGuiApplication::clipboard()) {
            cb->setText(text);
        }
    }

    Q_INVOKABLE void revealInFileManager(const QString &path) const {
        if (path.trimmed().isEmpty() || path.contains(QStringLiteral("://"))) return;
        QFileInfo fi(path);
        const QString dirPath = fi.isDir() ? fi.absoluteFilePath() : fi.absolutePath();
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
                return;
            }
            if (alsoCopyClipboard && QGuiApplication::clipboard()) {
                QGuiApplication::clipboard()->setImage(img);
            }
            const QString picDir = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation)
                                   + QStringLiteral("/LumaCinema/Tickets");
            QDir().mkpath(picDir);
            QString safe = baseName;
            safe.replace(QLatin1Char('/'), QLatin1Char('_'));
            safe.replace(QLatin1Char(' '), QLatin1Char('_'));
            if (safe.isEmpty()) safe = QStringLiteral("ticket");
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
        });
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
        });
    }

signals:
    void systemDarkChanged();
    void actionMessage(const QString &msg, bool isError);

private:
    bool m_systemDark = false;
};

} // namespace luma
