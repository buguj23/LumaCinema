#pragma once

#include <QSortFilterProxyModel>
#include <QString>
#include <QVariantMap>

namespace luma {

// C++ QSortFilterProxyModel over MediaLibraryModel for LibraryHomeView:
// - Evaluates all Home screen filter predicates natively in C++ (excluding extras,
//   audio containers, folder prefix, case-insensitive title search, and filter pills)
// - Preserves MediaLibraryModel's sort order and series-grouping semantics
// - Forwards targeted dataChanged() notifications so GridView delegates update in place
class HomeLibraryFilterModel : public QSortFilterProxyModel {
    Q_OBJECT
    Q_PROPERTY(QString folderFilter READ folderFilter WRITE setFolderFilter NOTIFY folderFilterChanged)
    Q_PROPERTY(QString searchQuery READ searchQuery WRITE setSearchQuery NOTIFY searchQueryChanged)
    Q_PROPERTY(QString activeFilter READ activeFilter WRITE setActiveFilter NOTIFY activeFilterChanged)
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)

public:
    explicit HomeLibraryFilterModel(QObject *parent = nullptr);

    QString folderFilter() const { return m_folderFilter; }
    void setFolderFilter(const QString &folder);

    QString searchQuery() const { return m_searchQuery; }
    void setSearchQuery(const QString &query);

    QString activeFilter() const { return m_activeFilter; }
    void setActiveFilter(const QString &filter);

    void setSourceModel(QAbstractItemModel *sourceModel) override;

    Q_INVOKABLE QVariantMap itemAt(int row) const;

    static bool isAudioContainer(const QString &container);

signals:
    void folderFilterChanged();
    void searchQueryChanged();
    void activeFilterChanged();
    void countChanged();

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override;

private:
    bool matchesActiveFilter(const QVariantMap &item) const;
    void emitCountIfChanged();

    QString m_folderFilter;
    QString m_searchQuery;
    QString m_trimmedSearchQuery;
    QString m_activeFilter = QStringLiteral("all");
    int m_lastCount = 0;
};

} // namespace luma
