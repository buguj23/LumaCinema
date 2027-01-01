#include "NativeVulkanContext.hpp"

#include <QDebug>
#include <QQuickGraphicsDevice>
#include <QQuickWindow>
#include <QVersionNumber>
#include <array>
#include <cstring>
#include <vector>

namespace luma {

namespace {
constexpr const char *kExtVideoDecodeH264 = "VK_KHR_video_decode_h264";
constexpr const char *kExtVideoDecodeH265 = "VK_KHR_video_decode_h265";
constexpr const char *kExtVideoDecodeAv1  = "VK_KHR_video_decode_av1";
constexpr const char *kExtVideoDecodeVp9  = "VK_KHR_video_decode_vp9";

int physicalDeviceRank(VkPhysicalDeviceType type) {
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return 4;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 3;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return 2;
    case VK_PHYSICAL_DEVICE_TYPE_OTHER:          return 1;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            return 0;
    default:                                     return -1;
    }
}

bool deviceHasExtension(const std::vector<VkExtensionProperties> &exts, const char *name) {
    for (const auto &ext : exts) {
        if (std::strcmp(ext.extensionName, name) == 0) return true;
    }
    return false;
}
} // namespace

void NativeVulkanFeatureChain::relink() {
    features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    features2.pNext = nullptr;
    void **tail = &features2.pNext;
    auto append = [&](auto &node) {
        node.pNext = nullptr;
        *tail = &node;
        tail = &node.pNext;
    };
    if (hasVk11) {
        vk11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        append(vk11);
    }
    if (hasVk12) {
        vk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        append(vk12);
    }
    if (hasVk13) {
        vk13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        append(vk13);
    }
#ifdef VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME
    if (hasDotProductKhr && !hasVk13) {
        dotProductKhr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES_KHR;
        append(dotProductKhr);
    }
#endif
#ifdef VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME
    if (hasVideoMaint1) {
        videoMaint1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR;
        append(videoMaint1);
    }
#endif
#ifdef VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME
    if (hasVideoMaint2) {
        videoMaint2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_2_FEATURES_KHR;
        append(videoMaint2);
    }
#endif
}

void NativeVulkanFeatureChain::copyFrom(const VkPhysicalDeviceFeatures2 *source,
                                        const VkPhysicalDeviceFeatures2 *fallback) {
    *this = NativeVulkanFeatureChain{};
    if (source) {
        features2.features = source->features;
    } else if (fallback) {
        features2.features = fallback->features;
    }
    auto ingest = [&](const VkPhysicalDeviceFeatures2 *chain, bool overwrite) {
        if (!chain) return;
        for (const auto *node = static_cast<const VkBaseInStructure *>(chain->pNext);
             node != nullptr;
             node = node->pNext) {
            switch (node->sType) {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES:
                if (!hasVk11 || overwrite) {
                    vk11 = *reinterpret_cast<const VkPhysicalDeviceVulkan11Features *>(node);
                    vk11.pNext = nullptr;
                    hasVk11 = true;
                }
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES:
                if (!hasVk12 || overwrite) {
                    vk12 = *reinterpret_cast<const VkPhysicalDeviceVulkan12Features *>(node);
                    vk12.pNext = nullptr;
                    hasVk12 = true;
                }
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
                if (!hasVk13 || overwrite) {
                    vk13 = *reinterpret_cast<const VkPhysicalDeviceVulkan13Features *>(node);
                    vk13.pNext = nullptr;
                    hasVk13 = true;
                }
                break;
#ifdef VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES_KHR:
                if (!hasDotProductKhr || overwrite) {
                    dotProductKhr = *reinterpret_cast<const VkPhysicalDeviceShaderIntegerDotProductFeaturesKHR *>(node);
                    dotProductKhr.pNext = nullptr;
                    hasDotProductKhr = true;
                }
                break;
#endif
#ifdef VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR:
                if (!hasVideoMaint1 || overwrite) {
                    videoMaint1 = *reinterpret_cast<const VkPhysicalDeviceVideoMaintenance1FeaturesKHR *>(node);
                    videoMaint1.pNext = nullptr;
                    hasVideoMaint1 = true;
                }
                break;
#endif
#ifdef VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_2_FEATURES_KHR:
                if (!hasVideoMaint2 || overwrite) {
                    videoMaint2 = *reinterpret_cast<const VkPhysicalDeviceVideoMaintenance2FeaturesKHR *>(node);
                    videoMaint2.pNext = nullptr;
                    hasVideoMaint2 = true;
                }
                break;
#endif
            default:
                break;
            }
        }
    };
    ingest(source, true);
    ingest(fallback, false);
#ifdef VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME
    if (hasVk13 && hasDotProductKhr) {
        if (dotProductKhr.shaderIntegerDotProduct == VK_TRUE) {
            vk13.shaderIntegerDotProduct = VK_TRUE;
        }
        hasDotProductKhr = false;
    }
#endif
    relink();
}

