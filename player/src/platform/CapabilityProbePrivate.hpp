#pragma once

#include <utility>

namespace luma::detail {

template <typename Fn>
class ScopeExit {
public:
    explicit ScopeExit(Fn &&fn) : m_fn(std::forward<Fn>(fn)) {}
    ~ScopeExit() {
        if (m_active) m_fn();
    }
    ScopeExit(const ScopeExit &) = delete;
    ScopeExit &operator=(const ScopeExit &) = delete;
    void dismiss() { m_active = false; }

private:
    Fn m_fn;
    bool m_active = true;
};

template <typename Fn>
ScopeExit<Fn> makeScopeExit(Fn &&fn) {
    return ScopeExit<Fn>(std::forward<Fn>(fn));
}


} // namespace luma::detail
