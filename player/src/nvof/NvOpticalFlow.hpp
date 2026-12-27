#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>
#include <vector>

namespace luma {

// Hardware motion estimation on NVIDIA Optical Flow Accelerator (VK_NV_optical_flow).
// Inputs/outputs are CPU BGRA8 frames; upload, flow execution and readback use the
// dedicated optical-flow Vulkan queue. Flow vectors are returned as raw
// VK_FORMAT_R16G16_SFIXED5_NV pairs (signed 11.5 fixed point, pixels * 32).
class NvOpticalFlow {
public:
    NvOpticalFlow();
    ~NvOpticalFlow();

    NvOpticalFlow(const NvOpticalFlow &) = delete;
    NvOpticalFlow &operator=(const NvOpticalFlow &) = delete;

    // extraExtensions: optional device extensions required by the caller (e.g. external memory)
    bool initialize(std::string *error = nullptr,
                    const std::string &preferredDevice = std::string(),
                    bool fastPerformance = false);
    void shutdown();

    bool isAvailable() const { return m_device != VK_NULL_HANDLE && isDeviceUsable(); }
    const std::string &deviceName() const { return m_deviceName; }
    int maxWidth() const { return m_maxWidth; }
    int maxHeight() const { return m_maxHeight; }

    // Computes forward flow (input -> reference) and backward flow (reference -> input).
    // fwd/bwd are resized to width*height*2 int16 values (x,y per pixel, fixed 11.5).
    bool computePair(const uint8_t *inputBgra,
                     const uint8_t *refBgra,
                     int width,
                     int height,
                     std::vector<int16_t> &fwd,
                     std::vector<int16_t> &bwd,
                     std::string *error = nullptr);

private:
    bool isDeviceUsable() const { return m_queue != VK_NULL_HANDLE && m_createSession != nullptr; }
    bool ensureResources(int width, int height, std::string *error);
    void destroyResources();
    void destroyDevice();

    VkInstance m_instance = VK_NULL_HANDLE;
    VkPhysicalDevice m_physDev = VK_NULL_HANDLE;
    VkDevice m_device = VK_NULL_HANDLE;
    uint32_t m_queueFamily = 0;
    VkQueue m_queue = VK_NULL_HANDLE;
    VkCommandPool m_pool = VK_NULL_HANDLE;
    VkCommandBuffer m_cb = VK_NULL_HANDLE;
    VkFence m_fence = VK_NULL_HANDLE;

    PFN_vkCreateOpticalFlowSessionNV m_createSession = nullptr;
    PFN_vkDestroyOpticalFlowSessionNV m_destroySession = nullptr;
    PFN_vkBindOpticalFlowSessionImageNV m_bindImage = nullptr;
    PFN_vkCmdOpticalFlowExecuteNV m_execute = nullptr;

    std::string m_deviceName;
    int m_minWidth = 32;
    int m_minHeight = 32;
    int m_maxWidth = 8192;
    int m_maxHeight = 8192;
    VkOpticalFlowPerformanceLevelNV m_perfLevel = VK_OPTICAL_FLOW_PERFORMANCE_LEVEL_MEDIUM_NV;

    bool m_available = false;
    int m_width = 0;
    int m_height = 0;
    int m_padWidth = 0;
    int m_padHeight = 0;

    VkImage m_imgInput = VK_NULL_HANDLE;
    VkImage m_imgRef = VK_NULL_HANDLE;
    VkImage m_imgFwd = VK_NULL_HANDLE;
    VkImage m_imgBwd = VK_NULL_HANDLE;
    VkDeviceMemory m_memInput = VK_NULL_HANDLE;
    VkDeviceMemory m_memRef = VK_NULL_HANDLE;
    VkDeviceMemory m_memFwd = VK_NULL_HANDLE;
    VkDeviceMemory m_memBwd = VK_NULL_HANDLE;
    VkImageView m_viewInput = VK_NULL_HANDLE;
    VkImageView m_viewRef = VK_NULL_HANDLE;
    VkImageView m_viewFwd = VK_NULL_HANDLE;
    VkImageView m_viewBwd = VK_NULL_HANDLE;

    VkBuffer m_stgInput = VK_NULL_HANDLE;
    VkBuffer m_stgRef = VK_NULL_HANDLE;
    VkBuffer m_stgFwd = VK_NULL_HANDLE;
    VkBuffer m_stgBwd = VK_NULL_HANDLE;
    VkDeviceMemory m_stgMemInput = VK_NULL_HANDLE;
    VkDeviceMemory m_stgMemRef = VK_NULL_HANDLE;
    VkDeviceMemory m_stgMemFwd = VK_NULL_HANDLE;
    VkDeviceMemory m_stgMemBwd = VK_NULL_HANDLE;
    uint8_t *m_mapInput = nullptr;
    uint8_t *m_mapRef = nullptr;
    uint8_t *m_mapFwd = nullptr;
    uint8_t *m_mapBwd = nullptr;

    VkOpticalFlowSessionNV m_sessFwd = VK_NULL_HANDLE;
    VkOpticalFlowSessionNV m_sessBwd = VK_NULL_HANDLE;
    bool m_firstCompute = true;
};

} // namespace luma