uint32_t NativeVulkanContext::clampQueueFamilyCount(VkQueueFlags flags, uint32_t reportedCount, uint32_t requestedCount) {
    if (reportedCount == 0 || requestedCount == 0) return 0;
#ifdef VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME
    if ((flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) != 0) {
        // pl_vulkan creates logical devices with pl_vulkan_params::queue_count = 1.
        // Clamp video decode queue family count to 1 so FFmpeg never indexes past created queues.
        return 1;
    }
#else
    (void)flags;
#endif
    return std::min(reportedCount, requestedCount);
}

uint32_t NativeVulkanContext::videoDecodeOpForExtension(const char *extensionName) {
    if (!extensionName) return 0;
    if (std::strcmp(extensionName, kExtVideoDecodeH264) == 0) return kVideoDecodeOpH264;
    if (std::strcmp(extensionName, kExtVideoDecodeH265) == 0) return kVideoDecodeOpH265;
    if (std::strcmp(extensionName, kExtVideoDecodeAv1) == 0) return kVideoDecodeOpAv1;
    if (std::strcmp(extensionName, kExtVideoDecodeVp9) == 0) return kVideoDecodeOpVp9;
    return 0;
}

bool NativeVulkanContext::isLogicalDp4aEnabled(const VkPhysicalDeviceFeatures2 *features) {
    if (!features) return false;
    for (const auto *node = static_cast<const VkBaseInStructure *>(features->pNext);
         node != nullptr;
         node = node->pNext) {
        if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) {
            const auto *vk13 = reinterpret_cast<const VkPhysicalDeviceVulkan13Features *>(node);
            if (vk13->shaderIntegerDotProduct == VK_TRUE) return true;
        }
#ifdef VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME
        if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES_KHR) {
            const auto *dp4a = reinterpret_cast<const VkPhysicalDeviceShaderIntegerDotProductFeaturesKHR *>(node);
            if (dp4a->shaderIntegerDotProduct == VK_TRUE) return true;
        }
#endif
    }
    return false;
}

NativeVulkanContext::NativeVulkanContext() {
    pl_log_params parameters{};
    parameters.log_cb = logMessage;
    parameters.log_priv = this;
    parameters.log_level = PL_LOG_WARN;
    m_log = pl_log_create(PL_API_VER, &parameters);
}

NativeVulkanContext::~NativeVulkanContext() {
    if (m_vulkan) pl_vulkan_destroy(&m_vulkan);
    if (m_log) pl_log_destroy(&m_log);
}

bool NativeVulkanContext::fail(const QString &reason) {
    std::lock_guard lock(m_errorMutex);
    m_error = reason.left(512);
    return false;
}

QString NativeVulkanContext::error() const {
    std::lock_guard lock(m_errorMutex);
    return m_error;
}

void NativeVulkanContext::logMessage(void *opaque, pl_log_level level, const char *message) {
    if (level <= PL_LOG_ERR) static_cast<NativeVulkanContext *>(opaque)->fail(QString::fromUtf8(message).left(512));
}

