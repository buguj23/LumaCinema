#include "gpu/VulkanTelemetry.hpp"

#include "gpu/GpuDeviceIdentity.hpp"

#include <vulkan/vulkan.h>

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QMetaObject>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#ifdef Q_OS_UNIX
#include <dlfcn.h>
#endif

namespace luma {

namespace {

std::atomic<uint64_t> g_telemetryVkInstanceCreateCount{0};

struct BackgroundProbeRequest {
    uint64_t generation = 0;
    bool runCodecProbes = false;
    bool runVramProbe = false;
    bool isSoftwareRasterizer = false;
    uint32_t vendorId = 0;
    QString driverIdName;
    QByteArray deviceUuid;
    QString renderNode;
    bool isNvidia = false;
    QByteArray pciBusId;
};

struct BackgroundProbeResult {
    uint64_t generation = 0;
    bool hasCodecResult = false;
    bool v4l2DecodeAvailable = false;
    QVector<CodecProfileEntry> v4l2Profiles;
    bool nvdecAvailable = false;
    QVector<CodecProfileEntry> nvdecProfiles;
    bool vaapiAvailable = false;
    QString vaapiDriver;
    QStringList vaapiProfiles;
    QVector<CodecProfileEntry> vaapiProfileDetails;

    bool hasVramResult = false;
    bool sysVramOk = false;
    double sysVramUsedMB = 0.0;
    double sysVramTotalMB = 0.0;
};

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

    std::mutex workerMu;
    std::condition_variable workerCv;
    std::condition_variable doneCv;
    bool stopRequested = false;
    bool hasPendingRequest = false;
    BackgroundProbeRequest pendingRequest;
    bool workerBusy = false;
    uint64_t latestSubmittedGen = 0;
    uint64_t latestCompletedGen = 0;
    std::optional<BackgroundProbeResult> completedResult;
    std::thread workerThread;

