#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>

#include "gpu/VulkanRingInterop.hpp"
#include "gpu/GpuDeviceIdentity.hpp"

#include <libdrm/drm_fourcc.h>

#include <QDebug>

#include <algorithm>
#include <cstring>
#include <string_view>
#include <vector>

#ifdef Q_OS_UNIX
#include <dlfcn.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/dma-buf.h>
#endif
#endif

#ifndef GL_CONTEXT_LOST
#define GL_CONTEXT_LOST 0x0507
#endif

namespace luma {

struct VulkanRingInterop::GlFns {
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC eglImageTargetTexture2D = nullptr;
    PFNGLGENSEMAPHORESEXTPROC genSemaphores = nullptr;
    PFNGLDELETESEMAPHORESEXTPROC deleteSemaphores = nullptr;
    PFNGLIMPORTSEMAPHOREFDEXTPROC importSemaphoreFd = nullptr;
    PFNGLSIGNALSEMAPHOREEXTPROC signalSemaphore = nullptr;
    PFNGLGETUNSIGNEDBYTEI_VEXTPROC getUnsignedBytei_v = nullptr;
    bool hasExtSemaphoreFd = false;
};

namespace {

void setErr(QString *error, const QString &msg) {
    if (error) *error = msg;
    qWarning().noquote() << "[LumaCinema] VulkanRingInterop:" << msg;
}

bool eglHasDeviceExtension(const char *extensions, std::string_view name) {
    std::string_view list = extensions ? extensions : "";
    while (!list.empty()) {
        const auto space = list.find(' ');
        if (list.substr(0, space) == name) return true;
        if (space == std::string_view::npos) break;
        list.remove_prefix(space + 1);
    }
    return false;
}

bool glHasExtension(const char *extName) {
    if (!extName) return false;
    GLint num = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &num);
    for (GLint i = 0; i < num; ++i) {
        const auto *e = reinterpret_cast<const char *>(glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
        if (e && std::strcmp(e, extName) == 0) return true;
    }
    return false;
}

DrmDeviceNumber drmDeviceNumber(const char *path) {
#ifdef Q_OS_UNIX
    if (!path) return {};
    struct stat st{};
    if (::stat(path, &st) != 0 || !S_ISCHR(st.st_mode)) return {};
    return {static_cast<int64_t>(major(st.st_rdev)), static_cast<int64_t>(minor(st.st_rdev))};
#else
    Q_UNUSED(path);
    return {};
#endif
}

bool isGlOrEglContextLost() {
    if (eglGetError() == EGL_CONTEXT_LOST) {
        return true;
    }
    while (const GLenum err = glGetError()) {
        if (err == GL_CONTEXT_LOST) {
            return true;
        }
    }
    return false;
}

} // namespace

// ============================================================================
// VulkanRingLifecycle: 3-slot frame-read retirement, backpressure & device-loss
// ============================================================================

void VulkanRingLifecycle::setMaxFramesInFlight(int frames) {
    m_maxFramesInFlight = std::max(kDefaultMaxFramesInFlight, frames);
}

void VulkanRingLifecycle::resetForInitialize() {
    m_ready = true;
    m_deviceLost = false;
    m_nextCandidateIndex = 0;
    m_activePresentedSlot = -1;
    m_latestCommittedSlot = -1;
    m_endedFrameSeq = 0;
    m_retiredFrameSeq = 0;
    m_maxSubmittedFenceSeq = 0;
    m_untrackedPresentedSeq = 0;
    m_consecutiveBusyCount = 0;
    m_retryPendingOnFrameEnd = false;
    m_fallbackReason.clear();
    m_slots.fill(SlotState{});
    m_frameFences.fill(FrameFenceState{});
}

void VulkanRingLifecycle::resetSlotsForResize() {
    if (m_deviceLost) return;
    // vkDeviceWaitIdle retired all previous GPU frame reads; preserve monotonic counters.
    m_retiredFrameSeq = std::max(m_retiredFrameSeq, m_endedFrameSeq);
    m_maxSubmittedFenceSeq = std::max(m_maxSubmittedFenceSeq, m_endedFrameSeq);
    m_untrackedPresentedSeq = 0;
    m_nextCandidateIndex = 0;
    m_activePresentedSlot = -1;
    m_latestCommittedSlot = -1;
    m_consecutiveBusyCount = 0;
    m_retryPendingOnFrameEnd = false;
    m_slots.fill(SlotState{});
    m_frameFences.fill(FrameFenceState{});
    m_ready = true;
}

void VulkanRingLifecycle::markNotReady() {
    m_ready = false;
    m_nextCandidateIndex = 0;
    m_activePresentedSlot = -1;
    m_latestCommittedSlot = -1;
    m_consecutiveBusyCount = 0;
    m_retryPendingOnFrameEnd = false;
    m_slots.fill(SlotState{});
    m_frameFences.fill(FrameFenceState{});
}

bool VulkanRingLifecycle::submitCatchUpFrameFence() {
    if (m_untrackedPresentedSeq <= m_maxSubmittedFenceSeq) {
        return true;
    }
    if (!m_ops.submitFrameReadFence) {
        m_maxSubmittedFenceSeq = m_untrackedPresentedSeq;
        return true;
    }
    for (int i = 0; i < kFrameReadFenceCount; ++i) {
        auto &f = m_frameFences[static_cast<size_t>(i)];
        if (f.inFlight) continue;
        const auto sub = m_ops.submitFrameReadFence(i);
        if (sub == RingSubmitStatus::Submitted) {
            f.inFlight = true;
            f.frameSeq = m_untrackedPresentedSeq;
            m_maxSubmittedFenceSeq = m_untrackedPresentedSeq;
            return true;
        }
        if (sub == RingSubmitStatus::DeviceLost) {
            latchDeviceLost(QStringLiteral("Vulkan catch-up frame read fence submit failed (VK_ERROR_DEVICE_LOST)"));
            return false;
        }
        return true;
    }
    return true;
}

bool VulkanRingLifecycle::pollFrameReadFences() {
    if (m_deviceLost) return false;
    if (!m_ops.pollFrameReadFence) return true;

    for (int i = 0; i < kFrameReadFenceCount; ++i) {
        auto &f = m_frameFences[static_cast<size_t>(i)];
        if (!f.inFlight) continue;
        const RingFenceStatus status = m_ops.pollFrameReadFence(i);
        if (status == RingFenceStatus::Signaled) {
            m_retiredFrameSeq = std::max(m_retiredFrameSeq, f.frameSeq);
            f.inFlight = false;
            f.frameSeq = 0;
        } else if (status == RingFenceStatus::DeviceLost) {
            latchDeviceLost(QStringLiteral("Vulkan frame read-retirement fence reported VK_ERROR_DEVICE_LOST"));
            return false;
        }
    }
    return submitCatchUpFrameFence();
}

bool VulkanRingLifecycle::isSlotReadRetired(int slotIndex) const {
    if (slotIndex < 0 || slotIndex >= kSlotCount) return false;
    const auto &slot = m_slots[static_cast<size_t>(slotIndex)];
    if (slot.lastPresentedFrameSeq == 0) {
        return true;
    }
    const uint64_t requiredEndedSeq = slot.lastPresentedFrameSeq
                                      + static_cast<uint64_t>(m_maxFramesInFlight);
    return m_endedFrameSeq >= requiredEndedSeq
           && m_retiredFrameSeq >= slot.lastPresentedFrameSeq;
}

uint64_t VulkanRingLifecycle::slotLastPresentedFrameSeq(int slotIndex) const {
    if (slotIndex < 0 || slotIndex >= kSlotCount) return 0;
    return m_slots[static_cast<size_t>(slotIndex)].lastPresentedFrameSeq;
}

RingAcquireStatus VulkanRingLifecycle::acquireWriteSlot(int *slotIndexOut,
                                                        bool *shouldRetryOnFrameEndOut) {
    if (slotIndexOut) *slotIndexOut = -1;
    if (shouldRetryOnFrameEndOut) *shouldRetryOnFrameEndOut = false;

    if (m_deviceLost) {
        return RingAcquireStatus::DeviceLost;
    }
    if (!m_ready) {
        return RingAcquireStatus::NotReady;
    }
    if (!pollFrameReadFences()) {
        return RingAcquireStatus::DeviceLost;
    }

    bool sawUnsignaledReadFence = false;
    bool sawProducerTimeout = false;

    for (int attempt = 0; attempt < kSlotCount; ++attempt) {
        const int idx = (m_nextCandidateIndex + attempt) % kSlotCount;
        auto &slot = m_slots[static_cast<size_t>(idx)];

        // NEVER overwrite a slot currently being written, actively presented on Qt's
        // scene graph, or holding the latest committed frame.
        if (slot.writeInProgress || idx == m_activePresentedSlot || idx == m_latestCommittedSlot) {
            continue;
        }

        // Enforce BOTH Qt swapchain frames-in-flight retirement AND GPU post-render fence proof.
        if (slot.lastPresentedFrameSeq > 0) {
            const uint64_t requiredEndedSeq = slot.lastPresentedFrameSeq
                                              + static_cast<uint64_t>(m_maxFramesInFlight);
            if (m_endedFrameSeq < requiredEndedSeq) {
                continue;
            }
            if (m_retiredFrameSeq < slot.lastPresentedFrameSeq) {
                sawUnsignaledReadFence = true;
                continue;
            }
        }

        // Enforce GL->VK producer fence completion (NEVER ignore VK_TIMEOUT / GL_TIMEOUT_EXPIRED!).
        if (m_ops.pollSlotProducerFence) {
            const RingFenceStatus prodStatus = m_ops.pollSlotProducerFence(idx);
            if (prodStatus == RingFenceStatus::DeviceLost) {
                latchDeviceLost(QStringLiteral("Producer sync fence reported device/context lost"));
                return RingAcquireStatus::DeviceLost;
            }
            if (prodStatus == RingFenceStatus::Busy) {
                ++m_fenceTimeoutCount;
                sawProducerTimeout = true;
                continue;
            }
        }

        slot.writeInProgress = true;
        m_nextCandidateIndex = (idx + 1) % kSlotCount;
        m_consecutiveBusyCount = 0;
        m_retryPendingOnFrameEnd = false;
        if (slotIndexOut) *slotIndexOut = idx;
        return RingAcquireStatus::Acquired;
    }

    // All 3 slots are active or in flight: return explicit Busy backpressure (ZERO overwrite!).
    ++m_busyBackpressureCount;
    if (sawUnsignaledReadFence && !sawProducerTimeout) {
        ++m_fenceTimeoutCount;
    }
    ++m_consecutiveBusyCount;
    m_retryPendingOnFrameEnd = true;
    if (shouldRetryOnFrameEndOut) *shouldRetryOnFrameEndOut = true;
    return RingAcquireStatus::Busy;
}

void VulkanRingLifecycle::abortWriteSlot(int slotIndex) {
    if (slotIndex < 0 || slotIndex >= kSlotCount) return;
    m_slots[static_cast<size_t>(slotIndex)].writeInProgress = false;
}

bool VulkanRingLifecycle::commitWriteSlot(int slotIndex) {
    if (m_deviceLost || !m_ready || slotIndex < 0 || slotIndex >= kSlotCount) {
        return false;
    }
    auto &slot = m_slots[static_cast<size_t>(slotIndex)];
    slot.writeInProgress = false;
    slot.hasContent = true;
    m_latestCommittedSlot = slotIndex;
    return true;
}

void VulkanRingLifecycle::markSlotPresented(int slotIndex) {
    if (m_deviceLost || !m_ready || slotIndex < 0 || slotIndex >= kSlotCount) {
        return;
    }
    m_activePresentedSlot = slotIndex;
    auto &slot = m_slots[static_cast<size_t>(slotIndex)];
    slot.lastPresentedFrameSeq = std::max(slot.lastPresentedFrameSeq, m_endedFrameSeq + 1);
}

bool VulkanRingLifecycle::hasAcquirableSlot() {
    if (m_deviceLost || !m_ready) return false;
    for (int idx = 0; idx < kSlotCount; ++idx) {
        const auto &slot = m_slots[static_cast<size_t>(idx)];
        if (slot.writeInProgress || idx == m_activePresentedSlot || idx == m_latestCommittedSlot) {
            continue;
        }
        if (!isSlotReadRetired(idx)) {
            continue;
        }
        if (m_ops.pollSlotProducerFence) {
            const RingFenceStatus prodStatus = m_ops.pollSlotProducerFence(idx);
            if (prodStatus == RingFenceStatus::DeviceLost) {
                latchDeviceLost(QStringLiteral("Producer sync fence reported device/context lost"));
                return false;
            }
            if (prodStatus != RingFenceStatus::Signaled) {
                continue;
            }
        }
        return true;
    }
    return false;
}

RingFrameEndResult VulkanRingLifecycle::onFrameEnded() {
    RingFrameEndResult res{};
    if (m_deviceLost) {
        res.ok = false;
        res.endedFrameSeq = m_endedFrameSeq;
        res.retiredFrameSeq = m_retiredFrameSeq;
        res.retryAction = RetryScheduleAction::FallbackRequired;
        return res;
    }
    if (!m_ready) {
        res.ok = false;
        res.endedFrameSeq = m_endedFrameSeq;
        res.retiredFrameSeq = m_retiredFrameSeq;
        res.retryAction = RetryScheduleAction::None;
        return res;
    }

    if (!pollFrameReadFences()) {
        res.ok = false;
        res.endedFrameSeq = m_endedFrameSeq;
        res.retiredFrameSeq = m_retiredFrameSeq;
        res.retryAction = RetryScheduleAction::FallbackRequired;
        return res;
    }

    ++m_endedFrameSeq;

    // Pin whichever slot Qt's swapchain render pass just sampled (even on paused/UI-only frames).
    const int presentedSlot = (m_activePresentedSlot >= 0) ? m_activePresentedSlot : m_latestCommittedSlot;
    if (presentedSlot >= 0 && presentedSlot < kSlotCount) {
        m_slots[static_cast<size_t>(presentedSlot)].lastPresentedFrameSeq = m_endedFrameSeq;
        if (m_ops.submitFrameReadFence) {
            int freeIdx = -1;
            for (int i = 0; i < kFrameReadFenceCount; ++i) {
                if (!m_frameFences[static_cast<size_t>(i)].inFlight) {
                    freeIdx = i;
                    break;
                }
            }
            if (freeIdx >= 0) {
                const auto sub = m_ops.submitFrameReadFence(freeIdx);
                if (sub == RingSubmitStatus::Submitted) {
                    auto &f = m_frameFences[static_cast<size_t>(freeIdx)];
                    f.inFlight = true;
                    f.frameSeq = m_endedFrameSeq;
                    m_maxSubmittedFenceSeq = std::max(m_maxSubmittedFenceSeq, m_endedFrameSeq);
                } else if (sub == RingSubmitStatus::DeviceLost) {
                    latchDeviceLost(QStringLiteral("vkQueueSubmit(frameReadFence) returned VK_ERROR_DEVICE_LOST"));
                    res.ok = false;
                    res.endedFrameSeq = m_endedFrameSeq;
                    res.retiredFrameSeq = m_retiredFrameSeq;
                    res.retryAction = RetryScheduleAction::FallbackRequired;
                    return res;
                } else {
                    m_untrackedPresentedSeq = std::max(m_untrackedPresentedSeq, m_endedFrameSeq);
                }
            } else {
                // All kFrameReadFenceCount fences are currently in flight; submitCatchUpFrameFence()
                // will submit a fence for this sequence as soon as the earliest fence retires.
                m_untrackedPresentedSeq = std::max(m_untrackedPresentedSeq, m_endedFrameSeq);
            }
        } else if (m_endedFrameSeq >= static_cast<uint64_t>(m_maxFramesInFlight)) {
            m_retiredFrameSeq = std::max(
                m_retiredFrameSeq,
                m_endedFrameSeq - static_cast<uint64_t>(m_maxFramesInFlight));
        }
    } else {
        m_retiredFrameSeq = std::max(m_retiredFrameSeq, m_endedFrameSeq);
    }

    res.ok = true;
    res.endedFrameSeq = m_endedFrameSeq;
    res.retiredFrameSeq = m_retiredFrameSeq;

    if (m_retryPendingOnFrameEnd) {
        m_retryPendingOnFrameEnd = false;
        if (hasAcquirableSlot()) {
            m_consecutiveBusyCount = 0;
            res.retryAction = RetryScheduleAction::WakeNextFrame;
        } else if (m_deviceLost) {
            res.ok = false;
            res.retryAction = RetryScheduleAction::FallbackRequired;
        } else {
            // Still busy after afterFrameEnd(): bounded backoff (4 -> 8 -> 16 ms), ZERO busy-loop!
            const uint32_t shift = (m_consecutiveBusyCount > 0)
                                       ? std::min<uint32_t>(m_consecutiveBusyCount - 1u, 2u)
                                       : 0u;
            res.backoffDelayMs = std::min(kMaxBackoffMs, kMinBackoffMs << shift);
            res.retryAction = RetryScheduleAction::BackoffTimer;
        }
    }
    return res;
}

void VulkanRingLifecycle::latchDeviceLost(const QString &reason) {
    if (m_deviceLost) return;
    m_deviceLost = true;
    m_ready = false;
    ++m_deviceLostCount;
    m_fallbackReason = reason.isEmpty() ? QStringLiteral("Vulkan/EGL device lost") : reason;
    m_activePresentedSlot = -1;
    m_latestCommittedSlot = -1;
    m_consecutiveBusyCount = 0;
    m_retryPendingOnFrameEnd = false;
    m_slots.fill(SlotState{});
    m_frameFences.fill(FrameFenceState{});

    if (m_ops.onDeviceLost) {
        m_ops.onDeviceLost(m_fallbackReason);
    }
}

RingTelemetry VulkanRingLifecycle::telemetry() const {
    RingTelemetry t;
    t.ringSlotCount = (m_ready && !m_deviceLost) ? kSlotCount : 0;
    t.maxFramesInFlight = m_maxFramesInFlight;
    t.busyBackpressureCount = m_busyBackpressureCount;
    t.fenceTimeoutCount = m_fenceTimeoutCount;
    t.deviceLostCount = m_deviceLostCount;
    t.endedFrameSeq = m_endedFrameSeq;
    t.retiredFrameSeq = m_retiredFrameSeq;
    t.deviceLost = m_deviceLost;
    t.fallbackReason = m_fallbackReason;
    return t;
}

// ============================================================================
// VulkanRingInterop: Hardware 3-slot Vulkan <-> EGL DMA-BUF ring
// ============================================================================

VulkanRingInterop::VulkanRingInterop() {
    m_frameReadFences.fill(VK_NULL_HANDLE);
    wireLifecycleOps();
}

VulkanRingInterop::~VulkanRingInterop() {
    shutdown();
}

void VulkanRingInterop::wireLifecycleOps() {
    RingSyncOps ops;
    ops.pollFrameReadFence = [this](int fenceIdx) { return pollHardwareFrameReadFence(fenceIdx); };
    ops.submitFrameReadFence = [this](int fenceIdx) { return submitHardwareFrameReadFence(fenceIdx); };
    ops.pollSlotProducerFence = [this](int slotIdx) { return pollHardwareSlotProducerFence(slotIdx); };
    ops.onDeviceLost = [this](const QString &reason) { onHardwareDeviceLost(reason); };
    m_lifecycle.setSyncOps(std::move(ops));
}

void *VulkanRingInterop::glProcAddress(const char *name) {
    if (!name) return nullptr;
    void *p = reinterpret_cast<void *>(eglGetProcAddress(name));
#ifdef Q_OS_UNIX
    if (!p) p = ::dlsym(RTLD_DEFAULT, name);
#endif
    return p;
}

QString VulkanRingInterop::surfaceFormatName() const {
    switch (m_surfaceFormat) {
    case SurfaceFormat::RGBA16F: return QStringLiteral("RGBA16F");
    case SurfaceFormat::RGB10A2: return QStringLiteral("RGB10A2");
    case SurfaceFormat::RGBA8: return QStringLiteral("RGBA8");
    }
    return QStringLiteral("unknown");
}

int VulkanRingInterop::openFdCount() const {
    int count = 0;
    for (const auto &slot : m_slots) {
        if (slot.dmabufFd >= 0) ++count;
        if (slot.pendingSyncFd >= 0) ++count;
    }
    return count;
}

RingFenceStatus VulkanRingInterop::pollHardwareFrameReadFence(int fenceIdx) {
    if (m_device == VK_NULL_HANDLE || fenceIdx < 0 || fenceIdx >= kFrameReadFenceCount) {
        return RingFenceStatus::DeviceLost;
    }
    VkFence fence = m_frameReadFences[static_cast<size_t>(fenceIdx)];
    if (fence == VK_NULL_HANDLE) {
        return RingFenceStatus::DeviceLost;
    }
    const VkResult status = vkGetFenceStatus(m_device, fence);
    if (status == VK_NOT_READY) {
        return RingFenceStatus::Busy;
    }
    if (status != VK_SUCCESS) {
        return RingFenceStatus::DeviceLost;
    }
    const VkResult resetRes = vkResetFences(m_device, 1, &fence);
    if (resetRes != VK_SUCCESS) {
        return RingFenceStatus::DeviceLost;
    }
    return RingFenceStatus::Signaled;
}

RingSubmitStatus VulkanRingInterop::submitHardwareFrameReadFence(int fenceIdx) {
    if (m_device == VK_NULL_HANDLE || m_queue == VK_NULL_HANDLE
        || fenceIdx < 0 || fenceIdx >= kFrameReadFenceCount) {
        return RingSubmitStatus::DeviceLost;
    }
    VkFence fence = m_frameReadFences[static_cast<size_t>(fenceIdx)];
    if (fence == VK_NULL_HANDLE) {
        return RingSubmitStatus::DeviceLost;
    }
    // Submitted in QQuickWindow::afterFrameEnd() AFTER QRhi::endFrame()'s vkQueueSubmit!
    // Per Vulkan spec, fence signaling includes all earlier submissions on m_queue
    // (specifically Qt's swapchain render pass sampling our video VkImage).
    const VkResult res = vkQueueSubmit(m_queue, 0, nullptr, fence);
    if (res == VK_SUCCESS) {
        return RingSubmitStatus::Submitted;
    }
    return RingSubmitStatus::DeviceLost;
}

RingFenceStatus VulkanRingInterop::pollHardwareSlotProducerFence(int slotIdx) {
    if (slotIdx < 0 || slotIdx >= kSlotCount) {
        return RingFenceStatus::DeviceLost;
    }
    RingSlot &slot = m_slots[static_cast<size_t>(slotIdx)];

    if (slot.vkProducerFenceInFlight && slot.vkProducerFence != VK_NULL_HANDLE) {
        if (m_device == VK_NULL_HANDLE) {
            return RingFenceStatus::DeviceLost;
        }
        const VkResult waitRes = vkWaitForFences(
            m_device, 1, &slot.vkProducerFence, VK_TRUE, m_producerWaitTimeoutNs);
        if (waitRes == VK_TIMEOUT || waitRes == VK_NOT_READY) {
            // NEVER ignore VK_TIMEOUT! Leave fence in flight and refuse slot reuse.
            return RingFenceStatus::Busy;
        }
        if (waitRes != VK_SUCCESS) {
            return RingFenceStatus::DeviceLost;
        }
        const VkResult resetRes = vkResetFences(m_device, 1, &slot.vkProducerFence);
        if (resetRes != VK_SUCCESS) {
            return RingFenceStatus::DeviceLost;
        }
        slot.vkProducerFenceInFlight = false;
    }

    if (slot.glFence != nullptr) {
        const bool wasCurrent = (m_display != EGL_NO_DISPLAY
                                 && eglGetCurrentContext() == m_context
                                 && eglGetCurrentDisplay() == m_display);
        if (!wasCurrent && !makeCurrent()) {
            return m_lifecycle.isDeviceLost() ? RingFenceStatus::DeviceLost : RingFenceStatus::Busy;
        }
        auto sync = static_cast<GLsync>(slot.glFence);
        const GLenum waitRes = glClientWaitSync(
            sync, GL_SYNC_FLUSH_COMMANDS_BIT, m_producerWaitTimeoutNs);
        if (waitRes == GL_ALREADY_SIGNALED || waitRes == GL_CONDITION_SATISFIED) {
            glDeleteSync(sync);
            slot.glFence = nullptr;
            if (!wasCurrent) doneCurrent();
            return RingFenceStatus::Signaled;
        }
        if (!wasCurrent) doneCurrent();
        if (waitRes == GL_TIMEOUT_EXPIRED) {
            // NEVER ignore GL_TIMEOUT_EXPIRED! Preserve sync object and refuse slot reuse.
            return RingFenceStatus::Busy;
        }
        return RingFenceStatus::DeviceLost;
    }

    return RingFenceStatus::Signaled;
}

void VulkanRingInterop::onHardwareDeviceLost(const QString &reason) {
    qWarning().noquote() << "[LumaCinema] VulkanRingInterop device lost — tearing down all GPU/FD resources:"
                         << reason;
    // Skip vkDeviceWaitIdle when device is lost; immediately destroy every FD, VkImage,
    // VkDeviceMemory, VkSemaphore, VkFence, EGLImage, GL object, and EGL context!
    destroyRingResources(/*skipDeviceWaitIdle=*/true);
    destroyEglContext();
    m_initialized = false;
    m_slotsReady = false;
    m_instance = VK_NULL_HANDLE;
    m_physDev = VK_NULL_HANDLE;
    m_device = VK_NULL_HANDLE;
    m_queue = VK_NULL_HANDLE;
    m_vkGetMemoryFd = nullptr;
    m_vkGetModProps = nullptr;
    m_vkGetSemaphoreFd = nullptr;
    m_vkImportSemaphoreFd = nullptr;
}

void VulkanRingInterop::notifyDeviceLost(const QString &reason) {
    m_lifecycle.latchDeviceLost(reason);
}

bool VulkanRingInterop::createEglContext(VkPhysicalDevice physDev, QString *error) {
    // Query authoritative Vulkan device identity: DRM major/minor + 16-byte deviceUUID!
    uint32_t extCount = 0;
    vkEnumerateDeviceExtensionProperties(physDev, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> vkExts(extCount);
    if (extCount > 0) {
        vkEnumerateDeviceExtensionProperties(physDev, nullptr, &extCount, vkExts.data());
    }
    bool hasDrmProps = false;
    for (const auto &e : vkExts) {
        if (std::strcmp(e.extensionName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME) == 0) {
            hasDrmProps = true;
            break;
        }
    }

    VkPhysicalDeviceDrmPropertiesEXT drmProps{};
    drmProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
    VkPhysicalDeviceIDProperties idProps{};
    idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    idProps.pNext = hasDrmProps ? static_cast<void *>(&drmProps) : nullptr;
    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &idProps;
    vkGetPhysicalDeviceProperties2(physDev, &props2);

    const auto &vkProps = props2.properties;
    const QString vkName = QString::fromLatin1(vkProps.deviceName);
    GpuDeviceIdentity vkIdentity;
    std::copy_n(idProps.deviceUUID, vkIdentity.uuid.size(), vkIdentity.uuid.begin());
    if (hasDrmProps && drmProps.hasRender) vkIdentity.renderNode = {drmProps.renderMajor, drmProps.renderMinor};
    if (hasDrmProps && drmProps.hasPrimary) vkIdentity.primaryNode = {drmProps.primaryMajor, drmProps.primaryMinor};

    auto queryDevices = reinterpret_cast<PFNEGLQUERYDEVICESEXTPROC>(eglGetProcAddress("eglQueryDevicesEXT"));
    auto queryDeviceString = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(eglGetProcAddress("eglQueryDeviceStringEXT"));
    auto getPlatformDisplay = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (!queryDevices || !queryDeviceString || !getPlatformDisplay) {
        setErr(error, QStringLiteral("EGL_EXT_platform_device unavailable"));
        return false;
    }

    EGLDeviceEXT eglDevices[16] = {};
    EGLint deviceCount = 0;
    if (!queryDevices(16, eglDevices, &deviceCount) || deviceCount <= 0) {
        setErr(error, QStringLiteral("eglQueryDevicesEXT returned 0 devices"));
        return false;
    }
    if (!eglBindAPI(EGL_OPENGL_API)) {
        setErr(error, QStringLiteral("eglBindAPI(EGL_OPENGL_API) failed"));
        return false;
    }

    const EGLint cfgAttrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    const EGLint ctxAttrs[] = {
        EGL_CONTEXT_MAJOR_VERSION, 4,
        EGL_CONTEXT_MINOR_VERSION, 5,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        EGL_NONE
    };

    EGLDisplay bestDisplay = EGL_NO_DISPLAY;
    EGLContext bestContext = EGL_NO_CONTEXT;
    EGLSurface bestSurface = EGL_NO_SURFACE;
    EGLConfig bestConfig = nullptr;
    QString bestRenderer;
    int bestScore = -1;

    for (int i = 0; i < deviceCount; ++i) {
        const char *devExts = queryDeviceString(eglDevices[i], EGL_EXTENSIONS);
        if (eglHasDeviceExtension(devExts, "EGL_MESA_device_software")) {
            continue;
        }
        GpuDeviceIdentity eglIdentity;
        bool hasExplicitRenderNode = false;
#ifdef EGL_DRM_RENDER_NODE_FILE_EXT
        hasExplicitRenderNode = eglHasDeviceExtension(devExts, "EGL_EXT_device_drm_render_node");
        if (hasExplicitRenderNode) {
            eglIdentity.renderNode = drmDeviceNumber(
                queryDeviceString(eglDevices[i], EGL_DRM_RENDER_NODE_FILE_EXT));
        }
#endif
        if (eglHasDeviceExtension(devExts, "EGL_EXT_device_drm")) {
            const auto node = drmDeviceNumber(queryDeviceString(eglDevices[i], EGL_DRM_DEVICE_FILE_EXT));
            // Older EGL_EXT_device_drm may return a render node when there is no
            // primary node. Compare that legacy endpoint against both known IDs.
            if (!hasExplicitRenderNode && node.known() && node == vkIdentity.renderNode) {
                eglIdentity.renderNode = node;
            } else {
                eglIdentity.primaryNode = node;
            }
        }

        EGLDisplay display = getPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, eglDevices[i], nullptr);
        if (display == EGL_NO_DISPLAY) continue;
        EGLint maj = 0, min = 0;
        if (!eglInitialize(display, &maj, &min)) continue;

        EGLConfig config = nullptr;
        EGLint configCount = 0;
        if (!eglChooseConfig(display, cfgAttrs, &config, 1, &configCount) || configCount <= 0) {
            eglTerminate(display);
            continue;
        }
        EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctxAttrs);
        if (context == EGL_NO_CONTEXT) {
            eglTerminate(display);
            continue;
        }
        EGLint pbufAttrs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        EGLSurface surface = eglCreatePbufferSurface(display, config, pbufAttrs);
        bool current = (surface != EGL_NO_SURFACE)
                           ? eglMakeCurrent(display, surface, surface, context)
                           : false;
        if (!current) {
            if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
            surface = EGL_NO_SURFACE;
            current = eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
        }
        if (!current) {
            eglDestroyContext(display, context);
            eglTerminate(display);
            continue;
        }

        // Query the actual GL device(s), not its renderer string. Preserve a
        // nonmatching UUID as contradictory evidence if none of the devices match.
        if (glHasExtension("GL_EXT_memory_object")) {
            auto fnGetUBytei = reinterpret_cast<PFNGLGETUNSIGNEDBYTEI_VEXTPROC>(
                glProcAddress("glGetUnsignedBytei_vEXT"));
            if (fnGetUBytei) {
                GLint numUuids = 0;
                glGetIntegerv(GL_NUM_DEVICE_UUIDS_EXT, &numUuids);
                for (GLint u = 0; u < numUuids && u < 8; ++u) {
                    GpuDeviceIdentity glIdentity;
                    fnGetUBytei(GL_DEVICE_UUID_EXT, static_cast<GLuint>(u), glIdentity.uuid.data());
                    if (!glIdentity.hasUuid()) continue;
                    eglIdentity.uuid = glIdentity.uuid;
                    if (vkIdentity.hasUuid() && glIdentity.uuid == vkIdentity.uuid) {
                        break;
                    }
                }
            }
        }

        const char *rendererRaw = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
        const QString renderer = rendererRaw ? QString::fromLatin1(rendererRaw) : QString();
        const auto identityMatch = matchGpuDeviceIdentity(vkIdentity, eglIdentity);
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (identityMatch == GpuIdentityMatch::Unverified || identityMatch == GpuIdentityMatch::Conflicting) {
            eglDestroyContext(display, context);
            if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
            eglTerminate(display);
            continue;
        }
        const int score = identityMatch == GpuIdentityMatch::Uuid ? 3
                          : (identityMatch == GpuIdentityMatch::RenderNode ? 2 : 1);

        if (score > bestScore) {
            if (bestContext != EGL_NO_CONTEXT) {
                eglDestroyContext(bestDisplay, bestContext);
                if (bestSurface != EGL_NO_SURFACE) eglDestroySurface(bestDisplay, bestSurface);
                eglTerminate(bestDisplay);
            }
            bestDisplay = display;
            bestContext = context;
            bestSurface = surface;
            bestConfig = config;
            bestRenderer = renderer;
            bestScore = score;
        } else {
            eglDestroyContext(display, context);
            if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
            eglTerminate(display);
        }
    }

