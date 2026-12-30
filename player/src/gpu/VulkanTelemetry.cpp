#include "gpu/VulkanTelemetry.hpp"

#include "gpu/GpuDeviceIdentity.hpp"

#include <vulkan/vulkan.h>

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <algorithm>
#include <cstring>
#include <vector>

#ifdef Q_OS_UNIX
#include <dlfcn.h>
#endif

namespace luma {

namespace {

struct NvmlSession {
    struct NvmlMemInfo {
        unsigned long long total;
        unsigned long long free;
        unsigned long long used;
    };
    using FnInit = int (*)();
    using FnShutdown = int (*)();
    using FnGetDev = int (*)(unsigned int, void **);
    using FnGetDevByPci = int (*)(const char *, void **);
    using FnGetMem = int (*)(void *, NvmlMemInfo *);

    bool probed = false;
    bool ok = false;
    QByteArray boundPciBusId;
    void *handle = nullptr;
    void *dev0 = nullptr;
    FnGetMem getMem = nullptr;
    FnShutdown fnShutdown = nullptr;

    ~NvmlSession() {
        reset();
    }

    void reset() {
#ifdef Q_OS_UNIX
        if (ok && fnShutdown) fnShutdown();
        if (handle) ::dlclose(handle);
#endif
        probed = false;
        ok = false;
        boundPciBusId.clear();
        handle = nullptr;
        dev0 = nullptr;
        getMem = nullptr;
        fnShutdown = nullptr;
    }

