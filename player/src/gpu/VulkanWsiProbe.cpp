#include "gpu/VulkanWsiProbe.hpp"

#include <QVersionNumber>
#include <QVulkanInstance>
#include <QWindow>

#include <cstring>

namespace luma {

bool isHeadlessQpaPlatform(const QString &platformName) {
    const QString p = platformName.trimmed().toLower();
    return p.isEmpty()
           || p == QLatin1String("offscreen")
           || p == QLatin1String("minimal")
           || p == QLatin1String("minimalegl")
           || p == QLatin1String("headless");
}

bool isSurfaceCapabilitiesValid(uint32_t minImageCount,
                                uint32_t maxImageCount,
                                uint32_t maxImageExtentWidth,
                                uint32_t maxImageExtentHeight,
                                uint32_t supportedUsageFlags) {
    if (minImageCount == 0) {
        return false;
    }
    if (maxImageCount != 0 && minImageCount > maxImageCount) {
        return false;
    }
    if (maxImageExtentWidth == 0 || maxImageExtentHeight == 0) {
        return false;
    }
    if ((supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == 0) {
        return false;
    }
    return true;
}

VulkanWsiEvaluation evaluateVulkanWsiCandidates(const std::vector<VulkanWsiDeviceCandidate> &candidates,
                                                bool explicitVulkan) {
    VulkanWsiEvaluation out;
    if (candidates.empty()) {
        out.reason = QStringLiteral("Vulkan WSI validation failed: no Vulkan physical devices found");
        return out;
    }

    bool anySwapchain = false;
    bool anyPresentQueue = false;
    bool anyValidCaps = false;
    bool anyFormats = false;
    bool anyPresentModes = false;
    bool anyWsiCapable = false;

    for (const auto &cand : candidates) {
        const bool isHw = (cand.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU);
        if (isHw && cand.hasExternalMemoryFd) {
            out.hardwareExternalMem = true;
        }

        if (cand.hasSwapchainExtension) anySwapchain = true;
        if (cand.hasGraphicsQueue && cand.hasPresentQueue) anyPresentQueue = true;
        const bool capsOk = cand.surfaceCapabilitiesValid
                            && isSurfaceCapabilitiesValid(cand.minImageCount,
                                                          cand.maxImageCount,
                                                          cand.maxImageExtentWidth,
                                                          cand.maxImageExtentHeight,
                                                          cand.supportedUsageFlags);
        if (capsOk) anyValidCaps = true;
        if (cand.surfaceFormatCount > 0) anyFormats = true;
        if (cand.presentModeCount > 0) anyPresentModes = true;

        const bool wsiOk = cand.hasSwapchainExtension
                           && cand.hasGraphicsQueue
                           && cand.hasPresentQueue
                           && capsOk
                           && cand.surfaceFormatCount > 0
                           && cand.presentModeCount > 0;
        if (!wsiOk) {
            continue;
        }

        anyWsiCapable = true;
        const bool meetsModeRequirement = explicitVulkan || (isHw && cand.hasExternalMemoryFd);
        if (!meetsModeRequirement) {
            continue;
        }

        if (!out.usable) {
            out.usable = true;
            out.selectedDeviceName = cand.deviceName;
        }
        for (const QByteArray &ext : cand.interopExtensions) {
            if (!out.candidateInteropExtensions.contains(ext)) {
                out.candidateInteropExtensions.append(ext);
            }
        }
    }

    if (out.usable) {
        return out;
    }

    if (!anySwapchain) {
        out.reason = QStringLiteral("Vulkan WSI validation failed: VK_KHR_swapchain not supported");
    } else if (!anyPresentQueue) {
        out.reason = QStringLiteral("Vulkan WSI validation failed: no graphics/present queue supports surface");
    } else if (!anyValidCaps) {
        out.reason = QStringLiteral("Vulkan WSI validation failed: invalid VkSurfaceCapabilitiesKHR");
    } else if (!anyFormats) {
        out.reason = QStringLiteral("Vulkan WSI validation failed: no supported surface formats");
    } else if (!anyPresentModes) {
        out.reason = QStringLiteral("Vulkan WSI validation failed: no supported present modes");
    } else if (anyWsiCapable && !explicitVulkan) {
        out.reason = QStringLiteral("Vulkan WSI validation failed: no hardware Vulkan GPU with VK_KHR_external_memory_fd");
    } else {
        out.reason = QStringLiteral("Vulkan WSI validation failed: no physical device satisfied all swapchain and surface checks");
    }
    return out;
}

VulkanWsiEvaluation probeVulkanWsi(const QString &qpaPlatformName, bool explicitVulkan) {
    VulkanWsiEvaluation out;
    if (isHeadlessQpaPlatform(qpaPlatformName)) {
        out.skippedHeadless = true;
        out.reason = QStringLiteral("headless/offscreen QPA platform (%1); skipping Vulkan WSI probe")
                         .arg(qpaPlatformName.isEmpty() ? QStringLiteral("unknown") : qpaPlatformName);
        return out;
    }

    QVulkanInstance instance;
    instance.setApiVersion(QVersionNumber(1, 1));
    if (!instance.create()) {
        out.reason = QStringLiteral("Vulkan WSI validation failed: QVulkanInstance::create failed (%1)")
                         .arg(static_cast<int>(instance.errorCode()));
        return out;
    }

    const VkInstance vkInst = instance.vkInstance();
    if (vkInst == VK_NULL_HANDLE) {
        instance.destroy();
        out.reason = QStringLiteral("Vulkan WSI validation failed: null VkInstance from QVulkanInstance");
        return out;
    }

    auto fnSurfaceSupport = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>(
        vkGetInstanceProcAddr(vkInst, "vkGetPhysicalDeviceSurfaceSupportKHR"));
    auto fnSurfaceCaps = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
        vkGetInstanceProcAddr(vkInst, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    auto fnSurfaceFormats = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceFormatsKHR>(
        vkGetInstanceProcAddr(vkInst, "vkGetPhysicalDeviceSurfaceFormatsKHR"));
    auto fnPresentModes = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>(
        vkGetInstanceProcAddr(vkInst, "vkGetPhysicalDeviceSurfacePresentModesKHR"));

    if (!fnSurfaceSupport || !fnSurfaceCaps || !fnSurfaceFormats || !fnPresentModes) {
        instance.destroy();
        out.reason = QStringLiteral("Vulkan WSI validation failed: VK_KHR_surface entry points unavailable");
        return out;
    }

    std::vector<VulkanWsiDeviceCandidate> candidates;
    bool surfaceAvailable = false;
    {
        // Create an unshown native Vulkan surface strictly for WSI capability probing.
        // Never call show(); destroy the QWindow before QVulkanInstance::destroy() so Wayland
        // and XCB compositors see no ghost window or flicker.
        QWindow probeWindow;
        probeWindow.setSurfaceType(QSurface::VulkanSurface);
        probeWindow.setVulkanInstance(&instance);
        probeWindow.resize(1, 1);
        probeWindow.create();

        const VkSurfaceKHR surface = QVulkanInstance::surfaceForWindow(&probeWindow);
        if (surface != VK_NULL_HANDLE) {
            surfaceAvailable = true;

            static const char *kDesiredInteropExts[] = {
                "VK_KHR_external_memory_fd",
                "VK_EXT_external_memory_dma_buf",
                "VK_EXT_image_drm_format_modifier",
                "VK_KHR_external_semaphore_fd",
            };

            uint32_t devCount = 0;
            if (vkEnumeratePhysicalDevices(vkInst, &devCount, nullptr) == VK_SUCCESS && devCount > 0) {
                std::vector<VkPhysicalDevice> devs(devCount);
                if (vkEnumeratePhysicalDevices(vkInst, &devCount, devs.data()) == VK_SUCCESS && devCount > 0) {
                    candidates.reserve(devCount);
                    for (uint32_t i = 0; i < devCount; ++i) {
                        VulkanWsiDeviceCandidate cand;
                        VkPhysicalDeviceProperties props{};
                        vkGetPhysicalDeviceProperties(devs[i], &props);
                        cand.deviceName = QString::fromUtf8(props.deviceName);
                        cand.deviceType = props.deviceType;

                        uint32_t extCount = 0;
                        if (vkEnumerateDeviceExtensionProperties(devs[i], nullptr, &extCount, nullptr) == VK_SUCCESS
                            && extCount > 0) {
                            std::vector<VkExtensionProperties> exts(extCount);
                            if (vkEnumerateDeviceExtensionProperties(devs[i], nullptr, &extCount, exts.data())
                                == VK_SUCCESS) {
                                for (const auto &ext : exts) {
                                    if (std::strcmp(ext.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) {
                                        cand.hasSwapchainExtension = true;
                                    }
                                    for (const char *want : kDesiredInteropExts) {
                                        if (std::strcmp(ext.extensionName, want) == 0) {
                                            const QByteArray ba(want);
                                            if (!cand.interopExtensions.contains(ba)) {
                                                cand.interopExtensions.append(ba);
                                            }
                                            if (std::strcmp(want, "VK_KHR_external_memory_fd") == 0) {
                                                cand.hasExternalMemoryFd = true;
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        uint32_t qfCount = 0;
                        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qfCount, nullptr);
                        if (qfCount > 0) {
                            std::vector<VkQueueFamilyProperties> qfs(qfCount);
                            vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qfCount, qfs.data());
                            for (uint32_t q = 0; q < qfCount; ++q) {
                                if ((qfs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
                                    cand.hasGraphicsQueue = true;
                                }
                                VkBool32 presentSupported = VK_FALSE;
                                if (fnSurfaceSupport(devs[i], q, surface, &presentSupported) == VK_SUCCESS
                                    && presentSupported == VK_TRUE) {
                                    cand.hasPresentQueue = true;
                                }
                            }
                        }

                        VkSurfaceCapabilitiesKHR caps{};
                        if (fnSurfaceCaps(devs[i], surface, &caps) == VK_SUCCESS) {
                            cand.minImageCount = caps.minImageCount;
                            cand.maxImageCount = caps.maxImageCount;
                            cand.maxImageExtentWidth = caps.maxImageExtent.width;
                            cand.maxImageExtentHeight = caps.maxImageExtent.height;
                            cand.supportedUsageFlags = caps.supportedUsageFlags;
                            cand.surfaceCapabilitiesValid = isSurfaceCapabilitiesValid(
                                caps.minImageCount,
                                caps.maxImageCount,
                                caps.maxImageExtent.width,
                                caps.maxImageExtent.height,
                                caps.supportedUsageFlags);
                        }

                        uint32_t fmtCount = 0;
                        if (fnSurfaceFormats(devs[i], surface, &fmtCount, nullptr) == VK_SUCCESS) {
                            cand.surfaceFormatCount = fmtCount;
                        }

                        uint32_t modeCount = 0;
                        if (fnPresentModes(devs[i], surface, &modeCount, nullptr) == VK_SUCCESS) {
                            cand.presentModeCount = modeCount;
                        }

                        candidates.push_back(std::move(cand));
                    }
                }
            }
        }

        probeWindow.destroy();
        probeWindow.setVulkanInstance(nullptr);
    }

    instance.destroy();

    if (!surfaceAvailable) {
        out.reason = QStringLiteral("Vulkan WSI validation failed: QVulkanInstance::surfaceForWindow returned null surface");
        return out;
    }

    return evaluateVulkanWsiCandidates(candidates, explicitVulkan);
}

bool SceneGraphErrorFallbackGuard::shouldRetryWithOpenGl(bool isVulkanBackend,
                                                         bool alreadyRetriedInProcess,
                                                         const QString &envFlagValue) {
    if (!isVulkanBackend || alreadyRetriedInProcess) {
        return false;
    }
    return envFlagValue.trimmed() != QLatin1String("1");
}

QProcessEnvironment SceneGraphErrorFallbackGuard::buildRetryEnvironment(const QProcessEnvironment &baseEnv,
                                                                        const QString &reason) {
    QProcessEnvironment env = baseEnv;
    env.insert(QString::fromLatin1(kRetriedEnvVar), QStringLiteral("1"));
    env.insert(QStringLiteral("LUMA_RHI_BACKEND"), QStringLiteral("opengl"));
    env.insert(QStringLiteral("QSG_RHI_BACKEND"), QStringLiteral("opengl"));
    env.remove(QStringLiteral("QT_QUICK_BACKEND"));
    const QString cleanReason = reason.trimmed().left(256);
    if (!cleanReason.isEmpty()) {
        env.insert(QString::fromLatin1(kReasonEnvVar), cleanReason);
    }
    return env;
}

} // namespace luma
