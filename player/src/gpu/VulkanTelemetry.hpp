#pragma once

#include "core/QmlSingletonSupport.hpp"
#include "platform/CapabilityProbe.hpp"

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <algorithm>
#include <cstdint>

namespace luma {

// Lazy-initialized Vulkan & GPU Telemetry facade delegating static capability discovery
// to CapabilityProbe (deviceUUID, DRM render node, real vkGetPhysicalDeviceVideoCapabilitiesKHR,
// zero-fork dlopen("libva.so.2") VA-API profile probe) while retaining live NVML /
// VK_EXT_memory_budget / DRM sysfs VRAM monitoring.
class VulkanTelemetry : public QObject {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(Vulkan)
    Q_PROPERTY(QString primaryGpuName READ primaryGpuName NOTIFY telemetryChanged)
    Q_PROPERTY(bool isNvidiaPrimary READ isNvidiaPrimary NOTIFY telemetryChanged)
    Q_PROPERTY(bool isIntelPrimary READ isIntelPrimary NOTIFY telemetryChanged)
    Q_PROPERTY(bool isAmdPrimary READ isAmdPrimary NOTIFY telemetryChanged)
    Q_PROPERTY(QString vaapiDriverHint READ vaapiDriverHint NOTIFY telemetryChanged)
    Q_PROPERTY(QString driverInfo READ driverInfo NOTIFY telemetryChanged)
    Q_PROPERTY(QString vulkanApiVersion READ vulkanApiVersion NOTIFY telemetryChanged)
    Q_PROPERTY(double vramUsedMB READ vramUsedMB NOTIFY telemetryChanged)
    Q_PROPERTY(double vramBudgetMB READ vramBudgetMB NOTIFY telemetryChanged)
    Q_PROPERTY(double vramTotalMB READ vramTotalMB NOTIFY telemetryChanged)
    Q_PROPERTY(double vramAvailableMB READ vramAvailableMB NOTIFY telemetryChanged)
    Q_PROPERTY(double vramUsageRatio READ vramUsageRatio NOTIFY telemetryChanged)
    Q_PROPERTY(QString budgetTier READ budgetTier NOTIFY telemetryChanged)
    Q_PROPERTY(bool supportsVulkanVideo READ supportsVulkanVideo NOTIFY telemetryChanged)
    Q_PROPERTY(bool supportsVkVp9 READ supportsVkVp9 NOTIFY telemetryChanged)
    Q_PROPERTY(bool supportsNvOpticalFlow READ supportsNvOpticalFlow NOTIFY telemetryChanged)
    Q_PROPERTY(bool supportsPresentTiming READ supportsPresentTiming NOTIFY telemetryChanged)
    Q_PROPERTY(bool dp4aSupported READ dp4aSupported NOTIFY telemetryChanged)
    Q_PROPERTY(bool heavyAiAllowed READ heavyAiAllowed NOTIFY telemetryChanged)
    Q_PROPERTY(bool initialized READ initialized NOTIFY telemetryChanged)
    Q_PROPERTY(QVariantList gpuList READ gpuList NOTIFY telemetryChanged)

public:
    LUMA_QML_SINGLETON_INSTANCE(VulkanTelemetry)
    explicit VulkanTelemetry(QObject *parent);
    ~VulkanTelemetry() override;

