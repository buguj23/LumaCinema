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
    setSort(field, m_sortAsc);
}

void MediaLibraryModel::setSortAsc(bool asc) {
    setSort(m_sortBy, asc);
}

void MediaLibraryModel::setSort(const QString &field, bool asc) {
    const QString norm = field.trimmed().isEmpty() ? QStringLiteral("recent") : field.trimmed();
    if (m_sortBy == norm && m_sortAsc == asc) return;
    m_sortBy = norm;
    m_sortAsc = asc;
    if (usesClientSort()) {
        rebuildDisplayItems();
    }
    emit sortChanged();
}

void MediaLibraryModel::setServerOrdered(bool ordered) {
    m_serverOrdered = ordered;
}

bool MediaLibraryModel::usesClientSort() const {
    return !m_serverOrdered;
}

bool MediaLibraryModel::preservesAppendOrder() const {
    if (m_serverOrdered) {
        return true;
    }
    return m_sortBy == QStringLiteral("recent") && !m_sortAsc;
}

void MediaLibraryModel::setRawItems(const QVariantList &rawItems) {
    m_rawItems = rawItems;
    rebuildDisplayItems();
}

namespace {

// Perceptual Oklab Hue sorting key for Darkroom Light Table View ("spectrum" sort):
// Low-chroma (monochrome/B&W) posters gather softly at the end ordered by lightness;
// chromatic posters flow continuously around the Oklab hue wheel (red -> amber -> green -> cyan -> blue -> violet).
double oklabSpectrumKey(const QVariantMap &item) {
    QString hex = item.value(QStringLiteral("accentColor")).toString();
    if (hex.length() < 7) {
        const QVariantList pal = item.value(QStringLiteral("colorPalette")).toList();
        if (!pal.isEmpty()) hex = pal.first().toString();
    }
    if (hex.length() < 7 || !hex.startsWith(QLatin1Char('#'))) {
        return 1000.0;
    }
    bool okR = false, okG = false, okB = false;
    const double sr = hex.mid(1, 2).toInt(&okR, 16) / 255.0;
    const double sg = hex.mid(3, 2).toInt(&okG, 16) / 255.0;
    const double sb = hex.mid(5, 2).toInt(&okB, 16) / 255.0;
    if (!okR || !okG || !okB) return 1000.0;

    auto toLin = [](double c) {
        return (c <= 0.04045) ? (c / 12.92) : std::pow((c + 0.055) / 1.055, 2.4);
    };
    const double r = toLin(sr), g = toLin(sg), b = toLin(sb);
    const double l = std::cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
    const double m = std::cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
    const double s = std::cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
    const double L = 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s;
    const double A = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s;
    const double B = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s;
    const double C = std::sqrt(A * A + B * B);
    if (C < 0.028) {
        return 400.0 + (1.0 - L) * 100.0; // Monochrome / Noir films grouped gracefully by luminance
    }
    double hueDeg = std::atan2(B, A) * (180.0 / 3.14159265358979323846);
    if (hueDeg < 0.0) hueDeg += 360.0;
    return hueDeg;
}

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

void finalizeSeriesEntry(QVariantMap &entry) {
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
}

} // namespace

