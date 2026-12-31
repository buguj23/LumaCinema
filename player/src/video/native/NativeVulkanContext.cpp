#include "NativeVulkanContext.hpp"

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
    m_instance.setApiVersion(QVersionNumber(1, 2));
    if (!m_instance.create())
        return fail(QStringLiteral("Qt platform Vulkan instance creation failed (%1)").arg(m_instance.errorCode()));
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
    static const std::array<const char *, 4> kDmaBufExtensions = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
    };
    for (const char *ext : kDmaBufExtensions) {
        const QByteArray name(ext);
        if (!requestedExtensions.contains(name)) requestedExtensions.append(name);
    }
    std::vector<const char *> extensions;
    extensions.reserve(static_cast<size_t>(requestedExtensions.size()));
    for (const auto &extension : requestedExtensions) extensions.push_back(extension.constData());
    pl_vulkan_params parameters = pl_vulkan_default_params;
    parameters.instance = m_instance.vkInstance();
    parameters.surface = surface;
    parameters.allow_software = onlySoftware;
    parameters.async_compute = false;
    parameters.async_transfer = false;
    parameters.queue_count = 1;
    parameters.opt_extensions = extensions.data();
    parameters.num_opt_extensions = static_cast<int>(extensions.size());
    m_vulkan = pl_vulkan_create(m_log, &parameters);
    if (!m_vulkan) {
        const QString err = error();
        detachOnFailure();
        return fail(QStringLiteral("Native libplacebo Vulkan device creation failed: %1").arg(err));
    }
    m_dmaBufImportSupported = m_vulkan->gpu && (m_vulkan->gpu->import_caps.tex & PL_HANDLE_DMA_BUF) != 0;
    m_drmFormatModifierSupported = false;
    for (int index = 0; index < m_vulkan->num_extensions; ++index) {
        if (std::strcmp(m_vulkan->extensions[index], VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) == 0) {
            m_drmFormatModifierSupported = true;
            break;
        }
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
    window->setGraphicsDevice(QQuickGraphicsDevice::fromDeviceObjects(
        m_vulkan->phys_device, m_vulkan->device, static_cast<int>(m_vulkan->queue_graphics.index), 0));
    m_prepared.store(true, std::memory_order_release);
    return true;
}

} // namespace luma
