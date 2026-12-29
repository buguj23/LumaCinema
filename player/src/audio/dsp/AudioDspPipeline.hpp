#pragma once

#include "audio/AudioTypes.hpp"
#include "audio/dsp/DspConfig.hpp"

#include <QJsonObject>
#include <QString>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

namespace luma {

// Optional adapter contract for user-managed external DSP engines (e.g. CamillaDSP or
// PipeWire filter-chain) so LumaCinema can read their processing latency into AvSyncArbiter
// without bundling or supervising an external audio daemon.
class IExternalDspBridge {
public:
    virtual ~IExternalDspBridge() = default;
    virtual QString name() const = 0;
    virtual bool isConnected() const = 0;
    virtual bool isActive() const = 0;
    virtual double reportedLatencyMs() const = 0;
    virtual QJsonObject toJson() const = 0;
};

class IAudioDspPipeline {
public:
    virtual ~IAudioDspPipeline() = default;
    virtual void publishConfig(std::shared_ptr<const DspConfigSnapshot> cfg) = 0;
    virtual std::shared_ptr<const DspConfigSnapshot> currentConfig() const = 0;
    virtual DspCompileResult compileForMpv(const StreamAudioSpec &stream,
                                           const LavfiCapabilities &caps) const = 0;
    virtual uint64_t reportedLatencySamples(uint32_t sampleRateHz) const = 0;
    virtual bool isLatencyInGraphCompensated() const = 0;

    // Tier-2 lock-free real-time 64-bit float callback (for Pure-Audio / custom FFmpeg engines).
    // Strictly noexcept, zero heap allocations, zero locks!
    virtual void processInterleavedF64(double *samples,
                                       uint32_t frames,
                                       uint32_t channels,
                                       uint32_t sampleRateHz) noexcept = 0;
};

// Concrete wait-free DSP pipeline:
// - Tier 1: Deterministic mpv `lavfi` compiler (PEQ/AutoEQ, FIR `afir`, Night Mode + Dialogue,
//   ReplayGain / native-rate `loudnorm`, `sofalizer`/`bs2b`, True Peak `alimiter`, SoXR, pitch-tempo).
// - Tier 2: Lock-free double-buffered 64-bit TDF-II cascaded biquads + 64-bit gain + peak ceiling
//   + TPDF dither ready for direct RT audio streams.
// - Tier 3: Optional `IExternalDspBridge` latency hook.
class AudioDspPipeline final : public IAudioDspPipeline {
public:
    static constexpr int kMaxRtBiquads = 16;
    static constexpr int kMaxRtChannels = 8;

    AudioDspPipeline();
    ~AudioDspPipeline() override = default;

    void publishConfig(std::shared_ptr<const DspConfigSnapshot> cfg) override;
    std::shared_ptr<const DspConfigSnapshot> currentConfig() const override;

    void setExternalBridge(std::shared_ptr<IExternalDspBridge> bridge);
    std::shared_ptr<IExternalDspBridge> externalBridge() const;

    // Inspects a WAV impulse response file safely (<= 16 MiB, <= 131072 taps) to measure
    // exact length, sample rate, and impulse peak sample index for accurate FIR group-delay calculation.
    static FirConvolutionSpec inspectWavImpulseResponse(const QString &wavPath,
                                                        bool preferMinPhaseInVideo = true);

    DspCompileResult compileForMpv(const StreamAudioSpec &stream,
                                   const LavfiCapabilities &caps) const override;
    uint64_t reportedLatencySamples(uint32_t sampleRateHz) const override;
    bool isLatencyInGraphCompensated() const override;
    double externalBridgeLatencyMs() const;

    void processInterleavedF64(double *samples,
                               uint32_t frames,
                               uint32_t channels,
                               uint32_t sampleRateHz) noexcept override;

    static QString escapeLavfiPath(const QString &path);

private:
    struct RtBiquadCoef {
        double b0 = 1.0, b1 = 0.0, b2 = 0.0;
        double a1 = 0.0, a2 = 0.0;
    };

    struct RtBiquadState {
        double z1 = 0.0, z2 = 0.0;
    };

    struct RtPlanSlot {
        bool bypass = true;
        uint32_t designedSampleRate = 48000;
        double preampLinear = 1.0;
        bool limiterEnabled = false;
        double limiterCeilingLinear = 0.8912509381337456; // -1.0 dBFS
        int numBiquads = 0;
        std::array<RtBiquadCoef, kMaxRtBiquads> coefs{};
    };

    static RtBiquadCoef designBiquad(const PeqBand &band, double sampleRateHz) noexcept;
    void rebuildRtSlotLocked(const DspConfigSnapshot &cfg, uint32_t sampleRateHz);

    mutable std::mutex m_cfgMutex;
    std::shared_ptr<const DspConfigSnapshot> m_config;
    std::shared_ptr<IExternalDspBridge> m_externalBridge;

    // Wait-free double-buffered RT DSP plan (control thread writes inactive slot, atomically flips index).
    std::array<RtPlanSlot, 2> m_rtSlots{};
    std::atomic<uint32_t> m_rtActiveIdx{0};
    std::atomic<uint32_t> m_rtGeneration{0};

    // Audio-thread-only filter state (never touched by control thread).
    uint32_t m_audioSeenGeneration = 0;
    uint32_t m_audioSampleRate = 48000;
    std::array<std::array<RtBiquadState, kMaxRtChannels>, kMaxRtBiquads> m_rtStates{};
    uint64_t m_prngState = 0x9E3779B97F4A7C15ULL;
};

} // namespace luma