    void workerLoop(VulkanTelemetry *owner) {
        for (;;) {
            BackgroundProbeRequest req;
            {
                std::unique_lock<std::mutex> lock(workerMu);
                workerCv.wait(lock, [this]() { return stopRequested || hasPendingRequest; });
                if (stopRequested) {
                    break;
                }
                req = std::move(pendingRequest);
                hasPendingRequest = false;
                workerBusy = true;
            }

            BackgroundProbeResult res;
            res.generation = req.generation;

            if (req.runCodecProbes) {
                GpuCapabilities codecCaps;
                codecCaps.isSoftwareRasterizer = req.isSoftwareRasterizer;
                codecCaps.vendorId = req.vendorId;
                codecCaps.driverIdName = req.driverIdName;
                codecCaps.deviceUuid = req.deviceUuid;
                codecCaps.renderNode = req.renderNode;
                CapabilityProbe::probeExternalCodecCaps(codecCaps);

                res.hasCodecResult = true;
                res.v4l2DecodeAvailable = codecCaps.v4l2DecodeAvailable;
                res.v4l2Profiles = std::move(codecCaps.v4l2Profiles);
                res.nvdecAvailable = codecCaps.nvdecAvailable;
                res.nvdecProfiles = std::move(codecCaps.nvdecProfiles);
                res.vaapiAvailable = codecCaps.vaapiAvailable;
                res.vaapiDriver = std::move(codecCaps.vaapiDriver);
                res.vaapiProfiles = std::move(codecCaps.vaapiProfiles);
                res.vaapiProfileDetails = std::move(codecCaps.vaapiProfileDetails);
            }

            if (req.runVramProbe) {
                double sysUsed = 0.0;
                double sysTotal = 0.0;
                res.hasVramResult = true;
                res.sysVramOk = probeSystemGpuVramMB(
                    nvml, req.isNvidia, req.vendorId, req.pciBusId, sysUsed, sysTotal);
                res.sysVramUsedMB = sysUsed;
                res.sysVramTotalMB = sysTotal;
            }

            bool shouldNotifyGui = false;
            {
                std::lock_guard<std::mutex> lock(workerMu);
                workerBusy = false;
                if (!stopRequested) {
                    if (completedResult.has_value() && completedResult->generation == res.generation) {
                        if (res.hasCodecResult) {
                            completedResult->hasCodecResult = true;
                            completedResult->v4l2DecodeAvailable = res.v4l2DecodeAvailable;
                            completedResult->v4l2Profiles = std::move(res.v4l2Profiles);
                            completedResult->nvdecAvailable = res.nvdecAvailable;
                            completedResult->nvdecProfiles = std::move(res.nvdecProfiles);
                            completedResult->vaapiAvailable = res.vaapiAvailable;
                            completedResult->vaapiDriver = std::move(res.vaapiDriver);
                            completedResult->vaapiProfiles = std::move(res.vaapiProfiles);
                            completedResult->vaapiProfileDetails = std::move(res.vaapiProfileDetails);
                        }
                        if (res.hasVramResult) {
                            completedResult->hasVramResult = true;
                            completedResult->sysVramOk = res.sysVramOk;
                            completedResult->sysVramUsedMB = res.sysVramUsedMB;
                            completedResult->sysVramTotalMB = res.sysVramTotalMB;
                        }
                    } else if (!completedResult.has_value() || res.generation >= completedResult->generation) {
                        completedResult = std::move(res);
                    }
                    latestCompletedGen = std::max(latestCompletedGen, req.generation);
                    shouldNotifyGui = true;
                }
                doneCv.notify_all();
            }

            if (shouldNotifyGui) {
                QMetaObject::invokeMethod(
                    owner,
                    [owner]() { owner->applyCompletedBackgroundProbes(); },
                    Qt::QueuedConnection);
            }
        }

        // Always tear down NVML on the worker thread that initialized it.
        nvml.reset();
    }
};

VulkanTelemetry::VulkanTelemetry(QObject *parent)
    : QObject(parent), m_impl(new Impl) {
    // Intentionally lazy so idle library browsing avoids loading Vulkan ICDs or waking laptop dGPUs.
}

VulkanTelemetry::~VulkanTelemetry() {
    shutdownWorker();
    if (m_impl) {
        if (m_impl->instance != VK_NULL_HANDLE) {
            vkDestroyInstance(m_impl->instance, nullptr);
            m_impl->instance = VK_NULL_HANDLE;
        }
        delete m_impl;
        m_impl = nullptr;
    }
}

uint64_t VulkanTelemetry::vulkanInstanceCreateCount() {
    return g_telemetryVkInstanceCreateCount.load(std::memory_order_relaxed);
}

void VulkanTelemetry::adoptVulkanInstance(VkInstance_T *instance) {
    if (!m_impl || instance == nullptr || m_impl->instance == instance) {
        return;
    }
    if (m_impl->instance != VK_NULL_HANDLE) {
        vkDestroyInstance(m_impl->instance, nullptr);
    }
    m_impl->instance = instance;
    m_impl->primaryDevice = VK_NULL_HANDLE;
}

void VulkanTelemetry::shutdownWorker() {
    if (!m_impl) return;
    {
        std::lock_guard<std::mutex> lock(m_impl->workerMu);
        m_impl->stopRequested = true;
        m_impl->hasPendingRequest = false;
        m_impl->completedResult.reset();
    }
    m_impl->workerCv.notify_all();
    m_impl->doneCv.notify_all();
    if (m_impl->workerThread.joinable()) {
        m_impl->workerThread.join();
    }
}

void VulkanTelemetry::waitForPendingProbes(int timeoutMs) {
    if (!m_impl) return;
    {
        std::unique_lock<std::mutex> lock(m_impl->workerMu);
        auto isDone = [this]() {
            return m_impl->stopRequested
                   || (!m_impl->hasPendingRequest && !m_impl->workerBusy
                       && m_impl->latestCompletedGen >= m_impl->latestSubmittedGen);
        };
        if (timeoutMs > 0) {
            m_impl->doneCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), isDone);
        } else {
            m_impl->doneCv.wait(lock, isDone);
        }
    }
    applyCompletedBackgroundProbes();
}

