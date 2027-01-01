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

struct NativeVulkanFeatureChain {
    VkPhysicalDeviceFeatures2 features2{};
    VkPhysicalDeviceVulkan11Features vk11{};
    VkPhysicalDeviceVulkan12Features vk12{};
    VkPhysicalDeviceVulkan13Features vk13{};
#ifdef VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME
    VkPhysicalDeviceShaderIntegerDotProductFeaturesKHR dotProductKhr{};
#endif
#ifdef VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME
    VkPhysicalDeviceVideoMaintenance1FeaturesKHR videoMaint1{};
#endif
#ifdef VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME
    VkPhysicalDeviceVideoMaintenance2FeaturesKHR videoMaint2{};
#endif
    bool hasVk11 = false;
    bool hasVk12 = false;
    bool hasVk13 = false;
    bool hasDotProductKhr = false;
    bool hasVideoMaint1 = false;
    bool hasVideoMaint2 = false;

    NativeVulkanFeatureChain() {
        features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        vk11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        vk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        vk13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
#ifdef VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME
        dotProductKhr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES_KHR;
#endif
#ifdef VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME
        videoMaint1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR;
#endif
#ifdef VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME
        videoMaint2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_2_FEATURES_KHR;
#endif
    }

    void relink();
    void copyFrom(const VkPhysicalDeviceFeatures2 *source, const VkPhysicalDeviceFeatures2 *fallback = nullptr);
};

class NativeVulkanContext {
public:
    static constexpr uint32_t kVideoDecodeOpH264 = 0x00000001u;
    static constexpr uint32_t kVideoDecodeOpH265 = 0x00000002u;
    static constexpr uint32_t kVideoDecodeOpAv1  = 0x00000004u;
    static constexpr uint32_t kVideoDecodeOpVp9  = 0x00000008u;

    NativeVulkanContext();
    ~NativeVulkanContext();
    NativeVulkanContext(const NativeVulkanContext &) = delete;
    NativeVulkanContext &operator=(const NativeVulkanContext &) = delete;

    static uint32_t clampQueueFamilyCount(VkQueueFlags flags, uint32_t reportedCount, uint32_t requestedCount = 1);
    static uint32_t videoDecodeOpForExtension(const char *extensionName);
    static bool isLogicalDp4aEnabled(const VkPhysicalDeviceFeatures2 *features);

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
    QByteArrayList enabledVideoDecodeExtensions() const { return m_enabledVideoDecodeExtensions; }
    QVector<NativeVulkanQueueFamilyInfo> queueFamilies() const { return m_queueFamilies; }
    const VkPhysicalDeviceFeatures2 &enabledFeatures() const { return m_featureChain.features2; }
    bool softwareDevice() const { return m_deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU; }
    bool hardwareDevice() const {
        return m_deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
            || m_deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    }
    bool dmaBufImportSupported() const { return m_dmaBufImportSupported; }
    bool drmFormatModifierSupported() const { return m_drmFormatModifierSupported; }
    bool vulkanVideoDecodeSupported() const { return m_vulkanVideoDecodeSupported; }
    uint32_t supportedVideoDecodeOps() const { return m_supportedVideoDecodeOps; }
    bool supportsVideoDecodeOp(uint32_t codecOpBit) const {
        return m_vulkanVideoDecodeSupported && codecOpBit != 0 && (m_supportedVideoDecodeOps & codecOpBit) != 0;
    }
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
    NativeVulkanFeatureChain m_featureChain;
    QString m_deviceName;
    QByteArray m_deviceUuid;
    uint32_t m_apiVersion = 0;
    uint32_t m_vendorId = 0;
    uint32_t m_supportedVideoDecodeOps = 0;
    QByteArrayList m_instanceExtensions;
    QByteArrayList m_enabledVideoDecodeExtensions;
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