bool NativeVulkanContext::ready() const {
    return m_prepared.load(std::memory_order_acquire) && !m_deviceLost.load(std::memory_order_acquire);
}

void NativeVulkanContext::markDeviceLost(const QString &reason) {
    fail(reason);
    m_deviceLost.store(true, std::memory_order_release);
}

bool NativeVulkanContext::prepareForWindow(QQuickWindow *window, const QByteArrayList &optionalExtensions) {
    if (ready()) return m_window == window || fail(QStringLiteral("Native Vulkan context is dedicated to another window"));
    if (!window || window->isSceneGraphInitialized())
        return fail(QStringLiteral("Native Vulkan device must be installed before scenegraph initialization"));
    if (m_deviceLost.load(std::memory_order_acquire))
        return fail(QStringLiteral("Native Vulkan device loss requires a new window/session"));
    if (m_attempted) return fail(QStringLiteral("Native Vulkan initialization already failed; create a new window/context"));
    m_attempted = true;
    // Request Vulkan 1.3 for FFmpeg AV_HWDEVICE_TYPE_VULKAN zero-copy video decode;
    // fall back cleanly to 1.2 on drivers that do not yet expose Vulkan 1.3.
    m_instance.setApiVersion(QVersionNumber(1, 3));
    if (!m_instance.create()) {
        m_instance.setApiVersion(QVersionNumber(1, 2));
        if (!m_instance.create())
            return fail(QStringLiteral("Qt platform Vulkan instance creation failed (%1)").arg(m_instance.errorCode()));
    }
    m_instanceExtensions = m_instance.extensions();
    window->setVulkanInstance(&m_instance);
    m_window = window;
    window->create();
    auto detachOnFailure = [this, window]() {
        if (window && window->vulkanInstance() == &m_instance) {
            window->destroy();
            window->setVulkanInstance(nullptr);
        }
        m_window = nullptr;
        if (m_vulkan) pl_vulkan_destroy(&m_vulkan);
        m_instance.destroy();
    };
    const VkSurfaceKHR surface = QVulkanInstance::surfaceForWindow(window);
    if (surface == VK_NULL_HANDLE) {
        detachOnFailure();
        return fail(QStringLiteral("Qt platform Vulkan surface unavailable"));
    }
    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(m_instance.vkInstance(), &count, nullptr) != VK_SUCCESS || count == 0 || count > 64) {
        detachOnFailure();
        return fail(QStringLiteral("Native Vulkan physical device enumeration failed"));
    }
    std::vector<VkPhysicalDevice> devices(count);
    if (vkEnumeratePhysicalDevices(m_instance.vkInstance(), &count, devices.data()) != VK_SUCCESS) {
        detachOnFailure();
        return fail(QStringLiteral("Native Vulkan physical device enumeration changed"));
    }
    bool onlySoftware = true;
    VkPhysicalDevice probeDevice = VK_NULL_HANDLE;
    uint32_t probeApiVersion = VK_API_VERSION_1_2;
    int bestRank = -1;
    for (const auto device : devices) {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(device, &properties);
        if (properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) onlySoftware = false;
        const int rank = physicalDeviceRank(properties.deviceType);
        if (rank > bestRank) {
            bestRank = rank;
            probeDevice = device;
            probeApiVersion = properties.apiVersion;
        }
    }
    std::vector<VkExtensionProperties> probeExtensions;
    if (probeDevice != VK_NULL_HANDLE) {
        uint32_t extCount = 0;
        if (vkEnumerateDeviceExtensionProperties(probeDevice, nullptr, &extCount, nullptr) == VK_SUCCESS && extCount > 0) {
            probeExtensions.resize(extCount);
            if (vkEnumerateDeviceExtensionProperties(probeDevice, nullptr, &extCount, probeExtensions.data()) != VK_SUCCESS) {
                probeExtensions.clear();
            }
        }
    }
    QByteArrayList requestedExtensions = optionalExtensions;
    static const char *const kOptionalNativeExtensions[] = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
        VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
#ifdef VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME
        VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
#endif
#ifdef VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME
        VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
#endif
#ifdef VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME
        VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
