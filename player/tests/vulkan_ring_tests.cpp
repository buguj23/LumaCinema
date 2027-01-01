#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>

#include "display/IVideoSurfaceHost.hpp"
#include "display/VideoViewportItem.hpp"
#include "gpu/VramBudgetPolicy.hpp"
#include "gpu/VulkanRingInterop.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QThread>

#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

static_assert(luma::VulkanRingInterop::kSlotCount == 3,
              "VulkanRingInterop must use a 3-slot ring");
static_assert(luma::VulkanRingLifecycle::kSlotCount == 3,
              "VulkanRingLifecycle must use a 3-slot ring");
static_assert(luma::VulkanRingLifecycle::kDefaultMaxFramesInFlight >= 2,
              "Default maxFramesInFlight must be >= 2");
static_assert(std::is_base_of_v<luma::IVideoSurfaceHost, luma::VideoViewportItem>,
              "VideoViewportItem must implement IVideoSurfaceHost");

namespace {

using namespace luma;

int g_passed = 0;
int g_failed = 0;

void expect(bool cond, const char *desc) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::cerr << "[FAIL] " << desc << std::endl;
    }
}

int countOpenProcessFds() {
    QDir fdDir(QStringLiteral("/proc/self/fd"));
    if (!fdDir.exists()) return -1;
    // Subtract 1 for the directory stream opened by QDir itself.
    return std::max(0, static_cast<int>(fdDir.entryList(QDir::NoDotAndDotDot | QDir::AllEntries).size()) - 1);
}

// Deterministic harness driving the EXACT production VulkanRingLifecycle state machine.
struct FakeGpuHarness {
    VulkanRingLifecycle lifecycle;
    std::array<RingFenceStatus, VulkanRingLifecycle::kFrameReadFenceCount> frameFenceStatus{};
    std::array<bool, VulkanRingLifecycle::kFrameReadFenceCount> frameFenceInFlight{};
    std::array<RingFenceStatus, VulkanRingLifecycle::kSlotCount> slotProducerStatus{};
    RingSubmitStatus nextSubmitStatus = RingSubmitStatus::Submitted;
    int submitCount = 0;
    int deviceLostCallbackCount = 0;
    QString lastDeviceLostReason;

    FakeGpuHarness() {
        frameFenceStatus.fill(RingFenceStatus::Busy);
        frameFenceInFlight.fill(false);
        slotProducerStatus.fill(RingFenceStatus::Signaled);

        RingSyncOps ops;
        ops.pollFrameReadFence = [this](int fenceIdx) {
            if (fenceIdx < 0 || fenceIdx >= VulkanRingLifecycle::kFrameReadFenceCount) {
                return RingFenceStatus::DeviceLost;
            }
            const auto st = frameFenceStatus[static_cast<size_t>(fenceIdx)];
            if (st == RingFenceStatus::Signaled) {
                frameFenceInFlight[static_cast<size_t>(fenceIdx)] = false;
                frameFenceStatus[static_cast<size_t>(fenceIdx)] = RingFenceStatus::Busy;
            }
            return st;
        };
        ops.submitFrameReadFence = [this](int fenceIdx) {
            ++submitCount;
            if (nextSubmitStatus != RingSubmitStatus::Submitted) {
                return nextSubmitStatus;
            }
            if (fenceIdx < 0 || fenceIdx >= VulkanRingLifecycle::kFrameReadFenceCount) {
                return RingSubmitStatus::DeviceLost;
            }
            // Invariant: Vulkan forbids submitting a fence that is already in flight!
            if (frameFenceInFlight[static_cast<size_t>(fenceIdx)]) {
                return RingSubmitStatus::DeviceLost;
            }
            frameFenceInFlight[static_cast<size_t>(fenceIdx)] = true;
            frameFenceStatus[static_cast<size_t>(fenceIdx)] = RingFenceStatus::Busy;
            return RingSubmitStatus::Submitted;
        };
        ops.pollSlotProducerFence = [this](int slotIdx) {
            if (slotIdx < 0 || slotIdx >= VulkanRingLifecycle::kSlotCount) {
                return RingFenceStatus::DeviceLost;
            }
            return slotProducerStatus[static_cast<size_t>(slotIdx)];
        };
        ops.onDeviceLost = [this](const QString &reason) {
            ++deviceLostCallbackCount;
            lastDeviceLostReason = reason;
        };
        lifecycle.setSyncOps(std::move(ops));
        lifecycle.resetForInitialize();
    }

    void signalFrameFence(int fenceIdx) {
        frameFenceStatus[static_cast<size_t>(fenceIdx)] = RingFenceStatus::Signaled;
    }

    void signalAllInFlightFrameFences() {
        for (int i = 0; i < VulkanRingLifecycle::kFrameReadFenceCount; ++i) {
            if (frameFenceInFlight[static_cast<size_t>(i)]) {
                frameFenceStatus[static_cast<size_t>(i)] = RingFenceStatus::Signaled;
            }
        }
    }
};

