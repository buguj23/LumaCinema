#include "platform/CapabilityProbe.hpp"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QSysInfo>
#include <QVariant>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <utility>
#include <vector>
#include <vulkan/vulkan.h>

#ifdef Q_OS_UNIX
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/videodev2.h>
#endif
#endif

namespace luma {

namespace {

std::atomic<uint64_t> g_vkInstanceCreateCount{0};

template <typename Fn>
class ScopeExit {
public:
    explicit ScopeExit(Fn &&fn) : m_fn(std::forward<Fn>(fn)) {}
    ~ScopeExit() {
        if (m_active) m_fn();
    }
    ScopeExit(const ScopeExit &) = delete;
    ScopeExit &operator=(const ScopeExit &) = delete;
    void dismiss() { m_active = false; }

private:
    Fn m_fn;
    bool m_active = true;
};

template <typename Fn>
ScopeExit<Fn> makeScopeExit(Fn &&fn) {
    return ScopeExit<Fn>(std::forward<Fn>(fn));
}

#ifdef Q_OS_UNIX
class ScopedFd {
public:
    explicit ScopedFd(int fd = -1) : m_fd(fd) {}
    ~ScopedFd() { reset(); }
    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;
    ScopedFd(ScopedFd &&other) noexcept : m_fd(other.m_fd) { other.m_fd = -1; }
    ScopedFd &operator=(ScopedFd &&other) noexcept {
        if (this != &other) {
            reset();
            m_fd = other.m_fd;
            other.m_fd = -1;
        }
        return *this;
    }

    int get() const { return m_fd; }
    bool valid() const { return m_fd >= 0; }
    void reset(int fd = -1) {
        if (m_fd >= 0) ::close(m_fd);
        m_fd = fd;
    }

private:
    int m_fd = -1;
};

class ScopedDlHandle {
public:
    explicit ScopedDlHandle(void *handle = nullptr) : m_handle(handle) {}
    ~ScopedDlHandle() { reset(); }
    ScopedDlHandle(const ScopedDlHandle &) = delete;
    ScopedDlHandle &operator=(const ScopedDlHandle &) = delete;
    ScopedDlHandle(ScopedDlHandle &&other) noexcept : m_handle(other.m_handle) { other.m_handle = nullptr; }
    ScopedDlHandle &operator=(ScopedDlHandle &&other) noexcept {
        if (this != &other) {
            reset();
            m_handle = other.m_handle;
            other.m_handle = nullptr;
        }
        return *this;
    }

    void *get() const { return m_handle; }
    explicit operator bool() const { return m_handle != nullptr; }
    void reset(void *handle = nullptr) {
        if (m_handle) ::dlclose(m_handle);
        m_handle = handle;
    }

private:
    void *m_handle = nullptr;
};
#endif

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

void masksFromExactFormats(uint32_t exactFormatMask, uint32_t &bitDepthMaskOut, uint32_t &chromaMaskOut) {
    uint32_t dm = BitDepthNone;
    uint32_t cm = ChromaNone;
    const uint32_t chromas[3] = {Chroma420, Chroma422, Chroma444};
    const int depths[3] = {8, 10, 12};
    for (uint32_t c : chromas) {
        for (int d : depths) {
            if (exactFormatMask & codecFormatCombinationBit(d, c)) {
                cm |= c;
                dm |= bitDepthToMask(d);
            }
        }
    }
    bitDepthMaskOut = dm;
    chromaMaskOut = cm;
}

QString readOsReleaseDistro() {
    QFile f(QStringLiteral("/etc/os-release"));
    if (!f.open(QIODevice::ReadOnly)) {
        return QSysInfo::prettyProductName();
    }
    QString pretty;
    QString id;
    while (!f.atEnd()) {
        const QString line = QString::fromUtf8(f.readLine()).trimmed();
        if (line.startsWith(QStringLiteral("PRETTY_NAME="))) {
            pretty = line.mid(12).trimmed();
            if (pretty.size() >= 2 && pretty.front() == QLatin1Char('"') && pretty.back() == QLatin1Char('"')) {
                pretty = pretty.mid(1, pretty.size() - 2);
            }
        } else if (line.startsWith(QStringLiteral("ID="))) {
            id = line.mid(3).trimmed();
            if (id.size() >= 2 && id.front() == QLatin1Char('"') && id.back() == QLatin1Char('"')) {
                id = id.mid(1, id.size() - 2);
            }
        }
    }
    if (!pretty.isEmpty()) return pretty;
    if (!id.isEmpty()) return id;
    return QSysInfo::prettyProductName();
}

SandboxKind detectSandboxKind() {
    if (QFileInfo::exists(QStringLiteral("/.flatpak-info"))
        || !qEnvironmentVariable("FLATPAK_ID").trimmed().isEmpty()) {
        return SandboxKind::Flatpak;
    }
    if (!qEnvironmentVariable("SNAP").trimmed().isEmpty()
        || !qEnvironmentVariable("SNAP_NAME").trimmed().isEmpty()) {
        return SandboxKind::Snap;
    }
    if (!qEnvironmentVariable("APPIMAGE").trimmed().isEmpty()
        || !qEnvironmentVariable("APPDIR").trimmed().isEmpty()) {
        return SandboxKind::AppImage;
    }
    return SandboxKind::None;
}

DisplayServerKind classifyDisplayServer(const QString &qpaPlatform) {
    const QString p = qpaPlatform.trimmed().toLower();
    if (p.contains(QStringLiteral("wayland"))) return DisplayServerKind::Wayland;
    if (p == QStringLiteral("xcb") || p.contains(QStringLiteral("x11"))) return DisplayServerKind::X11;
    if (p == QStringLiteral("offscreen") || p == QStringLiteral("minimal") || p == QStringLiteral("headless")) {
        return DisplayServerKind::Offscreen;
    }
    return DisplayServerKind::Unknown;
}

bool checkReadableNodes(const QString &dirPath, const QStringList &nameFilters) {
    QDir dir(dirPath);
    if (!dir.exists()) return false;
    const QFileInfoList entries = dir.entryInfoList(nameFilters, QDir::System | QDir::Files | QDir::NoDotAndDotDot);
    for (const QFileInfo &fi : entries) {
        if (fi.isReadable()) return true;
    }
    return false;
}

uint32_t queryPortalInterfaceVersion(QDBusConnection &bus, const QString &iface, int timeoutMs) {
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.portal.Desktop"),
        QStringLiteral("/org/freedesktop/portal/desktop"),
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("Get"));
    call << iface << QStringLiteral("version");
    const QDBusMessage reply = bus.call(call, QDBus::Block, timeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        return 0;
    }
    const QVariant v = reply.arguments().first();
    if (v.canConvert<QDBusVariant>()) {
        return v.value<QDBusVariant>().variant().toUInt();
    }
    return v.toUInt();
}

// Headerless VA-API ABI definitions matching <va/va.h> exactly.
struct VaConfigAttribAbi {
    int32_t type;    // VAConfigAttribType (0 = VAConfigAttribRTFormat)
    uint32_t value;  // Bitmask or VA_ATTRIB_NOT_SUPPORTED (0x80000000)
};
static_assert(sizeof(VaConfigAttribAbi) == 8);
static_assert(offsetof(VaConfigAttribAbi, type) == 0);
static_assert(offsetof(VaConfigAttribAbi, value) == 4);

struct VaGenericValueAbi {
    int32_t type;    // VAGenericValueType (1 = Integer, 2 = Float, 3 = Pointer, 4 = Func)
    union {
        int32_t i;
        float f;
        void *p;
        void (*fn)(void);
    } value;
};
static_assert(offsetof(VaGenericValueAbi, type) == 0);
static_assert(offsetof(VaGenericValueAbi, value) == sizeof(void *));

struct VaSurfaceAttribAbi {
    int32_t type;           // VASurfaceAttribType (2=MinW, 3=MaxW, 4=MinH, 5=MaxH)
    uint32_t flags;         // VA_SURFACE_ATTRIB_GETTABLE = 1
    VaGenericValueAbi value;
};
static_assert(offsetof(VaSurfaceAttribAbi, type) == 0);
static_assert(offsetof(VaSurfaceAttribAbi, flags) == 4);
static_assert(offsetof(VaSurfaceAttribAbi, value) == 8);

constexpr int32_t kVaEntrypointVld = 1;
constexpr int32_t kVaConfigAttribRtFormat = 0;
constexpr uint32_t kVaAttribNotSupported = 0x80000000u;
constexpr int32_t kVaStatusSuccess = 0;
constexpr int32_t kVaStatusErrorMaxNumExceeded = 0x0b;
constexpr int32_t kVaGenericValueTypeInteger = 1;
constexpr int32_t kVaSurfaceAttribMinWidth = 2;
constexpr int32_t kVaSurfaceAttribMaxWidth = 3;
constexpr int32_t kVaSurfaceAttribMinHeight = 4;
constexpr int32_t kVaSurfaceAttribMaxHeight = 5;

constexpr uint32_t kVaRtFormatYuv420    = 0x00000001u;
constexpr uint32_t kVaRtFormatYuv422    = 0x00000002u;
constexpr uint32_t kVaRtFormatYuv444    = 0x00000004u;
constexpr uint32_t kVaRtFormatYuv420_10 = 0x00000100u;
constexpr uint32_t kVaRtFormatYuv422_10 = 0x00000200u;
constexpr uint32_t kVaRtFormatYuv444_10 = 0x00000400u;
constexpr uint32_t kVaRtFormatYuv420_12 = 0x00001000u;
constexpr uint32_t kVaRtFormatYuv422_12 = 0x00002000u;
constexpr uint32_t kVaRtFormatYuv444_12 = 0x00004000u;

uint32_t vaRtFormatMaskToExactFormats(uint32_t rtMask) {
    uint32_t out = 0;
    if (rtMask & kVaRtFormatYuv420)    out |= codecFormatCombinationBit(8, Chroma420);
    if (rtMask & kVaRtFormatYuv422)    out |= codecFormatCombinationBit(8, Chroma422);
    if (rtMask & kVaRtFormatYuv444)    out |= codecFormatCombinationBit(8, Chroma444);
    if (rtMask & kVaRtFormatYuv420_10) out |= codecFormatCombinationBit(10, Chroma420);
    if (rtMask & kVaRtFormatYuv422_10) out |= codecFormatCombinationBit(10, Chroma422);
    if (rtMask & kVaRtFormatYuv444_10) out |= codecFormatCombinationBit(10, Chroma444);
    if (rtMask & kVaRtFormatYuv420_12) out |= codecFormatCombinationBit(12, Chroma420);
    if (rtMask & kVaRtFormatYuv422_12) out |= codecFormatCombinationBit(12, Chroma422);
    if (rtMask & kVaRtFormatYuv444_12) out |= codecFormatCombinationBit(12, Chroma444);
    return out;
}

struct VaProfileMeta {
    const char *name = nullptr;
    const char *codec = nullptr;
    // Maximum spec-valid (chroma, bitDepth) combinations allowed for this VAProfile
    uint32_t specCeilingMask = 0;
    // Conservative fallback if vaGetConfigAttributes(RTFormat) is unsupported by driver
    uint32_t fallbackMask = 0;
};

VaProfileMeta vaProfileMeta(int profile) {
    constexpr uint32_t k420_8  = codecFormatCombinationBit(8, Chroma420);
    constexpr uint32_t k420_10 = codecFormatCombinationBit(10, Chroma420);
    constexpr uint32_t k420_12 = codecFormatCombinationBit(12, Chroma420);
    constexpr uint32_t k422_8  = codecFormatCombinationBit(8, Chroma422);
    constexpr uint32_t k422_10 = codecFormatCombinationBit(10, Chroma422);
    constexpr uint32_t k422_12 = codecFormatCombinationBit(12, Chroma422);
    constexpr uint32_t k444_8  = codecFormatCombinationBit(8, Chroma444);
    constexpr uint32_t k444_10 = codecFormatCombinationBit(10, Chroma444);
    constexpr uint32_t k444_12 = codecFormatCombinationBit(12, Chroma444);

    switch (profile) {
    case 6:  return {"H264Main", "h264", k420_8, k420_8};
    case 7:  return {"H264High", "h264", k420_8, k420_8};
    case 13: return {"H264ConstrainedBaseline", "h264", k420_8, k420_8};
    case 36: return {"H264High10", "h264", k420_8 | k420_10, k420_8 | k420_10};
    case 40: return {"H264High422", "h264", k420_8 | k420_10 | k422_8 | k422_10, k422_8 | k422_10};
    case 17: return {"HEVCMain", "hevc", k420_8, k420_8};
    case 18: return {"HEVCMain10", "hevc", k420_8 | k420_10, k420_8 | k420_10};
    case 23: return {"HEVCMain12", "hevc", k420_8 | k420_10 | k420_12, k420_8 | k420_10 | k420_12};
    case 24: return {"HEVCMain422_10", "hevc", k422_8 | k422_10, k422_8 | k422_10};
    case 25: return {"HEVCMain422_12", "hevc", k422_8 | k422_10 | k422_12, k422_8 | k422_10 | k422_12};
    case 26: return {"HEVCMain444", "hevc", k444_8, k444_8};
    case 27: return {"HEVCMain444_10", "hevc", k444_8 | k444_10, k444_8 | k444_10};
    case 28: return {"HEVCMain444_12", "hevc", k444_8 | k444_10 | k444_12, k444_8 | k444_10 | k444_12};
    case 19: return {"VP9Profile0", "vp9", k420_8, k420_8};
    case 20: return {"VP9Profile1", "vp9", k422_8 | k444_8, k422_8 | k444_8};
    case 21: return {"VP9Profile2", "vp9", k420_10 | k420_12, k420_10};
    case 22: return {"VP9Profile3", "vp9", k422_10 | k422_12 | k444_10 | k444_12, k422_10 | k444_10};
    case 32: return {"AV1Profile0", "av1", k420_8 | k420_10, k420_8 | k420_10};
    case 33: return {"AV1Profile1", "av1", k420_8 | k420_10 | k444_8 | k444_10, k420_8 | k420_10 | k444_8 | k444_10};
    case 39: return {"AV1Profile2", "av1",
                     k420_8 | k420_10 | k420_12 | k422_8 | k422_10 | k422_12 | k444_8 | k444_10 | k444_12,
                     k420_8 | k420_10 | k420_12 | k422_8 | k422_10 | k422_12 | k444_8 | k444_10 | k444_12};
    case 37: return {"VVCMain10", "vvc", k420_8 | k420_10, k420_8 | k420_10};
    case 38: return {"VVCMultilayerMain10", "vvc", k420_8 | k420_10, k420_8 | k420_10};
    default: return {};
    }
}

void silentVaLogCallback(void *, const char *) {}

#ifdef Q_OS_UNIX
QString drmKernelDriverName(const QString &renderNodePath) {
    const QString base = QFileInfo(renderNodePath).fileName();
    if (base.isEmpty()) return {};
    const QFileInfo link(QStringLiteral("/sys/class/drm/%1/device/driver").arg(base));
    if (!link.exists()) return {};
    return QFileInfo(link.canonicalFilePath()).fileName().toLower();
}

QStringList conflictingVaDriverOverrides(const QString &kernelDriver, const QString &envVaDriver) {
    if (envVaDriver.isEmpty() || kernelDriver.isEmpty()) return {};
    if (kernelDriver == QLatin1String("i915") || kernelDriver == QLatin1String("xe")) {
        if (envVaDriver != QLatin1String("ihd") && envVaDriver != QLatin1String("i965")) {
            return {QStringLiteral("iHD"), QStringLiteral("i965")};
        }
    } else if (kernelDriver == QLatin1String("amdgpu")) {
        if (envVaDriver != QLatin1String("radeonsi")) {
            return {QStringLiteral("radeonsi")};
        }
    } else if (kernelDriver == QLatin1String("radeon")) {
        if (envVaDriver != QLatin1String("r600") && envVaDriver != QLatin1String("radeonsi")) {
            return {QStringLiteral("r600"), QStringLiteral("radeonsi")};
        }
    } else if (kernelDriver == QLatin1String("nouveau")) {
        if (envVaDriver != QLatin1String("nouveau")) {
            return {QStringLiteral("nouveau")};
        }
    }
    return {};
}
#endif

// Headerless NVDEC CUVIDDECODECAPS ABI struct matching <ffnvcodec/dynlink_cuviddec.h> exactly.
struct NvCuvidDecodeCapsAbi {
    int32_t eCodecType;
    int32_t eChromaFormat;
    uint32_t nBitDepthMinus8;
    uint32_t reserved1[3];

