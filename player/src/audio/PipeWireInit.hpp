#pragma once

#include <pipewire/pipewire.h>

#include <atomic>
#include <mutex>

namespace luma {

inline std::atomic<int> &pipeWireInitCallCountStorage() {
    static std::atomic<int> count{0};
    return count;
}

// Process-wide thread-safe lazy PipeWire initialization shared across
// PipeWireController, AudioMeterTap, AudioCapabilityProbe, and CamillaPipeWireRoute.
inline void ensurePipeWireInitialized() {
    static std::once_flag pwInitOnce;
    std::call_once(pwInitOnce, []() {
        pw_init(nullptr, nullptr);
        pipeWireInitCallCountStorage().fetch_add(1, std::memory_order_release);
    });
}

inline int pipeWireInitCallCountForTest() {
    return pipeWireInitCallCountStorage().load(std::memory_order_acquire);
}

} // namespace luma
