#pragma once

#include "core/PipelineDiagnostics.hpp"
#include "core/SingleInstanceGuard.hpp"
#include "gpu/VulkanWsiProbe.hpp"

#include <QByteArray>
#include <QByteArrayList>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QQuickWindow>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <QVulkanInstance>

#include <climits>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <vulkan/vulkan.h>

namespace luma {

class MpvPlayerController;
class NativeVulkanContext;
class PipeWireController;
class VulkanTelemetry;

enum class RhiChoice {
    Vulkan,
    OpenGL,
    Software,
};

struct VulkanProbeResult {
    bool anyPhysicalDevice = false;
    bool hardwareExternalMem = false;
    uint32_t selectedPhysicalDeviceIndex = UINT32_MAX;
    uint32_t selectedVendorId = 0;
    uint32_t selectedDeviceId = 0;
    QByteArray selectedDeviceUuid;
    QString selectedDeviceName;
    QByteArrayList candidateInteropExtensions;
    VkInstance instance = VK_NULL_HANDLE;

    VulkanProbeResult() = default;
    ~VulkanProbeResult() { resetInstance(); }
    VulkanProbeResult(const VulkanProbeResult &) = delete;
    VulkanProbeResult &operator=(const VulkanProbeResult &) = delete;
    VulkanProbeResult(VulkanProbeResult &&other) noexcept
        : anyPhysicalDevice(other.anyPhysicalDevice),
          hardwareExternalMem(other.hardwareExternalMem),
          selectedPhysicalDeviceIndex(other.selectedPhysicalDeviceIndex),
          selectedVendorId(other.selectedVendorId),
          selectedDeviceId(other.selectedDeviceId),
          selectedDeviceUuid(std::move(other.selectedDeviceUuid)),
          selectedDeviceName(std::move(other.selectedDeviceName)),
          candidateInteropExtensions(std::move(other.candidateInteropExtensions)),
          instance(other.instance) {
        other.instance = VK_NULL_HANDLE;
    }
    VulkanProbeResult &operator=(VulkanProbeResult &&other) noexcept {
        if (this != &other) {
            resetInstance();
            anyPhysicalDevice = other.anyPhysicalDevice;
            hardwareExternalMem = other.hardwareExternalMem;
            selectedPhysicalDeviceIndex = other.selectedPhysicalDeviceIndex;
            selectedVendorId = other.selectedVendorId;
            selectedDeviceId = other.selectedDeviceId;
            selectedDeviceUuid = std::move(other.selectedDeviceUuid);
            selectedDeviceName = std::move(other.selectedDeviceName);
            candidateInteropExtensions = std::move(other.candidateInteropExtensions);
            instance = other.instance;
            other.instance = VK_NULL_HANDLE;
        }
        return *this;
    }

    VkInstance takeInstance() noexcept {
        VkInstance out = instance;
        instance = VK_NULL_HANDLE;
        return out;
    }

    void resetInstance() noexcept {
        if (instance != VK_NULL_HANDLE) {
            vkDestroyInstance(instance, nullptr);
            instance = VK_NULL_HANDLE;
        }
    }

    void clearSelectedDevice() {
        selectedPhysicalDeviceIndex = UINT32_MAX;
        selectedVendorId = 0;
        selectedDeviceId = 0;
        selectedDeviceUuid.clear();
        selectedDeviceName.clear();
        candidateInteropExtensions.clear();
    }
};

struct RhiBootstrapPlan {
    RhiChoice choice = RhiChoice::Vulkan;
    QString reason = QStringLiteral("default Vulkan");
    QString fallbackReason;
    bool explicitVulkan = false;
    VulkanProbeResult vkProbe;
    std::unique_ptr<QVulkanInstance> probeVulkanInstance;

    void releaseProbeVulkanInstance() noexcept {
        if (probeVulkanInstance) {
            probeVulkanInstance->destroy();
            probeVulkanInstance.reset();
        }
    }
};

inline void applyVulkanWsiEvaluationToPlan(RhiBootstrapPlan &plan, const VulkanWsiEvaluation &wsiEval) {
    if (!wsiEval.usable) {
        plan.choice = RhiChoice::OpenGL;
        plan.reason = wsiEval.reason;
        plan.fallbackReason = wsiEval.reason;
        plan.vkProbe.clearSelectedDevice();
        plan.vkProbe.resetInstance();
        plan.releaseProbeVulkanInstance();
    } else {
        plan.vkProbe.anyPhysicalDevice = true;
        plan.vkProbe.hardwareExternalMem = plan.vkProbe.hardwareExternalMem || wsiEval.hardwareExternalMem;
        plan.vkProbe.selectedPhysicalDeviceIndex = wsiEval.selectedPhysicalDeviceIndex;
        plan.vkProbe.selectedVendorId = wsiEval.selectedVendorId;
        plan.vkProbe.selectedDeviceId = wsiEval.selectedDeviceId;
        plan.vkProbe.selectedDeviceUuid = wsiEval.selectedDeviceUuid;
        plan.vkProbe.selectedDeviceName = wsiEval.selectedDeviceName;
        plan.vkProbe.candidateInteropExtensions = wsiEval.candidateInteropExtensions;
    }
}

struct StartupCliOptions {
    bool nativeVideoRequested = false;
    bool selfTestMode = false;
    QString dumpJsonPath;
    int selfTestDurationMs = 2000;
    QString selfTestProfile = QStringLiteral("probe-only");
    bool selfTestUnmute = false;
    bool verifyEnabled = false;
    QString verifySockPath;
    bool newInstance = false;
    bool launchDirect = false;
    QStringList normalizedMediaArgs;
    QString firstMedia;
};

#ifdef Q_OS_UNIX
class UnixSignalGuard {
public:
    explicit UnixSignalGuard(QCoreApplication &app);
    ~UnixSignalGuard();

    UnixSignalGuard(const UnixSignalGuard &) = delete;
    UnixSignalGuard &operator=(const UnixSignalGuard &) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> m_impl;
};
#endif

void configureProcessLimits();
void configureOpenGlSurfaceFormat();
RhiBootstrapPlan selectInitialRhi();
void validateVulkanWsiAndFinalizeRhi(const QGuiApplication &app, RhiBootstrapPlan &plan);
QVariantMap configureAppFonts(QGuiApplication &app);
StartupCliOptions parseStartupCli(const QCoreApplication &app);
std::jthread maybeAutoStartHub(const QString &hubSockPath);

void configureMainWindowGraphics(QQuickWindow *win,
                                 RhiBootstrapPlan &rhiPlan,
                                 std::shared_ptr<NativeVulkanContext> &nativeVulkanContext,
                                 MpvPlayerController &player,
                                 VulkanTelemetry &vulkan);

void installSceneGraphFallbackHandler(QGuiApplication &app,
                                      QQuickWindow *win,
                                      RhiBootstrapPlan &rhiPlan,
                                      SingleInstanceGuard &instanceGuard,
                                      bool selfTestMode);

int runSelfTestMode(QGuiApplication &app,
                    QQuickWindow *mainWindow,
                    MpvPlayerController &player,
                    PipeWireController &pipewire,
                    const StartupCliOptions &cli,
                    const std::function<PipelineDiagnosticReport()> &buildFullReport);

} // namespace luma
