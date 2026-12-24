#pragma once

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <algorithm>

namespace luma {

class MediaHelpers {
public:
    static bool isSafeShaderFilename(const QString &name) {
        const QString trimmed = name.trimmed();
        if (trimmed.isEmpty() || trimmed.contains(QLatin1Char('/')) ||
            trimmed.contains(QLatin1Char('\\')) || trimmed.contains(QStringLiteral(".."))) {
            return false;
        }
        const QString low = trimmed.toLower();
        return low.endsWith(QStringLiteral(".glsl")) || low.endsWith(QStringLiteral(".hook"));
    }

    static int scoreSubtitleLanguage(const QString &filename) {
        const QString low = filename.toLower();
        int score = 10;

        if (low.contains(QStringLiteral("chs")) || low.contains(QStringLiteral("jpsc")) ||
            low.contains(QStringLiteral("zh-hans")) || low.contains(QStringLiteral("zh_hans")) ||
            low.contains(QStringLiteral("zh-cn")) || low.contains(QStringLiteral("zh_cn")) ||
            low.contains(QStringLiteral("简")) || low.contains(QStringLiteral("双语")) ||
            low.contains(QStringLiteral(".sc.")) || low.contains(QStringLiteral("_sc.")) ||
            low.contains(QStringLiteral(".gb.")) || low.contains(QStringLiteral("_gb."))) {
            score = 100;
        } else if (low.contains(QStringLiteral("cht")) || low.contains(QStringLiteral("jptc")) ||
                   low.contains(QStringLiteral("zh-hant")) || low.contains(QStringLiteral("zh_hant")) ||
                   low.contains(QStringLiteral("zh-tw")) || low.contains(QStringLiteral("zh_tw")) ||
                   low.contains(QStringLiteral("big5")) || low.contains(QStringLiteral("繁")) ||
                   low.contains(QStringLiteral(".tc.")) || low.contains(QStringLiteral("_tc."))) {
            score = 85;
        } else if (low.contains(QStringLiteral(".zh.")) || low.contains(QStringLiteral("_zh.")) ||
                   low.contains(QStringLiteral("chi")) || low.contains(QStringLiteral("zho")) ||
                   low.contains(QStringLiteral("chinese")) || low.contains(QStringLiteral("中"))) {
            score = 75;
        } else if (low.contains(QStringLiteral("jpn")) || low.contains(QStringLiteral(".ja.")) ||
                   low.contains(QStringLiteral("_ja.")) || low.contains(QStringLiteral("jap")) ||
                   low.contains(QStringLiteral("日"))) {
            score = 50;
        } else if (low.contains(QStringLiteral("eng")) || low.contains(QStringLiteral(".en.")) ||
                   low.contains(QStringLiteral("_en."))) {
            score = 40;
        }

        if (low.endsWith(QStringLiteral(".ass")) || low.endsWith(QStringLiteral(".ssa"))) {
            score += 5;
        }
        return score;
    }

    static QStringList discoverExternalSubtitles(const QString &mediaPath) {
        const QFileInfo mediaFi(mediaPath);
        if (!mediaFi.isFile()) return {};

        const QString stem = mediaFi.completeBaseName();
        const QString stemLow = stem.toLower();
        const QDir parentDir = mediaFi.dir();

        static const QStringList kSubFilters = {
            QStringLiteral("*.ass"), QStringLiteral("*.ssa"),
            QStringLiteral("*.srt"), QStringLiteral("*.sup"),
            QStringLiteral("*.vtt"), QStringLiteral("*.sub"),
        };
        static const QStringList kSubDirs = {
            QStringLiteral("Subs"), QStringLiteral("Subtitles"), QStringLiteral("Sub"),
            QStringLiteral("subs"), QStringLiteral("subtitles"), QStringLiteral("sub"),
        };

        struct Cand {
            QString path;
            int score = 0;
        };
        QList<Cand> cands;
        QSet<QString> seen;

        auto addIfNew = [&](const QFileInfo &fi) {
            const QString canon = fi.canonicalFilePath();
            if (canon.isEmpty() || seen.contains(canon)) return;
            seen.insert(canon);
            cands.append(Cand{canon, scoreSubtitleLanguage(fi.fileName())});
        };

        for (const QString &subName : kSubDirs) {
            const QDir sd(parentDir.filePath(subName));
            if (!sd.exists()) continue;

            const QFileInfoList direct = sd.entryInfoList(kSubFilters, QDir::Files | QDir::Readable);
            for (const QFileInfo &fi : direct) {
                const QString bnLow = fi.completeBaseName().toLower();
                if (bnLow == stemLow || bnLow.startsWith(stemLow + QLatin1Char('.')) ||
                    bnLow.startsWith(stemLow + QLatin1Char('_')) || bnLow.startsWith(stemLow + QLatin1Char(' ')) ||
                    bnLow.startsWith(stemLow + QLatin1Char('-')) || direct.size() <= 4) {
                    addIfNew(fi);
                }
            }

            const QDir nested(sd.filePath(stem));
            if (nested.exists()) {
                const QFileInfoList nestedFiles = nested.entryInfoList(kSubFilters, QDir::Files | QDir::Readable);
                for (const QFileInfo &fi : nestedFiles) {
                    addIfNew(fi);
                }
            }
        }

        const QFileInfoList sameDir = parentDir.entryInfoList(kSubFilters, QDir::Files | QDir::Readable);
        for (const QFileInfo &fi : sameDir) {
            const QString bnLow = fi.completeBaseName().toLower();
            if (bnLow == stemLow || bnLow.startsWith(stemLow + QLatin1Char('.')) ||
                bnLow.startsWith(stemLow + QLatin1Char('_')) || bnLow.startsWith(stemLow + QLatin1Char(' ')) ||
                bnLow.startsWith(stemLow + QLatin1Char('-')) || bnLow.startsWith(stemLow + QLatin1Char('['))) {
                addIfNew(fi);
            }
        }

        std::stable_sort(cands.begin(), cands.end(), [](const Cand &a, const Cand &b) {
            if (a.score != b.score) return a.score > b.score;
            return a.path < b.path;
        });

        QStringList result;
        result.reserve(std::min<qsizetype>(cands.size(), 12));
        for (qsizetype i = 0; i < cands.size() && i < 12; ++i) {
            result << cands[i].path;
        }
        return result;
    }