    if (bestContext == EGL_NO_CONTEXT) {
        setErr(error, QStringLiteral("No EGL/OpenGL 4.5 device with verified UUID/DRM identity for Vulkan GPU %1").arg(vkName));
        return false;
    }

    m_display = bestDisplay;
    m_context = bestContext;
    m_surface = bestSurface;
    m_config = bestConfig;
    m_glRenderer = bestRenderer;
    m_eglCreateImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(glProcAddress("eglCreateImageKHR"));
    m_eglDestroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(glProcAddress("eglDestroyImageKHR"));
    m_eglQueryDmaBufModifiers = reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(
        glProcAddress("eglQueryDmaBufModifiersEXT"));

    m_gl = std::make_unique<GlFns>();
    m_gl->eglImageTargetTexture2D = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
        glProcAddress("glEGLImageTargetTexture2DOES"));
    if (!m_eglCreateImage || !m_eglDestroyImage || !m_gl->eglImageTargetTexture2D) {
        setErr(error, QStringLiteral("Missing EGLImage GL entry points on %1").arg(bestRenderer));
        destroyEglContext();
        return false;
    }

    if (makeCurrent()) {
        if (glHasExtension("GL_EXT_semaphore") && glHasExtension("GL_EXT_semaphore_fd")) {
            m_gl->genSemaphores = reinterpret_cast<PFNGLGENSEMAPHORESEXTPROC>(glProcAddress("glGenSemaphoresEXT"));
            m_gl->deleteSemaphores = reinterpret_cast<PFNGLDELETESEMAPHORESEXTPROC>(glProcAddress("glDeleteSemaphoresEXT"));
            m_gl->importSemaphoreFd = reinterpret_cast<PFNGLIMPORTSEMAPHOREFDEXTPROC>(glProcAddress("glImportSemaphoreFdEXT"));
            m_gl->signalSemaphore = reinterpret_cast<PFNGLSIGNALSEMAPHOREEXTPROC>(glProcAddress("glSignalSemaphoreEXT"));
            m_gl->hasExtSemaphoreFd = (m_gl->genSemaphores && m_gl->deleteSemaphores
                                       && m_gl->importSemaphoreFd && m_gl->signalSemaphore);
        }
        doneCurrent();
    }
    return true;
}