    QString primaryGpuName() const { return m_primaryGpuName; }
    bool isNvidiaPrimary() const {
        return m_primaryVendorId == 0x10DEu
            || m_primaryGpuName.contains(QStringLiteral("NVIDIA"), Qt::CaseInsensitive);
    }
    bool isIntelPrimary() const {
        return m_primaryVendorId == 0x8086u
            || m_primaryGpuName.contains(QStringLiteral("Intel"), Qt::CaseInsensitive);
    }
    bool isAmdPrimary() const {
        return m_primaryVendorId == 0x1002u
            || m_primaryGpuName.contains(QStringLiteral("AMD"), Qt::CaseInsensitive)
            || m_primaryGpuName.contains(QStringLiteral("Radeon"), Qt::CaseInsensitive);
    }
    QString vaapiDriverHint() const { return m_vaapiDriverHint; }
    QString driverInfo() const { return m_driverInfo; }
    QString vulkanApiVersion() const { return m_vulkanApiVersion; }
    double vramUsedMB() const { return m_vramUsedMB; }
    double vramBudgetMB() const { return m_vramBudgetMB; }
    double vramTotalMB() const { return m_vramTotalMB; }
    double vramAvailableMB() const { return m_vramAvailableMB; }
    double vramUsageRatio() const {
        const double denom = m_usedIsSystemWide ? m_vramTotalMB : m_vramBudgetMB;
        return denom > 0.0 ? std::min(1.0, m_vramUsedMB / denom) : 0.0;
    }
    QString budgetTier() const { return m_budgetTier; }
    bool supportsVulkanVideo() const { return m_supportsVulkanVideo; }
    bool supportsVkVp9() const { return m_supportsVkVp9; }
    bool supportsNvOpticalFlow() const { return m_supportsNvOpticalFlow; }
    bool supportsPresentTiming() const { return m_supportsPresentTiming; }
    bool dp4aSupported() const { return m_dp4aSupported; }
    bool supportsVulkanVideoCodec(const QString &codec, int bitDepth = 8) const;
    bool supportsVulkanVideoProfile(const QString &codec,
                                    int bitDepth,
                                    uint32_t chromaBit = Chroma420,
                                    int width = 0,
                                    int height = 0) const;
    static double computeAvailableVramMB(double totalMB, double budgetMB, double usedMB, bool usedIsSystemWide);
    bool heavyAiAllowed() const { return m_heavyAiAllowed; }
    bool initialized() const { return m_initialized; }
    QVariantList gpuList() const { return m_gpuList; }

    // Unified Wave 1 capability snapshot accessors
    const GpuCapabilities &gpuCapabilities() const { return m_gpuCaps; }
    QString renderNode() const { return m_gpuCaps.renderNode; }
    QString deviceUuidHex() const { return m_gpuCaps.deviceUuidHex(); }
    QString driverIdName() const { return m_gpuCaps.driverIdName; }
    QStringList vaapiProfiles() const { return m_gpuCaps.vaapiProfiles; }
    bool isSoftwareRasterizer() const { return m_gpuCaps.isSoftwareRasterizer; }

    Q_INVOKABLE void ensureInitialized();
    Q_INVOKABLE void refresh();
    Q_INVOKABLE QVariantMap snapshot() const;
    void adoptVulkanInstance(VkInstance_T *instance);
    void waitForPendingProbes(int timeoutMs = 5000);
    void shutdownWorker();
    static uint64_t vulkanInstanceCreateCount();
    void syncActiveSceneGraphDevice(uint32_t vendorId,
                                    uint32_t deviceId,
                                    const QString &deviceName,
                                    const QByteArray &deviceUuid = QByteArray());

signals:
    void telemetryChanged();

private:
    bool ensureVulkanInstance();
    void selectActivePhysicalDevice();
    void applyProbedCapabilities(const GpuCapabilities &caps);
    void updateVaapiDriverHint();
    void updateVramDerivedState();
    bool refreshVulkanVram(bool preserveSystemFallback);
    void enqueueBackgroundProbe(bool runCodecProbes, bool runVramProbe);
    void applyCompletedBackgroundProbes();

    struct Impl;
    Impl *m_impl = nullptr;

    GpuCapabilities m_gpuCaps;
    uint64_t m_probeGeneration = 0;
    bool m_initialized = false;
    uint32_t m_primaryVendorId = 0;
    uint32_t m_preferredVendorId = 0;
    uint32_t m_preferredDeviceId = 0;
    QByteArray m_preferredUuid;
    QString m_preferredDeviceName;
    QString m_primaryGpuName = QStringLiteral("GPU 按需探测（待机节能中）");
    QString m_vaapiDriverHint;
    QString m_driverInfo;
    QString m_vulkanApiVersion = QStringLiteral("Vulkan");
    double m_vramUsedMB = 0.0;
    double m_vramBudgetMB = 0.0;
    double m_vramTotalMB = 0.0;
    double m_vramAvailableMB = 0.0;
    bool m_usedIsSystemWide = false;
    QString m_budgetTier = QStringLiteral("idle");
    bool m_supportsVulkanVideo = false;
    bool m_supportsVkVp9 = false;
    bool m_supportsNvOpticalFlow = false;
    bool m_supportsPresentTiming = false;
    bool m_dp4aSupported = false;
    bool m_heavyAiAllowed = false;
    QVariantList m_gpuList;
};

} // namespace luma
