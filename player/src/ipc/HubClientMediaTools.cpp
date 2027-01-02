#include "ipc/HubClient.hpp"
#include "core/UrlSanitizer.hpp"

#include <QClipboard>
#include <QColor>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFont>
#include <QGuiApplication>
#include <QImage>
#include <QLinearGradient>
#include <QPainter>
#include <QRegularExpression>
#include <QStandardPaths>
#include <algorithm>
#include <cmath>

namespace luma {

void HubClient::searchDialogue(const QString &query, int limit) {
    const QString q = query.trimmed();
    const uint64_t seq = m_dialogueRequest.begin();
    bool isPureAscii = true;
    for (const QChar &ch : q) {
        if (ch.unicode() > 0x7F) {
            isPureAscii = false;
            break;
        }
    }
    const int minLen = isPureAscii ? 3 : 2;
    if (q.size() < minLen) {
        if (!m_dialogueHits.isEmpty() || m_dialogueSearching) {
            m_dialogueHits.clear();
            m_dialogueSearching = false;
            emit dialogueHitsChanged();
        }
        return;
    }
    m_dialogueSearching = true;
    emit dialogueHitsChanged();
    callRpcAsync(QStringLiteral("dialogue.search"),
                 {{QStringLiteral("query"), q}, {QStringLiteral("limit"), std::clamp(limit, 1, 60)}},
                 5000,
                 [this, seq](bool ok, const QVariantMap &res) {
                     if (!m_dialogueRequest.isCurrent(seq)) return;
                     m_dialogueSearching = false;
                     m_dialogueHits = ok ? res.value(QStringLiteral("hits")).toList() : QVariantList{};
                     emit dialogueHitsChanged();
                 },
                 [this, seq]() { return !m_dialogueRequest.isCurrent(seq); });
}

void HubClient::clearDialogueHits() {
    m_dialogueRequest.invalidate();
    if (!m_dialogueHits.isEmpty() || m_dialogueSearching) {
        m_dialogueHits.clear();
        m_dialogueSearching = false;
        emit dialogueHitsChanged();
    }
}

void HubClient::indexDialogues(const QString &mediaPath) {
    QVariantMap params;
    if (!mediaPath.trimmed().isEmpty()) {
        params[QStringLiteral("mediaPath")] = UrlSanitizer::redact(mediaPath.trimmed());
    }
    params[QStringLiteral("allowEmbedded")] = true;
    callRpcAsync(QStringLiteral("dialogue.index"), params, 60000, [this](bool ok, const QVariantMap &res) {
        if (ok && res.value(QStringLiteral("ok")).toBool()) {
            const int files = res.value(QStringLiteral("indexedFiles")).toInt();
            const int cues = res.value(QStringLiteral("indexedCues")).toInt();
            if (cues > 0) {
                emit toastMessage(QStringLiteral("台词索引完成：%1 部影片 · %2 条对白支持瞬移搜索").arg(files).arg(cues), false);
            } else {
                emit toastMessage(QStringLiteral("未检测到新的外挂或内封文本字幕"), false);
            }
        } else {
            emit toastMessage(QStringLiteral("台词索引失败：luma-hub 未连接"), true);
        }
    });
}

void HubClient::captureScrapbookFrame(const QString &mediaPath,
                                      const QString &title,
                                      double timestampSec,
                                      const QString &subtitleText,
                                      const QString &note) {
    const QString cleanPath = UrlSanitizer::redact(mediaPath.trimmed());
    if (cleanPath.isEmpty() || m_capturingScrapbook) return;
    m_capturingScrapbook = true;
    emit scrapbookChanged();
    QVariantMap params;
    params[QStringLiteral("mediaPath")] = cleanPath;
    params[QStringLiteral("title")] = title.trimmed().isEmpty() ? QStringLiteral("Untitled") : title.trimmed();
    params[QStringLiteral("timestampSec")] = std::max(0.0, timestampSec);
    params[QStringLiteral("subtitleText")] = subtitleText.trimmed();
    params[QStringLiteral("note")] = note.trimmed();
    callRpcAsync(QStringLiteral("scrapbook.capture"), params, 18000, [this](bool ok, const QVariantMap &res) {
        m_capturingScrapbook = false;
        const bool saved = ok && res.value(QStringLiteral("ok")).toBool();
        const QVariantMap frame = res.value(QStringLiteral("frame")).toMap();
        if (saved) {
            refreshScrapbook();
            const QString sub = frame.value(QStringLiteral("subtitleText")).toString().trimmed();
            emit toastMessage(sub.isEmpty()
                                  ? QStringLiteral("已定格名场面静帧与 5 色 Oklab 色卡 · 收入分镜本")
                                  : QStringLiteral("已定格名场面与台词「%1」· 收入分镜本").arg(sub.left(24)),
                              false);
        } else {
            emit toastMessage(QStringLiteral("定格名场面失败：luma-hub 未连接或文件不可读"), true);
        }
        emit scrapbookChanged();
        emit scrapbookCaptured(saved, frame);
    });
}

void HubClient::refreshScrapbook(const QString &mediaPathFilter) {
    QVariantMap params;
    if (!mediaPathFilter.trimmed().isEmpty()) {
        params[QStringLiteral("mediaPath")] = UrlSanitizer::redact(mediaPathFilter.trimmed());
    }
    const uint64_t seq = m_scrapbookRequest.begin();
    callRpcAsync(QStringLiteral("scrapbook.list"), params, 6000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && m_scrapbookRequest.isCurrent(seq)) {
            m_scrapbookFrames = res.value(QStringLiteral("frames")).toList();
            emit scrapbookChanged();
        }
    }, [this, seq]() { return !m_scrapbookRequest.isCurrent(seq); });
}