bool VulkanRingInterop::makeCurrent() {
    if (m_lifecycle.isDeviceLost() || m_display == EGL_NO_DISPLAY || m_context == EGL_NO_CONTEXT) {
        return false;
    }
    if (eglGetCurrentContext() == m_context && eglGetCurrentDisplay() == m_display) return true;
    const EGLBoolean ok = (m_surface != EGL_NO_SURFACE)
                              ? eglMakeCurrent(m_display, m_surface, m_surface, m_context)
                              : eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, m_context);
    if (!ok) {
        if (eglGetError() == EGL_CONTEXT_LOST) {
            m_lifecycle.latchDeviceLost(QStringLiteral("EGL context lost in eglMakeCurrent (EGL_CONTEXT_LOST)"));
        }
        return false;
    }
    return true;
}

void VulkanRingInterop::doneCurrent() {
    if (m_display != EGL_NO_DISPLAY && eglGetCurrentDisplay() == m_display) {
        eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
}

bool VulkanRingInterop::initialize(VkInstance instance,
                                   VkPhysicalDevice physDev,
                                   VkDevice device,
                                   quint32 queueFamilyIndex,
                                   quint32 queueIndex,
                                   const QSize &size,
                                   const QVector<WaylandDmabufFormat> &preferredScanoutFormats,
                                   QString *error) {
    if (m_initialized || m_lifecycle.isDeviceLost()) shutdown();
    if (instance == VK_NULL_HANDLE || physDev == VK_NULL_HANDLE || device == VK_NULL_HANDLE) {
        setErr(error, QStringLiteral("Invalid Vulkan handles"));
        return false;
    }

    m_instance = instance;
    m_physDev = physDev;
    m_device = device;
    m_queueFamily = queueFamilyIndex;
    m_queueIndex = queueIndex;
    m_preferredScanoutFormats = preferredScanoutFormats;
    vkGetDeviceQueue(m_device, m_queueFamily, m_queueIndex, &m_queue);

    m_vkGetMemoryFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
        vkGetDeviceProcAddr(m_device, "vkGetMemoryFdKHR"));
    m_vkGetModProps = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
        vkGetDeviceProcAddr(m_device, "vkGetImageDrmFormatModifierPropertiesEXT"));
    m_vkGetSemaphoreFd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
        vkGetDeviceProcAddr(m_device, "vkGetSemaphoreFdKHR"));
    m_vkImportSemaphoreFd = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(
        vkGetDeviceProcAddr(m_device, "vkImportSemaphoreFdKHR"));

    if (!m_vkGetMemoryFd || !m_vkGetModProps) {
        setErr(error, QStringLiteral("Vulkan DMA-BUF / DRM-modifier extensions unavailable on VkDevice"));
        shutdown();
        return false;
    }
    if (!createEglContext(physDev, error)) {
        shutdown();
        return false;
    }
    if (!createRingResources(size, /*isResize=*/false, error)) {
        shutdown();
        return false;
    }
    m_initialized = true;
    return true;
}

