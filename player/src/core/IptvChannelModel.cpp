#include "core/IptvChannelModel.hpp"

#include <algorithm>
#include <utility>

namespace luma {

IptvChannelModel::IptvChannelModel(QObject *parent)
    : QAbstractListModel(parent) {}

int IptvChannelModel::rowCount(const QModelIndex &parent) const {
    if (parent.isValid()) return 0;
    return static_cast<int>(m_items.size());
}

QVariant IptvChannelModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_items.size()) {
        return {};
    }
    const ChannelEntry &entry = m_items.at(index.row());
    switch (role) {
    case ItemDataRole:
        return entry.raw;
    case IdRole:
        return entry.id;
    case NameRole:
        return entry.raw.value(QStringLiteral("name"));
    case GroupNameRole:
        return entry.raw.value(QStringLiteral("groupName"));
    case UrlRole:
        return entry.raw.value(QStringLiteral("url"));
    case LogoUrlRole:
        return entry.raw.value(QStringLiteral("logoUrl"));
    case UserAgentRole:
        return entry.raw.value(QStringLiteral("userAgent"));
    case ReferrerRole:
        return entry.raw.value(QStringLiteral("referrer"));
    case TvgIdRole:
        return entry.raw.value(QStringLiteral("tvgId"));
    case EpgUrlRole:
        return entry.raw.value(QStringLiteral("epgUrl"));
    case CatchupRole:
        return entry.raw.value(QStringLiteral("catchup"));
    case IsFavoriteRole:
        return entry.isFavorite;
    case NowTitleRole:
        return entry.raw.value(QStringLiteral("nowTitle"));
    case NowStartRole:
        return entry.raw.value(QStringLiteral("nowStart"));
    case NowEndRole:
        return entry.raw.value(QStringLiteral("nowEnd"));
    case NextTitleRole:
        return entry.raw.value(QStringLiteral("nextTitle"));
    case NextStartRole:
        return entry.raw.value(QStringLiteral("nextStart"));
    default:
        return {};
    }
}

QHash<int, QByteArray> IptvChannelModel::roleNames() const {
    return {
        {ItemDataRole, "itemData"},
        {IdRole, "id"},
        {NameRole, "name"},
        {GroupNameRole, "groupName"},
        {UrlRole, "url"},
        {LogoUrlRole, "logoUrl"},
        {UserAgentRole, "userAgent"},
        {ReferrerRole, "referrer"},
        {TvgIdRole, "tvgId"},
        {EpgUrlRole, "epgUrl"},
        {CatchupRole, "catchup"},
        {IsFavoriteRole, "isFavorite"},
        {NowTitleRole, "nowTitle"},
        {NowStartRole, "nowStart"},
        {NowEndRole, "nowEnd"},
        {NextTitleRole, "nextTitle"},
        {NextStartRole, "nextStart"},
    };
}

bool IptvChannelModel::canFetchMore(const QModelIndex &parent) const {
    if (parent.isValid()) return false;
    return m_canFetchMoreCb ? m_canFetchMoreCb() : false;
}

void IptvChannelModel::fetchMore(const QModelIndex &parent) {
    if (parent.isValid()) return;
    if (m_fetchMoreCb) {
        m_fetchMoreCb();
    }
}

void IptvChannelModel::setFetchCallbacks(std::function<bool()> canFetchMoreCb,
                                         std::function<void()> fetchMoreCb) {
    m_canFetchMoreCb = std::move(canFetchMoreCb);
    m_fetchMoreCb = std::move(fetchMoreCb);
}

bool IptvChannelModel::comesBefore(const ChannelEntry &a, const ChannelEntry &b) {
    if (a.isFavorite != b.isFavorite) {
        return a.isFavorite > b.isFavorite;
    }
    return a.id < b.id;
}

IptvChannelModel::ChannelEntry IptvChannelModel::makeEntry(const QVariant &value) {
    ChannelEntry entry;
    entry.raw = value.toMap();
    entry.id = entry.raw.value(QStringLiteral("id")).toLongLong();
    entry.isFavorite = entry.raw.value(QStringLiteral("isFavorite")).toBool();
    return entry;
}

void IptvChannelModel::setChannels(const QVariantList &channels) {
    beginResetModel();
    m_items.clear();
    m_idToRow.clear();
    m_items.reserve(channels.size());
    m_idToRow.reserve(channels.size());
    for (const QVariant &v : channels) {
        ChannelEntry entry = makeEntry(v);
        if (entry.id != 0 && m_idToRow.contains(entry.id)) {
            continue;
        }
        const int row = static_cast<int>(m_items.size());
        if (entry.id != 0) {
            m_idToRow.insert(entry.id, row);
        }
        m_items.append(std::move(entry));
    }
    endResetModel();
    emit countChanged();
}