void testThreeSlotRetirementOrdering() {
    FakeGpuHarness h;
    h.lifecycle.setMaxFramesInFlight(0);
    expect(h.lifecycle.maxFramesInFlight() == 2,
           "setMaxFramesInFlight(0) clamps to >= 2");
    h.lifecycle.setMaxFramesInFlight(1);
    expect(h.lifecycle.maxFramesInFlight() == 2,
           "setMaxFramesInFlight(1) clamps to >= 2");

    // Frame 1: acquire Slot 0 -> commit -> present -> afterFrameEnd (submits fence 0)
    int slot = -1;
    bool retry = false;
    expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 0,
           "Frame 1 acquires slot 0");
    expect(h.lifecycle.commitWriteSlot(0), "Frame 1 commits slot 0");
    h.lifecycle.markSlotPresented(0);
    auto fe1 = h.lifecycle.onFrameEnded();
    expect(fe1.ok && fe1.endedFrameSeq == 1 && fe1.retiredFrameSeq == 0,
           "Frame 1 end advances endedFrameSeq=1 while GPU fence 0 is still in flight");
    expect(!h.lifecycle.isSlotReadRetired(0),
           "Slot 0 is NOT retired immediately after Frame 1");

    // Even if Frame 1's GPU fence signals immediately, Slot 0 is STILL active & within maxFramesInFlight=2!
    h.signalFrameFence(0);

    // Frame 2: must acquire Slot 1 (NEVER Slot 0!)
    expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 1,
           "Frame 2 acquires slot 1 (protects active slot 0)");
    expect(h.lifecycle.commitWriteSlot(1), "Frame 2 commits slot 1");
    h.lifecycle.markSlotPresented(1);
    auto fe2 = h.lifecycle.onFrameEnded();
    expect(fe2.ok && fe2.endedFrameSeq == 2 && fe2.retiredFrameSeq == 1,
           "Frame 2 end polls fence 0 (retiredFrameSeq=1) and advances endedFrameSeq=2");
    expect(!h.lifecycle.isSlotReadRetired(0),
           "Slot 0 stays protected at endedFrameSeq=2 (< 1 + maxFramesInFlight=2)");

    // Frame 3: must acquire Slot 2 (Slot 0 is still < 1+2, Slot 1 is active)
    expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 2,
           "Frame 3 acquires slot 2 (protects slot 0 and active slot 1)");
    expect(h.lifecycle.commitWriteSlot(2), "Frame 3 commits slot 2");
    h.lifecycle.markSlotPresented(2);
    auto fe3 = h.lifecycle.onFrameEnded();
    expect(fe3.ok && fe3.endedFrameSeq == 3,
           "Frame 3 end advances endedFrameSeq=3");
    expect(h.lifecycle.isSlotReadRetired(0),
           "Slot 0 is retired once endedFrameSeq=3 >= 1+2 AND retiredFrameSeq >= 1");
    expect(!h.lifecycle.isSlotReadRetired(1),
           "Slot 1 is NOT retired at endedFrameSeq=3 (< 2+2)");
    expect(!h.lifecycle.isSlotReadRetired(2),
           "Slot 2 is NOT retired (active displayed slot)");

    // Steady-state 9-frame rotation: verify exact 0, 1, 2, 0, 1, 2, 0, 1, 2 ordering!
    const std::array<int, 9> expectedOrder = {0, 1, 2, 0, 1, 2, 0, 1, 2};
    bool orderOk = true;
    for (int expected : expectedOrder) {
        h.signalAllInFlightFrameFences();
        if (h.lifecycle.acquireWriteSlot(&slot, &retry) != RingAcquireStatus::Acquired
            || slot != expected) {
            orderOk = false;
            break;
        }
        h.lifecycle.commitWriteSlot(slot);
        h.lifecycle.markSlotPresented(slot);
        auto fe = h.lifecycle.onFrameEnded();
        if (!fe.ok || fe.retryAction != RetryScheduleAction::None) {
            orderOk = false;
            break;
        }
    }
    expect(orderOk, "Steady-state 3-slot rotation follows exact 0->1->2 ordering with zero backpressure");
    const auto t = h.lifecycle.telemetry();
    expect(t.ringSlotCount == 3 && t.busyBackpressureCount == 0
               && t.fenceTimeoutCount == 0 && t.deviceLostCount == 0
               && t.retiredFrameSeq >= 11,
           "Steady-state telemetry reports 3 slots, 0 busy/timeout/deviceLost, monotonic retiredFrameSeq");

    // Paused/UI-only repaint protection: last presented slot was Slot 2!
    // Simulate 3 UI-only frames where VideoViewportItem didn't acquire a new slot,
    // so Qt kept sampling Slot 2 on every frame!
    for (int i = 0; i < 3; ++i) {
        h.signalAllInFlightFrameFences();
        h.lifecycle.onFrameEnded();
    }
    expect(h.lifecycle.slotLastPresentedFrameSeq(2) == h.lifecycle.telemetry().endedFrameSeq,
           "Paused/UI-only afterFrameEnd() advances displayed slot's lastPresentedFrameSeq");
    // Resume playback: must NOT overwrite active Slot 2!
    expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot != 2,
           "Resuming after paused repaints never overwrites currently displayed slot");
}

void testMaxFramesInFlightThreeBackpressure() {
    FakeGpuHarness h;
    h.lifecycle.setMaxFramesInFlight(3);
    expect(h.lifecycle.maxFramesInFlight() == 3, "setMaxFramesInFlight(3) honored");

    int slot = -1;
    bool retry = false;
    for (int f = 0; f < 3; ++f) {
        expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == f,
               "Frames 1..3 acquire slots 0..2 under maxFramesInFlight=3");
        h.lifecycle.commitWriteSlot(slot);
        h.lifecycle.markSlotPresented(slot);
        h.signalAllInFlightFrameFences();
        h.lifecycle.onFrameEnded();
    }
    // Frame 4: ended=3, slot 0 needs 1+3=4 -> MUST return Busy, NOT overwrite Slot 0!
    expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Busy && slot == -1 && retry,
           "Frame 4 returns Busy under maxFramesInFlight=3 rather than prematurely overwriting slot 0");
    // Reuse Slot 2 during Frame 4; after Frame 4 ends (ended=4), Slot 0 retires (4 >= 1+3)!
    h.signalAllInFlightFrameFences();
    auto fe4 = h.lifecycle.onFrameEnded();
    expect(fe4.ok && fe4.retryAction == RetryScheduleAction::WakeNextFrame,
           "afterFrameEnd() frees slot 0 and requests single WakeNextFrame");
    expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 0,
           "Frame 5 acquires newly retired slot 0");
}