bool VulkanRingInterop::resize(const QSize &size, QString *error) {
    if (m_lifecycle.isDeviceLost()) {
        if (error) *error = m_lifecycle.fallbackReason();
        return false;
    }
    if (!m_device) {
        setErr(error, QStringLiteral("resize() called before initialize()"));
        return false;
    }
    const QSize clamped(std::max(128, size.width()), std::max(128, size.height()));
    if (m_slotsReady && m_size == clamped) return true;
    destroyRingResources(/*skipDeviceWaitIdle=*/false);
    if (m_lifecycle.isDeviceLost()) {
        if (error) *error = m_lifecycle.fallbackReason();
        return false;
    }
    return createRingResources(clamped, /*isResize=*/true, error);
}

bool VulkanRingInterop::createFrameReadFences(QString *error) {
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    for (int i = 0; i < kFrameReadFenceCount; ++i) {
        const VkResult r = vkCreateFence(m_device, &fenceInfo, nullptr,
                                         &m_frameReadFences[static_cast<size_t>(i)]);
        if (r != VK_SUCCESS) {
            if (r == VK_ERROR_DEVICE_LOST) {
                const QString msg = QStringLiteral("vkCreateFence(frameReadFence) returned VK_ERROR_DEVICE_LOST");
                if (error) *error = msg;
                m_lifecycle.latchDeviceLost(msg);
            } else {
                setErr(error, QStringLiteral("vkCreateFence(frameReadFence) failed: %1").arg(int(r)));
            }
            return false;
        }
    }
    return true;
}

