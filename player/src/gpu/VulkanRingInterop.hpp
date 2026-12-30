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
#include <functional>
#include <memory>

namespace luma {

enum class RingFenceStatus {
    Signaled,   // VK_SUCCESS / GL_ALREADY_SIGNALED / GL_CONDITION_SATISFIED
    Busy,       // VK_NOT_READY / VK_TIMEOUT / GL_TIMEOUT_EXPIRED (MUST NOT overwrite slot)
    DeviceLost, // VK_ERROR_DEVICE_LOST / EGL_CONTEXT_LOST / GL_WAIT_FAILED
};

enum class RingSubmitStatus {
    Submitted,  // VK_SUCCESS
    Busy,       // Prior fence still in flight or transient busy (do NOT overwrite/reset)
    DeviceLost, // VK_ERROR_DEVICE_LOST or unrecoverable submission error
};

enum class RingAcquireStatus {
    Acquired,   // Slot is retired from Qt reads and producer sync; safe for GL write
    Busy,       // All slots active or still in flight (backpressure, ZERO overwrite)
    DeviceLost, // Latched device/context loss; all resources torn down cleanly
    NotReady,   // Ring not initialized or slots not ready
};

enum class RetryScheduleAction {
    None,             // No pending backpressure retry
    WakeNextFrame,    // A slot just retired on afterFrameEnd() -> schedule 1 coalesced update
    BackoffTimer,     // Still all slots busy -> use bounded backoff timer (NO GUI busy-loop)
    FallbackRequired, // Device/context loss latched -> wake once to degrade to SW fallback
};

struct RingFrameEndResult {
    bool ok = true;
    uint64_t endedFrameSeq = 0;
    uint64_t retiredFrameSeq = 0;
    RetryScheduleAction retryAction = RetryScheduleAction::None;
    int backoffDelayMs = 0;
};

struct RingTelemetry {
    int ringSlotCount = 0;
    int maxFramesInFlight = 2;
    uint64_t busyBackpressureCount = 0;
    uint64_t fenceTimeoutCount = 0;
    uint64_t deviceLostCount = 0;
    uint64_t endedFrameSeq = 0;
    uint64_t retiredFrameSeq = 0;
    bool deviceLost = false;
    QString fallbackReason;
};

struct RingSyncOps {
    std::function<RingFenceStatus(int fenceIdx)> pollFrameReadFence;
    std::function<RingSubmitStatus(int fenceIdx)> submitFrameReadFence;
    std::function<RingFenceStatus(int slotIdx)> pollSlotProducerFence;
    std::function<void(const QString &reason)> onDeviceLost;
};

// Production 3-slot frame-read lifecycle, backpressure, timeout, and device-loss state machine.
// Used directly by VulkanRingInterop and exercised directly by vulkan_ring_tests.cpp.
class VulkanRingLifecycle {
public:
    static constexpr int kSlotCount = 3;
    static constexpr int kDefaultMaxFramesInFlight = 2;
    static constexpr int kFrameReadFenceCount = 6;
    static constexpr int kMinBackoffMs = 4;
    static constexpr int kMaxBackoffMs = 16;

    VulkanRingLifecycle() = default;

    void setSyncOps(RingSyncOps ops) { m_ops = std::move(ops); }
    void setMaxFramesInFlight(int frames);
    int maxFramesInFlight() const { return m_maxFramesInFlight; }

    void resetForInitialize();
    void resetSlotsForResize();
    void markNotReady();

    bool isReady() const { return m_ready && !m_deviceLost; }
    bool isDeviceLost() const { return m_deviceLost; }
    const QString &fallbackReason() const { return m_fallbackReason; }

    RingAcquireStatus acquireWriteSlot(int *slotIndexOut, bool *shouldRetryOnFrameEndOut = nullptr);
    void abortWriteSlot(int slotIndex);
    bool commitWriteSlot(int slotIndex);
    void markSlotPresented(int slotIndex);
    RingFrameEndResult onFrameEnded();

    bool hasAcquirableSlot();
    bool isSlotReadRetired(int slotIndex) const;
    uint64_t slotLastPresentedFrameSeq(int slotIndex) const;
    int activePresentedSlot() const { return m_activePresentedSlot; }
    int latestCommittedSlot() const { return m_latestCommittedSlot; }

