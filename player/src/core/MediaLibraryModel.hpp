#pragma once

#include <QAbstractListModel>
#include <QSet>
#include <QVariantList>
#include <QVariantMap>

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

    void setRawItems(const QVariantList &rawItems);
    void appendRawItems(const QVariantList &rawItems);
    void patchFavorite(const QSet<QString> &paths, bool favorite, bool removeWhenFalse);
    void patchWatched(const QSet<QString> &paths, bool watched, bool removeWhenTrue);
    void patchProgress(const QString &path, double resumeSec, double durationSec, bool clearAll, bool completed);

    Q_INVOKABLE QVariantMap itemAt(int row) const;
    Q_INVOKABLE QVariantList allDisplayItems() const;
    Q_INVOKABLE QVariantList displayItems(int offset = 0, int limit = -1) const;

signals:
    void countChanged();
    void groupSeriesChanged();
    void sortChanged();

private:
    void rebuildDisplayItems();
    static QVariantList buildGrouped(const QVariantList &raw, bool groupSeries);
    static void sortDisplayItems(QVariantList &items, const QString &sortBy, bool sortAsc);

    QVariantList m_rawItems;
    QVariantList m_displayItems;
    bool m_groupSeries = true;
    QString m_sortBy = QStringLiteral("recent");
    bool m_sortAsc = false;
};

} // namespace luma