#endif
#ifdef VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME
        VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
#endif
#ifdef VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME
        VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME,
#endif
#ifdef VK_KHR_VIDEO_QUEUE_EXTENSION_NAME
        VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
#endif
#ifdef VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME
        VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
#endif
#ifdef VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME
        VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME,
#endif
#ifdef VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME
        VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME,
#endif
        kExtVideoDecodeH264,
        kExtVideoDecodeH265,
        kExtVideoDecodeAv1,
        kExtVideoDecodeVp9,
    };
    for (const char *ext : kOptionalNativeExtensions) {
        const QByteArray name(ext);
        if (!requestedExtensions.contains(name)) requestedExtensions.append(name);
    }
    std::vector<const char *> extensions;
    extensions.reserve(static_cast<size_t>(requestedExtensions.size()));
    for (const auto &extension : requestedExtensions) extensions.push_back(extension.constData());

    const bool instHas13 = (m_instance.apiVersion() >= QVersionNumber(1, 3));
    const bool probeHas13 = instHas13 && (probeApiVersion >= VK_API_VERSION_1_3);
    m_featureChain = NativeVulkanFeatureChain{};
    m_featureChain.hasVk11 = true;
    m_featureChain.vk11.samplerYcbcrConversion = VK_TRUE;
    m_featureChain.hasVk12 = true;
    m_featureChain.vk12.timelineSemaphore = VK_TRUE;
    m_featureChain.vk12.vulkanMemoryModel = VK_TRUE;
    m_featureChain.vk12.hostQueryReset = VK_TRUE;
    if (probeHas13) {
        m_featureChain.hasVk13 = true;
        m_featureChain.vk13.synchronization2 = VK_TRUE;
        m_featureChain.vk13.shaderIntegerDotProduct = VK_TRUE;
    }
#ifdef VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME
    else if (deviceHasExtension(probeExtensions, VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME)) {
        m_featureChain.hasDotProductKhr = true;
        m_featureChain.dotProductKhr.shaderIntegerDotProduct = VK_TRUE;
    }
#endif
#ifdef VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME
    if (deviceHasExtension(probeExtensions, VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME)) {
        m_featureChain.hasVideoMaint1 = true;
        m_featureChain.videoMaint1.videoMaintenance1 = VK_TRUE;
    }
#endif
#ifdef VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME
    if (deviceHasExtension(probeExtensions, VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME)) {
        m_featureChain.hasVideoMaint2 = true;
        m_featureChain.videoMaint2.videoMaintenance2 = VK_TRUE;
    }
#endif
    m_featureChain.relink();

    pl_vulkan_params parameters = pl_vulkan_default_params;
    parameters.instance = m_instance.vkInstance();
    parameters.surface = surface;
    parameters.allow_software = onlySoftware;
    parameters.async_compute = false;
    parameters.async_transfer = false;
    parameters.queue_count = 1;
#ifdef VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME
    // Enable hardware video decode queue families alongside graphics so FFmpeg
    // AV_HWDEVICE_TYPE_VULKAN can decode zero-copy directly onto this VkDevice.
    parameters.extra_queues = VK_QUEUE_VIDEO_DECODE_BIT_KHR;
