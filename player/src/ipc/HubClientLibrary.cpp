#include "ipc/HubClient.hpp"

#include <algorithm>

namespace luma {

namespace {
constexpr int kLibraryPageSize = 300;
constexpr int kMaxCatalogProjectionItems = 500;
}

QVariantMap HubClient::CompactCatalogItem::toVariantMap() const {
    QVariantMap m;
    m[QStringLiteral("path")] = path;
    m[QStringLiteral("title")] = title;
    if (!posterPath.isEmpty()) m[QStringLiteral("posterPath")] = posterPath;
    if (!backdropPath.isEmpty()) m[QStringLiteral("backdropPath")] = backdropPath;
    if (!accentColor.isEmpty()) m[QStringLiteral("accentColor")] = accentColor;
    if (!seasonEpisode.isEmpty()) m[QStringLiteral("seasonEpisode")] = seasonEpisode;
    if (!container.isEmpty()) m[QStringLiteral("container")] = container;
    if (!badges.isEmpty()) m[QStringLiteral("badges")] = badges;
    if (sourceId != 0) m[QStringLiteral("sourceId")] = sourceId;
    if (resumeSec > 0.0) m[QStringLiteral("resumeSec")] = resumeSec;
    m[QStringLiteral("isFavorite")] = isFavorite;
    return m;
}

QVariantList HubClient::allLibraryItems() const {
    if (m_catalogProjection.isEmpty()) {
        return {};
    }
    QVariantList out;
    out.reserve(m_catalogProjection.size());
    for (const CompactCatalogItem &entry : m_catalogProjection) {
        out.append(entry.toVariantMap());
    }
    return out;
}

void HubClient::refreshCatalog() {
    // Bounded compact catalog projection for quick lookup / picker fallback without duplicating
    // 2,000 full QVariantMap entries on the client heap.
    const uint64_t allSeq = m_allLibRequest.begin();
    callRpcAsync(QStringLiteral("library.list"),
                 {{QStringLiteral("limit"), 2000}, {QStringLiteral("summary"), true}}, 8000,
                 [this, allSeq](bool ok, const QVariantMap &res) {
                     if (ok && m_allLibRequest.isCurrent(allSeq)) {
                         const QVariantList raw = res.value(QStringLiteral("items")).toList();
                         const qsizetype keep = std::min<qsizetype>(raw.size(), kMaxCatalogProjectionItems);
                         m_catalogProjection.clear();
                         m_catalogProjection.reserve(keep);
                         m_catalogPathIndex.clear();
                         m_catalogPathIndex.reserve(keep);
                         for (qsizetype i = 0; i < keep; ++i) {
                             const QVariantMap item = raw[i].toMap();
                             CompactCatalogItem compact;
                             compact.path = item.value(QStringLiteral("path")).toString();
                             compact.title = item.value(QStringLiteral("title")).toString();
                             compact.posterPath = item.value(QStringLiteral("posterPath")).toString();
                             compact.backdropPath = item.value(QStringLiteral("backdropPath")).toString();
                             compact.accentColor = item.value(QStringLiteral("accentColor")).toString();
                             compact.seasonEpisode = item.value(QStringLiteral("seasonEpisode")).toString();
                             compact.container = item.value(QStringLiteral("container")).toString();
                             for (const QVariant &b : item.value(QStringLiteral("badges")).toList()) {
                                 compact.badges.append(b.toString());
                             }
                             compact.sourceId = item.value(QStringLiteral("sourceId")).toInt();
                             compact.resumeSec = item.value(QStringLiteral("resumeSec")).toDouble();
                             compact.isFavorite = item.value(QStringLiteral("isFavorite")).toBool();
                             const int idx = static_cast<int>(m_catalogProjection.size());
                             if (!compact.path.isEmpty() && !m_catalogPathIndex.contains(compact.path)) {
                                 m_catalogPathIndex.insert(compact.path, idx);
                             }
                             m_catalogProjection.append(std::move(compact));
                         }
                         bumpLibraryRevision();
                         emit allLibraryChanged();
                     }
                 },
                 [this, allSeq]() { return !m_allLibRequest.isCurrent(allSeq); });
}

void HubClient::refreshLibrary(const QString &query, const QString &filter, const QString &folder) {
    const QString nq = query.trimmed();
    const QString nf = filter.trimmed().isEmpty() ? QStringLiteral("all") : filter.trimmed();
    const QString nfolder = folder.trimmed();
    const bool same = nq == m_lastLibQuery && nf == m_lastLibFilter && nfolder == m_lastLibFolder;
    if (same && m_libraryLoaded) {
        // Route revisit with unchanged filter: keep the already loaded page window and scroll position.
        return;
    }
    m_lastLibQuery = nq;
    m_lastLibFilter = nf;
    m_lastLibFolder = nfolder;
    refreshCurrentLibrary();
}

void HubClient::fetchLibraryPage(uint64_t seq, bool append) {
    if (append && (m_libraryLoading || !m_libraryHasMore || m_libraryNextCursor.isEmpty())) return;

    QVariantMap params;
    if (!m_lastLibQuery.isEmpty()) params[QStringLiteral("query")] = m_lastLibQuery;
    if (!m_lastLibFilter.isEmpty()) params[QStringLiteral("filter")] = m_lastLibFilter;
    if (!m_lastLibFolder.isEmpty()) params[QStringLiteral("folder")] = m_lastLibFolder;
    const QString rawSort = m_libraryModel ? m_libraryModel->sortBy() : QStringLiteral("recent");
    params[QStringLiteral("limit")] = kLibraryPageSize;
    params[QStringLiteral("summary")] = true;
    params[QStringLiteral("sort")] = rawSort;
    params[QStringLiteral("asc")] = (m_libraryModel && m_libraryModel->sortAsc());
    params[QStringLiteral("includeTotal")] = !append;
    if (append) params[QStringLiteral("cursor")] = m_libraryNextCursor;

    m_libraryLoading = true;
    emit libraryPageStateChanged();

    callRpcAsync(QStringLiteral("library.list"), params, 10000,
                 [this, seq, append](bool ok, const QVariantMap &res) {
                     if (!m_libRequest.isCurrent(seq)) return;
                     m_libraryLoading = false;
                     if (!ok) {
                         emit libraryPageStateChanged();
                         return;
                     }
                     const QVariantList page = res.value(QStringLiteral("items")).toList();
                     if (res.contains(QStringLiteral("total"))) {
                         m_libraryTotal = res.value(QStringLiteral("total")).toInt();
                     } else if (!append) {
                         m_libraryTotal = static_cast<int>(page.size());
                     }
                     const bool hasMore = res.value(QStringLiteral("hasMore"), false).toBool();
                     const QVariantMap nextCursor = res.value(QStringLiteral("nextCursor")).toMap();
                     m_libraryHasMore = hasMore && !nextCursor.isEmpty() && !page.isEmpty();
                     m_libraryNextCursor = nextCursor;

                     if (append) {
                         if (!page.isEmpty() && m_libraryModel) {
                             m_libraryModel->appendRawItems(page);
                         }
                     } else {
                         if (m_libraryModel) {
                             m_libraryModel->setRawItems(page);
                         }
                         m_libraryLoaded = true;
                     }
                     bumpLibraryRevision();
                     emit libraryPageStateChanged();
                     emit libraryChanged();
                 },
                 [this, seq]() { return !m_libRequest.isCurrent(seq); });
}

void HubClient::refreshCurrentLibrary() {
    const uint64_t seq = m_libRequest.begin();
    m_libraryHasMore = false;
    m_libraryNextCursor.clear();
    m_libraryLoading = false;
    m_libraryLoaded = false;
    fetchLibraryPage(seq, false);
}

void HubClient::loadMoreLibrary() {
    if (m_libraryLoading || !m_libraryHasMore || m_libraryNextCursor.isEmpty()) return;
    fetchLibraryPage(m_libRequest.token(), true);
}

void HubClient::fetchMediaDetails(const QString &path) {
    const QString cleanPath = path.trimmed();
    if (cleanPath.isEmpty()) return;
    callRpcAsync(QStringLiteral("library.details"), {{QStringLiteral("path"), cleanPath}}, 5000,
                 [this, cleanPath](bool ok, const QVariantMap &res) {
                     if (!ok) return;
                     QVariantMap item = res.value(QStringLiteral("item")).toMap();
                     if (item.isEmpty()) return;
                     item[QStringLiteral("detailsLoaded")] = true;
                     emit mediaDetailsReady(cleanPath, item);
                 });
}

void HubClient::deleteMediaItem(const QString &path) {
    if (path.isEmpty()) return;
    callRpcAsync(QStringLiteral("library.delete"), {{QStringLiteral("path"), path}}, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            refreshCurrentLibrary();
            refreshCatalog();
            refreshHistory();
            refreshFavorites();
            refreshFolders();
            emit toastMessage(QStringLiteral("已从片库移除"), false);
        }
    });
}

