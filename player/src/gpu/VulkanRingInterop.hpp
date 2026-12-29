#pragma once

#include "display/IVideoSurfaceHost.hpp"
#include "platform/CapabilityProbe.hpp"

#include <QByteArray>
#include <QSize>
#include <QString>
#include <QVector>
#include <QtGlobal>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <memory>

namespace luma {

// Zero-copy, zero-glFinish 2-slot ring-buffered GL->Vulkan video surface interop:
//  1. Pairs EGLDeviceEXT to Qt's active VkPhysicalDevice deterministically via
//     VkPhysicalDeviceDrmPropertiesEXT render-node (EGL_DRM_DEVICE_FILE_EXT) and
//     VkPhysicalDeviceIDProperties::deviceUUID (EGL_DEVICE_UUID_EXT / GL_DEVICE_UUID_EXT).
//  2. Negotiates optimal 1-plane DRM format+modifier with automatic fallback chain:
//       ABGR16161616F (RGBA16F) -> ABGR2101010 (RGB10A2) -> ABGR8888 (RGBA8),
//     intersecting Vulkan + EGL + Wayland scanout tranche modifiers when provided.
//  3. Allocates 2 independent ring slots so libmpv writes slot N while Qt Quick samples
//     slot N-1, synchronized purely on the GPU with ZERO glFinish() calls:
//       Priority 1: VK_KHR_external_semaphore_fd + GL_EXT_semaphore_fd (GPU queue wait)
//       Priority 2: Linux DMA_BUF_IOCTL_EXPORT_SYNC_FILE + vkImportSemaphoreFdKHR (GPU queue wait)
//       Priority 3: Ring-rotated GLsync fence (glFlush + glClientWaitSync only on slot reuse)
class VulkanRingInterop {
public:
    static constexpr int kSlotCount = 2;

    enum class SurfaceFormat {
        RGBA16F,
        RGB10A2,
        RGBA8,
    };

    struct SlotInfo {
        int index = -1;
        VkImage vkImage = VK_NULL_HANDLE;
        unsigned int glTexture = 0;
        unsigned int glFramebuffer = 0;
        int glInternalFormat = 0;
        int bitDepth = 8;
        bool inGeneralLayout = true;
    };

    VulkanRingInterop();
    ~VulkanRingInterop();

    VulkanRingInterop(const VulkanRingInterop &) = delete;
    VulkanRingInterop &operator=(const VulkanRingInterop &) = delete;

    bool initialize(VkInstance instance,
                    VkPhysicalDevice physDev,
                    VkDevice device,
                    quint32 queueFamilyIndex,
                    quint32 queueIndex,
                    const QSize &size,
                    const QVector<WaylandDmabufFormat> &preferredScanoutFormats = {},
                    QString *error = nullptr);
    bool resize(const QSize &size, QString *error = nullptr);
    void shutdown();

    bool isValid() const { return m_initialized && m_slotsReady; }
    QSize size() const { return m_size; }
    SurfaceFormat surfaceFormat() const { return m_surfaceFormat; }
    QString surfaceFormatName() const;
    int glInternalFormat() const { return m_glInternalFormat; }
    int colorBitDepth() const { return m_colorBitDepth; }
    InteropSyncMode syncMode() const { return m_syncMode; }
    const QString &rendererName() const { return m_glRenderer; }
    const QString &modifierInfo() const { return m_modifierInfo; }
    quint64 generation() const { return m_generation; }

    bool makeCurrent();
    void doneCurrent();

    // Acquire the next write slot (rotates ring; waits only on prior reuse fence if needed).
    SlotInfo acquireWriteSlot();

    // Finalize GL writes into `slotIndex` using explicit GPU sync (ZERO glFinish()!)
    // and publish it as the latest readable slot for Vulkan sampling.
    void commitWriteSlot(int slotIndex);

    // Return the most recently committed slot ready for Vulkan sampling.
    SlotInfo latestReadSlot() const;