void IptvChannelModel::appendChannels(const QVariantList &channels) {
    if (channels.isEmpty()) return;

    QList<ChannelEntry> toAppend;
    toAppend.reserve(channels.size());
    QHash<qint64, bool> batchSeen;
    batchSeen.reserve(channels.size());
    for (const QVariant &v : channels) {
        ChannelEntry entry = makeEntry(v);
        if (entry.id != 0) {
            if (m_idToRow.contains(entry.id) || batchSeen.contains(entry.id)) {
                continue;
            }
            batchSeen.insert(entry.id, true);
        }
        toAppend.append(std::move(entry));
    }
    if (toAppend.isEmpty()) return;

    const int first = static_cast<int>(m_items.size());
    const int last = first + static_cast<int>(toAppend.size()) - 1;
    beginInsertRows(QModelIndex(), first, last);
    m_items.reserve(last + 1);
    m_idToRow.reserve(last + 1);
    for (int i = 0; i < toAppend.size(); ++i) {
        const qint64 id = toAppend[i].id;
        if (id != 0) {
            m_idToRow.insert(id, first + i);
        }
        m_items.append(std::move(toAppend[i]));
    }
    endInsertRows();
    emit countChanged();
}

void IptvChannelModel::clear() {
    if (m_items.isEmpty()) return;
    beginResetModel();
    m_items.clear();
    m_idToRow.clear();
    endResetModel();
    emit countChanged();
}

bool IptvChannelModel::setFavoriteById(qint64 id, bool isFavorite) {
    const auto it = m_idToRow.constFind(id);
    if (it == m_idToRow.constEnd()) return false;
    const int row = it.value();
    if (row < 0 || row >= m_items.size()) return false;

    ChannelEntry &entry = m_items[row];
    const bool oldFav = entry.isFavorite;
    entry.isFavorite = isFavorite;
    entry.raw[QStringLiteral("isFavorite")] = isFavorite;

    const QModelIndex changedIdx = index(row);
    emit dataChanged(changedIdx, changedIdx, {ItemDataRole, IsFavoriteRole});

    if (oldFav == isFavorite || m_items.size() <= 1) {
        return true;
    }

    // Determine deterministic destination under (isFavorite DESC, id ASC).
    // The list excluding `row` is already sorted, so binary search finds the exact slot in O(log N).
    const ChannelEntry updated = entry;
    int destRow = row;
    int beginMoveDest = row;
    if (isFavorite) {
        // Moved from non-favorite -> favorite: search [0, row) for first element that `updated` precedes.
        const auto pos = std::lower_bound(
            m_items.cbegin(), m_items.cbegin() + row, updated,
            [](const ChannelEntry &elem, const ChannelEntry &key) {
                return comesBefore(elem, key);
            });
        destRow = static_cast<int>(pos - m_items.cbegin());
        beginMoveDest = destRow;
    } else {
        // Moved from favorite -> non-favorite: search [row + 1, N) for first element that `updated` precedes.
        const auto pos = std::lower_bound(
            m_items.cbegin() + row + 1, m_items.cend(), updated,
            [](const ChannelEntry &elem, const ChannelEntry &key) {
                return comesBefore(elem, key);
            });
        const int insertBefore = static_cast<int>(pos - m_items.cbegin());
        destRow = insertBefore - 1;
        beginMoveDest = insertBefore;
    }

    if (destRow != row) {
        if (beginMoveRows(QModelIndex(), row, row, QModelIndex(), beginMoveDest)) {
            m_items.move(row, destRow);
            const int lo = std::min(row, destRow);
            const int hi = std::max(row, destRow);
            for (int r = lo; r <= hi; ++r) {
                if (m_items[r].id != 0) {
                    m_idToRow.insert(m_items[r].id, r);
                }
            }
            endMoveRows();
        }
    }
    return true;
}

QVariantMap IptvChannelModel::itemAt(int row) const {
    if (row < 0 || row >= m_items.size()) return {};
    return m_items.at(row).raw;
}

int IptvChannelModel::rowOfId(qint64 id) const {
    return m_idToRow.value(id, -1);
}

QVariantMap IptvChannelModel::findByUrl(const QString &url) const {
    if (url.isEmpty()) return {};
    for (const ChannelEntry &entry : m_items) {
        if (entry.raw.value(QStringLiteral("url")).toString() == url) {
            return entry.raw;
        }
    }
    return {};
}

QVariantList IptvChannelModel::toVariantList() const {
    QVariantList out;
    out.reserve(m_items.size());
    for (const ChannelEntry &entry : m_items) {
        out.append(entry.raw);
    }
    return out;
}

} // namespace luma
