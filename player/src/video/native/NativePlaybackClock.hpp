#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>

namespace luma {

class NativePlaybackClock {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    void reset(double position, bool paused, TimePoint now = Clock::now()) {
        m_position = std::isfinite(position) ? std::max(0.0, position) : 0.0;
        m_anchor = now;
        m_paused = paused;
    }

    double position(TimePoint now = Clock::now()) const {
        return m_position + (m_paused ? 0.0 : std::max(0.0, std::chrono::duration<double>(now - m_anchor).count()) * m_speed);
    }

    void setPaused(bool paused, TimePoint now = Clock::now()) {
        reset(position(now), paused, now);
    }

    bool setSpeed(double speed, TimePoint now = Clock::now()) {
        if (!std::isfinite(speed) || speed < 0.25 || speed > 4.0) return false;
        reset(position(now), m_paused, now);
        m_speed = speed;
        return true;
    }

    bool paused() const { return m_paused; }

private:
    double m_position = 0.0;
    double m_speed = 1.0;
    TimePoint m_anchor = Clock::now();
    bool m_paused = true;
};

} // namespace luma