    void latchDeviceLost(const QString &reason);
    RingTelemetry telemetry() const;

private:
    struct SlotState {
        bool writeInProgress = false;
        bool hasContent = false;
        uint64_t lastPresentedFrameSeq = 0;
    };

    struct FrameFenceState {
        bool inFlight = false;
        uint64_t frameSeq = 0;
    };

    bool pollFrameReadFences();
    bool submitCatchUpFrameFence();

    bool m_ready = false;
    bool m_deviceLost = false;
    int m_maxFramesInFlight = kDefaultMaxFramesInFlight;
    int m_nextCandidateIndex = 0;
    int m_activePresentedSlot = -1;
    int m_latestCommittedSlot = -1;

    uint64_t m_endedFrameSeq = 0;
    uint64_t m_retiredFrameSeq = 0;
    uint64_t m_maxSubmittedFenceSeq = 0;
    uint64_t m_untrackedPresentedSeq = 0;
    uint64_t m_busyBackpressureCount = 0;
    uint64_t m_fenceTimeoutCount = 0;
    uint64_t m_deviceLostCount = 0;
    uint32_t m_consecutiveBusyCount = 0;
    bool m_retryPendingOnFrameEnd = false;
    QString m_fallbackReason;

    std::array<SlotState, kSlotCount> m_slots{};
    std::array<FrameFenceState, kFrameReadFenceCount> m_frameFences{};
    RingSyncOps m_ops;
};

// Zero-copy, zero-glFinish 3-slot ring-buffered GL->Vulkan video surface interop:
//  1. Pairs EGLDeviceEXT to Qt's active VkPhysicalDevice deterministically via
//     VkPhysicalDeviceDrmPropertiesEXT render-node (EGL_DRM_RENDER_NODE_FILE_EXT /
//     EGL_DRM_DEVICE_FILE_EXT) and VkPhysicalDeviceIDProperties::deviceUUID
//     (GL_DEVICE_UUID_EXT). Never name-matches identical GPUs.
//  2. Negotiates optimal 1-plane DRM format+modifier with automatic fallback chain:
//       ABGR16161616F (RGBA16F) -> ABGR2101010 (RGB10A2) -> ABGR8888 (RGBA8),
//     intersecting Vulkan + EGL + Wayland scanout tranche modifiers when provided.
//  3. Allocates 3 independent ring slots (active displayed slot + previous in-flight
//     Qt swapchain frame + free GL write slot) protected by BOTH:
//       - Per-slot Qt frame read-retirement tracking (afterFrameEnd monotonic frame
//         sequence vs maxFramesInFlight >= 2 + post-render VkQueue submission fence)
//       - Non-blocking GL->VK producer completion fence/sync (ZERO glFinish()!)
//  4. Strictly honors VK_TIMEOUT / GL_TIMEOUT_EXPIRED (returns AcquireStatus::Busy
//     backpressure, never overwrites in-flight slots) and VK_ERROR_DEVICE_LOST /
//     EGL_CONTEXT_LOST (deterministically tears down all FDs/VRAM/handles and latches
//     deviceLost for clean software fallback).
class VulkanRingInterop {
public:
    static constexpr int kSlotCount = VulkanRingLifecycle::kSlotCount;
    static constexpr int kDefaultMaxFramesInFlight = VulkanRingLifecycle::kDefaultMaxFramesInFlight;
    static constexpr int kFrameReadFenceCount = VulkanRingLifecycle::kFrameReadFenceCount;

    using AcquireStatus = RingAcquireStatus;
    using Telemetry = RingTelemetry;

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

    struct AcquireResult {
        AcquireStatus status = AcquireStatus::NotReady;
        SlotInfo slot{};
        bool shouldRetryOnFrameEnd = false;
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

    bool isValid() const { return m_initialized && m_slotsReady && !m_lifecycle.isDeviceLost(); }
    bool isDeviceLost() const { return m_lifecycle.isDeviceLost(); }
    QString fallbackReason() const { return m_lifecycle.fallbackReason(); }
    Telemetry telemetry() const { return m_lifecycle.telemetry(); }

    void setMaxFramesInFlight(int frames) { m_lifecycle.setMaxFramesInFlight(frames); }
    int maxFramesInFlight() const { return m_lifecycle.maxFramesInFlight(); }
    void setProducerWaitTimeoutNs(uint64_t timeoutNs) { m_producerWaitTimeoutNs = timeoutNs; }
    uint64_t producerWaitTimeoutNs() const { return m_producerWaitTimeoutNs; }

