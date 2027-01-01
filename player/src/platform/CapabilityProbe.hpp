#pragma once

#include "gpu/GpuDeviceIdentity.hpp"

#include <QByteArray>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVector>
#include <cstdint>

struct VkInstance_T;
struct VkPhysicalDevice_T;

namespace luma {

enum class SandboxKind {
    None,
    Flatpak,
    Snap,
    AppImage,
};

enum class DisplayServerKind {
    Unknown,
    Wayland,
    X11,
    Offscreen,
};

QString sandboxKindToString(SandboxKind kind);
QString displayServerKindToString(DisplayServerKind kind);

struct PortalCapabilities {
    bool sessionDbusAvailable = false;
    bool desktopPortalAvailable = false;
    uint32_t inhibitVersion = 0;
    uint32_t openUriVersion = 0;
    uint32_t fileChooserVersion = 0;
    uint32_t backgroundVersion = 0;
    uint32_t globalShortcutsVersion = 0;
    uint32_t secretVersion = 0;
    bool colordAvailable = false;

    QJsonObject toJson() const;
};

struct EnvironmentCapabilities {
    QString distro;
    QString kernel;
    SandboxKind sandboxKind = SandboxKind::None;
    QString qpaPlatform;
    DisplayServerKind displayServer = DisplayServerKind::Unknown;
    QString desktop;
    bool hasDevSnd = false;
    bool hasDevDri = false;
    bool hasPipeWireSocket = false;
    PortalCapabilities portals;

    bool isWayland() const { return displayServer == DisplayServerKind::Wayland; }
    bool isX11() const { return displayServer == DisplayServerKind::X11; }
    bool isOffscreen() const { return displayServer == DisplayServerKind::Offscreen; }
    bool isFlatpak() const { return sandboxKind == SandboxKind::Flatpak; }
    bool isSnap() const { return sandboxKind == SandboxKind::Snap; }
    bool isAppImage() const { return sandboxKind == SandboxKind::AppImage; }
    bool isSandboxed() const { return sandboxKind == SandboxKind::Flatpak || sandboxKind == SandboxKind::Snap; }

    QJsonObject toJson() const;
};

struct WaylandColorOutputInfo {
    QString outputName;
    bool valid = false;
    bool hdrCapable = false;
    bool wideColorGamut = false;
    QString transferName;
    QString primariesName;
    double rx = 0.6400;
    double ry = 0.3300;
    double gx = 0.3000;
    double gy = 0.6000;
    double bx = 0.1500;
    double by = 0.0600;
    double wx = 0.3127;
    double wy = 0.3290;
    double minLuminanceNits = 0.0;
    double maxLuminanceNits = 0.0;
    double referenceLuminanceNits = 203.0;
    double targetMaxCll = 0.0;
    double targetMaxFall = 0.0;

    QJsonObject toJson() const;
};

struct WaylandDmabufFormat {
    uint32_t fourcc = 0;
    uint64_t modifier = 0;
    bool scanout = false;
};

struct WaylandCapabilities {
    bool connected = false;
    QMap<QString, uint32_t> globals;
    QStringList activeProtocols;
    bool hasColorManagement = false;
    bool hasColorRepresentation = false;
    bool hasPresentationTime = false;
    bool hasLinuxDmabuf = false;
    bool hasFifo = false;
    bool hasCommitTiming = false;
    bool hasLinuxDrmSyncobj = false;
    bool hasContentType = false;
    bool hasIdleInhibit = false;
    bool hasViewporter = false;
    bool hasFractionalScale = false;
    bool hasTearingControl = false;
    bool hasSubcompositor = false;
    bool hasBackgroundEffect = false;
    uint64_t dmabufMainDevice = 0;
    QVector<WaylandDmabufFormat> dmabufFormats;
    WaylandColorOutputInfo primaryColorOutput;