bool VulkanRingInterop::transitionImageToGeneral(VkImage image, QString *error) {
    if (!m_device || !m_queue || image == VK_NULL_HANDLE) return false;
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = m_queueFamily;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkResult r = vkCreateCommandPool(m_device, &poolInfo, nullptr, &pool);
    if (r != VK_SUCCESS) {
        if (r == VK_ERROR_DEVICE_LOST) {
            const QString msg = QStringLiteral("vkCreateCommandPool returned VK_ERROR_DEVICE_LOST");
            if (error) *error = msg;
            m_lifecycle.latchDeviceLost(msg);
        }
        return false;
    }

    VkCommandBufferAllocateInfo cbInfo{};
    cbInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbInfo.commandPool = pool;
    cbInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbInfo.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    r = vkAllocateCommandBuffers(m_device, &cbInfo, &cb);
    if (r != VK_SUCCESS) {
        vkDestroyCommandPool(m_device, pool, nullptr);
        if (r == VK_ERROR_DEVICE_LOST) {
            const QString msg = QStringLiteral("vkAllocateCommandBuffers returned VK_ERROR_DEVICE_LOST");
            if (error) *error = msg;
            m_lifecycle.latchDeviceLost(msg);
        }
        return false;
    }

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    r = vkBeginCommandBuffer(cb, &beginInfo);
    if (r == VK_SUCCESS) {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
        vkCmdPipelineBarrier(cb,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
        r = vkEndCommandBuffer(cb);
    }
    if (r == VK_SUCCESS) {
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cb;
        r = vkQueueSubmit(m_queue, 1, &submit, VK_NULL_HANDLE);
        if (r == VK_SUCCESS) {
            r = vkQueueWaitIdle(m_queue);
        }
    }
    vkDestroyCommandPool(m_device, pool, nullptr);
    if (r == VK_ERROR_DEVICE_LOST) {
        const QString msg = QStringLiteral("Vulkan layout transition returned VK_ERROR_DEVICE_LOST");
        if (error) *error = msg;
        m_lifecycle.latchDeviceLost(msg);
    }
    return r == VK_SUCCESS;
}

bool VulkanRingInterop::initSlotSyncPrimitives(RingSlot &slot, QString *error) {
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    const VkResult fenceRes = vkCreateFence(m_device, &fenceInfo, nullptr, &slot.vkProducerFence);
    if (fenceRes != VK_SUCCESS) {
        slot.vkProducerFence = VK_NULL_HANDLE;
        if (fenceRes == VK_ERROR_DEVICE_LOST) {
            const QString msg = QStringLiteral("vkCreateFence(producer) returned VK_ERROR_DEVICE_LOST");
            if (error) *error = msg;
            m_lifecycle.latchDeviceLost(msg);
        }
        return false;
    }

    // Path 1: VK_KHR_external_semaphore_fd + GL_EXT_semaphore_fd (pure GPU-to-GPU semaphore!)
    if (m_gl && m_gl->hasExtSemaphoreFd && m_vkGetSemaphoreFd) {
        VkExportSemaphoreCreateInfo exportSem{};
        exportSem.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
        exportSem.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;

        VkSemaphoreCreateInfo semInfo{};
        semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        semInfo.pNext = &exportSem;

        VkSemaphore vkSem = VK_NULL_HANDLE;
        const VkResult semRes = vkCreateSemaphore(m_device, &semInfo, nullptr, &vkSem);
        if (semRes == VK_ERROR_DEVICE_LOST) {
            const QString msg = QStringLiteral("vkCreateSemaphore(ext) returned VK_ERROR_DEVICE_LOST");
            if (error) *error = msg;
            m_lifecycle.latchDeviceLost(msg);
            return false;
        }
        if (semRes == VK_SUCCESS) {
            VkSemaphoreGetFdInfoKHR getFd{};
            getFd.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
            getFd.semaphore = vkSem;
            getFd.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
            int semFd = -1;
            const VkResult fdRes = m_vkGetSemaphoreFd(m_device, &getFd, &semFd);
            if (fdRes == VK_ERROR_DEVICE_LOST) {
                vkDestroySemaphore(m_device, vkSem, nullptr);
                const QString msg = QStringLiteral("vkGetSemaphoreFdKHR returned VK_ERROR_DEVICE_LOST");
                if (error) *error = msg;
                m_lifecycle.latchDeviceLost(msg);
                return false;
            }
            if (fdRes == VK_SUCCESS && semFd >= 0) {
                if (makeCurrent()) {
                    GLuint glSem = 0;
                    m_gl->genSemaphores(1, &glSem);
                    while (glGetError() != GL_NO_ERROR) {}
                    m_gl->importSemaphoreFd(glSem, GL_HANDLE_TYPE_OPAQUE_FD_EXT, semFd);
                    if (glGetError() == GL_NO_ERROR && glSem != 0) {
                        // GL_EXT_semaphore_fd takes ownership of semFd on success!
                        slot.vkExtSem = vkSem;
                        slot.glExtSem = glSem;
                        return true;
                    }
                    if (glSem != 0) m_gl->deleteSemaphores(1, &glSem);
                }
#ifdef Q_OS_UNIX
                ::close(semFd);
#endif
            }
            vkDestroySemaphore(m_device, vkSem, nullptr);
        }
    }

    // Path 2: Linux 5.20+ DMA_BUF_IOCTL_EXPORT_SYNC_FILE + vkImportSemaphoreFdKHR(SYNC_FD)
#if defined(Q_OS_UNIX) && defined(__linux__) && defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
    if (m_vkImportSemaphoreFd && slot.dmabufFd >= 0) {
        dma_buf_export_sync_file probeArg{};
        probeArg.flags = DMA_BUF_SYNC_READ;
        probeArg.fd = -1;
        if (::ioctl(slot.dmabufFd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &probeArg) == 0 && probeArg.fd >= 0) {
            ::close(probeArg.fd);
            VkSemaphoreCreateInfo semInfo{};
            semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            const VkResult r = vkCreateSemaphore(m_device, &semInfo, nullptr, &slot.vkSyncFileSem);
            if (r == VK_SUCCESS) {
                return true;
            }
            if (r == VK_ERROR_DEVICE_LOST) {
                const QString msg = QStringLiteral("vkCreateSemaphore(syncFile) returned VK_ERROR_DEVICE_LOST");
                if (error) *error = msg;
                m_lifecycle.latchDeviceLost(msg);
                return false;
            }
        }
    }
#endif

    // Path 3: 3-slot ring-rotated GLsync fence (still 0 glFinish()!)
    return true;
}

bool VulkanRingInterop::createSlotWithModifier(RingSlot &slot,
                                               VkFormat vkFmt,
                                               uint32_t drmFourcc,
                                               uint64_t modifier,
                                               const QSize &size,
                                               QString *modDescOut,
                                               QString *error) {
    VkImageDrmFormatModifierListCreateInfoEXT modList{};
    modList.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
    modList.drmFormatModifierCount = 1;
    modList.pDrmFormatModifiers = &modifier;

    VkExternalMemoryImageCreateInfo extInfo{};
    extInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    extInfo.pNext = &modList;
    extInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkImageCreateInfo imgInfo{};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.pNext = &extInfo;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = vkFmt;
    imgInfo.extent = {static_cast<uint32_t>(size.width()), static_cast<uint32_t>(size.height()), 1};
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    imgInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                    | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage image = VK_NULL_HANDLE;
    VkResult r = vkCreateImage(m_device, &imgInfo, nullptr, &image);
    if (r != VK_SUCCESS) {
        if (r == VK_ERROR_DEVICE_LOST) {
            const QString msg = QStringLiteral("vkCreateImage returned VK_ERROR_DEVICE_LOST");
            if (error) *error = msg;
            m_lifecycle.latchDeviceLost(msg);
        } else if (error) {
            *error = QStringLiteral("vkCreateImage(mod 0x%1) failed: %2").arg(modifier, 0, 16).arg(int(r));
        }
        return false;
    }

    VkImageDrmFormatModifierPropertiesEXT actualMod{};
    actualMod.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT;
    r = m_vkGetModProps(m_device, image, &actualMod);
    if (r != VK_SUCCESS) {
        vkDestroyImage(m_device, image, nullptr);
        if (r == VK_ERROR_DEVICE_LOST) {
            const QString msg = QStringLiteral("vkGetImageDrmFormatModifierPropertiesEXT returned VK_ERROR_DEVICE_LOST");
            if (error) *error = msg;
            m_lifecycle.latchDeviceLost(msg);
        }
        return false;
    }

    // Per Vulkan spec VUID-vkGetImageSubresourceLayout-tiling-02271, DRM-format-modifier
    // images MUST query VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT (not VK_IMAGE_ASPECT_COLOR_BIT)!
    VkImageSubresource sub{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
    VkSubresourceLayout layout{};
    vkGetImageSubresourceLayout(m_device, image, &sub, &layout);

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(m_device, image, &req);
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(m_physDev, &memProps);
    uint32_t memType = ~0u;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((req.memoryTypeBits & (1u << i))
            && (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            memType = i;
            break;
        }
    }
    if (memType == ~0u) {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if (req.memoryTypeBits & (1u << i)) {
                memType = i;
                break;
            }
        }
    }
    if (memType == ~0u) {
        vkDestroyImage(m_device, image, nullptr);
        return false;
    }

    VkMemoryDedicatedAllocateInfo dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.image = image;
    VkExportMemoryAllocateInfo exportInfo{};
    exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    exportInfo.pNext = &dedicated;
    exportInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.pNext = &exportInfo;
    allocInfo.allocationSize = req.size;
    allocInfo.memoryTypeIndex = memType;

    VkDeviceMemory memory = VK_NULL_HANDLE;
    r = vkAllocateMemory(m_device, &allocInfo, nullptr, &memory);
    if (r != VK_SUCCESS) {
        vkDestroyImage(m_device, image, nullptr);
        if (r == VK_ERROR_DEVICE_LOST) {
            const QString msg = QStringLiteral("vkAllocateMemory returned VK_ERROR_DEVICE_LOST");
            if (error) *error = msg;
            m_lifecycle.latchDeviceLost(msg);
        }
        return false;
    }
    r = vkBindImageMemory(m_device, image, memory, 0);
    if (r != VK_SUCCESS || !transitionImageToGeneral(image, error)) {
        if (m_device != VK_NULL_HANDLE) {
            vkFreeMemory(m_device, memory, nullptr);
            vkDestroyImage(m_device, image, nullptr);
        }
        if (r == VK_ERROR_DEVICE_LOST) {
            const QString msg = QStringLiteral("vkBindImageMemory returned VK_ERROR_DEVICE_LOST");
            if (error) *error = msg;
            m_lifecycle.latchDeviceLost(msg);
        }
        return false;
    }

    VkMemoryGetFdInfoKHR fdInfo{};
    fdInfo.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    fdInfo.memory = memory;
    fdInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int dmabufFd = -1;
    r = m_vkGetMemoryFd(m_device, &fdInfo, &dmabufFd);
    if (r != VK_SUCCESS || dmabufFd < 0) {
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        if (r == VK_ERROR_DEVICE_LOST) {
            const QString msg = QStringLiteral("vkGetMemoryFdKHR returned VK_ERROR_DEVICE_LOST");
            if (error) *error = msg;
            m_lifecycle.latchDeviceLost(msg);
        }
        return false;
    }

    if (!makeCurrent()) {
#ifdef Q_OS_UNIX
        ::close(dmabufFd);
#endif
        if (m_device != VK_NULL_HANDLE) {
            vkFreeMemory(m_device, memory, nullptr);
            vkDestroyImage(m_device, image, nullptr);
        }
        return false;
    }

    while (glGetError() != GL_NO_ERROR) {}
    const EGLint attrs[] = {
        EGL_WIDTH, size.width(),
        EGL_HEIGHT, size.height(),
        EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(drmFourcc),
        EGL_DMA_BUF_PLANE0_FD_EXT, dmabufFd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, static_cast<EGLint>(layout.offset),
        EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<EGLint>(layout.rowPitch),
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, static_cast<EGLint>(actualMod.drmFormatModifier & 0xffffffffu),
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, static_cast<EGLint>(actualMod.drmFormatModifier >> 32),
        EGL_NONE
    };
    EGLImageKHR eglImage = m_eglCreateImage(m_display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
    if (eglImage == EGL_NO_IMAGE_KHR) {
        doneCurrent();
#ifdef Q_OS_UNIX
        ::close(dmabufFd);
#endif
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        return false;
    }

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    m_gl->eglImageTargetTexture2D(GL_TEXTURE_2D, reinterpret_cast<GLeglImageOES>(eglImage));
    if (glGetError() != GL_NO_ERROR) {
        glDeleteTextures(1, &tex);
        m_eglDestroyImage(m_display, eglImage);
        doneCurrent();
#ifdef Q_OS_UNIX
        ::close(dmabufFd);
#endif
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        return false;
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        m_eglDestroyImage(m_display, eglImage);
        doneCurrent();
#ifdef Q_OS_UNIX
        ::close(dmabufFd);
#endif
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        return false;
    }
    glViewport(0, 0, size.width(), size.height());
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glFlush();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    slot.image = image;
    slot.memory = memory;
    slot.memorySize = req.size;
    slot.dmabufFd = dmabufFd; // Kept open for DMA_BUF_IOCTL_EXPORT_SYNC_FILE; closed on destroyRingResources()!
    slot.eglImage = eglImage;
    slot.glTex = tex;
    slot.glFbo = fbo;
    slot.imageInGeneral = true;
    slot.hasContent = false;

    if (!initSlotSyncPrimitives(slot, error)) {
        return false;
    }

    if (modDescOut) {
        *modDescOut = QStringLiteral("drm-mod 0x%1 pitch=%2")
                          .arg(actualMod.drmFormatModifier, 0, 16)
                          .arg(layout.rowPitch);
    }
    return true;
}

bool VulkanRingInterop::tryCreateRingForFormat(SurfaceFormat fmt,
                                               VkFormat vkFmt,
                                               uint32_t drmFourcc,
                                               int glInternalFmt,
                                               int depthBits,
                                               const QSize &size,
                                               bool isResize,
                                               QString *error) {
    if (m_lifecycle.isDeviceLost()) return false;

    VkFormatProperties2 fmtProps{};
    fmtProps.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    VkDrmFormatModifierPropertiesListEXT modList{};
    modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
    fmtProps.pNext = &modList;
    vkGetPhysicalDeviceFormatProperties2(m_physDev, vkFmt, &fmtProps);
    if (modList.drmFormatModifierCount == 0) return false;

    std::vector<VkDrmFormatModifierPropertiesEXT> vkMods(modList.drmFormatModifierCount);
    modList.pDrmFormatModifierProperties = vkMods.data();
    vkGetPhysicalDeviceFormatProperties2(m_physDev, vkFmt, &fmtProps);

    // Optional EGL modifier intersection
    std::vector<EGLuint64KHR> eglMods;
    if (m_eglQueryDmaBufModifiers && m_display != EGL_NO_DISPLAY) {
        EGLint count = 0;
        if (m_eglQueryDmaBufModifiers(m_display, static_cast<EGLint>(drmFourcc), 0, nullptr, nullptr, &count)
            && count > 0) {
            eglMods.resize(static_cast<size_t>(count));
            std::vector<EGLBoolean> externalOnly(static_cast<size_t>(count));
            if (m_eglQueryDmaBufModifiers(m_display, static_cast<EGLint>(drmFourcc), count,
                                          eglMods.data(), externalOnly.data(), &count)) {
                std::vector<EGLuint64KHR> renderable;
                for (EGLint i = 0; i < count; ++i) {
                    if (!externalOnly[static_cast<size_t>(i)]) {
                        renderable.push_back(eglMods[static_cast<size_t>(i)]);
                    }
                }
                eglMods = std::move(renderable);
            } else {
                eglMods.clear();
            }
        }
    }

    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
                                      | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
                                      | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;

    struct ScoredMod {
        uint64_t mod = 0;
        int score = 0;
    };
    std::vector<ScoredMod> candidates;
    for (const auto &m : vkMods) {
        if ((m.drmFormatModifierTilingFeatures & need) != need) continue;
        if (m.drmFormatModifierPlaneCount != 1) continue;
        if (!eglMods.empty()
            && std::find(eglMods.begin(), eglMods.end(), m.drmFormatModifier) == eglMods.end()) {
            continue;
        }
        int score = (m.drmFormatModifier == DRM_FORMAT_MOD_LINEAR) ? 10 : 100;
        for (const auto &wl : m_preferredScanoutFormats) {
            if (wl.fourcc == drmFourcc && wl.modifier == m.drmFormatModifier) {
                score += wl.scanout ? 500 : 100;
                break;
            }
        }
        candidates.push_back({m.drmFormatModifier, score});
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const ScoredMod &a, const ScoredMod &b) { return a.score > b.score; });

    for (const auto &c : candidates) {
        if (m_lifecycle.isDeviceLost()) return false;
        bool allOk = createFrameReadFences(error);
        QString modDesc;
        for (int i = 0; allOk && i < kSlotCount; ++i) {
            if (!createSlotWithModifier(m_slots[static_cast<size_t>(i)], vkFmt, drmFourcc, c.mod,
                                        size, &modDesc, error)) {
                allOk = false;
                break;
            }
        }
        if (allOk) {
            m_size = size;
            m_surfaceFormat = fmt;
            m_glInternalFormat = glInternalFmt;
            m_colorBitDepth = depthBits;
            m_modifierInfo = modDesc;
            m_latestReadIndex = -1;
            m_slotsReady = true;
            ++m_generation;

            if (isResize) {
                m_lifecycle.resetSlotsForResize();
            } else {
                m_lifecycle.resetForInitialize();
            }

            bool allExtSem = true;
            bool allSyncFile = true;
            for (const auto &s : m_slots) {
                if (s.vkExtSem == VK_NULL_HANDLE || s.glExtSem == 0) allExtSem = false;
                if (s.vkSyncFileSem == VK_NULL_HANDLE) allSyncFile = false;
            }
            if (allExtSem) {
                m_syncMode = InteropSyncMode::ExternalSemaphoreFd;
            } else if (allSyncFile) {
                m_syncMode = InteropSyncMode::DmabufSyncFile;
            } else {
                m_syncMode = InteropSyncMode::GlFenceRing;
            }

            doneCurrent();
            qInfo().noquote() << "[LumaCinema] VulkanRingInterop ready:" << kSlotCount << "slots"
                              << size << surfaceFormatName() << m_modifierInfo
                              << "sync=" << interopSyncModeToString(m_syncMode)
                              << "maxFramesInFlight=" << m_lifecycle.maxFramesInFlight()
                              << "gl=" << m_glRenderer;
            return true;
        }
        destroyRingResources(/*skipDeviceWaitIdle=*/m_lifecycle.isDeviceLost());
        if (m_lifecycle.isDeviceLost()) return false;
    }
    return false;
}

bool VulkanRingInterop::createRingResources(const QSize &requestedSize, bool isResize, QString *error) {
    if (m_lifecycle.isDeviceLost()) {
        if (error) *error = m_lifecycle.fallbackReason();
        return false;
    }
    const QSize sz(std::max(128, requestedSize.width()), std::max(128, requestedSize.height()));

    // Automatic format fallback chain: RGBA16F -> RGB10A2 -> RGBA8
    if (tryCreateRingForFormat(SurfaceFormat::RGBA16F, VK_FORMAT_R16G16B16A16_SFLOAT,
                               DRM_FORMAT_ABGR16161616F, GL_RGBA16F, 16, sz, isResize, error)) {
        return true;
    }
    if (m_lifecycle.isDeviceLost()) return false;

    if (tryCreateRingForFormat(SurfaceFormat::RGB10A2, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                               DRM_FORMAT_ABGR2101010, GL_RGB10_A2, 10, sz, isResize, error)) {
        return true;
    }
    if (m_lifecycle.isDeviceLost()) return false;

    if (tryCreateRingForFormat(SurfaceFormat::RGBA8, VK_FORMAT_R8G8B8A8_UNORM,
                               DRM_FORMAT_ABGR8888, GL_RGBA8, 8, sz, isResize, error)) {
        return true;
    }
    if (m_lifecycle.isDeviceLost()) return false;

    setErr(error, QStringLiteral("No DMA-BUF format/modifier (RGBA16F/RGB10A2/RGBA8) succeeded for Vulkan<->EGL ring"));
    return false;
}

VulkanRingInterop::AcquireResult VulkanRingInterop::acquireWriteSlot() {
    AcquireResult result{};
    if (m_lifecycle.isDeviceLost()) {
        result.status = AcquireStatus::DeviceLost;
        return result;
    }
    if (!m_slotsReady) {
        result.status = AcquireStatus::NotReady;
        return result;
    }

    int idx = -1;
    bool retryOnFrameEnd = false;
    result.status = m_lifecycle.acquireWriteSlot(&idx, &retryOnFrameEnd);
    result.shouldRetryOnFrameEnd = retryOnFrameEnd;

    if (result.status != AcquireStatus::Acquired || idx < 0 || idx >= kSlotCount) {
        return result;
    }

    const RingSlot &slot = m_slots[static_cast<size_t>(idx)];
    result.slot = SlotInfo{
        idx,
        slot.image,
        slot.glTex,
        slot.glFbo,
        m_glInternalFormat,
        m_colorBitDepth,
        slot.imageInGeneral,
    };
    return result;
}

void VulkanRingInterop::abortWriteSlot(int slotIndex) {
    m_lifecycle.abortWriteSlot(slotIndex);
}

bool VulkanRingInterop::commitWriteSlot(int slotIndex) {
    if (m_lifecycle.isDeviceLost() || !m_slotsReady || slotIndex < 0 || slotIndex >= kSlotCount) {
        return false;
    }
    RingSlot &slot = m_slots[static_cast<size_t>(slotIndex)];

    // STRICTLY ZERO glFinish()! Pure GPU sync handoff per active InteropSyncMode:
    if (m_syncMode == InteropSyncMode::ExternalSemaphoreFd && slot.glExtSem != 0 && m_gl && m_gl->signalSemaphore) {
        const GLenum dstLayout = GL_LAYOUT_GENERAL_EXT;
        m_gl->signalSemaphore(slot.glExtSem, 0, nullptr, 1, &slot.glTex, &dstLayout);
        glFlush();
        if (isGlOrEglContextLost()) {
            m_lifecycle.latchDeviceLost(QStringLiteral("GL/EGL context lost while signaling external semaphore"));
            return false;
        }
        slot.imageInGeneral = true;
        slot.pendingExtSemWait = true;
    } else if (m_syncMode == InteropSyncMode::DmabufSyncFile) {
        glFlush();
        if (isGlOrEglContextLost()) {
            m_lifecycle.latchDeviceLost(QStringLiteral("GL/EGL context lost before DMA-BUF sync_file export"));
            return false;
        }
#if defined(Q_OS_UNIX) && defined(__linux__) && defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
        if (slot.pendingSyncFd >= 0) {
            ::close(slot.pendingSyncFd);
            slot.pendingSyncFd = -1;
        }
        if (slot.dmabufFd >= 0) {
            dma_buf_export_sync_file arg{};
            arg.flags = DMA_BUF_SYNC_READ;
            arg.fd = -1;
            if (::ioctl(slot.dmabufFd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &arg) == 0 && arg.fd >= 0) {
                slot.pendingSyncFd = arg.fd;
            }
        }
#endif
    } else {
        if (slot.glFence) {
            glDeleteSync(static_cast<GLsync>(slot.glFence));
            slot.glFence = nullptr;
        }
        GLsync sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glFlush();
        if (!sync || isGlOrEglContextLost()) {
            if (sync) glDeleteSync(sync);
            m_lifecycle.latchDeviceLost(QStringLiteral("GL/EGL context lost creating GLsync producer fence"));
            return false;
        }
        slot.glFence = static_cast<void *>(sync);
    }

    slot.hasContent = true;
    m_latestReadIndex = slotIndex;
    return m_lifecycle.commitWriteSlot(slotIndex);
}

void VulkanRingInterop::markSlotPresented(int slotIndex) {
    m_lifecycle.markSlotPresented(slotIndex);
}

RingFrameEndResult VulkanRingInterop::onFrameEnded() {
    return m_lifecycle.onFrameEnded();
}

VulkanRingInterop::SlotInfo VulkanRingInterop::slotInfo(int slotIndex) const {
    if (!m_slotsReady || m_lifecycle.isDeviceLost() || slotIndex < 0 || slotIndex >= kSlotCount) {
        return {};
    }
    const RingSlot &slot = m_slots[static_cast<size_t>(slotIndex)];
    return SlotInfo{
        slotIndex,
        slot.image,
        slot.glTex,
        slot.glFbo,
        m_glInternalFormat,
        m_colorBitDepth,
        slot.imageInGeneral,
    };
}

VulkanRingInterop::SlotInfo VulkanRingInterop::latestReadSlot() const {
    return slotInfo(m_latestReadIndex);
}

bool VulkanRingInterop::submitGpuWaitForSlot(int slotIndex) {
    if (m_lifecycle.isDeviceLost() || !m_slotsReady || !m_queue
        || slotIndex < 0 || slotIndex >= kSlotCount) {
        return false;
    }
    RingSlot &slot = m_slots[static_cast<size_t>(slotIndex)];

    if (m_syncMode == InteropSyncMode::ExternalSemaphoreFd && slot.pendingExtSemWait
        && slot.vkExtSem != VK_NULL_HANDLE) {
        VkFence fence = slot.vkProducerFence;
        if (fence != VK_NULL_HANDLE && slot.vkProducerFenceInFlight) {
            // Defensive check: acquireWriteSlot() already ensured the producer fence is idle.
            const RingFenceStatus st = pollHardwareSlotProducerFence(slotIndex);
            if (st == RingFenceStatus::DeviceLost) {
                m_lifecycle.latchDeviceLost(QStringLiteral("Producer wait fence reported VK_ERROR_DEVICE_LOST"));
                return false;
            }
            if (st == RingFenceStatus::Busy) {
                return false;
            }
        }
        const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &slot.vkExtSem;
        submit.pWaitDstStageMask = &waitStage;
        const VkResult subRes = vkQueueSubmit(m_queue, 1, &submit, fence);
        slot.pendingExtSemWait = false;
        if (subRes == VK_SUCCESS) {
            if (fence != VK_NULL_HANDLE) {
                slot.vkProducerFenceInFlight = true;
            }
            return true;
        }
        m_lifecycle.latchDeviceLost(
            QStringLiteral("vkQueueSubmit(externalSemaphore) failed: %1").arg(int(subRes)));
        return false;
    }

    if (m_syncMode == InteropSyncMode::DmabufSyncFile && slot.pendingSyncFd >= 0
        && slot.vkSyncFileSem != VK_NULL_HANDLE && m_vkImportSemaphoreFd) {
        VkFence fence = slot.vkProducerFence;
        if (fence != VK_NULL_HANDLE && slot.vkProducerFenceInFlight) {
            const RingFenceStatus st = pollHardwareSlotProducerFence(slotIndex);
            if (st == RingFenceStatus::DeviceLost) {
#ifdef Q_OS_UNIX
                ::close(slot.pendingSyncFd);
#endif
                slot.pendingSyncFd = -1;
                m_lifecycle.latchDeviceLost(QStringLiteral("Producer wait fence reported VK_ERROR_DEVICE_LOST"));
                return false;
            }
            if (st == RingFenceStatus::Busy) {
#ifdef Q_OS_UNIX
                ::close(slot.pendingSyncFd);
#endif
                slot.pendingSyncFd = -1;
                return false;
            }
        }
        VkImportSemaphoreFdInfoKHR imp{};
        imp.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR;
        imp.semaphore = slot.vkSyncFileSem;
        imp.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
        imp.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        imp.fd = slot.pendingSyncFd;
        const VkResult impRes = m_vkImportSemaphoreFd(m_device, &imp);
        if (impRes == VK_SUCCESS) {
            slot.pendingSyncFd = -1; // Vulkan takes ownership of fd on VK_SUCCESS
            const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            VkSubmitInfo submit{};
            submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            submit.waitSemaphoreCount = 1;
            submit.pWaitSemaphores = &slot.vkSyncFileSem;
            submit.pWaitDstStageMask = &waitStage;
            const VkResult subRes = vkQueueSubmit(m_queue, 1, &submit, fence);
            if (subRes == VK_SUCCESS) {
                if (fence != VK_NULL_HANDLE) {
                    slot.vkProducerFenceInFlight = true;
                }
                return true;
            }
            m_lifecycle.latchDeviceLost(
                QStringLiteral("vkQueueSubmit(syncFile) failed: %1").arg(int(subRes)));
            return false;
        }
#ifdef Q_OS_UNIX
        ::close(slot.pendingSyncFd);
#endif
        slot.pendingSyncFd = -1;
        if (impRes == VK_ERROR_DEVICE_LOST) {
            m_lifecycle.latchDeviceLost(QStringLiteral("vkImportSemaphoreFdKHR returned VK_ERROR_DEVICE_LOST"));
        }
        return false;
    }

    // GlFenceRing mode: producer fence is checked on slot reuse, no Vulkan semaphore wait to submit.
    return true;
}

void VulkanRingInterop::recordSamplingBarrier(VkCommandBuffer cmdBuf, int slotIndex) {
    if (!cmdBuf || !m_slotsReady || m_lifecycle.isDeviceLost()
        || slotIndex < 0 || slotIndex >= kSlotCount) {
        return;
    }
    RingSlot &slot = m_slots[static_cast<size_t>(slotIndex)];
    if (slot.image == VK_NULL_HANDLE) return;

    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = slot.imageInGeneral ? VK_IMAGE_LAYOUT_GENERAL
                                            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = slot.image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmdBuf,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);
    slot.imageInGeneral = false;
}

