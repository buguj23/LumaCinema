#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QList>
#include <QString>
#include <QVariantList>
#include <QVariantMap>
#include <functional>

namespace luma {

// On-demand C++ QAbstractListModel for IPTV live channels:
// - Exposes typed roles (itemData, id, name, groupName, isFavorite, and EPG fields)
// - Appends cursor-paginated pages via beginInsertRows() with zero GridView/ListView resets
// - Maintains an O(1) ID-to-row hash index for instant favorite toggles via dataChanged()/beginMoveRows()
// - Preserves deterministic ordering (isFavorite DESC, id ASC) without full-list sorting or modelReset
class IptvChannelModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)

public:
    enum Roles {
        ItemDataRole = Qt::UserRole + 1,
        IdRole,
        NameRole,
        GroupNameRole,
        UrlRole,
        LogoUrlRole,
        UserAgentRole,
        ReferrerRole,
        TvgIdRole,
        EpgUrlRole,
        CatchupRole,
        IsFavoriteRole,
        NowTitleRole,
        NowStartRole,
        NowEndRole,
        NextTitleRole,
        NextStartRole,
    };

    explicit IptvChannelModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    bool canFetchMore(const QModelIndex &parent) const override;
    void fetchMore(const QModelIndex &parent) override;

    void setFetchCallbacks(std::function<bool()> canFetchMoreCb,
                           std::function<void()> fetchMoreCb);

    void setChannels(const QVariantList &channels);
    void appendChannels(const QVariantList &channels);
    void clear();

    // Updates isFavorite for the channel with `id` using O(1) hash lookup and moves
    // only that row to preserve (isFavorite DESC, id ASC) via beginMoveRows()/endMoveRows().
    // Returns true if the channel was found in the loaded window.
    bool setFavoriteById(qint64 id, bool isFavorite);

    Q_INVOKABLE QVariantMap itemAt(int row) const;
    Q_INVOKABLE int rowOfId(qint64 id) const;
    Q_INVOKABLE QVariantMap findByUrl(const QString &url) const;
    Q_INVOKABLE QVariantList toVariantList() const;

signals:
    void countChanged();

private:
    struct ChannelEntry {
        qint64 id = 0;
        bool isFavorite = false;
        QVariantMap raw;
    };

    static bool comesBefore(const ChannelEntry &a, const ChannelEntry &b);
    static ChannelEntry makeEntry(const QVariant &value);

    QList<ChannelEntry> m_items;
    QHash<qint64, int> m_idToRow;
    std::function<bool()> m_canFetchMoreCb;
    std::function<void()> m_fetchMoreCb;
};

} // namespace luma