void MediaLibraryModel::appendRawItems(const QVariantList &rawItems) {
    if (rawItems.isEmpty()) return;

    // Fast O(page.size()) incremental append when server keyset order is authoritative
    // (all 12 server-sorted orders, or default local recent-desc order).
    // Never emits modelReset or removeRows; series episodes merging into an earlier card
    // update that row in-place via targeted dataChanged().
    if (preservesAppendOrder()) {
        const int oldCount = static_cast<int>(m_displayItems.size());
        m_rawItems.reserve(m_rawItems.size() + rawItems.size());
        m_rawItems.append(rawItems);

        if (!m_groupSeries) {
            const int addCount = static_cast<int>(rawItems.size());
            beginInsertRows(QModelIndex(), oldCount, oldCount + addCount - 1);
            m_displayItems.reserve(oldCount + addCount);
            m_displayItems.append(rawItems);
            endInsertRows();
            emit countChanged();
            return;
        }

        QVariantList newDisplayItems;
        newDisplayItems.reserve(rawItems.size());
        QSet<int> dirtyExistingRows;
        QSet<int> dirtyNewRows;

        for (const QVariant &v : rawItems) {
            const QVariantMap it = v.toMap();
            const QString se = it.value(QStringLiteral("seasonEpisode")).toString();
            const QString title = it.value(QStringLiteral("title")).toString();
            if (!se.isEmpty() && !title.isEmpty()) {
                const int yr = it.value(QStringLiteral("year")).toInt();
                const QString normTitle = title.toLower();
                auto &candidates = m_seriesGroupRows[normTitle];
                int matchRow = -1;
                for (const auto &cand : candidates) {
                    const int anchorYr = cand.second;
                    if (yr == 0 || anchorYr == 0 || std::abs(yr - anchorYr) <= 5) {
                        matchRow = cand.first;
                        break;
                    }
                }
                if (matchRow >= 0) {
                    QVariantMap existing = (matchRow < oldCount)
                                               ? m_displayItems[matchRow].toMap()
                                               : newDisplayItems[matchRow - oldCount].toMap();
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
                    if (matchRow < oldCount) {
                        m_displayItems[matchRow] = existing;
                        dirtyExistingRows.insert(matchRow);
                    } else {
                        newDisplayItems[matchRow - oldCount] = existing;
                        dirtyNewRows.insert(matchRow - oldCount);
                    }
                } else {
                    QVariantMap copy = it;
                    copy[QStringLiteral("episodes")] = QVariantList{it};
                    copy[QStringLiteral("episodeCount")] = 1;
                    const int localIdx = static_cast<int>(newDisplayItems.size());
                    const int globalRow = oldCount + localIdx;
                    candidates.append({globalRow, yr});
                    newDisplayItems.append(copy);
                    dirtyNewRows.insert(localIdx);
                }
            } else {
                newDisplayItems.append(it);
            }
        }

        if (!dirtyExistingRows.isEmpty()) {
            QList<int> sortedDirty(dirtyExistingRows.begin(), dirtyExistingRows.end());
            std::sort(sortedDirty.begin(), sortedDirty.end());
            for (const int row : sortedDirty) {
                QVariantMap entry = m_displayItems[row].toMap();
                finalizeSeriesEntry(entry);
                m_displayItems[row] = entry;
                const QModelIndex idx = index(row);
                emit dataChanged(idx, idx, {ItemDataRole, PathRole, IsFavoriteRole, IsWatchedRole, ProgressRole});
            }
        }

        for (const int localIdx : dirtyNewRows) {
            QVariantMap entry = newDisplayItems[localIdx].toMap();
            finalizeSeriesEntry(entry);
            newDisplayItems[localIdx] = entry;
        }

        if (!newDisplayItems.isEmpty()) {
            const int addCount = static_cast<int>(newDisplayItems.size());
            beginInsertRows(QModelIndex(), oldCount, oldCount + addCount - 1);
            m_displayItems.reserve(oldCount + addCount);
            for (QVariant &item : newDisplayItems) {
                m_displayItems.append(std::move(item));
            }
            endInsertRows();
            emit countChanged();
        }
        return;
    }

    // Client-side sort fallback (e.g. Oklab spectrum sort or standalone local sort).
    m_rawItems.append(rawItems);
    QVariantList nextDisplay = buildGrouped(m_rawItems, m_groupSeries);
    sortDisplayItems(nextDisplay, m_sortBy, m_sortAsc);

    auto identityFor = [](const QVariant &value) -> QString {
        const QVariantMap item = value.toMap();
        const QVariantList episodes = item.value(QStringLiteral("episodes")).toList();
        if (!episodes.isEmpty()) {
            QStringList paths;
            paths.reserve(episodes.size());
            for (const QVariant &ep : episodes) {
                paths.append(ep.toMap().value(QStringLiteral("path")).toString());
            }
            return QStringLiteral("series:") + paths.join(QLatin1Char('\n'));
        }
        return QStringLiteral("item:") + item.value(QStringLiteral("path")).toString();
    };

    const int oldCount = static_cast<int>(m_displayItems.size());
    const int newCount = static_cast<int>(nextDisplay.size());
    int common = 0;
    while (common < oldCount && common < newCount
           && identityFor(m_displayItems[common]) == identityFor(nextDisplay[common])) {
        ++common;
    }
    if (common == oldCount && common == newCount) return;

    if (common == 0 && oldCount > 0) {
        beginResetModel();
        m_displayItems = std::move(nextDisplay);
        if (m_groupSeries) rebuildSeriesIndex();
        else m_seriesGroupRows.clear();
        endResetModel();
        emit countChanged();
        return;
    }
    if (common < oldCount) {
        beginRemoveRows(QModelIndex(), common, oldCount - 1);
        m_displayItems = m_displayItems.mid(0, common);
        endRemoveRows();
    }
    if (common < newCount) {
        beginInsertRows(QModelIndex(), common, newCount - 1);
        for (int i = common; i < newCount; ++i) {
            m_displayItems.append(nextDisplay.at(i));
        }
        endInsertRows();
    }
    if (m_groupSeries) rebuildSeriesIndex();
    else m_seriesGroupRows.clear();
    emit countChanged();
}

QVariantList MediaLibraryModel::buildGrouped(const QVariantList &raw,
                                             bool groupSeries,
                                             QHash<QString, QList<std::pair<int, int>>> *groupIndexOut) {
    if (groupIndexOut) groupIndexOut->clear();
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
        finalizeSeriesEntry(entry);
        out[idx] = entry;
    }

    if (groupIndexOut) {
        *groupIndexOut = std::move(titleGroups);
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
        } else if (sortBy == QStringLiteral("spectrum")) {
            const double ha = oklabSpectrumKey(a);
            const double hb = oklabSpectrumKey(b);
            if (std::abs(ha - hb) > 1e-4) return sortAsc ? (ha < hb) : (ha > hb);
        }
        return QString::compare(a.value(QStringLiteral("title")).toString(),
                                b.value(QStringLiteral("title")).toString(),
                                Qt::CaseInsensitive) < 0;
    });
}

