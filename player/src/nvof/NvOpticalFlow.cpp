#include "nvof/NvOpticalFlow.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>

// Older Vulkan headers (e.g. Ubuntu 24.04) only expose the historic
// VK_FORMAT_R16G16_S10_5_NV alias for the optical-flow vector format.
#ifndef VK_FORMAT_R16G16_SFIXED5_NV
#define VK_FORMAT_R16G16_SFIXED5_NV VK_FORMAT_R16G16_S10_5_NV
#endif

namespace luma {

namespace {

std::string lowerCopy(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

void setErr(std::string *error, const std::string &msg) {
    if (error) *error = msg;
}

struct FormatList {
    std::vector<VkFormat> formats;
};

} // namespace

NvOpticalFlow::NvOpticalFlow() = default;

NvOpticalFlow::~NvOpticalFlow() {
    shutdown();
}

bool NvOpticalFlow::initialize(std::string *error, const std::string &preferredDevice, bool fastPerformance) {
    shutdown();
    m_perfLevel = fastPerformance ? VK_OPTICAL_FLOW_PERFORMANCE_LEVEL_FAST_NV
                                  : VK_OPTICAL_FLOW_PERFORMANCE_LEVEL_MEDIUM_NV;

    VkApplicationInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "LumaCinema NVOF";
    ai.applicationVersion = 1;
    ai.pEngineName = "LumaCinema";
    ai.engineVersion = 1;
    ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai;
    VkResult r = vkCreateInstance(&ici, nullptr, &m_instance);
    if (r != VK_SUCCESS) {
        setErr(error, "vkCreateInstance failed: " + std::to_string(int(r)));
        return false;
    }

    uint32_t devCount = 0;
    r = vkEnumeratePhysicalDevices(m_instance, &devCount, nullptr);
    if (r != VK_SUCCESS || devCount == 0) {
        setErr(error, "No Vulkan physical devices found");
        shutdown();
        return false;
    }
    std::vector<VkPhysicalDevice> devices(devCount);
    vkEnumeratePhysicalDevices(m_instance, &devCount, devices.data());

    const std::string wanted = lowerCopy(preferredDevice);
    VkPhysicalDevice bestPhys = VK_NULL_HANDLE;
    uint32_t bestQueueFamily = 0;
    VkPhysicalDeviceProperties bestProps{};
    VkPhysicalDeviceOpticalFlowPropertiesNV bestOf{};
    int bestScore = -1;
    std::string lastReason = "No NVIDIA GPU exposing VK_NV_optical_flow was found";

    for (VkPhysicalDevice pd : devices) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(pd, &props);
        const std::string devName = props.deviceName;
        if (!wanted.empty() && lowerCopy(devName).find(wanted) == std::string::npos) {
            continue;
        }
        uint32_t extCount = 0;
        vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> exts(extCount);
        vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, exts.data());
        bool hasOfExt = false;
        for (const auto &e : exts) {
            if (std::strcmp(e.extensionName, VK_NV_OPTICAL_FLOW_EXTENSION_NAME) == 0) {
                hasOfExt = true;
                break;
            }
        }
        if (!hasOfExt) {
            lastReason = devName + " lacks VK_NV_optical_flow";
            continue;
        }
        VkPhysicalDeviceOpticalFlowFeaturesNV features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV;
        VkPhysicalDeviceFeatures2 f2{};
        f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        f2.pNext = &features;
        vkGetPhysicalDeviceFeatures2(pd, &f2);
        if (!features.opticalFlow) {
            lastReason = devName + " reports opticalFlow=false";
            continue;
        }
        VkPhysicalDeviceOpticalFlowPropertiesNV ofp{};
        ofp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_PROPERTIES_NV;
        VkPhysicalDeviceProperties2 p2{};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &ofp;
        vkGetPhysicalDeviceProperties2(pd, &p2);
        if (!(ofp.supportedOutputGridSizes & VK_OPTICAL_FLOW_GRID_SIZE_1X1_BIT_NV)) {
            lastReason = devName + " lacks 1x1 optical-flow output grid";
            continue;
        }
        uint32_t qCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qCount, nullptr);
        std::vector<VkQueueFamilyProperties> qfams(qCount);
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qCount, qfams.data());
        uint32_t qfi = ~0u;
        for (uint32_t i = 0; i < qCount; ++i) {
            if (qfams[i].queueFlags & VK_QUEUE_OPTICAL_FLOW_BIT_NV) {
                qfi = i;
                break;
            }
        }
        if (qfi == ~0u) {
            lastReason = devName + " has no optical-flow queue family";
            continue;
        }
        int score = 1;
        if (props.vendorID == 0x10de) score += 1000;
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score += 500;
        if (!wanted.empty() && lowerCopy(devName).find(wanted) != std::string::npos) score += 5000;
        if (score > bestScore) {
            bestScore = score;
            bestPhys = pd;
            bestQueueFamily = qfi;
            bestProps = props;
            bestOf = ofp;
        }
    }

    if (bestPhys == VK_NULL_HANDLE) {
        setErr(error, lastReason);
        shutdown();
        return false;
    }
    m_physDev = bestPhys;
    m_queueFamily = bestQueueFamily;
    m_deviceName = bestProps.deviceName;
    m_minWidth = int(bestOf.minWidth ? bestOf.minWidth : 32);
    m_minHeight = int(bestOf.minHeight ? bestOf.minHeight : 32);
    m_maxWidth = int(bestOf.maxWidth ? bestOf.maxWidth : 8192);
    m_maxHeight = int(bestOf.maxHeight ? bestOf.maxHeight : 8192);

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = m_queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkPhysicalDeviceOpticalFlowFeaturesNV ofFeatures{};
    ofFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV;
    ofFeatures.opticalFlow = VK_TRUE;
    const char *extNames[] = {VK_NV_OPTICAL_FLOW_EXTENSION_NAME};
    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &ofFeatures;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = extNames;
    r = vkCreateDevice(m_physDev, &dci, nullptr, &m_device);
    if (r != VK_SUCCESS) {
        setErr(error, "vkCreateDevice(VK_NV_optical_flow) failed: " + std::to_string(int(r)));
        shutdown();
        return false;
    }
    vkGetDeviceQueue(m_device, m_queueFamily, 0, &m_queue);

    m_createSession = reinterpret_cast<PFN_vkCreateOpticalFlowSessionNV>(
        vkGetDeviceProcAddr(m_device, "vkCreateOpticalFlowSessionNV"));
    m_destroySession = reinterpret_cast<PFN_vkDestroyOpticalFlowSessionNV>(
        vkGetDeviceProcAddr(m_device, "vkDestroyOpticalFlowSessionNV"));
    m_bindImage = reinterpret_cast<PFN_vkBindOpticalFlowSessionImageNV>(
        vkGetDeviceProcAddr(m_device, "vkBindOpticalFlowSessionImageNV"));
    m_execute = reinterpret_cast<PFN_vkCmdOpticalFlowExecuteNV>(
        vkGetDeviceProcAddr(m_device, "vkCmdOpticalFlowExecuteNV"));
    if (!m_createSession || !m_destroySession || !m_bindImage || !m_execute) {
        setErr(error, "Failed to resolve VK_NV_optical_flow device functions");
        shutdown();
        return false;
    }

    // Verify required image formats (BGRA8 input, R16G16_SFIXED5_NV flow output).
    auto instFn = reinterpret_cast<PFN_vkGetPhysicalDeviceOpticalFlowImageFormatsNV>(
        vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceOpticalFlowImageFormatsNV"));
    if (!instFn) {
        setErr(error, "vkGetPhysicalDeviceOpticalFlowImageFormatsNV unavailable");
        shutdown();
        return false;
    }
    VkOpticalFlowImageFormatInfoNV fi{};
    fi.sType = VK_STRUCTURE_TYPE_OPTICAL_FLOW_IMAGE_FORMAT_INFO_NV;
    fi.usage = VK_OPTICAL_FLOW_USAGE_INPUT_BIT_NV;
    uint32_t count = 0;
    if (instFn(m_physDev, &fi, &count, nullptr) != VK_SUCCESS || count == 0) {
        setErr(error, "Optical flow input format query failed");
        shutdown();
        return false;
    }
    std::vector<VkOpticalFlowImageFormatPropertiesNV> fprops(count);
    for (auto &p : fprops) {
        p.sType = VK_STRUCTURE_TYPE_OPTICAL_FLOW_IMAGE_FORMAT_PROPERTIES_NV;
        p.pNext = nullptr;
    }
    instFn(m_physDev, &fi, &count, fprops.data());
    bool hasBgra = false;
    for (const auto &p : fprops) {
        if (p.format == VK_FORMAT_B8G8R8A8_UNORM) hasBgra = true;
    }
    if (!hasBgra) {
        setErr(error, "Optical flow engine does not accept VK_FORMAT_B8G8R8A8_UNORM input");
        shutdown();
        return false;
    }
    fi.usage = VK_OPTICAL_FLOW_USAGE_OUTPUT_BIT_NV;
    count = 0;
    if (instFn(m_physDev, &fi, &count, nullptr) != VK_SUCCESS || count == 0) {
        setErr(error, "Optical flow output format query failed");
        shutdown();
        return false;
    }
    fprops.assign(count, {});
    for (auto &p : fprops) {
        p.sType = VK_STRUCTURE_TYPE_OPTICAL_FLOW_IMAGE_FORMAT_PROPERTIES_NV;
        p.pNext = nullptr;
    }
    instFn(m_physDev, &fi, &count, fprops.data());
    bool hasFlowFormat = false;
    for (const auto &p : fprops) {
        if (p.format == VK_FORMAT_R16G16_SFIXED5_NV) hasFlowFormat = true;
    }
    if (!hasFlowFormat) {
        setErr(error, "Optical flow engine does not support VK_FORMAT_R16G16_SFIXED5_NV");
        shutdown();
        return false;
    }

    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = m_queueFamily;
    r = vkCreateCommandPool(m_device, &cpci, nullptr, &m_pool);
    if (r != VK_SUCCESS) {
        setErr(error, "vkCreateCommandPool failed: " + std::to_string(int(r)));
        shutdown();
        return false;
    }
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = m_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    r = vkAllocateCommandBuffers(m_device, &cbai, &m_cb);
    if (r != VK_SUCCESS) {
        setErr(error, "vkAllocateCommandBuffers failed: " + std::to_string(int(r)));
        shutdown();
        return false;
    }
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    r = vkCreateFence(m_device, &fci, nullptr, &m_fence);
    if (r != VK_SUCCESS) {
        setErr(error, "vkCreateFence failed: " + std::to_string(int(r)));
        shutdown();
        return false;
    }
    m_available = true;
    return true;
}

