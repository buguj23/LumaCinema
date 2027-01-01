#pragma once

#include <vulkan/vulkan.h>

#include <QByteArrayList>
#include <QString>
#include <QPointer>
#include <QVector>
#include <QVulkanInstance>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

extern "C" {
#include <libplacebo/vulkan.h>
}

class QQuickWindow;

namespace luma {

struct NativeVulkanQueueFamilyInfo {
    uint32_t index = 0;
    uint32_t count = 0;
    VkQueueFlags flags = 0;
    uint32_t videoCodecOps = 0;
};

class NativeVulkanContext {
public:
    NativeVulkanContext();
    ~NativeVulkanContext();
    NativeVulkanContext(const NativeVulkanContext &) = delete;
    NativeVulkanContext &operator=(const NativeVulkanContext &) = delete;

    bool prepareForWindow(QQuickWindow *window, const QByteArrayList &optionalExtensions);
    bool ready() const;
    pl_vulkan vulkan() const { return m_vulkan; }
    pl_gpu gpu() const { return m_vulkan ? m_vulkan->gpu : nullptr; }
    pl_log log() const { return m_log; }
    VkQueue queue() const { return m_queue; }
    QString error() const;
    QString deviceName() const { return m_deviceName; }
    QByteArray deviceUuid() const { return m_deviceUuid; }
    uint32_t apiVersion() const { return m_apiVersion; }
    QByteArrayList instanceExtensions() const { return m_instanceExtensions; }
    QVector<NativeVulkanQueueFamilyInfo> queueFamilies() const { return m_queueFamilies; }
    bool softwareDevice() const { return m_deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU; }
    bool hardwareDevice() const {
        return m_deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
            || m_deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    }
    bool dmaBufImportSupported() const { return m_dmaBufImportSupported; }
    bool drmFormatModifierSupported() const { return m_drmFormatModifierSupported; }
    bool vulkanVideoDecodeSupported() const { return m_vulkanVideoDecodeSupported; }
    bool dp4aSupported() const { return m_dp4aSupported; }
    uint32_t vendorId() const { return m_vendorId; }
    bool isNvidia() const { return m_vendorId == 0x10DEu; }
    void lockQueue(uint32_t queueFamily, uint32_t queueIndex) const;
    void unlockQueue(uint32_t queueFamily, uint32_t queueIndex) const;
    void markDeviceLost(const QString &reason);

private:
    static void logMessage(void *opaque, pl_log_level level, const char *message);
    bool fail(const QString &reason);

    QVulkanInstance m_instance;
    pl_log m_log = nullptr;
    pl_vulkan m_vulkan = nullptr;
    VkQueue m_queue = VK_NULL_HANDLE;
    QString m_deviceName;
    QByteArray m_deviceUuid;
    uint32_t m_apiVersion = 0;
    uint32_t m_vendorId = 0;
    QByteArrayList m_instanceExtensions;
    QVector<NativeVulkanQueueFamilyInfo> m_queueFamilies;
    VkPhysicalDeviceType m_deviceType = VK_PHYSICAL_DEVICE_TYPE_OTHER;
    bool m_dmaBufImportSupported = false;
    bool m_drmFormatModifierSupported = false;
    bool m_vulkanVideoDecodeSupported = false;
    bool m_dp4aSupported = false;
    mutable std::mutex m_extraQueueMutex;
    std::atomic<bool> m_deviceLost{false};
    std::atomic<bool> m_prepared{false};
    QPointer<QQuickWindow> m_window;
    mutable std::mutex m_errorMutex;
    QString m_error;
    bool m_attempted = false;
};

} // namespace luma
