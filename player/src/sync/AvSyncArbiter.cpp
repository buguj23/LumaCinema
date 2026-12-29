#include "sync/AvSyncArbiter.hpp"

#include <algorithm>
#include <cmath>

namespace luma {

void AvSyncArbiter::setDeviceOffsetMs(const QString &deviceUri, double offsetMs) {
    const QString key = deviceUri.trimmed();
    if (key.isEmpty()) return;
    m_deviceOffsetsMs.insert(key, std::clamp(offsetMs, -5000.0, 5000.0));
}

double AvSyncArbiter::deviceOffsetMs(const QString &deviceUri) const {
    return m_deviceOffsetsMs.value(deviceUri.trimmed(), 0.0);
}

void AvSyncArbiter::clearDeviceOffset(const QString &deviceUri) {
    m_deviceOffsetsMs.remove(deviceUri.trimmed());
}

QVariantMap AvSyncArbiter::exportDeviceOffsets() const {
    QVariantMap out;
    for (auto it = m_deviceOffsetsMs.cbegin(); it != m_deviceOffsetsMs.cend(); ++it) {
        out.insert(it.key(), it.value());
    }
    return out;
}

void AvSyncArbiter::importDeviceOffsets(const QVariantMap &offsets) {
    m_deviceOffsetsMs.clear();
    for (auto it = offsets.cbegin(); it != offsets.cend(); ++it) {
        bool ok = false;
        const double v = it.value().toDouble(&ok);
        if (ok && std::isfinite(v)) {
            setDeviceOffsetMs(it.key(), v);
        }
    }
}

double AvSyncArbiter::resolveDisplayRefreshHz(const FramePacingInput &video) {
    if (video.presentationRefreshNs > 1000000) { // > 1 ms -> < 1000 Hz
        const double hz = 1e9 / static_cast<double>(video.presentationRefreshNs);
        if (hz >= 23.0 && hz <= 480.0) {
            return hz;
        }
    }
    if (video.displayRefreshHz >= 23.0 && video.displayRefreshHz <= 480.0) {
        return video.displayRefreshHz;
    }
    return 60.0;
}

bool AvSyncArbiter::isIntegerRefreshMultiple(double displayHz, double videoFps, double relTol) {
    if (displayHz < 23.0 || videoFps < 10.0) {
        return false;
    }
    const double ratio = displayHz / videoFps;
    const double nearest = std::round(ratio);
    if (nearest < 1.0) {
        return false;
    }
    return std::abs(ratio - nearest) / nearest <= relTol;
}

SyncDecision AvSyncArbiter::decide(const FramePacingInput &video,
                                   const AudioRoutePlan &audio,
                                   double externalDspLatencyMs,
                                   bool dspInGraphCompensated,
                                   double userFineTrimMs) const {
    SyncDecision d;

    // Compose latency budget:
    // - Per-device offset compensates Bluetooth / HDMI AVR inherent sink latency.
    // - Out-of-graph DSP delay (CamillaDSP / PipeWire filter-chain) shifts audio negatively
    //   so video waits for audio; in-graph `lavfi` filters already adjust PTS inside mpv!
    const double devOffset = deviceOffsetMs(audio.deviceUri);
    const double extComp = dspInGraphCompensated ? 0.0 : std::max(0.0, externalDspLatencyMs);
    d.effectiveAudioDelayMs = std::clamp(devOffset - extComp + userFineTrimMs, -10000.0, 10000.0);

    const double displayHz = resolveDisplayRefreshHz(video);
    const bool isPassthrough = (audio.effectiveMode == AudioSessionMode::BitstreamPassthrough
                                || audio.effectiveMode == AudioSessionMode::DsdDoP
                                || audio.effectiveMode == AudioSessionMode::DsdNative);
    const bool isBitPerfect = (audio.effectiveMode == AudioSessionMode::BitPerfectPcm) || isPassthrough;

    // 1. Pure Audio Mode: no video clock coupling; enable true gapless playback + playlist pre-queue!
    if (video.isAudioOnly) {
        d.clockMaster = ClockMasterMode::PureAudioFreeRun;
        d.mpvVideoSync = QStringLiteral("audio");
        d.mpvDisplayFpsOverride = 0.0;
        d.allowInterpolation = false;
        d.gaplessActive = true;
        d.usePlaylistPreQueue = true;
        d.bitPerfectNoResampleInvariant = true;
        d.passthroughNoDisplayResampleInvariant = true;
        d.reason = QStringLiteral("Pure-audio free-run hardware clock with gapless playlist pre-queue");
        return d;
    }

    // 2. Bitstream Passthrough / Bit-Perfect / DSD: NEVER allow display-resample (would corrupt bitstream or resample PCM!)
    if (audio.forbidDisplayResample || isBitPerfect) {
        if (video.displaySyncRequested && video.presentationRefreshNs > 0
            && isIntegerRefreshMultiple(displayHz, video.videoFps)) {
            d.clockMaster = ClockMasterMode::DisplayDropInsert;
            d.mpvVideoSync = QStringLiteral("display-vdrop");
            d.mpvDisplayFpsOverride = displayHz;
            d.allowInterpolation = false;
            d.reason = QStringLiteral(
                "Refresh-matched (%1 Hz vs %2 fps) with Bit-Perfect/Passthrough: display-vdrop (zero audio resampling)")
                           .arg(displayHz, 0, 'f', 2)
                           .arg(video.videoFps, 0, 'f', 3);
        } else {
            d.clockMaster = ClockMasterMode::AudioMaster;
            d.mpvVideoSync = QStringLiteral("audio");
            d.mpvDisplayFpsOverride = 0.0;
            d.allowInterpolation = false;
            d.reason = isPassthrough
                           ? QStringLiteral("HDMI/DoP bitstream passthrough locks clock master to Audio (display-resample forbidden)")
                           : QStringLiteral("Bit-Perfect PCM locks clock master to Audio DAC (zero resampling)");
        }
        d.bitPerfectNoResampleInvariant = (d.mpvVideoSync != QStringLiteral("display-resample"));
        d.passthroughNoDisplayResampleInvariant = (d.mpvVideoSync != QStringLiteral("display-resample"));
        return d;
    }

    // 3. VapourSynth interpolation (RIFE / NVOF / MVTools) runs its own frame-rate synthesis -> keep audio clock master
    if (video.vsInterpolationActive) {
        d.clockMaster = ClockMasterMode::AudioMaster;
        d.mpvVideoSync = QStringLiteral("audio");
        d.mpvDisplayFpsOverride = 0.0;
        d.allowInterpolation = false;
        d.reason = QStringLiteral("VapourSynth optical-flow interpolation active -> audio clock master");
        return d;
    }

    // 4. Standard PCM video with Display-Sync / Oversample requested
    if (video.displaySyncRequested) {
        // If display refresh is already an exact integer multiple of video fps (e.g. 24fps @ 120Hz or 240Hz),
        // display-resample keeps micro-jitter at zero without needing aggressive temporal blending!
        const bool exactCadence = isIntegerRefreshMultiple(displayHz, video.videoFps);
        d.clockMaster = ClockMasterMode::DisplayResample;
        d.mpvVideoSync = QStringLiteral("display-resample");
        d.mpvDisplayFpsOverride = (video.capHighHzOversampleTo60 && displayHz > 65.0 && !video.directScanoutActive)
                                      ? 60.0
                                      : displayHz;
        d.allowInterpolation = !exactCadence;
        d.reason = exactCadence
                       ? QStringLiteral("Display-Sync on integer cadence (%1 Hz for %2 fps): display-resample without blur")
                             .arg(displayHz, 0, 'f', 2)
                             .arg(video.videoFps, 0, 'f', 3)
                       : QStringLiteral("Display-Sync active (%1 Hz): display-resample + oversample interpolation")
                             .arg(d.mpvDisplayFpsOverride, 0, 'f', 2);
        return d;
    }

    // 5. Default Video: Audio hardware clock master
    d.clockMaster = ClockMasterMode::AudioMaster;
    d.mpvVideoSync = QStringLiteral("audio");
    d.mpvDisplayFpsOverride = 0.0;
    d.allowInterpolation = false;
    d.reason = QStringLiteral("Default video playback: audio hardware clock master");
    return d;
}

} // namespace luma
