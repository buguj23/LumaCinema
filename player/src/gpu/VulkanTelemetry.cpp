#include "gpu/VulkanTelemetry.hpp"

#include <vulkan/vulkan.h>

#include <QDir>
#include <QFile>
#include <QProcess>
#include <QStandardPaths>
#include <algorithm>
#include <cstring>
#include <vector>

#ifdef Q_OS_UNIX
#include <dlfcn.h>
#endif

namespace luma {

namespace {

// Lightweight dynamic NVML / DRM sysfs VRAM probe with clean RAII shutdown
// so embedded Qt OpenGL + NVDEC reports REAL live GPU VRAM usage with zero leaks!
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
    void *handle = nullptr;
    void *dev0 = nullptr;
    FnGetMem getMem = nullptr;
    FnShutdown fnShutdown = nullptr;

    ~NvmlSession() {
#ifdef Q_OS_UNIX
        if (ok && fnShutdown) {
            fnShutdown();
        }
        if (handle) {
            ::dlclose(handle);
        }
#endif
    }

    bool query(const QByteArray &pciBusId, double &usedMB, double &totalMB) {
#ifdef Q_OS_UNIX
        if (!probed) {
            probed = true;
            handle = ::dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
            if (handle) {
                auto fnInit = reinterpret_cast<FnInit>(::dlsym(handle, "nvmlInit_v2"));
                fnShutdown = reinterpret_cast<FnShutdown>(::dlsym(handle, "nvmlShutdown"));
                auto fnDev = reinterpret_cast<FnGetDev>(::dlsym(handle, "nvmlDeviceGetHandleByIndex_v2"));
                auto fnDevPci = reinterpret_cast<FnGetDevByPci>(::dlsym(handle, "nvmlDeviceGetHandleByPciBusId_v2"));
                auto fnMem = reinterpret_cast<FnGetMem>(::dlsym(handle, "nvmlDeviceGetMemoryInfo"));
                if (fnInit && fnMem && fnInit() == 0) {
                    bool gotDev = false;
                    if (!pciBusId.isEmpty() && fnDevPci && fnDevPci(pciBusId.constData(), &dev0) == 0) {
                        gotDev = true;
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

bool probeSystemGpuVramMB(NvmlSession &nvml, const QByteArray &pciBusId, double &usedMB, double &totalMB) {
    if (nvml.query(pciBusId, usedMB, totalMB)) {
        return true;
    }
#ifdef Q_OS_UNIX
    // Fallback: AMD/Intel DRM sysfs mem_info_vram_used
    QDir drmDir(QStringLiteral("/sys/class/drm"));
    const QStringList cards = drmDir.entryList({QStringLiteral("card*")}, QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &card : cards) {
        if (card.contains(QLatin1Char('-'))) continue;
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
#endif
    return false;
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
    // Intentionally LAZY: do NOT create VkInstance on startup so idle library browsing
    // avoids loading NVIDIA/Vulkan ICDs (~80-150MB RSS savings) and lets laptop dGPUs sleep!
}

VulkanTelemetry::~VulkanTelemetry() {
    if (m_impl) {
        if (m_impl->instance != VK_NULL_HANDLE) {
            vkDestroyInstance(m_impl->instance, nullptr);
        }
        delete m_impl;
    }
}

void VulkanTelemetry::ensureInitialized() {
    if (m_initialized) {
        return;
    }
    m_initialized = true;

    uint32_t loaderApi = VK_API_VERSION_1_2;
    if (auto enumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
            vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"))) {
        enumVer(&loaderApi);
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "LumaCinema";
    appInfo.applicationVersion = VK_MAKE_API_VERSION(0, 0, 7, 0);
    appInfo.pEngineName = "LumaEngine";
    appInfo.engineVersion = VK_MAKE_API_VERSION(0, 0, 7, 0);
    appInfo.apiVersion = loaderApi;

    VkInstanceCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pApplicationInfo = &appInfo;

    if (vkCreateInstance(&createInfo, nullptr, &m_impl->instance) == VK_SUCCESS) {
        uint32_t deviceCount = 0;
        vkEnumeratePhysicalDevices(m_impl->instance, &deviceCount, nullptr);
        if (deviceCount > 0) {
            std::vector<VkPhysicalDevice> devices(deviceCount);
            vkEnumeratePhysicalDevices(m_impl->instance, &deviceCount, devices.data());

            VkPhysicalDevice bestDevice = devices.front();
            int bestScore = -1;

            for (VkPhysicalDevice dev : devices) {
                VkPhysicalDeviceProperties2 props2{};
                props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
                VkPhysicalDeviceDriverProperties driverProps{};
                driverProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
                props2.pNext = &driverProps;
                vkGetPhysicalDeviceProperties2(dev, &props2);

                const auto &p = props2.properties;
                int score = 0;
                if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score += 1000;
                else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score += 500;
                // LNX-14: Prefer the exact GPU Qt Quick's scene graph selected on dual-GPU laptops!
                if (m_preferredVendorId != 0
                    && p.vendorID == m_preferredVendorId
                    && (m_preferredDeviceId == 0 || p.deviceID == m_preferredDeviceId)) {
                    score += 5000;
                }

                uint32_t extCount = 0;
                vkEnumerateDeviceExtensionProperties(dev, nullptr, &extCount, nullptr);
                std::vector<VkExtensionProperties> exts(extCount);
                vkEnumerateDeviceExtensionProperties(dev, nullptr, &extCount, exts.data());

                bool hasMemBudget = false;
                bool hasVkVideo = false;
                bool hasVkH264 = false;
                bool hasVkH265 = false;
                bool hasVkAv1 = false;
                bool hasVkVp9 = false;
                bool hasNvOpticalFlow = false;
                bool hasPresentTiming = false;
                bool hasDp4aExt = false;
                bool hasPciBusInfo = false;
                for (const auto &e : exts) {
                    if (std::strcmp(e.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0) hasMemBudget = true;
                    if (std::strcmp(e.extensionName, "VK_KHR_video_decode_queue") == 0) hasVkVideo = true;
                    if (std::strcmp(e.extensionName, "VK_KHR_video_decode_h264") == 0) hasVkH264 = true;
                    if (std::strcmp(e.extensionName, "VK_KHR_video_decode_h265") == 0) hasVkH265 = true;
                    if (std::strcmp(e.extensionName, "VK_KHR_video_decode_av1") == 0) hasVkAv1 = true;
                    if (std::strcmp(e.extensionName, "VK_KHR_video_decode_vp9") == 0) hasVkVp9 = true;
                    if (std::strcmp(e.extensionName, "VK_NV_optical_flow") == 0) hasNvOpticalFlow = true;
                    if (std::strcmp(e.extensionName, "VK_EXT_present_timing") == 0) hasPresentTiming = true;
                    if (std::strcmp(e.extensionName, VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME) == 0) hasDp4aExt = true;
                    if (std::strcmp(e.extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME) == 0) hasPciBusInfo = true;
                }

                // Real hardware probe for Vulkan integer dot-product (DP4a): works on both Vulkan 1.3+ AND Vulkan 1.2 + KHR ext!
                bool hasDp4a = false;
                if (p.apiVersion >= VK_API_VERSION_1_3 || hasDp4aExt) {
                    VkPhysicalDeviceFeatures2 feats2{};
                    feats2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                    VkPhysicalDeviceShaderIntegerDotProductFeatures dp4aFeats{};
                    dp4aFeats.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES;
                    feats2.pNext = &dp4aFeats;
                    vkGetPhysicalDeviceFeatures2(dev, &feats2);
                    hasDp4a = (dp4aFeats.shaderIntegerDotProduct == VK_TRUE);
                }

                QByteArray pciBusId;
                if (hasPciBusInfo) {
                    VkPhysicalDeviceProperties2 pciProps2{};
                    pciProps2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
                    VkPhysicalDevicePCIBusInfoPropertiesEXT pciInfo{};
                    pciInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
                    pciProps2.pNext = &pciInfo;
                    vkGetPhysicalDeviceProperties2(dev, &pciProps2);
                    pciBusId = QStringLiteral("%1:%2:%3.%4")
                                   .arg(pciInfo.pciDomain, 4, 16, QLatin1Char('0'))
                                   .arg(pciInfo.pciBus, 2, 16, QLatin1Char('0'))
                                   .arg(pciInfo.pciDevice, 2, 16, QLatin1Char('0'))
                                   .arg(pciInfo.pciFunction)
                                   .toLatin1();
                }

                VkPhysicalDeviceMemoryProperties memProps{};
                vkGetPhysicalDeviceMemoryProperties(dev, &memProps);
                uint64_t devLocalBytes = 0;
                for (uint32_t i = 0; i < memProps.memoryHeapCount; ++i) {
                    if (memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                        devLocalBytes += memProps.memoryHeaps[i].size;
                    }
                }

                const QString apiStr = QStringLiteral("Vulkan %1.%2")
                                           .arg(VK_API_VERSION_MAJOR(p.apiVersion))
                                           .arg(VK_API_VERSION_MINOR(p.apiVersion));

                QVariantMap entry;
                entry[QStringLiteral("name")] = QString::fromUtf8(p.deviceName);
                entry[QStringLiteral("driver")] = QStringLiteral("%1 %2")
                                                      .arg(QString::fromUtf8(driverProps.driverName),
                                                           QString::fromUtf8(driverProps.driverInfo))
                                                      .trimmed();
                entry[QStringLiteral("apiVersion")] = apiStr;
                entry[QStringLiteral("discrete")] = (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
                entry[QStringLiteral("vramTotalMB")] = static_cast<double>(devLocalBytes) / (1024.0 * 1024.0);
                entry[QStringLiteral("vulkanVideo")] = hasVkVideo;
                entry[QStringLiteral("vkVp9")] = hasVkVp9;
                entry[QStringLiteral("nvOpticalFlow")] = hasNvOpticalFlow;
                entry[QStringLiteral("presentTiming")] = hasPresentTiming;
                entry[QStringLiteral("dp4aSupported")] = hasDp4a;
                entry[QStringLiteral("memoryBudget")] = hasMemBudget;
                m_gpuList.append(entry);

                if (score > bestScore) {
                    bestScore = score;
                    bestDevice = dev;
                    m_primaryVendorId = p.vendorID;
                    m_primaryGpuName = QString::fromUtf8(p.deviceName);
                    m_driverInfo = entry[QStringLiteral("driver")].toString();
                    m_vulkanApiVersion = apiStr;
                    m_supportsVulkanVideo = hasVkVideo;
                    m_supportsVkH264 = hasVkH264;
                    m_supportsVkH265 = hasVkH265;
                    m_supportsVkAv1 = hasVkAv1;
                    m_supportsVkVp9 = hasVkVp9;
                    m_supportsNvOpticalFlow = hasNvOpticalFlow;
                    m_supportsPresentTiming = hasPresentTiming;
                    m_dp4aSupported = hasDp4a;
                    m_impl->hasMemoryBudgetExt = hasMemBudget;
                    m_impl->primaryPciBusId = pciBusId;
                }
            }
            m_impl->primaryDevice = bestDevice;
        }
    } else {
        m_primaryGpuName = QStringLiteral("Vulkan Unavailable");
    }

    // LNX-14: Detect Intel free VA-API driver missing AV1 media kernels via lightweight vainfo check
    if (isIntelPrimary() && m_vaapiDriverHint.isEmpty()) {
        const QString vainfo = QStandardPaths::findExecutable(QStringLiteral("vainfo"));
        if (!vainfo.isEmpty()) {
            QProcess vp;
            vp.start(vainfo, {});
            if (vp.waitForFinished(1200) && vp.exitStatus() == QProcess::NormalExit && vp.exitCode() == 0) {
                const QString out = QString::fromUtf8(vp.readAllStandardOutput());
                if (out.contains(QStringLiteral("iHD"), Qt::CaseInsensitive)
                    && !out.contains(QStringLiteral("VAProfileAV1"), Qt::CaseInsensitive)) {
                    m_vaapiDriverHint = QStringLiteral("检测到 Intel iHD 驱动未暴露 AV1 硬解（Debian/Ubuntu 需安装 intel-media-va-driver-non-free）");
                }
            }
        }
    }

    refresh();
}

void VulkanTelemetry::syncActiveSceneGraphDevice(uint32_t vendorId, uint32_t deviceId, const QString &deviceName) {
    if (vendorId == 0 && deviceName.isEmpty()) return;
    m_preferredVendorId = vendorId;
    m_preferredDeviceId = deviceId;
    m_preferredDeviceName = deviceName;
    if (!m_initialized) {
        m_primaryVendorId = vendorId;
        if (!deviceName.isEmpty()) {
            m_primaryGpuName = deviceName;
        }
        emit telemetryChanged();
        return;
    }
    // If already initialized and a different GPU was picked on a hybrid laptop, align to Qt's active device
    if (m_primaryVendorId != vendorId && m_impl && m_impl->instance != VK_NULL_HANDLE) {
        uint32_t count = 0;
        if (vkEnumeratePhysicalDevices(m_impl->instance, &count, nullptr) == VK_SUCCESS && count > 0) {
            std::vector<VkPhysicalDevice> devs(count);
            vkEnumeratePhysicalDevices(m_impl->instance, &count, devs.data());
            for (VkPhysicalDevice d : devs) {
                VkPhysicalDeviceProperties props{};
                vkGetPhysicalDeviceProperties(d, &props);
                if (props.vendorID == vendorId && (deviceId == 0 || props.deviceID == deviceId)) {
                    m_impl->primaryDevice = d;
                    m_primaryVendorId = props.vendorID;
                    m_primaryGpuName = QString::fromUtf8(props.deviceName);
                    refresh();
                    return;
                }
            }
        }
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

    // VK_EXT_memory_budget heapBudget is ALREADY the remaining available budget for THIS process
    // (already subtracting other processes' VRAM), while heapUsage is THIS process's Vulkan usage.
    // When heapUsage < 1 MB (OpenGL + NVDEC/VAAPI playback), probe NVML / DRM sysfs for system-wide
    // VRAM used and compute availableMB from totalMB - sysUsedMB (NEVER double-subtract from heapBudget!).
    m_usedIsSystemWide = false;
    if (m_vramUsedMB < 1.0) {
        double sysUsed = 0.0;
        double sysTotal = 0.0;
        if (probeSystemGpuVramMB(m_impl->nvml, m_impl->primaryPciBusId, sysUsed, sysTotal) && sysTotal > 0.0) {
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
    // heapBudget is already available headroom (other processes already deducted), only deduct this process's heapUsage
    return std::max(0.0, budgetMB - usedMB);
}

bool VulkanTelemetry::supportsVulkanVideoCodec(const QString &codec) const {
    if (!m_supportsVulkanVideo) return false;
    const QString c = codec.trimmed().toLower();
    if (c.contains(QStringLiteral("hevc")) || c.contains(QStringLiteral("h265"))) return m_supportsVkH265;
    if (c.contains(QStringLiteral("av1"))) return m_supportsVkAv1;
    if (c.contains(QStringLiteral("vp9"))) return m_supportsVkVp9;
    if (c.contains(QStringLiteral("h264")) || c.contains(QStringLiteral("avc"))) return m_supportsVkH264;
    return false;
}

QVariantMap VulkanTelemetry::snapshot() const {
    QVariantMap out;
    out[QStringLiteral("initialized")] = m_initialized;
    out[QStringLiteral("primaryGpu")] = m_primaryGpuName;
    out[QStringLiteral("driver")] = m_driverInfo;
    out[QStringLiteral("apiVersion")] = m_vulkanApiVersion;
    out[QStringLiteral("vramUsedMB")] = m_vramUsedMB;
    out[QStringLiteral("vramBudgetMB")] = m_vramBudgetMB;
    out[QStringLiteral("vramTotalMB")] = m_vramTotalMB;
    out[QStringLiteral("vramAvailableMB")] = m_vramAvailableMB;
    out[QStringLiteral("vramUsageRatio")] = vramUsageRatio();
    out[QStringLiteral("budgetTier")] = m_budgetTier;
    out[QStringLiteral("supportsVulkanVideo")] = m_supportsVulkanVideo;
    out[QStringLiteral("supportsVkVp9")] = m_supportsVkVp9;
    out[QStringLiteral("supportsNvOpticalFlow")] = m_supportsNvOpticalFlow;
    out[QStringLiteral("supportsPresentTiming")] = m_supportsPresentTiming;
    out[QStringLiteral("dp4aSupported")] = m_dp4aSupported;
    out[QStringLiteral("heavyAiAllowed")] = m_heavyAiAllowed;
    out[QStringLiteral("gpus")] = m_gpuList;
    return out;
}

} // namespace luma
