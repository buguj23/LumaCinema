#include "video/FramePacer.hpp"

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
    std::cout << "{\"iterations\":" << iterations << ",\"heapAllocations\":" << allocationCount
              << ",\"elapsedUs\":" << elapsedUs << ",\"checksum\":" << checksum << "}\n";
    return checksum > 0.0 && allocationCount == 0 ? 0 : 1;
}