    bool query(const QByteArray &pciBusId, double &usedMB, double &totalMB) {
#ifdef Q_OS_UNIX
        if (probed && boundPciBusId != pciBusId) {
            reset();
        }
        if (!probed) {
            probed = true;
            boundPciBusId = pciBusId;
            handle = ::dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
            if (handle) {
                auto fnInit = reinterpret_cast<FnInit>(::dlsym(handle, "nvmlInit_v2"));
                fnShutdown = reinterpret_cast<FnShutdown>(::dlsym(handle, "nvmlShutdown"));
                auto fnDev = reinterpret_cast<FnGetDev>(::dlsym(handle, "nvmlDeviceGetHandleByIndex_v2"));
                auto fnDevPci = reinterpret_cast<FnGetDevByPci>(::dlsym(handle, "nvmlDeviceGetHandleByPciBusId_v2"));
                auto fnMem = reinterpret_cast<FnGetMem>(::dlsym(handle, "nvmlDeviceGetMemoryInfo"));
                if (fnInit && fnMem && fnInit() == 0) {
                    bool gotDev = false;
                    if (!pciBusId.isEmpty()) {
                        // Authoritative PCI bus identity: never silently fall back to index 0 on multi-GPU
                        if (fnDevPci && fnDevPci(pciBusId.constData(), &dev0) == 0) {
                            gotDev = true;
                        }
                    } else if (fnDev && fnDev(0, &dev0) == 0) {
                        gotDev = true;
                    }
                    if (gotDev) {
                        getMem = fnMem;
                        ok = true;
                    } else {
                        if (fnShutdown) fnShutdown();
                        ::dlclose(handle);
                        handle = nullptr;
                    }
                } else {
                    ::dlclose(handle);
                    handle = nullptr;
                }
            }
        }
        if (ok && getMem && dev0) {
            NvmlMemInfo info{};
            if (getMem(dev0, &info) == 0 && info.total > 0) {
                usedMB = static_cast<double>(info.used) / (1024.0 * 1024.0);
                totalMB = static_cast<double>(info.total) / (1024.0 * 1024.0);
                return true;
            }
        }
#else
        Q_UNUSED(pciBusId);
        Q_UNUSED(usedMB);
        Q_UNUSED(totalMB);
#endif
        return false;
    }
};

bool probeSystemGpuVramMB(NvmlSession &nvml,
                          bool isNvidia,
                          uint32_t expectedVendorId,
                          const QByteArray &pciBusId,
                          double &usedMB,
                          double &totalMB) {
    if (isNvidia) {
        return nvml.query(pciBusId, usedMB, totalMB);
    }
#ifdef Q_OS_UNIX
    QDir drmDir(QStringLiteral("/sys/class/drm"));
    const QStringList cards = drmDir.entryList({QStringLiteral("card*")}, QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &card : cards) {
        if (card.contains(QLatin1Char('-'))) continue;
        if (expectedVendorId != 0u) {
            QFile fVendor(QStringLiteral("/sys/class/drm/%1/device/vendor").arg(card));
            if (fVendor.open(QIODevice::ReadOnly)) {
                bool ok = false;
                const uint32_t v = QString::fromLatin1(fVendor.readAll()).trimmed().toUInt(&ok, 0);
                if (ok && v != expectedVendorId) continue;
            }
        }
        QFile fUsed(QStringLiteral("/sys/class/drm/%1/device/mem_info_vram_used").arg(card));
        QFile fTot(QStringLiteral("/sys/class/drm/%1/device/mem_info_vram_total").arg(card));
        if (fUsed.open(QIODevice::ReadOnly) && fTot.open(QIODevice::ReadOnly)) {
            const qulonglong u = QString::fromLatin1(fUsed.readAll()).trimmed().toULongLong();
            const qulonglong t = QString::fromLatin1(fTot.readAll()).trimmed().toULongLong();
            if (t > 0) {
                usedMB = static_cast<double>(u) / (1024.0 * 1024.0);
                totalMB = static_cast<double>(t) / (1024.0 * 1024.0);
                return true;
            }
        }
    }
#else
    Q_UNUSED(expectedVendorId);
#endif
    return false;
}

QVariantList profilesToVariantList(const QVector<CodecProfileEntry> &profiles) {
    QVariantList list;
    list.reserve(profiles.size());
    for (const auto &p : profiles) {
        list.append(p.toJson().toVariantMap());
    }
    return list;
}

} // namespace

struct VulkanTelemetry::Impl {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice primaryDevice = VK_NULL_HANDLE;
    bool hasMemoryBudgetExt = false;
    QByteArray primaryPciBusId;
    NvmlSession nvml;
};

VulkanTelemetry::VulkanTelemetry(QObject *parent)
    : QObject(parent), m_impl(new Impl) {
    // Intentionally lazy so idle library browsing avoids loading Vulkan ICDs or waking laptop dGPUs.
}

VulkanTelemetry::~VulkanTelemetry() {
    if (m_impl) {
        if (m_impl->instance != VK_NULL_HANDLE) {
            vkDestroyInstance(m_impl->instance, nullptr);
        }
        delete m_impl;
    }
}

void VulkanTelemetry::applyProbedCapabilities(const GpuCapabilities &caps) {
    m_gpuCaps = caps;
    m_primaryVendorId = caps.vendorId;
    m_primaryGpuName = caps.vulkanDevice.isEmpty() || caps.vulkanDevice == QLatin1String("none")
                           ? QStringLiteral("Vulkan Unavailable")
                           : caps.vulkanDevice;
    m_driverInfo = caps.driverVersion;
    m_vulkanApiVersion = caps.vulkanApiVersion.isEmpty()
                             ? QStringLiteral("Vulkan")
                             : (QStringLiteral("Vulkan ") + caps.vulkanApiVersion.section(QLatin1Char('.'), 0, 1));
    m_supportsVulkanVideo = caps.vulkanVideo.anySupported();
    m_supportsVkVp9 = caps.vulkanVideo.vp9_8 || caps.vulkanVideo.vp9_10
                      || caps.vulkanVideo.vp9Detail.hasDetailedData();
    m_supportsNvOpticalFlow = caps.nvOpticalFlowSupported;
    m_supportsPresentTiming = caps.presentTiming;
    m_dp4aSupported = caps.dp4aSupported;
    m_vramTotalMB = caps.vramTotalMB;

    // Zero-fork LNX-14 Intel iHD free-driver check using CapabilityProbe's dlopen(libva.so.2) results!
    m_vaapiDriverHint.clear();
    if (isIntelPrimary() && caps.vaapiAvailable
        && caps.vaapiDriver.contains(QStringLiteral("iHD"), Qt::CaseInsensitive)
        && !caps.vaapiProfiles.contains(QStringLiteral("AV1Profile0"))) {
        m_vaapiDriverHint = QStringLiteral("检测到 Intel iHD 驱动未暴露 AV1 硬解（Debian/Ubuntu 需安装 intel-media-va-driver-non-free）");
    }
}

void VulkanTelemetry::populateLiveVulkanHandle() {
    if (!m_impl) return;
    if (m_impl->instance != VK_NULL_HANDLE) {
        vkDestroyInstance(m_impl->instance, nullptr);
        m_impl->instance = VK_NULL_HANDLE;
        m_impl->primaryDevice = VK_NULL_HANDLE;
    }
    m_gpuList.clear();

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
    if (vkCreateInstance(&ci, nullptr, &m_impl->instance) != VK_SUCCESS || m_impl->instance == VK_NULL_HANDLE) {
        return;
    }

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(m_impl->instance, &count, nullptr);
    if (count == 0) return;

    std::vector<VkPhysicalDevice> devs(count);
    vkEnumeratePhysicalDevices(m_impl->instance, &count, devs.data());

    const GpuDeviceIdentity targetIdentity = m_gpuCaps.deviceIdentity();
    int bestScore = -1;
    for (VkPhysicalDevice dev : devs) {
        uint32_t extCount = 0;
        vkEnumerateDeviceExtensionProperties(dev, nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> exts(extCount);
        if (extCount > 0) {
            vkEnumerateDeviceExtensionProperties(dev, nullptr, &extCount, exts.data());
        }
        bool hasMemBudget = false;
        bool hasPciBus = false;
        bool hasDrmProps = false;
        for (const auto &e : exts) {
            if (std::strcmp(e.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0) hasMemBudget = true;
            if (std::strcmp(e.extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME) == 0) hasPciBus = true;
            if (std::strcmp(e.extensionName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME) == 0) hasDrmProps = true;
        }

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
        const QByteArray uuid(reinterpret_cast<const char *>(idProps.deviceUUID), VK_UUID_SIZE);

        GpuDeviceIdentity candIdentity;
        if (CapabilityProbe::isNonZeroUuid(uuid)) {
            std::memcpy(candIdentity.uuid.data(), uuid.constData(), candIdentity.uuid.size());
        }
        if (hasDrmProps && drmProps.hasRender) {
            candIdentity.renderNode = {drmProps.renderMajor, drmProps.renderMinor};
        }
        if (hasDrmProps && drmProps.hasPrimary) {
            candIdentity.primaryNode = {drmProps.primaryMajor, drmProps.primaryMinor};
        }

        VkPhysicalDeviceMemoryProperties memProps{};
        vkGetPhysicalDeviceMemoryProperties(dev, &memProps);
        uint64_t devLocalBytes = 0;
        for (uint32_t i = 0; i < memProps.memoryHeapCount; ++i) {
            if (memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                devLocalBytes += memProps.memoryHeaps[i].size;
            }
        }

        QVariantMap entry;
        entry[QStringLiteral("name")] = QString::fromUtf8(p.deviceName);
        entry[QStringLiteral("driver")] = QStringLiteral("%1 %2")
                                              .arg(QString::fromUtf8(driverProps.driverName),
                                                   QString::fromUtf8(driverProps.driverInfo))
                                              .trimmed();
        entry[QStringLiteral("apiVersion")] = QStringLiteral("Vulkan %1.%2")
                                                  .arg(VK_API_VERSION_MAJOR(p.apiVersion))
                                                  .arg(VK_API_VERSION_MINOR(p.apiVersion));
        entry[QStringLiteral("discrete")] = (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
        entry[QStringLiteral("vramTotalMB")] = static_cast<double>(devLocalBytes) / (1024.0 * 1024.0);
        entry[QStringLiteral("memoryBudget")] = hasMemBudget;
        entry[QStringLiteral("deviceUuid")] = QString::fromLatin1(uuid.toHex());
        m_gpuList.append(entry);

        int score = 0;
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score += 1000;
        else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score += 700;

        // Authoritative GPU identity matching (968e90d): exact non-zero UUID or known DRM device number;
        // conflicting authoritative identities MUST NOT fall back to vendor/device/name matching!
        const GpuIdentityMatch idMatch = matchGpuDeviceIdentity(targetIdentity, candIdentity);
        if (idMatch == GpuIdentityMatch::Uuid || idMatch == GpuIdentityMatch::RenderNode
            || idMatch == GpuIdentityMatch::PrimaryNode) {
            score += 20000;
        } else if (idMatch == GpuIdentityMatch::Unverified
                   && m_gpuCaps.vendorId != 0 && p.vendorID == m_gpuCaps.vendorId
                   && (m_gpuCaps.deviceId == 0 || p.deviceID == m_gpuCaps.deviceId)) {
            score += 10000;
        }

        if (score > bestScore) {
            bestScore = score;
            m_impl->primaryDevice = dev;
            m_impl->hasMemoryBudgetExt = hasMemBudget;
            m_impl->primaryPciBusId.clear();
            if (hasPciBus) {
                VkPhysicalDeviceProperties2 pciProps2{};
                pciProps2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
                VkPhysicalDevicePCIBusInfoPropertiesEXT pciInfo{};
                pciInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
                pciProps2.pNext = &pciInfo;
                vkGetPhysicalDeviceProperties2(dev, &pciProps2);
                m_impl->primaryPciBusId = QStringLiteral("%1:%2:%3.%4")
                                              .arg(pciInfo.pciDomain, 4, 16, QLatin1Char('0'))
                                              .arg(pciInfo.pciBus, 2, 16, QLatin1Char('0'))
                                              .arg(pciInfo.pciDevice, 2, 16, QLatin1Char('0'))
                                              .arg(pciInfo.pciFunction)
                                              .toLatin1();
            }
        }
    }
}

void VulkanTelemetry::ensureInitialized() {
    if (m_initialized) return;
    m_initialized = true;

    const GpuCapabilities probed = CapabilityProbe::probeGpu(
        m_preferredVendorId, m_preferredDeviceId, m_preferredUuid);
    applyProbedCapabilities(probed);
    populateLiveVulkanHandle();
    refresh();
}

void VulkanTelemetry::syncActiveSceneGraphDevice(uint32_t vendorId,
                                                 uint32_t deviceId,
                                                 const QString &deviceName,
                                                 const QByteArray &deviceUuid) {
    const bool validUuid = CapabilityProbe::isNonZeroUuid(deviceUuid);
    if (vendorId == 0 && deviceName.isEmpty() && !validUuid) return;
    m_preferredVendorId = vendorId;
    m_preferredDeviceId = deviceId;
    m_preferredDeviceName = deviceName;
    if (validUuid) {
        m_preferredUuid = deviceUuid;
    } else {
        // Clear any stale UUID from a previous device so probeGpu does not stay pinned to it
        // when switching via OpenGL RHI / Qt 6.7 fallback without a valid UUID.
        m_preferredUuid.clear();
    }

    if (!m_initialized) {
        m_primaryVendorId = vendorId;
        if (!deviceName.isEmpty()) m_primaryGpuName = deviceName;
        emit telemetryChanged();
        return;
    }

    const bool uuidMismatch = (validUuid
                               && (!CapabilityProbe::isNonZeroUuid(m_gpuCaps.deviceUuid)
                                   || m_gpuCaps.deviceUuid != deviceUuid));
    const bool vendorMismatch = (vendorId != 0 && m_primaryVendorId != vendorId);
    const bool deviceMismatch = (!validUuid && deviceId != 0 && m_gpuCaps.deviceId != deviceId);
    if (uuidMismatch || vendorMismatch || deviceMismatch) {
        const GpuCapabilities probed = CapabilityProbe::probeGpu(
            m_preferredVendorId, m_preferredDeviceId, m_preferredUuid,
            m_gpuCaps.rhiBackend, m_gpuCaps.renderPath);
        applyProbedCapabilities(probed);
        populateLiveVulkanHandle();
        refresh();
    }
}

void VulkanTelemetry::refresh() {
    if (!m_initialized) {
        ensureInitialized();
        return;
    }
    if (!m_impl || m_impl->primaryDevice == VK_NULL_HANDLE) {
        emit telemetryChanged();
        return;
    }

    VkPhysicalDeviceMemoryProperties2 memProps2{};
    memProps2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budgetProps{};
    budgetProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
    if (m_impl->hasMemoryBudgetExt) {
        memProps2.pNext = &budgetProps;
    }
    vkGetPhysicalDeviceMemoryProperties2(m_impl->primaryDevice, &memProps2);

    uint64_t totalBytes = 0;
    uint64_t budgetBytes = 0;
    uint64_t usageBytes = 0;
    const auto &heaps = memProps2.memoryProperties;
    for (uint32_t i = 0; i < heaps.memoryHeapCount; ++i) {
        if (heaps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
            totalBytes += heaps.memoryHeaps[i].size;
            if (m_impl->hasMemoryBudgetExt) {
                budgetBytes += budgetProps.heapBudget[i];
                usageBytes += budgetProps.heapUsage[i];
            }
        }
    }

    m_vramTotalMB = static_cast<double>(totalBytes) / (1024.0 * 1024.0);
    if (m_impl->hasMemoryBudgetExt && budgetBytes > 0) {
        m_vramBudgetMB = static_cast<double>(budgetBytes) / (1024.0 * 1024.0);
        m_vramUsedMB = static_cast<double>(usageBytes) / (1024.0 * 1024.0);
    } else {
        m_vramBudgetMB = m_vramTotalMB;
        m_vramUsedMB = 0.0;
    }

    m_usedIsSystemWide = false;
    if (m_vramUsedMB < 1.0) {
        double sysUsed = 0.0;
        double sysTotal = 0.0;
        if (probeSystemGpuVramMB(m_impl->nvml, isNvidiaPrimary(), m_primaryVendorId,
                                 m_impl->primaryPciBusId, sysUsed, sysTotal)
            && sysTotal > 0.0) {
            m_vramUsedMB = sysUsed;
            m_usedIsSystemWide = true;
            if (m_vramTotalMB < 1.0) m_vramTotalMB = sysTotal;
            if (m_vramBudgetMB < 1.0) m_vramBudgetMB = sysTotal;
        }
    }

    const double freeMB = computeAvailableVramMB(m_vramTotalMB, m_vramBudgetMB, m_vramUsedMB, m_usedIsSystemWide);
    m_vramAvailableMB = freeMB;
    if (freeMB >= 3200.0) {
        m_budgetTier = QStringLiteral("high-headroom");
        m_heavyAiAllowed = true;
    } else if (freeMB >= 1500.0) {
        m_budgetTier = QStringLiteral("cinema-4k-safe");
        m_heavyAiAllowed = false;
    } else {
        m_budgetTier = QStringLiteral("conservative");
        m_heavyAiAllowed = false;
    }

    emit telemetryChanged();
}

double VulkanTelemetry::computeAvailableVramMB(double totalMB, double budgetMB, double usedMB, bool usedIsSystemWide) {
    if (usedIsSystemWide) {
        const double sysFree = std::max(0.0, totalMB - usedMB);
        return (budgetMB > 0.0) ? std::min(budgetMB, sysFree) : sysFree;
    }
    return std::max(0.0, budgetMB - usedMB);
}

bool VulkanTelemetry::supportsVulkanVideoCodec(const QString &codec, int bitDepth) const {
    return m_gpuCaps.vulkanVideo.supports(codec, bitDepth);
}

bool VulkanTelemetry::supportsVulkanVideoProfile(const QString &codec,
                                                 int bitDepth,
                                                 uint32_t chromaBit,
                                                 int width,
                                                 int height) const {
    return m_gpuCaps.vulkanVideo.supportsProfile(codec, bitDepth, chromaBit, width, height);
}

QVariantMap VulkanTelemetry::snapshot() const {
    QVariantMap out;
    out[QStringLiteral("initialized")] = m_initialized;
    out[QStringLiteral("primaryGpu")] = m_primaryGpuName;
    out[QStringLiteral("driver")] = m_driverInfo;
    out[QStringLiteral("driverId")] = m_gpuCaps.driverIdName;
    out[QStringLiteral("deviceUuid")] = m_gpuCaps.deviceUuidHex();
    out[QStringLiteral("renderNode")] = m_gpuCaps.renderNode;
    out[QStringLiteral("apiVersion")] = m_vulkanApiVersion;
    out[QStringLiteral("vramUsedMB")] = m_vramUsedMB;
    out[QStringLiteral("vramBudgetMB")] = m_vramBudgetMB;
    out[QStringLiteral("vramTotalMB")] = m_vramTotalMB;
    out[QStringLiteral("vramAvailableMB")] = m_vramAvailableMB;
    out[QStringLiteral("vramUsageRatio")] = vramUsageRatio();
    out[QStringLiteral("budgetTier")] = m_budgetTier;
    out[QStringLiteral("supportsVulkanVideo")] = m_supportsVulkanVideo;
    out[QStringLiteral("vulkanVideoCodecs")] = m_gpuCaps.vulkanVideo.toCodecList();
    out[QStringLiteral("vulkanVideoDetails")] = m_gpuCaps.vulkanVideo.toJson().toVariantMap();
    out[QStringLiteral("vaapiAvailable")] = m_gpuCaps.vaapiAvailable;
    out[QStringLiteral("vaapiDriver")] = m_gpuCaps.vaapiDriver;
    out[QStringLiteral("vaapiProfiles")] = m_gpuCaps.vaapiProfiles;
    out[QStringLiteral("vaapiProfileDetails")] = profilesToVariantList(m_gpuCaps.vaapiProfileDetails);
    out[QStringLiteral("nvdecAvailable")] = m_gpuCaps.nvdecAvailable;
    out[QStringLiteral("nvdecProfiles")] = profilesToVariantList(m_gpuCaps.nvdecProfiles);
    out[QStringLiteral("v4l2DecodeAvailable")] = m_gpuCaps.v4l2DecodeAvailable;
    out[QStringLiteral("v4l2Profiles")] = profilesToVariantList(m_gpuCaps.v4l2Profiles);
    out[QStringLiteral("supportsVkVp9")] = m_supportsVkVp9;
    out[QStringLiteral("supportsNvOpticalFlow")] = m_supportsNvOpticalFlow;
    out[QStringLiteral("supportsPresentTiming")] = m_supportsPresentTiming;
    out[QStringLiteral("dp4aSupported")] = m_dp4aSupported;
    out[QStringLiteral("isSoftwareRasterizer")] = m_gpuCaps.isSoftwareRasterizer;
    out[QStringLiteral("heavyAiAllowed")] = m_heavyAiAllowed;
    out[QStringLiteral("gpus")] = m_gpuList;
    return out;
}

} // namespace luma
