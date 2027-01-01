#include "NativeVulkanContext.hpp"

#include <QDebug>
#include <QQuickGraphicsDevice>
#include <QQuickWindow>
#include <QVersionNumber>
#include <array>
#include <cstring>
#include <vector>

namespace luma {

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
    for (const auto device : devices) {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(device, &properties);
        if (properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) onlySoftware = false;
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
#ifdef VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME
        VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
#endif
#ifdef VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME
        VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
#endif
#ifdef VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME
        VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME,
#endif
#ifdef VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME
        VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME,
#endif
    };
    for (const char *ext : kOptionalNativeExtensions) {
        const QByteArray name(ext);
        if (!requestedExtensions.contains(name)) requestedExtensions.append(name);
    }
    std::vector<const char *> extensions;
    extensions.reserve(static_cast<size_t>(requestedExtensions.size()));
    for (const auto &extension : requestedExtensions) extensions.push_back(extension.constData());
    VkPhysicalDeviceFeatures2 extraFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceVulkan11Features vk11Features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    vk11Features.samplerYcbcrConversion = VK_TRUE;
    extraFeatures.pNext = &vk11Features;
    VkPhysicalDeviceVulkan13Features vk13Features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    vk13Features.synchronization2 = VK_TRUE;
    vk13Features.shaderIntegerDotProduct = VK_TRUE;
    vk13Features.pNext = extraFeatures.pNext;
    extraFeatures.pNext = &vk13Features;
#ifdef VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME
    VkPhysicalDeviceVideoMaintenance1FeaturesKHR videoMaint1{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR};
    videoMaint1.videoMaintenance1 = VK_TRUE;
    videoMaint1.pNext = extraFeatures.pNext;
    extraFeatures.pNext = &videoMaint1;
#endif
#ifdef VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME
    VkPhysicalDeviceVideoMaintenance2FeaturesKHR videoMaint2{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_2_FEATURES_KHR};
    videoMaint2.videoMaintenance2 = VK_TRUE;
    videoMaint2.pNext = extraFeatures.pNext;
    extraFeatures.pNext = &videoMaint2;
#endif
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
    parameters.features = &extraFeatures;
    m_vulkan = pl_vulkan_create(m_log, &parameters);
    if (!m_vulkan) {
        const QString err = error();
        detachOnFailure();
        return fail(QStringLiteral("Native libplacebo Vulkan device creation failed: %1").arg(err));
    }
    m_apiVersion = m_vulkan->api_version;
    m_dmaBufImportSupported = m_vulkan->gpu && (m_vulkan->gpu->import_caps.tex & PL_HANDLE_DMA_BUF) != 0;
    m_drmFormatModifierSupported = false;
    bool hasVideoQueueExt = false;
    bool hasVideoDecodeQueueExt = false;
    m_dp4aSupported = false;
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
#ifdef VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME
        if (std::strcmp(ext, VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME) == 0) {
            m_dp4aSupported = true;
        }
#endif
    }
    // Vulkan 1.3 promotes shaderIntegerDotProduct into core; check physical feature too.
    if (!m_dp4aSupported && m_apiVersion >= VK_API_VERSION_1_3) {
        VkPhysicalDeviceVulkan13Features vk13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceFeatures2 feats{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        feats.pNext = &vk13;
        vkGetPhysicalDeviceFeatures2(m_vulkan->phys_device, &feats);
        m_dp4aSupported = (vk13.shaderIntegerDotProduct == VK_TRUE);
    }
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
            NativeVulkanQueueFamilyInfo info;
            info.index = idx;
            info.count = std::min(cnt, qfProps[idx].queueFamilyProperties.queueCount);
            info.flags = qfProps[idx].queueFamilyProperties.queueFlags;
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
                addFamily(i, props.queueCount);
                hasVideoDecodeQueue = true;
            }
        }
#endif
    }
    const bool instHas13 = (m_instance.apiVersion() >= QVersionNumber(1, 3));
    m_vulkanVideoDecodeSupported = hardwareDevice() && instHas13
        && m_apiVersion >= VK_API_VERSION_1_3
        && hasVideoQueueExt && hasVideoDecodeQueueExt && hasVideoDecodeQueue;
    qInfo().noquote() << "[LumaCinema NativeVulkan]" << m_deviceName
                      << "api=" << VK_VERSION_MAJOR(m_apiVersion) << "." << VK_VERSION_MINOR(m_apiVersion)
                      << "vkVideo=" << m_vulkanVideoDecodeSupported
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