void HubClient::deleteScrapbookFrame(int id) {
    if (id <= 0) return;
    callRpcAsync(QStringLiteral("scrapbook.delete"), {{QStringLiteral("id"), id}}, 5000, [this, id](bool ok, const QVariantMap &) {
        if (ok) {
            bool mutated = false;
            for (int i = m_scrapbookFrames.size() - 1; i >= 0; --i) {
                if (m_scrapbookFrames[i].toMap().value(QStringLiteral("id")).toInt() == id) {
                    m_scrapbookFrames.removeAt(i);
                    mutated = true;
                }
            }
            if (mutated) {
                m_scrapbookRequest.invalidate();
                emit scrapbookChanged();
            }
            emit toastMessage(QStringLiteral("已从分镜本移除该静帧"), false);
        }
    });
}

QString HubClient::stitchScrapbookFrames(const QVariantList &frames, const QString &filmTitle) {
    if (frames.isEmpty()) {
        emit toastMessage(QStringLiteral("请先选择 2～4 张分镜静帧再拼接台词长图"), true);
        return QString();
    }
    struct Panel {
        QImage img;
        QString subtitle;
        double tsSec = 0.0;
        QString title;
        QStringList palette;
    };
    QList<Panel> panels;
    const int maxPanels = std::min<int>(static_cast<int>(frames.size()), 4);
    for (int i = 0; i < maxPanels; ++i) {
        const QVariantMap m = frames[i].toMap();
        const QString imgPath = m.value(QStringLiteral("imagePath")).toString();
        QImage img(imgPath);
        if (img.isNull()) continue;
        Panel p;
        p.img = img.convertToFormat(QImage::Format_ARGB32);
        p.subtitle = m.value(QStringLiteral("subtitleText")).toString().trimmed();
        p.tsSec = m.value(QStringLiteral("timestampSec")).toDouble();
        p.title = m.value(QStringLiteral("title")).toString().trimmed();
        for (const QVariant &c : m.value(QStringLiteral("palette")).toList()) {
            const QString hex = c.toString().trimmed();
            if (hex.startsWith(QLatin1Char('#'))) p.palette << hex;
        }
        panels.push_back(std::move(p));
    }
    if (panels.isEmpty()) {
        emit toastMessage(QStringLiteral("所选分镜静帧图片不存在，无法拼接"), true);
        return QString();
    }

    // Cinema Atelier Multi-Panel Dialogue Strip layout (1280px wide, darkroom border, gold-ivory subtitle engraving)
    const int canvasW = 1280;
    const int margin = 36;
    const int frameW = canvasW - margin * 2;
    const int gap = 14;
    const int headerH = 64;
    const int footerH = 74;

    QList<int> panelHeights;
    int totalPanelsH = 0;
    for (int i = 0; i < panels.size(); ++i) {
        const double aspect = (panels[i].img.width() > 0 && panels[i].img.height() > 0)
                                  ? static_cast<double>(panels[i].img.height()) / panels[i].img.width()
                                  : (9.0 / 16.0);
        // Classic cinema subtitle strip: first panel shows full composition; subsequent panels crop sleek cinema widescreen strip if >= 3 panels
        const double targetRatio = (panels.size() >= 3 && i > 0) ? std::min(aspect, 0.42) : std::clamp(aspect, 0.40, 0.62);
        const int ph = std::max(220, static_cast<int>(std::lround(frameW * targetRatio)));
        panelHeights.push_back(ph);
        totalPanelsH += ph + (i > 0 ? gap : 0);
    }

    const int canvasH = headerH + totalPanelsH + footerH + margin;
    QImage out(canvasW, canvasH, QImage::Format_ARGB32);
    out.fill(QColor(QStringLiteral("#090a0d")));

    QPainter painter(&out);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);

    // Header: film title + subtle gold rule
    const QString displayTitle = !filmTitle.trimmed().isEmpty()
                                     ? filmTitle.trimmed()
                                     : panels.first().title;
    QFont titleFont(QStringLiteral("Noto Sans CJK SC"), 18, QFont::DemiBold);
    painter.setFont(titleFont);
    painter.setPen(QColor(QStringLiteral("#f5f4f0")));
    painter.drawText(QRect(margin, 18, frameW - 220, 34), Qt::AlignLeft | Qt::AlignVCenter, displayTitle);

    QFont monoFont(QStringLiteral("JetBrains Mono"), 11, QFont::Medium);
    painter.setFont(monoFont);
    painter.setPen(QColor(QStringLiteral("#9ca3af")));
    painter.drawText(QRect(canvasW - margin - 220, 20, 220, 30),
                     Qt::AlignRight | Qt::AlignVCenter,
                     QStringLiteral("LUMACINEMA · %1 FRAMES").arg(panels.size()));

    painter.setPen(QColor(255, 255, 255, 28));
    painter.drawLine(margin, headerH - 8, canvasW - margin, headerH - 8);

    // Draw each film panel + bottom cinema subtitle scrim + engraved dialogue
    int curY = headerH;
    QFont subFont(QStringLiteral("Noto Sans CJK SC"), 22, QFont::Medium);
    QFont tcFont(QStringLiteral("JetBrains Mono"), 10, QFont::Normal);

    auto fmtTc = [](double sec) -> QString {
        const int s = std::max(0, static_cast<int>(std::floor(sec)));
        const int hh = s / 3600;
        const int mm = (s % 3600) / 60;
        const int ss = s % 60;
        return hh > 0 ? QStringLiteral("%1:%2:%3")
                            .arg(hh, 2, 10, QLatin1Char('0'))
                            .arg(mm, 2, 10, QLatin1Char('0'))
                            .arg(ss, 2, 10, QLatin1Char('0'))
                      : QStringLiteral("%1:%2")
                            .arg(mm, 2, 10, QLatin1Char('0'))
                            .arg(ss, 2, 10, QLatin1Char('0'));
    };

    for (int i = 0; i < panels.size(); ++i) {
        const Panel &p = panels[i];
        const int ph = panelHeights[i];
        const QRect dst(margin, curY, frameW, ph);

        // Aspect-fill crop centered on lower-middle cinema composition
        const QImage scaled = p.img.scaled(frameW, ph, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
        const int sx = std::max(0, (scaled.width() - frameW) / 2);
        const int sy = std::max(0, static_cast<int>((scaled.height() - ph) * 0.62));
        painter.drawImage(dst, scaled, QRect(sx, sy, frameW, ph));

        // Cinema bottom gradient scrim for effortless subtitle legibility
        const int scrimH = std::min(ph / 2, 120);
        QLinearGradient scrim(0, dst.bottom() - scrimH, 0, dst.bottom());
        scrim.setColorAt(0.0, QColor(8, 9, 12, 0));
        scrim.setColorAt(0.55, QColor(8, 9, 12, 145));
        scrim.setColorAt(1.0, QColor(8, 9, 12, 225));
        painter.fillRect(QRect(dst.left(), dst.bottom() - scrimH, dst.width(), scrimH + 1), scrim);

        // Subtle archival border
        painter.setPen(QColor(255, 255, 255, 34));
        painter.drawRect(dst);

        // Tiny top-right timecode stamp
        painter.setFont(tcFont);
        painter.setPen(QColor(245, 244, 240, 170));
        painter.drawText(QRect(dst.right() - 100, dst.top() + 8, 90, 18),
                         Qt::AlignRight | Qt::AlignVCenter,
                         fmtTc(p.tsSec));

        // Cinema subtitle text (with crisp dark drop shadow)
        if (!p.subtitle.isEmpty()) {
            painter.setFont(subFont);
            const QRect textRect(dst.left() + 36, dst.bottom() - 78, dst.width() - 72, 66);
            painter.setPen(QColor(0, 0, 0, 215));
            painter.drawText(textRect.translated(0, 2), Qt::AlignHCenter | Qt::AlignBottom | Qt::TextWordWrap, p.subtitle);
            painter.setPen(QColor(QStringLiteral("#faf7ee")));
            painter.drawText(textRect, Qt::AlignHCenter | Qt::AlignBottom | Qt::TextWordWrap, p.subtitle);
        }

        curY += ph + gap;
    }

    // Footer: 5-color Oklab palette strip + archival signature
    const int footY = curY + 8;
    QStringList footerPalette = panels.first().palette;
    if (!footerPalette.isEmpty()) {
        const int swW = 34;
        const int swH = 16;
        for (int c = 0; c < footerPalette.size() && c < 5; ++c) {
            const QRect sr(margin + c * (swW + 6), footY + 12, swW, swH);
            painter.fillRect(sr, QColor(footerPalette[c]));
            painter.setPen(QColor(255, 255, 255, 42));
            painter.drawRect(sr);
        }
    }
    painter.setFont(monoFont);
    painter.setPen(QColor(QStringLiteral("#7a8294")));
    painter.drawText(QRect(margin, footY + 8, frameW, 24),
                     Qt::AlignRight | Qt::AlignVCenter,
                     QStringLiteral("CAPTURED BY LUMACINEMA · %1")
                         .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm"))));

    painter.end();

    QString outDir = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (outDir.isEmpty()) outDir = QDir::homePath();
    outDir += QStringLiteral("/LumaCinema");
    QDir().mkpath(outDir);

    QString safeTitle = displayTitle;
    safeTitle.replace(QRegularExpression(QStringLiteral("[^\\w\\p{Han}-]+")), QStringLiteral("_"));
    if (safeTitle.isEmpty()) safeTitle = QStringLiteral("Film");
    const QString outPath = outDir + QStringLiteral("/Scrapbook_%1_%2.png")
                                         .arg(safeTitle.left(32), QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")));

    if (out.save(outPath, "PNG")) {
        if (auto *cb = QGuiApplication::clipboard()) {
            cb->setImage(out);
        }
        emit toastMessage(QStringLiteral("已导出 %1 格高清台词长图并复制至剪贴板：%2").arg(panels.size()).arg(QFileInfo(outPath).fileName()), false);
        return outPath;
    }
    emit toastMessage(QStringLiteral("导出台词长图失败：无法写入目录 %1").arg(outDir), true);
    return QString();
}

void HubClient::saveScrapbookFrame(const QString &mediaPath,
                                   const QString &title,
                                   double timestampSec,
                                   const QString &imagePath,
                                   const QString &subtitleText) {
    Q_UNUSED(imagePath);
    captureScrapbookFrame(mediaPath, title, timestampSec, subtitleText, QString());
}

void HubClient::fetchSimilarColorFilms(const QString &mediaPath, const QString &hex, int limit) {
    const uint64_t seq = m_similarRequest.begin();
    QVariantMap params;
    if (!mediaPath.trimmed().isEmpty()) params[QStringLiteral("path")] = mediaPath.trimmed();
    if (!hex.trimmed().isEmpty()) params[QStringLiteral("hex")] = hex.trimmed();
    params[QStringLiteral("limit")] = std::clamp(limit, 1, 16);
    callRpcAsync(QStringLiteral("library.similar_color"), params, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (!m_similarRequest.isCurrent(seq)) return;
        m_similarColorItems = ok ? res.value(QStringLiteral("items")).toList() : QVariantList{};
        emit similarColorChanged();
    });
}

void HubClient::clearSimilarColorFilms() {
    m_similarRequest.invalidate();
    if (!m_similarColorItems.isEmpty()) {
        m_similarColorItems.clear();
        emit similarColorChanged();
    }
}

void HubClient::searchLibraryFts(const QString &query, int limit) {
    const QString q = query.trimmed();
    if (q.isEmpty()) {
        m_searchRequest.invalidate();
        m_lastSearchKey.clear();
        if (!m_searchResults.isEmpty() || !m_searchResultsQuery.isEmpty()) {
            m_searchResults.clear();
            m_searchResultsQuery.clear();
            emit searchResultsChanged();
        }
        return;
    }
    const int clampedLimit = std::clamp(limit, 1, 100);
    const QString key = QString::number(clampedLimit) + QLatin1Char('\n') + q;
    if (m_lastSearchTimer.isValid() && m_lastSearchTimer.elapsed() < 500 && m_lastSearchKey == key) {
        return;
    }
    m_lastSearchKey = key;
    m_lastSearchTimer.restart();

    const uint64_t seq = m_searchRequest.begin();
    QVariantMap params;
    params[QStringLiteral("query")] = q;
    params[QStringLiteral("limit")] = clampedLimit;
    params[QStringLiteral("summary")] = true;
    callRpcAsync(QStringLiteral("library.list"), params, 5000, [this, seq, q](bool ok, const QVariantMap &res) {
        if (!m_searchRequest.isCurrent(seq)) return;
        m_searchResults = ok ? res.value(QStringLiteral("items")).toList() : QVariantList{};
        m_searchResultsQuery = ok ? q : QString();
        emit searchResultsChanged();
    }, [this, seq]() { return !m_searchRequest.isCurrent(seq); });
}

void HubClient::clearSearchResults() {
    m_searchRequest.invalidate();
    m_lastSearchKey.clear();
    if (!m_searchResults.isEmpty() || !m_searchResultsQuery.isEmpty()) {
        m_searchResults.clear();
        m_searchResultsQuery.clear();
        emit searchResultsChanged();
    }
}

void HubClient::refreshCacheStats() {
    const uint64_t seq = m_cacheStatsRequest.begin();
    callRpcAsync(QStringLiteral("cache.stats"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (ok && m_cacheStatsRequest.isCurrent(seq) && res.value(QStringLiteral("ok")).toBool()) {
            m_cacheStats = res;
            emit cacheStatsChanged();
        }
    });
}

void HubClient::clearCache(const QString &scope) {
    const QString sc = scope.trimmed().isEmpty() ? QStringLiteral("all") : scope.trimmed();
    callRpcAsync(QStringLiteral("cache.clear"), {{QStringLiteral("scope"), sc}}, 15000,
                 [this](bool ok, const QVariantMap &res) {
                     if (ok && res.value(QStringLiteral("ok")).toBool()) {
                         const double freedMb = res.value(QStringLiteral("freedBytes")).toDouble() / (1024.0 * 1024.0);
                         emit toastMessage(QStringLiteral("缓存已清理，释放 %1 MB").arg(freedMb, 0, 'f', 1), false);
                         refreshCacheStats();
                     } else {
                         emit toastMessage(QStringLiteral("清理缓存失败"), true);
                     }
                 });
}

void HubClient::searchOnlineSubtitles(const QString &query,
                                      const QString &language,
                                      const QString &provider,
                                      const QString &mediaPath,
                                      int sourceId) {
    const uint64_t seq = m_onlineSubtitleSearchRequest.begin();
    m_onlineSubtitleSearching = true;
    m_onlineSubtitleError.clear();
    emit onlineSubtitlesChanged();

    QVariantMap params;
    const QString trimmedQuery = query.trimmed();
    if (!trimmedQuery.isEmpty()) {
        params[QStringLiteral("query")] = trimmedQuery;
    }
    params[QStringLiteral("language")] = language.trimmed().isEmpty() ? QStringLiteral("all") : language.trimmed();
    params[QStringLiteral("provider")] = provider.trimmed().isEmpty() ? QStringLiteral("all") : provider.trimmed();
    if (!mediaPath.trimmed().isEmpty()) {
        params[QStringLiteral("mediaPath")] = UrlSanitizer::redact(mediaPath.trimmed());
    }
    if (sourceId > 0) {
        params[QStringLiteral("sourceId")] = sourceId;
    }
    params[QStringLiteral("limit")] = 25;

    callRpcAsync(
        QStringLiteral("subtitles.search"),
        params,
        20000,
        [this, seq](bool ok, const QVariantMap &res) {
            if (!m_onlineSubtitleSearchRequest.isCurrent(seq)) return;
            m_onlineSubtitleSearching = false;
            if (!ok) {
                m_onlineSubtitleResults.clear();
                m_onlineSubtitleError = QStringLiteral("无法连接到 luma-hub 字幕搜索服务");
                emit onlineSubtitlesChanged();
                return;
            }
            m_onlineSubtitleResults = res.value(QStringLiteral("results")).toList();
            m_onlineSubtitleNeedsSetup = res.value(QStringLiteral("needsSetup")).toBool();
            m_onlineSubtitleSetupMessage = res.value(QStringLiteral("setupMessage")).toString();
            m_onlineSubtitleDerivedQuery = res.value(QStringLiteral("derivedQuery")).toString();
            m_onlineSubtitleError = res.value(QStringLiteral("error")).toString();
            emit onlineSubtitlesChanged();
        },
        [this, seq]() { return !m_onlineSubtitleSearchRequest.isCurrent(seq); });
}

void HubClient::downloadOnlineSubtitle(const QVariantMap &candidate, bool asSecondary) {
    const uint64_t seq = m_onlineSubtitleDownloadRequest.begin();
    m_onlineSubtitleDownloading = true;
    m_onlineSubtitleError.clear();
    emit onlineSubtitlesChanged();

    QVariantMap params;
    params[QStringLiteral("provider")] = candidate.value(QStringLiteral("provider")).toString();
    params[QStringLiteral("subtitleId")] = candidate.value(QStringLiteral("id")).toString();
    params[QStringLiteral("filename")] = candidate.value(QStringLiteral("filename")).toString();
    params[QStringLiteral("format")] = candidate.value(QStringLiteral("format")).toString();
    params[QStringLiteral("language")] = candidate.value(QStringLiteral("language")).toString();
    if (candidate.contains(QStringLiteral("sourceId"))) {
        params[QStringLiteral("sourceId")] = candidate.value(QStringLiteral("sourceId")).toInt();
    }
    if (candidate.contains(QStringLiteral("itemId"))) {
        params[QStringLiteral("itemId")] = candidate.value(QStringLiteral("itemId")).toString();
    }
    if (candidate.contains(QStringLiteral("mediaSourceId"))) {
        params[QStringLiteral("mediaSourceId")] = candidate.value(QStringLiteral("mediaSourceId")).toString();
    }
    if (candidate.contains(QStringLiteral("streamIndex"))) {
        params[QStringLiteral("streamIndex")] = candidate.value(QStringLiteral("streamIndex")).toInt();
    }
    if (candidate.contains(QStringLiteral("remoteSubtitleId"))) {
        params[QStringLiteral("remoteSubtitleId")] = candidate.value(QStringLiteral("remoteSubtitleId")).toString();
    }

    callRpcAsync(
        QStringLiteral("subtitles.download"),
        params,
        25000,
        [this, seq, asSecondary](bool ok, const QVariantMap &res) {
            if (!m_onlineSubtitleDownloadRequest.isCurrent(seq)) return;
            m_onlineSubtitleDownloading = false;
            const bool rpcOk = ok && res.value(QStringLiteral("ok")).toBool();
            const QString localPath = res.value(QStringLiteral("localPath")).toString();
            const QString err = rpcOk
                                    ? QString()
                                    : (res.value(QStringLiteral("error")).toString().isEmpty()
                                           ? QStringLiteral("字幕下载失败")
                                           : res.value(QStringLiteral("error")).toString());
            if (!rpcOk || localPath.isEmpty()) {
                m_onlineSubtitleError = err;
                emit onlineSubtitlesChanged();
                emit onlineSubtitleDownloaded(false, QString(), asSecondary, err);
                emit toastMessage(err, true);
                return;
            }
            emit onlineSubtitlesChanged();
            emit onlineSubtitleDownloaded(true, localPath, asSecondary, QString());
        });
}

void HubClient::clearOnlineSubtitles() {
    m_onlineSubtitleSearchRequest.invalidate();
    if (!m_onlineSubtitleResults.isEmpty() || m_onlineSubtitleSearching || !m_onlineSubtitleError.isEmpty() || m_onlineSubtitleNeedsSetup) {
        m_onlineSubtitleResults.clear();
        m_onlineSubtitleSearching = false;
        m_onlineSubtitleError.clear();
        m_onlineSubtitleNeedsSetup = false;
        m_onlineSubtitleSetupMessage.clear();
        emit onlineSubtitlesChanged();
    }
}

void HubClient::refreshSubtitleProviderConfig() {
    const uint64_t seq = m_subtitleConfigRequest.begin();
    callRpcAsync(QStringLiteral("subtitles.config_get"), {}, 5000, [this, seq](bool ok, const QVariantMap &res) {
        if (!ok || !m_subtitleConfigRequest.isCurrent(seq) || !res.value(QStringLiteral("ok")).toBool()) return;
        const bool configured = res.value(QStringLiteral("apiKeyConfigured")).toBool();
        if (m_onlineSubtitleApiKeyConfigured != configured) {
            m_onlineSubtitleApiKeyConfigured = configured;
            emit subtitleProviderConfigChanged();
        }
    });
}

void HubClient::savePublicSubtitleApiKey(const QString &apiKey, const QString &baseUrl) {
    QVariantMap params;
    params[QStringLiteral("apiKey")] = apiKey.trimmed();
    if (!baseUrl.trimmed().isEmpty()) {
        params[QStringLiteral("baseUrl")] = baseUrl.trimmed();
    }
    callRpcAsync(QStringLiteral("subtitles.config_set"), params, 8000, [this](bool ok, const QVariantMap &res) {
        if (ok && res.value(QStringLiteral("ok")).toBool()) {
            m_onlineSubtitleApiKeyConfigured = res.value(QStringLiteral("apiKeyConfigured")).toBool();
            if (m_onlineSubtitleApiKeyConfigured) {
                m_onlineSubtitleNeedsSetup = false;
                m_onlineSubtitleSetupMessage.clear();
            }
            emit subtitleProviderConfigChanged();
            emit onlineSubtitlesChanged();
            const QString warn = res.value(QStringLiteral("warning")).toString();
            emit toastMessage(
                warn.isEmpty()
                    ? (m_onlineSubtitleApiKeyConfigured ? QStringLiteral("OpenSubtitles API Key 已安全保存")
                                                        : QStringLiteral("已清除 OpenSubtitles API Key"))
                    : warn,
                false);
        } else {
            const QString err = res.value(QStringLiteral("error")).toString();
            emit toastMessage(err.isEmpty() ? QStringLiteral("保存字幕 API Key 失败") : err, true);
        }
    });
}

} // namespace luma
