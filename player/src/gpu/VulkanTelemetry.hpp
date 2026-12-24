#pragma once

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
    Q_PROPERTY(QString primaryGpuName READ primaryGpuName NOTIFY telemetryChanged)
    Q_PROPERTY(QString driverInfo READ driverInfo NOTIFY telemetryChanged)
    Q_PROPERTY(QString vulkanApiVersion READ vulkanApiVersion NOTIFY telemetryChanged)
    Q_PROPERTY(double vramUsedMB READ vramUsedMB NOTIFY telemetryChanged)
    Q_PROPERTY(double vramBudgetMB READ vramBudgetMB NOTIFY telemetryChanged)
    Q_PROPERTY(double vramTotalMB READ vramTotalMB NOTIFY telemetryChanged)
    Q_PROPERTY(double vramUsageRatio READ vramUsageRatio NOTIFY telemetryChanged)
    Q_PROPERTY(QString budgetTier READ budgetTier NOTIFY telemetryChanged)
    Q_PROPERTY(bool supportsVulkanVideo READ supportsVulkanVideo NOTIFY telemetryChanged)
    Q_PROPERTY(bool dp4aSupported READ dp4aSupported NOTIFY telemetryChanged)
    Q_PROPERTY(bool heavyAiAllowed READ heavyAiAllowed NOTIFY telemetryChanged)
    Q_PROPERTY(bool initialized READ initialized NOTIFY telemetryChanged)
    Q_PROPERTY(QVariantList gpuList READ gpuList NOTIFY telemetryChanged)

public:
    explicit VulkanTelemetry(QObject *parent = nullptr);
    ~VulkanTelemetry() override;

    QString primaryGpuName() const { return m_primaryGpuName; }
    QString driverInfo() const { return m_driverInfo; }
    QString vulkanApiVersion() const { return m_vulkanApiVersion; }
    double vramUsedMB() const { return m_vramUsedMB; }
    double vramBudgetMB() const { return m_vramBudgetMB; }
    double vramTotalMB() const { return m_vramTotalMB; }
    double vramUsageRatio() const { return m_vramBudgetMB > 0.0 ? (m_vramUsedMB / m_vramBudgetMB) : 0.0; }
    QString budgetTier() const { return m_budgetTier; }
    bool supportsVulkanVideo() const { return m_supportsVulkanVideo; }
    bool dp4aSupported() const { return m_dp4aSupported; }
    bool supportsVulkanVideoCodec(const QString &codec) const;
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
    QString m_budgetTier = QStringLiteral("idle");
    bool m_supportsVulkanVideo = false;
    bool m_supportsVkH264 = false;
    bool m_supportsVkH265 = false;
    bool m_supportsVkAv1 = false;
    bool m_dp4aSupported = false;
    bool m_heavyAiAllowed = false;
    QVariantList m_gpuList;
};

} // namespace luma