    QJsonObject toJson() const;
};

enum ChromaSubsamplingMask : uint32_t {
    ChromaNone = 0u,
    Chroma420 = 1u << 0,
    Chroma422 = 1u << 1,
    Chroma444 = 1u << 2,
};

enum BitDepthMask : uint32_t {
    BitDepthNone = 0u,
    BitDepth8 = 1u << 0,
    BitDepth10 = 1u << 1,
    BitDepth12 = 1u << 2,
};

constexpr uint32_t bitDepthToMask(int bitDepth) {
    if (bitDepth == 8) return BitDepth8;
    if (bitDepth == 10) return BitDepth10;
    if (bitDepth == 12) return BitDepth12;
    return BitDepthNone;
}

// Exact (chroma, bitDepth) pairing bit: avoids Cartesian over-claiming
// (e.g. 4:4:4 8-bit + 4:2:0 10-bit must NEVER falsely admit 4:4:4 10-bit).
constexpr uint32_t codecFormatCombinationBit(int bitDepth, uint32_t chromaBit) {
    int cIdx = -1;
    if (chromaBit == Chroma420) cIdx = 0;
    else if (chromaBit == Chroma422) cIdx = 1;
    else if (chromaBit == Chroma444) cIdx = 2;
    else return 0u;

    int dIdx = -1;
    if (bitDepth == 8) dIdx = 0;
    else if (bitDepth == 10) dIdx = 1;
    else if (bitDepth == 12) dIdx = 2;
    else return 0u;

    return 1u << static_cast<uint32_t>(cIdx * 3 + dIdx);
}

QString chromaBitToString(uint32_t chromaBit);
QStringList chromaMaskToStrings(uint32_t chromaMask);
QList<int> bitDepthMaskToList(uint32_t bitDepthMask);
uint32_t parseChromaSubsampling(const QString &chroma, QString *canonicalOut = nullptr);

struct CodecExtentBounds {
    uint32_t minCodedWidth = 0;
    uint32_t minCodedHeight = 0;
    uint32_t maxCodedWidth = 0;
    uint32_t maxCodedHeight = 0;
    uint32_t maxMacroblockCount = 0; // Optional (NVDEC nMaxMBCount: ceil(W/16)*ceil(H/16) <= maxMBCount)

    bool hasBounds() const { return maxCodedWidth > 0 && maxCodedHeight > 0; }
    bool admitsExtent(int width, int height) const;
    QJsonObject toJson() const;
};

struct CodecProfileEntry {
    QString codec;           // Canonical lowercase: "h264", "hevc", "av1", "vp9", "vvc", "vp8", "mpeg2"
    QString profileName;     // Backend-native profile label (e.g. "HEVCMain10", "nvdec_hevc_444_10", "v4l2_h264_stateless")
    uint32_t bitDepthMask = BitDepthNone;
    uint32_t chromaMask = ChromaNone;
    uint32_t exactFormatMask = 0; // Exact (chroma, bitDepth) bitmask via codecFormatCombinationBit()
    CodecExtentBounds extent;
    bool stateless = false;  // Used for V4L2 stateless vs stateful M2M decoders
    QString deviceNode;      // Optional node path (e.g. "/dev/video0" or "/dev/dri/renderD128")

    bool supportsFormat(int bitDepth, uint32_t chromaBit) const;
    bool supports(int bitDepth, uint32_t chromaBit = Chroma420, int width = 0, int height = 0) const;
    QJsonObject toJson() const;
};

struct VulkanVideoCodecDetail {
    bool supported = false;
    uint32_t chromaMask = ChromaNone;
    uint32_t bitDepthMask = BitDepthNone;
    uint32_t exactFormatMask = 0;
    uint32_t minCodedWidth = 0;
    uint32_t minCodedHeight = 0;
    uint32_t maxCodedWidth = 0;
    uint32_t maxCodedHeight = 0;
    QVector<CodecProfileEntry> profiles;

    bool hasDetailedData() const {
        return supported || !profiles.isEmpty() || exactFormatMask != 0
               || chromaMask != ChromaNone || bitDepthMask != BitDepthNone;
    }
    void recordProfile(const QString &codec,
                       const QString &profileName,
                       int bitDepth,
                       uint32_t chromaBit,
                       const CodecExtentBounds &bounds);
    bool supports(int bitDepth, uint32_t chromaBit = Chroma420, int width = 0, int height = 0) const;
    QJsonObject toJson() const;
};

struct VulkanVideoCodecCaps {
    // Legacy 4:2:0 8/10-bit booleans preserved 100% for backward compatibility
    bool h264 = false;
    bool hevc8 = false;
    bool hevc10 = false;
    bool av1_8 = false;
    bool av1_10 = false;
    bool vp9_8 = false;
    bool vp9_10 = false;

    // Complete per-codec chroma (4:2:0/4:2:2/4:4:4), bit-depth (8/10/12), and coded extent bounds
    VulkanVideoCodecDetail h264Detail;
    VulkanVideoCodecDetail hevcDetail;
    VulkanVideoCodecDetail av1Detail;
    VulkanVideoCodecDetail vp9Detail;

