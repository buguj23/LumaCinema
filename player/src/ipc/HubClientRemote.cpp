#include "ipc/HubClient.hpp"
#include "core/UrlSanitizer.hpp"

#include <QTimer>
#include <algorithm>

namespace luma {

void HubClient::addRemoteSource(const QString &name, const QString &protocol, const QString &url, const QString &username, const QString &secret) {
    if (url.trimmed().isEmpty()) return;
    QVariantMap params;
    params[QStringLiteral("name")] = name.trimmed().isEmpty() ? protocol.toUpper() : name.trimmed();
    params[QStringLiteral("protocol")] = protocol;
    params[QStringLiteral("url")] = url.trimmed();
    params[QStringLiteral("username")] = username.trimmed();
    params[QStringLiteral("secret")] = secret;
    callRpcAsync(QStringLiteral("sources.add"), params, 15000, [this](bool ok, const QVariantMap &res) {
        const bool saved = ok && res.value(QStringLiteral("ok")).toBool();
        if (saved) {
            refreshSources();
            const bool online = res.value(QStringLiteral("probeOk"), res.value(QStringLiteral("online"))).toBool();
            const QString msg = res.value(QStringLiteral("message")).toString();
            const QString warning = res.value(QStringLiteral("warning")).toString().trimmed();
            const QString keyringWarning = res.value(QStringLiteral("keyringWarning")).toString().trimmed();
            QString toast = online
                                ? (QStringLiteral("已保存并连通：") + msg)
                                : (!warning.isEmpty() ? warning : (QStringLiteral("已保存（连接待检查）：") + msg));
            if (!keyringWarning.isEmpty()) {
                toast += QStringLiteral(" · ") + keyringWarning;
            }
            emit toastMessage(toast, !online || !keyringWarning.isEmpty());
        } else {
            const QString err = res.value(QStringLiteral("error")).toString().trimmed();
            emit toastMessage(err.isEmpty() ? QStringLiteral("保存远程源失败") : (QStringLiteral("保存远程源失败：") + err), true);
        }
        emit sourceAdded(saved);
    });
}

void HubClient::testRemoteSource(int id) {
    callRpcAsync(QStringLiteral("sources.test"), {{QStringLiteral("id"), id}}, 15000, [this](bool ok, const QVariantMap &res) {
        refreshSources();
        if (ok && res.value(QStringLiteral("online")).toBool()) {
            emit toastMessage(res.value(QStringLiteral("message")).toString(), false);
        } else {
            emit toastMessage(QStringLiteral("连接失败：") + res.value(QStringLiteral("error")).toString(), true);
        }
    });
}

void HubClient::browseRemoteSource(int id, const QString &subpath) {
    const uint64_t seq = m_remoteBrowseRequest.begin();
    if (id != m_remoteBrowseSourceId) {
        m_remoteBrowseStack.clear();
    } else if (!subpath.isEmpty() && subpath != m_remoteBrowseSubpath) {
        m_remoteBrowseStack.append(m_remoteBrowseSubpath);
    } else if (subpath.isEmpty()) {
        m_remoteBrowseStack.clear();
    }
    m_remoteBrowseSourceId = id;
    m_remoteBrowseSubpath = subpath;
    m_remoteBrowseEntries.clear();
    m_remoteBrowseError.clear();
    m_remoteBrowseLoading = true;
    emit remoteBrowseChanged();

    callRpcAsync(QStringLiteral("sources.browse"), {{QStringLiteral("id"), id}, {QStringLiteral("subpath"), subpath}}, 20000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (!m_remoteBrowseRequest.isCurrent(seq)) return;
                     m_remoteBrowseLoading = false;
                     refreshSources();
                     if (ok && res.value(QStringLiteral("ok")).toBool()) {
                         m_remoteBrowseTitle = res.value(QStringLiteral("sourceName")).toString();
                         m_remoteBrowseEntries = res.value(QStringLiteral("entries")).toList();
                         m_remoteBrowseError.clear();
                     } else {
                         m_remoteBrowseEntries.clear();
                         m_remoteBrowseError = res.value(QStringLiteral("error")).toString();
                         if (m_remoteBrowseError.isEmpty()) m_remoteBrowseError = QStringLiteral("远程目录读取失败");
                     }
                     emit remoteBrowseChanged();
                 });
}