void MediaLibraryModel::rebuildSeriesIndex() {
    m_seriesGroupRows.clear();
    if (!m_groupSeries) return;
    for (int row = 0; row < m_displayItems.size(); ++row) {
        const QVariantMap item = m_displayItems[row].toMap();
        if (!item.contains(QStringLiteral("episodes"))) continue;
        const QString title = item.value(QStringLiteral("title")).toString();
        if (title.isEmpty()) continue;
        const int yr = item.value(QStringLiteral("year")).toInt();
        m_seriesGroupRows[title.toLower()].append({row, yr});
    }
}

void MediaLibraryModel::rebuildDisplayItems() {
    beginResetModel();
    m_seriesGroupRows.clear();
    m_displayItems = buildGrouped(m_rawItems, m_groupSeries, &m_seriesGroupRows);
    if (usesClientSort()) {
        sortDisplayItems(m_displayItems, m_sortBy, m_sortAsc);
        if (m_groupSeries) {
            rebuildSeriesIndex();
        }
    }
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
        const bool finished = (!clearAll && completed);
        const bool nearEof = (!clearAll && dur > 1.0 && resumeSec >= dur * 0.99 && (dur - resumeSec) <= 1.0);
        const double storedPos = (clearAll || finished || nearEof)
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

int MediaLibraryModel::patchArtworkBatch(const QVariantList &patches) {
    if (patches.isEmpty()) return 0;

    QHash<QString, QVariantMap> byPath;
    byPath.reserve(patches.size());
    for (const QVariant &v : patches) {
        const QVariantMap pm = v.toMap();
        const QString p = pm.value(QStringLiteral("path")).toString();
        if (!p.isEmpty()) {
            byPath.insert(p, pm);
        }
    }
    if (byPath.isEmpty()) return 0;

    auto applyPatch = [](QVariantMap &target, const QVariantMap &pm) -> bool {
        bool changed = false;
        auto updateStr = [&](const QString &key) {
            const QString val = pm.value(key).toString();
            if (!val.isEmpty() && target.value(key).toString() != val) {
                target[key] = val;
                changed = true;
            }
        };
        updateStr(QStringLiteral("posterPath"));
        updateStr(QStringLiteral("backdropPath"));
        updateStr(QStringLiteral("clearlogoPath"));
        updateStr(QStringLiteral("accentColor"));
        const QVariantList badges = pm.value(QStringLiteral("badges")).toList();
        if (!badges.isEmpty() && target.value(QStringLiteral("badges")).toList() != badges) {
            target[QStringLiteral("badges")] = badges;
            changed = true;
        }
        const double dur = pm.value(QStringLiteral("durationSec")).toDouble();
        if (dur > 0.5 && std::abs(target.value(QStringLiteral("durationSec")).toDouble() - dur) > 0.5) {
            target[QStringLiteral("durationSec")] = dur;
            changed = true;
        }
        return changed;
    };

    for (int i = 0; i < m_rawItems.size(); ++i) {
        QVariantMap item = m_rawItems[i].toMap();
        const auto it = byPath.constFind(item.value(QStringLiteral("path")).toString());
        if (it != byPath.constEnd() && applyPatch(item, *it)) {
            m_rawItems[i] = item;
        }
    }

    int updatedRows = 0;
    for (int row = 0; row < m_displayItems.size(); ++row) {
        QVariantMap item = m_displayItems[row].toMap();
        bool rowChanged = false;
        const auto it = byPath.constFind(item.value(QStringLiteral("path")).toString());
        if (it != byPath.constEnd()) {
            rowChanged = applyPatch(item, *it) || rowChanged;
        }
        if (item.contains(QStringLiteral("episodes"))) {
            QVariantList eps = item.value(QStringLiteral("episodes")).toList();
            bool epChanged = false;
            for (int j = 0; j < eps.size(); ++j) {
                QVariantMap ep = eps[j].toMap();
                const auto eit = byPath.constFind(ep.value(QStringLiteral("path")).toString());
                if (eit != byPath.constEnd() && applyPatch(ep, *eit)) {
                    eps[j] = ep;
                    epChanged = true;
                }
            }
            if (epChanged) {
                syncSeriesRepresentative(item, eps);
                rowChanged = true;
            }
        }
        if (rowChanged) {
            m_displayItems[row] = item;
            const QModelIndex idx = index(row);
            emit dataChanged(idx, idx, {ItemDataRole});
            ++updatedRows;
        }
    }
    return updatedRows;
}

QVariantMap MediaLibraryModel::itemAt(int row) const {
    if (row < 0 || row >= m_displayItems.size()) return {};
    return m_displayItems[row].toMap();
}

QVariantList MediaLibraryModel::allDisplayItems() const {
    return m_displayItems;
}

QVariantList MediaLibraryModel::displayItems(int offset, int limit) const {
    if (offset < 0) offset = 0;
    if (offset >= m_displayItems.size()) return {};
    if (limit < 0 || offset + limit > m_displayItems.size()) {
        return m_displayItems.mid(offset);
    }
    return m_displayItems.mid(offset, limit);
}

} // namespace luma
