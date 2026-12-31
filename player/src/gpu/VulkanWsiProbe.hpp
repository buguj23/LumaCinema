#pragma once

#include <QByteArrayList>
#include <QProcessEnvironment>
#include <QString>
#include <cstdint>
#include <vector>
#include <vulkan/vulkan.h>

namespace luma {

struct VulkanWsiDeviceCandidate {
    QString deviceName;
    VkPhysicalDeviceType deviceType = VK_PHYSICAL_DEVICE_TYPE_OTHER;
    bool hasSwapchainExtension = false;
    bool hasExternalMemoryFd = false;
    bool hasGraphicsQueue = false;
    bool hasPresentQueue = false;
    bool surfaceCapabilitiesValid = false;
    uint32_t minImageCount = 0;
    uint32_t maxImageCount = 0;
    uint32_t maxImageExtentWidth = 0;
    uint32_t maxImageExtentHeight = 0;
    uint32_t supportedUsageFlags = 0;
    uint32_t surfaceFormatCount = 0;
    uint32_t presentModeCount = 0;
    bool swapchainCreationAttempted = false;
    bool swapchainCreationSucceeded = true;
    int32_t swapchainCreateResult = VK_SUCCESS;
    QByteArrayList interopExtensions;
};

struct VulkanWsiEvaluation {
    bool usable = false;
    bool hardwareExternalMem = false;
    bool skippedHeadless = false;
    QString reason;
    QString selectedDeviceName;
    QByteArrayList candidateInteropExtensions;
};

// Returns true for QPA platforms that have no native WSI surface (e.g. offscreen, minimal, headless).
bool isHeadlessQpaPlatform(const QString &platformName);

// Validates VkSurfaceCapabilitiesKHR invariants required for swapchain creation.
bool isSurfaceCapabilitiesValid(uint32_t minImageCount,
                                uint32_t maxImageCount,
                                uint32_t maxImageExtentWidth,
                                uint32_t maxImageExtentHeight,
                                uint32_t supportedUsageFlags);

// Pure evaluation of probed WSI physical device candidates (unit-testable without a physical GPU).
// Applies WSI validation to both automatic and explicit Vulkan requests, while preserving
// hardware VK_KHR_external_memory_fd requirements for automatic Vulkan selection.
VulkanWsiEvaluation evaluateVulkanWsiCandidates(const std::vector<VulkanWsiDeviceCandidate> &candidates,
                                                bool explicitVulkan);

// Probes real Vulkan WSI presentation against a platform VkSurfaceKHR obtained via
// QVulkanInstance::surfaceForWindow on an unshown temporary QWindow.
// Destroys the temporary QWindow and QVulkanInstance before returning (zero ghost window/flicker).
// Skips probing on headless/offscreen QPA platforms and returns usable=false for safe OpenGL fallback.
VulkanWsiEvaluation probeVulkanWsi(const QString &qpaPlatformName, bool explicitVulkan);

// Single-retry guard for QQuickWindow::sceneGraphError -> OpenGL fallback restarts.
struct SceneGraphErrorFallbackGuard {
    static constexpr const char *kRetriedEnvVar = "LUMA_OPENGL_FALLBACK_RETRIED";
    static constexpr const char *kReasonEnvVar = "LUMA_OPENGL_FALLBACK_REASON";

    static bool shouldRetryWithOpenGl(bool isVulkanBackend,
                                      bool alreadyRetriedInProcess,
                                      const QString &envFlagValue);

    static QProcessEnvironment buildRetryEnvironment(const QProcessEnvironment &baseEnv,
                                                     const QString &reason);
};

} // namespace luma