void HubClient::browseRemoteParent() {
    if (m_remoteBrowseSourceId <= 0) return;
    QString parentSub;
    if (!m_remoteBrowseStack.isEmpty()) {
        parentSub = m_remoteBrowseStack.takeLast();
    } else if (m_remoteBrowseSubpath.contains(QLatin1Char('/'))) {
        parentSub = m_remoteBrowseSubpath.section(QLatin1Char('/'), 0, -2);
    }
    const uint64_t seq = m_remoteBrowseRequest.begin();
    m_remoteBrowseSubpath = parentSub;
    m_remoteBrowseEntries.clear();
    m_remoteBrowseError.clear();
    m_remoteBrowseLoading = true;
    emit remoteBrowseChanged();

    callRpcAsync(QStringLiteral("sources.browse"),
                 {{QStringLiteral("id"), m_remoteBrowseSourceId}, {QStringLiteral("subpath"), parentSub}}, 20000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (!m_remoteBrowseRequest.isCurrent(seq)) return;
                     m_remoteBrowseLoading = false;
                     if (ok && res.value(QStringLiteral("ok")).toBool()) {
                         m_remoteBrowseTitle = res.value(QStringLiteral("sourceName")).toString();
                         m_remoteBrowseEntries = res.value(QStringLiteral("entries")).toList();
                         m_remoteBrowseError.clear();
                     } else {
                         m_remoteBrowseEntries.clear();
                         m_remoteBrowseError = res.value(QStringLiteral("error")).toString();
                     }
                     emit remoteBrowseChanged();
                 });
}

void HubClient::closeRemoteBrowser() {
    m_remoteBrowseRequest.invalidate();
    m_remoteBrowseSourceId = 0;
    m_remoteBrowseTitle.clear();
    m_remoteBrowseSubpath.clear();
    m_remoteBrowseStack.clear();
    m_remoteBrowseEntries.clear();
    m_remoteBrowseError.clear();
    m_remoteBrowseLoading = false;
    emit remoteBrowseChanged();
}

void HubClient::deleteRemoteSource(int id) {
    callRpcAsync(QStringLiteral("sources.delete"), {{QStringLiteral("id"), id}}, 5000, [this, id](bool ok, const QVariantMap &) {
        if (ok) {
            if (m_remoteBrowseSourceId == id) closeRemoteBrowser();
            refreshSources();
        }
    });
}

void HubClient::refreshSources() {
    const uint64_t seq = m_sourcesRequest.begin();
    callRpcAsync(QStringLiteral("sources.list"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && m_sourcesRequest.isCurrent(seq)) {
            m_sources = res.value(QStringLiteral("sources")).toList();
            emit sourcesChanged();
        }
    });
}

void HubClient::resolveAndPlay(const QString &path, double resumeSec, const QString &title, int sourceId, bool directHdr) {
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) return;
    const uint64_t seq = m_resolveRequest.begin();
    if (!(trimmed.startsWith(QStringLiteral("http://")) || trimmed.startsWith(QStringLiteral("https://")))) {
        emit resolvedStreamReady(trimmed, resumeSec, title, QStringList{}, sourceId, directHdr);
        return;
    }
    callRpcAsync(QStringLiteral("sources.resolve_headers"),
                 {{QStringLiteral("path"), trimmed}, {QStringLiteral("sourceId"), sourceId}}, 4000,
                 [this, seq, trimmed, resumeSec, title, sourceId, directHdr](bool ok, const QVariantMap &res) {
                     if (!m_resolveRequest.isCurrent(seq)) return;
                     QStringList headers;
                     int sid = sourceId;
                     if (ok) {
                         sid = res.value(QStringLiteral("sourceId"), sourceId).toInt();
                         for (const QVariant &v : res.value(QStringLiteral("httpHeaders")).toList()) {
                             headers << v.toString();
                         }
                     }
                     emit resolvedStreamReady(trimmed, resumeSec, title, headers, sid, directHdr);
                 });
}

