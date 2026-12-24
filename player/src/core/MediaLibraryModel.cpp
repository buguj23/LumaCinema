#include "core/MediaLibraryModel.hpp"

#include <QDateTime>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>
#include <algorithm>
#include <cmath>
#include <utility>

namespace luma {

MediaLibraryModel::MediaLibraryModel(QObject *parent)
    : QAbstractListModel(parent) {}

int MediaLibraryModel::rowCount(const QModelIndex &parent) const {
    if (parent.isValid()) return 0;
    return static_cast<int>(m_displayItems.size());
}

QVariant MediaLibraryModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_displayItems.size()) {
        return {};
    }
    const QVariantMap item = m_displayItems[index.row()].toMap();
    switch (role) {
    case ItemDataRole:
        return item;
    case PathRole:
        return item.value(QStringLiteral("path"));
    case TitleRole:
        return item.value(QStringLiteral("title"));
    case IsFavoriteRole:
        return item.value(QStringLiteral("isFavorite"));
    case IsWatchedRole:
        return item.value(QStringLiteral("isWatched"));
    case ProgressRole:
        return item.value(QStringLiteral("progress"));
    default:
        return {};
    }
}

QHash<int, QByteArray> MediaLibraryModel::roleNames() const {
    return {
        {ItemDataRole, "itemData"},
        {PathRole, "path"},
        {TitleRole, "title"},
        {IsFavoriteRole, "isFavorite"},
        {IsWatchedRole, "isWatched"},
        {ProgressRole, "progress"},
    };
}

void MediaLibraryModel::setGroupSeries(bool group) {
    if (m_groupSeries == group) return;
    m_groupSeries = group;
    rebuildDisplayItems();
    emit groupSeriesChanged();
}

void MediaLibraryModel::setSortBy(const QString &field) {
    const QString norm = field.trimmed().isEmpty() ? QStringLiteral("recent") : field.trimmed();
    if (m_sortBy == norm) return;
    m_sortBy = norm;
    rebuildDisplayItems();
    emit sortChanged();
}

void MediaLibraryModel::setSortAsc(bool asc) {
    if (m_sortAsc == asc) return;
    m_sortAsc = asc;
    rebuildDisplayItems();
    emit sortChanged();
}

void MediaLibraryModel::setRawItems(const QVariantList &rawItems) {
    m_rawItems = rawItems;
    rebuildDisplayItems();
}

namespace {

// Parse natural numeric (season, episode) key so S01E20 always precedes S01E100
std::pair<int, int> parseSeasonEpisodeKey(const QString &se) {
    static const QRegularExpression re(QStringLiteral("(?:[Ss](\\d+))?[Ee](\\d+)"));
    const auto m = re.match(se);
    if (m.hasMatch()) {
        const int season = m.captured(1).isEmpty() ? 1 : m.captured(1).toInt();
        const int ep = m.captured(2).toInt();
        return {season, ep};
    }
    return {9999, 9999};
}

// Sync a grouped TV series card's headline fields from its sorted episodes:
// Representative episode priority: most-recently-played in-progress unwatched episode > first unwatched episode > first episode.
void syncSeriesRepresentative(QVariantMap &entry, const QVariantList &eps) {
    if (eps.isEmpty()) return;

    int inProgressIdx = -1;
    QString bestPlayedAt;
    int firstUnwatchedIdx = -1;
    bool allWatched = true;
    bool anyFavorite = false;

    for (int i = 0; i < eps.size(); ++i) {
        const QVariantMap ep = eps[i].toMap();
        const bool watched = ep.value(QStringLiteral("isWatched")).toBool();
        const bool fav = ep.value(QStringLiteral("isFavorite")).toBool();
        const double prog = ep.value(QStringLiteral("progress")).toDouble();
        const QString playedAt = ep.value(QStringLiteral("lastPlayedAt")).toString();
        if (!watched) {
            allWatched = false;
            if (firstUnwatchedIdx < 0) {
                firstUnwatchedIdx = i;
            }
            if (prog > 0.01) {
                if (inProgressIdx < 0 || (!playedAt.isEmpty() && playedAt > bestPlayedAt) ||
                    (playedAt.isEmpty() && bestPlayedAt.isEmpty())) {
                    inProgressIdx = i;
                    bestPlayedAt = playedAt;
                }
            }
        }
        if (fav) anyFavorite = true;
    }

    const int repIdx = (inProgressIdx >= 0) ? inProgressIdx
                     : (firstUnwatchedIdx >= 0) ? firstUnwatchedIdx
                     : 0;

    const QVariantMap rep = eps[repIdx].toMap();
    entry[QStringLiteral("path")] = rep.value(QStringLiteral("path"));
    entry[QStringLiteral("seasonEpisode")] = rep.value(QStringLiteral("seasonEpisode"));
    entry[QStringLiteral("resumeSec")] = rep.value(QStringLiteral("resumeSec"));
    entry[QStringLiteral("durationSec")] = rep.value(QStringLiteral("durationSec"));
    entry[QStringLiteral("progress")] = rep.value(QStringLiteral("progress"));
    entry[QStringLiteral("sizeBytes")] = rep.value(QStringLiteral("sizeBytes"));
    entry[QStringLiteral("isFavorite")] = anyFavorite;
    entry[QStringLiteral("isWatched")] = allWatched;
    if (!rep.value(QStringLiteral("posterPath")).toString().isEmpty()) {
        entry[QStringLiteral("posterPath")] = rep.value(QStringLiteral("posterPath"));
    }
    if (!rep.value(QStringLiteral("backdropPath")).toString().isEmpty()) {
        entry[QStringLiteral("backdropPath")] = rep.value(QStringLiteral("backdropPath"));
    }
    entry[QStringLiteral("episodes")] = eps;
    entry[QStringLiteral("episodeCount")] = static_cast<int>(eps.size());
}

} // namespace