void NvOpticalFlow::destroyResources() {
    if (m_device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(m_device);
    }
    auto destroyImageRes = [&](VkImage &img, VkDeviceMemory &mem, VkImageView &view) {
        if (view != VK_NULL_HANDLE) {
            vkDestroyImageView(m_device, view, nullptr);
            view = VK_NULL_HANDLE;
        }
        if (img != VK_NULL_HANDLE) {
            vkDestroyImage(m_device, img, nullptr);
            img = VK_NULL_HANDLE;
        }
        if (mem != VK_NULL_HANDLE) {
            vkFreeMemory(m_device, mem, nullptr);
            mem = VK_NULL_HANDLE;
        }
    };
    auto destroyBufRes = [&](VkBuffer &buf, VkDeviceMemory &mem, uint8_t *&map) {
        if (mem != VK_NULL_HANDLE && map) {
            vkUnmapMemory(m_device, mem);
            map = nullptr;
        }
        if (buf != VK_NULL_HANDLE) {
            vkDestroyBuffer(m_device, buf, nullptr);
            buf = VK_NULL_HANDLE;
        }
        if (mem != VK_NULL_HANDLE) {
            vkFreeMemory(m_device, mem, nullptr);
            mem = VK_NULL_HANDLE;
        }
    };
    destroyImageRes(m_imgInput, m_memInput, m_viewInput);
    destroyImageRes(m_imgRef, m_memRef, m_viewRef);
    destroyImageRes(m_imgFwd, m_memFwd, m_viewFwd);
    destroyImageRes(m_imgBwd, m_memBwd, m_viewBwd);
    destroyBufRes(m_stgInput, m_stgMemInput, m_mapInput);
    destroyBufRes(m_stgRef, m_stgMemRef, m_mapRef);
    destroyBufRes(m_stgFwd, m_stgMemFwd, m_mapFwd);
    destroyBufRes(m_stgBwd, m_stgMemBwd, m_mapBwd);
    if (m_device != VK_NULL_HANDLE) {
        if (m_sessFwd != VK_NULL_HANDLE && m_destroySession) {
            m_destroySession(m_device, m_sessFwd, nullptr);
        }
        if (m_sessBwd != VK_NULL_HANDLE && m_destroySession) {
            m_destroySession(m_device, m_sessBwd, nullptr);
        }
    }
    m_sessFwd = VK_NULL_HANDLE;
    m_sessBwd = VK_NULL_HANDLE;
    m_width = m_height = m_padWidth = m_padHeight = 0;
    m_firstCompute = true;
}