void HubClient::resolveStream(const QString &path,
                              int sourceId,
                              bool preferProxy,
                              bool liveStream,
                              bool isAudio) {
    const uint64_t seq = m_resolveStreamRequest.begin();
    resolveStreamAsync(path, sourceId, preferProxy, liveStream, isAudio,
                       [this, seq](const ResolvedStreamInfo &info) {
                           if (!m_resolveStreamRequest.isCurrent(seq)) return;
                           emit streamProxyResolved(info.toVariantMap());
                       });
}

void HubClient::resolveStreamAsync(const QString &path,
                                   int sourceId,
                                   bool preferProxy,
                                   bool liveStream,
                                   bool isAudio,
                                   std::function<void(const ResolvedStreamInfo &)> cb) {
    if (!cb) return;
    const QString trimmed = path.trimmed();
    if (trimmed.isEmpty()) {
        ResolvedStreamInfo info;
        info.ok = false;
        info.sourceId = sourceId;
        info.error = QStringLiteral("Empty media path");
        cb(info);
        return;
    }

    const bool isHttp = trimmed.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive)
                        || trimmed.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive);
    if (!isHttp) {
        ResolvedStreamInfo info;
        info.ok = true;
        info.proxied = false;
        info.sourceId = sourceId;
        info.originalUrl = trimmed;
        info.playUrl = trimmed;
        info.cacheProfile = QStringLiteral("direct");
        cb(info);
        return;
    }

    const QVariantMap params{
        {QStringLiteral("path"), trimmed},
        {QStringLiteral("sourceId"), sourceId},
        {QStringLiteral("preferProxy"), preferProxy},
        {QStringLiteral("liveStream"), liveStream},
        {QStringLiteral("isAudio"), isAudio},
    };
    callRpcAsync(QStringLiteral("sources.resolve_stream"), params, 8000,
                 [this, trimmed, sourceId, cb = std::move(cb)](bool ok, const QVariantMap &res) mutable {
                     if (ok && res.value(QStringLiteral("ok")).toBool()
                         && !res.value(QStringLiteral("playUrl")).toString().isEmpty()) {
                         ResolvedStreamInfo info;
                         info.ok = true;
                         info.proxied = res.value(QStringLiteral("proxied")).toBool();
                         info.sourceId = res.value(QStringLiteral("sourceId"), sourceId).toInt();
                         info.originalUrl = trimmed;
                         info.playUrl = res.value(QStringLiteral("playUrl")).toString();
                         for (const QVariant &v : res.value(QStringLiteral("httpHeaders")).toList()) {
                             info.httpHeaders << v.toString();
                         }
                         info.cacheProfile = res.value(QStringLiteral("cacheProfile")).toString();
                         info.contentType = res.value(QStringLiteral("contentType")).toString();
                         if (res.contains(QStringLiteral("totalSize")) && !res.value(QStringLiteral("totalSize")).isNull()) {
                             info.totalSize = res.value(QStringLiteral("totalSize")).toLongLong();
                         }
                         info.supportsRanges = res.value(QStringLiteral("supportsRanges")).toBool();
                         info.proxyToken = res.value(QStringLiteral("proxyToken")).toString();
                         cb(info);
                         return;
                     }

                     if (res.value(QStringLiteral("rpcErrorCode")).toInt() != -32601) {
                         ResolvedStreamInfo info;
                         info.sourceId = sourceId;
                         info.originalUrl = trimmed;
                         info.error = res.value(QStringLiteral("error")).toString();
                         if (info.error.isEmpty()) info.error = QStringLiteral("无法解析媒体流：hub 请求失败");
                         cb(info);
                         return;
                     }

                     callRpcAsync(QStringLiteral("sources.resolve_headers"),
                                  {{QStringLiteral("path"), trimmed}, {QStringLiteral("sourceId"), sourceId}}, 4000,
                                  [trimmed, sourceId, cb = std::move(cb)](bool hdrOk, const QVariantMap &hdrRes) {
                                      ResolvedStreamInfo info;
                                      info.ok = hdrOk && hdrRes.value(QStringLiteral("ok")).toBool();
                                      info.proxied = false;
                                      info.sourceId = hdrOk ? hdrRes.value(QStringLiteral("sourceId"), sourceId).toInt() : sourceId;
                                      info.originalUrl = trimmed;
                                      if (info.ok) {
                                          info.playUrl = trimmed;
                                          info.cacheProfile = QStringLiteral("direct-legacy-hub");
                                          for (const QVariant &v : hdrRes.value(QStringLiteral("httpHeaders")).toList()) {
                                              info.httpHeaders << v.toString();
                                          }
                                      } else {
                                          info.error = hdrRes.value(QStringLiteral("error")).toString();
                                          if (info.error.isEmpty()) info.error = QStringLiteral("旧版 hub 无法解析媒体凭据");
                                      }
                                      cb(info);
                                  });
                 });
}

