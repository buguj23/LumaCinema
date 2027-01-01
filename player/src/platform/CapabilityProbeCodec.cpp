#include "platform/CapabilityProbe.hpp"
#include "platform/CapabilityProbePrivate.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <vector>

#ifdef Q_OS_UNIX
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#endif

namespace luma {

using detail::makeScopeExit;

namespace {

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


} // namespace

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


void CapabilityProbe::probeExternalCodecCaps(GpuCapabilities &caps) {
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


} // namespace luma
