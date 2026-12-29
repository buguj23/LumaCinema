#pragma once

#include "display/IDisplayAdapter.hpp"

#include <QString>
#include <array>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace luma {

// Plain POD cadence snapshot produced by FramePacer (zero circular include with AvSyncArbiter!).
struct FrameCadenceSnapshot {
    double videoFps = 0.0;
    double displayRefreshHz = 60.0;
    uint64_t presentationRefreshNs = 16666667ULL;
    bool hasPresentationFeedback = false;
    bool interpolationRequested = false;
    bool integerCadenceMatch = false;
    bool recommendDisplayResample = false;
};

struct FramePacingStats {
    size_t sampleCount = 0;
    double meanFrameMs = 0.0;
    double p50FrameMs = 0.0;
    double p95FrameMs = 0.0;
    double p99FrameMs = 0.0;
    double maxFrameMs = 0.0;
    double measuredFps = 0.0;
    uint64_t presentationRefreshNs = 16666667ULL;
    double presentationRefreshHz = 60.0;
    bool hasHardwarePresentation = false;
    bool hasPresentationFeedback = false;
    bool zeroCopyScanout = false;
    uint64_t presentedCount = 0;
    uint64_t discardedCount = 0;
    uint64_t longIntervalCount = 0;
    uint64_t outOfOrderFeedbackCount = 0;
};

struct CadenceRecommendation {
    bool integerCadenceMatch = false;
    int cadenceMultiplier = 1;
    QString recommendedVideoSync = QStringLiteral("audio"); // "audio" | "display-resample"
    bool enableInterpolation = false;
    QString recommendedTscale = QStringLiteral("oversample");
    double effectiveDisplayFpsOverride = 0.0;
    QString reason;
};

// Real presentation-time frame pacer & telemetry ring buffer:
//  - Primary timing source: Wayland wp_presentation hardware VBlank timestamps + ZERO_COPY flag.
//  - Fallback timing source: Render-thread steady_clock intervals (X11 / Headless).
//  - Detects exact integer cadence multiples (e.g., 23.976/24 fps on 48/72/96/120/144/240 Hz)
//    so smooth cinema cadence runs with zero unneeded interpolation overhead!
class FramePacer {
public:
    static constexpr size_t kWindow = 300;

    FramePacer() = default;

    // Feed real compositor wp_presentation feedback event
    void recordPresentationFeedback(const PresentationFeedbackEvent &ev);

    // Fallback render-thread frame submission timestamp (used only when wp_presentation is inactive)
    void recordRenderFallbackSample();

    // Update nominal output refresh rate from IDisplayAdapter / QScreen
    void setDisplayRefresh(double hz, uint64_t refreshNs = 0);

    void reset();

    FramePacingStats stats() const;

    FrameCadenceSnapshot buildCadenceSnapshot(double videoFps, bool interpolationRequested) const;

    static bool isExactIntegerCadence(double videoFps, double displayRefreshHz, int *multiplierOut = nullptr);

    static CadenceRecommendation recommendCadence(double videoFps,
                                                  double displayRefreshHz,
                                                  bool interpolationRequested,
                                                  bool allowHighHzOversample = false);

private:
    void pushIntervalLocked(double ms);

    mutable std::mutex m_mutex;
    std::array<double, kWindow> m_intervals{};
    size_t m_head = 0;
    size_t m_count = 0;

    bool m_hasPresTimestamp = false;
    uint64_t m_lastPresNs = 0;
    uint64_t m_refreshNs = 16666667ULL;
    double m_refreshHz = 60.0;
    bool m_hasHwPresentation = false;
    uint64_t m_presentedCount = 0;
    uint64_t m_discardedCount = 0;
    uint64_t m_longIntervalCount = 0;
    uint64_t m_outOfOrderFeedbackCount = 0;
    uint32_t m_recentZeroCopyMask = 0;

    bool m_hasFallbackTimestamp = false;
    std::chrono::steady_clock::time_point m_lastFallback{};
};

} // namespace luma