void VulkanRingInterop::destroyRingResources(bool skipDeviceWaitIdle) {
    bool sawDeviceLost = false;
    if (!skipDeviceWaitIdle && !m_lifecycle.isDeviceLost()
        && m_device != VK_NULL_HANDLE && m_slotsReady) {
        const VkResult idleRes = vkDeviceWaitIdle(m_device);
        if (idleRes == VK_ERROR_DEVICE_LOST) {
            sawDeviceLost = true;
        }
    }

    // Attempt to make EGL context current to free GL objects; never trigger recursive device loss here.
    bool hasGl = false;
    if (m_display != EGL_NO_DISPLAY && m_context != EGL_NO_CONTEXT) {
        if (eglGetCurrentContext() == m_context && eglGetCurrentDisplay() == m_display) {
            hasGl = true;
        } else {
            hasGl = (m_surface != EGL_NO_SURFACE)
                        ? (eglMakeCurrent(m_display, m_surface, m_surface, m_context) == EGL_TRUE)
                        : (eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, m_context) == EGL_TRUE);
        }
    }

    for (auto &slot : m_slots) {
        if (hasGl) {
            if (slot.glFence) {
                glDeleteSync(static_cast<GLsync>(slot.glFence));
                slot.glFence = nullptr;
            }
            if (slot.glExtSem && m_gl && m_gl->deleteSemaphores) {
                m_gl->deleteSemaphores(1, &slot.glExtSem);
                slot.glExtSem = 0;
            }
            if (slot.glFbo) {
                glBindFramebuffer(GL_FRAMEBUFFER, slot.glFbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                glDeleteFramebuffers(1, &slot.glFbo);
                slot.glFbo = 0;
            }
            if (slot.glTex) {
                glDeleteTextures(1, &slot.glTex);
                slot.glTex = 0;
            }
        } else {
            slot.glFence = nullptr;
            slot.glExtSem = 0;
            slot.glFbo = 0;
            slot.glTex = 0;
        }

        // eglDestroyImageKHR only requires EGLDisplay, not a current context!
        if (m_display != EGL_NO_DISPLAY && slot.eglImage != EGL_NO_IMAGE_KHR && m_eglDestroyImage) {
            m_eglDestroyImage(m_display, slot.eglImage);
        }
        slot.eglImage = EGL_NO_IMAGE_KHR;

#ifdef Q_OS_UNIX
        if (slot.pendingSyncFd >= 0) {
            ::close(slot.pendingSyncFd);
            slot.pendingSyncFd = -1;
        }
        if (slot.dmabufFd >= 0) {
            ::close(slot.dmabufFd);
            slot.dmabufFd = -1;
        }
#endif
        if (m_device != VK_NULL_HANDLE) {
            if (slot.vkExtSem != VK_NULL_HANDLE) {
                vkDestroySemaphore(m_device, slot.vkExtSem, nullptr);
                slot.vkExtSem = VK_NULL_HANDLE;
            }
            if (slot.vkProducerFence != VK_NULL_HANDLE) {
                vkDestroyFence(m_device, slot.vkProducerFence, nullptr);
                slot.vkProducerFence = VK_NULL_HANDLE;
            }
            if (slot.vkSyncFileSem != VK_NULL_HANDLE) {
                vkDestroySemaphore(m_device, slot.vkSyncFileSem, nullptr);
                slot.vkSyncFileSem = VK_NULL_HANDLE;
            }
            if (slot.image != VK_NULL_HANDLE) {
                vkDestroyImage(m_device, slot.image, nullptr);
                slot.image = VK_NULL_HANDLE;
            }
            if (slot.memory != VK_NULL_HANDLE) {
                vkFreeMemory(m_device, slot.memory, nullptr);
                slot.memory = VK_NULL_HANDLE;
            }
        }
        slot.memorySize = 0;
        slot.vkProducerFenceInFlight = false;
        slot.pendingExtSemWait = false;
        slot.imageInGeneral = true;
        slot.hasContent = false;
    }

    if (m_device != VK_NULL_HANDLE) {
        for (auto &fence : m_frameReadFences) {
            if (fence != VK_NULL_HANDLE) {
                vkDestroyFence(m_device, fence, nullptr);
                fence = VK_NULL_HANDLE;
            }
        }
    } else {
        m_frameReadFences.fill(VK_NULL_HANDLE);
    }

    if (hasGl) {
        glFlush();
        doneCurrent();
    }
    m_slotsReady = false;
    m_size = QSize();
    m_modifierInfo.clear();
    m_latestReadIndex = -1;
    if (sawDeviceLost && !m_lifecycle.isDeviceLost()) {
        m_lifecycle.latchDeviceLost(QStringLiteral("vkDeviceWaitIdle returned VK_ERROR_DEVICE_LOST"));
    } else if (!m_lifecycle.isDeviceLost()) {
        m_lifecycle.markNotReady();
    }
}

