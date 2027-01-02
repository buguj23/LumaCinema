#include "gpu/VulkanWsiProbe.hpp"

#include <QVersionNumber>
#include <QVulkanInstance>
#include <QWindow>

#include <algorithm>
#include <cstring>
#include <numeric>

namespace luma {

namespace {

int vulkanDeviceTypePriority(VkPhysicalDeviceType type) {
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
        return 0;
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
        return 1;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
        return 2;
    case VK_PHYSICAL_DEVICE_TYPE_OTHER:
        return 3;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:
        return 4;
    default:
        return 5;
    }
}

bool isNonZeroDeviceUuid(const QByteArray &uuid) {
    if (uuid.size() != VK_UUID_SIZE) {
        return false;
    }
    for (char c : uuid) {
        if (c != 0) {
            return true;
        }
    }
    return false;
}

bool isCandidateWsiEligible(const VulkanWsiDeviceCandidate &cand, bool explicitVulkan) {
    const bool capsOk = cand.surfaceCapabilitiesValid
                        && isSurfaceCapabilitiesValid(cand.minImageCount,
                                                      cand.maxImageCount,
                                                      cand.maxImageExtentWidth,
                                                      cand.maxImageExtentHeight,
                                                      cand.supportedUsageFlags);
    const bool wsiOk = cand.hasSwapchainExtension
                       && cand.hasGraphicsQueue
                       && cand.hasPresentQueue
                       && capsOk
                       && cand.surfaceFormatCount > 0
                       && cand.presentModeCount > 0;
    if (!wsiOk) {
        return false;
    }
    const bool isHw = (cand.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU);
    return explicitVulkan || (isHw && cand.hasExternalMemoryFd);
}

void queryPhysicalDeviceIdentity(VkPhysicalDevice dev,
                                 uint32_t index,
                                 VulkanWsiDeviceCandidate &cand) {
    cand.physicalDeviceIndex = index;

    VkPhysicalDeviceProperties baseProps{};
    vkGetPhysicalDeviceProperties(dev, &baseProps);
    cand.deviceName = QString::fromUtf8(baseProps.deviceName);
    cand.deviceType = baseProps.deviceType;
    cand.vendorId = baseProps.vendorID;
    cand.deviceId = baseProps.deviceID;

    if (baseProps.apiVersion >= VK_API_VERSION_1_1) {
        VkPhysicalDeviceIDProperties idProps{};
        idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
        VkPhysicalDeviceProperties2 props2{};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &idProps;
        vkGetPhysicalDeviceProperties2(dev, &props2);
        cand.deviceUuid = QByteArray(reinterpret_cast<const char *>(idProps.deviceUUID), VK_UUID_SIZE);
    }
}

} // namespace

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