void HubClient::releaseStream(const QString &proxyToken) {
    const QString clean = proxyToken.trimmed();
    if (clean.isEmpty()) return;
    callRpcAsync(QStringLiteral("sources.release_stream"),
                 {{QStringLiteral("proxyToken"), clean}}, 3000,
                 [](bool, const QVariantMap &) {});
}

void HubClient::importIptv(const QString &sourceOrContent) {
    if (sourceOrContent.trimmed().isEmpty()) return;
    if (m_iptvImportEpgTimer) m_iptvImportEpgTimer->stop();
    callRpcAsync(QStringLiteral("iptv.import"), {{QStringLiteral("source"), sourceOrContent.trimmed()}}, 20000,
                 [this](bool ok, const QVariantMap &res) {
                     const bool importedOk = ok && res.value(QStringLiteral("ok")).toBool();
                     if (importedOk) {
                         const int n = res.value(QStringLiteral("imported")).toInt();
                         emit toastMessage(QStringLiteral("已导入 %1 个直播频道").arg(n), false);
                         refreshIptv(m_iptvPager.group, m_iptvPager.query);
                         if (m_playerIptvPager.loaded) {
                             refreshPlayerIptv(m_playerIptvPager.group, m_playerIptvPager.query);
                         }
                         if (res.value(QStringLiteral("epgRefreshTriggered")).toBool() && m_iptvImportEpgTimer) {
                             m_iptvImportEpgSeq = m_iptvRequest.token();
                             m_iptvImportEpgTimer->start();
                         }
                     } else {
                         const QString err = res.value(QStringLiteral("error")).toString();
                         emit toastMessage(QStringLiteral("导入失败：") + (err.isEmpty() ? QStringLiteral("请检查链接或 M3U 格式") : err), true);
                     }
                     emit iptvImported(importedOk);
                 });
}

void HubClient::refreshIptvEpg() {
    if (m_iptvEpgRefreshing) return;
    if (m_iptvImportEpgTimer) m_iptvImportEpgTimer->stop();
    m_iptvEpgRefreshing = true;
    emit iptvEpgRefreshingChanged();
    callRpcAsync(QStringLiteral("iptv.refresh_epg"), {}, 30000,
                 [this](bool ok, const QVariantMap &res) {
                     m_iptvEpgRefreshing = false;
                     emit iptvEpgRefreshingChanged();
                     const bool rpcOk = ok && res.value(QStringLiteral("ok")).toBool();
                     if (rpcOk) {
                         const int attempted = res.value(QStringLiteral("feedsAttempted")).toInt();
                         const int stored = res.value(QStringLiteral("programsStored")).toInt();
                         refreshIptv(m_iptvPager.group, m_iptvPager.query);
                         if (m_playerIptvPager.loaded) {
                             refreshPlayerIptv(m_playerIptvPager.group, m_playerIptvPager.query);
                         }
                         if (attempted == 0) {
                             emit toastMessage(QStringLiteral("当前直播源未包含 EPG 节目单链接"), false);
                         } else {
                             emit toastMessage(QStringLiteral("节目单已更新（%1 条节目）").arg(stored), false);
                         }
                     } else {
                         const QString err = res.value(QStringLiteral("error")).toString();
                         emit toastMessage(QStringLiteral("节目单更新失败：") + (err.isEmpty() ? QStringLiteral("请稍后重试") : err), true);
                     }
                 });
}

