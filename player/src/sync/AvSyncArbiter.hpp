#pragma once

#include "audio/AudioTypes.hpp"

#include <QHash>
#include <QJsonObject>
#include <QString>
#include <QVariantMap>
#include <cstdint>

namespace luma {

enum class ClockMasterMode {
    DisplayResample,
    DisplayDropInsert,
    AudioMaster,
    PureAudioFreeRun,
};

inline QString clockMasterModeToString(ClockMasterMode mode) {
    switch (mode) {
    case ClockMasterMode::DisplayResample: return QStringLiteral("display-resample");
    case ClockMasterMode::DisplayDropInsert: return QStringLiteral("display-drop-insert");
    case ClockMasterMode::AudioMaster: return QStringLiteral("audio-master");
    case ClockMasterMode::PureAudioFreeRun: return QStringLiteral("pure-audio-freerun");
    }
    return QStringLiteral("audio-master");
}

// Plain decoupled input from the display/frame-pacing layer (ZERO circular include of FramePacer.hpp!).
struct FramePacingInput {
    double displayRefreshHz = 60.0;
    int64_t presentationRefreshNs = 0; // >0 when wp_presentation reports authoritative compositor refresh period
    double videoFps = 0.0;
    bool displaySyncRequested = false;
    bool vsInterpolationActive = false;
    bool directScanoutActive = false;
    bool isAudioOnly = false;
    bool capHighHzOversampleTo60 = true; // Avoids 3x CPU burn on 240Hz laptop displays unless overridden
};

struct SyncDecision {
    ClockMasterMode clockMaster = ClockMasterMode::AudioMaster;
    QString mpvVideoSync = QStringLiteral("audio"); // "display-resample" | "display-vdrop" | "audio"
    double mpvDisplayFpsOverride = 0.0;             // 0 = let mpv auto-detect
    bool allowInterpolation = false;
    double effectiveAudioDelayMs = 0.0;
    bool gaplessActive = false;
    bool usePlaylistPreQueue = false;               // True for album/audio queues -> `loadfile ... append`
    bool bitPerfectNoResampleInvariant = true;
    bool passthroughNoDisplayResampleInvariant = true;
    QString reason;

    double effectiveAudioDelaySec() const { return effectiveAudioDelayMs / 1000.0; }

    QJsonObject toJson(int cacheBudgetMB) const {
        return QJsonObject{
            {QStringLiteral("clockMaster"), clockMasterModeToString(clockMaster)},
            {QStringLiteral("mpvVideoSync"), mpvVideoSync},
            {QStringLiteral("effectiveAudioDelayMs"), effectiveAudioDelayMs},
            {QStringLiteral("gaplessActive"), gaplessActive},
            {QStringLiteral("cacheBudgetMB"), cacheBudgetMB},
            {QStringLiteral("reason"), reason},
        };
    }
};

// Deterministic A/V Clock, Synchronization & Gapless Arbiter:
// - Resolves physical collisions between Display-Sync (`display-resample`) and HDMI Bitstream
//   Passthrough / Bit-Perfect PCM / DoP (forbidding audio resampling whenever bypass invariants hold).
// - Composes per-audio-device baseline latency offsets (Bluetooth vs HDMI AVR vs USB DAC),
//   external out-of-graph DSP delay (CamillaDSP / PipeWire filter-chain), and user fine trim
//   without double-compensating in-graph `lavfi` filters.
// - Enables true gapless audio playback (`gapless-audio=yes` + playlist pre-queueing) in music mode.
class AvSyncArbiter {
public:
    AvSyncArbiter() = default;

    // Per-device latency profiles (keyed by canonical AudioDeviceDescriptor::uri)
    void setDeviceOffsetMs(const QString &deviceUri, double offsetMs);
    double deviceOffsetMs(const QString &deviceUri) const;
    void clearDeviceOffset(const QString &deviceUri);
    QVariantMap exportDeviceOffsets() const;
    void importDeviceOffsets(const QVariantMap &offsets);

    // Pure deterministic decision function (safe for runtime & headless unit tests)
    SyncDecision decide(const FramePacingInput &video,
                        const AudioRoutePlan &audio,
                        double externalDspLatencyMs = 0.0,
                        bool dspInGraphCompensated = true,
                        double userFineTrimMs = 0.0) const;

    // Helper checking whether display refresh rate is an integer multiple of video fps within tolerance
    static bool isIntegerRefreshMultiple(double displayHz, double videoFps, double relTol = 0.0025);
    static double resolveDisplayRefreshHz(const FramePacingInput &video);

private:
    QHash<QString, double> m_deviceOffsetsMs;
};

} // namespace luma
