#include "ipc/HubClient.hpp"
#include "core/UrlSanitizer.hpp"

#include <QSet>
#include <algorithm>

namespace luma {

void HubClient::generateTicket(const QString &path, const QString &title, int rating, const QString &note, const QString &specs, int sourceId, double timestampSec) {
    if (m_generatingTicket) return;
    m_generatingTicket = true;
    emit ticketGenerationChanged();
    QVariantMap params;
    params[QStringLiteral("path")] = UrlSanitizer::redact(path);
    params[QStringLiteral("title")] = title;
    params[QStringLiteral("rating")] = rating;
    params[QStringLiteral("note")] = note;
    params[QStringLiteral("specs")] = specs;
    params[QStringLiteral("sourceId")] = sourceId;
    if (timestampSec >= 0.0) {
        params[QStringLiteral("timestampSec")] = timestampSec;
    }
    callRpcAsync(QStringLiteral("tickets.create"), params, 25000, [this](bool ok, const QVariantMap &res) {
        m_generatingTicket = false;
        emit ticketGenerationChanged();
        const bool created = ok && res.value(QStringLiteral("ok")).toBool();
        if (created) {
            refreshTickets();
            emit toastMessage(QStringLiteral("已生成纪念票根并截取影片剧照与色带"), false);
        } else {
            emit toastMessage(QStringLiteral("生成票根失败：luma-hub 未连接或抽帧超时"), true);
        }
        emit ticketCreated(created);
    });
}

void HubClient::generateTicketRich(const QString &path,
                                   const QString &title,
                                   int rating,
                                   const QString &note,
                                   const QString &specs,
                                   int sourceId,
                                   double timestampSec,
                                   const QString &materialTheme,
                                   const QString &stillPath,
                                   const QVariantList &extraScrapbookFrames) {
    if (m_generatingTicket) return;
    m_generatingTicket = true;
    emit ticketGenerationChanged();

    QVariantMap params;
    params[QStringLiteral("path")] = UrlSanitizer::redact(path.trimmed());
    params[QStringLiteral("title")] = title;
    params[QStringLiteral("rating")] = rating;
    params[QStringLiteral("note")] = note;
    params[QStringLiteral("specs")] = specs;
    params[QStringLiteral("sourceId")] = sourceId;
    if (timestampSec >= 0.0) {
        params[QStringLiteral("timestampSec")] = timestampSec;
    }
    const QString theme = materialTheme.trimmed().isEmpty() ? QStringLiteral("classic") : materialTheme.trimmed();
    params[QStringLiteral("materialTheme")] = theme;
    if (!stillPath.trimmed().isEmpty()) {
        params[QStringLiteral("stillPath")] = stillPath.trimmed();
    }
    const bool hasExtraScrapbook = !extraScrapbookFrames.isEmpty();
    if (hasExtraScrapbook) {
        params[QStringLiteral("extraScrapbookFrames")] = extraScrapbookFrames;
    }

    const uint64_t sessionId = m_forgeSession;
    callRpcAsync(QStringLiteral("tickets.create"), params, 30000,
                 [this, hasExtraScrapbook, sessionId](bool ok, const QVariantMap &res) {
                     const bool currentSession = (sessionId == m_forgeSession);
                     if (currentSession) {
                         m_generatingTicket = false;
                         emit ticketGenerationChanged();
                     }
                     const bool created = ok && res.value(QStringLiteral("ok")).toBool();
                     const QVariantMap ticketMap = created ? res.value(QStringLiteral("ticket")).toMap() : QVariantMap{};
                     if (created) {
                         refreshTickets();
                         if (hasExtraScrapbook) {
                             refreshScrapbook();
                         }
                         if (currentSession) {
                             emit toastMessage(hasExtraScrapbook
                                                   ? QStringLiteral("纪念票根铸造完成，其余抽卡剧照已收入分镜本")
                                                   : QStringLiteral("纪念票根已铸造典藏"),
                                               false);
                         }
                     } else if (currentSession) {
                         const QString err = res.value(QStringLiteral("error")).toString().trimmed();
                         emit toastMessage(err.isEmpty()
                                               ? QStringLiteral("铸造票根失败：luma-hub 未连接或抽帧超时")
                                               : (QStringLiteral("铸造票根失败：") + err),
                                           true);
                     }
                     emit ticketCreated(created);
                     emit ticketForged(created, ticketMap, sessionId);
                 });
}

void HubClient::updateTicket(int id, const QVariantMap &patch) {
    if (id <= 0) {
        emit ticketUpdated(false, id);
        return;
    }
    QVariantMap params;
    for (auto it = patch.cbegin(); it != patch.cend(); ++it) {
        if (it.key() != QStringLiteral("id")) {
            params.insert(it.key(), it.value());
        }
    }
    params[QStringLiteral("id")] = id;
    callRpcAsync(QStringLiteral("tickets.update"), params, 8000, [this, id, patch](bool ok, const QVariantMap &res) {
        const bool updated = ok && res.value(QStringLiteral("ok")).toBool();
        if (updated) {
            bool mutated = false;
            for (int i = 0; i < m_tickets.size(); ++i) {
                QVariantMap ticket = m_tickets[i].toMap();
                if (ticket.value(QStringLiteral("id")).toInt() != id) continue;

                if (patch.contains(QStringLiteral("title"))) {
                    const QString t = patch.value(QStringLiteral("title")).toString().trimmed();
                    if (!t.isEmpty()) {
                        ticket[QStringLiteral("title")] = t;
                    }
                }
                if (patch.contains(QStringLiteral("note"))) {
                    ticket[QStringLiteral("note")] = patch.value(QStringLiteral("note")).toString();
                }
                if (patch.contains(QStringLiteral("rating"))) {
                    ticket[QStringLiteral("rating")] = std::clamp(patch.value(QStringLiteral("rating")).toInt(), 1, 5);
                }
                if (patch.contains(QStringLiteral("materialTheme"))) {
                    const QString m = patch.value(QStringLiteral("materialTheme")).toString().trimmed();
                    QString normalized = QStringLiteral("classic");
                    if (m == QStringLiteral("classic") || m == QStringLiteral("swiss")
                        || m == QStringLiteral("film") || m == QStringLiteral("hanken")
                        || m == QStringLiteral("holo") || m == QStringLiteral("velvet")) {
                        normalized = m;
                    } else if (m == QStringLiteral("obsidian")) {
                        normalized = QStringLiteral("velvet");
                    }
                    ticket[QStringLiteral("materialTheme")] = normalized;
                }
                if (patch.contains(QStringLiteral("stillPath"))) {
                    const QString sp = patch.value(QStringLiteral("stillPath")).toString().trimmed();
                    if (!sp.isEmpty()) {
                        ticket[QStringLiteral("stillPath")] = sp;
                    }
                }
                if (patch.contains(QStringLiteral("stillTimestampSec"))) {
                    const double ts = patch.value(QStringLiteral("stillTimestampSec")).toDouble();
                    if (std::isfinite(ts) && ts >= 0.0) {
                        ticket[QStringLiteral("stillTimestampSec")] = ts;
                    }
                }
                QString accent = res.value(QStringLiteral("accentColor")).toString().trimmed();
                if (accent.isEmpty() && patch.contains(QStringLiteral("accentColor"))) {
                    accent = patch.value(QStringLiteral("accentColor")).toString().trimmed();
                }
                if (!accent.isEmpty()) {
                    ticket[QStringLiteral("accentColor")] = accent;
                }

                m_tickets[i] = ticket;
                mutated = true;
                break;
            }
            if (mutated) {
                m_ticketsRequest.invalidate();
                emit ticketsChanged();
            }
            emit toastMessage(QStringLiteral("票根信息已更新"), false);
        } else {
            emit toastMessage(QStringLiteral("更新票根失败：luma-hub 未连接"), true);
        }
        emit ticketUpdated(updated, id);
    });
}

quint64 HubClient::beginForgeSession() {
    ++m_forgeSession;
    if (m_generatingTicket) {
        m_generatingTicket = false;
        emit ticketGenerationChanged();
    }
    if (m_forgingFrames || !m_forgeFrames.isEmpty() || m_forgeDurationSec != 0.0) {
        m_forgingFrames = false;
        m_forgeFrames.clear();
        m_forgeDurationSec = 0.0;
        emit forgeFramesChanged();
    }
    return static_cast<quint64>(m_forgeSession);
}

void HubClient::invalidateForgeSession() {
    (void)beginForgeSession();
}

void HubClient::extractForgeFrames(const QString &path, int count, bool freshDraw) {
    const QString cleanPath = UrlSanitizer::redact(path.trimmed());
    const uint64_t seq = m_forgeRequest.begin();
    const uint64_t sessionId = m_forgeSession;
    if (cleanPath.isEmpty()) {
        m_forgingFrames = false;
        m_forgeFrames.clear();
        m_forgeDurationSec = 0.0;
        emit forgeFramesChanged();
        emit forgeFramesReady(false, m_forgeFrames, 0.0, sessionId);
        return;
    }

    m_forgingFrames = true;
    emit forgeFramesChanged();

    qint64 seed = 0;
    if (freshDraw) {
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        seed = (((nowMs & 0xFFFFFFFFFFLL) << 8) ^ static_cast<qint64>(seq & 0xFF)) | 1LL;
    }

    QVariantMap params;
    params[QStringLiteral("path")] = cleanPath;
    params[QStringLiteral("count")] = std::clamp(count, 1, 16);
    params[QStringLiteral("seed")] = seed;

    callRpcAsync(QStringLiteral("media.extract_forge_frames"), params, 30000,
                 [this, seq, sessionId, freshDraw](bool ok, const QVariantMap &res) {
                     if (!m_forgeRequest.isCurrent(seq) || sessionId != m_forgeSession) return;
                     m_forgingFrames = false;
                     const bool succeeded = ok && res.value(QStringLiteral("ok")).toBool();
                     if (succeeded) {
                         m_forgeFrames = res.value(QStringLiteral("frames")).toList();
                         m_forgeDurationSec = std::max(0.0, res.value(QStringLiteral("durationSec")).toDouble());
                     } else if (!freshDraw) {
                         m_forgeFrames.clear();
                         m_forgeDurationSec = 0.0;
                     }
                     emit forgeFramesChanged();
                     emit forgeFramesReady(succeeded, m_forgeFrames, m_forgeDurationSec, sessionId);
                 });
}

void HubClient::extractSingleFrame(const QString &path, double timestampSec) {
    const QString cleanPath = UrlSanitizer::redact(path.trimmed());
    const double clampedTs = std::max(0.0, timestampSec);
    const uint64_t sessionId = m_forgeSession;
    if (cleanPath.isEmpty()) {
        emit singleFrameReady(false, QString(), clampedTs, QString(), sessionId);
        return;
    }

    const uint64_t seq = m_singleFrameRequest.begin();
    QVariantMap params;
    params[QStringLiteral("path")] = cleanPath;
    params[QStringLiteral("timestampSec")] = clampedTs;

    callRpcAsync(QStringLiteral("media.extract_single_frame"), params, 15000,
                 [this, seq, sessionId, clampedTs](bool ok, const QVariantMap &res) {
                     if (!m_singleFrameRequest.isCurrent(seq) || sessionId != m_forgeSession) return;
                     const bool succeeded = ok && res.value(QStringLiteral("ok")).toBool();
                     const QString imgPath = succeeded ? res.value(QStringLiteral("imagePath")).toString() : QString();
                     const double ts = res.contains(QStringLiteral("timestampSec"))
                                           ? res.value(QStringLiteral("timestampSec")).toDouble()
                                           : clampedTs;
                     const QString accentHex = succeeded ? res.value(QStringLiteral("accentHex")).toString() : QString();
                     emit singleFrameReady(succeeded, imgPath, ts, accentHex, sessionId);
                 });
}

void HubClient::extractTicketAudioClip(int ticketId,
                                       const QString &path,
                                       const QString &title,
                                       double timestampSec,
                                       bool randomMode,
                                       double durationSec) {
    const QString cleanPath = UrlSanitizer::redact(path.trimmed());
    const uint64_t seq = m_ticketAudioRequest.begin();
    if (cleanPath.isEmpty()) {
        if (m_extractingTicketAudio) {
            m_extractingTicketAudio = false;
            emit ticketAudioStateChanged();
        }
        const QString err = QStringLiteral("缺少影片路径，无法提取票根原声");
        emit toastMessage(err, true);
        emit ticketAudioClipReady(false, ticketId, title, QString(), 0.0, 0.0, QVariantList{}, err);
        return;
    }

    if (!m_extractingTicketAudio) {
        m_extractingTicketAudio = true;
        emit ticketAudioStateChanged();
    }

    QVariantMap params;
    params[QStringLiteral("path")] = cleanPath;
    params[QStringLiteral("timestampSec")] = timestampSec;
    params[QStringLiteral("randomMode")] = randomMode;
    params[QStringLiteral("durationSec")] = std::clamp(durationSec, 3.0, 60.0);

    callRpcAsync(QStringLiteral("tickets.extract_audio_clip"), params, 25000,
                 [this, seq, ticketId, title](bool ok, const QVariantMap &res) {
                     if (!m_ticketAudioRequest.isCurrent(seq)) return;
                     m_extractingTicketAudio = false;
                     emit ticketAudioStateChanged();

                     const bool succeeded = ok && res.value(QStringLiteral("ok")).toBool();
                     const QString audioPath = succeeded ? res.value(QStringLiteral("audioPath")).toString() : QString();
                     const double ts = res.value(QStringLiteral("timestampSec")).toDouble();
                     const double clipDur = res.value(QStringLiteral("clipDurationSec")).toDouble();
                     const QVariantList waveform = succeeded ? res.value(QStringLiteral("waveform")).toList() : QVariantList{};
                     QString errMsg = succeeded ? QString() : res.value(QStringLiteral("error")).toString().trimmed();
                     if (!succeeded) {
                         if (errMsg.isEmpty()) {
                             errMsg = ok ? QStringLiteral("无法提取原声片段：影片可能无音轨或文件不可用")
                                         : QStringLiteral("提取原声片段失败：luma-hub 未连接或处理超时");
                         }
                         emit toastMessage(errMsg, true);
                     }
                     emit ticketAudioClipReady(succeeded, ticketId, title, audioPath, ts, clipDur, waveform, errMsg);
                 });
}

void HubClient::fetchDialogueCues(const QString &mediaPath, int limit) {
    const QString cleanPath = UrlSanitizer::redact(mediaPath.trimmed());
    const uint64_t seq = m_dialogueCuesRequest.begin();
    if (cleanPath.isEmpty()) {
        if (!m_activeDialogueCues.isEmpty()) {
            m_activeDialogueCues.clear();
            emit activeDialogueCuesChanged();
        }
        return;
    }
    QVariantMap params;
    params[QStringLiteral("mediaPath")] = cleanPath;
    params[QStringLiteral("limit")] = std::clamp(limit, 1, 2000);
    callRpcAsync(QStringLiteral("dialogue.list_for_media"), params, 5000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (!m_dialogueCuesRequest.isCurrent(seq)) return;
                     m_activeDialogueCues = (ok && res.value(QStringLiteral("ok")).toBool())
                                                ? res.value(QStringLiteral("cues")).toList()
                                                : QVariantList{};
                     emit activeDialogueCuesChanged();
                 },
                 [this, seq]() { return !m_dialogueCuesRequest.isCurrent(seq); });
}