void NvOpticalFlow::destroyDevice() {
    if (m_device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(m_device);
        if (m_fence != VK_NULL_HANDLE) {
            vkDestroyFence(m_device, m_fence, nullptr);
            m_fence = VK_NULL_HANDLE;
        }
        if (m_pool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(m_device, m_pool, nullptr);
            m_pool = VK_NULL_HANDLE;
            m_cb = VK_NULL_HANDLE;
        }
        vkDestroyDevice(m_device, nullptr);
        m_device = VK_NULL_HANDLE;
    }
    m_queue = VK_NULL_HANDLE;
    m_physDev = VK_NULL_HANDLE;
    m_createSession = nullptr;
    m_destroySession = nullptr;
    m_bindImage = nullptr;
    m_execute = nullptr;
    m_available = false;
}

void NvOpticalFlow::shutdown() {
    if (m_device != VK_NULL_HANDLE) {
        destroyResources();
    }
    if (m_instance != VK_NULL_HANDLE || m_device != VK_NULL_HANDLE) {
        destroyDevice();
    }
    if (m_instance != VK_NULL_HANDLE) {
        vkDestroyInstance(m_instance, nullptr);
        m_instance = VK_NULL_HANDLE;
    }
    m_deviceName.clear();
}

bool NvOpticalFlow::ensureResources(int width, int height, std::string *error) {
    if (!isDeviceUsable()) {
        setErr(error, "Optical flow device not initialized");
        return false;
    }
    if (width <= 0 || height <= 0) {
        setErr(error, "Invalid optical flow frame dimensions");
        return false;
    }
    if (width > m_maxWidth || height > m_maxHeight) {
        setErr(error, "Frame " + std::to_string(width) + "x" + std::to_string(height)
                          + " exceeds VK_NV_optical_flow maximum " + std::to_string(m_maxWidth)
                          + "x" + std::to_string(m_maxHeight));
        return false;
    }
    const int pw = std::max(width, m_minWidth);
    const int ph = std::max(height, m_minHeight);
    if (m_width == width && m_height == height && m_padWidth == pw && m_padHeight == ph
        && m_imgInput != VK_NULL_HANDLE) {
        return true;
    }
    destroyResources();

    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(m_physDev, &memProps);
    auto findMemType = [&](uint32_t bits, VkMemoryPropertyFlags want) -> uint32_t {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((bits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & want) == want) {
                return i;
            }
        }
        return ~0u;
    };
    auto createImage = [&](VkFormat fmt, VkImageUsageFlags usage, VkImage &img,
                           VkDeviceMemory &mem, VkImageView &view) -> bool {
        VkImageCreateInfo ii{};
        ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = fmt;
        ii.extent = {uint32_t(pw), uint32_t(ph), 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = usage;
        ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkResult r = vkCreateImage(m_device, &ii, nullptr, &img);
        if (r != VK_SUCCESS) {
            setErr(error, "vkCreateImage(optical flow) failed: " + std::to_string(int(r)));
            return false;
        }
        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(m_device, img, &mr);
        uint32_t mt = findMemType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == ~0u) mt = findMemType(mr.memoryTypeBits, 0);
        if (mt == ~0u) {
            setErr(error, "No Vulkan memory type for optical flow image");
            return false;
        }
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mt;
        r = vkAllocateMemory(m_device, &mai, nullptr, &mem);
        if (r != VK_SUCCESS) {
            setErr(error, "vkAllocateMemory(optical flow image) failed: " + std::to_string(int(r)));
            return false;
        }
        vkBindImageMemory(m_device, img, mem, 0);
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = fmt;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        r = vkCreateImageView(m_device, &vi, nullptr, &view);
        if (r != VK_SUCCESS) {
            setErr(error, "vkCreateImageView(optical flow) failed: " + std::to_string(int(r)));
            return false;
        }
        return true;
    };
    auto createBuffer = [&](VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer &buf,
                            VkDeviceMemory &mem, uint8_t *&map) -> bool {
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = size;
        bi.usage = usage;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkResult r = vkCreateBuffer(m_device, &bi, nullptr, &buf);
        if (r != VK_SUCCESS) {
            setErr(error, "vkCreateBuffer(optical flow staging) failed: " + std::to_string(int(r)));
            return false;
        }
        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(m_device, buf, &mr);
        uint32_t mt = findMemType(mr.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mt == ~0u) {
            setErr(error, "No host-visible coherent Vulkan memory for optical flow staging");
            return false;
        }
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mt;
        r = vkAllocateMemory(m_device, &mai, nullptr, &mem);
        if (r != VK_SUCCESS) {
            setErr(error, "vkAllocateMemory(optical flow staging) failed: " + std::to_string(int(r)));
            return false;
        }
        vkBindBufferMemory(m_device, buf, mem, 0);
        void *mapped = nullptr;
        r = vkMapMemory(m_device, mem, 0, size, 0, &mapped);
        if (r != VK_SUCCESS) {
            setErr(error, "vkMapMemory(optical flow staging) failed: " + std::to_string(int(r)));
            return false;
        }
        map = static_cast<uint8_t *>(mapped);
        return true;
    };

    const VkImageUsageFlags imgUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT
                                       | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkDeviceSize frameBytes = VkDeviceSize(pw) * VkDeviceSize(ph) * 4;
    if (!createImage(VK_FORMAT_B8G8R8A8_UNORM, imgUsage, m_imgInput, m_memInput, m_viewInput)
        || !createImage(VK_FORMAT_B8G8R8A8_UNORM, imgUsage, m_imgRef, m_memRef, m_viewRef)
        || !createImage(VK_FORMAT_R16G16_SFIXED5_NV, imgUsage, m_imgFwd, m_memFwd, m_viewFwd)
        || !createImage(VK_FORMAT_R16G16_SFIXED5_NV, imgUsage, m_imgBwd, m_memBwd, m_viewBwd)
        || !createBuffer(frameBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, m_stgInput, m_stgMemInput, m_mapInput)
        || !createBuffer(frameBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, m_stgRef, m_stgMemRef, m_mapRef)
        || !createBuffer(frameBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, m_stgFwd, m_stgMemFwd, m_mapFwd)
        || !createBuffer(frameBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, m_stgBwd, m_stgMemBwd, m_mapBwd)) {
        destroyResources();
        return false;
    }

    auto createSession = [&](VkOpticalFlowSessionNV &sess) -> bool {
        VkOpticalFlowSessionCreateInfoNV sci{};
        sci.sType = VK_STRUCTURE_TYPE_OPTICAL_FLOW_SESSION_CREATE_INFO_NV;
        sci.width = uint32_t(pw);
        sci.height = uint32_t(ph);
        sci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
        sci.flowVectorFormat = VK_FORMAT_R16G16_SFIXED5_NV;
        sci.costFormat = VK_FORMAT_UNDEFINED;
        sci.outputGridSize = VK_OPTICAL_FLOW_GRID_SIZE_1X1_BIT_NV;
        sci.hintGridSize = VK_OPTICAL_FLOW_GRID_SIZE_1X1_BIT_NV;
        sci.performanceLevel = m_perfLevel;
        sci.flags = 0;
        VkResult r = m_createSession(m_device, &sci, nullptr, &sess);
        if (r != VK_SUCCESS) {
            setErr(error, "vkCreateOpticalFlowSessionNV failed: " + std::to_string(int(r)));
            return false;
        }
        return true;
    };
    if (!createSession(m_sessFwd) || !createSession(m_sessBwd)) {
        destroyResources();
        return false;
    }
    auto bind = [&](VkOpticalFlowSessionNV sess, VkOpticalFlowSessionBindingPointNV point,
                    VkImageView view) -> bool {
        VkResult r = m_bindImage(m_device, sess, point, view, VK_IMAGE_LAYOUT_GENERAL);
        if (r != VK_SUCCESS) {
            setErr(error, "vkBindOpticalFlowSessionImageNV failed: " + std::to_string(int(r)));
            return false;
        }
        return true;
    };
    if (!bind(m_sessFwd, VK_OPTICAL_FLOW_SESSION_BINDING_POINT_INPUT_NV, m_viewInput)
        || !bind(m_sessFwd, VK_OPTICAL_FLOW_SESSION_BINDING_POINT_REFERENCE_NV, m_viewRef)
        || !bind(m_sessFwd, VK_OPTICAL_FLOW_SESSION_BINDING_POINT_FLOW_VECTOR_NV, m_viewFwd)
        || !bind(m_sessBwd, VK_OPTICAL_FLOW_SESSION_BINDING_POINT_INPUT_NV, m_viewRef)
        || !bind(m_sessBwd, VK_OPTICAL_FLOW_SESSION_BINDING_POINT_REFERENCE_NV, m_viewInput)
        || !bind(m_sessBwd, VK_OPTICAL_FLOW_SESSION_BINDING_POINT_FLOW_VECTOR_NV, m_viewBwd)) {
        destroyResources();
        return false;
    }
    m_width = width;
    m_height = height;
    m_padWidth = pw;
    m_padHeight = ph;
    m_firstCompute = true;
    return true;
}