QVariantList MediaLibraryModel::buildGrouped(const QVariantList &raw, bool groupSeries) {
    if (!groupSeries || raw.isEmpty()) {
        return raw;
    }

    QVariantList out;
    out.reserve(raw.size());
    // Map lowercase title -> list of (outIdx, anchorYear) so multi-season continuations
    // (e.g. S01 2023 + S02 2025, gap <= 5 yrs) stay unified while distinct reboots (1999 vs 2024) stay separate!
    QHash<QString, QList<std::pair<int, int>>> titleGroups;
    QList<int> seriesRowIndices;

    for (const QVariant &v : raw) {
        const QVariantMap it = v.toMap();
        const QString se = it.value(QStringLiteral("seasonEpisode")).toString();
        const QString title = it.value(QStringLiteral("title")).toString();
        if (!se.isEmpty() && !title.isEmpty()) {
            const int yr = it.value(QStringLiteral("year")).toInt();
            const QString normTitle = title.toLower();
            auto &candidates = titleGroups[normTitle];
            int matchIdx = -1;
            for (const auto &cand : candidates) {
                const int anchorYr = cand.second;
                if (yr == 0 || anchorYr == 0 || std::abs(yr - anchorYr) <= 5) {
                    matchIdx = cand.first;
                    break;
                }
            }
            if (matchIdx >= 0) {
                QVariantMap existing = out[matchIdx].toMap();
                QVariantList eps = existing.value(QStringLiteral("episodes")).toList();
                eps.append(it);
                existing[QStringLiteral("episodes")] = eps;
                existing[QStringLiteral("episodeCount")] = static_cast<int>(eps.size());
                if (yr > 0) {
                    const int curYr = existing.value(QStringLiteral("year")).toInt();
                    if (curYr == 0 || yr < curYr) {
                        existing[QStringLiteral("year")] = yr;
                    }
                }
                out[matchIdx] = existing;
            } else {
                QVariantMap copy = it;
                copy[QStringLiteral("episodes")] = QVariantList{it};
                copy[QStringLiteral("episodeCount")] = 1;
                const int newIdx = static_cast<int>(out.size());
                candidates.append({newIdx, yr});
                seriesRowIndices.append(newIdx);
                out.append(copy);
            }
        } else {
            out.append(it);
        }
    }

    for (const int idx : seriesRowIndices) {
        QVariantMap entry = out[idx].toMap();
        QVariantList eps = entry.value(QStringLiteral("episodes")).toList();
        if (eps.size() > 1) {
            std::sort(eps.begin(), eps.end(), [](const QVariant &a, const QVariant &b) {
                const QString sa = a.toMap().value(QStringLiteral("seasonEpisode")).toString();
                const QString sb = b.toMap().value(QStringLiteral("seasonEpisode")).toString();
                const auto ka = parseSeasonEpisodeKey(sa);
                const auto kb = parseSeasonEpisodeKey(sb);
                if (ka != kb) return ka < kb;
                return sa < sb;
            });
        }
        syncSeriesRepresentative(entry, eps);
        out[idx] = entry;
    }

    return out;
}

