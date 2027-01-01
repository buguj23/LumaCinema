#include "platform/CapabilityProbe.hpp"

#include <QJsonArray>
#include <algorithm>

namespace luma {

namespace {

QString canonicalCodecKey(const QString &raw) {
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


} // namespace

QString sandboxKindToString(SandboxKind kind) {
    switch (kind) {
    case SandboxKind::None: return QStringLiteral("none");
    case SandboxKind::Flatpak: return QStringLiteral("flatpak");
    case SandboxKind::Snap: return QStringLiteral("snap");
    case SandboxKind::AppImage: return QStringLiteral("appimage");
    }
    return QStringLiteral("none");
}

QString displayServerKindToString(DisplayServerKind kind) {
    switch (kind) {
    case DisplayServerKind::Wayland: return QStringLiteral("wayland");
    case DisplayServerKind::X11: return QStringLiteral("x11");
    case DisplayServerKind::Offscreen: return QStringLiteral("offscreen");
    case DisplayServerKind::Unknown: return QStringLiteral("unknown");
    }
    return QStringLiteral("unknown");
}

QString chromaBitToString(uint32_t chromaBit) {
    if (chromaBit == Chroma420) return QStringLiteral("4:2:0");
    if (chromaBit == Chroma422) return QStringLiteral("4:2:2");
    if (chromaBit == Chroma444) return QStringLiteral("4:4:4");
    return QStringLiteral("unknown");
}

QStringList chromaMaskToStrings(uint32_t chromaMask) {
    QStringList out;
    if (chromaMask & Chroma420) out << QStringLiteral("4:2:0");
    if (chromaMask & Chroma422) out << QStringLiteral("4:2:2");
    if (chromaMask & Chroma444) out << QStringLiteral("4:4:4");
    return out;
}

QList<int> bitDepthMaskToList(uint32_t bitDepthMask) {
    QList<int> out;
    if (bitDepthMask & BitDepth8) out << 8;
    if (bitDepthMask & BitDepth10) out << 10;
    if (bitDepthMask & BitDepth12) out << 12;
    return out;
}

uint32_t parseChromaSubsampling(const QString &chroma, QString *canonicalOut) {
    const QString raw = chroma.trimmed().toLower();
    if (raw.isEmpty()) {
        if (canonicalOut) *canonicalOut = QStringLiteral("4:2:0");
        return Chroma420;
    }
    if (raw == QLatin1String("420") || raw == QLatin1String("4:2:0")
        || raw.contains(QStringLiteral("420")) || raw.contains(QStringLiteral("nv12"))
        || raw.contains(QStringLiteral("nv21")) || raw.contains(QStringLiteral("p010"))
        || raw.contains(QStringLiteral("p012")) || raw.contains(QStringLiteral("p016"))
        || raw.contains(QStringLiteral("yv12")) || raw.contains(QStringLiteral("iyuv"))) {
        if (canonicalOut) *canonicalOut = QStringLiteral("4:2:0");
        return Chroma420;
    }
    if (raw == QLatin1String("422") || raw == QLatin1String("4:2:2")
        || raw.contains(QStringLiteral("422")) || raw.contains(QStringLiteral("nv16"))
        || raw.contains(QStringLiteral("p210")) || raw.contains(QStringLiteral("p212"))
        || raw.contains(QStringLiteral("p216")) || raw.contains(QStringLiteral("y210"))
        || raw.contains(QStringLiteral("y212")) || raw.contains(QStringLiteral("yuyv"))
        || raw.contains(QStringLiteral("uyvy")) || raw.contains(QStringLiteral("v210"))) {
        if (canonicalOut) *canonicalOut = QStringLiteral("4:2:2");
        return Chroma422;
    }
    if (raw == QLatin1String("444") || raw == QLatin1String("4:4:4")
        || raw.contains(QStringLiteral("444")) || raw.contains(QStringLiteral("nv24"))
        || raw.contains(QStringLiteral("nv42")) || raw.contains(QStringLiteral("p410"))
        || raw.contains(QStringLiteral("p412")) || raw.contains(QStringLiteral("p416"))
        || raw.contains(QStringLiteral("y410")) || raw.contains(QStringLiteral("y412"))
        || raw.contains(QStringLiteral("gbr")) || raw.contains(QStringLiteral("rgb"))
        || raw.contains(QStringLiteral("bgr"))) {
        if (canonicalOut) *canonicalOut = QStringLiteral("4:4:4");
        return Chroma444;
    }
    if (canonicalOut) *canonicalOut = raw;
    return ChromaNone;
}

bool CodecExtentBounds::admitsExtent(int width, int height) const {
    if (width <= 0 || height <= 0) return true;
    if (!hasBounds()) return true;
    const uint32_t w = static_cast<uint32_t>(width);
    const uint32_t h = static_cast<uint32_t>(height);
    if (w > maxCodedWidth || h > maxCodedHeight) return false;
    if (minCodedWidth > 0 && w < minCodedWidth) return false;
    if (minCodedHeight > 0 && h < minCodedHeight) return false;
    if (maxMacroblockCount > 0) {
        const uint64_t mbW = (static_cast<uint64_t>(w) + 15ULL) / 16ULL;
        const uint64_t mbH = (static_cast<uint64_t>(h) + 15ULL) / 16ULL;
        if (mbW * mbH > static_cast<uint64_t>(maxMacroblockCount)) return false;
    }
    return true;
}

QJsonObject CodecExtentBounds::toJson() const {
    QJsonObject obj{
        {QStringLiteral("minCodedWidth"), static_cast<qint64>(minCodedWidth)},
        {QStringLiteral("minCodedHeight"), static_cast<qint64>(minCodedHeight)},
        {QStringLiteral("maxCodedWidth"), static_cast<qint64>(maxCodedWidth)},
        {QStringLiteral("maxCodedHeight"), static_cast<qint64>(maxCodedHeight)},
    };
    if (maxMacroblockCount > 0) {
        obj.insert(QStringLiteral("maxMacroblockCount"), static_cast<qint64>(maxMacroblockCount));
    }
    return obj;
}

bool CodecProfileEntry::supportsFormat(int bitDepth, uint32_t chromaBit) const {
    const uint32_t comb = codecFormatCombinationBit(bitDepth, chromaBit);
    if (comb == 0u) return false;
    if (exactFormatMask != 0u) {
        return (exactFormatMask & comb) != 0u;
    }
    return (bitDepthMask & bitDepthToMask(bitDepth)) != 0u && (chromaMask & chromaBit) != 0u;
}

bool CodecProfileEntry::supports(int bitDepth, uint32_t chromaBit, int width, int height) const {
    return supportsFormat(bitDepth, chromaBit) && extent.admitsExtent(width, height);
}

QJsonObject CodecProfileEntry::toJson() const {
    QJsonArray chromas;
    for (const QString &c : chromaMaskToStrings(chromaMask)) {
        chromas.append(c);
    }
    QJsonArray depths;
    for (int d : bitDepthMaskToList(bitDepthMask)) {
        depths.append(d);
    }
    QJsonObject obj{
        {QStringLiteral("codec"), codec},
        {QStringLiteral("profile"), profileName},
        {QStringLiteral("chromaSubsampling"), chromas},
        {QStringLiteral("bitDepths"), depths},
        {QStringLiteral("exactFormatMask"), static_cast<qint64>(exactFormatMask)},
        {QStringLiteral("extent"), extent.toJson()},
    };
    if (stateless) obj.insert(QStringLiteral("stateless"), true);
    if (!deviceNode.isEmpty()) obj.insert(QStringLiteral("deviceNode"), deviceNode);
    return obj;
}

void VulkanVideoCodecDetail::recordProfile(const QString &codec,
                                           const QString &profileName,
                                           int bitDepth,
                                           uint32_t chromaBit,
                                           const CodecExtentBounds &bounds) {
    const uint32_t comb = codecFormatCombinationBit(bitDepth, chromaBit);
    if (comb == 0u) return;

    CodecProfileEntry entry;
    entry.codec = canonicalCodecKey(codec);
    entry.profileName = profileName;
    entry.bitDepthMask = bitDepthToMask(bitDepth);
    entry.chromaMask = chromaBit;
    entry.exactFormatMask = comb;
    entry.extent = bounds;
    profiles.append(entry);

    supported = true;
    chromaMask |= chromaBit;
    bitDepthMask |= entry.bitDepthMask;
    exactFormatMask |= comb;
    if (bounds.minCodedWidth > 0) {
        minCodedWidth = (minCodedWidth == 0)
                            ? bounds.minCodedWidth
                            : std::min(minCodedWidth, bounds.minCodedWidth);
    }
    if (bounds.minCodedHeight > 0) {
        minCodedHeight = (minCodedHeight == 0)
                             ? bounds.minCodedHeight
                             : std::min(minCodedHeight, bounds.minCodedHeight);
    }
    maxCodedWidth = std::max(maxCodedWidth, bounds.maxCodedWidth);
    maxCodedHeight = std::max(maxCodedHeight, bounds.maxCodedHeight);
}

bool VulkanVideoCodecDetail::supports(int bitDepth, uint32_t chromaBit, int width, int height) const {
    const uint32_t comb = codecFormatCombinationBit(bitDepth, chromaBit);
    if (comb == 0u) return false;
    if (!profiles.isEmpty()) {
        for (const auto &entry : profiles) {
            if (entry.supports(bitDepth, chromaBit, width, height)) {
                return true;
            }
        }
        return false;
    }
    const bool fmtOk = (exactFormatMask != 0u)
                           ? ((exactFormatMask & comb) != 0u)
                           : (((chromaMask & chromaBit) != 0u)
                              && ((bitDepthMask & bitDepthToMask(bitDepth)) != 0u));
    if (!fmtOk) return false;
    const CodecExtentBounds summary{minCodedWidth, minCodedHeight, maxCodedWidth, maxCodedHeight, 0};
    return summary.admitsExtent(width, height);
}

QJsonObject VulkanVideoCodecDetail::toJson() const {
    QJsonArray chromas;
    for (const QString &c : chromaMaskToStrings(chromaMask)) {
        chromas.append(c);
    }
    QJsonArray depths;
    for (int d : bitDepthMaskToList(bitDepthMask)) {
        depths.append(d);
    }
    QJsonArray profArr;
    for (const auto &p : profiles) {
        profArr.append(p.toJson());
    }
    return QJsonObject{
        {QStringLiteral("supported"), supported},
        {QStringLiteral("chromaSubsampling"), chromas},
        {QStringLiteral("bitDepths"), depths},
        {QStringLiteral("minCodedWidth"), static_cast<qint64>(minCodedWidth)},
        {QStringLiteral("minCodedHeight"), static_cast<qint64>(minCodedHeight)},
        {QStringLiteral("maxCodedWidth"), static_cast<qint64>(maxCodedWidth)},
        {QStringLiteral("maxCodedHeight"), static_cast<qint64>(maxCodedHeight)},
        {QStringLiteral("profiles"), profArr},
    };
}

QJsonObject PortalCapabilities::toJson() const {
    return QJsonObject{
        {QStringLiteral("sessionDbus"), sessionDbusAvailable},
        {QStringLiteral("desktopPortal"), desktopPortalAvailable},
        {QStringLiteral("inhibitVersion"), static_cast<int>(inhibitVersion)},
        {QStringLiteral("openUriVersion"), static_cast<int>(openUriVersion)},
        {QStringLiteral("fileChooserVersion"), static_cast<int>(fileChooserVersion)},
        {QStringLiteral("backgroundVersion"), static_cast<int>(backgroundVersion)},
        {QStringLiteral("globalShortcutsVersion"), static_cast<int>(globalShortcutsVersion)},
        {QStringLiteral("secretVersion"), static_cast<int>(secretVersion)},
        {QStringLiteral("colord"), colordAvailable},
    };
}

QJsonObject EnvironmentCapabilities::toJson() const {
    return QJsonObject{
        {QStringLiteral("distro"), distro},
        {QStringLiteral("kernel"), kernel},
        {QStringLiteral("sandboxKind"), sandboxKindToString(sandboxKind)},
        {QStringLiteral("qpaPlatform"), qpaPlatform},
        {QStringLiteral("displayServer"), displayServerKindToString(displayServer)},
        {QStringLiteral("desktop"), desktop},
        {QStringLiteral("hasDevSnd"), hasDevSnd},
        {QStringLiteral("hasDevDri"), hasDevDri},
        {QStringLiteral("hasPipeWireSocket"), hasPipeWireSocket},
    };
}

QJsonObject WaylandColorOutputInfo::toJson() const {
    return QJsonObject{
        {QStringLiteral("outputName"), outputName},
        {QStringLiteral("valid"), valid},
        {QStringLiteral("hdrCapable"), hdrCapable},
        {QStringLiteral("wideColorGamut"), wideColorGamut},
        {QStringLiteral("transfer"), transferName},
        {QStringLiteral("primaries"), primariesName},
        {QStringLiteral("minLuminanceNits"), minLuminanceNits},
        {QStringLiteral("maxLuminanceNits"), maxLuminanceNits},
        {QStringLiteral("referenceLuminanceNits"), referenceLuminanceNits},
        {QStringLiteral("targetMaxCll"), targetMaxCll},
        {QStringLiteral("targetMaxFall"), targetMaxFall},
    };
}

QJsonObject WaylandCapabilities::toJson() const {
    QJsonObject globalsObj;
    for (auto it = globals.cbegin(); it != globals.cend(); ++it) {
        globalsObj.insert(it.key(), static_cast<int>(it.value()));
    }
    QJsonArray activeArr;
    for (const QString &p : activeProtocols) {
        activeArr.append(p);
    }
    QJsonObject out{
        {QStringLiteral("connected"), connected},
        {QStringLiteral("globals"), globalsObj},
        {QStringLiteral("activeProtocols"), activeArr},
    };
    if (primaryColorOutput.valid) {
        out.insert(QStringLiteral("primaryColorOutput"), primaryColorOutput.toJson());
    }
    return out;
}

const VulkanVideoCodecDetail *VulkanVideoCodecCaps::detailForCodec(const QString &codec) const {
    const QString c = canonicalCodecKey(codec);
    if (c == QLatin1String("h264")) return &h264Detail;
    if (c == QLatin1String("hevc")) return &hevcDetail;
    if (c == QLatin1String("av1")) return &av1Detail;
    if (c == QLatin1String("vp9")) return &vp9Detail;
    return nullptr;
}

bool VulkanVideoCodecCaps::anySupported() const {
    return h264 || hevc8 || hevc10 || av1_8 || av1_10 || vp9_8 || vp9_10
           || h264Detail.hasDetailedData() || hevcDetail.hasDetailedData()
           || av1Detail.hasDetailedData() || vp9Detail.hasDetailedData();
}

QStringList VulkanVideoCodecCaps::toCodecList() const {
    QStringList out;
    if (h264 || h264Detail.supports(8, Chroma420)) out << QStringLiteral("h264");
    if (hevc8 || hevcDetail.supports(8, Chroma420)) out << QStringLiteral("hevc_8");
    if (hevc10 || hevcDetail.supports(10, Chroma420)) out << QStringLiteral("hevc_10");
    if (hevcDetail.supports(12, Chroma420)) out << QStringLiteral("hevc_12");
    if (av1_8 || av1Detail.supports(8, Chroma420)) out << QStringLiteral("av1_8");
    if (av1_10 || av1Detail.supports(10, Chroma420)) out << QStringLiteral("av1_10");
    if (av1Detail.supports(12, Chroma420)) out << QStringLiteral("av1_12");
    if (vp9_8 || vp9Detail.supports(8, Chroma420)) out << QStringLiteral("vp9_8");
    if (vp9_10 || vp9Detail.supports(10, Chroma420)) out << QStringLiteral("vp9_10");
    if (vp9Detail.supports(12, Chroma420)) out << QStringLiteral("vp9_12");
    return out;
}

bool VulkanVideoCodecCaps::supportsProfile(const QString &codec,
                                           int bitDepth,
                                           uint32_t chromaBit,
                                           int width,
                                           int height) const {
    const QString c = canonicalCodecKey(codec);
    const VulkanVideoCodecDetail *detail = detailForCodec(c);
    if (!detail) return false;
    if (detail->hasDetailedData()) {
        return detail->supports(bitDepth, chromaBit, width, height);
    }

    // Legacy boolean-only mode: booleans represent ONLY exact probed 4:2:0 8/10-bit profiles
    if (chromaBit != Chroma420) return false;
    if (bitDepth != 8 && bitDepth != 10) return false;
    const bool is10 = bitDepth >= 10;
    if (c == QLatin1String("h264")) {
        return !is10 && h264;
    }
    if (c == QLatin1String("hevc")) {
        return is10 ? hevc10 : (hevc8 || hevc10);
    }
    if (c == QLatin1String("av1")) {
        return is10 ? av1_10 : (av1_8 || av1_10);
    }
    if (c == QLatin1String("vp9")) {
        return is10 ? vp9_10 : (vp9_8 || vp9_10);
    }
    return false;
}

bool VulkanVideoCodecCaps::supports(const QString &codec, int bitDepth) const {
    return supportsProfile(codec, bitDepth, Chroma420, 0, 0);
}

QJsonObject VulkanVideoCodecCaps::toJson() const {
    return QJsonObject{
        {QStringLiteral("h264"), h264Detail.toJson()},
        {QStringLiteral("hevc"), hevcDetail.toJson()},
        {QStringLiteral("av1"), av1Detail.toJson()},
        {QStringLiteral("vp9"), vp9Detail.toJson()},
    };
}

GpuDeviceIdentity GpuCapabilities::deviceIdentity() const {
    GpuDeviceIdentity id;
    if (CapabilityProbe::isNonZeroUuid(deviceUuid)) {
        std::memcpy(id.uuid.data(), deviceUuid.constData(), id.uuid.size());
    }
    if (drmRenderMajor >= 0 && drmRenderMinor >= 0) {
        id.renderNode = {drmRenderMajor, drmRenderMinor};
    }
    return id;
}

QString GpuCapabilities::deviceUuidHex() const {
    return QString::fromLatin1(deviceUuid.toHex());
}

QJsonObject GpuCapabilities::toJson() const {
    QJsonArray vkCodecs;
    for (const QString &c : vulkanVideo.toCodecList()) {
        vkCodecs.append(c);
    }
    QJsonArray vaArr;
    for (const QString &p : vaapiProfiles) {
        vaArr.append(p);
    }
    QJsonArray vaDetailArr;
    for (const auto &p : vaapiProfileDetails) {
        vaDetailArr.append(p.toJson());
    }
    QJsonArray nvdecArr;
    for (const auto &p : nvdecProfiles) {
        nvdecArr.append(p.toJson());
    }
    QJsonArray v4l2Arr;
    for (const auto &p : v4l2Profiles) {
        v4l2Arr.append(p.toJson());
    }
    return QJsonObject{
        {QStringLiteral("rhiBackend"), rhiBackend},
        {QStringLiteral("rhiFallbackReason"), rhiFallbackReason},
        {QStringLiteral("renderPath"), renderPath},
        {QStringLiteral("vulkanDevice"), vulkanDevice},
        {QStringLiteral("vulkanDeviceType"), vulkanDeviceType},
        {QStringLiteral("driverId"), driverIdName},
        {QStringLiteral("driverVersion"), driverVersion},
        {QStringLiteral("deviceUuid"), deviceUuidHex()},
        {QStringLiteral("renderNode"), renderNode},
        {QStringLiteral("vulkanVideoCodecs"), vkCodecs},
        {QStringLiteral("vulkanVideoDetails"), vulkanVideo.toJson()},
        {QStringLiteral("vaapiAvailable"), vaapiAvailable},
        {QStringLiteral("vaapiDriver"), vaapiDriver},
        {QStringLiteral("vaapiProfiles"), vaArr},
        {QStringLiteral("vaapiProfileDetails"), vaDetailArr},
        {QStringLiteral("nvdecAvailable"), nvdecAvailable},
        {QStringLiteral("nvdecProfiles"), nvdecArr},
        {QStringLiteral("v4l2DecodeAvailable"), v4l2DecodeAvailable},
        {QStringLiteral("v4l2Profiles"), v4l2Arr},
        {QStringLiteral("dmabufZeroCopy"), dmabufZeroCopy},
        {QStringLiteral("dp4aSupported"), dp4aSupported},
        {QStringLiteral("isSoftwareRasterizer"), isSoftwareRasterizer},
    };
}

QJsonObject SystemCapabilities::toJson() const {
    return QJsonObject{
        {QStringLiteral("env"), env.toJson()},
        {QStringLiteral("wayland"), wayland.toJson()},
        {QStringLiteral("gpu"), gpu.toJson()},
    };
}


} // namespace luma