bool NvOpticalFlow::computePair(const uint8_t *inputBgra,
                                const uint8_t *refBgra,
                                int width,
                                int height,
                                std::vector<int16_t> &fwd,
                                std::vector<int16_t> &bwd,
                                std::string *error) {
    if (!inputBgra || !refBgra) {
        setErr(error, "Null frame pointer passed to optical flow");
        return false;
    }
    if (!ensureResources(width, height, error)) {
        return false;
    }
    const int pw = m_padWidth;
    const int ph = m_padHeight;
    const size_t rowBytes = size_t(width) * 4;
    const size_t padRowBytes = size_t(pw) * 4;
    for (int y = 0; y < ph; ++y) {
        uint8_t *dstI = m_mapInput + size_t(y) * padRowBytes;
        uint8_t *dstR = m_mapRef + size_t(y) * padRowBytes;
        if (y < height) {
            std::memcpy(dstI, inputBgra + size_t(y) * rowBytes, rowBytes);
            std::memcpy(dstR, refBgra + size_t(y) * rowBytes, rowBytes);
            if (padRowBytes > rowBytes) {
                std::memset(dstI + rowBytes, 0, padRowBytes - rowBytes);
                std::memset(dstR + rowBytes, 0, padRowBytes - rowBytes);
            }
        } else {
            std::memset(dstI, 0, padRowBytes);
            std::memset(dstR, 0, padRowBytes);
        }
    }

    VkResult r = vkResetCommandBuffer(m_cb, 0);
    if (r != VK_SUCCESS) {
        setErr(error, "vkResetCommandBuffer failed: " + std::to_string(int(r)));
        return false;
    }
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    r = vkBeginCommandBuffer(m_cb, &begin);
    if (r != VK_SUCCESS) {
        setErr(error, "vkBeginCommandBuffer(optical flow) failed: " + std::to_string(int(r)));
        return false;
    }

    const VkImageLayout prevLayout = m_firstCompute ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
    const VkAccessFlags prevAccess = m_firstCompute ? 0 : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    const VkPipelineStageFlags prevStage = m_firstCompute ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                                          : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    auto barrier = [&](VkImage img, VkImageLayout oldL, VkImageLayout newL,
                       VkAccessFlags srcA, VkAccessFlags dstA,
                       VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = oldL;
        b.newLayout = newL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.srcAccessMask = srcA;
        b.dstAccessMask = dstA;
        vkCmdPipelineBarrier(m_cb, srcS, dstS, 0, 0, nullptr, 0, nullptr, 1, &b);
    };

    // Upload both frames to device-local images.
    barrier(m_imgInput, prevLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, prevAccess,
            VK_ACCESS_TRANSFER_WRITE_BIT, prevStage, VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrier(m_imgRef, prevLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, prevAccess,
            VK_ACCESS_TRANSFER_WRITE_BIT, prevStage, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy reg{};
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent = {uint32_t(pw), uint32_t(ph), 1};
    vkCmdCopyBufferToImage(m_cb, m_stgInput, m_imgInput, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    vkCmdCopyBufferToImage(m_cb, m_stgRef, m_imgRef, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    barrier(m_imgInput, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    barrier(m_imgRef, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    barrier(m_imgFwd, prevLayout, VK_IMAGE_LAYOUT_GENERAL, prevAccess,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, prevStage, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    barrier(m_imgBwd, prevLayout, VK_IMAGE_LAYOUT_GENERAL, prevAccess,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, prevStage, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

    VkRect2D roi{};
    roi.extent = {uint32_t(pw), uint32_t(ph)};
    VkOpticalFlowExecuteInfoNV ex{};
    ex.sType = VK_STRUCTURE_TYPE_OPTICAL_FLOW_EXECUTE_INFO_NV;
    ex.regionCount = 1;
    ex.pRegions = &roi;
    m_execute(m_cb, m_sessFwd, &ex);
    m_execute(m_cb, m_sessBwd, &ex);

    barrier(m_imgFwd, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrier(m_imgBwd, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkCmdCopyImageToBuffer(m_cb, m_imgFwd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_stgFwd, 1, &reg);
    vkCmdCopyImageToBuffer(m_cb, m_imgBwd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_stgBwd, 1, &reg);
    barrier(m_imgFwd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    barrier(m_imgBwd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

    r = vkEndCommandBuffer(m_cb);
    if (r != VK_SUCCESS) {
        setErr(error, "vkEndCommandBuffer(optical flow) failed: " + std::to_string(int(r)));
        return false;
    }
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &m_cb;
    r = vkResetFences(m_device, 1, &m_fence);
    if (r != VK_SUCCESS) {
        setErr(error, "vkResetFences failed: " + std::to_string(int(r)));
        return false;
    }
    r = vkQueueSubmit(m_queue, 1, &si, m_fence);
    if (r != VK_SUCCESS) {
        setErr(error, "vkQueueSubmit(optical flow) failed: " + std::to_string(int(r)));
        return false;
    }
    r = vkWaitForFences(m_device, 1, &m_fence, VK_TRUE, 5000000000ULL);
    if (r != VK_SUCCESS) {
        setErr(error, "vkWaitForFences(optical flow) failed: " + std::to_string(int(r)));
        return false;
    }
    m_firstCompute = false;

    fwd.resize(size_t(width) * size_t(height) * 2);
    bwd.resize(size_t(width) * size_t(height) * 2);
    const size_t outRowBytes = size_t(width) * 4;
    const size_t srcRowBytes = size_t(pw) * 4;
    for (int y = 0; y < height; ++y) {
        std::memcpy(fwd.data() + size_t(y) * size_t(width) * 2,
                    m_mapFwd + size_t(y) * srcRowBytes, outRowBytes);
        std::memcpy(bwd.data() + size_t(y) * size_t(width) * 2,
                    m_mapBwd + size_t(y) * srcRowBytes, outRowBytes);
    }
    return true;
}

} // namespace luma