void MediaLibraryModel::sortDisplayItems(QVariantList &items, const QString &sortBy, bool sortAsc) {
    if (items.size() <= 1) return;
    if (sortBy == QStringLiteral("recent")) {
        if (sortAsc) {
            std::reverse(items.begin(), items.end());
        }
        return;
    }

    std::stable_sort(items.begin(), items.end(), [&](const QVariant &va, const QVariant &vb) {
        const QVariantMap a = va.toMap();
        const QVariantMap b = vb.toMap();
        if (sortBy == QStringLiteral("title")) {
            const QString ta = a.value(QStringLiteral("title")).toString();
            const QString tb = b.value(QStringLiteral("title")).toString();
            const int cmp = QString::compare(ta, tb, Qt::CaseInsensitive);
            return sortAsc ? (cmp < 0) : (cmp > 0);
        }
        if (sortBy == QStringLiteral("year")) {
            const int ya = a.value(QStringLiteral("year")).toInt();
            const int yb = b.value(QStringLiteral("year")).toInt();
            if (ya != yb) return sortAsc ? (ya < yb) : (ya > yb);
        } else if (sortBy == QStringLiteral("rating")) {
            const double ra = a.value(QStringLiteral("rating")).toDouble();
            const double rb = b.value(QStringLiteral("rating")).toDouble();
            if (ra != rb) return sortAsc ? (ra < rb) : (ra > rb);
        } else if (sortBy == QStringLiteral("size")) {
            const qlonglong sa = a.value(QStringLiteral("sizeBytes")).toLongLong();
            const qlonglong sb = b.value(QStringLiteral("sizeBytes")).toLongLong();
            if (sa != sb) return sortAsc ? (sa < sb) : (sa > sb);
        } else if (sortBy == QStringLiteral("duration")) {
            const double da = a.value(QStringLiteral("durationSec")).toDouble();
            const double db = b.value(QStringLiteral("durationSec")).toDouble();
            if (da != db) return sortAsc ? (da < db) : (da > db);
        }
        return QString::compare(a.value(QStringLiteral("title")).toString(),
                                b.value(QStringLiteral("title")).toString(),
                                Qt::CaseInsensitive) < 0;
    });
}

void MediaLibraryModel::rebuildDisplayItems() {
    beginResetModel();
    m_displayItems = buildGrouped(m_rawItems, m_groupSeries);
    sortDisplayItems(m_displayItems, m_sortBy, m_sortAsc);
    endResetModel();
    emit countChanged();
}

void MediaLibraryModel::patchFavorite(const QSet<QString> &paths, bool favorite, bool removeWhenFalse) {
    if (paths.isEmpty()) return;

    // Keep raw items synchronized
    for (int i = m_rawItems.size() - 1; i >= 0; --i) {
        QVariantMap item = m_rawItems[i].toMap();
        if (paths.contains(item.value(QStringLiteral("path")).toString())) {
            if (!favorite && removeWhenFalse) {
                m_rawItems.removeAt(i);
            } else {
                item[QStringLiteral("isFavorite")] = favorite;
                m_rawItems[i] = item;
            }
        }
    }

    if (!favorite && removeWhenFalse) {
        rebuildDisplayItems();
        return;
    }

    // Incremental in-place dataChanged() without tearing down GridView delegates!
    for (int row = 0; row < m_displayItems.size(); ++row) {
        QVariantMap item = m_displayItems[row].toMap();
        bool touched = false;
        if (paths.contains(item.value(QStringLiteral("path")).toString())) {
            item[QStringLiteral("isFavorite")] = favorite;
            touched = true;
        }
        if (item.contains(QStringLiteral("episodes"))) {
            QVariantList eps = item.value(QStringLiteral("episodes")).toList();
            bool epTouched = false;
            for (int j = 0; j < eps.size(); ++j) {
                QVariantMap ep = eps[j].toMap();
                if (paths.contains(ep.value(QStringLiteral("path")).toString())) {
                    ep[QStringLiteral("isFavorite")] = favorite;
                    eps[j] = ep;
                    epTouched = true;
                }
            }
            if (epTouched) {
                syncSeriesRepresentative(item, eps);
                touched = true;
            }
        }
        if (touched) {
            m_displayItems[row] = item;
            const QModelIndex idx = index(row);
            emit dataChanged(idx, idx, {ItemDataRole, IsFavoriteRole});
        }
    }
}

