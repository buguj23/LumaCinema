#include "core/HomeLibraryFilterModel.hpp"

#include "core/MediaLibraryModel.hpp"

#include <QVariantList>

namespace luma {

HomeLibraryFilterModel::HomeLibraryFilterModel(QObject *parent)
    : QSortFilterProxyModel(parent) {
    setDynamicSortFilter(true);

    connect(this, &QAbstractItemModel::rowsInserted, this, &HomeLibraryFilterModel::emitCountIfChanged);
    connect(this, &QAbstractItemModel::rowsRemoved, this, &HomeLibraryFilterModel::emitCountIfChanged);
    connect(this, &QAbstractItemModel::modelReset, this, &HomeLibraryFilterModel::emitCountIfChanged);
    connect(this, &QAbstractItemModel::layoutChanged, this, &HomeLibraryFilterModel::emitCountIfChanged);
}

void HomeLibraryFilterModel::setSourceModel(QAbstractItemModel *sourceModel) {
    if (this->sourceModel() == sourceModel) return;
    QSortFilterProxyModel::setSourceModel(sourceModel);
    emitCountIfChanged();
}

void HomeLibraryFilterModel::setFolderFilter(const QString &folder) {
    if (m_folderFilter == folder) return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    beginFilterChange();
    m_folderFilter = folder;
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
    m_folderFilter = folder;
    invalidateFilter();
#endif
    emit folderFilterChanged();
    emitCountIfChanged();
}

void HomeLibraryFilterModel::setSearchQuery(const QString &query) {
    if (m_searchQuery == query) return;
    const QString trimmed = query.trimmed();
    const bool filterChanged = (m_trimmedSearchQuery != trimmed);
    m_searchQuery = query;
    if (filterChanged) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
        beginFilterChange();
        m_trimmedSearchQuery = trimmed;
        endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
        m_trimmedSearchQuery = trimmed;
        invalidateFilter();
#endif
    }
    emit searchQueryChanged();
    if (filterChanged) {
        emitCountIfChanged();
    }
}

void HomeLibraryFilterModel::setActiveFilter(const QString &filter) {
    if (m_activeFilter == filter) return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    beginFilterChange();
    m_activeFilter = filter;
    endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
    m_activeFilter = filter;
    invalidateFilter();
#endif
    emit activeFilterChanged();
    emitCountIfChanged();
}

QVariantMap HomeLibraryFilterModel::itemAt(int row) const {
    if (row < 0 || row >= rowCount()) {
        return {};
    }
    const QModelIndex proxyIdx = index(row, 0);
    if (!proxyIdx.isValid()) {
        return {};
    }
    return data(proxyIdx, MediaLibraryModel::ItemDataRole).toMap();
}

bool HomeLibraryFilterModel::isAudioContainer(const QString &container) {
    const QString low = container.toLower();
    return low == QLatin1String("flac") ||
           low == QLatin1String("wav") ||
           low == QLatin1String("mp3") ||
           low == QLatin1String("aac") ||
           low == QLatin1String("m4a") ||
           low == QLatin1String("ogg");
}

bool HomeLibraryFilterModel::matchesActiveFilter(const QVariantMap &item) const {
    if (m_activeFilter == QLatin1String("all")) {
        return true;
    }
    if (m_activeFilter == QLatin1String("4k")) {
        const QVariantList badges = item.value(QStringLiteral("badges")).toList();
        for (const QVariant &badgeVar : badges) {
            const QString badge = badgeVar.toString();
            if (badge.contains(QLatin1String("4K"), Qt::CaseInsensitive) ||
                badge.contains(QLatin1String("HDR"), Qt::CaseInsensitive) ||
                badge.contains(QLatin1String("DV"), Qt::CaseInsensitive) ||
                badge.contains(QLatin1String("2160"), Qt::CaseInsensitive)) {
                return true;
            }
        }
        return false;
    }
    if (m_activeFilter == QLatin1String("series")) {
        return item.value(QStringLiteral("episodeCount")).toInt() > 1;
    }
    if (m_activeFilter == QLatin1String("unwatched")) {
        return !item.value(QStringLiteral("isWatched")).toBool() &&
               item.value(QStringLiteral("resumeSec")).toDouble() < 2.0;
    }
    if (m_activeFilter == QLatin1String("favorites")) {
        return item.value(QStringLiteral("isFavorite")).toBool();
    }
    return true;
}

bool HomeLibraryFilterModel::filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const {
    const QAbstractItemModel *src = sourceModel();
    if (!src) {
        return false;
    }
    const QModelIndex srcIdx = src->index(sourceRow, 0, sourceParent);
    if (!srcIdx.isValid()) {
        return false;
    }

    const QVariant rawItem = src->data(srcIdx, MediaLibraryModel::ItemDataRole);
    if (!rawItem.isValid() || rawItem.isNull()) {
        return false;
    }
    const QVariantMap item = rawItem.toMap();
    if (item.isEmpty()) {
        return false;
    }

    if (item.value(QStringLiteral("isExtra")).toBool()) {
        return false;
    }
    if (isAudioContainer(item.value(QStringLiteral("container")).toString())) {
        return false;
    }

    if (!m_folderFilter.isEmpty()) {
        const QString path = item.value(QStringLiteral("path")).toString();
        if (!path.startsWith(m_folderFilter)) {
            return false;
        }
    }

    if (!m_trimmedSearchQuery.isEmpty()) {
        const QString title = item.value(QStringLiteral("title")).toString();
        if (!title.contains(m_trimmedSearchQuery, Qt::CaseInsensitive)) {
            return false;
        }
    }

    return matchesActiveFilter(item);
}

void HomeLibraryFilterModel::emitCountIfChanged() {
    const int current = rowCount();
    if (current != m_lastCount) {
        m_lastCount = current;
        emit countChanged();
    }
}

} // namespace luma