void testSlowGpuBusyBackpressureAndZeroBusyLoop() {
    FakeGpuHarness h;
    int slot = -1;
    bool retry = false;

    // Fill all 3 slots, NEVER signaling their post-render GPU read fences (slow GPU!)
    for (int f = 0; f < 3; ++f) {
        expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == f,
               "Initial 3 frames fill slots 0, 1, 2");
        h.lifecycle.commitWriteSlot(slot);
        h.lifecycle.markSlotPresented(slot);
        auto fe = h.lifecycle.onFrameEnded();
        expect(fe.ok && fe.retiredFrameSeq == 0,
               "Slow GPU keeps retiredFrameSeq=0 while read fences remain unsignaled");
    }

    // Now run 5 consecutive frames while ALL post-render GPU fences stay Busy (VK_NOT_READY).
    // Prove: (1) ZERO slot overwrite, (2) explicit Busy backpressure, (3) exponential bounded
    // backoff timer (4 -> 8 -> 16 -> 16 -> 16 ms), NEVER immediate WakeNextFrame (ZERO busy-loop!).
    const std::array<int, 5> expectedBackoffs = {4, 8, 16, 16, 16};
    bool allBackpressureClean = true;
    for (size_t i = 0; i < expectedBackoffs.size(); ++i) {
        const auto st = h.lifecycle.acquireWriteSlot(&slot, &retry);
        if (st != RingAcquireStatus::Busy || slot != -1 || !retry) {
            allBackpressureClean = false;
            break;
        }
        // Active displayed slot remains Slot 2 untouched!
        if (h.lifecycle.activePresentedSlot() != 2) {
            allBackpressureClean = false;
            break;
        }
        const auto fe = h.lifecycle.onFrameEnded();
        if (!fe.ok || fe.retryAction != RetryScheduleAction::BackoffTimer
            || fe.backoffDelayMs != expectedBackoffs[i]) {
            allBackpressureClean = false;
            break;
        }
    }
    expect(allBackpressureClean,
           "Slow GPU returns Busy with zero overwrite and bounded BackoffTimer (4->8->16 ms), zero busy-loop");
    const auto tBusy = h.lifecycle.telemetry();
    expect(tBusy.busyBackpressureCount == 5 && tBusy.fenceTimeoutCount == 5 && tBusy.retiredFrameSeq == 0,
           "Busy backpressure and unsignaled read fence timeouts accurately recorded");

    // Now one more Busy attempt, then GPU finishes Frame 1 (fence 0 signals) before afterFrameEnd():
    expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Busy,
           "Still Busy before fence 0 signals");
    h.signalFrameFence(0);
    const auto feWake = h.lifecycle.onFrameEnded();
    expect(feWake.ok && feWake.retiredFrameSeq == 1
               && feWake.retryAction == RetryScheduleAction::WakeNextFrame,
           "Signaling GPU read fence triggers single WakeNextFrame on afterFrameEnd()");
    expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 0,
           "Next frame cleanly acquires retired slot 0 after GPU catches up");
}

void testProducerFenceTimeoutHandling() {
    FakeGpuHarness h;
    int slot = -1;
    bool retry = false;

    // Fill all 3 slots, then advance 2 idle frames so BOTH Slot 0 and Slot 1 are read-retired,
    // while Slot 2 remains active.
    for (int f = 0; f < 3; ++f) {
        h.lifecycle.acquireWriteSlot(&slot, &retry);
        h.lifecycle.commitWriteSlot(slot);
        h.lifecycle.markSlotPresented(slot);
        h.signalAllInFlightFrameFences();
        h.lifecycle.onFrameEnded();
    }
    h.signalAllInFlightFrameFences();
    h.lifecycle.onFrameEnded();
    h.signalAllInFlightFrameFences();
    h.lifecycle.onFrameEnded();

    expect(h.lifecycle.isSlotReadRetired(0) && h.lifecycle.isSlotReadRetired(1),
           "Both slot 0 and slot 1 are read-retired while slot 2 is active");

    // Inject VK_TIMEOUT / GL_TIMEOUT_EXPIRED on Slot 0's producer fence ONLY!
    h.slotProducerStatus[0] = RingFenceStatus::Busy;
    h.slotProducerStatus[1] = RingFenceStatus::Signaled;
    expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 1,
           "Producer timeout on slot 0 does NOT overwrite slot 0; advances to retired slot 1");
    expect(h.lifecycle.telemetry().fenceTimeoutCount == 1
               && h.lifecycle.telemetry().busyBackpressureCount == 0,
           "Single candidate producer timeout increments fenceTimeoutCount without false busy backpressure");
    h.lifecycle.commitWriteSlot(1);
    h.lifecycle.markSlotPresented(1);
    h.signalAllInFlightFrameFences();
    h.lifecycle.onFrameEnded();

    // Advance so Slot 2 also read-retires, then set BOTH Slot 0 and Slot 2 producer fences Busy!
    h.signalAllInFlightFrameFences();
    h.lifecycle.onFrameEnded();
    h.signalAllInFlightFrameFences();
    h.lifecycle.onFrameEnded();
    h.slotProducerStatus[0] = RingFenceStatus::Busy;
    h.slotProducerStatus[2] = RingFenceStatus::Busy;

    const auto prevTimeouts = h.lifecycle.telemetry().fenceTimeoutCount;
    expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Busy && slot == -1,
           "All retired slots timing out on producer fence returns Busy with ZERO overwrite");
    expect(h.lifecycle.telemetry().fenceTimeoutCount >= prevTimeouts + 2
               && h.lifecycle.telemetry().busyBackpressureCount == 1,
           "All-busy producer timeouts increment fenceTimeoutCount and busyBackpressureCount");
    const auto fe = h.lifecycle.onFrameEnded();
    expect(fe.ok && fe.retryAction == RetryScheduleAction::BackoffTimer && fe.backoffDelayMs == 4,
           "Persistent producer timeout uses BackoffTimer, never immediate busy-loop");
}