void HubClient::scanFolder(const QString &folderPath) {
    if (folderPath.trimmed().isEmpty()) {
        return;
    }
    m_scanning = true;
    emit scanningChanged();

    callRpcAsync(QStringLiteral("library.scan"), {{QStringLiteral("path"), folderPath.trimmed()}}, 120000,
                 [this](bool ok, const QVariantMap &res) {
                     m_scanning = false;
                     emit scanningChanged();
                     if (ok) {
                         const int idx = res.value(QStringLiteral("indexed")).toInt();
                         const int pruned = res.value(QStringLiteral("pruned")).toInt();
                         const int pendingThumbs = res.value(QStringLiteral("pendingThumbs")).toInt();
                         m_statusMessage = pruned > 0
                                               ? QStringLiteral("已扫描 %1 个文件，清理 %2 条失效记录").arg(idx).arg(pruned)
                                               : QStringLiteral("已扫描入库 %1 个媒体文件").arg(idx);
                         emit statusChanged();
                         emit toastMessage(m_statusMessage, false);
                         refreshCurrentLibrary();
                         refreshCatalog();
                         refreshFolders();
                         // Real pending-count status polling (replaces blind 1.2s/3.5s timers!)
                         if (pendingThumbs > 0) {
                             startThumbPolling(pendingThumbs);
                         }
                     } else {
                         const int idx = res.value(QStringLiteral("indexed")).toInt();
                         const QString err = res.value(QStringLiteral("error")).toString().trimmed();
                         if (idx > 0) {
                             refreshCurrentLibrary();
                             refreshFolders();
                         }
                         emit toastMessage(err.isEmpty()
                                               ? QStringLiteral("扫描失败：请检查 luma-hub 连接与目录权限")
                                               : QStringLiteral("扫描失败：%1").arg(err),
                                           true);
                     }
                 });
}