    uint8_t bIsSupported;
    uint8_t nNumNVDECs;
    uint16_t nOutputFormatMask;
    uint32_t nMaxWidth;
    uint32_t nMaxHeight;
    uint32_t nMaxMBCount;
    uint16_t nMinWidth;
    uint16_t nMinHeight;
    uint8_t bIsHistogramSupported;
    uint8_t nCounterBitDepth;
    uint16_t nMaxHistogramBins;
    uint8_t bIsDecodeStatsSupported;
    uint8_t reserved4[3];
    uint32_t reserved3[9];
};
static_assert(sizeof(NvCuvidDecodeCapsAbi) == 88);
static_assert(offsetof(NvCuvidDecodeCapsAbi, eCodecType) == 0);
static_assert(offsetof(NvCuvidDecodeCapsAbi, eChromaFormat) == 4);
static_assert(offsetof(NvCuvidDecodeCapsAbi, nBitDepthMinus8) == 8);
static_assert(offsetof(NvCuvidDecodeCapsAbi, bIsSupported) == 24);
static_assert(offsetof(NvCuvidDecodeCapsAbi, nMaxWidth) == 28);
static_assert(offsetof(NvCuvidDecodeCapsAbi, nMaxHeight) == 32);
static_assert(offsetof(NvCuvidDecodeCapsAbi, nMaxMBCount) == 36);
static_assert(offsetof(NvCuvidDecodeCapsAbi, nMinWidth) == 40);
static_assert(offsetof(NvCuvidDecodeCapsAbi, nMinHeight) == 42);

struct CuUuidAbi {
    char bytes[16];
};
static_assert(sizeof(CuUuidAbi) == 16);

QString vkDeviceTypeToString(VkPhysicalDeviceType t) {
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return QStringLiteral("discrete");
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return QStringLiteral("integrated");
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return QStringLiteral("virtual");
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return QStringLiteral("cpu");
    default: return QStringLiteral("other");
    }
}

#ifdef VK_KHR_video_decode_queue
bool queryVkVideoProfile(PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR fnQuery,
                         VkPhysicalDevice dev,
                         const VkVideoProfileInfoKHR &profileInfo,
                         void *codecCapsPNext,
                         CodecExtentBounds *boundsOut) {
    if (!fnQuery) return false;
    VkVideoDecodeCapabilitiesKHR decodeCaps{};
    decodeCaps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR;
    decodeCaps.pNext = codecCapsPNext;

    VkVideoCapabilitiesKHR caps{};
    caps.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
    caps.pNext = &decodeCaps;

    const VkResult res = fnQuery(dev, &profileInfo, &caps);
    if (res != VK_SUCCESS || caps.maxCodedExtent.width == 0 || caps.maxCodedExtent.height == 0) {
        return false;
    }
    if (boundsOut) {
        boundsOut->minCodedWidth = caps.minCodedExtent.width;
        boundsOut->minCodedHeight = caps.minCodedExtent.height;
        boundsOut->maxCodedWidth = caps.maxCodedExtent.width;
        boundsOut->maxCodedHeight = caps.maxCodedExtent.height;
        boundsOut->maxMacroblockCount = 0;
    }
    return true;
}

VkVideoChromaSubsamplingFlagBitsKHR toVkChromaBit(uint32_t chromaBit) {
    if (chromaBit == Chroma422) return VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR;
    if (chromaBit == Chroma444) return VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
    return VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
}

VkVideoComponentBitDepthFlagBitsKHR toVkDepthBit(int bitDepth) {
    if (bitDepth == 10) return VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
    if (bitDepth == 12) return VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR;
    return VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
}
#endif

