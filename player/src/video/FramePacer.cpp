#include "video/FramePacer.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace luma {

void FramePacer::pushIntervalLocked(double ms) {
    if (std::isfinite(ms) && ms > 0.0) {
        if (ms >= 500.0) ++m_longIntervalCount;
        m_intervals[m_head] = ms;
        m_head = (m_head + 1) % kWindow;
        if (m_count < kWindow) ++m_count;
    }
}

void FramePacer::recordPresentationFeedback(const PresentationFeedbackEvent &ev) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (ev.discarded) {
        ++m_discardedCount;
        return;
    }
    if (ev.presentedNs == 0) return;
    if (m_hasPresTimestamp && ev.presentedNs <= m_lastPresNs) {
        ++m_outOfOrderFeedbackCount;
        return;
    }
    if (!m_hasPresTimestamp) {
        m_head = 0;
        m_count = 0;
        m_longIntervalCount = 0;
    }
    ++m_presentedCount;
    m_hasHwPresentation = ev.hwClock;
    m_recentZeroCopyMask = (m_recentZeroCopyMask << 1) | (ev.zeroCopy ? 1u : 0u);

    if (ev.refreshNs > 1000000ULL && ev.refreshNs < 100000000ULL) {
        m_refreshNs = ev.refreshNs;
        m_refreshHz = 1e9 / static_cast<double>(ev.refreshNs);
    }

    if (m_hasPresTimestamp && ev.presentedNs > m_lastPresNs) {
        const double deltaMs = static_cast<double>(ev.presentedNs - m_lastPresNs) / 1e6;
        pushIntervalLocked(deltaMs);
    }
    m_lastPresNs = std::max(m_lastPresNs, ev.presentedNs);
    m_hasPresTimestamp = true;
}

void FramePacer::recordRenderFallbackSample() {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(m_mutex);
    // Once real wp_presentation events are flowing, do not pollute hardware timings with CPU clocks
    if (m_hasPresTimestamp) {
        return;
    }
    if (m_hasFallbackTimestamp) {
        const double ms = std::chrono::duration<double, std::milli>(now - m_lastFallback).count();
        pushIntervalLocked(ms);
    }
    m_lastFallback = now;
    m_hasFallbackTimestamp = true;
}

void FramePacer::setDisplayRefresh(double hz, uint64_t refreshNs) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (refreshNs > 1000000ULL && refreshNs < 100000000ULL) {
        m_refreshNs = refreshNs;
        m_refreshHz = 1e9 / static_cast<double>(refreshNs);
    } else if (hz >= 23.0 && hz <= 360.0) {
        m_refreshHz = hz;
        m_refreshNs = static_cast<uint64_t>(std::llround(1e9 / hz));
    }
}

void FramePacer::reset() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_head = 0;
    m_count = 0;
    m_hasPresTimestamp = false;
    m_lastPresNs = 0;
    m_hasHwPresentation = false;
    m_presentedCount = 0;
    m_discardedCount = 0;
    m_longIntervalCount = 0;
    m_outOfOrderFeedbackCount = 0;
    m_recentZeroCopyMask = 0;
    m_hasFallbackTimestamp = false;
}

FramePacingStats FramePacer::stats() const {
    FramePacingStats out;
    std::array<double, kWindow> samples{};
    size_t sampleCount = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        sampleCount = m_count;
        for (size_t i = 0; i < m_count; ++i) {
            samples[i] = m_intervals[i];
        }
        out.presentationRefreshNs = m_refreshNs;
        out.presentationRefreshHz = m_refreshHz;
        out.hasHardwarePresentation = m_hasHwPresentation;
        out.hasPresentationFeedback = m_hasPresTimestamp;
        // Activation describes the latest accepted presentation, not a vote
        // over previous frames which can conceal a lost direct-scanout path.
        out.zeroCopyScanout = m_hasPresTimestamp && (m_recentZeroCopyMask & 1u);
        out.presentedCount = m_presentedCount;
        out.discardedCount = m_discardedCount;
        out.longIntervalCount = m_longIntervalCount;
        out.outOfOrderFeedbackCount = m_outOfOrderFeedbackCount;
    }

    out.sampleCount = sampleCount;
    if (sampleCount > 0) {
        const auto sampleEnd = samples.begin() + static_cast<std::ptrdiff_t>(sampleCount);
        std::sort(samples.begin(), sampleEnd);
        const double mean = std::accumulate(samples.begin(), sampleEnd, 0.0)
                            / static_cast<double>(sampleCount);
        auto pct = [&](double p) {
            const size_t idx = std::min(sampleCount - 1,
                                        static_cast<size_t>(p * static_cast<double>(sampleCount)));
            return samples[idx];
        };
        out.meanFrameMs = mean;
        out.p50FrameMs = pct(0.50);
        out.p95FrameMs = pct(0.95);
        out.p99FrameMs = pct(0.99);
        out.maxFrameMs = samples[sampleCount - 1];
        out.measuredFps = mean > 0.01 ? (1000.0 / mean) : 0.0;
    }
    return out;
}