void VulkanTelemetry::updateVaapiDriverHint() {
    // Zero-fork LNX-14 Intel iHD free-driver check using CapabilityProbe's dlopen(libva.so.2) results!
    m_vaapiDriverHint.clear();
    if (isIntelPrimary() && m_gpuCaps.vaapiAvailable
        && m_gpuCaps.vaapiDriver.contains(QStringLiteral("iHD"), Qt::CaseInsensitive)
        && !m_gpuCaps.vaapiProfiles.contains(QStringLiteral("AV1Profile0"))) {
        m_vaapiDriverHint = QStringLiteral("检测到 Intel iHD 驱动未暴露 AV1 硬解（Debian/Ubuntu 需安装 intel-media-va-driver-non-free）");
    }
}

void VulkanTelemetry::updateVramDerivedState() {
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
    updateVaapiDriverHint();
}

bool VulkanTelemetry::ensureVulkanInstance() {
    if (!m_impl) return false;
    if (m_impl->instance != VK_NULL_HANDLE) {
        return true;
    }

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
    g_telemetryVkInstanceCreateCount.fetch_add(1, std::memory_order_relaxed);
    if (vkCreateInstance(&ci, nullptr, &m_impl->instance) != VK_SUCCESS || m_impl->instance == VK_NULL_HANDLE) {
        m_impl->instance = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

void VulkanTelemetry::selectActivePhysicalDevice() {
    if (!m_impl) return;
    m_impl->primaryDevice = VK_NULL_HANDLE;
    m_impl->hasMemoryBudgetExt = false;
    m_impl->primaryPciBusId.clear();
    m_gpuList.clear();

    if (m_impl->instance == VK_NULL_HANDLE) {
        return;
    }

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(m_impl->instance, &count, nullptr);
    if (count == 0) return;

    std::vector<VkPhysicalDevice> devs(count);
    vkEnumeratePhysicalDevices(m_impl->instance, &count, devs.data());

    const bool hasPreferredUuid = CapabilityProbe::isNonZeroUuid(m_preferredUuid);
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
        for (const auto &e : exts) {
            if (std::strcmp(e.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0) hasMemBudget = true;
            if (std::strcmp(e.extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME) == 0) hasPciBus = true;
        }

        VkPhysicalDeviceIDProperties idProps{};
        idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;

        VkPhysicalDeviceDriverProperties driverProps{};
        driverProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        driverProps.pNext = &idProps;

        VkPhysicalDeviceProperties2 props2{};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &driverProps;
        vkGetPhysicalDeviceProperties2(dev, &props2);

        const auto &p = props2.properties;
        const QByteArray uuid(reinterpret_cast<const char *>(idProps.deviceUUID), VK_UUID_SIZE);
        const bool devHasUuid = CapabilityProbe::isNonZeroUuid(uuid);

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
        else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU) score += 300;
        else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) score += 50;

        // Authoritative GPU identity matching (968e90d):
        // - All-zero UUIDs NEVER match.
        // - When a non-zero preferred UUID is specified and conflicts with a device's non-zero UUID,
        //   identical vendor/device IDs must NEVER override the UUID conflict!
        if (hasPreferredUuid && devHasUuid && uuid == m_preferredUuid) {
            score += 20000;
        } else if (hasPreferredUuid && devHasUuid && uuid != m_preferredUuid) {
            // Explicit identity conflict: do not award vendor/device bonus.
        } else if (m_preferredVendorId != 0 && p.vendorID == m_preferredVendorId
                   && (m_preferredDeviceId == 0 || p.deviceID == m_preferredDeviceId)) {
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

bool VulkanTelemetry::refreshVulkanVram(bool preserveSystemFallback) {
    if (!m_impl || m_impl->primaryDevice == VK_NULL_HANDLE) {
        return false;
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

    const double vkTotalMB = static_cast<double>(totalBytes) / (1024.0 * 1024.0);
    double vkBudgetMB = vkTotalMB;
    double vkUsedMB = 0.0;
    if (m_impl->hasMemoryBudgetExt && budgetBytes > 0) {
        vkBudgetMB = static_cast<double>(budgetBytes) / (1024.0 * 1024.0);
        vkUsedMB = static_cast<double>(usageBytes) / (1024.0 * 1024.0);
    }

    if (vkTotalMB >= 1.0 || !preserveSystemFallback) {
        m_vramTotalMB = vkTotalMB;
    }
    if (vkBudgetMB >= 1.0 || !preserveSystemFallback) {
        m_vramBudgetMB = vkBudgetMB;
    }

    const bool needsSystemVram = (vkUsedMB < 1.0);
    if (!needsSystemVram) {
        m_vramUsedMB = vkUsedMB;
        m_usedIsSystemWide = false;
    } else if (!preserveSystemFallback) {
        m_vramUsedMB = vkUsedMB;
        m_usedIsSystemWide = false;
    }

    updateVramDerivedState();
    return needsSystemVram;
}

void VulkanTelemetry::enqueueBackgroundProbe(bool runCodecProbes, bool runVramProbe) {
    if (!m_impl || (!runCodecProbes && !runVramProbe)) {
        return;
    }

    BackgroundProbeRequest req;
    req.generation = m_probeGeneration;
    req.runCodecProbes = runCodecProbes;
    req.runVramProbe = runVramProbe;
    req.isSoftwareRasterizer = m_gpuCaps.isSoftwareRasterizer;
    req.vendorId = m_primaryVendorId;
    req.driverIdName = m_gpuCaps.driverIdName;
    req.deviceUuid = m_gpuCaps.deviceUuid;
    req.renderNode = m_gpuCaps.renderNode;
    req.isNvidia = isNvidiaPrimary();
    req.pciBusId = m_impl->primaryPciBusId;

    {
        std::lock_guard<std::mutex> lock(m_impl->workerMu);
        if (m_impl->stopRequested) {
            return;
        }
        if (!m_impl->workerThread.joinable()) {
            m_impl->workerThread = std::thread([impl = m_impl, owner = this]() {
                impl->workerLoop(owner);
            });
        }
        if (m_impl->hasPendingRequest && m_impl->pendingRequest.generation == req.generation) {
            req.runCodecProbes = req.runCodecProbes || m_impl->pendingRequest.runCodecProbes;
            req.runVramProbe = req.runVramProbe || m_impl->pendingRequest.runVramProbe;
        }
        m_impl->pendingRequest = std::move(req);
        m_impl->hasPendingRequest = true;
        m_impl->latestSubmittedGen = m_probeGeneration;
    }
    m_impl->workerCv.notify_one();
}

void VulkanTelemetry::applyCompletedBackgroundProbes() {
    if (!m_impl) return;
    std::optional<BackgroundProbeResult> res;
    {
        std::lock_guard<std::mutex> lock(m_impl->workerMu);
        if (!m_impl->completedResult.has_value()) {
            return;
        }
        res = std::move(m_impl->completedResult);
        m_impl->completedResult.reset();
    }

    if (!res.has_value() || res->generation != m_probeGeneration) {
        return;
    }

    bool changed = false;
    if (res->hasCodecResult) {
        m_gpuCaps.v4l2DecodeAvailable = res->v4l2DecodeAvailable;
        m_gpuCaps.v4l2Profiles = std::move(res->v4l2Profiles);
        m_gpuCaps.nvdecAvailable = res->nvdecAvailable;
        m_gpuCaps.nvdecProfiles = std::move(res->nvdecProfiles);
        m_gpuCaps.vaapiAvailable = res->vaapiAvailable;
        m_gpuCaps.vaapiDriver = std::move(res->vaapiDriver);
        m_gpuCaps.vaapiProfiles = std::move(res->vaapiProfiles);
        m_gpuCaps.vaapiProfileDetails = std::move(res->vaapiProfileDetails);
        updateVaapiDriverHint();
        changed = true;
    }

    if (res->hasVramResult && res->sysVramOk && res->sysVramTotalMB > 0.0
        && (m_vramUsedMB < 1.0 || m_usedIsSystemWide)) {
        m_vramUsedMB = res->sysVramUsedMB;
        m_usedIsSystemWide = true;
        if (m_vramTotalMB < 1.0) m_vramTotalMB = res->sysVramTotalMB;
        if (m_vramBudgetMB < 1.0) m_vramBudgetMB = res->sysVramTotalMB;
        updateVramDerivedState();
        changed = true;
    }

    if (changed) {
        emit telemetryChanged();
    }
}

void VulkanTelemetry::ensureInitialized() {
    if (m_initialized) return;
    m_initialized = true;

    const bool hasInstance = ensureVulkanInstance();
    if (hasInstance) {
        selectActivePhysicalDevice();
    }

    GpuCapabilities probed;
    if (hasInstance && m_impl && m_impl->primaryDevice != VK_NULL_HANDLE) {
        probed = CapabilityProbe::probeGpu(
            m_preferredVendorId, m_preferredDeviceId, m_preferredUuid,
            QStringLiteral("vulkan"), QStringLiteral("unified_scenegraph"),
            m_impl->instance, m_impl->primaryDevice,
            /*includeExternalCodecProbes=*/false);
    } else {
        probed.rhiBackend = QStringLiteral("vulkan");
        probed.renderPath = QStringLiteral("unified_scenegraph");
        probed.vulkanDevice = QStringLiteral("none");
        probed.vulkanDeviceType = QStringLiteral("none");
        probed.isSoftwareRasterizer = true;
    }

    applyProbedCapabilities(probed);
    ++m_probeGeneration;
    const bool needsSystemVram = refreshVulkanVram(/*preserveSystemFallback=*/false);
    enqueueBackgroundProbe(/*runCodecProbes=*/true, /*runVramProbe=*/needsSystemVram);
    emit telemetryChanged();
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
        const QString prevRhiBackend = m_gpuCaps.rhiBackend;
        const QString prevRenderPath = m_gpuCaps.renderPath;

        const bool hasInstance = ensureVulkanInstance();
        if (hasInstance) {
            selectActivePhysicalDevice();
        }

        GpuCapabilities probed;
        if (hasInstance && m_impl && m_impl->primaryDevice != VK_NULL_HANDLE) {
            probed = CapabilityProbe::probeGpu(
                m_preferredVendorId, m_preferredDeviceId, m_preferredUuid,
                prevRhiBackend, prevRenderPath,
                m_impl->instance, m_impl->primaryDevice,
                /*includeExternalCodecProbes=*/false);
        } else {
            probed.rhiBackend = prevRhiBackend;
            probed.renderPath = prevRenderPath;
            probed.vulkanDevice = QStringLiteral("none");
            probed.vulkanDeviceType = QStringLiteral("none");
            probed.isSoftwareRasterizer = true;
        }

        applyProbedCapabilities(probed);
        ++m_probeGeneration;
        const bool needsSystemVram = refreshVulkanVram(/*preserveSystemFallback=*/false);
        enqueueBackgroundProbe(/*runCodecProbes=*/true, /*runVramProbe=*/needsSystemVram);
        emit telemetryChanged();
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

    const bool needsSystemVram = refreshVulkanVram(/*preserveSystemFallback=*/true);
    if (needsSystemVram) {
        enqueueBackgroundProbe(/*runCodecProbes=*/false, /*runVramProbe=*/true);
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
