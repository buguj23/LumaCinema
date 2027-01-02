#pragma once

#include <QByteArray>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <algorithm>
#include <cstdint>
#include <optional>

namespace luma {

namespace MpvReplyRanges {
inline constexpr uint64_t kObservedMin = 1;
inline constexpr uint64_t kObservedMax = 63;
inline constexpr uint64_t kScreenshotMin = 1001;
inline constexpr uint64_t kScreenshotMax = 99999;
inline constexpr uint64_t kAsyncPropertyMin = 100000;
inline constexpr uint64_t kAsyncPropertyMax = (uint64_t{1} << 62) - 1;
inline constexpr uint64_t kNativeReplyBase = uint64_t{1} << 62;

inline constexpr uint64_t kObserveTrackList = 18;
inline constexpr uint64_t kObserveChapterList = 19;
inline constexpr uint64_t kObserveSubText = 20;
inline constexpr uint64_t kObserveVideoOutGamma = 21;
inline constexpr uint64_t kObserveEstimatedFrameNumber = 22;
inline constexpr uint64_t kObserveFrameDropCount = 23;
inline constexpr uint64_t kObserveEstimatedVfFps = 24;
} // namespace MpvReplyRanges

class MpvAsyncHelpers {
public:
    // Parses an mpv `osd-dimensions` map (w, h, ml, mr, mt, mb) into normalized [0..1] video rect.
    static std::optional<QRectF> parseOsdDimensionsMap(const QVariantMap &d) {
        const double w = d.value(QStringLiteral("w")).toDouble();
        const double h = d.value(QStringLiteral("h")).toDouble();
        if (w <= 1.0 || h <= 1.0) {
            return std::nullopt;
        }
        const double ml = d.value(QStringLiteral("ml")).toDouble();
        const double mr = d.value(QStringLiteral("mr")).toDouble();
        const double mt = d.value(QStringLiteral("mt")).toDouble();
        const double mb = d.value(QStringLiteral("mb")).toDouble();

        return QRectF(std::clamp(ml / w, 0.0, 0.45),
                      std::clamp(mt / h, 0.0, 0.45),
                      std::clamp((w - ml - mr) / w, 0.1, 1.0),
                      std::clamp((h - mt - mb) / h, 0.1, 1.0));
    }

    // Formats raw mpv `sub-text` into a single-line normalized string.
    static QString formatSubtitleText(const QString &raw) {
        QString out = raw.trimmed();
        out.replace(QLatin1Char('\r'), QLatin1Char(' '));
        out.replace(QLatin1Char('\n'), QStringLiteral(" / "));
        return out.simplified();
    }

    // LNX-03 fallback: when mpv rejects `sub-hdr-peak=auto`, fall back to `1000`.
    static QString subHdrPeakFallback(const QString &requestedValue, int mpvError) {
        if (mpvError < 0 && requestedValue == QStringLiteral("auto")) {
            return QStringLiteral("1000");
        }
        return {};
    }

    // Resampler fallback: when mpv rejects a non-empty `audio-swresample-o`, revert to empty string.
    static bool shouldRevertAudioSwresample(const QString &requestedValue, int mpvError) {
        return mpvError < 0 && !requestedValue.isEmpty();
    }

    // Checks whether an async reply/worker completion belongs to the currently active generation.
    static bool isGenerationCurrent(uint64_t replyGeneration, uint64_t currentGeneration) {
        return replyGeneration == currentGeneration;
    }

    static bool isBatchCurrent(uint64_t replyGeneration,
                               uint64_t currentGeneration,
                               uint64_t replyBatchSeq,
                               uint64_t latestBatchSeq) {
        return replyGeneration == currentGeneration && replyBatchSeq == latestBatchSeq;
    }

    // Strips \r, \n, \0, and ASCII control characters (< 0x20, 0x7F) from an HTTP header value,
    // trims whitespace, and bounds length while preserving legitimate commas (e.g. User-Agent).
    static QString sanitizeHttpHeaderValue(const QString &raw, int maxLength = 512) {
        QString out;
        out.reserve(raw.size());
        for (const QChar ch : raw) {
            const ushort u = ch.unicode();
            if (u < 0x20 || u == 0x7F) {
                continue;
            }
            out.append(ch);
        }
        out = out.trimmed();
        if (maxLength > 0 && out.size() > maxLength) {
            out.truncate(maxLength);
            out = out.trimmed();
        }
        return out;
    }

    // Validates and sanitizes a single "Header-Name: value" entry.
    // Returns an empty string if the header name is not a valid RFC 7230 token or value is empty.
    static QString sanitizeHttpHeaderEntry(const QString &rawEntry, int maxLength = 4096) {
        const QString cleaned = sanitizeHttpHeaderValue(rawEntry, maxLength);
        const qsizetype colon = cleaned.indexOf(QLatin1Char(':'));
        if (colon <= 0) {
            return {};
        }
        const QString name = cleaned.left(colon).trimmed();
        if (name.isEmpty()) {
            return {};
        }
        for (const QChar ch : name) {
            const ushort u = ch.unicode();
            const bool isAlphaNum = (u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z');
            const bool isTokenPunct = (u == '!' || u == '#' || u == '$' || u == '%' || u == '&' || u == '\''
                                       || u == '*' || u == '+' || u == '-' || u == '.' || u == '^' || u == '_'
                                       || u == '`' || u == '|' || u == '~');
            if (!isAlphaNum && !isTokenPunct) {
                return {};
            }
        }
        const QString value = sanitizeHttpHeaderValue(cleaned.mid(colon + 1), maxLength);
        if (value.isEmpty()) {
            return {};
        }
        return name + QStringLiteral(": ") + value;
    }

    static QStringList buildLiveChannelHeaders(const QString &userAgent, const QString &referrer) {
        QStringList hdrs;
        const QString cleanUa = sanitizeHttpHeaderValue(userAgent, 512);
        if (!cleanUa.isEmpty()) {
            hdrs << QStringLiteral("User-Agent: %1").arg(cleanUa);
        }
        const QString cleanRef = sanitizeHttpHeaderValue(referrer, 512);
        if (!cleanRef.isEmpty()) {
            hdrs << QStringLiteral("Referer: %1").arg(cleanRef);
        }
        return hdrs;
    }

    static QStringList sanitizeHttpHeaderList(const QStringList &rawHeaders) {
        QStringList clean;
        clean.reserve(rawHeaders.size());
        for (const QString &h : rawHeaders) {
            const QString entry = sanitizeHttpHeaderEntry(h);
            if (!entry.isEmpty()) {
                clean << entry;
            }
        }
        return clean;
    }

    // Formats sanitized HTTP headers as structured mpv config-file entries using
    // `http-header-fields-append="..."` so commas inside values (such as browser User-Agent
    // strings or malicious delimiter payloads) can NEVER split into extra HTTP headers.
    static QByteArray formatMpvHeaderConfigPayload(const QStringList &rawHeaders) {
        const QStringList clean = sanitizeHttpHeaderList(rawHeaders);
        if (clean.isEmpty()) {
            return {};
        }
        QString out = QStringLiteral("http-header-fields=\n");
        for (const QString &entry : clean) {
            QString escaped;
            escaped.reserve(entry.size() + 8);
            for (const QChar ch : entry) {
                if (ch == QLatin1Char('\\') || ch == QLatin1Char('"')) {
                    escaped.append(QLatin1Char('\\'));
                }
                escaped.append(ch);
            }
            out += QStringLiteral("http-header-fields-append=\"%1\"\n").arg(escaped);
        }
        return out.toUtf8();
    }
};

} // namespace luma