    // Parses standard LRC synced lyrics (supports multiple timestamps per line, [mm:ss.xx], [mm:ss.xxx],
    // [mm:ss:xx], [offset:ms], and UTF-8 BOM). Returns chronologically sorted list of {timeSec, text}.
    static QVariantList parseLrcText(const QString &rawText) {
        QString cleaned = rawText;
        if (cleaned.startsWith(QChar(0xFEFF))) {
            cleaned.remove(0, 1);
        }

        static const QRegularExpression kOffsetRe(QStringLiteral(R"(^\s*\[offset\s*:\s*([+-]?\d+)\s*\]\s*$)"),
                                                  QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression kTimeRe(QStringLiteral(R"(\[(\d{1,3}):(\d{2})(?:[.:](\d{1,3}))?\])"));

        double offsetSec = 0.0;
        struct LyricLine {
            double timeSec = 0.0;
            QString text;
        };
        QList<LyricLine> entries;

        const QStringList lines = cleaned.split(QLatin1Char('\n'));
        for (const QString &rawLine : lines) {
            const QString line = rawLine.trimmed();
            if (line.isEmpty()) continue;

            const auto offMatch = kOffsetRe.match(line);
            if (offMatch.hasMatch()) {
                offsetSec = offMatch.captured(1).toDouble() / 1000.0;
                continue;
            }

            QList<double> stamps;
            int lastEnd = 0;
            auto it = kTimeRe.globalMatch(line);
            while (it.hasNext()) {
                const auto m = it.next();
                const int mins = m.captured(1).toInt();
                const int secs = m.captured(2).toInt();
                const QString fracStr = m.captured(3);
                double frac = 0.0;
                if (!fracStr.isEmpty()) {
                    if (fracStr.size() == 1) frac = fracStr.toDouble() / 10.0;
                    else if (fracStr.size() == 2) frac = fracStr.toDouble() / 100.0;
                    else frac = fracStr.toDouble() / 1000.0;
                }
                stamps.append(static_cast<double>(mins * 60 + secs) + frac);
                lastEnd = static_cast<int>(m.capturedEnd());
            }
            if (stamps.isEmpty()) continue;

            const QString text = line.mid(lastEnd).trimmed();
            if (text.isEmpty()) continue;

            for (double t : stamps) {
                entries.append(LyricLine{std::max(0.0, t - offsetSec), text});
            }
        }

        std::stable_sort(entries.begin(), entries.end(), [](const LyricLine &a, const LyricLine &b) {
            return a.timeSec < b.timeSec;
        });

        QVariantList out;
        out.reserve(entries.size());
        for (const LyricLine &e : entries) {
            QVariantMap m;
            m[QStringLiteral("timeSec")] = e.timeSec;
            m[QStringLiteral("text")] = e.text;
            out.append(m);
        }
        return out;
    }

    static QVariantList loadSyncedLyricsForMedia(const QString &mediaPath) {
        const QFileInfo fi(mediaPath);
        if (!fi.isFile()) return {};
        const QString stem = fi.completeBaseName();
        const QDir parentDir = fi.dir();

        const QStringList candidates = {
            parentDir.filePath(stem + QStringLiteral(".lrc")),
            parentDir.filePath(stem + QStringLiteral(".LRC")),
            parentDir.filePath(QStringLiteral("Lyrics/") + stem + QStringLiteral(".lrc")),
            parentDir.filePath(QStringLiteral("lyrics/") + stem + QStringLiteral(".lrc")),
        };
        for (const QString &cand : candidates) {
            QFile f(cand);
            if (!f.exists() || f.size() <= 0 || f.size() > 512 * 1024) continue;
            if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
                const QString content = QString::fromUtf8(f.readAll());
                const QVariantList parsed = parseLrcText(content);
                if (!parsed.isEmpty()) {
                    return parsed;
                }
            }
        }
        return {};
    }
};

} // namespace luma
