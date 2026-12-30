#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>

namespace luma {

class NativeFrameBudget {
    struct State {
        std::mutex mutex;
        size_t bytes = 0;
        size_t frames = 0;
        size_t peakBytes = 0;
        size_t peakFrames = 0;
        size_t byteLimit;
        size_t frameLimit;
        std::shared_ptr<const std::function<void()>> released;
        State(size_t bytes, size_t frames) : byteLimit(bytes), frameLimit(frames) {}
    };
public:
    static constexpr size_t defaultByteLimit = 192 * 1024 * 1024;
    static constexpr size_t defaultFrameLimit = 10;
    struct Snapshot {
        size_t bytes = 0;
        size_t frames = 0;
        size_t peakBytes = 0;
        size_t peakFrames = 0;
        size_t byteLimit = 0;
        size_t frameLimit = 0;
    };
    class Lease {
    public:
        Lease(std::shared_ptr<State> state, size_t bytes) : m_state(std::move(state)), m_bytes(bytes) {}
        ~Lease() {
            std::shared_ptr<const std::function<void()>> released;
            {
                std::lock_guard lock(m_state->mutex);
                m_state->bytes -= m_bytes;
                --m_state->frames;
                released = m_state->released;
            }
            if (released) (*released)();
        }
        Lease(const Lease &) = delete;
        Lease &operator=(const Lease &) = delete;
        bool shrinkTo(size_t bytes) {
            std::shared_ptr<const std::function<void()>> released;
            {
                std::lock_guard lock(m_state->mutex);
                if (bytes > m_bytes) return false;
                m_state->bytes -= m_bytes - bytes;
                m_bytes = bytes;
                released = m_state->released;
            }
            if (released) (*released)();
            return true;
        }
    private:
        std::shared_ptr<State> m_state;
        size_t m_bytes;
    };

    explicit NativeFrameBudget(size_t bytes = defaultByteLimit, size_t frames = defaultFrameLimit)
        : m_state(std::make_shared<State>(bytes, frames)) {}
    bool canReserve(size_t bytes) const {
        std::lock_guard lock(m_state->mutex);
        return bytes <= m_state->byteLimit && m_state->frames < m_state->frameLimit
            && m_state->bytes <= m_state->byteLimit - bytes;
    }
    std::shared_ptr<Lease> reserve(size_t bytes) {
        std::lock_guard lock(m_state->mutex);
        if (bytes > m_state->byteLimit || m_state->frames >= m_state->frameLimit
            || m_state->bytes > m_state->byteLimit - bytes) return {};
        auto lease = std::make_shared<Lease>(m_state, bytes);
        m_state->bytes += bytes;
        ++m_state->frames;
        m_state->peakBytes = std::max(m_state->peakBytes, m_state->bytes);
        m_state->peakFrames = std::max(m_state->peakFrames, m_state->frames);
        return lease;
    }
    Snapshot snapshot() const {
        std::lock_guard lock(m_state->mutex);
        return {m_state->bytes, m_state->frames, m_state->peakBytes, m_state->peakFrames,
                m_state->byteLimit, m_state->frameLimit};
    }
    void setReleaseCallback(std::function<void()> callback) {
        std::lock_guard lock(m_state->mutex);
        m_state->released = callback ? std::make_shared<const std::function<void()>>(std::move(callback)) : nullptr;
    }
private:
    std::shared_ptr<State> m_state;
};

class NativePcmRing {
public:
    static constexpr size_t channels = 2;
    static constexpr size_t sampleRate = 48000;
    static constexpr size_t capacityFrames = 96000;
    static_assert(std::atomic<uint64_t>::is_always_lock_free);

    size_t push(const int16_t *samples, size_t frames) noexcept {
        if (!samples || frames == 0) return 0;
        const auto written = m_written.load(std::memory_order_relaxed);
        const auto consumed = m_consumed.load(std::memory_order_acquire);
        const size_t count = std::min(frames, capacityFrames - static_cast<size_t>(written - consumed));
        const size_t offset = static_cast<size_t>(written % capacityFrames);
        const size_t first = std::min(count, capacityFrames - offset);
        std::memcpy(m_samples.data() + offset * channels, samples, first * channels * sizeof(int16_t));
        std::memcpy(m_samples.data(), samples + first * channels, (count - first) * channels * sizeof(int16_t));
        m_written.store(written + count, std::memory_order_release);
        return count;
    }
    size_t pull(int16_t *samples, size_t frames) noexcept {
        if (!samples || frames == 0) return 0;
        const auto consumed = m_consumed.load(std::memory_order_relaxed);
        const auto written = m_written.load(std::memory_order_acquire);
        const size_t count = std::min(frames, static_cast<size_t>(written - consumed));
        const size_t offset = static_cast<size_t>(consumed % capacityFrames);
        const size_t first = std::min(count, capacityFrames - offset);
        std::memcpy(samples, m_samples.data() + offset * channels, first * channels * sizeof(int16_t));
        std::memcpy(samples + first * channels, m_samples.data(), (count - first) * channels * sizeof(int16_t));
        m_consumed.store(consumed + count, std::memory_order_release);
        return count;
    }
    size_t availableFrames() const noexcept {
        const auto consumed = m_consumed.load(std::memory_order_acquire);
        return std::min(capacityFrames, static_cast<size_t>(m_written.load(std::memory_order_acquire) - consumed));
    }
    size_t freeFrames() const noexcept { return capacityFrames - availableFrames(); }
    uint64_t writtenFrames() const noexcept { return m_written.load(std::memory_order_acquire); }
    uint64_t consumedFrames() const noexcept { return m_consumed.load(std::memory_order_acquire); }
private:
    alignas(64) std::atomic<uint64_t> m_written{0};
    alignas(64) std::atomic<uint64_t> m_consumed{0};
    std::array<int16_t, capacityFrames * channels> m_samples{};
};

} // namespace luma