void HubClient::fetchIptvPage(bool isPlayerDrawer, uint64_t seq, bool append) {
    constexpr int kIptvPageSize = 150;
    IptvPagerState &pager = isPlayerDrawer ? m_playerIptvPager : m_iptvPager;
    IptvChannelModel *model = isPlayerDrawer ? m_playerIptvModel : m_iptvModel;
    if (!model) return;
    if (append && (pager.loading || !pager.hasMore || !pager.hasCursor)) return;

    QVariantMap params;
    if (!pager.group.isEmpty()) params[QStringLiteral("group")] = pager.group;
    if (!pager.query.isEmpty()) params[QStringLiteral("query")] = pager.query;
    params[QStringLiteral("limit")] = kIptvPageSize;
    if (append) {
        params[QStringLiteral("afterFav")] = pager.afterFav;
        params[QStringLiteral("afterId")] = pager.afterId;
        params[QStringLiteral("includeMeta")] = false;
    } else {
        params[QStringLiteral("offset")] = 0;
        params[QStringLiteral("includeMeta")] = true;
    }

    pager.loading = true;
    if (isPlayerDrawer) {
        emit playerIptvChanged();
    } else {
        emit iptvPageStateChanged();
    }

    callRpcAsync(
        QStringLiteral("iptv.list"), params, 10000,
        [this, isPlayerDrawer, seq, append](bool ok, const QVariantMap &res) {
            LatestRequest &gate = isPlayerDrawer ? m_playerIptvRequest : m_iptvRequest;
            if (!gate.isCurrent(seq)) return;
            IptvPagerState &st = isPlayerDrawer ? m_playerIptvPager : m_iptvPager;
            IptvChannelModel *mdl = isPlayerDrawer ? m_playerIptvModel : m_iptvModel;
            st.loading = false;
            if (!ok || !mdl) {
                if (isPlayerDrawer) emit playerIptvChanged();
                else emit iptvPageStateChanged();
                return;
            }

            const QVariantList page = res.value(QStringLiteral("channels")).toList();
            bool groupsUpdated = false;
            if (!append) {
                if (!isPlayerDrawer || m_iptvGroups.size() <= 1) {
                    QStringList nextGroups;
                    for (const QVariant &v : res.value(QStringLiteral("groups")).toList()) {
                        nextGroups.append(v.toString());
                    }
                    if (nextGroups.isEmpty()) nextGroups.append(QStringLiteral("全部"));
                    if (nextGroups != m_iptvGroups) {
                        m_iptvGroups = std::move(nextGroups);
                        groupsUpdated = true;
                    }
                }
                st.total = res.value(QStringLiteral("total"), static_cast<int>(page.size())).toInt();
                mdl->setChannels(page);
                st.loaded = true;
            } else {
                if (res.contains(QStringLiteral("total"))) {
                    st.total = res.value(QStringLiteral("total")).toInt();
                }
                mdl->appendChannels(page);
                if (mdl->rowCount() > st.total) {
                    st.total = mdl->rowCount();
                }
            }

            if (!page.isEmpty()) {
                const QVariantMap last = page.constLast().toMap();
                st.hasCursor = true;
                st.afterFav = last.value(QStringLiteral("isFavorite")).toBool();
                st.afterId = last.value(QStringLiteral("id")).toLongLong();
            } else if (!append) {
                st.hasCursor = false;
                st.afterFav = false;
                st.afterId = 0;
            }
            const bool hasMore = res.value(QStringLiteral("hasMore"), false).toBool();
            st.hasMore = hasMore && !page.isEmpty() && st.hasCursor;

            if (isPlayerDrawer) {
                emit playerIptvChanged();
                if (groupsUpdated) emit iptvChanged();
            } else {
                emit iptvPageStateChanged();
                emit iptvChanged();
            }
        },
        [this, isPlayerDrawer, seq]() {
            LatestRequest &gate = isPlayerDrawer ? m_playerIptvRequest : m_iptvRequest;
            return !gate.isCurrent(seq);
        });
}

