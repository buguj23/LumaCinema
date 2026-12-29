#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVector>
#include <cstdint>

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
    bool hasKwinBlur = false;
    uint64_t dmabufMainDevice = 0;
    QVector<WaylandDmabufFormat> dmabufFormats;
    WaylandColorOutputInfo primaryColorOutput;

    QJsonObject toJson() const;
};

struct VulkanVideoCodecCaps {
    bool h264 = false;
    bool hevc8 = false;
    bool hevc10 = false;
    bool av1_8 = false;
    bool av1_10 = false;
    bool vp9_8 = false;
    bool vp9_10 = false;

    QStringList toCodecList() const;
    bool supports(const QString &codec, int bitDepth = 8) const;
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
// /dev/dri & /dev/snd inspection, and bounded-timeout D-Bus portal/colord version queries.
class CapabilityProbe {
public:
    static EnvironmentCapabilities probeEnvironment(const QString &qpaPlatformOverride = QString(),
                                                    bool probeDbusPortals = true);

    static PortalCapabilities probePortalsFast(int timeoutMs = 150);

    static GpuCapabilities probeGpu(uint32_t preferredVendorId = 0,
                                    uint32_t preferredDeviceId = 0,
                                    const QByteArray &preferredUuid = QByteArray(),
                                    const QString &rhiBackend = QStringLiteral("vulkan"),
                                    const QString &renderPath = QStringLiteral("unified_scenegraph"));

    static bool probeVaapiProfiles(const QString &renderNodePath,
                                   QString *driverOut,
                                   QStringList *profilesOut);

    static bool probeNvdecRuntime();
    static bool probeV4l2StatelessDecoders();

    static QString resolveDrmRenderNode(int64_t majorNum, int64_t minorNum);
    static QString driverIdToName(uint32_t vkDriverId,
                                  uint32_t vendorId,
                                  const QString &driverName,
                                  const QString &deviceName);
};

} // namespace luma