bool FramePacer::isExactIntegerCadence(double videoFps, double displayRefreshHz, int *multiplierOut) {
    if (!std::isfinite(videoFps) || !std::isfinite(displayRefreshHz)
        || videoFps < 10.0 || videoFps > 1000.0
        || displayRefreshHz < 23.0 || displayRefreshHz > 1000.0) {
        if (multiplierOut) *multiplierOut = 1;
        return false;
    }
    const double ratio = displayRefreshHz / videoFps;
    const int mult = std::max(1, static_cast<int>(std::llround(ratio)));
    const double relError = std::abs(static_cast<double>(mult) * videoFps - displayRefreshHz) / displayRefreshHz;
    if (multiplierOut) *multiplierOut = mult;
    // Matches 24.0@48/72/96/120/144/240Hz and 23.976@47.952/119.88/239.76Hz within 0.5%
    return relError <= 0.005;
}

CadenceRecommendation FramePacer::recommendCadence(double videoFps,
                                                   double displayRefreshHz,
                                                   bool interpolationRequested,
                                                   bool allowHighHzOversample) {
    CadenceRecommendation rec;
    const double effRefresh = (displayRefreshHz >= 23.0 && displayRefreshHz <= 360.0) ? displayRefreshHz : 60.0;
    rec.integerCadenceMatch = isExactIntegerCadence(videoFps, effRefresh, &rec.cadenceMultiplier);

    if (!interpolationRequested || !std::isfinite(videoFps) || videoFps < 10.0 || videoFps > 1000.0) {
        rec.recommendedVideoSync = QStringLiteral("audio");
        rec.enableInterpolation = false;
        rec.reason = rec.integerCadenceMatch
                         ? QStringLiteral("Exact %1x integer cadence (%2 fps @ %3 Hz); zero-judder passthrough")
                               .arg(rec.cadenceMultiplier)
                               .arg(videoFps, 0, 'f', 3)
                               .arg(effRefresh, 0, 'f', 2)
                         : QStringLiteral("Standard audio-master clock sync");
        return rec;
    }

    if (rec.integerCadenceMatch) {
        // 24fps @ 120Hz/240Hz already has zero 3:2 pulldown judder; skip unnecessary oversample cost
        rec.recommendedVideoSync = QStringLiteral("audio");
        rec.enableInterpolation = false;
        rec.reason = QStringLiteral("Exact %1x integer cadence detected; bypassing redundant oversample interpolation")
                         .arg(rec.cadenceMultiplier);
        return rec;
    }

    rec.recommendedVideoSync = QStringLiteral("display-resample");
    rec.enableInterpolation = true;
    rec.recommendedTscale = QStringLiteral("oversample");
    rec.effectiveDisplayFpsOverride = (!allowHighHzOversample && effRefresh > 65.0) ? 60.0 : effRefresh;
    rec.reason = QStringLiteral("Non-integer cadence (%1 fps @ %2 Hz): display-resample + oversample active")
                     .arg(videoFps, 0, 'f', 3)
                     .arg(effRefresh, 0, 'f', 2);
    return rec;
}

FrameCadenceSnapshot FramePacer::buildCadenceSnapshot(double videoFps, bool interpolationRequested) const {
    FrameCadenceSnapshot in;
    in.videoFps = videoFps;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        in.displayRefreshHz = m_refreshHz;
        in.presentationRefreshNs = m_refreshNs;
        in.hasPresentationFeedback = m_hasPresTimestamp;
    }
    const CadenceRecommendation rec = recommendCadence(videoFps, in.displayRefreshHz, interpolationRequested);
    in.interpolationRequested = interpolationRequested;
    in.integerCadenceMatch = rec.integerCadenceMatch;
    in.recommendDisplayResample = rec.enableInterpolation;
    return in;
}

} // namespace luma
