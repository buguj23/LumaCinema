#pragma once

#include <QString>
#include <array>
#include <cstdint>
#include <functional>
#include <utility>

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

    void resetForInitialize(int activeSlotCount = kSlotCount);
    void resetSlotsForResize(int activeSlotCount = kSlotCount);
    void markNotReady();
    int activeSlotCount() const { return m_activeSlotCount; }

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
    int m_activeSlotCount = kSlotCount;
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

} // namespace luma