    QStringList toCodecList() const;
    bool supports(const QString &codec, int bitDepth = 8) const;
    bool supportsProfile(const QString &codec,
                         int bitDepth,
                         uint32_t chromaBit = Chroma420,
                         int width = 0,
                         int height = 0) const;
    const VulkanVideoCodecDetail *detailForCodec(const QString &codec) const;
    bool anySupported() const;
    QJsonObject toJson() const;
};

struct V4l2RawFormatProbeInput {
    QString deviceNode;
    struct CodedFormat {
        uint32_t fourcc = 0;
        CodecExtentBounds extent;
    };
    QVector<CodedFormat> outputFormats;
    QVector<uint32_t> captureFourccs;
};

struct GpuCapabilities {
    QString rhiBackend = QStringLiteral("unknown");
    QString renderPath = QStringLiteral("unknown");
    QString vulkanDevice;
    QString vulkanDeviceType = QStringLiteral("none");
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    uint32_t driverId = 0;
    QString driverIdName = QStringLiteral("unknown");
    QString driverVersion;
    QString vulkanApiVersion;
    QByteArray deviceUuid;
    QByteArray driverUuid;
    QString renderNode;
    int64_t drmRenderMajor = -1;
    int64_t drmRenderMinor = -1;
    VulkanVideoCodecCaps vulkanVideo;
    QString vaapiDriver;
    QStringList vaapiProfiles;
    QVector<CodecProfileEntry> vaapiProfileDetails;
    QVector<CodecProfileEntry> nvdecProfiles;
    QVector<CodecProfileEntry> v4l2Profiles;
    bool vaapiAvailable = false;
    bool nvdecAvailable = false;
    bool v4l2DecodeAvailable = false;
    bool dmabufZeroCopy = false;
    bool externalSemaphoreFd = false;
    bool samplerYcbcrConversion = false;
    bool swapchainColorspace = false;
    bool presentTiming = false;
    bool dp4aSupported = false;
    bool nvOpticalFlowSupported = false;
    bool isSoftwareRasterizer = false;
    double vramTotalMB = 0.0;
    QString rhiFallbackReason;

    GpuDeviceIdentity deviceIdentity() const;
    QString deviceUuidHex() const;
    QJsonObject toJson() const;
};

struct SystemCapabilities {
    EnvironmentCapabilities env;
    WaylandCapabilities wayland;
    GpuCapabilities gpu;

    QJsonObject toJson() const;
};

// Pure runtime capability probe (ZERO distro/DE hardcoding, ZERO blocking CLI forks).
// Uses direct Vulkan profile queries, optional dlopen(libva.so.2 + libva-drm.so.2),
// optional dlopen(libnvcuvid.so.1 + libcuda.so.1), safe O_RDONLY|O_NONBLOCK V4L2 probing,
// /dev/dri & /dev/snd inspection, and bounded-timeout D-Bus portal/colord version queries.
class CapabilityProbe {
public:
    static bool isNonZeroUuid(const QByteArray &uuid);

    static EnvironmentCapabilities probeEnvironment(const QString &qpaPlatformOverride = QString(),
                                                    bool probeDbusPortals = true);

    static PortalCapabilities probePortalsFast(int timeoutMs = 150);

    static GpuCapabilities probeGpu(uint32_t preferredVendorId = 0,
                                    uint32_t preferredDeviceId = 0,
                                    const QByteArray &preferredUuid = QByteArray(),
                                    const QString &rhiBackend = QStringLiteral("vulkan"),
                                    const QString &renderPath = QStringLiteral("unified_scenegraph"),
                                    VkInstance_T *borrowedInstance = nullptr,
                                    VkPhysicalDevice_T *borrowedPhysicalDevice = nullptr,
                                    bool includeExternalCodecProbes = true);

    static void probeExternalCodecCaps(GpuCapabilities &caps);
    static uint64_t vulkanInstanceCreateCount();

    static QVector<GpuCapabilities> probeAllGpus(
        const QString &rhiBackend = QStringLiteral("vulkan"),
        const QString &renderPath = QStringLiteral("unified_scenegraph"));

    static bool probeVaapiProfiles(const QString &renderNodePath,
                                   QString *driverOut,
                                   QStringList *profilesOut,
                                   QVector<CodecProfileEntry> *detailedProfilesOut = nullptr);

    static bool probeNvdecRuntime();
    static bool probeNvdecCaps(const QByteArray &preferredDeviceUuid,
                               QVector<CodecProfileEntry> *profilesOut);

    static bool probeV4l2StatelessDecoders();
    static bool probeV4l2Decoders(QVector<CodecProfileEntry> *profilesOut);
    static QVector<CodecProfileEntry> buildV4l2CodecProfiles(const V4l2RawFormatProbeInput &input);

    static QString resolveDrmRenderNode(int64_t majorNum, int64_t minorNum);
    static QString driverIdToName(uint32_t vkDriverId,
                                  uint32_t vendorId,
                                  const QString &driverName,
                                  const QString &deviceName);
};

} // namespace luma
