#include "video/FramePacer.hpp"
#include "video/FrameCallback.hpp"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <new>

namespace {
thread_local bool trackAllocations = false;
thread_local size_t allocationCount = 0;
}

void *operator new(std::size_t size) {
    if (trackAllocations) ++allocationCount;
    void *storage = std::malloc(size == 0 ? 1 : size);
    if (!storage) throw std::bad_alloc();
    return storage;
}

void *operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void *storage) noexcept { std::free(storage); }
void operator delete[](void *storage) noexcept { std::free(storage); }
void operator delete(void *storage, std::size_t) noexcept { std::free(storage); }
void operator delete[](void *storage, std::size_t) noexcept { std::free(storage); }

int main() {
    luma::FramePacer pacer;
    uint64_t timestamp = 1000000000;
    for (size_t index = 0; index <= luma::FramePacer::kWindow; ++index) {
        timestamp += 8333333 + (index % 7) * 10000;
        luma::PresentationFeedbackEvent event;
        event.presentedNs = timestamp;
        event.hwClock = true;
        pacer.recordPresentationFeedback(event);
    }
    constexpr size_t iterations = 10000;
    double checksum = 0.0;
    trackAllocations = true;
    const auto start = std::chrono::steady_clock::now();
    for (size_t index = 0; index < iterations; ++index) {
        const auto stats = pacer.stats();
        if (stats.sampleCount != luma::FramePacer::kWindow || stats.p99FrameMs < stats.p50FrameMs) return 1;
        checksum += stats.p50FrameMs;
    }
    const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count();
    trackAllocations = false;
    const size_t statisticsAllocations = allocationCount;
    const auto callbackCount = std::make_shared<size_t>(0);
    const std::function<void(bool)> callback = [callbackCount](bool freshFrame) {
        if (freshFrame) ++*callbackCount;
    };
    luma::FrameCallback snapshot;
    snapshot.set(callback);
    allocationCount = 0;
    trackAllocations = true;
    const auto copyStart = std::chrono::steady_clock::now();
    for (size_t index = 0; index < iterations; ++index) {
        const auto copiedCallback = callback;
        copiedCallback(true);
    }
    const auto copyElapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - copyStart).count();
    const size_t copiedCallbackAllocations = allocationCount;
    allocationCount = 0;
    const auto snapshotStart = std::chrono::steady_clock::now();
    for (size_t index = 0; index < iterations; ++index) snapshot.notify(true);
    const auto snapshotElapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - snapshotStart).count();
    trackAllocations = false;
    const size_t snapshotAllocations = allocationCount;
    snapshot.set({});
    snapshot.notify(true);
    std::cout << "{\"iterations\":" << iterations << ",\"heapAllocations\":" << statisticsAllocations
              << ",\"elapsedUs\":" << elapsedUs << ",\"checksum\":" << checksum
              << ",\"callbackCopyAllocations\":" << copiedCallbackAllocations
              << ",\"callbackSnapshotAllocations\":" << snapshotAllocations
              << ",\"callbackCopyElapsedUs\":" << copyElapsedUs
              << ",\"callbackSnapshotElapsedUs\":" << snapshotElapsedUs << "}\n";
    return checksum > 0.0 && statisticsAllocations == 0 && snapshotAllocations == 0
        && *callbackCount == 2 * iterations ? 0 : 1;
}