#endif
    parameters.opt_extensions = extensions.data();
    parameters.num_opt_extensions = static_cast<int>(extensions.size());
    parameters.features = &m_featureChain.features2;
    m_vulkan = pl_vulkan_create(m_log, &parameters);
    if (!m_vulkan) {
        const QString err = error();
        detachOnFailure();
        return fail(QStringLiteral("Native libplacebo Vulkan device creation failed: %1").arg(err));
    }
    if (m_vulkan->features) {
        m_featureChain.copyFrom(m_vulkan->features);
    }
    m_apiVersion = m_vulkan->api_version;
    m_dmaBufImportSupported = m_vulkan->gpu && (m_vulkan->gpu->import_caps.tex & PL_HANDLE_DMA_BUF) != 0;
    m_drmFormatModifierSupported = false;
    bool hasVideoQueueExt = false;
    bool hasVideoDecodeQueueExt = false;
    uint32_t enabledCodecExtMask = 0;
    m_enabledVideoDecodeExtensions.clear();
    m_supportedVideoDecodeOps = 0;
    for (int index = 0; index < m_vulkan->num_extensions; ++index) {
        const char *ext = m_vulkan->extensions[index];
        if (std::strcmp(ext, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) == 0) {
            m_drmFormatModifierSupported = true;
        }
#ifdef VK_KHR_VIDEO_QUEUE_EXTENSION_NAME
        if (std::strcmp(ext, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME) == 0) {
            hasVideoQueueExt = true;
        }
#endif
#ifdef VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME
        if (std::strcmp(ext, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME) == 0) {
            hasVideoDecodeQueueExt = true;
        }
#endif
        const uint32_t codecOp = videoDecodeOpForExtension(ext);
        if (codecOp != 0) {
            enabledCodecExtMask |= codecOp;
            const QByteArray extName(ext);
            if (!m_enabledVideoDecodeExtensions.contains(extName)) {
                m_enabledVideoDecodeExtensions.append(extName);
            }
        }
    }
    // Derive DP4a strictly from logical VkDevice feature enablement rather than
    // physical-only queries or extension presence alone.
    m_dp4aSupported = isLogicalDp4aEnabled(m_vulkan->features);
    vkGetDeviceQueue(m_vulkan->device, m_vulkan->queue_graphics.index, 0, &m_queue);
    if (m_queue == VK_NULL_HANDLE) {
        detachOnFailure();
        return fail(QStringLiteral("Native Vulkan graphics queue unavailable"));
    }
    VkPhysicalDeviceIDProperties identity{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    properties.pNext = &identity;
    vkGetPhysicalDeviceProperties2(m_vulkan->phys_device, &properties);
    m_deviceName = QString::fromUtf8(properties.properties.deviceName);
    m_deviceUuid = QByteArray(reinterpret_cast<const char *>(identity.deviceUUID), VK_UUID_SIZE);
    m_deviceType = properties.properties.deviceType;
    m_vendorId = properties.properties.vendorID;

    // Enumerate queue families that pl_vulkan enabled on this VkDevice (graphics/compute/transfer
    // plus any VK_QUEUE_VIDEO_DECODE_BIT_KHR families enabled via extra_queues).
    m_queueFamilies.clear();
    uint32_t qfCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties2(m_vulkan->phys_device, &qfCount, nullptr);
    bool hasVideoDecodeQueue = false;
    uint32_t queueVideoCodecOps = 0;
    if (qfCount > 0 && qfCount <= 64) {
        std::vector<VkQueueFamilyProperties2> qfProps(qfCount, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2});
#ifdef VK_KHR_VIDEO_QUEUE_EXTENSION_NAME
        std::vector<VkQueueFamilyVideoPropertiesKHR> videoProps(qfCount, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR});
        if (hasVideoQueueExt) {
            for (uint32_t i = 0; i < qfCount; ++i) qfProps[i].pNext = &videoProps[i];
        }
#endif
        vkGetPhysicalDeviceQueueFamilyProperties2(m_vulkan->phys_device, &qfCount, qfProps.data());
        auto addFamily = [&](uint32_t idx, uint32_t cnt) {
            if (idx >= qfCount || cnt == 0) return;
            for (const auto &existing : m_queueFamilies) {
                if (existing.index == idx) return;
            }
            const auto &famProps = qfProps[idx].queueFamilyProperties;
            const uint32_t clampedCount = clampQueueFamilyCount(famProps.queueFlags, famProps.queueCount, cnt);
            if (clampedCount == 0) return;
            NativeVulkanQueueFamilyInfo info;
            info.index = idx;
            info.count = clampedCount;
            info.flags = famProps.queueFlags;
#ifdef VK_KHR_VIDEO_QUEUE_EXTENSION_NAME
            if (hasVideoQueueExt) info.videoCodecOps = static_cast<uint32_t>(videoProps[idx].videoCodecOperations);
#endif
            m_queueFamilies.push_back(info);
        };
        addFamily(m_vulkan->queue_graphics.index, m_vulkan->queue_graphics.count);
        if (m_vulkan->queue_compute.count > 0) addFamily(m_vulkan->queue_compute.index, m_vulkan->queue_compute.count);
        if (m_vulkan->queue_transfer.count > 0) addFamily(m_vulkan->queue_transfer.index, m_vulkan->queue_transfer.count);
