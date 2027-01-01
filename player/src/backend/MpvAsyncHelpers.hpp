#pragma once

#include <QRectF>
#include <QString>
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
};

} // namespace luma