std::vector<size_t> orderVulkanWsiCandidateIndices(const std::vector<VulkanWsiDeviceCandidate> &candidates) {
    std::vector<size_t> indices(candidates.size());
    std::iota(indices.begin(), indices.end(), 0);
    std::stable_sort(indices.begin(), indices.end(), [&candidates](size_t a, size_t b) {
        return vulkanDeviceTypePriority(candidates[a].deviceType)
               < vulkanDeviceTypePriority(candidates[b].deviceType);
    });
    return indices;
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
    bool anySwapchainCreateFailure = false;
    QString lastSwapchainCreateFailure;

    const std::vector<size_t> orderedIndices = orderVulkanWsiCandidateIndices(candidates);
    for (const size_t idx : orderedIndices) {
        const auto &cand = candidates[idx];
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
        if (cand.swapchainCreationAttempted && !cand.swapchainCreationSucceeded) {
            anySwapchainCreateFailure = true;
            lastSwapchainCreateFailure = QStringLiteral("vkCreateSwapchainKHR returned %1 on %2")
                                             .arg(cand.swapchainCreateResult)
                                             .arg(cand.deviceName);
            continue;
        }

        if (!out.usable) {
            out.usable = true;
            out.selectedDeviceName = cand.deviceName;
            out.selectedPhysicalDeviceIndex = (cand.physicalDeviceIndex != UINT32_MAX)
                                                  ? cand.physicalDeviceIndex
                                                  : static_cast<uint32_t>(idx);
            out.selectedVendorId = cand.vendorId;
            out.selectedDeviceId = cand.deviceId;
            out.selectedDeviceUuid = cand.deviceUuid;
            out.candidateInteropExtensions = cand.interopExtensions;
            break;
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
    } else if (anySwapchainCreateFailure) {
        out.reason = QStringLiteral("Vulkan WSI validation failed: %1").arg(lastSwapchainCreateFailure);
    } else if (anyWsiCapable && !explicitVulkan) {
        out.reason = QStringLiteral("Vulkan WSI validation failed: no hardware Vulkan GPU with VK_KHR_external_memory_fd");
    } else {
        out.reason = QStringLiteral("Vulkan WSI validation failed: no physical device satisfied all swapchain and surface checks");
    }
    return out;
}

VulkanWsiEvaluation evaluateVulkanWsiWithSwapchainProbe(
    std::vector<VulkanWsiDeviceCandidate> candidates,
    bool explicitVulkan,
    const std::function<bool(VulkanWsiDeviceCandidate &)> &swapchainSmokeProbe) {
    if (swapchainSmokeProbe) {
        const std::vector<size_t> probeOrder = orderVulkanWsiCandidateIndices(candidates);
        for (const size_t idx : probeOrder) {
            auto &cand = candidates[idx];
            if (!isCandidateWsiEligible(cand, explicitVulkan)) {
                continue;
            }
            const bool ok = swapchainSmokeProbe(cand);
            cand.swapchainCreationAttempted = true;
            if (!ok) {
                cand.swapchainCreationSucceeded = false;
            }
            if (cand.swapchainCreationSucceeded) {
                // Short-circuit as soon as the first eligible prioritized GPU passes
                // so lower-priority sleeping discrete GPUs are never woken.
                break;
            }
        }
    }
    return evaluateVulkanWsiCandidates(candidates, explicitVulkan);
}

VkPhysicalDevice findMatchingPhysicalDevice(VkInstance instance,
                                            uint32_t preferredIndex,
                                            uint32_t vendorId,
                                            uint32_t deviceId,
                                            const QByteArray &deviceUuid) {
    if (instance == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }

    uint32_t devCount = 0;
    if (vkEnumeratePhysicalDevices(instance, &devCount, nullptr) != VK_SUCCESS || devCount == 0) {
        return VK_NULL_HANDLE;
    }
    std::vector<VkPhysicalDevice> devs(devCount);
    if (vkEnumeratePhysicalDevices(instance, &devCount, devs.data()) != VK_SUCCESS || devCount == 0) {
        return VK_NULL_HANDLE;
    }

    const bool hasTargetUuid = isNonZeroDeviceUuid(deviceUuid);
    if (hasTargetUuid) {
        for (VkPhysicalDevice dev : devs) {
            VkPhysicalDeviceProperties baseProps{};
            vkGetPhysicalDeviceProperties(dev, &baseProps);
            if (baseProps.apiVersion < VK_API_VERSION_1_1) {
                continue;
            }
            VkPhysicalDeviceIDProperties idProps{};
            idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
            VkPhysicalDeviceProperties2 props2{};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = &idProps;
            vkGetPhysicalDeviceProperties2(dev, &props2);
            const QByteArray devUuid(reinterpret_cast<const char *>(idProps.deviceUUID), VK_UUID_SIZE);
            if (devUuid == deviceUuid) {
                return dev;
            }
        }
        return VK_NULL_HANDLE;
    }

    if (preferredIndex < devCount) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(devs[preferredIndex], &props);
        const bool vendorMatch = (vendorId == 0 || props.vendorID == vendorId);
        const bool deviceMatch = (deviceId == 0 || props.deviceID == deviceId);
        if (vendorMatch && deviceMatch) {
            return devs[preferredIndex];
        }
    }

    if (vendorId != 0) {
        for (VkPhysicalDevice dev : devs) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(dev, &props);
            if (props.vendorID == vendorId && (deviceId == 0 || props.deviceID == deviceId)) {
                return dev;
            }
        }
    }

    return VK_NULL_HANDLE;
}

