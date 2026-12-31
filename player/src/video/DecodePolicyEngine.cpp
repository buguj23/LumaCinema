#include "video/DecodePolicyEngine.hpp"

#include <QDateTime>
#include <algorithm>

namespace luma {

namespace {

QString canonicalCodec(const QString &raw) {
    const QString c = raw.trimmed().toLower();
    if (c.contains(QStringLiteral("h264")) || c.contains(QStringLiteral("avc"))) return QStringLiteral("h264");
    if (c.contains(QStringLiteral("hevc")) || c.contains(QStringLiteral("h265"))) return QStringLiteral("hevc");
    if (c.contains(QStringLiteral("av1"))) return QStringLiteral("av1");
    if (c.contains(QStringLiteral("vp9"))) return QStringLiteral("vp9");
    if (c.contains(QStringLiteral("vvc")) || c.contains(QStringLiteral("h266"))) return QStringLiteral("vvc");
    if (c.contains(QStringLiteral("vp8"))) return QStringLiteral("vp8");
    if (c.contains(QStringLiteral("mpeg2"))) return QStringLiteral("mpeg2");
    return c;
}

int normalizeBitDepth(int rawBitDepth) {
    return (rawBitDepth <= 0) ? 8 : rawBitDepth;
}

QString formatBitDepthList(uint32_t mask) {
    QStringList parts;
    for (int d : bitDepthMaskToList(mask)) {
        parts.append(QStringLiteral("%1-bit").arg(d));
    }
    return parts.isEmpty() ? QStringLiteral("none") : parts.join(QStringLiteral("/"));
}

QString formatChromaList(uint32_t mask) {
    const QStringList parts = chromaMaskToStrings(mask);
    return parts.isEmpty() ? QStringLiteral("none") : parts.join(QStringLiteral("/"));
}

struct BackendAdmission {
    bool admitted = false;
    QString code;   // "ok", "unavailable", "unsupported_codec", "unsupported_bit_depth",
                    // "unsupported_chroma", "exceeds_max_extent", "below_min_extent", "exceeds_max_macroblocks"
    QString reason;
    bool v4l2Stateless = false;
};

int rejectionPriority(const QString &code) {
    if (code == QLatin1String("exceeds_max_extent")
        || code == QLatin1String("exceeds_max_macroblocks")
        || code == QLatin1String("below_min_extent")) {
        return 50;
    }
    if (code == QLatin1String("unsupported_chroma")) return 40;
    if (code == QLatin1String("unsupported_bit_depth")) return 30;
    if (code == QLatin1String("unsupported_codec")) return 20;
    if (code == QLatin1String("unavailable")) return 10;
    return 0;
}

BackendAdmission evaluateProfileListAdmission(const QString &backendTag,
                                              const QVector<CodecProfileEntry> &profiles,
                                              const QString &codec,
                                              int bitDepth,
                                              uint32_t chromaBit,
                                              const QString &chromaLabel,
                                              int width,
                                              int height) {
    QVector<const CodecProfileEntry *> codecEntries;
    for (const auto &entry : profiles) {
        if (canonicalCodec(entry.codec) == codec) {
            codecEntries.append(&entry);
        }
    }
    if (codecEntries.isEmpty()) {
        return {false,
                QStringLiteral("unsupported_codec"),
                QStringLiteral("%1: codec '%2' not supported").arg(backendTag, codec.toUpper())};
    }

    QVector<const CodecProfileEntry *> formatEntries;
    uint32_t unionChroma = ChromaNone;
    uint32_t unionDepth = BitDepthNone;
    for (const CodecProfileEntry *e : codecEntries) {
        unionChroma |= e->chromaMask;
        unionDepth |= e->bitDepthMask;
        if (e->supportsFormat(bitDepth, chromaBit)) {
            formatEntries.append(e);
        }
    }

    if (formatEntries.isEmpty()) {
        if ((unionChroma & chromaBit) == 0u) {
            return {false,
                    QStringLiteral("unsupported_chroma"),
                    QStringLiteral("%1: %2 %3 chroma not supported (supported: %4)")
                        .arg(backendTag, codec.toUpper(), chromaLabel, formatChromaList(unionChroma))};
        }
        if ((unionDepth & bitDepthToMask(bitDepth)) == 0u) {
            return {false,
                    QStringLiteral("unsupported_bit_depth"),
                    QStringLiteral("%1: %2 %3-bit not supported (supported: %4)")
                        .arg(backendTag, codec.toUpper())
                        .arg(bitDepth)
                        .arg(formatBitDepthList(unionDepth))};
        }
        return {false,
                QStringLiteral("unsupported_chroma"),
                QStringLiteral("%1: %2 %3-bit %4 profile combination not supported")
                    .arg(backendTag, codec.toUpper())
                    .arg(bitDepth)
                    .arg(chromaLabel)};
    }

    bool anyAdmitted = false;
    bool anyStateless = false;
    const CodecProfileEntry *bestExtentEntry = formatEntries.first();
    uint64_t bestArea = 0;
    for (const CodecProfileEntry *e : formatEntries) {
        if (e->extent.admitsExtent(width, height)) {
            anyAdmitted = true;
            if (e->stateless) {
                anyStateless = true;
            }
            continue;
        }
        const uint64_t area = static_cast<uint64_t>(e->extent.maxCodedWidth)
                              * static_cast<uint64_t>(e->extent.maxCodedHeight);
        if (area >= bestArea) {
            bestArea = area;
            bestExtentEntry = e;
        }
    }
    if (anyAdmitted) {
        return {true, QStringLiteral("ok"), QString(), anyStateless};
    }

    const auto &b = bestExtentEntry->extent;
    if (width > 0 && height > 0) {
        const uint32_t w = static_cast<uint32_t>(width);
        const uint32_t h = static_cast<uint32_t>(height);
        if (b.maxCodedWidth > 0 && b.maxCodedHeight > 0
            && (w > b.maxCodedWidth || h > b.maxCodedHeight)) {
            return {false,
                    QStringLiteral("exceeds_max_extent"),
                    QStringLiteral("%1: %2 %3x%4 exceeds max coded extent %5x%6")
                        .arg(backendTag, codec.toUpper())
                        .arg(width)
                        .arg(height)
                        .arg(b.maxCodedWidth)
                        .arg(b.maxCodedHeight)};
        }
        if ((b.minCodedWidth > 0 && w < b.minCodedWidth)
            || (b.minCodedHeight > 0 && h < b.minCodedHeight)) {
            return {false,
                    QStringLiteral("below_min_extent"),
                    QStringLiteral("%1: %2 %3x%4 below min coded extent %5x%6")
                        .arg(backendTag, codec.toUpper())
                        .arg(width)
                        .arg(height)
                        .arg(b.minCodedWidth)
                        .arg(b.minCodedHeight)};
        }
        if (b.maxMacroblockCount > 0) {
            return {false,
                    QStringLiteral("exceeds_max_macroblocks"),
                    QStringLiteral("%1: %2 %3x%4 exceeds max macroblock count %5")
                        .arg(backendTag, codec.toUpper())
                        .arg(width)
                        .arg(height)
                        .arg(b.maxMacroblockCount)};
        }
    }

    return {false,
            QStringLiteral("exceeds_max_extent"),
            QStringLiteral("%1: %2 %3x%4 rejected by coded extent bounds")
                .arg(backendTag, codec.toUpper())
                .arg(width)
                .arg(height)};
}

BackendAdmission evaluateVulkanAdmission(const VulkanVideoCodecCaps &vk,
                                         const QString &codec,
                                         int bitDepth,
                                         uint32_t chromaBit,
                                         const QString &chromaLabel,
                                         int width,
                                         int height) {
    if (!vk.anySupported()) {
        return {false, QStringLiteral("unavailable"), QStringLiteral("vulkan: Vulkan Video decode unavailable")};
    }
    if (codec.isEmpty()) {
        return {true, QStringLiteral("ok"), QString()};
    }

    const VulkanVideoCodecDetail *detail = vk.detailForCodec(codec);
    if (!detail) {
        return {false,
                QStringLiteral("unsupported_codec"),
                QStringLiteral("vulkan: codec '%1' not supported").arg(codec.toUpper())};
    }

    if (detail->hasDetailedData()) {
        if (!detail->profiles.isEmpty()) {
            return evaluateProfileListAdmission(QStringLiteral("vulkan"), detail->profiles,
                                                codec, bitDepth, chromaBit, chromaLabel, width, height);
        }
        // Summary-field detailed mode (when populated directly without per-profile entries)
        CodecProfileEntry synthetic;
        synthetic.codec = codec;
        synthetic.profileName = QStringLiteral("vk_%1").arg(codec);
        synthetic.chromaMask = detail->chromaMask;
        synthetic.bitDepthMask = detail->bitDepthMask;
        synthetic.exactFormatMask = detail->exactFormatMask;
        synthetic.extent = {detail->minCodedWidth, detail->minCodedHeight,
                            detail->maxCodedWidth, detail->maxCodedHeight, 0u};
        return evaluateProfileListAdmission(QStringLiteral("vulkan"), {synthetic},
                                            codec, bitDepth, chromaBit, chromaLabel, width, height);
    }

    // Legacy boolean-only mode: booleans represent ONLY exact probed 4:2:0 8/10-bit profiles
    const bool hasAnyForCodec = (codec == QLatin1String("h264") && vk.h264)
                                || (codec == QLatin1String("hevc") && (vk.hevc8 || vk.hevc10))
                                || (codec == QLatin1String("av1") && (vk.av1_8 || vk.av1_10))
                                || (codec == QLatin1String("vp9") && (vk.vp9_8 || vk.vp9_10));
    if (!hasAnyForCodec) {
        return {false,
                QStringLiteral("unsupported_codec"),
                QStringLiteral("vulkan: codec '%1' not supported").arg(codec.toUpper())};
    }
    if (chromaBit != Chroma420) {
        return {false,
                QStringLiteral("unsupported_chroma"),
                QStringLiteral("vulkan: %1 %2 chroma not supported (probed: 4:2:0)")
                    .arg(codec.toUpper(), chromaLabel)};
    }
    if (!vk.supports(codec, bitDepth)) {
        return {false,
                QStringLiteral("unsupported_bit_depth"),
                QStringLiteral("vulkan: %1 %2-bit not supported").arg(codec.toUpper()).arg(bitDepth)};
    }
    return {true, QStringLiteral("ok"), QString()};
}

bool vaapiLegacySupportsCodec(const QStringList &profiles,
                              const QString &codec,
                              int bitDepth,
                              uint32_t chromaBit,
                              QString *rejectCodeOut = nullptr,
                              QString *rejectReasonOut = nullptr) {
    if (profiles.isEmpty()) {
        if (rejectCodeOut) *rejectCodeOut = QStringLiteral("unavailable");
        if (rejectReasonOut) *rejectReasonOut = QStringLiteral("vaapi: no profiles reported");
        return false;
    }

    auto setReject = [&](const QString &code, const QString &reason) {
        if (rejectCodeOut) *rejectCodeOut = code;
        if (rejectReasonOut) *rejectReasonOut = reason;
    };

    const QString chromaLabel = chromaBitToString(chromaBit);

    if (codec == QLatin1String("h264")) {
        const bool hasAny = profiles.contains(QStringLiteral("H264High"))
                            || profiles.contains(QStringLiteral("H264Main"))
                            || profiles.contains(QStringLiteral("H264ConstrainedBaseline"))
                            || profiles.contains(QStringLiteral("H264High10"))
                            || profiles.contains(QStringLiteral("H264High422"));
        if (!hasAny) {
            setReject(QStringLiteral("unsupported_codec"), QStringLiteral("vaapi: H264 not supported"));
            return false;
        }
        if (chromaBit == Chroma444) {
            setReject(QStringLiteral("unsupported_chroma"),
                      QStringLiteral("vaapi: H264 4:4:4 chroma not supported"));
            return false;
        }
        if (bitDepth > 10) {
            setReject(QStringLiteral("unsupported_bit_depth"),
                      QStringLiteral("vaapi: H264 %1-bit not supported").arg(bitDepth));
            return false;
        }
        if (chromaBit == Chroma422) {
            if (profiles.contains(QStringLiteral("H264High422"))) return true;
            setReject(QStringLiteral("unsupported_chroma"),
                      QStringLiteral("vaapi: H264 4:2:2 chroma requires H264High422 profile"));
            return false;
        }
        if (bitDepth == 10) {
            if (profiles.contains(QStringLiteral("H264High10"))) return true;
            setReject(QStringLiteral("unsupported_bit_depth"),
                      QStringLiteral("vaapi: H264 10-bit requires H264High10 profile"));
            return false;
        }
        return true;
    }

    if (codec == QLatin1String("hevc")) {
        const bool hasAny = profiles.contains(QStringLiteral("HEVCMain"))
                            || profiles.contains(QStringLiteral("HEVCMain10"))
                            || profiles.contains(QStringLiteral("HEVCMain12"))
                            || profiles.contains(QStringLiteral("HEVCMain422_10"))
                            || profiles.contains(QStringLiteral("HEVCMain422_12"))
                            || profiles.contains(QStringLiteral("HEVCMain444"))
                            || profiles.contains(QStringLiteral("HEVCMain444_10"))
                            || profiles.contains(QStringLiteral("HEVCMain444_12"));
        if (!hasAny) {
            setReject(QStringLiteral("unsupported_codec"), QStringLiteral("vaapi: HEVC not supported"));
            return false;
        }
        if (chromaBit == Chroma420) {
            if (bitDepth == 12) {
                if (profiles.contains(QStringLiteral("HEVCMain12"))) return true;
                setReject(QStringLiteral("unsupported_bit_depth"),
                          QStringLiteral("vaapi: HEVC 12-bit 4:2:0 requires HEVCMain12 profile"));
                return false;
            }
            if (bitDepth == 10) {
                if (profiles.contains(QStringLiteral("HEVCMain10"))
                    || profiles.contains(QStringLiteral("HEVCMain12"))) {
                    return true;
                }
                setReject(QStringLiteral("unsupported_bit_depth"),
                          QStringLiteral("vaapi: HEVC 10-bit 4:2:0 requires HEVCMain10 profile"));
                return false;
            }
            if (profiles.contains(QStringLiteral("HEVCMain"))
                || profiles.contains(QStringLiteral("HEVCMain10"))
                || profiles.contains(QStringLiteral("HEVCMain12"))) {
                return true;
            }
            setReject(QStringLiteral("unsupported_chroma"),
                      QStringLiteral("vaapi: HEVC 4:2:0 profile not present"));
            return false;
        }
        if (chromaBit == Chroma422) {
            if (bitDepth == 12) {
                if (profiles.contains(QStringLiteral("HEVCMain422_12"))) return true;
            } else if (profiles.contains(QStringLiteral("HEVCMain422_10"))
                       || profiles.contains(QStringLiteral("HEVCMain422_12"))) {
                return true;
            }
            setReject(QStringLiteral("unsupported_chroma"),
                      QStringLiteral("vaapi: HEVC %1-bit 4:2:2 chroma not supported").arg(bitDepth));
            return false;
        }
        if (chromaBit == Chroma444) {
            if (bitDepth == 12) {
                if (profiles.contains(QStringLiteral("HEVCMain444_12"))) return true;
            } else if (bitDepth == 10) {
                if (profiles.contains(QStringLiteral("HEVCMain444_10"))
                    || profiles.contains(QStringLiteral("HEVCMain444_12"))) {
                    return true;
                }
            } else if (profiles.contains(QStringLiteral("HEVCMain444"))
                       || profiles.contains(QStringLiteral("HEVCMain444_10"))
                       || profiles.contains(QStringLiteral("HEVCMain444_12"))) {
                return true;
            }
            setReject(QStringLiteral("unsupported_chroma"),
                      QStringLiteral("vaapi: HEVC %1-bit 4:4:4 chroma not supported").arg(bitDepth));
            return false;
        }
    }

    if (codec == QLatin1String("av1")) {
        const bool hasAny = profiles.contains(QStringLiteral("AV1Profile0"))
                            || profiles.contains(QStringLiteral("AV1Profile1"))
                            || profiles.contains(QStringLiteral("AV1Profile2"));
        if (!hasAny) {
            setReject(QStringLiteral("unsupported_codec"), QStringLiteral("vaapi: AV1 not supported"));
            return false;
        }
        if (bitDepth == 12) {
            if (profiles.contains(QStringLiteral("AV1Profile2"))) return true;
            setReject(QStringLiteral("unsupported_bit_depth"),
                      QStringLiteral("vaapi: AV1 12-bit requires AV1Profile2"));
            return false;
        }
        if (chromaBit == Chroma422) {
            if (profiles.contains(QStringLiteral("AV1Profile2"))) return true;
            setReject(QStringLiteral("unsupported_chroma"),
                      QStringLiteral("vaapi: AV1 4:2:2 chroma requires AV1Profile2"));
            return false;
        }
        if (chromaBit == Chroma444) {
            if (profiles.contains(QStringLiteral("AV1Profile1"))
                || profiles.contains(QStringLiteral("AV1Profile2"))) {
                return true;
            }
            setReject(QStringLiteral("unsupported_chroma"),
                      QStringLiteral("vaapi: AV1 4:4:4 chroma requires AV1Profile1/AV1Profile2"));
            return false;
        }
        return true;
    }

    if (codec == QLatin1String("vp9")) {
        const bool hasAny = profiles.contains(QStringLiteral("VP9Profile0"))
                            || profiles.contains(QStringLiteral("VP9Profile1"))
                            || profiles.contains(QStringLiteral("VP9Profile2"))
                            || profiles.contains(QStringLiteral("VP9Profile3"));
        if (!hasAny) {
            setReject(QStringLiteral("unsupported_codec"), QStringLiteral("vaapi: VP9 not supported"));
            return false;
        }
        if (bitDepth >= 12) {
            setReject(QStringLiteral("unsupported_bit_depth"),
                      QStringLiteral("vaapi: VP9 12-bit requires explicit RT format confirmation"));
            return false;
        }
        if (chromaBit == Chroma420) {
            if (bitDepth == 10) {
                if (profiles.contains(QStringLiteral("VP9Profile2"))) return true;
                setReject(QStringLiteral("unsupported_bit_depth"),
                          QStringLiteral("vaapi: VP9 10-bit 4:2:0 requires VP9Profile2"));
                return false;
            }
            if (profiles.contains(QStringLiteral("VP9Profile0"))
                || profiles.contains(QStringLiteral("VP9Profile2"))) {
                return true;
            }
            setReject(QStringLiteral("unsupported_chroma"),
                      QStringLiteral("vaapi: VP9 4:2:0 profile not present"));
            return false;
        }
        if (bitDepth == 10) {
            if (profiles.contains(QStringLiteral("VP9Profile3"))) return true;
        } else if (profiles.contains(QStringLiteral("VP9Profile1"))) {
            return true;
        }
        setReject(QStringLiteral("unsupported_chroma"),
                  QStringLiteral("vaapi: VP9 %1-bit %2 chroma not supported").arg(bitDepth).arg(chromaLabel));
        return false;
    }

    if (codec == QLatin1String("vvc")) {
        const bool hasVvc = profiles.contains(QStringLiteral("VVCMain10"))
                            || profiles.contains(QStringLiteral("VVCMultilayerMain10"));
        if (!hasVvc) {
            setReject(QStringLiteral("unsupported_codec"), QStringLiteral("vaapi: VVC not supported"));
            return false;
        }
        if (chromaBit != Chroma420) {
            setReject(QStringLiteral("unsupported_chroma"),
                      QStringLiteral("vaapi: VVC %1 chroma not supported").arg(chromaLabel));
            return false;
        }
        if (bitDepth > 10) {
            setReject(QStringLiteral("unsupported_bit_depth"),
                      QStringLiteral("vaapi: VVC %1-bit not supported").arg(bitDepth));
            return false;
        }
        return true;
    }

    setReject(QStringLiteral("unsupported_codec"),
              QStringLiteral("vaapi: codec '%1' not supported").arg(codec.toUpper()));
    return false;
}

BackendAdmission evaluateVaapiAdmission(const GpuCapabilities &gpu,
                                        const QString &codec,
                                        int bitDepth,
                                        uint32_t chromaBit,
                                        const QString &chromaLabel,
                                        int width,
                                        int height) {
    if (!gpu.vaapiAvailable) {
        return {false, QStringLiteral("unavailable"), QStringLiteral("vaapi: unavailable")};
    }
    if (codec.isEmpty()) {
        return {true, QStringLiteral("ok"), QString()};
    }
    if (!gpu.vaapiProfileDetails.isEmpty()) {
        return evaluateProfileListAdmission(QStringLiteral("vaapi"), gpu.vaapiProfileDetails,
                                            codec, bitDepth, chromaBit, chromaLabel, width, height);
    }
    QString code;
    QString reason;
    if (vaapiLegacySupportsCodec(gpu.vaapiProfiles, codec, bitDepth, chromaBit, &code, &reason)) {
        return {true, QStringLiteral("ok"), QString()};
    }
    return {false, code, reason};
}

BackendAdmission evaluateNvdecAdmission(const GpuCapabilities &gpu,
                                        const QString &codec,
                                        int bitDepth,
                                        uint32_t chromaBit,
                                        const QString &chromaLabel,
                                        int width,
                                        int height) {
    if (!gpu.nvdecAvailable) {
        return {false, QStringLiteral("unavailable"), QStringLiteral("nvdec: unavailable")};
    }
    if (codec.isEmpty()) {
        return {true, QStringLiteral("ok"), QString()};
    }
    if (!gpu.nvdecProfiles.isEmpty()) {
        return evaluateProfileListAdmission(QStringLiteral("nvdec"), gpu.nvdecProfiles,
                                            codec, bitDepth, chromaBit, chromaLabel, width, height);
    }

    // Legacy boolean-only mode (synthetic test fixture without cuvidGetDecoderCaps details):
    // strictly admit only baseline 4:2:0 profiles; 4:2:2 / 4:4:4 / 12-bit / Hi10P require real caps!
    const bool knownCodec = (codec == QLatin1String("h264") || codec == QLatin1String("hevc")
                             || codec == QLatin1String("av1") || codec == QLatin1String("vp9")
                             || codec == QLatin1String("vp8") || codec == QLatin1String("mpeg2"));
    if (!knownCodec) {
        return {false,
                QStringLiteral("unsupported_codec"),
                QStringLiteral("nvdec: codec '%1' not supported").arg(codec.toUpper())};
    }
    if (chromaBit != Chroma420) {
        return {false,
                QStringLiteral("unsupported_chroma"),
                QStringLiteral("nvdec: %1 %2 chroma requires verified cuvidGetDecoderCaps profile")
                    .arg(codec.toUpper(), chromaLabel)};
    }
    if (bitDepth == 12) {
        return {false,
                QStringLiteral("unsupported_bit_depth"),
                QStringLiteral("nvdec: %1 12-bit requires verified cuvidGetDecoderCaps profile")
                    .arg(codec.toUpper())};
    }
    if (bitDepth == 10 && (codec == QLatin1String("h264") || codec == QLatin1String("vp8")
                           || codec == QLatin1String("mpeg2"))) {
        return {false,
                QStringLiteral("unsupported_bit_depth"),
                QStringLiteral("nvdec: %1 10-bit not supported").arg(codec.toUpper())};
    }
    return {true, QStringLiteral("ok"), QString()};
}

BackendAdmission evaluateV4l2Admission(const GpuCapabilities &gpu,
                                       const QString &codec,
                                       int bitDepth,
                                       uint32_t chromaBit,
                                       const QString &chromaLabel,
                                       int width,
                                       int height) {
    if (!gpu.v4l2DecodeAvailable) {
        return {false, QStringLiteral("unavailable"), QStringLiteral("v4l2: unavailable")};
    }
    if (codec.isEmpty()) {
        const bool hasStateless = std::any_of(
            gpu.v4l2Profiles.cbegin(), gpu.v4l2Profiles.cend(),
            [](const CodecProfileEntry &entry) { return entry.stateless; });
        return {true, QStringLiteral("ok"), QString(), hasStateless};
    }
    if (!gpu.v4l2Profiles.isEmpty()) {
        return evaluateProfileListAdmission(QStringLiteral("v4l2"), gpu.v4l2Profiles,
                                            codec, bitDepth, chromaBit, chromaLabel, width, height);
    }

    // Legacy boolean-only mode: admit only baseline 4:2:0 8-bit (or 10-bit HEVC/VP9/AV1)
    const bool knownCodec = (codec == QLatin1String("h264") || codec == QLatin1String("hevc")
                             || codec == QLatin1String("av1") || codec == QLatin1String("vp9")
                             || codec == QLatin1String("vp8") || codec == QLatin1String("mpeg2"));
    if (!knownCodec) {
        return {false,
                QStringLiteral("unsupported_codec"),
                QStringLiteral("v4l2: codec '%1' not supported").arg(codec.toUpper())};
    }
    if (chromaBit != Chroma420) {
        return {false,
                QStringLiteral("unsupported_chroma"),
                QStringLiteral("v4l2: %1 %2 chroma requires verified V4L2 capture format")
                    .arg(codec.toUpper(), chromaLabel)};
    }
    if (bitDepth == 12
        || (bitDepth == 10 && (codec == QLatin1String("h264") || codec == QLatin1String("vp8")
                               || codec == QLatin1String("mpeg2")))) {
        return {false,
                QStringLiteral("unsupported_bit_depth"),
                QStringLiteral("v4l2: %1 %2-bit not supported").arg(codec.toUpper()).arg(bitDepth)};
    }
    return {true, QStringLiteral("ok"), QString()};
}

DecodeTier tierOfBackend(const QString &backend, RenderApiTarget api) {
    if (backend == QLatin1String("no") || backend == QLatin1String("software")) {
        return DecodeTier::Tier3Software;
    }
    if (backend.endsWith(QLatin1String("-copy")) || backend == QLatin1String("auto-copy-safe")) {
        return DecodeTier::Tier2HwCopyBack;
    }
    if (api == RenderApiTarget::VulkanNative) {
        if (backend == QLatin1String("vulkan")) return DecodeTier::Tier0ZeroCopySameApi;
        return DecodeTier::Tier1ZeroCopyAlt;
    }
    if (backend == QLatin1String("vaapi") || backend == QLatin1String("nvdec")
        || backend == QLatin1String("drm") || backend == QLatin1String("v4l2m2m")
        || backend == QLatin1String("v4l2request")) {
        return DecodeTier::Tier0ZeroCopySameApi;
    }
    return DecodeTier::Tier1ZeroCopyAlt;
}

void populateRejectionSummary(DecodePlan &out,
                              const QVector<BackendAdmission> &considered,
                              const QString &codec,
                              int bitDepth,
                              const QString &chromaLabel,
                              int width,
                              int height) {
    QString bestCode;
    int bestPrio = -1;
    QStringList detailReasons;
    for (const auto &adm : considered) {
        if (adm.admitted) continue;
        const int prio = rejectionPriority(adm.code);
        if (prio > bestPrio) {
            bestPrio = prio;
            bestCode = adm.code;
        }
        if (prio > 10 && !adm.reason.isEmpty() && !detailReasons.contains(adm.reason)) {
            detailReasons.append(adm.reason);
        }
    }

    if (bestCode.isEmpty()) bestCode = QStringLiteral("unavailable");
    out.rejectionCode = bestCode;

    const QString streamTag = (width > 0 && height > 0)
                                  ? QStringLiteral("%1 %2-bit %3 %4x%5")
                                        .arg(codec.isEmpty() ? QStringLiteral("stream") : codec.toUpper())
                                        .arg(bitDepth)
                                        .arg(chromaLabel)
                                        .arg(width)
                                        .arg(height)
                                  : QStringLiteral("%1 %2-bit %3")
                                        .arg(codec.isEmpty() ? QStringLiteral("stream") : codec.toUpper())
                                        .arg(bitDepth)
                                        .arg(chromaLabel);

    const QString detailStr = detailReasons.isEmpty()
                                  ? QStringLiteral("no compatible hardware decode profile probed")
                                  : detailReasons.join(QStringLiteral("; "));
    const QString msg = QStringLiteral("[%1] %2 rejected: %3; falling back to software decode")
                            .arg(bestCode, streamTag, detailStr);
    out.fallbackReason = msg;
    out.reason = msg;
}

} // namespace

QJsonObject DecodeFallbackEvent::toJson() const {
    return QJsonObject{
        {QStringLiteral("fromTier"), fromTier},
        {QStringLiteral("toTier"), toTier},
        {QStringLiteral("fromBackend"), fromBackend},
        {QStringLiteral("toBackend"), toBackend},
        {QStringLiteral("codec"), codec},
        {QStringLiteral("bitDepth"), bitDepth},
        {QStringLiteral("chromaSubsampling"), chromaSubsampling},
        {QStringLiteral("resolutionTier"), resolutionTier},
        {QStringLiteral("failureScope"), failureScope},
        {QStringLiteral("reason"), reason},
        {QStringLiteral("timestampMs"), static_cast<qint64>(timestampMs)},
    };
}

QString DecodePolicyEngine::classifyResolutionTier(int width, int height) {
    if (width <= 0 || height <= 0) return QStringLiteral("unknown");
    const int maxDim = std::max(width, height);
    const int minDim = std::min(width, height);
    if (maxDim <= 1280 && minDim <= 720) return QStringLiteral("sd_hd");
    if (maxDim <= 1920 && minDim <= 1080) return QStringLiteral("1080p");
    if (maxDim <= 2560 && minDim <= 1440) return QStringLiteral("1440p");
    if (maxDim <= 4096 && minDim <= 2160) return QStringLiteral("4k");
    if (maxDim <= 8192 && minDim <= 4320) return QStringLiteral("8k");
    return QStringLiteral("gt_8k");
}

uint32_t DecodePolicyEngine::resolveStreamChroma(const VideoStreamSpec &stream, QString *canonicalLabelOut) {
    const QString rawChroma = stream.chroma.trimmed().toLower();
    const bool chromaIsDefaultOrEmpty = rawChroma.isEmpty()
                                        || rawChroma == QLatin1String("420")
                                        || rawChroma == QLatin1String("4:2:0");

    // When MpvPlayerController populates pixelFormat (e.g. "yuv422p10le", "yuv444p")
    // while leaving stream.chroma at its default "420", derive the true chroma from pixelFormat.
    if (chromaIsDefaultOrEmpty && !stream.pixelFormat.trimmed().isEmpty()) {
        QString pixLabel;
        const uint32_t pixBit = parseChromaSubsampling(stream.pixelFormat, &pixLabel);
        if (pixBit != ChromaNone) {
            if (canonicalLabelOut) *canonicalLabelOut = pixLabel;
            return pixBit;
        }
        const QString pLow = stream.pixelFormat.trimmed().toLower();
        if (pLow.contains(QStringLiteral("411")) || pLow.contains(QStringLiteral("410"))
            || pLow.contains(QStringLiteral("gray")) || pLow.contains(QStringLiteral("mono"))) {
            if (canonicalLabelOut) *canonicalLabelOut = pLow;
            return ChromaNone;
        }
    }

    return parseChromaSubsampling(stream.chroma, canonicalLabelOut);
}

QString DecodePolicyEngine::streamFailureScope(const QString &driverId, const VideoStreamSpec &stream) {
    const QString drv = driverId.trimmed().isEmpty() ? QStringLiteral("unknown") : driverId.trimmed().toLower();
    const QString codec = canonicalCodec(stream.codec);
    const int bitDepth = normalizeBitDepth(stream.bitDepth);
    QString chromaLabel;
    resolveStreamChroma(stream, &chromaLabel);
    const QString resTier = classifyResolutionTier(stream.width, stream.height);
    return QStringLiteral("%1|%2|%3|%4|%5")
        .arg(drv, codec.isEmpty() ? QStringLiteral("any") : codec)
        .arg(bitDepth)
        .arg(chromaLabel, resTier);
}

QString DecodePolicyEngine::failureKey(const QString &scope, const QString &backend) {
    return QStringLiteral("%1|%2").arg(scope, backend.toLower());
}

QString DecodePolicyEngine::legacyFailureKey(const QString &driverId,
                                             const QString &codec,
                                             int bitDepth,
                                             const QString &backend) {
    return QStringLiteral("%1|%2|%3|%4")
        .arg(driverId.toLower(), canonicalCodec(codec))
        .arg(bitDepth)
        .arg(backend.toLower());
}

DecodePlan DecodePolicyEngine::decide(const GpuCapabilities &gpu,
                                      const DecodePolicyRequest &req,
                                      const QSet<QString> &failedBackends) {
    return plan(gpu, req, failedBackends);
}

DecodePlan DecodePolicyEngine::plan(const GpuCapabilities &gpu,
                                    const DecodePolicyRequest &req,
                                    const QSet<QString> &failedBackends) {
    DecodePlan out;
    const QString codec = canonicalCodec(req.stream.codec);
    const int bitDepth = normalizeBitDepth(req.stream.bitDepth);
    const int width = std::max(0, req.stream.width);
    const int height = std::max(0, req.stream.height);
    QString chromaLabel;
    const uint32_t chromaBit = resolveStreamChroma(req.stream, &chromaLabel);

    const QString drv = gpu.driverIdName.toLower();
    const bool isNvidia = (gpu.vendorId == 0x10DEu && drv != QLatin1String("nvk"))
                          || (drv == QLatin1String("nvidia_proprietary"));
    const bool isRadv = (drv == QLatin1String("radv"));
    const bool isIntel = (gpu.vendorId == 0x8086u) || (drv == QLatin1String("anv")) || (drv == QLatin1String("hasvk"));
    const bool isArmSoc = (drv == QLatin1String("turnip") || drv == QLatin1String("panvk")
                           || drv == QLatin1String("v3dv"));

    out.failureScope = streamFailureScope(drv, req.stream);

    if (!req.hwdecEnabled) {
        out.requestedTier = DecodeTier::Tier3Software;
        out.activeTier = DecodeTier::Tier3Software;
        out.mpvHwdecOption = QStringLiteral("no");
        out.primaryBackend = QStringLiteral("software");
        out.candidateChain = {QStringLiteral("software")};
        out.rejectionCode = QStringLiteral("user_disabled");
        out.reason = QStringLiteral("Software decode explicitly selected by user");
        out.fallbackReason = out.reason;
        return out;
    }

    // Exact probed precision invariant (1b0107e):
    // Our probed profiles represent 8/10/12-bit input only, never arbitrary depths (e.g. 9/11/16-bit).
    if (bitDepth != 8 && bitDepth != 10 && bitDepth != 12) {
        out.requestedTier = DecodeTier::Tier3Software;
        out.activeTier = DecodeTier::Tier3Software;
        out.mpvHwdecOption = QStringLiteral("no");
        out.primaryBackend = QStringLiteral("software");
        out.candidateChain = {QStringLiteral("software")};
        out.rejectionCode = QStringLiteral("unsupported_bit_depth");
        out.reason = QStringLiteral("[unsupported_bit_depth] No probed hardware profile for %1-bit input")
                         .arg(bitDepth);
        out.fallbackReason = out.reason;
        return out;
    }

    // Reject unprobed/unrecognized chroma formats cleanly (e.g. 4:1:1 / monochrome / unknown)
    if (chromaBit == ChromaNone) {
        out.requestedTier = DecodeTier::Tier3Software;
        out.activeTier = DecodeTier::Tier3Software;
        out.mpvHwdecOption = QStringLiteral("no");
        out.primaryBackend = QStringLiteral("software");
        out.candidateChain = {QStringLiteral("software")};
        out.rejectionCode = QStringLiteral("unsupported_chroma");
        out.reason = QStringLiteral("[unsupported_chroma] Unsupported chroma subsampling '%1'; routed to software decode")
                         .arg(chromaLabel);
        out.fallbackReason = out.reason;
        return out;
    }

    // Quirk: Software rasterizer (lavapipe / llvmpipe / Asahi M3 / headless CI) -> clean SW decode
    if (gpu.isSoftwareRasterizer || req.renderApi == RenderApiTarget::Software) {
        out.requestedTier = DecodeTier::Tier3Software;
        out.activeTier = DecodeTier::Tier3Software;
        out.mpvHwdecOption = QStringLiteral("no");
        out.primaryBackend = QStringLiteral("software");
        out.candidateChain = {QStringLiteral("software")};
        out.quirkApplied = true;
        out.quirkId = QStringLiteral("software-rasterizer-sw");
        out.rejectionCode = QStringLiteral("quirk_sw");
        out.reason = QStringLiteral("Software rasterizer detected (%1); routed cleanly to bounded CPU decode").arg(drv);
        out.fallbackReason = out.reason;
        return out;
    }

    // Quirk: Qt OpenGL QRhi fallback corrupts NVIDIA NVDEC/CUDA interop surfaces
    if (req.renderApi == RenderApiTarget::OpenGlFallback && isNvidia) {
        out.requestedTier = DecodeTier::Tier3Software;
        out.activeTier = DecodeTier::Tier3Software;
        out.mpvHwdecOption = QStringLiteral("no");
        out.primaryBackend = QStringLiteral("software");
        out.candidateChain = {QStringLiteral("software")};
        out.quirkApplied = true;
        out.quirkId = QStringLiteral("nvidia-gl-rhi-fallback");
        out.rejectionCode = QStringLiteral("quirk_sw");
        out.reason = QStringLiteral("NVIDIA under OpenGL QRhi fallback: NVDEC disabled to avoid surface corruption");
        out.fallbackReason = out.reason;
        return out;
    }

    // Evaluate all four hardware decode backends with exact codec × bit-depth × chroma × extent admission
    const BackendAdmission vkAdm = evaluateVulkanAdmission(
        gpu.vulkanVideo, codec, bitDepth, chromaBit, chromaLabel, width, height);
    const BackendAdmission vaAdm = evaluateVaapiAdmission(
        gpu, codec, bitDepth, chromaBit, chromaLabel, width, height);
    const BackendAdmission nvdecAdm = evaluateNvdecAdmission(
        gpu, codec, bitDepth, chromaBit, chromaLabel, width, height);
    const BackendAdmission v4l2Adm = evaluateV4l2Admission(
        gpu, codec, bitDepth, chromaBit, chromaLabel, width, height);

    // Quirk: H.264 10-bit (Hi10P) has no mainstream desktop HW decoder unless explicitly probed
    if (codec == QLatin1String("h264") && bitDepth >= 10
        && !vaAdm.admitted && !vkAdm.admitted && !nvdecAdm.admitted && !v4l2Adm.admitted) {
        out.requestedTier = DecodeTier::Tier3Software;
        out.activeTier = DecodeTier::Tier3Software;
        out.mpvHwdecOption = QStringLiteral("no");
        out.primaryBackend = QStringLiteral("software");
        out.candidateChain = {QStringLiteral("software")};
        out.quirkApplied = true;
        out.quirkId = QStringLiteral("hi10p-h264-sw");
        out.rejectionCode = (chromaBit != Chroma420)
                                ? QStringLiteral("unsupported_chroma")
                                : QStringLiteral("unsupported_bit_depth");
        out.reason = QStringLiteral("[%1] H.264 %2-bit %3 (Hi10P) lacks verified HW decode profile; routed directly to SW decode")
                         .arg(out.rejectionCode)
                         .arg(bitDepth)
                         .arg(chromaLabel);
        out.fallbackReason = out.reason;
        return out;
    }

    const bool vkCodecOk = vkAdm.admitted;
    const bool vaCodecOk = vaAdm.admitted;
    const bool nvdecCodecOk = nvdecAdm.admitted;
    const bool v4l2CodecOk = v4l2Adm.admitted;

    QStringList rawCandidates;
    QVector<BackendAdmission> evaluatedBackends;
    auto pushUnique = [&](const QString &b) {
        if (!b.isEmpty() && !rawCandidates.contains(b)) {
            rawCandidates.append(b);
        }
    };

    // CPU filter graph (VapourSynth MVTools/RIFE/NVOF) or OpenGL fallback requires copy-back hwdec
    if (req.filterNeedsCpuFrames || req.renderApi == RenderApiTarget::OpenGlFallback) {
        out.requestedTier = DecodeTier::Tier2HwCopyBack;
        if (isNvidia) {
            evaluatedBackends = {nvdecAdm, vkAdm};
            if (nvdecCodecOk) pushUnique(QStringLiteral("nvdec-copy"));
            if (vkCodecOk) pushUnique(QStringLiteral("vulkan-copy"));
        } else if (isArmSoc) {
            evaluatedBackends = {v4l2Adm, vkAdm};
            if (v4l2CodecOk) {
                pushUnique(v4l2Adm.v4l2Stateless
                               ? QStringLiteral("v4l2request-copy")
                               : QStringLiteral("v4l2m2m-copy"));
            }
            if (vkCodecOk) pushUnique(QStringLiteral("vulkan-copy"));
        } else {
            evaluatedBackends = {vaAdm, vkAdm};
            if (vaCodecOk) pushUnique(QStringLiteral("vaapi-copy"));
            if (vkCodecOk) pushUnique(QStringLiteral("vulkan-copy"));
        }
        if (!rawCandidates.isEmpty()) {
            out.reason = req.filterNeedsCpuFrames
                             ? QStringLiteral("CPU filter graph active (VapourSynth): copy-back HW decode required")
                             : QStringLiteral("OpenGL RHI fallback: safe copy-back HW decode");
        }
    } else if (isNvidia) {
        // NVIDIA: never depend on community nvidia-vaapi-driver; use NVDEC and verified Vulkan Video
        evaluatedBackends = {vkAdm, nvdecAdm};
        if (req.renderApi == RenderApiTarget::VulkanNative) {
            if (codec == QLatin1String("h264") && nvdecCodecOk) {
                out.quirkApplied = true;
                out.quirkId = QStringLiteral("nvidia-vk-h264");
                pushUnique(QStringLiteral("nvdec"));
                pushUnique(QStringLiteral("nvdec-copy"));
                out.reason = QStringLiteral("NVIDIA H.264 routed to NVDEC (avoids Linux Vulkan Video H.264 artifacts)");
            } else if (vkCodecOk) {
                pushUnique(QStringLiteral("vulkan"));
                if (nvdecCodecOk) {
                    pushUnique(QStringLiteral("nvdec"));
                    pushUnique(QStringLiteral("nvdec-copy"));
                }
                out.reason = QStringLiteral("NVIDIA verified Vulkan Video Tier 0 with NVDEC fallback");
            } else if (nvdecCodecOk) {
                pushUnique(QStringLiteral("nvdec"));
                pushUnique(QStringLiteral("nvdec-copy"));
                out.reason = QStringLiteral("NVIDIA NVDEC zero-copy decode");
            }
        } else {
            // OpenGL interop path: CUDA->GL (`nvdec`) is true same-API zero-copy!
            if (nvdecCodecOk) {
                pushUnique(QStringLiteral("nvdec"));
                pushUnique(QStringLiteral("nvdec-copy"));
                out.reason = QStringLiteral("NVIDIA NVDEC/CUDA zero-copy OpenGL interop");
            } else if (vkCodecOk) {
                pushUnique(QStringLiteral("vulkan-copy"));
                out.reason = QStringLiteral("Verified Vulkan Video copy-back; NVDEC profile unavailable");
            }
        }
    } else if (isArmSoc) {
        // ARM SoCs (Qualcomm Turnip / Mali PanVK / RPi5 V3DV): V4L2-stateless / DRM PRIME DMABUF first!
        evaluatedBackends = {v4l2Adm, vkAdm};
        if (v4l2CodecOk) {
            pushUnique(QStringLiteral("drm"));
            if (v4l2Adm.v4l2Stateless) {
                pushUnique(QStringLiteral("v4l2request"));
                pushUnique(QStringLiteral("v4l2request-copy"));
                out.reason = QStringLiteral("ARM SoC V4L2-stateless / DRM DMABUF zero-copy decode");
            } else {
                pushUnique(QStringLiteral("v4l2m2m"));
                pushUnique(QStringLiteral("v4l2m2m-copy"));
                out.reason = QStringLiteral("ARM SoC V4L2-M2M / DRM DMABUF zero-copy decode");
            }
        }
        if (vkCodecOk && req.renderApi == RenderApiTarget::VulkanNative) {
            pushUnique(QStringLiteral("vulkan"));
            if (out.reason.isEmpty()) {
                out.reason = QStringLiteral("ARM SoC verified Vulkan Video decode");
            }
        }
    } else if (isIntel && codec == QLatin1String("vvc")) {
        // Quirk: Intel Xe2/Xe3 VVC (H.266) HW decode is VA-API iHD only (no Vulkan Video VVC yet)
        evaluatedBackends = {vaAdm};
        if (vaCodecOk) {
            out.quirkApplied = true;
            out.quirkId = QStringLiteral("intel-vvc-vaapi");
            pushUnique(QStringLiteral("vaapi"));
            pushUnique(QStringLiteral("vaapi-copy"));
            out.reason = QStringLiteral("Intel VVC (H.266) routed to verified VA-API iHD VVCMain10");
        }
    } else {
        // AMD (RADV), Intel (ANV/iHD), Mesa NVK
        evaluatedBackends = {vkAdm, vaAdm};
        if (req.renderApi == RenderApiTarget::VulkanNative) {
            if (isRadv && (codec == QLatin1String("av1") || codec == QLatin1String("vp9")) && vkCodecOk) {
                // Quirk: sidestep Mesa 26.2/26.3 RX 7900 XTX VA-API AV1/VP9 color-shift bug!
                out.quirkApplied = true;
                out.quirkId = QStringLiteral("radv-prefer-vkvideo-av1-vp9");
                pushUnique(QStringLiteral("vulkan"));
                if (vaCodecOk) pushUnique(QStringLiteral("vaapi"));
                pushUnique(QStringLiteral("vulkan-copy"));
                if (vaCodecOk) pushUnique(QStringLiteral("vaapi-copy"));
                out.reason = QStringLiteral("AMD RADV AV1/VP9 routed to Vulkan Video Tier 0 (avoids Mesa VA-API color shift)");
            } else {
                if (vkCodecOk) pushUnique(QStringLiteral("vulkan"));
                if (vaCodecOk) pushUnique(QStringLiteral("vaapi"));
                if (vkCodecOk) pushUnique(QStringLiteral("vulkan-copy"));
                if (vaCodecOk) pushUnique(QStringLiteral("vaapi-copy"));
                if (vkCodecOk) {
                    out.reason = QStringLiteral("Verified Vulkan Video Tier 0 with VA-API DMABUF fallback");
                } else if (vaCodecOk) {
                    out.reason = QStringLiteral("Verified VA-API DMABUF zero-copy decode");
                }
            }
        } else {
            // OpenGL interop path: VA-API EGL DMABUF is native same-API zero-copy!
            if (vaCodecOk) {
                pushUnique(QStringLiteral("vaapi"));
                pushUnique(QStringLiteral("vaapi-copy"));
                out.reason = QStringLiteral("VA-API EGL DMABUF zero-copy decode");
            } else if (vkCodecOk) {
                pushUnique(QStringLiteral("vulkan-copy"));
                out.reason = QStringLiteral("Vulkan Video copy-back fallback (VA-API profile unavailable)");
            }
        }
    }

    // If no hardware backend admitted this stream, build an explicit human- & machine-readable fallbackReason
    if (rawCandidates.isEmpty()) {
        out.activeTier = DecodeTier::Tier3Software;
        out.mpvHwdecOption = QStringLiteral("no");
        out.primaryBackend = QStringLiteral("software");
        out.candidateChain = {QStringLiteral("software")};
        populateRejectionSummary(out, evaluatedBackends, codec, bitDepth, chromaLabel, width, height);
        return out;
    }

    // Filter out any backend that already failed in this session for this exact failure scope
    // (driverId, codec, bitDepth, chromaSubsampling, resolutionTier)
    QStringList filtered;
    for (const QString &cand : rawCandidates) {
        if (!failedBackends.contains(failureKey(out.failureScope, cand))
            && !failedBackends.contains(legacyFailureKey(drv, codec, bitDepth, cand))
            && !failedBackends.contains(cand)) {
            filtered.append(cand);
        }
    }

    if (filtered.isEmpty()) {
        out.activeTier = DecodeTier::Tier3Software;
        out.mpvHwdecOption = QStringLiteral("no");
        out.primaryBackend = QStringLiteral("software");
        out.candidateChain = {QStringLiteral("software")};
        out.rejectionCode = QStringLiteral("watchdog_exhausted");
        out.fallbackReason = QStringLiteral("[watchdog_exhausted] All HW decode candidates failed for scope %1; bounded CPU SW decode")
                                 .arg(out.failureScope);
        out.reason = out.fallbackReason;
        return out;
    }

    out.primaryBackend = filtered.first();
    out.activeTier = tierOfBackend(out.primaryBackend, req.renderApi);
    out.candidateChain = filtered;
    out.candidateChain.append(QStringLiteral("software"));
    out.mpvHwdecOption = filtered.join(QLatin1Char(','));
    return out;
}

DecodePlan DecodePolicyEngine::selectForStream(const GpuCapabilities &gpu,
                                               const DecodePolicyRequest &req) {
    m_lastPlan = plan(gpu, req, m_failedSessionKeys);
    return m_lastPlan;
}

DecodePlan DecodePolicyEngine::demoteOnFailure(const GpuCapabilities &gpu,
                                               const DecodePolicyRequest &req,
                                               const QString &failedBackend,
                                               const QString &failureReason) {
    const QString prevBackend = failedBackend.isEmpty() ? m_lastPlan.primaryBackend : failedBackend;
    const int prevTier = (prevBackend == m_lastPlan.primaryBackend && !m_lastPlan.primaryBackend.isEmpty())
                             ? static_cast<int>(m_lastPlan.activeTier)
                             : static_cast<int>(tierOfBackend(prevBackend, req.renderApi));

    const QString codec = canonicalCodec(req.stream.codec);
    const int bitDepth = normalizeBitDepth(req.stream.bitDepth);
    QString chromaLabel;
    resolveStreamChroma(req.stream, &chromaLabel);
    const QString resTier = classifyResolutionTier(req.stream.width, req.stream.height);
    const QString scope = streamFailureScope(gpu.driverIdName, req.stream);

    if (!prevBackend.isEmpty() && prevBackend != QLatin1String("software") && prevBackend != QLatin1String("no")) {
        if (m_failedSessionKeys.size() < 512) {
            m_failedSessionKeys.insert(failureKey(scope, prevBackend));
        }
    }

    DecodePlan next = plan(gpu, req, m_failedSessionKeys);
    if (next.activeTier == DecodeTier::Tier3Software && !failureReason.isEmpty()) {
        next.fallbackReason = QStringLiteral("[watchdog_exhausted] Demoted %1 -> software for scope %2 (%3)")
                                  .arg(prevBackend, scope, failureReason);
        next.reason = next.fallbackReason;
    } else if (!failureReason.isEmpty()) {
        next.fallbackReason = QStringLiteral("[watchdog_demoted] %1 -> %2 for scope %3 (%4)")
                                  .arg(prevBackend, next.primaryBackend, scope, failureReason);
    }

    DecodeFallbackEvent ev;
    ev.fromTier = prevTier;
    ev.toTier = static_cast<int>(next.activeTier);
    ev.fromBackend = prevBackend;
    ev.toBackend = next.primaryBackend;
    ev.codec = codec;
    ev.bitDepth = bitDepth;
    ev.chromaSubsampling = chromaLabel;
    ev.resolutionTier = resTier;
    ev.failureScope = scope;
    ev.reason = failureReason;
    ev.timestampMs = QDateTime::currentMSecsSinceEpoch();
    if (m_fallbackEvents.size() >= 64) {
        m_fallbackEvents.removeFirst();
    }
    m_fallbackEvents.append(ev);

    m_lastPlan = next;
    return m_lastPlan;
}

void DecodePolicyEngine::resetSessionFailures() {
    m_failedSessionKeys.clear();
    m_fallbackEvents.clear();
}

void DecodePolicyEngine::clearFailuresForScope(const QString &scope) {
    const QString prefix = scope + QLatin1Char('|');
    for (auto it = m_failedSessionKeys.begin(); it != m_failedSessionKeys.end();) {
        if (it->startsWith(prefix)) {
            it = m_failedSessionKeys.erase(it);
        } else {
            ++it;
        }
    }
}

QVector<DecodeFallbackEvent> DecodePolicyEngine::demotionHistoryForScope(const QString &scope) const {
    QVector<DecodeFallbackEvent> out;
    for (const auto &ev : m_fallbackEvents) {
        if (ev.failureScope == scope) {
            out.append(ev);
        }
    }
    return out;
}

QStringList DecodePolicyEngine::failedBackendsForStream(const GpuCapabilities &gpu,
                                                        const VideoStreamSpec &stream) const {
    const QString prefix = streamFailureScope(gpu.driverIdName, stream) + QLatin1Char('|');
    QStringList out;
    for (const QString &key : m_failedSessionKeys) {
        if (key.startsWith(prefix)) {
            out.append(key.mid(prefix.size()));
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

QJsonArray DecodePolicyEngine::fallbackEventsJson() const {
    QJsonArray arr;
    for (const auto &ev : m_fallbackEvents) {
        arr.append(ev.toJson());
    }
    return arr;
}

QJsonObject DecodePolicyEngine::watchdogStateJson() const {
    QStringList sortedKeys = m_failedSessionKeys.values();
    std::sort(sortedKeys.begin(), sortedKeys.end());
    QJsonArray keyArr;
    for (const QString &k : sortedKeys) {
        keyArr.append(k);
    }
    return QJsonObject{
        {QStringLiteral("activeFailedScopes"), keyArr},
        {QStringLiteral("eventCount"), static_cast<int>(m_fallbackEvents.size())},
        {QStringLiteral("events"), fallbackEventsJson()},
    };
}

QString DecodePolicyEngine::normalizeActiveName(const QString &raw) {
    const QString norm = raw.trimmed().toLower();
    if (norm.isEmpty()
        || norm == QLatin1String("no")
        || norm == QLatin1String("false")
        || norm == QLatin1String("none")
        || norm == QLatin1String("sw")
        || norm == QLatin1String("software")
        || norm.startsWith(QLatin1String("auto"))) {
        return QStringLiteral("software");
    }
    return norm;
}

bool DecodePolicyEngine::isHardwareBackend(const QString &rawOrNormalized) {
    return normalizeActiveName(rawOrNormalized) != QLatin1String("software");
}

QString DecodePolicyEngine::displayLabel(const QString &rawOrNormalized) {
    const QString norm = normalizeActiveName(rawOrNormalized);
    if (norm == QLatin1String("software")) return QStringLiteral("软件解码");
    if (norm.startsWith(QLatin1String("vulkan"))) return QStringLiteral("Vulkan 硬解");
    if (norm.startsWith(QLatin1String("vaapi"))) return QStringLiteral("VAAPI 硬解");
    if (norm.startsWith(QLatin1String("nvdec")) || norm.startsWith(QLatin1String("cuda"))) {
        return QStringLiteral("NVDEC 硬解");
    }
    if (norm.startsWith(QLatin1String("drm")) || norm.startsWith(QLatin1String("v4l2"))) {
        return QStringLiteral("V4L2/DRM 硬解");
    }
    if (norm.startsWith(QLatin1String("vdpau"))) return QStringLiteral("VDPAU 硬解");
    return norm.toUpper() + QStringLiteral(" 硬解");
}

} // namespace luma