void MediaLibraryModel::patchWatched(const QSet<QString> &paths, bool watched, bool removeWhenTrue) {
    if (paths.isEmpty()) return;

    for (int i = m_rawItems.size() - 1; i >= 0; --i) {
        QVariantMap item = m_rawItems[i].toMap();
        if (paths.contains(item.value(QStringLiteral("path")).toString())) {
            if (watched && removeWhenTrue) {
                m_rawItems.removeAt(i);
            } else {
                item[QStringLiteral("isWatched")] = watched;
                m_rawItems[i] = item;
            }
        }
    }

    if (watched && removeWhenTrue) {
        rebuildDisplayItems();
        return;
    }

    for (int row = 0; row < m_displayItems.size(); ++row) {
        QVariantMap item = m_displayItems[row].toMap();
        bool touched = false;
        if (paths.contains(item.value(QStringLiteral("path")).toString())) {
            item[QStringLiteral("isWatched")] = watched;
            touched = true;
        }
        if (item.contains(QStringLiteral("episodes"))) {
            QVariantList eps = item.value(QStringLiteral("episodes")).toList();
            bool epTouched = false;
            for (int j = 0; j < eps.size(); ++j) {
                QVariantMap ep = eps[j].toMap();
                if (paths.contains(ep.value(QStringLiteral("path")).toString())) {
                    ep[QStringLiteral("isWatched")] = watched;
                    eps[j] = ep;
                    epTouched = true;
                }
            }
            if (epTouched) {
                syncSeriesRepresentative(item, eps);
                touched = true;
            }
        }
        if (touched) {
            m_displayItems[row] = item;
            const QModelIndex idx = index(row);
            emit dataChanged(idx, idx, {ItemDataRole, IsWatchedRole});
        }
    }
}

void MediaLibraryModel::patchProgress(const QString &path, double resumeSec, double durationSec, bool clearAll, bool completed) {
    auto applyOne = [&](QVariantMap &item) -> bool {
        if (!clearAll && item.value(QStringLiteral("path")).toString() != path) {
            return false;
        }
        const double dur = clearAll ? item.value(QStringLiteral("durationSec")).toDouble() : durationSec;
        const bool finished = (!clearAll && (completed || (dur > 10.0 && (resumeSec >= dur * 0.95 || (dur - resumeSec) <= 2.0))));
        const double storedPos = (clearAll || finished || (dur > 10.0 && (resumeSec >= dur * 0.98 || (dur - resumeSec) <= 2.0)))
                                     ? 0.0
                                     : std::max(0.0, resumeSec);
        item[QStringLiteral("resumeSec")] = storedPos;
        if (!clearAll && dur > 1.0) {
            item[QStringLiteral("durationSec")] = dur;
        }
        item[QStringLiteral("progress")] = (dur > 1.0) ? std::clamp(storedPos / dur, 0.0, 1.0) : 0.0;
        if (finished) {
            item[QStringLiteral("isWatched")] = true;
        }
        return true;
    };

    for (int i = 0; i < m_rawItems.size(); ++i) {
        QVariantMap item = m_rawItems[i].toMap();
        if (applyOne(item)) {
            m_rawItems[i] = item;
            if (!clearAll) break;
        }
    }

    for (int row = 0; row < m_displayItems.size(); ++row) {
        QVariantMap item = m_displayItems[row].toMap();
        bool touched = false;
        if (item.contains(QStringLiteral("episodes"))) {
            QVariantList eps = item.value(QStringLiteral("episodes")).toList();
            bool epTouched = false;
            for (int j = 0; j < eps.size(); ++j) {
                QVariantMap ep = eps[j].toMap();
                if (applyOne(ep)) {
                    eps[j] = ep;
                    epTouched = true;
                }
            }
            if (epTouched) {
                syncSeriesRepresentative(item, eps);
                touched = true;
            }
        } else {
            touched = applyOne(item);
        }
        if (touched) {
            m_displayItems[row] = item;
            const QModelIndex idx = index(row);
            emit dataChanged(idx, idx, {ItemDataRole, ProgressRole, IsWatchedRole});
        }
    }
}

QVariantMap MediaLibraryModel::itemAt(int row) const {
    if (row < 0 || row >= m_displayItems.size()) return {};
    return m_displayItems[row].toMap();
}

QVariantList MediaLibraryModel::allDisplayItems() const {
    return m_displayItems;
}

} // namespace luma