void VulkanRingInterop::destroyEglContext() {
    if (m_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (m_context != EGL_NO_CONTEXT) {
            eglDestroyContext(m_display, m_context);
            m_context = EGL_NO_CONTEXT;
        }
        if (m_surface != EGL_NO_SURFACE) {
            eglDestroySurface(m_display, m_surface);
            m_surface = EGL_NO_SURFACE;
        }
        eglTerminate(m_display);
        m_display = EGL_NO_DISPLAY;
    }
    m_config = nullptr;
    m_gl.reset();
    m_glRenderer.clear();
    m_eglCreateImage = nullptr;
    m_eglDestroyImage = nullptr;
    m_eglQueryDmaBufModifiers = nullptr;
}

void VulkanRingInterop::shutdown() {
    destroyRingResources(/*skipDeviceWaitIdle=*/m_lifecycle.isDeviceLost());
    destroyEglContext();
    m_initialized = false;
    m_instance = VK_NULL_HANDLE;
    m_physDev = VK_NULL_HANDLE;
    m_device = VK_NULL_HANDLE;
    m_queue = VK_NULL_HANDLE;
    m_vkGetMemoryFd = nullptr;
    m_vkGetModProps = nullptr;
    m_vkGetSemaphoreFd = nullptr;
    m_vkImportSemaphoreFd = nullptr;
}

} // namespace luma
