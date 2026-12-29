#pragma once

#include "display/IDisplayAdapter.hpp"
#include "video/IVideoEngine.hpp"

#include <QJsonObject>
#include <QString>

namespace luma {

struct ColorUserSettings {
    QString displayColorMode = QStringLiteral("auto"); // "auto" | "icc" | "manual"
    QString displayPrimaries = QStringLiteral("auto"); // "auto" | "bt.709" | "display-p3" | "dci-p3" | "adobe" | "bt.2020"
    QString displayTrc = QStringLiteral("auto");       // "auto" | "bt.1886" | "srgb" | "gamma2.2" | "gamma2.4" | "pq" | "hlg"
    QString customIccPath;
    QString filmGamutMode = QStringLiteral("reference"); // "reference" | "cinema_p3" | "native"
    QString sourcePrimariesOverride = QStringLiteral("auto");
    QString toneMapping = QStringLiteral("spline");
    QString gamutMapping = QStringLiteral("perceptual");
    bool sdrEscapeOverride = false; // Forces SDR tone-mapping even if compositor advertises HDR (Intel/Gamescope guard)
    bool sdrToHdrEnabled = false;
    int sdrToHdrPeakNits = 500;
    bool hdrSubtitleDim = true;
};

struct ColorDisplayInput {
    bool isWayland = false;
    bool compositorManagesColor = false;
    bool displayHdrCapable = false;
    QString sourceKind = QStringLiteral("fallback"); // "wayland_cm_v1" | "icc" | "edid" | "fallback"
    QString detectedGamut = QStringLiteral("bt.709");
    QString systemIccPath;
    double maxLuminanceNits = 203.0;
};

struct ColorPipelineDecision {
    bool compositorManagesColor = false;
    QString sourceKind = QStringLiteral("fallback");
    QString detectedGamut = QStringLiteral("bt.709");
    QString effectiveTargetPrimaries = QStringLiteral("bt.709");
    QString targetTrc = QStringLiteral("auto");
    QString targetColorspaceHint = QStringLiteral("no"); // "auto" | "yes" | "no"
    QString iccProfilePath;
    QString effectiveToneMapping = QStringLiteral("spline");
    QString effectiveGamutMapping = QStringLiteral("perceptual");
    QString transfer = QStringLiteral("bt.1886");
    QString subHdrPeak = QStringLiteral("auto");
    QString imageSubsHdrPeak = QStringLiteral("video");
    bool hdrPassThroughActive = false;
    bool sdrEscapeOverride = false;
    bool inverseToneMappingInEngine = false;
    bool applyShaderSdrBoost = false;
    bool noDoubleIccInvariant = true;
    int shaderOutPrimariesIndex = 0; // 0=bt.709, 1=p3, 2=bt.2020, 3=adobe

    QJsonObject toJson() const;
};

// Single authoritative color management state machine across Wayland color-management-v1,
// ICC 3D LUT profiling, X11/EDID unmanaged displays, SDR escape override, and HDR subtitles.
// Guarantees ZERO double-ICC profiling and ZERO double SDR->HDR stacking!
class ColorPipelineController {
public:
    static ColorPipelineDecision resolve(const ColorDisplayInput &display,
                                         const VideoStreamSpec &stream,
                                         const ColorUserSettings &user,
                                         bool engineSupportsLibplacebo,
                                         bool surfaceSupportsHdrPassThrough);

    static int primariesToShaderIndex(const QString &primariesId);
    static QString normalizeToneMappingForEngine(const QString &requested, bool supportsLibplacebo);
    static QString normalizeGamutMappingForEngine(const QString &requested, bool supportsLibplacebo);
};

} // namespace luma