void HubClient::browseFolder(const QString &folderPath) {
    const uint64_t seq = m_localBrowseRequest.begin();
    const QString target = folderPath.trimmed().isEmpty() ? m_defaultVideosDir : folderPath.trimmed();
    callRpcAsync(QStringLiteral("fs.browse"), {{QStringLiteral("path"), target}}, 8000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (ok && m_localBrowseRequest.isCurrent(seq)) {
                         m_browsePath = res.value(QStringLiteral("path")).toString();
                         m_browseParent = res.value(QStringLiteral("parent")).toString();
                         m_browseEntries = res.value(QStringLiteral("entries")).toList();
                         emit browseChanged();
                     }
                 });
}

void HubClient::addFolderBookmark(const QString &name, const QString &path) {
    if (path.trimmed().isEmpty()) return;
    const QString trimmed = path.trimmed();
    callRpcAsync(QStringLiteral("folders.add"), {{QStringLiteral("name"), name}, {QStringLiteral("path"), trimmed}}, 5000,
                 [this, trimmed](bool ok, const QVariantMap &) {
                     if (ok) {
                         scanFolder(trimmed);
                         refreshFolders();
                     }
                 });
}

void HubClient::removeFolderBookmark(const QString &path, bool deleteItems) {
    callRpcAsync(QStringLiteral("folders.remove"),
                 {{QStringLiteral("path"), path}, {QStringLiteral("deleteItems"), deleteItems}}, 8000,
                 [this, path](bool ok, const QVariantMap &) {
                     if (ok) {
                         if (m_lastLibFolder == path) {
                             m_lastLibFolder.clear();
                         }
                         refreshFolders();
                         refreshCurrentLibrary();
                         refreshHistory();
                         refreshFavorites();
                     }
                 });
}

void HubClient::refreshFolders() {
    const uint64_t seq = m_foldersRequest.begin();
    callRpcAsync(QStringLiteral("folders.list"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && m_foldersRequest.isCurrent(seq)) {
            m_folderBookmarks = res.value(QStringLiteral("folders")).toList();
            emit foldersChanged();
        }
    });
}


bool HubClient::patchLibraryProgressInPlace(const QString &path,
                                            double resumeSec,
                                            double durationSec,
                                            bool clearAll,
                                            bool completed,
                                            bool emitSignal) {
    if (!m_libraryModel) {
        return false;
    }
    const bool mutated = m_libraryModel->patchProgress(path, resumeSec, durationSec, clearAll, completed);
    if (mutated) {
        if (clearAll) {
            bumpLibraryRevision();
            emit libraryChanged();
        } else if (emitSignal) {
            emit progressPatched(path, resumeSec, durationSec, completed);
        }
    }
    return mutated && !clearAll;
}


} // namespace luma