void testFencePoolSaturationAntiDeadlock() {
    FakeGpuHarness h;
    int slot = -1;
    bool retry = false;

    // Present Slot 0, then saturate ALL 6 frame read fences + 2 extra overflow frames (Frames 1..8)
    // without signaling ANY fence yet!
    expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 0,
           "Acquire slot 0 for fence saturation test");
    h.lifecycle.commitWriteSlot(0);
    h.lifecycle.markSlotPresented(0);
    for (int f = 1; f <= 8; ++f) {
        const auto fe = h.lifecycle.onFrameEnded();
        expect(fe.ok && fe.endedFrameSeq == static_cast<uint64_t>(f),
               "Frame ends safely even when all 6 read fences are saturated (no VkFence double-submit)");
    }
    expect(h.submitCount == VulkanRingLifecycle::kFrameReadFenceCount,
           "Exactly kFrameReadFenceCount fences submitted while all remain in flight");
    expect(h.lifecycle.telemetry().retiredFrameSeq == 0,
           "retiredFrameSeq remains 0 while GPU has not signaled any fence");

    // Now GPU finishes the first 6 fences -> catch-up fence for Frame 8 must auto-submit!
    h.signalAllInFlightFrameFences();
    expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 1,
           "Polling freed fences submits catch-up fence for overflow seq 8 and acquires free slot 1");
    expect(h.submitCount == VulkanRingLifecycle::kFrameReadFenceCount + 1,
           "Catch-up fence automatically submitted for untracked overflow frame seq 8");
    expect(h.lifecycle.telemetry().retiredFrameSeq == 6,
           "retiredFrameSeq reaches 6 after first 6 fences complete");

    // Now catch-up fence completes -> retiredFrameSeq advances all the way to 8!
    h.signalAllInFlightFrameFences();
    h.lifecycle.commitWriteSlot(1);
    h.lifecycle.markSlotPresented(1);
    h.lifecycle.onFrameEnded();
    expect(h.lifecycle.telemetry().retiredFrameSeq >= 8,
           "Catch-up fence retires overflow frame seq 8 with zero deadlock/livelock");
}

void testAbortWriteSlot() {
    FakeGpuHarness h;
    int slot = -1;
    bool retry = false;
    expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 0,
           "Acquire slot 0 before simulated render failure");
    h.lifecycle.abortWriteSlot(0);
    expect(h.lifecycle.latestCommittedSlot() == -1,
           "abortWriteSlot() does not publish failed slot as latestCommittedSlot");
    // Acquire 3 times in a row -> all 3 slots (including aborted slot 0) must be acquirable!
    std::set<int> acquired;
    for (int i = 0; i < 3; ++i) {
        if (h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired) {
            acquired.insert(slot);
        }
    }
    expect(acquired.size() == 3 && acquired.count(0) == 1,
           "Aborted slot 0 is cleanly released and never permanently leaked");
}

void testDeviceLossDeterminismAndIdempotence() {
    // 7a: VK_ERROR_DEVICE_LOST during pollFrameReadFence inside acquireWriteSlot()
    {
        FakeGpuHarness h;
        int slot = -1;
        bool retry = false;
        h.lifecycle.acquireWriteSlot(&slot, &retry);
        h.lifecycle.commitWriteSlot(slot);
        h.lifecycle.markSlotPresented(slot);
        h.lifecycle.onFrameEnded();

        h.frameFenceStatus[0] = RingFenceStatus::DeviceLost;
        expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::DeviceLost
                   && slot == -1,
               "VK_ERROR_DEVICE_LOST on frame read fence immediately returns DeviceLost");
        expect(h.deviceLostCallbackCount == 1,
               "onDeviceLost teardown callback invoked exactly once");
        const auto t = h.lifecycle.telemetry();
        expect(t.deviceLost && t.deviceLostCount == 1 && t.ringSlotCount == 0
                   && !t.fallbackReason.isEmpty(),
               "DeviceLost telemetry sets deviceLost=true, count=1, ringSlotCount=0, non-empty reason");

        // Idempotence: repeated calls must NOT double-teardown or double-count!
        expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::DeviceLost,
               "Subsequent acquireWriteSlot() stays cleanly in DeviceLost state");
        const auto fe = h.lifecycle.onFrameEnded();
        expect(!fe.ok && fe.retryAction == RetryScheduleAction::FallbackRequired,
               "Subsequent onFrameEnded() returns FallbackRequired");
        h.lifecycle.latchDeviceLost(QStringLiteral("duplicate notification"));
        expect(h.deviceLostCallbackCount == 1 && h.lifecycle.telemetry().deviceLostCount == 1,
               "DeviceLost latching is strictly idempotent (zero double-free / double-count)");
    }

    // 7b: VK_ERROR_DEVICE_LOST during submitFrameReadFence inside onFrameEnded()
    {
        FakeGpuHarness h;
        int slot = -1;
        bool retry = false;
        h.lifecycle.acquireWriteSlot(&slot, &retry);
        h.lifecycle.commitWriteSlot(slot);
        h.lifecycle.markSlotPresented(slot);
        h.nextSubmitStatus = RingSubmitStatus::DeviceLost;
        const auto fe = h.lifecycle.onFrameEnded();
        expect(!fe.ok && fe.retryAction == RetryScheduleAction::FallbackRequired,
               "VK_ERROR_DEVICE_LOST on frame fence submit returns FallbackRequired");
        expect(h.deviceLostCallbackCount == 1 && h.lifecycle.isDeviceLost(),
               "Submit-path device loss triggers deterministic single teardown");
    }

    // 7c: GL_WAIT_FAILED / EGL_CONTEXT_LOST during pollSlotProducerFence inside acquireWriteSlot()
    {
        FakeGpuHarness h;
        int slot = -1;
        bool retry = false;
        h.slotProducerStatus[0] = RingFenceStatus::DeviceLost;
        expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::DeviceLost,
               "Producer fence DeviceLost (GL_WAIT_FAILED / EGL_CONTEXT_LOST) returns DeviceLost");
        expect(h.deviceLostCallbackCount == 1 && h.lifecycle.telemetry().deviceLostCount == 1,
               "Producer-path device loss triggers deterministic single teardown");
    }
}

