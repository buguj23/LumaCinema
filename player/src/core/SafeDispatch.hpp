#pragma once

#include <QMetaObject>
#include <QObject>
#include <memory>
#include <mutex>
#include <utility>

namespace luma {

// Mathematically eliminates cross-thread QPointer UAF races:
// - Owner calls invalidate() inside its destructor BEFORE member teardown.
// - Background threads call post(fn), which locks the mutex while checking liveness
//   and enqueueing the Qt::QueuedConnection event, then re-checks liveness on the GUI thread.
template <typename T>
class SafeEmitter : public std::enable_shared_from_this<SafeEmitter<T>> {
public:
    explicit SafeEmitter(T *owner) : m_owner(owner) {}

    void invalidate() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_owner = nullptr;
    }

    template <typename Fn>
    void post(Fn &&fn) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_owner) {
            return;
        }
        auto self = this->shared_from_this();
        QMetaObject::invokeMethod(
            m_owner,
            [self = std::move(self), f = std::forward<Fn>(fn)]() mutable {
                T *target = nullptr;
                {
                    std::lock_guard<std::mutex> inner(self->m_mutex);
                    target = self->m_owner;
                }
                if (target) {
                    f(target);
                }
            },
            Qt::QueuedConnection);
    }

private:
    std::mutex m_mutex;
    T *m_owner = nullptr;
};

} // namespace luma
