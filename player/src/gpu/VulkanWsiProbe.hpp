#pragma once

#include <QByteArray>
#include <QByteArrayList>
#include <QProcessEnvironment>
#include <QString>
#include <climits>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>
#include <vulkan/vulkan.h>

class QVulkanInstance;

namespace luma {

struct VulkanWsiDeviceCandidate {
    uint32_t physicalDeviceIndex = UINT32_MAX;
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    QByteArray deviceUuid;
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
    uint32_t selectedPhysicalDeviceIndex = UINT32_MAX;
    uint32_t selectedVendorId = 0;
    uint32_t selectedDeviceId = 0;
    QByteArray selectedDeviceUuid;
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

// Orders candidate indices prioritizing integrated GPUs before discrete GPUs
// (preserving enumeration order within each device type tier) so sleeping dGPUs stay asleep.
std::vector<size_t> orderVulkanWsiCandidateIndices(const std::vector<VulkanWsiDeviceCandidate> &candidates);

// Pure evaluation of probed WSI physical device candidates (unit-testable without a physical GPU).
// Applies WSI validation to both automatic and explicit Vulkan requests, while preserving
// hardware VK_KHR_external_memory_fd requirements for automatic Vulkan selection.
VulkanWsiEvaluation evaluateVulkanWsiCandidates(const std::vector<VulkanWsiDeviceCandidate> &candidates,
                                                bool explicitVulkan);

// Runs swapchain smoke checks in prioritized candidate order, short-circuiting immediately
// after the first eligible candidate passes. Unit-testable without a physical GPU.
VulkanWsiEvaluation evaluateVulkanWsiWithSwapchainProbe(
    std::vector<VulkanWsiDeviceCandidate> candidates,
    bool explicitVulkan,
    const std::function<bool(VulkanWsiDeviceCandidate &)> &swapchainSmokeProbe);

// Resolves the exact VkPhysicalDevice matching the verified probe identity on `instance`.
// Returns VK_NULL_HANDLE if no matching device is found.
VkPhysicalDevice findMatchingPhysicalDevice(VkInstance instance,
                                            uint32_t preferredIndex,
                                            uint32_t vendorId,
                                            uint32_t deviceId,
                                            const QByteArray &deviceUuid);

// Probes real Vulkan WSI presentation against a platform VkSurfaceKHR obtained via
// QVulkanInstance::surfaceForWindow on an unshown temporary QWindow.
// Destroys the temporary QWindow before returning (zero ghost window/flicker).
// When `retainedInstance` is non-null and probing succeeds, transfers ownership of the
// live QVulkanInstance to `*retainedInstance`; otherwise destroys it immediately.
// Skips probing on headless/offscreen QPA platforms and returns usable=false for safe OpenGL fallback.
VulkanWsiEvaluation probeVulkanWsi(const QString &qpaPlatformName,
                                   bool explicitVulkan,
                                   std::unique_ptr<QVulkanInstance> *retainedInstance = nullptr);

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
