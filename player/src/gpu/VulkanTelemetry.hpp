#pragma once

#include "core/QmlSingletonSupport.hpp"

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

namespace luma {

// Lazy-initialized Vulkan telemetry:
// Does NOT load the Vulkan ICD or wake laptop dGPUs during idle library browsing!
// Initializes on first explicit refresh() (e.g. opening Hardware Settings or starting playback).
class VulkanTelemetry : public QObject {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(Vulkan)
    Q_PROPERTY(QString primaryGpuName READ primaryGpuName NOTIFY telemetryChanged)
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
    bool supportsVulkanVideoCodec(const QString &codec) const;
    static double computeAvailableVramMB(double totalMB, double budgetMB, double usedMB, bool usedIsSystemWide);
    bool heavyAiAllowed() const { return m_heavyAiAllowed; }
    bool initialized() const { return m_initialized; }
    QVariantList gpuList() const { return m_gpuList; }

    Q_INVOKABLE void ensureInitialized();
    Q_INVOKABLE void refresh();
    Q_INVOKABLE QVariantMap snapshot() const;

signals:
    void telemetryChanged();

private:
    struct Impl;
    Impl *m_impl = nullptr;

    bool m_initialized = false;
    QString m_primaryGpuName = QStringLiteral("GPU 按需探测（待机节能中）");
    QString m_driverInfo;
    QString m_vulkanApiVersion = QStringLiteral("Vulkan");
    double m_vramUsedMB = 0.0;
    double m_vramBudgetMB = 0.0;
    double m_vramTotalMB = 0.0;
    double m_vramAvailableMB = 0.0;
    bool m_usedIsSystemWide = false;
    QString m_budgetTier = QStringLiteral("idle");
    bool m_supportsVulkanVideo = false;
    bool m_supportsVkH264 = false;
    bool m_supportsVkH265 = false;
    bool m_supportsVkAv1 = false;
    bool m_supportsVkVp9 = false;
    bool m_supportsNvOpticalFlow = false;
    bool m_supportsPresentTiming = false;
    bool m_dp4aSupported = false;
    bool m_heavyAiAllowed = false;
    QVariantList m_gpuList;
};

} // namespace luma