void testViewportStatsAndBackoffCoalescing() {
    SurfaceHostStats stats;
    expect(stats.zeroGlFinishStall == true && stats.ringSlotCount == 0
               && stats.busyBackpressureCount == 0 && stats.fenceTimeoutCount == 0
               && stats.deviceLostCount == 0 && stats.retiredFrameSeq == 0
               && stats.fallbackReason.isEmpty() && stats.interopFallbackReason.isEmpty(),
           "SurfaceHostStats default-initializes all honest ring telemetry fields");

    VideoViewportItem viewport;
    auto bridge = viewport.bridge();
    expect(bool(bridge), "VideoViewportItem exposes render bridge");

    // Trigger bounded backoff retry multiple times -> must coalesce to ONE timer and suppress
    // immediate onMpvUpdateRequested() wakeups while backpressureActive is true!
    int frameReadyEmissions = 0;
    QObject::connect(&viewport, &VideoViewportItem::frameReady, &viewport,
                     [&frameReadyEmissions]() { ++frameReadyEmissions; });

    viewport.scheduleBackoffRetry(8);
    viewport.scheduleBackoffRetry(8);
    viewport.scheduleBackoffRetry(16);
    expect(bridge->backoffWakeQueued.load(std::memory_order_acquire)
               && bridge->backpressureActive.load(std::memory_order_acquire),
           "scheduleBackoffRetry() arms coalesced backoff timer and sets backpressureActive");

    // Flood 20 mpv wakeups while backpressureActive -> MUST NOT fire frameReady immediately!
    for (int i = 0; i < 20; ++i) {
        viewport.onMpvUpdateRequested();
    }
    expect(frameReadyEmissions == 0 && bridge->pendingMpvWakeWhileBusy.load(std::memory_order_acquire),
           "Backpressure coalesces mpv wakeups without GUI busy-loop");

    // Wait for the single 8ms backoff timer to fire cleanly!
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 200 && bridge->backoffWakeQueued.load(std::memory_order_acquire)) {
        QCoreApplication::processEvents();
        QThread::msleep(2);
    }
    expect(!bridge->backoffWakeQueued.load(std::memory_order_acquire)
               && !bridge->backpressureActive.load(std::memory_order_acquire)
               && frameReadyEmissions == 1,
           "Backoff timer fires exactly once, clears backpressureActive, and delivers coalesced wakeup");
}