VulkanWsiEvaluation probeVulkanWsi(const QString &qpaPlatformName,
                                   bool explicitVulkan,
                                   std::unique_ptr<QVulkanInstance> *retainedInstance) {
    if (retainedInstance) {
        retainedInstance->reset();
    }

    VulkanWsiEvaluation out;
    if (isHeadlessQpaPlatform(qpaPlatformName)) {
        out.skippedHeadless = true;
        out.reason = QStringLiteral("headless/offscreen QPA platform (%1); skipping Vulkan WSI probe")
                         .arg(qpaPlatformName.isEmpty() ? QStringLiteral("unknown") : qpaPlatformName);
        return out;
    }

    auto instance = std::make_unique<QVulkanInstance>();
    instance->setApiVersion(QVersionNumber(1, 1));
    if (!instance->create()) {
        out.reason = QStringLiteral("Vulkan WSI validation failed: QVulkanInstance::create failed (%1)")
                         .arg(static_cast<int>(instance->errorCode()));
        return out;
    }

    const VkInstance vkInst = instance->vkInstance();
    if (vkInst == VK_NULL_HANDLE) {
        instance->destroy();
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
        instance->destroy();
        out.reason = QStringLiteral("Vulkan WSI validation failed: VK_KHR_surface entry points unavailable");
        return out;
    }

    struct DeviceProbeAux {
        VkPhysicalDevice physDev = VK_NULL_HANDLE;
        uint32_t gfxFamily = UINT32_MAX;
        uint32_t presentFamily = UINT32_MAX;
        VkSurfaceCapabilitiesKHR caps{};
    };

    std::vector<VulkanWsiDeviceCandidate> candidates;
    std::vector<DeviceProbeAux> auxList;
    bool surfaceAvailable = false;
    {
        // Create an unshown native Vulkan surface strictly for WSI capability probing.
        // Never call show(); destroy the QWindow before QVulkanInstance::destroy() so Wayland
        // and XCB compositors see no ghost window or flicker.
        QWindow probeWindow;
        probeWindow.setSurfaceType(QSurface::VulkanSurface);
        probeWindow.setVulkanInstance(instance.get());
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
                    auxList.reserve(devCount);
                    for (uint32_t i = 0; i < devCount; ++i) {
                        VulkanWsiDeviceCandidate cand;
                        DeviceProbeAux aux;
                        aux.physDev = devs[i];
                        queryPhysicalDeviceIdentity(devs[i], i, cand);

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

                        // Single-pass queue-family query: collect both capability flags and
                        // selected graphics/present family indices so Pass 2 never re-queries.
                        uint32_t qfCount = 0;
                        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qfCount, nullptr);
                        if (qfCount > 0) {
                            std::vector<VkQueueFamilyProperties> qfs(qfCount);
                            vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qfCount, qfs.data());
                            bool foundCombined = false;
                            for (uint32_t q = 0; q < qfCount; ++q) {
                                const bool hasGfx = (qfs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
                                if (hasGfx) {
                                    cand.hasGraphicsQueue = true;
                                }
                                VkBool32 presentSupported = VK_FALSE;
                                const bool hasPres =
                                    fnSurfaceSupport(devs[i], q, surface, &presentSupported) == VK_SUCCESS
                                    && presentSupported == VK_TRUE;
                                if (hasPres) {
                                    cand.hasPresentQueue = true;
                                }
                                if (hasGfx && hasPres && !foundCombined) {
                                    aux.gfxFamily = q;
                                    aux.presentFamily = q;
                                    foundCombined = true;
                                } else if (!foundCombined) {
                                    if (hasGfx && aux.gfxFamily == UINT32_MAX) {
                                        aux.gfxFamily = q;
                                    }
                                    if (hasPres && aux.presentFamily == UINT32_MAX) {
                                        aux.presentFamily = q;
                                    }
                                }
                            }
                        }

                        if (fnSurfaceCaps(devs[i], surface, &aux.caps) == VK_SUCCESS) {
                            cand.minImageCount = aux.caps.minImageCount;
                            cand.maxImageCount = aux.caps.maxImageCount;
                            cand.maxImageExtentWidth = aux.caps.maxImageExtent.width;
                            cand.maxImageExtentHeight = aux.caps.maxImageExtent.height;
                            cand.supportedUsageFlags = aux.caps.supportedUsageFlags;
                            cand.surfaceCapabilitiesValid = isSurfaceCapabilitiesValid(
                                aux.caps.minImageCount,
                                aux.caps.maxImageCount,
                                aux.caps.maxImageExtent.width,
                                aux.caps.maxImageExtent.height,
                                aux.caps.supportedUsageFlags);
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
                        auxList.push_back(aux);
                    }
                }
            }

            // Pass 2: Real swapchain creation smoke check in prioritized order (iGPU before dGPU),
            // reusing Pass 1 queue families and short-circuiting on the first working GPU.
            out = evaluateVulkanWsiWithSwapchainProbe(
                std::move(candidates),
                explicitVulkan,
                [&](VulkanWsiDeviceCandidate &cand) -> bool {
                    if (cand.physicalDeviceIndex >= auxList.size()) {
                        cand.swapchainCreationSucceeded = false;
                        cand.swapchainCreateResult = static_cast<int32_t>(VK_ERROR_INITIALIZATION_FAILED);
                        return false;
                    }
                    const DeviceProbeAux &aux = auxList[cand.physicalDeviceIndex];
                    if (aux.gfxFamily == UINT32_MAX || aux.presentFamily == UINT32_MAX) {
                        cand.swapchainCreationSucceeded = false;
                        cand.swapchainCreateResult = static_cast<int32_t>(VK_ERROR_INITIALIZATION_FAILED);
                        return false;
                    }

                    const float queuePriority = 1.0f;
                    VkDeviceQueueCreateInfo queueInfos[2]{};
                    uint32_t queueInfoCount = 1;
                    queueInfos[0].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
                    queueInfos[0].queueFamilyIndex = aux.gfxFamily;
                    queueInfos[0].queueCount = 1;
                    queueInfos[0].pQueuePriorities = &queuePriority;
                    if (aux.presentFamily != aux.gfxFamily) {
                        queueInfos[1].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
                        queueInfos[1].queueFamilyIndex = aux.presentFamily;
                        queueInfos[1].queueCount = 1;
                        queueInfos[1].pQueuePriorities = &queuePriority;
                        queueInfoCount = 2;
                    }

                    const char *swapchainExt = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
                    VkDeviceCreateInfo devInfo{};
                    devInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
                    devInfo.queueCreateInfoCount = queueInfoCount;
                    devInfo.pQueueCreateInfos = queueInfos;
                    devInfo.enabledExtensionCount = 1;
                    devInfo.ppEnabledExtensionNames = &swapchainExt;

                    cand.swapchainCreationAttempted = true;
                    VkDevice probeDev = VK_NULL_HANDLE;
                    const VkResult devRes = vkCreateDevice(aux.physDev, &devInfo, nullptr, &probeDev);
                    if (devRes != VK_SUCCESS || probeDev == VK_NULL_HANDLE) {
                        cand.swapchainCreationSucceeded = false;
                        cand.swapchainCreateResult = static_cast<int32_t>(devRes);
                        return false;
                    }

                    auto fnCreateSwapchain = reinterpret_cast<PFN_vkCreateSwapchainKHR>(
                        vkGetDeviceProcAddr(probeDev, "vkCreateSwapchainKHR"));
                    auto fnDestroySwapchain = reinterpret_cast<PFN_vkDestroySwapchainKHR>(
                        vkGetDeviceProcAddr(probeDev, "vkDestroySwapchainKHR"));
                    std::vector<VkSurfaceFormatKHR> formats(cand.surfaceFormatCount);
                    uint32_t actualFmtCount = cand.surfaceFormatCount;
                    std::vector<VkPresentModeKHR> modes(cand.presentModeCount);
                    uint32_t actualModeCount = cand.presentModeCount;
                    const VkResult fmtRes = fnSurfaceFormats(aux.physDev, surface, &actualFmtCount, formats.data());
                    const VkResult modeRes = fnPresentModes(aux.physDev, surface, &actualModeCount, modes.data());
                    if (!fnCreateSwapchain || !fnDestroySwapchain
                        || fmtRes != VK_SUCCESS || actualFmtCount == 0
                        || modeRes != VK_SUCCESS || actualModeCount == 0) {
                        cand.swapchainCreationSucceeded = false;
                        cand.swapchainCreateResult = static_cast<int32_t>(VK_ERROR_INITIALIZATION_FAILED);
                    } else {
                        VkSurfaceFormatKHR chosenFmt = formats[0];
                        for (uint32_t f = 0; f < actualFmtCount; ++f) {
                            if (formats[f].format == VK_FORMAT_B8G8R8A8_UNORM
                                && formats[f].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                                chosenFmt = formats[f];
                                break;
                            }
                        }
                        VkPresentModeKHR chosenMode = modes[0];
                        for (uint32_t m = 0; m < actualModeCount; ++m) {
                            if (modes[m] == VK_PRESENT_MODE_FIFO_KHR) {
                                chosenMode = VK_PRESENT_MODE_FIFO_KHR;
                                break;
                            }
                        }
                        VkExtent2D extent = aux.caps.currentExtent;
                        if (extent.width == UINT32_MAX || extent.height == UINT32_MAX) {
                            extent.width = qBound(aux.caps.minImageExtent.width, 64u, aux.caps.maxImageExtent.width);
                            extent.height = qBound(aux.caps.minImageExtent.height, 64u, aux.caps.maxImageExtent.height);
                        }
                        uint32_t imageCount = aux.caps.minImageCount;
                        if (aux.caps.maxImageCount != 0 && imageCount > aux.caps.maxImageCount) {
                            imageCount = aux.caps.maxImageCount;
                        }
                        const uint32_t families[2] = {aux.gfxFamily, aux.presentFamily};
                        VkSwapchainCreateInfoKHR scInfo{};
                        scInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
                        scInfo.surface = surface;
                        scInfo.minImageCount = imageCount;
                        scInfo.imageFormat = chosenFmt.format;
                        scInfo.imageColorSpace = chosenFmt.colorSpace;
                        scInfo.imageExtent = extent;
                        scInfo.imageArrayLayers = 1;
                        scInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                        if (aux.gfxFamily != aux.presentFamily) {
                            scInfo.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
                            scInfo.queueFamilyIndexCount = 2;
                            scInfo.pQueueFamilyIndices = families;
                        } else {
                            scInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
                        }
                        scInfo.preTransform = aux.caps.currentTransform;
                        scInfo.compositeAlpha = (aux.caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) != 0
                                                    ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                                    : static_cast<VkCompositeAlphaFlagBitsKHR>(
                                                          aux.caps.supportedCompositeAlpha & (~aux.caps.supportedCompositeAlpha + 1));
                        scInfo.presentMode = chosenMode;
                        scInfo.clipped = VK_TRUE;

                        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
                        const VkResult scRes = fnCreateSwapchain(probeDev, &scInfo, nullptr, &swapchain);
                        cand.swapchainCreateResult = static_cast<int32_t>(scRes);
                        cand.swapchainCreationSucceeded = (scRes == VK_SUCCESS && swapchain != VK_NULL_HANDLE);
                        if (swapchain != VK_NULL_HANDLE) {
                            fnDestroySwapchain(probeDev, swapchain, nullptr);
                        }
                    }
                    vkDestroyDevice(probeDev, nullptr);
                    return cand.swapchainCreationSucceeded;
                });
        }

        probeWindow.destroy();
        probeWindow.setVulkanInstance(nullptr);
    }

    if (!surfaceAvailable) {
        instance->destroy();
        out.reason = QStringLiteral("Vulkan WSI validation failed: QVulkanInstance::surfaceForWindow returned null surface");
        return out;
    }

    if (out.usable && retainedInstance != nullptr) {
        *retainedInstance = std::move(instance);
    } else {
        instance->destroy();
    }

    return out;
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