    // Submit GPU-side external semaphore / sync_file queue wait (non-blocking on CPU!)
    // before QRhi submits its command buffer sampling `slotIndex`.
    void submitGpuWaitForSlot(int slotIndex);

    // Record Vulkan image barrier making external GL writes visible to fragment sampling.
    void recordSamplingBarrier(VkCommandBuffer cmdBuf, int slotIndex);

    static void *glProcAddress(const char *name);

private:
    struct GlFns;
    struct RingSlot {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize memorySize = 0;
        int dmabufFd = -1;
        EGLImageKHR eglImage = EGL_NO_IMAGE_KHR;
        unsigned int glTex = 0;
        unsigned int glFbo = 0;
        void *glFence = nullptr; // GLsync stored opaquely in header
        VkSemaphore vkExtSem = VK_NULL_HANDLE;
        unsigned int glExtSem = 0;
        VkSemaphore vkSyncFileSem = VK_NULL_HANDLE;
        VkFence vkWaitFence = VK_NULL_HANDLE;
        bool vkFenceInFlight = false;
        int pendingSyncFd = -1;
        bool pendingExtSemWait = false;
        bool imageInGeneral = true;
        bool hasContent = false;
    };

    bool createEglContext(VkPhysicalDevice physDev, QString *error);
    bool createRingResources(const QSize &size, QString *error);
    bool tryCreateRingForFormat(SurfaceFormat fmt,
                                VkFormat vkFmt,
                                uint32_t drmFourcc,
                                int glInternalFmt,
                                int depthBits,
                                const QSize &size,
                                QString *error);
    bool createSlotWithModifier(RingSlot &slot,
                                VkFormat vkFmt,
                                uint32_t drmFourcc,
                                uint64_t modifier,
                                const QSize &size,
                                QString *modDescOut,
                                QString *error);
    bool initSlotSyncPrimitives(RingSlot &slot);
    bool transitionImageToGeneral(VkImage image);
    void destroyRingResources();
    void destroyEglContext();

    VkInstance m_instance = VK_NULL_HANDLE;
    VkPhysicalDevice m_physDev = VK_NULL_HANDLE;
    VkDevice m_device = VK_NULL_HANDLE;
    quint32 m_queueFamily = 0;
    quint32 m_queueIndex = 0;
    VkQueue m_queue = VK_NULL_HANDLE;

    bool m_initialized = false;
    bool m_slotsReady = false;
    QSize m_size;
    SurfaceFormat m_surfaceFormat = SurfaceFormat::RGBA16F;
    int m_glInternalFormat = 0;
    int m_colorBitDepth = 16;
    InteropSyncMode m_syncMode = InteropSyncMode::GlFenceRing;
    QString m_modifierInfo;
    quint64 m_generation = 0;
    QVector<WaylandDmabufFormat> m_preferredScanoutFormats;

    std::array<RingSlot, kSlotCount> m_slots{};
    int m_nextWriteIndex = 0;
    int m_latestReadIndex = -1;

    EGLDisplay m_display = EGL_NO_DISPLAY;
    EGLContext m_context = EGL_NO_CONTEXT;
    EGLSurface m_surface = EGL_NO_SURFACE;
    EGLConfig m_config = nullptr;
    QString m_glRenderer;

    PFNEGLCREATEIMAGEKHRPROC m_eglCreateImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC m_eglDestroyImage = nullptr;
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC m_eglQueryDmaBufModifiers = nullptr;

    PFN_vkGetMemoryFdKHR m_vkGetMemoryFd = nullptr;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT m_vkGetModProps = nullptr;
    PFN_vkGetSemaphoreFdKHR m_vkGetSemaphoreFd = nullptr;
    PFN_vkImportSemaphoreFdKHR m_vkImportSemaphoreFd = nullptr;

    std::unique_ptr<GlFns> m_gl;
};

} // namespace luma
