#include "gpu/VulkanRingLifecycle.hpp"

#include <algorithm>

namespace luma {

void VulkanRingLifecycle::setMaxFramesInFlight(int frames) {
    m_maxFramesInFlight = std::max(kDefaultMaxFramesInFlight, frames);
}

void VulkanRingLifecycle::resetForInitialize(int activeSlotCount) {
    m_ready = true;
    m_deviceLost = false;
    m_activeSlotCount = std::clamp(activeSlotCount, 1, kSlotCount);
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

void VulkanRingLifecycle::resetSlotsForResize(int activeSlotCount) {
    if (m_deviceLost) return;
    // vkDeviceWaitIdle retired all previous GPU frame reads; preserve monotonic counters.
    m_activeSlotCount = std::clamp(activeSlotCount, 1, kSlotCount);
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
    if (slotIndex < 0 || slotIndex >= m_activeSlotCount) return false;
    const auto &slot = m_slots[static_cast<size_t>(slotIndex)];
    if (slot.lastPresentedFrameSeq == 0) {
        return true;
    }
    if (m_activeSlotCount == 1) {
        return m_retiredFrameSeq >= slot.lastPresentedFrameSeq;
    }
    const uint64_t requiredEndedSeq = slot.lastPresentedFrameSeq
                                      + static_cast<uint64_t>(m_maxFramesInFlight);
    return m_endedFrameSeq >= requiredEndedSeq
           && m_retiredFrameSeq >= slot.lastPresentedFrameSeq;
}

uint64_t VulkanRingLifecycle::slotLastPresentedFrameSeq(int slotIndex) const {
    if (slotIndex < 0 || slotIndex >= m_activeSlotCount) return 0;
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

    for (int attempt = 0; attempt < m_activeSlotCount; ++attempt) {
        const int idx = (m_nextCandidateIndex + attempt) % m_activeSlotCount;
        auto &slot = m_slots[static_cast<size_t>(idx)];

        // NEVER overwrite a slot currently being written. With >= 2 slots, also never
        // overwrite the actively presented or latest committed slot; in single-slot
        // low-VRAM degradation mode, reuse is strictly gated by full GPU read+producer retirement.
        if (slot.writeInProgress
            || (m_activeSlotCount > 1 && (idx == m_activePresentedSlot || idx == m_latestCommittedSlot))) {
            continue;
        }

        // Enforce BOTH Qt swapchain frames-in-flight retirement (for >= 2 slots) AND GPU post-render fence proof.
        if (slot.lastPresentedFrameSeq > 0) {
            if (m_activeSlotCount > 1) {
                const uint64_t requiredEndedSeq = slot.lastPresentedFrameSeq
                                                  + static_cast<uint64_t>(m_maxFramesInFlight);
                if (m_endedFrameSeq < requiredEndedSeq) {
                    continue;
                }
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
        m_nextCandidateIndex = (idx + 1) % m_activeSlotCount;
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
    if (slotIndex < 0 || slotIndex >= m_activeSlotCount) return;
    m_slots[static_cast<size_t>(slotIndex)].writeInProgress = false;
}

bool VulkanRingLifecycle::commitWriteSlot(int slotIndex) {
    if (m_deviceLost || !m_ready || slotIndex < 0 || slotIndex >= m_activeSlotCount) {
        return false;
    }
    auto &slot = m_slots[static_cast<size_t>(slotIndex)];
    slot.writeInProgress = false;
    slot.hasContent = true;
    m_latestCommittedSlot = slotIndex;
    return true;
}

void VulkanRingLifecycle::markSlotPresented(int slotIndex) {
    if (m_deviceLost || !m_ready || slotIndex < 0 || slotIndex >= m_activeSlotCount) {
        return;
    }
    m_activePresentedSlot = slotIndex;
    auto &slot = m_slots[static_cast<size_t>(slotIndex)];
    slot.lastPresentedFrameSeq = std::max(slot.lastPresentedFrameSeq, m_endedFrameSeq + 1);
}

bool VulkanRingLifecycle::hasAcquirableSlot() {
    if (m_deviceLost || !m_ready) return false;
    for (int idx = 0; idx < m_activeSlotCount; ++idx) {
        const auto &slot = m_slots[static_cast<size_t>(idx)];
        if (slot.writeInProgress
            || (m_activeSlotCount > 1 && (idx == m_activePresentedSlot || idx == m_latestCommittedSlot))) {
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
    if (presentedSlot >= 0 && presentedSlot < m_activeSlotCount) {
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
    t.ringSlotCount = (m_ready && !m_deviceLost) ? m_activeSlotCount : 0;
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

} // namespace luma
