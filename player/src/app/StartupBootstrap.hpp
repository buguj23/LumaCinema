#pragma once

#include "core/PipelineDiagnostics.hpp"
#include "core/SingleInstanceGuard.hpp"

#include <QByteArrayList>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QQuickWindow>
#include <QString>
#include <QStringList>
#include <QVariantMap>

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
    QByteArrayList candidateInteropExtensions;
    VkInstance instance = VK_NULL_HANDLE;

    VulkanProbeResult() = default;
    ~VulkanProbeResult();
    VulkanProbeResult(const VulkanProbeResult &) = delete;
    VulkanProbeResult &operator=(const VulkanProbeResult &) = delete;
    VulkanProbeResult(VulkanProbeResult &&other) noexcept;
    VulkanProbeResult &operator=(VulkanProbeResult &&other) noexcept;

    VkInstance takeInstance() noexcept;
};

struct RhiBootstrapPlan {
    RhiChoice choice = RhiChoice::Vulkan;
    QString reason = QStringLiteral("default Vulkan");
    QString fallbackReason;
    bool explicitVulkan = false;
    VulkanProbeResult vkProbe;
};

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
VulkanProbeResult probeVulkanDevices();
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