void HubClient::refreshIptv(const QString &group, const QString &query) {
    if (m_iptvImportEpgTimer) m_iptvImportEpgTimer->stop();
    const uint64_t seq = m_iptvRequest.begin();
    m_iptvPager.group = group.trimmed();
    m_iptvPager.query = query.trimmed();
    m_iptvPager.hasMore = false;
    m_iptvPager.hasCursor = false;
    m_iptvPager.afterFav = false;
    m_iptvPager.afterId = 0;
    m_iptvPager.loading = false;
    fetchIptvPage(false, seq, false);
}

void HubClient::loadMoreIptv() {
    if (m_iptvPager.loading || !m_iptvPager.hasMore || !m_iptvPager.hasCursor) return;
    fetchIptvPage(false, m_iptvRequest.token(), true);
}

void HubClient::refreshPlayerIptv(const QString &group, const QString &query) {
    const uint64_t seq = m_playerIptvRequest.begin();
    m_playerIptvPager.group = group.trimmed();
    m_playerIptvPager.query = query.trimmed();
    m_playerIptvPager.hasMore = false;
    m_playerIptvPager.hasCursor = false;
    m_playerIptvPager.afterFav = false;
    m_playerIptvPager.afterId = 0;
    m_playerIptvPager.loading = false;
    fetchIptvPage(true, seq, false);
}

void HubClient::loadMorePlayerIptv() {
    if (m_playerIptvPager.loading || !m_playerIptvPager.hasMore || !m_playerIptvPager.hasCursor) return;
    fetchIptvPage(true, m_playerIptvRequest.token(), true);
}

void HubClient::toggleIptvFavorite(int id) {
    callRpcAsync(QStringLiteral("iptv.toggle_fav"), {{QStringLiteral("id"), id}}, 5000,
                 [this, id](bool ok, const QVariantMap &res) {
                     if (!ok) return;
                     const bool hasServerFav = res.contains(QStringLiteral("isFavorite"));
                     const bool serverFav = res.value(QStringLiteral("isFavorite")).toBool();
                     auto resolveFav = [&](IptvChannelModel *model) -> bool {
                         if (hasServerFav) return serverFav;
                         const int row = model ? model->rowOfId(id) : -1;
                         return row >= 0 ? !model->itemAt(row).value(QStringLiteral("isFavorite")).toBool() : true;
                     };
                     if (m_iptvModel) {
                         m_iptvModel->setFavoriteById(id, resolveFav(m_iptvModel));
                     }
                     if (m_playerIptvModel) {
                         m_playerIptvModel->setFavoriteById(id, resolveFav(m_playerIptvModel));
                     }
                 });
}

void HubClient::clearIptv() {
    if (m_iptvImportEpgTimer) m_iptvImportEpgTimer->stop();
    callRpcAsync(QStringLiteral("iptv.clear"), {}, 5000, [this](bool ok, const QVariantMap &) {
        if (ok) {
            m_iptvPager.group.clear();
            m_iptvPager.query.clear();
            m_playerIptvPager.group.clear();
            m_playerIptvPager.query.clear();
            m_playerIptvPager.total = 0;
            m_playerIptvPager.hasMore = false;
            m_playerIptvPager.hasCursor = false;
            m_playerIptvPager.loaded = false;
            if (m_playerIptvModel) m_playerIptvModel->clear();
            emit playerIptvChanged();
            refreshIptv();
            emit toastMessage(QStringLiteral("直播频道已清空"), false);
        }
    });
}