constexpr uint32_t makeFourcc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a))
           | (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8)
           | (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16)
           | (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

struct V4l2CodedInfo {
    const char *codec = nullptr;
    const char *tag = nullptr;
    bool stateless = false;
    uint32_t allowedFormatMask = 0;
};

V4l2CodedInfo classifyV4l2CodedFourcc(uint32_t fourcc) {
    constexpr uint32_t k420_8  = codecFormatCombinationBit(8, Chroma420);
    constexpr uint32_t k420_10 = codecFormatCombinationBit(10, Chroma420);
    constexpr uint32_t k422_8  = codecFormatCombinationBit(8, Chroma422);
    constexpr uint32_t k422_10 = codecFormatCombinationBit(10, Chroma422);
    constexpr uint32_t k444_8  = codecFormatCombinationBit(8, Chroma444);
    constexpr uint32_t k444_10 = codecFormatCombinationBit(10, Chroma444);
    constexpr uint32_t kAll8_10 = k420_8 | k420_10 | k422_8 | k422_10 | k444_8 | k444_10;

    switch (fourcc) {
    case makeFourcc('H', '2', '6', '4'):
    case makeFourcc('A', 'V', 'C', '1'):
        return {"h264", "v4l2_h264_m2m", false, k420_8};
    case makeFourcc('S', '2', '6', '4'):
        return {"h264", "v4l2_h264_stateless", true, k420_8};
    case makeFourcc('H', 'E', 'V', 'C'):
        return {"hevc", "v4l2_hevc_m2m", false, kAll8_10};
    case makeFourcc('S', '2', '6', '5'):
        return {"hevc", "v4l2_hevc_stateless", true, kAll8_10};
    case makeFourcc('V', 'P', '8', '0'):
        return {"vp8", "v4l2_vp8_m2m", false, k420_8};
    case makeFourcc('V', 'P', '8', 'F'):
        return {"vp8", "v4l2_vp8_stateless", true, k420_8};
    case makeFourcc('V', 'P', '9', '0'):
        return {"vp9", "v4l2_vp9_m2m", false, kAll8_10};
    case makeFourcc('V', 'P', '9', 'F'):
        return {"vp9", "v4l2_vp9_stateless", true, kAll8_10};
    case makeFourcc('A', 'V', '0', '1'):
        return {"av1", "v4l2_av1_m2m", false, kAll8_10};
    case makeFourcc('A', 'V', '1', 'F'):
        return {"av1", "v4l2_av1_stateless", true, kAll8_10};
    case makeFourcc('M', 'P', 'G', '2'):
        return {"mpeg2", "v4l2_mpeg2_m2m", false, k420_8};
    case makeFourcc('M', 'G', '2', 'S'):
        return {"mpeg2", "v4l2_mpeg2_stateless", true, k420_8};
    default:
        return {};
    }
}

uint32_t classifyV4l2CaptureFourcc(uint32_t fourcc) {
    // Strip big-endian flag bit if present (bit 31) for known BE tiled 10-bit formats check first
    constexpr uint32_t kBeFlag = 1u << 31;
    if (fourcc == (makeFourcc('A', 'X', '1', '2') | kBeFlag)
        || fourcc == (makeFourcc('N', 'T', '1', '2') | kBeFlag)) {
        return codecFormatCombinationBit(10, Chroma420);
    }

    switch (fourcc) {
    // 8-bit 4:2:0
    case makeFourcc('N', 'V', '1', '2'):
    case makeFourcc('N', 'M', '1', '2'):
    case makeFourcc('N', 'V', '2', '1'):
    case makeFourcc('N', 'M', '2', '1'):
    case makeFourcc('Y', 'U', '1', '2'):
    case makeFourcc('Y', 'M', '1', '2'):
    case makeFourcc('Y', 'V', '1', '2'):
    case makeFourcc('Y', 'M', '2', '1'):
    case makeFourcc('V', 'T', '1', '2'): // NV12_4L4
    case makeFourcc('H', 'M', '1', '2'): // NV12_16L16
    case makeFourcc('S', 'T', '1', '2'): // NV12_32L32
    case makeFourcc('A', 'T', '1', '2'): // NV12_8L128
    case makeFourcc('N', 'A', '1', '2'): // NV12M_8L128
    case makeFourcc('T', 'M', '1', '2'): // NV12MT
    case makeFourcc('V', 'M', '1', '2'): // NV12MT_16X16
    case makeFourcc('M', 'M', '2', '1'): // MediaTek 8-bit 4:2:0 tiled
        return codecFormatCombinationBit(8, Chroma420);

    // 10-bit 4:2:0
    case makeFourcc('P', '0', '1', '0'):
    case makeFourcc('T', '0', '1', '0'): // P010_4L4
    case makeFourcc('N', 'V', '1', '5'): // Rockchip/Hantro 10-bit 4:2:0
    case makeFourcc('T', '0', '1', '5'): // NV15_4L4
    case makeFourcc('M', 'T', '2', 'T'): // MediaTek 10-bit 4:2:0 tiled
    case makeFourcc('Q', '1', '0', 'C'): // Qualcomm UBWC 10-bit 4:2:0
        return codecFormatCombinationBit(10, Chroma420);

    // 8-bit 4:2:2
    case makeFourcc('N', 'V', '1', '6'):
    case makeFourcc('N', 'M', '1', '6'):
    case makeFourcc('4', '2', '2', 'P'):
    case makeFourcc('Y', 'M', '1', '6'):
    case makeFourcc('Y', 'U', 'Y', 'V'):
    case makeFourcc('U', 'Y', 'V', 'Y'):
        return codecFormatCombinationBit(8, Chroma422);

    // 10-bit 4:2:2
    case makeFourcc('P', '2', '1', '0'):
    case makeFourcc('N', 'V', '2', '0'):
    case makeFourcc('T', '0', '2', '0'):
        return codecFormatCombinationBit(10, Chroma422);

    // 8-bit 4:4:4
    case makeFourcc('N', 'V', '2', '4'):
    case makeFourcc('N', 'V', '4', '2'):
    case makeFourcc('Y', '4', '4', '4'):
    case makeFourcc('Y', 'M', '2', '4'):
        return codecFormatCombinationBit(8, Chroma444);

    // 10-bit 4:4:4
    case makeFourcc('P', '4', '1', '0'):
        return codecFormatCombinationBit(10, Chroma444);

    default:
        return 0u;
    }
}

GpuCapabilities probeSingleVulkanDevice(VkPhysicalDevice dev,
                                        PFN_vkVoidFunction fnQueryVideoCapsRaw,
                                        const QString &rhiBackend,
                                        const QString &renderPath,
                                        bool v4l2Available,
                                        const QVector<CodecProfileEntry> &v4l2Profiles,
                                        bool includeExternalCodecProbes = true) {
    uint32_t extCount = 0;
    vkEnumerateDeviceExtensionProperties(dev, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> exts(extCount);
    if (extCount > 0) {
        vkEnumerateDeviceExtensionProperties(dev, nullptr, &extCount, exts.data());
    }

    auto hasExt = [&](const char *name) -> bool {
        for (const auto &e : exts) {
            if (std::strcmp(e.extensionName, name) == 0) return true;
        }
        return false;
    };

    const bool hasDrmProps = hasExt(VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
    const bool hasExtMemFd = hasExt(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    const bool hasExtMemDmabuf = hasExt(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    const bool hasDrmMod = hasExt(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    const bool hasExtSemFd = hasExt(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
    const bool hasYcbcrExt = hasExt(VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME);
    const bool hasDp4aExt = hasExt(VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME);
    const bool hasPresentTiming = hasExt("VK_EXT_present_timing");
    const bool hasNvOf = hasExt("VK_NV_optical_flow");
    const bool hasVkVideoQueue = hasExt("VK_KHR_video_decode_queue");
    const bool hasVkH264 = hasExt("VK_KHR_video_decode_h264");
    const bool hasVkH265 = hasExt("VK_KHR_video_decode_h265");
    const bool hasVkAv1 = hasExt("VK_KHR_video_decode_av1");
    const bool hasVkVp9 = hasExt("VK_KHR_video_decode_vp9");

    VkPhysicalDeviceDrmPropertiesEXT drmProps{};
    drmProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;

    VkPhysicalDeviceIDProperties idProps{};
    idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    idProps.pNext = hasDrmProps ? static_cast<void *>(&drmProps) : nullptr;

    VkPhysicalDeviceDriverProperties driverProps{};
    driverProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    driverProps.pNext = &idProps;

    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &driverProps;
    vkGetPhysicalDeviceProperties2(dev, &props2);

    const auto &p = props2.properties;

    GpuCapabilities cand;
    cand.rhiBackend = rhiBackend;
    cand.renderPath = renderPath;
    cand.vulkanDevice = QString::fromUtf8(p.deviceName);
    cand.vulkanDeviceType = vkDeviceTypeToString(p.deviceType);
    cand.vendorId = p.vendorID;
    cand.deviceId = p.deviceID;
    cand.driverId = static_cast<uint32_t>(driverProps.driverID);
    cand.driverIdName = CapabilityProbe::driverIdToName(cand.driverId, p.vendorID,
                                                        QString::fromUtf8(driverProps.driverName),
                                                        cand.vulkanDevice);
    cand.driverVersion = QStringLiteral("%1 %2")
                             .arg(QString::fromUtf8(driverProps.driverName),
                                  QString::fromUtf8(driverProps.driverInfo))
                             .trimmed();
    cand.vulkanApiVersion = QStringLiteral("%1.%2.%3")
                                .arg(VK_API_VERSION_MAJOR(p.apiVersion))
                                .arg(VK_API_VERSION_MINOR(p.apiVersion))
                                .arg(VK_API_VERSION_PATCH(p.apiVersion));
    cand.deviceUuid = QByteArray(reinterpret_cast<const char *>(idProps.deviceUUID), VK_UUID_SIZE);
    cand.driverUuid = QByteArray(reinterpret_cast<const char *>(idProps.driverUUID), VK_UUID_SIZE);
    if (hasDrmProps && drmProps.hasRender) {
        cand.drmRenderMajor = drmProps.renderMajor;
        cand.drmRenderMinor = drmProps.renderMinor;
        cand.renderNode = CapabilityProbe::resolveDrmRenderNode(drmProps.renderMajor, drmProps.renderMinor);
    }

    cand.dmabufZeroCopy = hasExtMemFd && hasExtMemDmabuf && hasDrmMod;
    cand.externalSemaphoreFd = hasExtSemFd;
    cand.samplerYcbcrConversion = (p.apiVersion >= VK_API_VERSION_1_1) || hasYcbcrExt;
    cand.presentTiming = hasPresentTiming;
    cand.nvOpticalFlowSupported = hasNvOf;
    cand.isSoftwareRasterizer = (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
                                || (cand.driverIdName == QStringLiteral("lavapipe"));
    cand.v4l2DecodeAvailable = v4l2Available;
    cand.v4l2Profiles = v4l2Profiles;

    if (p.apiVersion >= VK_API_VERSION_1_3 || hasDp4aExt) {
        VkPhysicalDeviceFeatures2 feats2{};
        feats2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        VkPhysicalDeviceShaderIntegerDotProductFeatures dp4aFeats{};
        dp4aFeats.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES;
        feats2.pNext = &dp4aFeats;
        vkGetPhysicalDeviceFeatures2(dev, &feats2);
        cand.dp4aSupported = (dp4aFeats.shaderIntegerDotProduct == VK_TRUE);
    }

    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(dev, &memProps);
    uint64_t localBytes = 0;
    for (uint32_t i = 0; i < memProps.memoryHeapCount; ++i) {
        if (memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
            localBytes += memProps.memoryHeaps[i].size;
        }
    }
    cand.vramTotalMB = static_cast<double>(localBytes) / (1024.0 * 1024.0);

    // True per-codec, per-bit-depth, per-chroma, per-extent Vulkan Video probing
    // (Vulkan 1.3 header-safe via #ifdef guards!)
#ifdef VK_KHR_video_decode_queue
    auto fnQueryVideoCaps = reinterpret_cast<PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR>(fnQueryVideoCapsRaw);
    if (hasVkVideoQueue && fnQueryVideoCaps) {
#ifdef VK_KHR_video_decode_h264
        if (hasVkH264) {
            auto probeH264 = [&](int profileIdcRaw,
                                 const char *label,
                                 int bitDepth,
                                 uint32_t chromaBit) -> bool {
                VkVideoDecodeH264ProfileInfoKHR h264Prof{};
                h264Prof.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR;
                h264Prof.stdProfileIdc = static_cast<StdVideoH264ProfileIdc>(profileIdcRaw);
                h264Prof.pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR;

                VkVideoProfileInfoKHR prof{};
                prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
                prof.pNext = &h264Prof;
                prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
                prof.chromaSubsampling = toVkChromaBit(chromaBit);
                prof.lumaBitDepth = toVkDepthBit(bitDepth);
                prof.chromaBitDepth = toVkDepthBit(bitDepth);

                VkVideoDecodeH264CapabilitiesKHR h264Caps{};
                h264Caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR;
                CodecExtentBounds bounds;
                if (!queryVkVideoProfile(fnQueryVideoCaps, dev, prof, &h264Caps, &bounds)) {
                    return false;
                }
                cand.vulkanVideo.h264Detail.recordProfile(
                    QStringLiteral("h264"), QString::fromLatin1(label), bitDepth, chromaBit, bounds);
                return true;
            };

            // Standard ITU-T H.264 profile_idc values: 100=High, 77=Main, 110=High10, 122=High422, 244=High444Predictive
            bool h264Base = probeH264(100, "vk_h264_high_420_8", 8, Chroma420);
            if (!h264Base) {
                h264Base = probeH264(77, "vk_h264_main_420_8", 8, Chroma420);
            }
            cand.vulkanVideo.h264 = h264Base;
            probeH264(110, "vk_h264_high10_420_10", 10, Chroma420);
            probeH264(122, "vk_h264_high422_422_8", 8, Chroma422);
            probeH264(122, "vk_h264_high422_422_10", 10, Chroma422);
            probeH264(244, "vk_h264_high444_444_8", 8, Chroma444);
            probeH264(244, "vk_h264_high444_444_10", 10, Chroma444);
        }
#else
        Q_UNUSED(hasVkH264);
#endif
#ifdef VK_KHR_video_decode_h265
        if (hasVkH265) {
            auto probeHevc = [&](int profileIdcRaw,
                                 const char *label,
                                 int bitDepth,
                                 uint32_t chromaBit) -> bool {
                VkVideoDecodeH265ProfileInfoKHR h265Prof{};
                h265Prof.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR;
                h265Prof.stdProfileIdc = static_cast<StdVideoH265ProfileIdc>(profileIdcRaw);

                VkVideoProfileInfoKHR prof{};
                prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
                prof.pNext = &h265Prof;
                prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
                prof.chromaSubsampling = toVkChromaBit(chromaBit);
                prof.lumaBitDepth = toVkDepthBit(bitDepth);
                prof.chromaBitDepth = toVkDepthBit(bitDepth);

                VkVideoDecodeH265CapabilitiesKHR h265Caps{};
                h265Caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR;
                CodecExtentBounds bounds;
                if (!queryVkVideoProfile(fnQueryVideoCaps, dev, prof, &h265Caps, &bounds)) {
                    return false;
                }
                cand.vulkanVideo.hevcDetail.recordProfile(
                    QStringLiteral("hevc"), QString::fromLatin1(label), bitDepth, chromaBit, bounds);
                return true;
            };

            // H.265 profile_idc: 1=Main, 2=Main10, 4=FormatRangeExtensions (4:2:2 / 4:4:4 / 12-bit)
            cand.vulkanVideo.hevc8 = probeHevc(1, "vk_hevc_main_420_8", 8, Chroma420);
            cand.vulkanVideo.hevc10 = probeHevc(2, "vk_hevc_main10_420_10", 10, Chroma420);
            probeHevc(4, "vk_hevc_rext_420_12", 12, Chroma420);
            probeHevc(4, "vk_hevc_rext_422_8", 8, Chroma422);
            probeHevc(4, "vk_hevc_rext_422_10", 10, Chroma422);
            probeHevc(4, "vk_hevc_rext_422_12", 12, Chroma422);
            probeHevc(4, "vk_hevc_rext_444_8", 8, Chroma444);
            probeHevc(4, "vk_hevc_rext_444_10", 10, Chroma444);
            probeHevc(4, "vk_hevc_rext_444_12", 12, Chroma444);
        }
#else
        Q_UNUSED(hasVkH265);
#endif
#ifdef VK_KHR_video_decode_av1
        if (hasVkAv1) {
            auto probeAv1 = [&](int stdProfileRaw,
                                const char *label,
                                int bitDepth,
                                uint32_t chromaBit) -> bool {
                VkVideoDecodeAV1ProfileInfoKHR av1Prof{};
                av1Prof.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR;
                av1Prof.stdProfile = static_cast<StdVideoAV1Profile>(stdProfileRaw);
                av1Prof.filmGrainSupport = VK_FALSE;

                VkVideoProfileInfoKHR prof{};
                prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
                prof.pNext = &av1Prof;
                prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
                prof.chromaSubsampling = toVkChromaBit(chromaBit);
                prof.lumaBitDepth = toVkDepthBit(bitDepth);
                prof.chromaBitDepth = toVkDepthBit(bitDepth);

                VkVideoDecodeAV1CapabilitiesKHR av1Caps{};
                av1Caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR;
                CodecExtentBounds bounds;
                if (!queryVkVideoProfile(fnQueryVideoCaps, dev, prof, &av1Caps, &bounds)) {
                    return false;
                }
                cand.vulkanVideo.av1Detail.recordProfile(
                    QStringLiteral("av1"), QString::fromLatin1(label), bitDepth, chromaBit, bounds);
                return true;
            };

            // AV1 stdProfile: 0=Main (4:2:0 8/10), 1=High (4:4:4 8/10), 2=Professional (4:2:0/4:2:2/4:4:4 8/10/12)
            cand.vulkanVideo.av1_8 = probeAv1(0, "vk_av1_main_420_8", 8, Chroma420);
            cand.vulkanVideo.av1_10 = probeAv1(0, "vk_av1_main_420_10", 10, Chroma420);
            probeAv1(1, "vk_av1_high_444_8", 8, Chroma444);
            probeAv1(1, "vk_av1_high_444_10", 10, Chroma444);
            probeAv1(2, "vk_av1_pro_420_12", 12, Chroma420);
            probeAv1(2, "vk_av1_pro_422_8", 8, Chroma422);
            probeAv1(2, "vk_av1_pro_422_10", 10, Chroma422);
            probeAv1(2, "vk_av1_pro_422_12", 12, Chroma422);
            probeAv1(2, "vk_av1_pro_444_12", 12, Chroma444);
        }
#else
        Q_UNUSED(hasVkAv1);
#endif
#ifdef VK_KHR_video_decode_vp9
        if (hasVkVp9) {
            auto probeVp9 = [&](int vp9ProfileRaw,
                                const char *label,
                                int bitDepth,
                                uint32_t chromaBit) -> bool {
                VkVideoDecodeVP9ProfileInfoKHR vp9Prof{};
                vp9Prof.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR;
                vp9Prof.stdProfile = static_cast<StdVideoVP9Profile>(vp9ProfileRaw);

                VkVideoProfileInfoKHR prof{};
                prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
                prof.pNext = &vp9Prof;
                prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
                prof.chromaSubsampling = toVkChromaBit(chromaBit);
                prof.lumaBitDepth = toVkDepthBit(bitDepth);
                prof.chromaBitDepth = toVkDepthBit(bitDepth);

                VkVideoDecodeVP9CapabilitiesKHR vp9Caps{};
                vp9Caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR;
                CodecExtentBounds bounds;
                if (!queryVkVideoProfile(fnQueryVideoCaps, dev, prof, &vp9Caps, &bounds)) {
                    return false;
                }
                cand.vulkanVideo.vp9Detail.recordProfile(
                    QStringLiteral("vp9"), QString::fromLatin1(label), bitDepth, chromaBit, bounds);
                return true;
            };

            cand.vulkanVideo.vp9_8 = probeVp9(0, "vk_vp9_p0_420_8", 8, Chroma420);
            probeVp9(1, "vk_vp9_p1_422_8", 8, Chroma422);
            probeVp9(1, "vk_vp9_p1_444_8", 8, Chroma444);
            cand.vulkanVideo.vp9_10 = probeVp9(2, "vk_vp9_p2_420_10", 10, Chroma420);
            probeVp9(2, "vk_vp9_p2_420_12", 12, Chroma420);
            probeVp9(3, "vk_vp9_p3_422_10", 10, Chroma422);
            probeVp9(3, "vk_vp9_p3_422_12", 12, Chroma422);
            probeVp9(3, "vk_vp9_p3_444_10", 10, Chroma444);
            probeVp9(3, "vk_vp9_p3_444_12", 12, Chroma444);
        }
#else
        Q_UNUSED(hasVkVp9);
#endif
    }
#else
    Q_UNUSED(fnQueryVideoCapsRaw);
    Q_UNUSED(hasVkVideoQueue);
    Q_UNUSED(hasVkH264);
    Q_UNUSED(hasVkH265);
    Q_UNUSED(hasVkAv1);
    Q_UNUSED(hasVkVp9);
#endif

    // Probe VA-API / NVDEC strictly for this physical GPU without spawning subprocesses!
    if (includeExternalCodecProbes && !cand.isSoftwareRasterizer) {
        if (cand.vendorId == 0x10DEu && cand.driverIdName != QLatin1String("nvk")) {
            cand.nvdecAvailable = CapabilityProbe::probeNvdecCaps(cand.deviceUuid, &cand.nvdecProfiles);
        }
        // Only run VA-API probe on non-NVIDIA DRM render nodes (NVIDIA has no official native VA-API)
        if (cand.vendorId != 0x10DEu && !cand.renderNode.isEmpty()) {
            cand.vaapiAvailable = CapabilityProbe::probeVaapiProfiles(
                cand.renderNode,
                &cand.vaapiDriver,
                &cand.vaapiProfiles,
                &cand.vaapiProfileDetails);
        }
    }

    return cand;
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

bool CapabilityProbe::isNonZeroUuid(const QByteArray &uuid) {
    if (uuid.size() != 16) return false;
    return std::any_of(uuid.cbegin(), uuid.cend(), [](char byte) { return byte != 0; });
}

PortalCapabilities CapabilityProbe::probePortalsFast(int timeoutMs) {
    PortalCapabilities caps;
    QDBusConnection sessionBus = QDBusConnection::sessionBus();
    if (sessionBus.isConnected()) {
        caps.sessionDbusAvailable = true;
        QDBusMessage hasOwner = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("/org/freedesktop/DBus"),
            QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("NameHasOwner"));
        hasOwner << QStringLiteral("org.freedesktop.portal.Desktop");
        const QDBusMessage ownerReply = sessionBus.call(hasOwner, QDBus::Block, timeoutMs);
        if (ownerReply.type() == QDBusMessage::ReplyMessage && !ownerReply.arguments().isEmpty()
            && ownerReply.arguments().first().toBool()) {
            caps.desktopPortalAvailable = true;
            caps.inhibitVersion = queryPortalInterfaceVersion(sessionBus, QStringLiteral("org.freedesktop.portal.Inhibit"), timeoutMs);
            caps.openUriVersion = queryPortalInterfaceVersion(sessionBus, QStringLiteral("org.freedesktop.portal.OpenURI"), timeoutMs);
            caps.fileChooserVersion = queryPortalInterfaceVersion(sessionBus, QStringLiteral("org.freedesktop.portal.FileChooser"), timeoutMs);
            caps.backgroundVersion = queryPortalInterfaceVersion(sessionBus, QStringLiteral("org.freedesktop.portal.Background"), timeoutMs);
            caps.globalShortcutsVersion = queryPortalInterfaceVersion(sessionBus, QStringLiteral("org.freedesktop.portal.GlobalShortcuts"), timeoutMs);
            caps.secretVersion = queryPortalInterfaceVersion(sessionBus, QStringLiteral("org.freedesktop.portal.Secret"), timeoutMs);
        }
    }

    QDBusConnection sysBus = QDBusConnection::systemBus();
    if (sysBus.isConnected()) {
        QDBusMessage hasColord = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("/org/freedesktop/DBus"),
            QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("NameHasOwner"));
        hasColord << QStringLiteral("org.freedesktop.ColorManager");
        const QDBusMessage colordReply = sysBus.call(hasColord, QDBus::Block, timeoutMs);
        if (colordReply.type() == QDBusMessage::ReplyMessage && !colordReply.arguments().isEmpty()) {
            caps.colordAvailable = colordReply.arguments().first().toBool();
        }
    }
    return caps;
}

EnvironmentCapabilities CapabilityProbe::probeEnvironment(const QString &qpaPlatformOverride,
                                                          bool probeDbusPortals) {
    EnvironmentCapabilities env;
    env.distro = readOsReleaseDistro();
    env.kernel = QSysInfo::kernelVersion();
    env.sandboxKind = detectSandboxKind();
    env.desktop = qEnvironmentVariable("XDG_CURRENT_DESKTOP").trimmed();

    if (!qpaPlatformOverride.isEmpty()) {
        env.qpaPlatform = qpaPlatformOverride.trimmed();
    } else if (qobject_cast<QGuiApplication *>(QCoreApplication::instance()) != nullptr) {
        env.qpaPlatform = QGuiApplication::platformName();
    } else {
        env.qpaPlatform = qEnvironmentVariable("QT_QPA_PLATFORM").trimmed();
        if (env.qpaPlatform.isEmpty()) {
            if (!qEnvironmentVariable("WAYLAND_DISPLAY").isEmpty()) {
                env.qpaPlatform = QStringLiteral("wayland");
            } else if (!qEnvironmentVariable("DISPLAY").isEmpty()) {
                env.qpaPlatform = QStringLiteral("xcb");
            } else {
                env.qpaPlatform = QStringLiteral("offscreen");
            }
        }
    }
    env.displayServer = classifyDisplayServer(env.qpaPlatform);

    env.hasDevSnd = checkReadableNodes(QStringLiteral("/dev/snd"), {QStringLiteral("controlC*"), QStringLiteral("pcmC*")});
    env.hasDevDri = checkReadableNodes(QStringLiteral("/dev/dri"), {QStringLiteral("renderD*"), QStringLiteral("card*")});

    const QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR").trimmed();
    QString pwRemote = qEnvironmentVariable("PIPEWIRE_REMOTE").trimmed();
    if (pwRemote.isEmpty()) pwRemote = QStringLiteral("pipewire-0");
    if (!runtimeDir.isEmpty()) {
        env.hasPipeWireSocket = QFileInfo::exists(runtimeDir + QLatin1Char('/') + pwRemote);
    }

    if (probeDbusPortals) {
        env.portals = probePortalsFast(150);
    }
    return env;
}

QString CapabilityProbe::resolveDrmRenderNode(int64_t majorNum, int64_t minorNum) {
#ifdef Q_OS_UNIX
    if (majorNum < 0 || minorNum < 0) return {};
    QDir driDir(QStringLiteral("/dev/dri"));
    if (!driDir.exists()) return {};
    const QStringList entries = driDir.entryList({QStringLiteral("renderD*"), QStringLiteral("card*")},
                                                 QDir::System | QDir::Files | QDir::NoDotAndDotDot);
    for (const QString &name : entries) {
        const QString fullPath = driDir.filePath(name);
        struct stat st{};
        if (::stat(fullPath.toLocal8Bit().constData(), &st) == 0) {
            if (static_cast<int64_t>(major(st.st_rdev)) == majorNum
                && static_cast<int64_t>(minor(st.st_rdev)) == minorNum) {
                return fullPath;
            }
        }
    }
#else
    Q_UNUSED(majorNum);
    Q_UNUSED(minorNum);
#endif
    return {};
}

QString CapabilityProbe::driverIdToName(uint32_t vkDriverId,
                                        uint32_t vendorId,
                                        const QString &driverName,
                                        const QString &deviceName) {
    switch (vkDriverId) {
    case VK_DRIVER_ID_MESA_RADV: return QStringLiteral("radv");
    case VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA: return QStringLiteral("anv");
    case VK_DRIVER_ID_NVIDIA_PROPRIETARY: return QStringLiteral("nvidia_proprietary");
    case VK_DRIVER_ID_MESA_LLVMPIPE: return QStringLiteral("lavapipe");
    case VK_DRIVER_ID_MESA_TURNIP: return QStringLiteral("turnip");
    case VK_DRIVER_ID_MESA_V3DV: return QStringLiteral("v3dv");
    case VK_DRIVER_ID_MESA_PANVK: return QStringLiteral("panvk");
#ifdef VK_DRIVER_ID_MESA_NVK
    case VK_DRIVER_ID_MESA_NVK: return QStringLiteral("nvk");
#endif
#ifdef VK_DRIVER_ID_MESA_HONEYKRISP
    case VK_DRIVER_ID_MESA_HONEYKRISP: return QStringLiteral("honeykrisp");
#endif
#ifdef VK_DRIVER_ID_MESA_HASVK
    case VK_DRIVER_ID_MESA_HASVK: return QStringLiteral("hasvk");
#endif
    case VK_DRIVER_ID_AMD_OPEN_SOURCE: return QStringLiteral("amdvlk");
    case VK_DRIVER_ID_AMD_PROPRIETARY: return QStringLiteral("amdgpu_pro");
    default: break;
    }

    const QString low = (driverName + QLatin1Char(' ') + deviceName).toLower();
    if (low.contains(QStringLiteral("llvmpipe")) || low.contains(QStringLiteral("lavapipe"))) {
        return QStringLiteral("lavapipe");
    }
    if (low.contains(QStringLiteral("nvk"))) return QStringLiteral("nvk");
    if (low.contains(QStringLiteral("radv"))) return QStringLiteral("radv");
    if (low.contains(QStringLiteral("anv")) || low.contains(QStringLiteral("intel"))) return QStringLiteral("anv");
    if (vendorId == 0x10DEu) return QStringLiteral("nvidia_proprietary");
    if (vendorId == 0x1002u || vendorId == 0x1022u) return QStringLiteral("radv");
    if (vendorId == 0x8086u) return QStringLiteral("anv");
    return QStringLiteral("unknown");
}

bool CapabilityProbe::probeVaapiProfiles(const QString &renderNodePath,
                                         QString *driverOut,
                                         QStringList *profilesOut,
                                         QVector<CodecProfileEntry> *detailedProfilesOut) {
    if (driverOut) driverOut->clear();
    if (profilesOut) profilesOut->clear();
    if (detailedProfilesOut) detailedProfilesOut->clear();
#ifdef Q_OS_UNIX
    QString node = renderNodePath;
    if (node.isEmpty()) {
        QDir driDir(QStringLiteral("/dev/dri"));
        const QStringList nodes = driDir.entryList({QStringLiteral("renderD*")},
                                                   QDir::System | QDir::Files | QDir::NoDotAndDotDot,
                                                   QDir::Name);
        if (!nodes.isEmpty()) {
            node = driDir.filePath(nodes.first());
        }
    }
    if (node.isEmpty()) return false;

    ScopedFd drmFd(::open(node.toLocal8Bit().constData(), O_RDWR | O_CLOEXEC));
    if (!drmFd.valid()) {
        drmFd.reset(::open(node.toLocal8Bit().constData(), O_RDONLY | O_CLOEXEC));
    }
    if (!drmFd.valid()) return false;

    ScopedDlHandle libva(::dlopen("libva.so.2", RTLD_LAZY | RTLD_LOCAL));
    ScopedDlHandle libvaDrm(::dlopen("libva-drm.so.2", RTLD_LAZY | RTLD_LOCAL));
    if (!libva || !libvaDrm) return false;

    using VaDisplay = void *;
    using VaStatus = int32_t;
    using VaProfile = int32_t;
    using VaEntrypoint = int32_t;
    using VaConfigId = uint32_t;
    using VaMsgCb = void (*)(void *, const char *);
    using FnGetDisplayDrm = VaDisplay (*)(int);
    using FnSetCb = VaMsgCb (*)(VaDisplay, VaMsgCb, void *);
    using FnSetDriverName = VaStatus (*)(VaDisplay, char *);
    using FnInitialize = VaStatus (*)(VaDisplay, int *, int *);
    using FnTerminate = VaStatus (*)(VaDisplay);
    using FnQueryVendor = const char *(*)(VaDisplay);
    using FnMaxNum = int (*)(VaDisplay);
    using FnQueryProfiles = VaStatus (*)(VaDisplay, VaProfile *, int *);
    using FnQueryEntrypoints = VaStatus (*)(VaDisplay, VaProfile, VaEntrypoint *, int *);
    using FnGetConfigAttribs = VaStatus (*)(VaDisplay, VaProfile, VaEntrypoint, VaConfigAttribAbi *, int);
    using FnCreateConfig = VaStatus (*)(VaDisplay, VaProfile, VaEntrypoint, VaConfigAttribAbi *, int, VaConfigId *);
    using FnDestroyConfig = VaStatus (*)(VaDisplay, VaConfigId);
    using FnQuerySurfAttribs = VaStatus (*)(VaDisplay, VaConfigId, VaSurfaceAttribAbi *, unsigned int *);

    auto fnGetDpy = reinterpret_cast<FnGetDisplayDrm>(::dlsym(libvaDrm.get(), "vaGetDisplayDRM"));
    auto fnSetErr = reinterpret_cast<FnSetCb>(::dlsym(libva.get(), "vaSetErrorCallback"));
    auto fnSetInfo = reinterpret_cast<FnSetCb>(::dlsym(libva.get(), "vaSetInfoCallback"));
    auto fnSetDriver = reinterpret_cast<FnSetDriverName>(::dlsym(libva.get(), "vaSetDriverName"));
    auto fnInit = reinterpret_cast<FnInitialize>(::dlsym(libva.get(), "vaInitialize"));
    auto fnTerm = reinterpret_cast<FnTerminate>(::dlsym(libva.get(), "vaTerminate"));
    auto fnVendor = reinterpret_cast<FnQueryVendor>(::dlsym(libva.get(), "vaQueryVendorString"));
    auto fnMaxProf = reinterpret_cast<FnMaxNum>(::dlsym(libva.get(), "vaMaxNumProfiles"));
    auto fnMaxEp = reinterpret_cast<FnMaxNum>(::dlsym(libva.get(), "vaMaxNumEntrypoints"));
    auto fnQueryProf = reinterpret_cast<FnQueryProfiles>(::dlsym(libva.get(), "vaQueryConfigProfiles"));
    auto fnQueryEp = reinterpret_cast<FnQueryEntrypoints>(::dlsym(libva.get(), "vaQueryConfigEntrypoints"));
    auto fnGetCfgAttribs = reinterpret_cast<FnGetConfigAttribs>(::dlsym(libva.get(), "vaGetConfigAttributes"));
    auto fnCreateCfg = reinterpret_cast<FnCreateConfig>(::dlsym(libva.get(), "vaCreateConfig"));
    auto fnDestroyCfg = reinterpret_cast<FnDestroyConfig>(::dlsym(libva.get(), "vaDestroyConfig"));
    auto fnQuerySurfAttribs = reinterpret_cast<FnQuerySurfAttribs>(::dlsym(libva.get(), "vaQuerySurfaceAttributes"));

    if (!fnGetDpy || !fnInit || !fnTerm || !fnMaxProf || !fnMaxEp || !fnQueryProf || !fnQueryEp) {
        return false;
    }

    // Hybrid GPU guard: if LIBVA_DRIVER_NAME in the user's environment points to a different GPU
    // (e.g. LIBVA_DRIVER_NAME=nvidia on an Intel+NVIDIA laptop), thread-safely override the per-display
    // VA driver name via vaSetDriverName() so this render node probes its OWN hardware driver!
    const QString kernelDrv = drmKernelDriverName(node);
    const QString envVaDrv = qEnvironmentVariable("LIBVA_DRIVER_NAME").trimmed().toLower();
    QStringList driverCandidates = fnSetDriver ? conflictingVaDriverOverrides(kernelDrv, envVaDrv) : QStringList{};
    if (driverCandidates.isEmpty()) {
        driverCandidates.append(QString()); // Default libva DRM auto-selection
    }

    VaDisplay dpy = nullptr;
    bool initialized = false;
    for (const QString &overrideDrv : driverCandidates) {
        VaDisplay candDpy = fnGetDpy(drmFd.get());
        if (!candDpy) continue;
        // Silence libva info/error callbacks BEFORE vaInitialize so stdout/stderr JSON stays clean!
        if (fnSetErr) fnSetErr(candDpy, silentVaLogCallback, nullptr);
        if (fnSetInfo) fnSetInfo(candDpy, silentVaLogCallback, nullptr);
        if (!overrideDrv.isEmpty() && fnSetDriver) {
            QByteArray drvBytes = overrideDrv.toLatin1();
            fnSetDriver(candDpy, drvBytes.data());
        }
        int major = 0, minor = 0;
        if (fnInit(candDpy, &major, &minor) == kVaStatusSuccess) {
            dpy = candDpy;
            initialized = true;
            break;
        }
        fnTerm(candDpy);
    }
    if (!initialized || !dpy) {
        return false;
    }
    auto termGuard = makeScopeExit([&]() { fnTerm(dpy); });

    QString vendorStr;
    if (fnVendor) {
        const char *v = fnVendor(dpy);
        if (v) vendorStr = QString::fromUtf8(v);
    }
    // Never attribute NVIDIA's community VA-API NVDEC bridge to an Intel/AMD DRM render node
    if ((kernelDrv == QLatin1String("i915") || kernelDrv == QLatin1String("xe")
         || kernelDrv == QLatin1String("amdgpu") || kernelDrv == QLatin1String("radeon"))
        && (vendorStr.contains(QStringLiteral("NVDEC"), Qt::CaseInsensitive)
            || vendorStr.contains(QStringLiteral("nvidia"), Qt::CaseInsensitive))) {
        return false;
    }
    if (driverOut) {
        *driverOut = vendorStr;
    }

    const int maxP = std::clamp(fnMaxProf(dpy), 0, 256);
    const int maxE = std::clamp(fnMaxEp(dpy), 0, 64);
    if ((profilesOut || detailedProfilesOut) && maxP > 0 && maxE > 0) {
        std::vector<VaProfile> profs(static_cast<size_t>(maxP));
        int numP = 0;
        if (fnQueryProf(dpy, profs.data(), &numP) == kVaStatusSuccess && numP > 0) {
            const int boundedP = std::min(numP, maxP);
            std::vector<VaEntrypoint> eps(static_cast<size_t>(maxE));
            for (int i = 0; i < boundedP; ++i) {
                const VaProfile vaProf = profs[static_cast<size_t>(i)];
                const VaProfileMeta meta = vaProfileMeta(vaProf);
                if (!meta.name || !meta.codec) continue;

                int numE = 0;
                if (fnQueryEp(dpy, vaProf, eps.data(), &numE) != kVaStatusSuccess || numE <= 0) {
                    continue;
                }
                const int boundedE = std::min(numE, maxE);
                bool hasVld = false;
                for (int e = 0; e < boundedE; ++e) {
                    if (eps[static_cast<size_t>(e)] == kVaEntrypointVld) {
                        hasVld = true;
                        break;
                    }
                }
                if (!hasVld) continue;

                const QString pName = QString::fromLatin1(meta.name);

                // 1. Query VAConfigAttribRTFormat -> exact (chroma, bitDepth) RT format support
                //    BEFORE advertising this profile in either profilesOut or detailedProfilesOut!
                uint32_t exactFormats = 0u;
                bool queriedRtFormat = false;
                if (fnGetCfgAttribs) {
                    VaConfigAttribAbi rtAttrib{kVaConfigAttribRtFormat, 0u};
                    if (fnGetCfgAttribs(dpy, vaProf, kVaEntrypointVld, &rtAttrib, 1) == kVaStatusSuccess
                        && rtAttrib.value != kVaAttribNotSupported && rtAttrib.value != 0u) {
                        queriedRtFormat = true;
                        const uint32_t rawRt = vaRtFormatMaskToExactFormats(rtAttrib.value);
                        // Intersect with spec ceiling so a driver cannot over-claim unprobed depth/chroma
                        exactFormats = rawRt & meta.specCeilingMask;
                    }
                }
                if (!queriedRtFormat) {
                    exactFormats = meta.fallbackMask;
                }
                if (exactFormats == 0u) {
                    // Driver exposed profile VLD entrypoint but zero compatible YUV RT formats
                    continue;
                }

                if (profilesOut && !profilesOut->contains(pName)) {
                    profilesOut->append(pName);
                }

                if (!detailedProfilesOut) continue;

                CodecProfileEntry entry;
                entry.codec = QString::fromLatin1(meta.codec);
                entry.profileName = pName;
                entry.deviceNode = node;
                entry.exactFormatMask = exactFormats;
                masksFromExactFormats(exactFormats, entry.bitDepthMask, entry.chromaMask);

                // 2. Query VASurfaceAttribMin/MaxWidth & Min/MaxHeight via vaQuerySurfaceAttributes
                if (fnCreateCfg && fnDestroyCfg && fnQuerySurfAttribs) {
                    VaConfigId cfgId = 0u;
                    if (fnCreateCfg(dpy, vaProf, kVaEntrypointVld, nullptr, 0, &cfgId) == kVaStatusSuccess) {
                        auto cfgGuard = makeScopeExit([&]() { fnDestroyCfg(dpy, cfgId); });
                        unsigned int numSurfAttribs = 0u;
                        const VaStatus countSt = fnQuerySurfAttribs(dpy, cfgId, nullptr, &numSurfAttribs);
                        if ((countSt == kVaStatusSuccess || countSt == kVaStatusErrorMaxNumExceeded)
                            && numSurfAttribs > 0u) {
                            unsigned int allocCount = std::min<unsigned int>(numSurfAttribs, 512u);
                            std::vector<VaSurfaceAttribAbi> surfAttribs(allocCount);
                            if (fnQuerySurfAttribs(dpy, cfgId, surfAttribs.data(), &allocCount) == kVaStatusSuccess) {
                                const unsigned int validCount = std::min<unsigned int>(
                                    allocCount, static_cast<unsigned int>(surfAttribs.size()));
                                for (unsigned int a = 0; a < validCount; ++a) {
                                    const auto &sa = surfAttribs[a];
                                    if (sa.value.type != kVaGenericValueTypeInteger || sa.value.value.i <= 0) {
                                        continue;
                                    }
                                    const uint32_t v = static_cast<uint32_t>(sa.value.value.i);
                                    if (sa.type == kVaSurfaceAttribMinWidth) entry.extent.minCodedWidth = v;
                                    else if (sa.type == kVaSurfaceAttribMaxWidth) entry.extent.maxCodedWidth = v;
                                    else if (sa.type == kVaSurfaceAttribMinHeight) entry.extent.minCodedHeight = v;
                                    else if (sa.type == kVaSurfaceAttribMaxHeight) entry.extent.maxCodedHeight = v;
                                }
                            }
                        }
                    }
                }

                detailedProfilesOut->append(entry);
            }
        }
    }

    return true;
#else
    Q_UNUSED(renderNodePath);
    return false;
#endif
}

bool CapabilityProbe::probeNvdecCaps(const QByteArray &preferredDeviceUuid,
                                     QVector<CodecProfileEntry> *profilesOut) {
    if (profilesOut) profilesOut->clear();
#ifdef Q_OS_UNIX
    // Load libcuda first so ScopeExit / reverse destruction closes libnvcuvid before libcuda.
    ScopedDlHandle libcuda(::dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL));
    ScopedDlHandle libnvcuvid(::dlopen("libnvcuvid.so.1", RTLD_LAZY | RTLD_LOCAL));
    if (!libnvcuvid) return false;

    auto fnCreateDecoder = ::dlsym(libnvcuvid.get(), "cuvidCreateDecoder");
    if (!fnCreateDecoder) return false;

    using CuResult = int32_t;
    using CuDevice = int32_t;
    using CuContext = void *;
    using FnCuvidGetDecoderCaps = CuResult (*)(NvCuvidDecodeCapsAbi *);
    using FnCuInit = CuResult (*)(unsigned int);
    using FnCuDevCount = CuResult (*)(int *);
    using FnCuDevGet = CuResult (*)(CuDevice *, int);
    using FnCuDevUuid = CuResult (*)(CuUuidAbi *, CuDevice);
    using FnCuPrimaryRetain = CuResult (*)(CuContext *, CuDevice);
    using FnCuPrimaryRelease = CuResult (*)(CuDevice);
    using FnCuCtxPush = CuResult (*)(CuContext);
    using FnCuCtxPop = CuResult (*)(CuContext *);

    auto fnGetCaps = reinterpret_cast<FnCuvidGetDecoderCaps>(
        ::dlsym(libnvcuvid.get(), "cuvidGetDecoderCaps"));
    if (!fnGetCaps || !libcuda) {
        return false;
    }

    auto fnCuInit = reinterpret_cast<FnCuInit>(::dlsym(libcuda.get(), "cuInit"));
    auto fnCuDevCount = reinterpret_cast<FnCuDevCount>(::dlsym(libcuda.get(), "cuDeviceGetCount"));
    auto fnCuDevGet = reinterpret_cast<FnCuDevGet>(::dlsym(libcuda.get(), "cuDeviceGet"));
    auto fnCuDevUuid = reinterpret_cast<FnCuDevUuid>(::dlsym(libcuda.get(), "cuDeviceGetUuid_v2"));
    if (!fnCuDevUuid) {
        fnCuDevUuid = reinterpret_cast<FnCuDevUuid>(::dlsym(libcuda.get(), "cuDeviceGetUuid"));
    }
    auto fnPrimaryRetain = reinterpret_cast<FnCuPrimaryRetain>(
        ::dlsym(libcuda.get(), "cuDevicePrimaryCtxRetain"));
    auto fnPrimaryRelease = reinterpret_cast<FnCuPrimaryRelease>(
        ::dlsym(libcuda.get(), "cuDevicePrimaryCtxRelease_v2"));
    if (!fnPrimaryRelease) {
        fnPrimaryRelease = reinterpret_cast<FnCuPrimaryRelease>(
            ::dlsym(libcuda.get(), "cuDevicePrimaryCtxRelease"));
    }
    auto fnCtxPush = reinterpret_cast<FnCuCtxPush>(::dlsym(libcuda.get(), "cuCtxPushCurrent_v2"));
    if (!fnCtxPush) {
        fnCtxPush = reinterpret_cast<FnCuCtxPush>(::dlsym(libcuda.get(), "cuCtxPushCurrent"));
    }
    auto fnCtxPop = reinterpret_cast<FnCuCtxPop>(::dlsym(libcuda.get(), "cuCtxPopCurrent_v2"));
    if (!fnCtxPop) {
        fnCtxPop = reinterpret_cast<FnCuCtxPop>(::dlsym(libcuda.get(), "cuCtxPopCurrent"));
    }

    if (!fnCuInit || !fnCuDevCount || !fnCuDevGet || !fnPrimaryRetain || !fnPrimaryRelease
        || !fnCtxPush || !fnCtxPop) {
        return false;
    }

    if (fnCuInit(0u) != 0) {
        return false;
    }

    int devCount = 0;
    if (fnCuDevCount(&devCount) != 0 || devCount <= 0) {
        return false;
    }

    // Authoritative GPU identity matching (968e90d):
    // - An explicit non-empty invalid or all-zero UUID MUST be rejected (never silently probe device 0).
    // - On a multi-NVIDIA host (devCount > 1), populating detailed profiles without an authoritative
    //   UUID is rejected so GPU 0's caps are never attributed to an unidentified GPU.
    // - An empty UUID is permitted only for single-GPU hosts or capability-less probeNvdecRuntime().
    if (!preferredDeviceUuid.isEmpty() && !isNonZeroUuid(preferredDeviceUuid)) {
        return false;
    }
    const bool requireUuidMatch = isNonZeroUuid(preferredDeviceUuid);
    if (!requireUuidMatch && profilesOut != nullptr && devCount > 1) {
        return false;
    }

    CuDevice targetDev = -1;
    if (requireUuidMatch) {
        if (!fnCuDevUuid) return false;
        for (int i = 0; i < devCount; ++i) {
            CuDevice dev = 0;
            CuUuidAbi uuid{};
            if (fnCuDevGet(&dev, i) == 0 && fnCuDevUuid(&uuid, dev) == 0
                && std::memcmp(uuid.bytes, preferredDeviceUuid.constData(), 16) == 0) {
                targetDev = dev;
                break;
            }
        }
        if (targetDev < 0) return false;
    } else {
        if (fnCuDevGet(&targetDev, 0) != 0) return false;
    }

    CuContext ctx = nullptr;
    if (fnPrimaryRetain(&ctx, targetDev) != 0 || !ctx) {
        return false;
    }
    auto releasePrimary = makeScopeExit([&]() { fnPrimaryRelease(targetDev); });

    if (fnCtxPush(ctx) != 0) {
        return false;
    }
    auto popCtx = makeScopeExit([&]() {
        CuContext popped = nullptr;
        fnCtxPop(&popped);
    });

    struct NvCodecDesc {
        int32_t cudaCodec;
        const char *name;
    };
    static constexpr NvCodecDesc kCodecs[] = {
        {1,  "mpeg2"},
        {4,  "h264"},
        {8,  "hevc"},
        {9,  "vp8"},
        {10, "vp9"},
        {11, "av1"},
    };
    struct NvChromaDesc {
        int32_t cudaChroma;
        uint32_t maskBit;
        const char *tag;
    };
    static constexpr NvChromaDesc kChromas[] = {
        {1, Chroma420, "420"},
        {2, Chroma422, "422"},
        {3, Chroma444, "444"},
    };
    static constexpr int kBitDepths[] = {8, 10, 12};

    bool anySupported = false;
    for (const auto &c : kCodecs) {
        for (const auto &ch : kChromas) {
            for (int depth : kBitDepths) {
                NvCuvidDecodeCapsAbi caps{};
                caps.eCodecType = c.cudaCodec;
                caps.eChromaFormat = ch.cudaChroma;
                caps.nBitDepthMinus8 = static_cast<uint32_t>(depth - 8);
                if (fnGetCaps(&caps) != 0 || caps.bIsSupported == 0
                    || caps.nMaxWidth == 0u || caps.nMaxHeight == 0u) {
                    continue;
                }
                anySupported = true;
                if (profilesOut) {
                    CodecProfileEntry entry;
                    entry.codec = QString::fromLatin1(c.name);
                    entry.profileName = QStringLiteral("nvdec_%1_%2_%3")
                                            .arg(entry.codec, QString::fromLatin1(ch.tag))
                                            .arg(depth);
                    entry.exactFormatMask = codecFormatCombinationBit(depth, ch.maskBit);
                    masksFromExactFormats(entry.exactFormatMask, entry.bitDepthMask, entry.chromaMask);
                    entry.extent.minCodedWidth = caps.nMinWidth;
                    entry.extent.minCodedHeight = caps.nMinHeight;
                    entry.extent.maxCodedWidth = caps.nMaxWidth;
                    entry.extent.maxCodedHeight = caps.nMaxHeight;
                    entry.extent.maxMacroblockCount = caps.nMaxMBCount;
                    profilesOut->append(entry);
                }
            }
        }
    }

    return anySupported;
#else
    Q_UNUSED(preferredDeviceUuid);
    return false;
#endif
}

bool CapabilityProbe::probeNvdecRuntime() {
    return probeNvdecCaps(QByteArray(), nullptr);
}

QVector<CodecProfileEntry> CapabilityProbe::buildV4l2CodecProfiles(const V4l2RawFormatProbeInput &input) {
    QVector<CodecProfileEntry> out;
    if (input.outputFormats.isEmpty() || input.captureFourccs.isEmpty()) {
        return out;
    }

    uint32_t captureFormatMask = 0u;
    for (uint32_t capFourcc : input.captureFourccs) {
        captureFormatMask |= classifyV4l2CaptureFourcc(capFourcc);
    }
    if (captureFormatMask == 0u) {
        // Not a video decoder (no decoded raw YUV output formats on CAPTURE queue)
        return out;
    }

    for (const auto &coded : input.outputFormats) {
        const V4l2CodedInfo info = classifyV4l2CodedFourcc(coded.fourcc);
        if (!info.codec) continue;
        const uint32_t exactMask = captureFormatMask & info.allowedFormatMask;
        if (exactMask == 0u) continue;

        CodecProfileEntry entry;
        entry.codec = QString::fromLatin1(info.codec);
        entry.profileName = QString::fromLatin1(info.tag);
        entry.exactFormatMask = exactMask;
        masksFromExactFormats(exactMask, entry.bitDepthMask, entry.chromaMask);
        entry.extent = coded.extent;
        entry.stateless = info.stateless;
        entry.deviceNode = input.deviceNode;
        out.append(entry);
    }
    return out;
}

bool CapabilityProbe::probeV4l2Decoders(QVector<CodecProfileEntry> *profilesOut) {
    if (profilesOut) profilesOut->clear();
#if defined(Q_OS_UNIX) && defined(__linux__)
    QDir devDir(QStringLiteral("/dev"));
    const QStringList nodes = devDir.entryList({QStringLiteral("video*")},
                                               QDir::System | QDir::Files | QDir::NoDotAndDotDot,
                                               QDir::Name);
    bool anyDecoder = false;
    for (const QString &name : nodes) {
        const QString fullPath = devDir.filePath(name);
        // Safe non-mutating O_RDONLY | O_NONBLOCK | O_CLOEXEC RAII descriptor
        ScopedFd fd(::open(fullPath.toLocal8Bit().constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
        if (!fd.valid()) continue;

        v4l2_capability cap{};
        if (::ioctl(fd.get(), VIDIOC_QUERYCAP, &cap) != 0) continue;

        const uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                                  ? cap.device_caps
                                  : cap.capabilities;
        const bool isMplane = (caps & V4L2_CAP_VIDEO_M2M_MPLANE) != 0u;
        const bool isSplane = (caps & V4L2_CAP_VIDEO_M2M) != 0u;
        if (!isMplane && !isSplane) continue;

        const uint32_t outBufType = isMplane ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
                                             : V4L2_BUF_TYPE_VIDEO_OUTPUT;
        const uint32_t capBufType = isMplane ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
                                             : V4L2_BUF_TYPE_VIDEO_CAPTURE;

        V4l2RawFormatProbeInput rawInput;
        rawInput.deviceNode = fullPath;

        // Enumerate OUTPUT (coded bitstream input) formats + per-format frame size bounds
        for (uint32_t idx = 0; idx < 64u; ++idx) {
            v4l2_fmtdesc fmt{};
            fmt.index = idx;
            fmt.type = outBufType;
            if (::ioctl(fd.get(), VIDIOC_ENUM_FMT, &fmt) != 0) break;

            const V4l2CodedInfo info = classifyV4l2CodedFourcc(fmt.pixelformat);
            if (!info.codec) continue;

            CodecExtentBounds bounds;
            for (uint32_t fidx = 0; fidx < 64u; ++fidx) {
                v4l2_frmsizeenum fsz{};
                fsz.index = fidx;
                fsz.pixel_format = fmt.pixelformat;
                if (::ioctl(fd.get(), VIDIOC_ENUM_FRAMESIZES, &fsz) != 0) break;

                if (fsz.type == V4L2_FRMSIZE_TYPE_STEPWISE || fsz.type == V4L2_FRMSIZE_TYPE_CONTINUOUS) {
                    bounds.minCodedWidth = fsz.stepwise.min_width;
                    bounds.minCodedHeight = fsz.stepwise.min_height;
                    bounds.maxCodedWidth = fsz.stepwise.max_width;
                    bounds.maxCodedHeight = fsz.stepwise.max_height;
                    break;
                }
                if (fsz.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
                    if (fsz.discrete.width > 0u) {
                        bounds.minCodedWidth = (bounds.minCodedWidth == 0u)
                                                   ? fsz.discrete.width
                                                   : std::min(bounds.minCodedWidth, fsz.discrete.width);
                        bounds.maxCodedWidth = std::max(bounds.maxCodedWidth, fsz.discrete.width);
                    }
                    if (fsz.discrete.height > 0u) {
                        bounds.minCodedHeight = (bounds.minCodedHeight == 0u)
                                                    ? fsz.discrete.height
                                                    : std::min(bounds.minCodedHeight, fsz.discrete.height);
                        bounds.maxCodedHeight = std::max(bounds.maxCodedHeight, fsz.discrete.height);
                    }
                }
            }

            rawInput.outputFormats.append({fmt.pixelformat, bounds});
        }

        if (rawInput.outputFormats.isEmpty()) continue;

        // Enumerate CAPTURE (decoded raw YUV output) pixel formats
        for (uint32_t idx = 0; idx < 64u; ++idx) {
            v4l2_fmtdesc fmt{};
            fmt.index = idx;
            fmt.type = capBufType;
            if (::ioctl(fd.get(), VIDIOC_ENUM_FMT, &fmt) != 0) break;
            rawInput.captureFourccs.append(fmt.pixelformat);
        }

        const QVector<CodecProfileEntry> nodeProfiles = buildV4l2CodecProfiles(rawInput);
        if (!nodeProfiles.isEmpty()) {
            anyDecoder = true;
            if (profilesOut) {
                for (const auto &entry : nodeProfiles) {
                    profilesOut->append(entry);
                }
            }
        }
    }
    return anyDecoder;
#else
    return false;
#endif
}

bool CapabilityProbe::probeV4l2StatelessDecoders() {
    return probeV4l2Decoders(nullptr);
}

QVector<GpuCapabilities> CapabilityProbe::probeAllGpus(const QString &rhiBackend,
                                                       const QString &renderPath) {
    QVector<GpuCapabilities> results;
    QVector<CodecProfileEntry> v4l2Profiles;
    const bool v4l2Ok = probeV4l2Decoders(&v4l2Profiles);

    uint32_t loaderApi = VK_API_VERSION_1_2;
    if (auto enumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
            vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"))) {
        enumVer(&loaderApi);
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "LumaCinema";
    appInfo.apiVersion = loaderApi;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &appInfo;

    VkInstance instance = VK_NULL_HANDLE;
    g_vkInstanceCreateCount.fetch_add(1, std::memory_order_relaxed);
    if (vkCreateInstance(&ci, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        return results;
    }
    auto destroyInst = makeScopeExit([&]() { vkDestroyInstance(instance, nullptr); });

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    if (count == 0) return results;

    std::vector<VkPhysicalDevice> devs(count);
    vkEnumeratePhysicalDevices(instance, &count, devs.data());

    const PFN_vkVoidFunction fnQueryVideoCaps =
        vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");

    results.reserve(static_cast<qsizetype>(count));
    for (VkPhysicalDevice dev : devs) {
        results.append(probeSingleVulkanDevice(dev, fnQueryVideoCaps, rhiBackend, renderPath,
                                               v4l2Ok, v4l2Profiles));
    }
    return results;
}

uint64_t CapabilityProbe::vulkanInstanceCreateCount() {
    return g_vkInstanceCreateCount.load(std::memory_order_relaxed);
}

void CapabilityProbe::probeExternalCodecCaps(GpuCapabilities &caps) {
    caps.v4l2Profiles.clear();
    caps.v4l2DecodeAvailable = probeV4l2Decoders(&caps.v4l2Profiles);

    caps.nvdecAvailable = false;
    caps.nvdecProfiles.clear();
    caps.vaapiAvailable = false;
    caps.vaapiDriver.clear();
    caps.vaapiProfiles.clear();
    caps.vaapiProfileDetails.clear();

    if (!caps.isSoftwareRasterizer) {
        if (caps.vendorId == 0x10DEu && caps.driverIdName != QLatin1String("nvk")) {
            caps.nvdecAvailable = probeNvdecCaps(caps.deviceUuid, &caps.nvdecProfiles);
        }
        if (caps.vendorId != 0x10DEu && !caps.renderNode.isEmpty()) {
            caps.vaapiAvailable = probeVaapiProfiles(
                caps.renderNode,
                &caps.vaapiDriver,
                &caps.vaapiProfiles,
                &caps.vaapiProfileDetails);
        }
    }
}

GpuCapabilities CapabilityProbe::probeGpu(uint32_t preferredVendorId,
                                          uint32_t preferredDeviceId,
                                          const QByteArray &preferredUuid,
                                          const QString &rhiBackend,
                                          const QString &renderPath,
                                          VkInstance_T *borrowedInstance,
                                          VkPhysicalDevice_T *borrowedPhysicalDevice,
                                          bool includeExternalCodecProbes) {
    GpuCapabilities out;
    out.rhiBackend = rhiBackend;
    out.renderPath = renderPath;
    if (includeExternalCodecProbes) {
        out.v4l2DecodeAvailable = probeV4l2Decoders(&out.v4l2Profiles);
    }

    VkInstance instance = borrowedInstance;
    bool ownsInstance = false;
    if (instance == VK_NULL_HANDLE) {
        uint32_t loaderApi = VK_API_VERSION_1_2;
        if (auto enumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
                vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"))) {
            enumVer(&loaderApi);
        }

        VkApplicationInfo appInfo{};
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "LumaCinema";
        appInfo.apiVersion = loaderApi;

        VkInstanceCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ci.pApplicationInfo = &appInfo;

        g_vkInstanceCreateCount.fetch_add(1, std::memory_order_relaxed);
        if (vkCreateInstance(&ci, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
            out.vulkanDevice = QStringLiteral("none");
            out.vulkanDeviceType = QStringLiteral("none");
            out.isSoftwareRasterizer = true;
            return out;
        }
        ownsInstance = true;
    }
    auto destroyInst = makeScopeExit([&]() {
        if (ownsInstance && instance != VK_NULL_HANDLE) {
            vkDestroyInstance(instance, nullptr);
        }
    });

    VkPhysicalDevice bestDev = VK_NULL_HANDLE;
    if (!ownsInstance && borrowedPhysicalDevice != VK_NULL_HANDLE) {
        bestDev = borrowedPhysicalDevice;
    } else {
        uint32_t count = 0;
        vkEnumeratePhysicalDevices(instance, &count, nullptr);
        if (count == 0) {
            out.vulkanDevice = QStringLiteral("none");
            out.vulkanDeviceType = QStringLiteral("none");
            out.isSoftwareRasterizer = true;
            return out;
        }

        std::vector<VkPhysicalDevice> devs(count);
        vkEnumeratePhysicalDevices(instance, &count, devs.data());

        const bool hasPreferredUuid = isNonZeroUuid(preferredUuid);
        int bestScore = -1;

        for (VkPhysicalDevice dev : devs) {
            VkPhysicalDeviceIDProperties idProps{};
            idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;

            VkPhysicalDeviceProperties2 props2{};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = &idProps;
            vkGetPhysicalDeviceProperties2(dev, &props2);

            const auto &p = props2.properties;
            const QByteArray devUuid(reinterpret_cast<const char *>(idProps.deviceUUID), VK_UUID_SIZE);
            const bool devHasUuid = isNonZeroUuid(devUuid);

            int score = 0;
            if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score += 1000;
            else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score += 700;
            else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU) score += 300;
            else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) score += 50;

            // Authoritative GPU identity matching (968e90d):
            // - All-zero UUIDs NEVER match.
            // - When a non-zero preferred UUID is specified and conflicts with a device's non-zero UUID,
            //   identical vendor/device IDs must NEVER override the UUID conflict!
            if (hasPreferredUuid && devHasUuid && devUuid == preferredUuid) {
                score += 20000;
            } else if (hasPreferredUuid && devHasUuid && devUuid != preferredUuid) {
                // Explicit identity conflict: do not award vendor/device bonus.
            } else if (preferredVendorId != 0 && p.vendorID == preferredVendorId
                       && (preferredDeviceId == 0 || p.deviceID == preferredDeviceId)) {
                score += 10000;
            }

            if (score > bestScore) {
                bestScore = score;
                bestDev = dev;
            }
        }
    }

    if (bestDev == VK_NULL_HANDLE) {
        out.vulkanDevice = QStringLiteral("none");
        out.vulkanDeviceType = QStringLiteral("none");
        out.isSoftwareRasterizer = true;
        return out;
    }

    const PFN_vkVoidFunction fnQueryVideoCaps =
        vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");

    return probeSingleVulkanDevice(bestDev, fnQueryVideoCaps, rhiBackend, renderPath,
                                   out.v4l2DecodeAvailable, out.v4l2Profiles,
                                   includeExternalCodecProbes);
}

} // namespace luma
