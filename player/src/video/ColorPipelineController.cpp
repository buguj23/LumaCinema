#include "video/ColorPipelineController.hpp"

#include <QFileInfo>

namespace luma {

QJsonObject ColorPipelineDecision::toJson() const {
    return QJsonObject{
        {QStringLiteral("compositorManagesColor"), compositorManagesColor},
        {QStringLiteral("sourceKind"), sourceKind},
        {QStringLiteral("detectedGamut"), detectedGamut},
        {QStringLiteral("effectiveTargetPrimaries"), effectiveTargetPrimaries},
        {QStringLiteral("toneMapping"), effectiveToneMapping},
        {QStringLiteral("transfer"), transfer},
        {QStringLiteral("hdrPassThroughActive"), hdrPassThroughActive},
        {QStringLiteral("sdrEscapeOverride"), sdrEscapeOverride},
    };
}

int ColorPipelineController::primariesToShaderIndex(const QString &primariesId) {
    const QString g = primariesId.trimmed().toLower();
    if (g.contains(QLatin1String("p3"))) return 1;
    if (g.contains(QLatin1String("2020"))) return 2;
    if (g.contains(QLatin1String("adobe"))) return 3;
    return 0;
}

QString ColorPipelineController::normalizeToneMappingForEngine(const QString &requested,
                                                               bool supportsLibplacebo) {
    const QString tm = requested.trimmed().toLower();
    if (tm.isEmpty()) return supportsLibplacebo ? QStringLiteral("spline") : QStringLiteral("bt.2390");
    if (!supportsLibplacebo
        && (tm == QLatin1String("spline") || tm == QLatin1String("st2094-40") || tm == QLatin1String("st2094-10"))) {
        return QStringLiteral("bt.2390");
    }
    return tm;
}

QString ColorPipelineController::normalizeGamutMappingForEngine(const QString &requested,
                                                                bool supportsLibplacebo) {
    const QString gm = requested.trimmed().toLower();
    if (gm.isEmpty()) return supportsLibplacebo ? QStringLiteral("perceptual") : QStringLiteral("desaturate");
    if (!supportsLibplacebo && gm == QLatin1String("perceptual")) {
        return QStringLiteral("desaturate");
    }
    return gm;
}

ColorPipelineDecision ColorPipelineController::resolve(const ColorDisplayInput &display,
                                                       const VideoStreamSpec &stream,
                                                       const ColorUserSettings &user,
                                                       bool engineSupportsLibplacebo,
                                                       bool surfaceSupportsHdrPassThrough) {
    ColorPipelineDecision out;
    out.compositorManagesColor = display.compositorManagesColor;
    out.sourceKind = display.sourceKind.isEmpty() ? QStringLiteral("fallback") : display.sourceKind;
    out.detectedGamut = display.detectedGamut.isEmpty() ? QStringLiteral("bt.709") : display.detectedGamut;
    out.sdrEscapeOverride = user.sdrEscapeOverride;
    out.effectiveToneMapping = normalizeToneMappingForEngine(user.toneMapping, engineSupportsLibplacebo);
    out.effectiveGamutMapping = normalizeGamutMappingForEngine(user.gamutMapping, engineSupportsLibplacebo);

    const QString effectiveIcc = (!user.customIccPath.isEmpty() && QFileInfo::exists(user.customIccPath))
                                     ? user.customIccPath
                                     : ((!display.systemIccPath.isEmpty() && QFileInfo::exists(display.systemIccPath))
                                            ? display.systemIccPath
                                            : QString());

    const bool canPassThroughHdr = surfaceSupportsHdrPassThrough
                                   && display.isWayland
                                   && display.displayHdrCapable
                                   && !user.sdrEscapeOverride;

    const bool wantHdrOutput = canPassThroughHdr && (stream.isHdr || user.sdrToHdrEnabled);

    if (user.filmGamutMode == QLatin1String("native")) {
        out.targetColorspaceHint = QStringLiteral("no");
        out.effectiveTargetPrimaries = out.detectedGamut;
        out.targetTrc = QStringLiteral("auto");
        out.iccProfilePath.clear();
        out.hdrPassThroughActive = false;
    } else if (user.displayColorMode == QLatin1String("icc") && !effectiveIcc.isEmpty()) {
        // Explicit 3D LUT ICC mode: disable compositor colorspace hint to GUARANTEE zero double-ICC!
        out.targetColorspaceHint = QStringLiteral("no");
        out.iccProfilePath = effectiveIcc;
        out.effectiveTargetPrimaries = out.detectedGamut;
        out.hdrPassThroughActive = false;
    } else if (user.displayColorMode == QLatin1String("manual")) {
        const bool manualHdrTrc = (user.displayTrc == QLatin1String("pq") || user.displayTrc == QLatin1String("hlg"));
        out.hdrPassThroughActive = manualHdrTrc && surfaceSupportsHdrPassThrough && !user.sdrEscapeOverride;
        out.targetColorspaceHint = out.hdrPassThroughActive ? QStringLiteral("yes") : QStringLiteral("no");
        out.effectiveTargetPrimaries = (user.displayPrimaries == QLatin1String("auto") || user.displayPrimaries.isEmpty())
                                           ? out.detectedGamut
                                           : user.displayPrimaries;
        out.targetTrc = out.hdrPassThroughActive ? user.displayTrc
                                                 : (manualHdrTrc ? QStringLiteral("bt.1886") : user.displayTrc);
        out.iccProfilePath.clear();
    } else {
        // Auto mode: prioritize Wayland color-management-v1; never double-profile under compositor ICC!
        if (wantHdrOutput) {
            out.hdrPassThroughActive = true;
            out.targetColorspaceHint = user.sdrToHdrEnabled ? QStringLiteral("yes") : QStringLiteral("auto");
            out.iccProfilePath.clear();
            out.effectiveTargetPrimaries = (user.filmGamutMode == QLatin1String("cinema_p3"))
                                               ? QStringLiteral("display-p3")
                                               : (stream.isHdr ? QStringLiteral("bt.2020") : out.detectedGamut);
            out.targetTrc = (stream.gamma == QLatin1String("hlg")) ? QStringLiteral("hlg") : QStringLiteral("pq");
        } else if (display.compositorManagesColor) {
            // Compositor manages SDR surface -> keep renderer strictly in bt.709/sRGB with NO ICC!
            out.hdrPassThroughActive = false;
            out.targetColorspaceHint = QStringLiteral("no");
            out.iccProfilePath.clear();
            out.effectiveTargetPrimaries = (user.filmGamutMode == QLatin1String("cinema_p3"))
                                               ? QStringLiteral("display-p3")
                                               : QStringLiteral("bt.709");
            out.targetTrc = QStringLiteral("bt.1886");
        } else if (!effectiveIcc.isEmpty()) {
            // Unmanaged X11/Wayland with known ICC file -> single-stage libplacebo/mpv 3D LUT ICC
            out.hdrPassThroughActive = false;
            out.targetColorspaceHint = QStringLiteral("no");
            out.iccProfilePath = effectiveIcc;
            out.effectiveTargetPrimaries = out.detectedGamut;
            out.targetTrc = QStringLiteral("auto");
        } else {
            out.hdrPassThroughActive = false;
            out.targetColorspaceHint = QStringLiteral("no");
            out.iccProfilePath.clear();
            out.effectiveTargetPrimaries = (user.filmGamutMode == QLatin1String("cinema_p3"))
                                               ? QStringLiteral("display-p3")
                                               : out.detectedGamut;
            out.targetTrc = QStringLiteral("bt.1886");
        }
    }

    // Transfer label for shaders & telemetry
    if (out.hdrPassThroughActive) {
        out.transfer = (stream.gamma == QLatin1String("hlg")) ? QStringLiteral("hlg") : QStringLiteral("pq");
    } else if (!out.targetTrc.isEmpty() && out.targetTrc != QLatin1String("auto")) {
        out.transfer = out.targetTrc;
    } else {
        out.transfer = QStringLiteral("bt.1886");
    }

    // Single-pass SDR->HDR guard: never stack both engine inverse-tone-mapping AND shader sdrBoost!
    if (!stream.isHdr && user.sdrToHdrEnabled) {
        if (out.hdrPassThroughActive && engineSupportsLibplacebo) {
            out.inverseToneMappingInEngine = true;
            out.applyShaderSdrBoost = false;
        } else {
            out.inverseToneMappingInEngine = false;
            out.applyShaderSdrBoost = true;
        }
    }

    // Linear HDR subtitle luminance capping (prevents eye-searing white subtitles on 1000-nit HDR!)
    if (stream.isHdr && user.hdrSubtitleDim) {
        out.subHdrPeak = QStringLiteral("sdr");
        out.imageSubsHdrPeak = QStringLiteral("sdr");
    } else {
        out.subHdrPeak = QStringLiteral("auto");
        out.imageSubsHdrPeak = QStringLiteral("video");
    }

    // Invariant check: NEVER apply both compositor color management / colorspace-hint AND renderer ICC!
    const bool usingCompositorCm = (out.targetColorspaceHint != QLatin1String("no"))
                                   || (display.compositorManagesColor && out.iccProfilePath.isEmpty());
    out.noDoubleIccInvariant = !(usingCompositorCm && !out.iccProfilePath.isEmpty());
    out.shaderOutPrimariesIndex = primariesToShaderIndex(out.effectiveTargetPrimaries);
    return out;
}

} // namespace luma