#ifdef VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME
        for (uint32_t i = 0; i < qfCount; ++i) {
            const auto &props = qfProps[i].queueFamilyProperties;
            if ((props.queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) != 0 && props.queueCount > 0) {
                addFamily(i, 1);
                hasVideoDecodeQueue = true;
                if (hasVideoQueueExt) {
                    queueVideoCodecOps |= static_cast<uint32_t>(videoProps[i].videoCodecOperations);
                }
            }
        }
#endif
    }
    m_supportedVideoDecodeOps = queueVideoCodecOps & enabledCodecExtMask;
    m_vulkanVideoDecodeSupported = hardwareDevice() && instHas13
        && m_apiVersion >= VK_API_VERSION_1_3
        && hasVideoQueueExt && hasVideoDecodeQueueExt && hasVideoDecodeQueue
        && m_supportedVideoDecodeOps != 0;
    qInfo().noquote() << "[LumaCinema NativeVulkan]" << m_deviceName
                      << "api=" << VK_VERSION_MAJOR(m_apiVersion) << "." << VK_VERSION_MINOR(m_apiVersion)
                      << "vkVideo=" << m_vulkanVideoDecodeSupported
                      << "vkVideoOps=" << Qt::hex << m_supportedVideoDecodeOps << Qt::dec
                      << "dp4a=" << m_dp4aSupported
                      << "qfCount=" << m_queueFamilies.size()
                      << "videoQExt=" << hasVideoQueueExt << hasVideoDecodeQueueExt << hasVideoDecodeQueue;

    window->setGraphicsDevice(QQuickGraphicsDevice::fromDeviceObjects(
        m_vulkan->phys_device, m_vulkan->device, static_cast<int>(m_vulkan->queue_graphics.index), 0));
    m_prepared.store(true, std::memory_order_release);
    return true;
}

void NativeVulkanContext::lockQueue(uint32_t queueFamily, uint32_t queueIndex) const {
    if (!m_vulkan) return;
    const bool knownToPlacebo = (queueFamily == m_vulkan->queue_graphics.index && queueIndex < m_vulkan->queue_graphics.count)
        || (m_vulkan->queue_compute.count > 0 && queueFamily == m_vulkan->queue_compute.index && queueIndex < m_vulkan->queue_compute.count)
        || (m_vulkan->queue_transfer.count > 0 && queueFamily == m_vulkan->queue_transfer.index && queueIndex < m_vulkan->queue_transfer.count);
    if (knownToPlacebo && m_vulkan->lock_queue) {
        m_vulkan->lock_queue(m_vulkan, queueFamily, queueIndex);
    } else {
        m_extraQueueMutex.lock();
    }
}

void NativeVulkanContext::unlockQueue(uint32_t queueFamily, uint32_t queueIndex) const {
    if (!m_vulkan) return;
    const bool knownToPlacebo = (queueFamily == m_vulkan->queue_graphics.index && queueIndex < m_vulkan->queue_graphics.count)
        || (m_vulkan->queue_compute.count > 0 && queueFamily == m_vulkan->queue_compute.index && queueIndex < m_vulkan->queue_compute.count)
        || (m_vulkan->queue_transfer.count > 0 && queueFamily == m_vulkan->queue_transfer.index && queueIndex < m_vulkan->queue_transfer.count);
    if (knownToPlacebo && m_vulkan->unlock_queue) {
        m_vulkan->unlock_queue(m_vulkan, queueFamily, queueIndex);
    } else {
        m_extraQueueMutex.unlock();
    }
}

} // namespace luma
