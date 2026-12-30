#include "video/native/NativePlaybackBuffers.hpp"

#include <QCoreApplication>
#include <array>
#include <atomic>
#include <iostream>
#include <thread>
#include <vector>

namespace {
int checks = 0;
int failures = 0;
void expect(bool condition, const char *message) {
    ++checks;
    if (!condition) { ++failures; std::cerr << "FAIL: " << message << '\n'; }
}
void frameBudget() {
    luma::NativeFrameBudget budget(1024, 3);
    expect(!budget.reserve(1025), "Oversized decoder reservation is rejected before allocation");
    auto first = budget.reserve(512);
    auto retained = first;
    expect(first && budget.snapshot().bytes == 512 && budget.snapshot().frames == 1, "Decoder-pending frame is charged");
    expect(!first->shrinkTo(513), "A frame cannot silently exceed its pre-decode reservation");
    expect(first->shrinkTo(128) && budget.snapshot().bytes == 128, "Actual decoded size releases reservation slack");
    first.reset();
    expect(budget.snapshot().bytes == 128 && budget.snapshot().frames == 1, "Consumer/render-held frame remains charged after dequeue");
    auto second = budget.reserve(256);
    auto third = budget.reserve(256);
    expect(second && third && !budget.reserve(1), "Frame count includes consumer and render-held frames");
    expect(budget.snapshot().peakBytes <= 1024 && budget.snapshot().peakFrames == 3, "Memory and frame peaks are bounded");
    retained.reset();
    expect(budget.canReserve(512), "Final consumer release restores capacity");
    auto fourth = budget.reserve(512);
    expect(fourth && !budget.canReserve(1), "Concurrent queued/pending ownership never exceeds the budget");
    second.reset();
    third.reset();
    fourth.reset();
    expect(budget.snapshot().bytes == 0 && budget.snapshot().frames == 0, "All output/pending frame charges retire");
    std::atomic<int> errors{0};
    std::array<std::thread, 2> producers;
    for (auto &producer : producers) producer = std::thread([&] {
        for (int cycle = 0; cycle < 2000; ++cycle) {
            auto lease = budget.reserve(512);
            if (lease && !lease->shrinkTo(256)) errors.fetch_add(1);
            const auto snapshot = budget.snapshot();
            if (snapshot.bytes > snapshot.byteLimit || snapshot.frames > snapshot.frameLimit) errors.fetch_add(1);
        }
    });
    for (auto &producer : producers) producer.join();
    expect(errors.load() == 0 && budget.snapshot().bytes == 0 && budget.snapshot().frames == 0, "Concurrent lease release has exact bounded accounting");
}
void frameBudgetNotifications() {
    luma::NativeFrameBudget budget(512, 3);
    std::atomic<int> callbacks{0};
    std::atomic<bool> capacity{false};
    budget.setReleaseCallback([&] {
        capacity.store(budget.canReserve(256), std::memory_order_release);
        callbacks.fetch_add(1);
    });
    auto lease = budget.reserve(256);
    expect(lease->shrinkTo(128) && callbacks.load() == 1 && capacity.load(), "Reservation slack notification can safely reenter budget queries");
    lease.reset();
    expect(callbacks.load() == 2 && capacity.load() && budget.snapshot().bytes == 0, "Final consumer release notifies after exact retirement outside the mutex");
    budget.setReleaseCallback({});
    std::shared_ptr<luma::NativeFrameBudget::Lease> survivor;
    {
        luma::NativeFrameBudget temporary(512, 3);
        temporary.setReleaseCallback([&] { callbacks.fetch_add(1); });
        survivor = temporary.reserve(256);
    }
    expect(survivor->shrinkTo(128) && callbacks.load() == 3, "A consumer lease and its notifier survive the budget owner's destruction");
    survivor.reset();
    expect(callbacks.load() == 4, "Surviving consumer releases its shared accounting state exactly once");
}
void pcmRing() {
    auto ring = std::make_unique<luma::NativePcmRing>();
    std::vector<int16_t> input(luma::NativePcmRing::capacityFrames * 2);
    for (size_t sample = 0; sample < input.size(); ++sample) input[sample] = static_cast<int16_t>(sample % 30000);
    expect(ring->push(input.data(), luma::NativePcmRing::capacityFrames) == luma::NativePcmRing::capacityFrames, "Fixed PCM capacity fills exactly");
    expect(ring->push(input.data(), 1) == 0 && ring->freeFrames() == 0, "A slow PCM consumer cannot be overwritten");
    std::vector<int16_t> output(input.size());
    expect(ring->pull(output.data(), 12345) == 12345, "PCM consumer advances actual frames");
    expect(ring->push(input.data(), 12345) == 12345, "PCM producer wraps only into retired capacity");
    expect(ring->pull(output.data(), luma::NativePcmRing::capacityFrames) == luma::NativePcmRing::capacityFrames, "Wrapped PCM can be consumed completely");
    for (size_t sample = 0; sample < input.size(); sample += 97) {
        const size_t offset = sample + 12345 * 2;
        const auto expected = offset < input.size() ? input[offset] : input[offset - input.size()];
        expect(output[sample] == expected, "SPSC wrap preserves every checked PCM sample");
    }
    expect(ring->availableFrames() == 0 && ring->freeFrames() == luma::NativePcmRing::capacityFrames, "PCM is fully retired");
    ring = std::make_unique<luma::NativePcmRing>();
    constexpr uint64_t totalFrames = 250000;
    std::atomic<int> errors{0};
    std::atomic<bool> observing{true};
    std::thread observer([&] {
        while (observing.load(std::memory_order_acquire)) {
            if (ring->availableFrames() > luma::NativePcmRing::capacityFrames
                || ring->freeFrames() > luma::NativePcmRing::capacityFrames) errors.fetch_add(1);
        }
    });
    std::thread producer([&] {
        std::array<int16_t, 512> samples{};
        uint64_t written = 0;
        while (written < totalFrames) {
            const auto frames = std::min<uint64_t>(256, totalFrames - written);
            for (uint64_t frame = 0; frame < frames; ++frame)
                samples[static_cast<size_t>(frame * 2)] = samples[static_cast<size_t>(frame * 2 + 1)] = static_cast<int16_t>((written + frame) % 30000);
            const size_t count = ring->push(samples.data(), static_cast<size_t>(frames));
            written += count;
            if (count == 0) std::this_thread::yield();
        }
    });
    std::array<int16_t, 1024> samples{};
    uint64_t consumed = 0;
    while (consumed < totalFrames) {
        const size_t count = ring->pull(samples.data(), 512);
        for (size_t frame = 0; frame < count; ++frame)
            if (samples[frame * 2] != static_cast<int16_t>((consumed + frame) % 30000) || samples[frame * 2] != samples[frame * 2 + 1])
                errors.fetch_add(1);
        consumed += count;
        if (count == 0) std::this_thread::yield();
    }
    producer.join();
    observing.store(false, std::memory_order_release);
    observer.join();
    expect(errors.load() == 0 && ring->writtenFrames() == totalFrames && ring->consumedFrames() == totalFrames, "Real concurrent PCM producer/consumer preserves 250000 stereo frames");
    expect(ring->pull(samples.data(), 1) == 0 && ring->push(nullptr, 1) == 0, "Empty/invalid PCM operations are harmless");
}
}
int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    frameBudget();
    frameBudgetNotifications();
    pcmRing();
    std::cout << checks - failures << '/' << checks << " native buffer checks passed\n";
    return failures == 0 ? 0 : 1;
}
