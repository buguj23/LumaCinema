#include "gpu/VulkanTelemetry.hpp"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace luma {

struct VulkanTelemetry::Impl {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice primaryDevice = VK_NULL_HANDLE;
    bool hasMemoryBudgetExt = false;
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
    appInfo.applicationVersion = VK_MAKE_VERSION(0, 2, 1);
    appInfo.pEngineName = "LumaEngine";
    appInfo.engineVersion = VK_MAKE_VERSION(0, 2, 1);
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

                uint32_t extCount = 0;
                vkEnumerateDeviceExtensionProperties(dev, nullptr, &extCount, nullptr);
                std::vector<VkExtensionProperties> exts(extCount);
                vkEnumerateDeviceExtensionProperties(dev, nullptr, &extCount, exts.data());

                bool hasMemBudget = false;
                bool hasVkVideo = false;
                for (const auto &e : exts) {
                    if (std::strcmp(e.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0) hasMemBudget = true;
                    if (std::strcmp(e.extensionName, "VK_KHR_video_decode_queue") == 0) hasVkVideo = true;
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
                entry[QStringLiteral("memoryBudget")] = hasMemBudget;
                m_gpuList.append(entry);

                if (score > bestScore) {
                    bestScore = score;
                    bestDevice = dev;
                    m_primaryGpuName = QString::fromUtf8(p.deviceName);
                    m_driverInfo = entry[QStringLiteral("driver")].toString();
                    m_vulkanApiVersion = apiStr;
                    m_supportsVulkanVideo = hasVkVideo;
                    m_impl->hasMemoryBudgetExt = hasMemBudget;
                }
            }
            m_impl->primaryDevice = bestDevice;
        }
    } else {
        m_primaryGpuName = QStringLiteral("Vulkan Unavailable");
    }

    refresh();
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

    const double freeMB = std::max(0.0, m_vramBudgetMB - m_vramUsedMB);
    if (freeMB >= 3500.0) {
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

QVariantMap VulkanTelemetry::snapshot() const {
    QVariantMap out;
    out[QStringLiteral("initialized")] = m_initialized;
    out[QStringLiteral("primaryGpu")] = m_primaryGpuName;
    out[QStringLiteral("driver")] = m_driverInfo;
    out[QStringLiteral("apiVersion")] = m_vulkanApiVersion;
    out[QStringLiteral("vramUsedMB")] = m_vramUsedMB;
    out[QStringLiteral("vramBudgetMB")] = m_vramBudgetMB;
    out[QStringLiteral("vramTotalMB")] = m_vramTotalMB;
    out[QStringLiteral("vramUsageRatio")] = vramUsageRatio();
    out[QStringLiteral("budgetTier")] = m_budgetTier;
    out[QStringLiteral("supportsVulkanVideo")] = m_supportsVulkanVideo;
    out[QStringLiteral("heavyAiAllowed")] = m_heavyAiAllowed;
    out[QStringLiteral("gpus")] = m_gpuList;
    return out;
}

} // namespace luma
