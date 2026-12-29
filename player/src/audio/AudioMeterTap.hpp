#pragma once

#include "core/SafeDispatch.hpp"

#include <QObject>
#include <QString>
#include <QVariantList>
#include <array>
#include <memory>

class QTimer;

namespace luma {

// Decoupled, zero-allocation real-time PipeWire audio meter tap:
// - Exact ITU-R BS.1770-4 K-weighted 400ms momentary loudness (40 x 10ms sliding energy blocks)
//   designed analytically for ANY sample rate (8 kHz .. 384 kHz).
// - 2048-sample 4-term Blackman-Harris windowed Goertzel 16-band spectrum + per-channel RMS.
// - Hard-detached (0% CPU, zero PipeWire graph links!) whenever:
//     * user disables spectrum, OR
//     * UI stage is hidden/inactive (fixes P1-06 background CPU burn!), OR
//     * playback is paused/stopped, OR
//     * suppressed by AudioOutputArbiter (Bit-Perfect / Passthrough / ALSA Exclusive — ensures
//       zero monitor streams interfere with PipeWire idle clock rate switching!).
class AudioMeterTap : public QObject {
    Q_OBJECT

public:
    static constexpr int kSpectrumBands = 16;
    static constexpr int kMaxMeterChannels = 6;

    explicit AudioMeterTap(QObject *parent = nullptr);
    ~AudioMeterTap() override;

    bool enabled() const { return m_enabled; }
    bool uiVisible() const { return m_uiVisible; }
    bool playbackActive() const { return m_playbackActive; }
    bool suppressed() const { return m_suppressed; }
    bool streamConnected() const { return m_streamActive; }

    QVariantList spectrumBands() const { return m_spectrumBands; }
    QVariantList channelLevels() const { return m_channelLevels; }
    double momentaryLufs() const { return m_momentaryLufs; }
    double peakDbfs() const { return m_peakDbfs; }

    void setEnabled(bool enabled);
    void setUiVisible(bool visible);
    void setPlaybackActive(bool active);
    void setSuppressed(bool suppressed);

    // Pure ITU-R BS.1770-4 K-weighted momentary loudness reference (exposed for CTest unit verification)
    static double computeBs1770Lufs(const float *interleaved, int frames, int channels, double sampleRate);

signals:
    void activeChanged(bool active);
    void meterUpdated();

private:
    struct Impl;
    void evaluateActivation();
    void startLoopAndStream();
    void stopLoopAndStream();
    void publishFrame();
    void resetPublishedMeters();

    std::unique_ptr<Impl> m_impl;
    QTimer *m_uiTimer = nullptr;
    std::shared_ptr<SafeEmitter<AudioMeterTap>> m_emitter;

    bool m_enabled = true;
    bool m_uiVisible = false;
    bool m_playbackActive = false;
    bool m_suppressed = false;
    bool m_streamActive = false;

    QVariantList m_spectrumBands;
    QVariantList m_channelLevels;
    std::array<float, kSpectrumBands> m_smoothBands{};
    std::array<float, kMaxMeterChannels> m_smoothChannels{};
    double m_momentaryLufs = -72.0;
    double m_peakDbfs = -72.0;
};

} // namespace luma