void HubClient::refreshSettings() {
    const uint64_t seq = m_settingsRequest.begin();
    callRpcAsync(QStringLiteral("settings.get"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && m_settingsRequest.isCurrent(seq)) {
            m_settings = res.value(QStringLiteral("settings")).toMap();
            emit settingsChanged();
            emit settingsLoaded();
        }
    });
}

void HubClient::setSetting(const QString &key, const QString &value) {
    if (key.isEmpty()) return;
    if (m_settings.value(key).toString() == value) return;
    const bool hadPrevious = m_settings.contains(key);
    const QString previous = m_settings.value(key).toString();
    m_settings[key] = value;
    // Emit targeted settingUpdated (NOT full settingsLoaded!) so changing 1 toggle NEVER replays 20+ settings!
    emit settingUpdated(key, value);
    callRpcAsync(QStringLiteral("settings.set"), {{QStringLiteral("key"), key}, {QStringLiteral("value"), value}}, 5000,
                 [this, key, value, hadPrevious, previous](bool ok, const QVariantMap &res) {
                     if (ok) {
                         if (key == QStringLiteral("mcp_read_only")) {
                             refreshMcpInfo();
                         }
                         return;
                     }
                     // Only roll back if this failed write is still the current optimistic value.
                     if (m_settings.value(key).toString() != value) return;
                     if (hadPrevious) {
                         m_settings[key] = previous;
                     } else {
                         m_settings.remove(key);
                     }
                     emit settingUpdated(key, hadPrevious ? previous : QString());
                     const QString err = res.value(QStringLiteral("error")).toString().trimmed();
                     emit toastMessage(err.isEmpty()
                                           ? QStringLiteral("设置保存失败：%1").arg(key)
                                           : QStringLiteral("设置保存失败：%1").arg(err),
                                       true);
                 });
}

void HubClient::applyPlaybackProfile(const QString &profile) {
    callRpcAsync(QStringLiteral("settings.apply_profile"),
        {{QStringLiteral("schemaVersion"), 1}, {QStringLiteral("profile"), profile}}, 5000,
        [this](bool ok, const QVariantMap &result) {
            if (ok) {
                refreshSettings();
            } else {
                emit toastMessage(result.value(QStringLiteral("error")).toString(), true);
            }
        });
}

void HubClient::resetSettings() {
    callRpcAsync(QStringLiteral("settings.reset"), {}, 5000, [this](bool ok, const QVariantMap &res) {
        if (ok) {
            m_settings.clear();
            emit settingsChanged();
            emit settingsLoaded();
            refreshMcpInfo();
            emit toastMessage(QStringLiteral("所有设置已恢复默认值"), false);
        } else {
            const QString err = res.value(QStringLiteral("error")).toString().trimmed();
            emit toastMessage(err.isEmpty()
                                  ? QStringLiteral("恢复默认设置失败")
                                  : QStringLiteral("恢复默认设置失败：%1").arg(err),
                              true);
        }
    });
}

QString HubClient::getSetting(const QString &key, const QString &fallback) const {
    return m_settings.contains(key) ? m_settings.value(key).toString() : fallback;
}

void HubClient::refreshMcpInfo() {
    const uint64_t seq = m_mcpInfoRequest.begin();
    callRpcAsync(QStringLiteral("hub.mcp_info"), {}, 4000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && m_mcpInfoRequest.isCurrent(seq)) {
            m_mcpInfo = res;
            emit mcpInfoChanged();
        }
    });
}

void HubClient::requestFramePreview(const QString &path, double timestampSec) {
    if (path.isEmpty() || path.contains(QStringLiteral("://"))) return;
    const uint64_t seq = m_previewRequest.begin();
    callRpcAsync(QStringLiteral("player.frame_preview"),
                 {{QStringLiteral("path"), path}, {QStringLiteral("timestamp"), timestampSec}}, 4000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (ok && m_previewRequest.isCurrent(seq) && res.value(QStringLiteral("ok")).toBool()) {
                         emit framePreviewReady(res.value(QStringLiteral("imagePath")).toString(),
                                                res.value(QStringLiteral("timestamp")).toDouble());
                     }
                 });
}


} // namespace luma
