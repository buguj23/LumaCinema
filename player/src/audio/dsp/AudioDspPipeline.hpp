#pragma once

#include "audio/AudioTypes.hpp"
#include "audio/dsp/DspConfig.hpp"

#include <QJsonObject>
#include <QString>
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
};

// Concrete DSP pipeline:
// - Tier 1: Deterministic mpv `lavfi` compiler (PEQ/AutoEQ, FIR `afir`, Night Mode + Dialogue,
//   ReplayGain / native-rate `loudnorm`, `sofalizer`/`bs2b`, True Peak `alimiter`, SoXR, pitch-tempo).
// - External bridge: Optional `IExternalDspBridge` latency hook (e.g. CamillaDSP).
class AudioDspPipeline final : public IAudioDspPipeline {
public:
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

    static QString escapeLavfiPath(const QString &path);

private:
    mutable std::mutex m_cfgMutex;
    std::shared_ptr<const DspConfigSnapshot> m_config;
    std::shared_ptr<IExternalDspBridge> m_externalBridge;
};

} // namespace luma