    QSize size() const { return m_size; }
    SurfaceFormat surfaceFormat() const { return m_surfaceFormat; }
    QString surfaceFormatName() const;
    int glInternalFormat() const { return m_glInternalFormat; }
    int colorBitDepth() const { return m_colorBitDepth; }
    InteropSyncMode syncMode() const { return m_syncMode; }
    const QString &rendererName() const { return m_glRenderer; }
    const QString &modifierInfo() const { return m_modifierInfo; }
    quint64 generation() const { return m_generation; }
    int openFdCount() const;

    bool makeCurrent();
    void doneCurrent();

    // Acquire a read-retired and producer-retired write slot.
    // Returns AcquireStatus::Busy if all 3 slots are active or still in flight (ZERO overwrite!).
    // Returns AcquireStatus::DeviceLost after tearing down resources on VK_ERROR_DEVICE_LOST / EGL_CONTEXT_LOST.
    AcquireResult acquireWriteSlot();

    // Release an acquired write slot without publishing it (e.g., if libmpv render failed).
    void abortWriteSlot(int slotIndex);

    // Finalize GL writes into `slotIndex` using explicit GPU sync (ZERO glFinish()!)
    // and publish it as the latest readable slot for Vulkan sampling.
    bool commitWriteSlot(int slotIndex);

    // Record that `slotIndex` is actively bound to Qt's scene graph for the upcoming frame.
    void markSlotPresented(int slotIndex);

    // Hook for QQuickWindow::afterFrameEnd(): polls retired post-render fences, pins the
    // slot just sampled by Qt's swapchain pass, submits a post-render VkFence on m_queue,
    // and returns the non-busy-loop retry scheduling decision.
    RingFrameEndResult onFrameEnded();

    // Return metadata for a specific slot or the most recently committed slot.
    SlotInfo slotInfo(int slotIndex) const;
    SlotInfo latestReadSlot() const;

    // Submit GPU-side external semaphore / sync_file queue wait (non-blocking on CPU!)
    // before QRhi submits its command buffer sampling `slotIndex`.
    bool submitGpuWaitForSlot(int slotIndex);

    // Record Vulkan image barrier making external GL writes visible to fragment sampling.
    void recordSamplingBarrier(VkCommandBuffer cmdBuf, int slotIndex);

    // Deterministically latch device loss and release all FDs/VkImages/semaphores/fences/EGLImages.
    void notifyDeviceLost(const QString &reason);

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
        VkFence vkProducerFence = VK_NULL_HANDLE;
        bool vkProducerFenceInFlight = false;
        int pendingSyncFd = -1;
        bool pendingExtSemWait = false;
        bool imageInGeneral = true;
        bool hasContent = false;
    };

    void wireLifecycleOps();
    RingFenceStatus pollHardwareFrameReadFence(int fenceIdx);
    RingSubmitStatus submitHardwareFrameReadFence(int fenceIdx);
    RingFenceStatus pollHardwareSlotProducerFence(int slotIdx);
    void onHardwareDeviceLost(const QString &reason);

    bool createEglContext(VkPhysicalDevice physDev, QString *error);
    bool createRingResources(const QSize &size, bool isResize, QString *error);
    bool createFrameReadFences(QString *error);
    bool tryCreateRingForFormat(SurfaceFormat fmt,
                                VkFormat vkFmt,
                                uint32_t drmFourcc,
                                int glInternalFmt,
                                int depthBits,
                                const QSize &size,
                                bool isResize,
                                QString *error);
    bool createSlotWithModifier(RingSlot &slot,
                                VkFormat vkFmt,
                                uint32_t drmFourcc,
                                uint64_t modifier,
                                const QSize &size,
                                QString *modDescOut,
                                QString *error);
    bool initSlotSyncPrimitives(RingSlot &slot, QString *error);
    bool transitionImageToGeneral(VkImage image, QString *error);
    void destroyRingResources(bool skipDeviceWaitIdle = false);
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
    uint64_t m_producerWaitTimeoutNs = 0; // Non-blocking by default (0 ns; never ignores timeout)
    QVector<WaylandDmabufFormat> m_preferredScanoutFormats;

    VulkanRingLifecycle m_lifecycle;
    std::array<RingSlot, kSlotCount> m_slots{};
    std::array<VkFence, kFrameReadFenceCount> m_frameReadFences{};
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