bool deviceHasExtension(VkPhysicalDevice physDev, const char *extName) {
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(physDev, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> exts(count);
    if (count > 0) {
        vkEnumerateDeviceExtensionProperties(physDev, nullptr, &count, exts.data());
    }
    for (const auto &e : exts) {
        if (std::strcmp(e.extensionName, extName) == 0) return true;
    }
    return false;
}

void testRealGpuRingLifecycleAndFdStability() {
    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "luma_vulkan_ring_tests";
    appInfo.apiVersion = VK_API_VERSION_1_2;

    VkInstanceCreateInfo instInfo{};
    instInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instInfo.pApplicationInfo = &appInfo;

    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&instInfo, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        std::cout << "[INFO] Vulkan instance unavailable; skipping real-GPU hardware ring check" << std::endl;
        return;
    }

    uint32_t devCount = 0;
    vkEnumeratePhysicalDevices(instance, &devCount, nullptr);
    std::vector<VkPhysicalDevice> physDevs(devCount);
    if (devCount > 0) {
        vkEnumeratePhysicalDevices(instance, &devCount, physDevs.data());
    }

    int testedHardwareGpus = 0;
    for (VkPhysicalDevice physDev : physDevs) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(physDev, &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
            continue;
        }
        if (!deviceHasExtension(physDev, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)
            || !deviceHasExtension(physDev, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)
            || !deviceHasExtension(physDev, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME)) {
            continue;
        }

        uint32_t qfCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physDev, &qfCount, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qfCount);
        vkGetPhysicalDeviceQueueFamilyProperties(physDev, &qfCount, qfs.data());
        uint32_t gfxFamily = UINT32_MAX;
        for (uint32_t q = 0; q < qfCount; ++q) {
            if (qfs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                gfxFamily = q;
                break;
            }
        }
        if (gfxFamily == UINT32_MAX) continue;

        std::vector<const char *> enabledExts = {
            VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
            VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
            VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
            VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
            VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
            VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
            VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
            VK_KHR_MAINTENANCE1_EXTENSION_NAME,
        };
        if (deviceHasExtension(physDev, VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME)
            && deviceHasExtension(physDev, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) {
            enabledExts.push_back(VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME);
            enabledExts.push_back(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
        }
        if (deviceHasExtension(physDev, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) {
            enabledExts.push_back(VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
        }
        // Filter to extensions actually advertised by this device
        std::vector<const char *> filteredExts;
        for (const char *ext : enabledExts) {
            if (deviceHasExtension(physDev, ext)) {
                filteredExts.push_back(ext);
            }
        }

        const float prio = 1.0f;
        VkDeviceQueueCreateInfo queueCreateInfo{};
        queueCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queueCreateInfo.queueFamilyIndex = gfxFamily;
        queueCreateInfo.queueCount = 1;
        queueCreateInfo.pQueuePriorities = &prio;

        VkDeviceCreateInfo devInfo{};
        devInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        devInfo.queueCreateInfoCount = 1;
        devInfo.pQueueCreateInfos = &queueCreateInfo;
        devInfo.enabledExtensionCount = static_cast<uint32_t>(filteredExts.size());
        devInfo.ppEnabledExtensionNames = filteredExts.data();

        VkDevice device = VK_NULL_HANDLE;
        if (vkCreateDevice(physDev, &devInfo, nullptr, &device) != VK_SUCCESS || device == VK_NULL_HANDLE) {
            continue;
        }

        // Warmup init + shutdown so one-time driver-global EGL/DRM FDs settle before measuring leaks.
        {
            VulkanRingInterop warmup;
            QString warmErr;
            if (!warmup.initialize(instance, physDev, device, gfxFamily, 0, QSize(256, 144), {}, &warmErr)) {
                std::cout << "[INFO] GPU '" << props.deviceName
                          << "' skipped hardware ring test: " << warmErr.toStdString() << std::endl;
                vkDestroyDevice(device, nullptr);
                continue;
            }
            warmup.shutdown();
        }

        ++testedHardwareGpus;
        const int fdBaseline = countOpenProcessFds();

        VulkanRingInterop ring;
        ring.setMaxFramesInFlight(2);
        QString err;
        expect(ring.initialize(instance, physDev, device, gfxFamily, 0, QSize(320, 180), {}, &err),
               "Real GPU VulkanRingInterop::initialize() succeeds");
        expect(ring.isValid() && ring.telemetry().ringSlotCount == 3 && ring.openFdCount() == 3,
               "Real GPU ring is valid with 3 slots and 3 open DMA-BUF FDs");

        // Exercise 24 real GL->Vulkan frames with real post-render VkFence retirement!
        std::set<int> usedSlots;
        int renderedFrames = 0;
        for (int frame = 0; frame < 24; ++frame) {
            expect(ring.makeCurrent(), "Real GPU makeCurrent() succeeds");
            auto acq = ring.acquireWriteSlot();
            if (acq.status == VulkanRingInterop::AcquireStatus::Busy) {
                ring.doneCurrent();
                // Wait briefly for real GPU queue to retire prior frames, never overwriting!
                vkDeviceWaitIdle(device);
                ring.onFrameEnded();
                expect(ring.makeCurrent(), "Real GPU makeCurrent() after GPU drain");
                acq = ring.acquireWriteSlot();
            }
            expect(acq.status == VulkanRingInterop::AcquireStatus::Acquired
                       && acq.slot.index >= 0 && acq.slot.glFramebuffer != 0
                       && acq.slot.vkImage != VK_NULL_HANDLE,
                   "Real GPU acquires retired write slot with valid GL FBO and VkImage");
            if (acq.status == VulkanRingInterop::AcquireStatus::Acquired) {
                usedSlots.insert(acq.slot.index);
                glBindFramebuffer(GL_FRAMEBUFFER, acq.slot.glFramebuffer);
                glViewport(0, 0, ring.size().width(), ring.size().height());
                glClearColor(0.25f, 0.5f, 0.75f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                expect(ring.commitWriteSlot(acq.slot.index),
                       "Real GPU commitWriteSlot() succeeds with zero glFinish()");
                ring.doneCurrent();
                expect(ring.submitGpuWaitForSlot(acq.slot.index),
                       "Real GPU submitGpuWaitForSlot() succeeds");
                ring.markSlotPresented(acq.slot.index);
                ++renderedFrames;
            } else {
                ring.doneCurrent();
            }
            const auto fe = ring.onFrameEnded();
            expect(fe.ok, "Real GPU onFrameEnded() submits post-render VkFence cleanly");
            // Yield slightly so real GPU retires fences naturally on later frames.
            if (frame % 3 == 2) {
                vkDeviceWaitIdle(device);
            }
        }
        // Final drain + poll
        vkDeviceWaitIdle(device);
        ring.onFrameEnded();

        const auto runStats = ring.telemetry();
        expect(renderedFrames == 24 && usedSlots.size() == 3
                   && runStats.retiredFrameSeq > 0 && runStats.deviceLostCount == 0,
               "Real GPU rotated all 3 slots across 24 frames with real retiredFrameSeq > 0");

        // 10x resize cycles: strict FD stability!
        const int fdAfterInit = countOpenProcessFds();
        const std::array<QSize, 10> resizeSizes = {
            QSize(256, 144), QSize(640, 360), QSize(1280, 720), QSize(192, 128), QSize(800, 600),
            QSize(1920, 1080), QSize(320, 240), QSize(512, 512), QSize(128, 128), QSize(320, 180),
        };
        bool allResizesOk = true;
        for (const QSize &sz : resizeSizes) {
            QString rerr;
            if (!ring.resize(sz, &rerr) || !ring.isValid() || ring.openFdCount() != 3) {
                allResizesOk = false;
                break;
            }
        }
        const int fdAfterResizes = countOpenProcessFds();
        expect(allResizesOk && fdAfterResizes == fdAfterInit,
               "Real GPU 10x resize cycles succeed with 0 leaked FDs");

        // 5x rapid shutdown/recreate cycles: strict FD stability!
        bool allRecreatesOk = true;
        for (int cycle = 0; cycle < 5; ++cycle) {
            ring.shutdown();
            if (ring.openFdCount() != 0 || countOpenProcessFds() != fdBaseline) {
                allRecreatesOk = false;
                break;
            }
            QString ierr;
            if (!ring.initialize(instance, physDev, device, gfxFamily, 0, QSize(256, 144), {}, &ierr)
                || !ring.isValid() || ring.openFdCount() != 3) {
                allRecreatesOk = false;
                break;
            }
        }
        expect(allRecreatesOk,
               "Real GPU 5x rapid shutdown/initialize recreate cycles have 0 leaked FDs");

        // Live device-loss deterministic teardown!
        ring.notifyDeviceLost(QStringLiteral("simulated VK_ERROR_DEVICE_LOST on live GPU"));
        const int fdAfterDeviceLost = countOpenProcessFds();
        const auto lostStats = ring.telemetry();
        expect(ring.isDeviceLost() && !ring.isValid() && ring.openFdCount() == 0
                   && lostStats.deviceLostCount == 1 && lostStats.ringSlotCount == 0
                   && ring.acquireWriteSlot().status == VulkanRingInterop::AcquireStatus::DeviceLost
                   && fdAfterDeviceLost <= fdBaseline,
               "Real GPU device-loss deterministically releases all FDs/VRAM and latches fallback");

        std::cout << "[GPU-PASS] " << props.deviceName
                  << " | format=" << ring.surfaceFormatName().toStdString()
                  << " | sync=" << interopSyncModeToString(ring.syncMode()).toStdString()
                  << " | slots=3 | retiredFrameSeq=" << runStats.retiredFrameSeq
                  << " | fdBaseline=" << fdBaseline
                  << " | fdAfter10Resizes=" << fdAfterResizes
                  << " | fdAfterDeviceLost=" << fdAfterDeviceLost << std::endl;

        ring.shutdown();
        vkDestroyDevice(device, nullptr);
    }

    if (testedHardwareGpus == 0) {
        std::cout << "[INFO] No hardware Vulkan+EGL DMA-BUF GPU available in this environment; "
                     "deterministic lifecycle/timeout/device-loss suite verified."
                  << std::endl;
    }

    vkDestroyInstance(instance, nullptr);
}

void testVramBudgetRingAllocationPolicy() {
    constexpr uint64_t kMiB = 1024ull * 1024ull;
    const QSize qhd(2560, 1600);

    // 1. Memory estimator scales monotonically with slot count and format bit-depth
    const uint64_t bytes3x16f = estimateRingMemoryBytes(qhd, 3, RingSurfaceFormat::RGBA16F);
    const uint64_t bytes2x8 = estimateRingMemoryBytes(qhd, 2, RingSurfaceFormat::RGBA8);
    const uint64_t bytes1x8 = estimateRingMemoryBytes(qhd, 1, RingSurfaceFormat::RGBA8);
    expect(bytes3x16f > bytes2x8 && bytes2x8 > bytes1x8 && bytes1x8 > 0,
           "estimateRingMemoryBytes scales monotonically from 3xRGBA16F -> 2xRGBA8 -> 1xRGBA8");

    // 2. Unknown VRAM budget keeps default 3-slot RGBA16F
    {
        VramHeadroomSnapshot unknown;
        unknown.valid = false;
        const auto plan = planVulkanRingAllocation(qhd, unknown);
        expect(plan.action == RingAllocationAction::Allocate && !plan.degraded && plan.slotCount == 3
                   && plan.preferredFormat == RingSurfaceFormat::RGBA16F,
               "Unknown VRAM headroom preserves default 3-slot RGBA16F plan");
    }

    // 3. Plenty of VRAM (4096 MiB) keeps 3-slot RGBA16F without degradation
    {
        VramHeadroomSnapshot high;
        high.valid = true;
        high.fromMemoryBudgetExt = true;
        high.budgetBytes = 8192ull * kMiB;
        high.usageBytes = 4096ull * kMiB;
        high.availableBytes = 4096ull * kMiB;
        const auto plan = planVulkanRingAllocation(qhd, high);
        expect(plan.action == RingAllocationAction::Allocate && !plan.degraded && plan.slotCount == 3
                   && plan.preferredFormat == RingSurfaceFormat::RGBA16F
                   && !plan.lowVramWarning,
               "High VRAM (4096 MiB) selects full 3-slot RGBA16F without warning");
    }

    // 4. Issue #34 scenario: ~1200 MiB available during 2560x1600 fullscreen resize
    //    degrades gracefully to 2-slot RGBA8 instead of attempting 3x RGBA16F and hitting NV_ERR_NO_MEMORY
    {
        VramHeadroomSnapshot moderate;
        moderate.valid = true;
        moderate.fromMemoryBudgetExt = true;
        moderate.budgetBytes = 8192ull * kMiB;
        moderate.usageBytes = 6992ull * kMiB;
        moderate.availableBytes = 1200ull * kMiB;
        const auto plan = planVulkanRingAllocation(qhd, moderate);
        expect(plan.action == RingAllocationAction::Allocate && plan.degraded && plan.slotCount == 2
                   && plan.preferredFormat == RingSurfaceFormat::RGBA8
                   && plan.lowVramWarning && !plan.reason.isEmpty(),
               "Moderate/low VRAM (1200 MiB @ 2560x1600) degrades to 2-slot RGBA8 with warning");
    }

    // 5. Tight VRAM (400 MiB) degrades further to 1-slot RGBA8
    {
        VramHeadroomSnapshot tight;
        tight.valid = true;
        tight.fromMemoryBudgetExt = true;
        tight.budgetBytes = 8192ull * kMiB;
        tight.usageBytes = 7792ull * kMiB;
        tight.availableBytes = 400ull * kMiB;
        const auto plan = planVulkanRingAllocation(qhd, tight);
        expect(plan.action == RingAllocationAction::Allocate && plan.degraded && plan.slotCount == 1
                   && plan.preferredFormat == RingSurfaceFormat::RGBA8
                   && plan.lowVramWarning && !plan.reason.isEmpty(),
               "Tight VRAM (400 MiB @ 2560x1600) degrades to 1-slot RGBA8 with warning");
    }

    // 6. Critical VRAM (100 MiB) triggers clean software fallback to protect swapchain resize
    {
        VramHeadroomSnapshot critical;
        critical.valid = true;
        critical.fromMemoryBudgetExt = true;
        critical.budgetBytes = 8192ull * kMiB;
        critical.usageBytes = 8092ull * kMiB;
        critical.availableBytes = 100ull * kMiB;
        const auto plan = planVulkanRingAllocation(qhd, critical);
        expect(plan.action == RingAllocationAction::FallbackToSoftware && plan.degraded
                   && plan.lowVramWarning && !plan.reason.isEmpty(),
               "Critical VRAM (100 MiB) selects clean software fallback with warning");
    }
}

void testDegradedRingSlotLifecycle() {
    // 1. 2-slot degraded ring (low-VRAM resize mode)
    {
        FakeGpuHarness h;
        h.lifecycle.resetForInitialize(2);
        expect(h.lifecycle.activeSlotCount() == 2 && h.lifecycle.telemetry().ringSlotCount == 2,
               "2-slot degraded lifecycle reports activeSlotCount=2");

        int slot = -1;
        bool retry = false;
        expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 0,
               "2-slot ring frame 1 acquires slot 0");
        expect(h.lifecycle.commitWriteSlot(0), "2-slot ring commits slot 0");
        h.lifecycle.markSlotPresented(0);
        h.signalAllInFlightFrameFences();
        expect(h.lifecycle.onFrameEnded().ok, "2-slot ring frame 1 ends cleanly");

        expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 1,
               "2-slot ring frame 2 acquires slot 1 (protects active slot 0)");
        expect(h.lifecycle.commitWriteSlot(1), "2-slot ring commits slot 1");
        h.lifecycle.markSlotPresented(1);
        h.signalAllInFlightFrameFences();
        expect(h.lifecycle.onFrameEnded().ok, "2-slot ring frame 2 ends cleanly");

        // Frame 3: endedFrameSeq=2, slot 0 needs 1+2=3 -> must return Busy rather than overwriting slot 0 or slot 1!
        expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Busy && slot == -1 && retry,
               "2-slot ring returns Busy before slot 0 retires (zero overwrite)");
        h.signalAllInFlightFrameFences();
        const auto fe3 = h.lifecycle.onFrameEnded();
        expect(fe3.ok && fe3.retryAction == RetryScheduleAction::WakeNextFrame,
               "2-slot ring wakes cleanly once slot 0 retires");
        expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 0,
               "2-slot ring acquires retired slot 0 (never touches slot 2)");
    }

    // 2. 1-slot degraded ring (tight-VRAM resize mode)
    {
        FakeGpuHarness h;
        h.lifecycle.resetSlotsForResize(1);
        expect(h.lifecycle.activeSlotCount() == 1 && h.lifecycle.telemetry().ringSlotCount == 1,
               "1-slot degraded lifecycle reports activeSlotCount=1");

        int slot = -1;
        bool retry = false;
        expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 0,
               "1-slot ring frame 1 acquires slot 0");
        expect(h.lifecycle.commitWriteSlot(0), "1-slot ring commits slot 0");
        h.lifecycle.markSlotPresented(0);
        // Frame 1 ends while GPU fence is still Busy
        expect(h.lifecycle.onFrameEnded().ok, "1-slot ring frame 1 ends cleanly");
        expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Busy && slot == -1 && retry,
               "1-slot ring refuses overwrite while GPU read fence is still Busy");

        // Once GPU signals the in-flight read fence for Frame 1, slot 0 is fully retired and
        // can be cleanly re-acquired with zero deadlock!
        h.signalAllInFlightFrameFences();
        expect(h.lifecycle.acquireWriteSlot(&slot, &retry) == RingAcquireStatus::Acquired && slot == 0,
               "1-slot ring re-acquires slot 0 after GPU signals read fence");
        expect(h.lifecycle.commitWriteSlot(0), "1-slot ring commits slot 0 on frame 2");
        h.lifecycle.markSlotPresented(0);
        const auto fe2 = h.lifecycle.onFrameEnded();
        expect(fe2.ok, "1-slot ring frame 2 ends cleanly without deadlock");
    }
}

} // namespace

int main(int argc, char **argv) {
    // Allow running headless/offscreen in CI while still allowing VideoViewportItem tests.
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QGuiApplication app(argc, argv);

    testThreeSlotRetirementOrdering();
    testMaxFramesInFlightThreeBackpressure();
    testSlowGpuBusyBackpressureAndZeroBusyLoop();
    testProducerFenceTimeoutHandling();
    testFencePoolSaturationAntiDeadlock();
    testAbortWriteSlot();
    testDeviceLossDeterminismAndIdempotence();
    testViewportStatsAndBackoffCoalescing();
    testVramBudgetRingAllocationPolicy();
    testDegradedRingSlotLifecycle();
    testRealGpuRingLifecycleAndFdStability();

    std::cout << "vulkan_ring_tests: " << g_passed << " passed, " << g_failed << " failed"
              << std::endl;
    return g_failed == 0 ? 0 : 1;
}
