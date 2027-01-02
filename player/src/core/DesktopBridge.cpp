#include "core/DesktopBridge.hpp"

#include <QMetaObject>
#include <QRunnable>

#include <algorithm>
#include <cmath>

namespace luma {

namespace {

QString computeDiskSignature(const QString &path) {
    const QFileInfo fi(path);
    if (!fi.exists()) {
        return QStringLiteral("0");
    }
    return QString::number(fi.lastModified().toMSecsSinceEpoch())
         + QLatin1Char('-')
         + QString::number(fi.size());
}

} // namespace

DesktopBridge::DesktopBridge(QObject *parent)
    : QObject(parent),
      m_shuttingDown(std::make_shared<std::atomic<bool>>(false)) {
    m_clock.start();
    m_statPool.setMaxThreadCount(1);
    m_statPool.setExpiryTimeout(15000);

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

DesktopBridge::~DesktopBridge() {
    if (m_shuttingDown) {
        m_shuttingDown->store(true, std::memory_order_release);
    }
    m_statPool.clear();
    m_statPool.waitForDone(2000);
}

int DesktopBridge::computePixmapCacheLimitKiB(double dpr) {
    const double clampedDpr = (dpr > 0.0 && std::isfinite(dpr)) ? std::clamp(dpr, 1.0, 2.0) : 1.0;
    const int limitKiB = static_cast<int>(std::lround(static_cast<double>(kMinPixmapCacheLimitKiB) * clampedDpr));
    return std::clamp(limitKiB, kMinPixmapCacheLimitKiB, kMaxPixmapCacheLimitKiB);
}

int DesktopBridge::configurePixmapCacheLimit(double dpr) {
    const int limitKiB = computePixmapCacheLimitKiB(dpr);
    QPixmapCache::setCacheLimit(limitKiB);
    if (qEnvironmentVariableIsEmpty("QML_PIXMAP_CACHE_SIZE")) {
        const qint64 limitBytes = static_cast<qint64>(limitKiB) * 1024;
        qputenv("QML_PIXMAP_CACHE_SIZE", QByteArray::number(limitBytes));
    }
    return limitKiB;
}

void DesktopBridge::trimPixmapCache() {
    QPixmapCache::clear();
    if (m_window) {
        m_window->releaseResources();
    }
}

QString DesktopBridge::fileRevision(const QString &path) {
    if (path.isEmpty()) {
        return QStringLiteral("0");
    }

    const qint64 nowMs = m_clock.elapsed();
    auto it = m_fileRevisionCache.find(path);
    if (it == m_fileRevisionCache.end()) {
        evictRevisionCacheIfNeeded();
        CachedFileRevision entry;
        entry.token = QStringLiteral("0");
        entry.lastCheckedMs = 0;
        entry.hasStat = false;
        entry.pending = true;
        entry.dirty = false;
        m_fileRevisionCache.insert(path, entry);
        scheduleAsyncStat(path);
        return entry.token;
    }

    const bool stale = it->hasStat && (nowMs - it->lastCheckedMs >= kRevisionTtlMs);
    if (stale && !it->pending) {
        it->pending = true;
        it->dirty = false;
        scheduleAsyncStat(path);
    }
    return it->token;
}

void DesktopBridge::invalidateFileRevision(const QString &path) {
    if (path.isEmpty()) {
        return;
    }
    auto it = m_fileRevisionCache.find(path);
    if (it == m_fileRevisionCache.end()) {
        evictRevisionCacheIfNeeded();
        CachedFileRevision entry;
        entry.token = QStringLiteral("0");
        entry.pending = true;
        m_fileRevisionCache.insert(path, entry);
        scheduleAsyncStat(path);
        return;
    }

    if (it->pending) {
        it->dirty = true;
    } else {
        it->pending = true;
        it->dirty = false;
        scheduleAsyncStat(path);
    }
}

void DesktopBridge::refreshCachedFileRevisions() {
    if (m_fileRevisionCache.isEmpty()) {
        return;
    }
    const QStringList paths = m_fileRevisionCache.keys();
    for (const QString &path : paths) {
        invalidateFileRevision(path);
    }
}

void DesktopBridge::waitForPendingFileRevisions(int timeoutMs) {
    m_statPool.waitForDone(timeoutMs);
}

bool DesktopBridge::hasPendingFileRevisions() const {
    for (auto it = m_fileRevisionCache.cbegin(); it != m_fileRevisionCache.cend(); ++it) {
        if (it->pending) {
            return true;
        }
    }
    return false;
}

void DesktopBridge::evictRevisionCacheIfNeeded() {
    if (m_fileRevisionCache.size() < kMaxRevisionCacheEntries) {
        return;
    }
    int removed = 0;
    const int targetRemove = kMaxRevisionCacheEntries / 4;
    for (auto it = m_fileRevisionCache.begin(); it != m_fileRevisionCache.end() && removed < targetRemove;) {
        if (!it->pending) {
            it = m_fileRevisionCache.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
}

void DesktopBridge::scheduleAsyncStat(const QString &path) {
    if (!m_shuttingDown || m_shuttingDown->load(std::memory_order_acquire)) {
        return;
    }
    QPointer<DesktopBridge> self(this);
    auto shuttingDown = m_shuttingDown;
    m_statPool.start([self, shuttingDown, path]() {
        if (shuttingDown->load(std::memory_order_acquire)) {
            return;
        }
        const QString diskSig = computeDiskSignature(path);
        if (shuttingDown->load(std::memory_order_acquire) || !self) {
            return;
        }
        QMetaObject::invokeMethod(
            self.data(),
            [self, shuttingDown, path, diskSig]() {
                if (!self || shuttingDown->load(std::memory_order_acquire)) {
                    return;
                }
                self->applyAsyncStatResult(path, diskSig);
            },
            Qt::QueuedConnection);
    });
}

void DesktopBridge::applyAsyncStatResult(const QString &path, const QString &diskSig) {
    auto it = m_fileRevisionCache.find(path);
    if (it == m_fileRevisionCache.end()) {
        return;
    }

    it->pending = false;
    it->lastCheckedMs = m_clock.elapsed();

    bool changed = false;
    if (!it->hasStat) {
        // Initial population: record baseline disk signature without bumping token
        // so first-load artwork is not double-decoded.
        it->diskSignature = diskSig;
        it->hasStat = true;
    } else if (it->diskSignature != diskSig) {
        it->diskSignature = diskSig;
        it->token = diskSig;
        changed = true;
    }

    const bool rescan = it->dirty;
    it->dirty = false;
    if (rescan) {
        it->pending = true;
        scheduleAsyncStat(path);
    }

    if (changed) {
        emit fileRevisionChanged(path, it->token);
    }
}

} // namespace luma
