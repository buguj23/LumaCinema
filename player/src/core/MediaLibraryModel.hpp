#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QList>
#include <QSet>
#include <QVariantList>
#include <QVariantMap>
#include <utility>

namespace luma {

// High-performance C++ QAbstractListModel for the main Poster Wall / Gallery GridView:
// - Performs TV series grouping (SxxExx collapse + episode sorting) natively in C++ (zero QML JS O(N) churn!)
// - Supports incremental in-place updates (favorite / watched / progress) via targeted dataChanged()
//   so GridView delegates NEVER get destroyed & recreated on heart/watched/progress updates!
class MediaLibraryModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    Q_PROPERTY(bool groupSeries READ groupSeries WRITE setGroupSeries NOTIFY groupSeriesChanged)
    Q_PROPERTY(QString sortBy READ sortBy WRITE setSortBy NOTIFY sortChanged)
    Q_PROPERTY(bool sortAsc READ sortAsc WRITE setSortAsc NOTIFY sortChanged)

public:
    enum Roles {
        ItemDataRole = Qt::UserRole + 1,
        PathRole,
        TitleRole,
        IsFavoriteRole,
        IsWatchedRole,
        ProgressRole,
    };

    explicit MediaLibraryModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    bool groupSeries() const { return m_groupSeries; }
    void setGroupSeries(bool group);

    QString sortBy() const { return m_sortBy; }
    void setSortBy(const QString &field);

    bool sortAsc() const { return m_sortAsc; }
    void setSortAsc(bool asc);

    Q_INVOKABLE void setSort(const QString &field, bool asc);

    bool serverOrdered() const { return m_serverOrdered; }
    void setServerOrdered(bool ordered);

    void setRawItems(const QVariantList &rawItems);
    void appendRawItems(const QVariantList &rawItems);
    const QVariantList &rawItems() const { return m_rawItems; }
    int rawCount() const { return static_cast<int>(m_rawItems.size()); }
    QVariantMap rawItemByPath(const QString &path) const;
    QVariantList rawPaths() const;
    bool patchFavorite(const QSet<QString> &paths, bool favorite, bool removeWhenFalse);
    bool patchWatched(const QSet<QString> &paths, bool watched, bool removeWhenTrue);
    bool patchProgress(const QString &path, double resumeSec, double durationSec, bool clearAll, bool completed);
    int patchArtworkBatch(const QVariantList &patches);

    Q_INVOKABLE QVariantMap itemAt(int row) const;
    Q_INVOKABLE QVariantList allDisplayItems() const;
    Q_INVOKABLE QVariantList displayItems(int offset = 0, int limit = -1) const;

signals:
    void countChanged();
    void groupSeriesChanged();
    void sortChanged();

private:
    struct DisplayLocation {
        int row = -1;
        int episodeIndex = -1;
    };

    bool usesClientSort() const;
    bool preservesAppendOrder() const;
    void rebuildDisplayItems();
    void rebuildSeriesIndex();
    void rebuildRawPathIndex();
    void rebuildDisplayPathIndex();
    void indexDisplayRow(int row);
    bool removePaths(const QSet<QString> &paths);
    static QVariantList buildGrouped(const QVariantList &raw,
                                     bool groupSeries,
                                     QHash<QString, QList<std::pair<int, int>>> *groupIndexOut = nullptr);
    static void sortDisplayItems(QVariantList &items, const QString &sortBy, bool sortAsc);

    QVariantList m_rawItems;
    QVariantList m_displayItems;
    QHash<QString, int> m_rawPathIndex;
    QHash<QString, DisplayLocation> m_displayPathIndex;
    QHash<QString, QList<std::pair<int, int>>> m_seriesGroupRows;
    bool m_groupSeries = true;
    bool m_serverOrdered = false;
    QString m_sortBy = QStringLiteral("recent");
    bool m_sortAsc = false;
};

} // namespace luma