void HubClient::captureStillAsCover(const QString &path, double timestampSec) {
    const QString cleanPath = UrlSanitizer::redact(path);
    if (cleanPath.isEmpty()) return;
    QVariantMap params;
    params[QStringLiteral("path")] = cleanPath;
    params[QStringLiteral("timestamp")] = timestampSec;
    callRpcAsync(QStringLiteral("media.capture_still"), params, 15000, [this, cleanPath](bool ok, const QVariantMap &res) {
        if (ok && res.value(QStringLiteral("ok")).toBool()) {
            const QString stillPath = res.value(QStringLiteral("stillPath")).toString().trimmed();
            const QString accentColor = res.value(QStringLiteral("accentColor")).toString().trimmed();

            auto applyMediaArtwork = [&](QVariantMap &item) -> bool {
                bool changed = false;
                if (!stillPath.isEmpty()) {
                    if (item.value(QStringLiteral("posterPath")).toString() != stillPath) {
                        item[QStringLiteral("posterPath")] = stillPath;
                        changed = true;
                    }
                    if (item.value(QStringLiteral("backdropPath")).toString() != stillPath) {
                        item[QStringLiteral("backdropPath")] = stillPath;
                        changed = true;
                    }
                }
                if (!accentColor.isEmpty() && item.value(QStringLiteral("accentColor")).toString() != accentColor) {
                    item[QStringLiteral("accentColor")] = accentColor;
                    changed = true;
                }
                return changed;
            };

            int modelUpdated = 0;
            if (m_libraryModel && (!stillPath.isEmpty() || !accentColor.isEmpty())) {
                QVariantMap patch;
                patch[QStringLiteral("path")] = cleanPath;
                if (!stillPath.isEmpty()) {
                    patch[QStringLiteral("posterPath")] = stillPath;
                    patch[QStringLiteral("backdropPath")] = stillPath;
                }
                if (!accentColor.isEmpty()) {
                    patch[QStringLiteral("accentColor")] = accentColor;
                }
                modelUpdated = m_libraryModel->patchArtworkBatch(QVariantList{patch});
            }
            if (modelUpdated > 0) {
                bumpLibraryRevision();
                emit libraryChanged();
            }

            bool allMutated = false;
            const auto catIt = m_catalogPathIndex.constFind(cleanPath);
            if (catIt != m_catalogPathIndex.constEnd()) {
                const int idx = catIt.value();
                if (idx >= 0 && idx < m_catalogProjection.size()) {
                    CompactCatalogItem &entry = m_catalogProjection[idx];
                    if (!stillPath.isEmpty()) {
                        if (entry.posterPath != stillPath) {
                            entry.posterPath = stillPath;
                            allMutated = true;
                        }
                        if (entry.backdropPath != stillPath) {
                            entry.backdropPath = stillPath;
                            allMutated = true;
                        }
                    }
                    if (!accentColor.isEmpty() && entry.accentColor != accentColor) {
                        entry.accentColor = accentColor;
                        allMutated = true;
                    }
                }
            }
            if (allMutated) {
                bumpLibraryRevision();
                emit allLibraryChanged();
            }

            bool histMutated = false;
            for (int i = 0; i < m_historyItems.size(); ++i) {
                QVariantMap item = m_historyItems[i].toMap();
                if (item.value(QStringLiteral("path")).toString() == cleanPath && applyMediaArtwork(item)) {
                    m_historyItems[i] = item;
                    histMutated = true;
                }
            }
            if (histMutated) {
                emit historyChanged();
            }

            bool favMutated = false;
            for (int i = 0; i < m_favoriteItems.size(); ++i) {
                QVariantMap item = m_favoriteItems[i].toMap();
                if (item.value(QStringLiteral("path")).toString() == cleanPath && applyMediaArtwork(item)) {
                    m_favoriteItems[i] = item;
                    favMutated = true;
                }
            }
            if (favMutated) {
                emit favoritesChanged();
            }

            bool ticketsMutated = false;
            for (int i = 0; i < m_tickets.size(); ++i) {
                QVariantMap ticket = m_tickets[i].toMap();
                if (ticket.value(QStringLiteral("path")).toString() != cleanPath) continue;
                bool touched = false;
                if (!stillPath.isEmpty() && ticket.value(QStringLiteral("stillPath")).toString().trimmed().isEmpty()) {
                    ticket[QStringLiteral("stillPath")] = stillPath;
                    touched = true;
                }
                if (!accentColor.isEmpty() && ticket.value(QStringLiteral("accentColor")).toString().trimmed().isEmpty()) {
                    ticket[QStringLiteral("accentColor")] = accentColor;
                    touched = true;
                }
                if (touched) {
                    m_tickets[i] = ticket;
                    ticketsMutated = true;
                }
            }
            if (ticketsMutated) {
                emit ticketsChanged();
            }

            emit toastMessage(QStringLiteral("已截取当前高清静帧设为影片展示封面"), false);
        } else {
            emit toastMessage(QStringLiteral("截取封面静帧失败：仅支持本地视频文件"), true);
        }
    });
}

void HubClient::deleteTicket(int id) {
    callRpcAsync(QStringLiteral("tickets.delete"), {{QStringLiteral("id"), id}}, 5000, [this, id](bool ok, const QVariantMap &) {
        if (ok) {
            bool mutated = false;
            for (int i = m_tickets.size() - 1; i >= 0; --i) {
                if (m_tickets[i].toMap().value(QStringLiteral("id")).toInt() == id) {
                    m_tickets.removeAt(i);
                    mutated = true;
                }
            }
            if (mutated) {
                m_ticketsRequest.invalidate();
                emit ticketsChanged();
            }
        }
    });
}

void HubClient::refreshTickets() {
    const uint64_t seq = m_ticketsRequest.begin();
    callRpcAsync(QStringLiteral("tickets.list"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && m_ticketsRequest.isCurrent(seq)) {
            m_tickets = res.value(QStringLiteral("tickets")).toList();
            emit ticketsChanged();
        }
    }, [this, seq]() { return !m_ticketsRequest.isCurrent(seq); });
}


} // namespace luma
