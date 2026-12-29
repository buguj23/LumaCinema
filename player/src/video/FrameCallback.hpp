#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <utility>

namespace luma {

class FrameCallback {
public:
    void set(std::function<void(bool)> callback) {
        std::shared_ptr<const std::function<void(bool)>> snapshot;
        if (callback) snapshot = std::make_shared<const std::function<void(bool)>>(std::move(callback));
        m_callback.store(std::move(snapshot), std::memory_order_release);
    }

    void notify(bool freshFrame) const {
        const auto snapshot = m_callback.load(std::memory_order_acquire);
        if (snapshot) (*snapshot)(freshFrame);
    }

private:
    std::atomic<std::shared_ptr<const std::function<void(bool)>>> m_callback;
};

}
