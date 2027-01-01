#pragma once

#include "audio/AudioOutputArbiter.hpp"
#include "audio/AudioTypes.hpp"
#include "audio/dsp/AudioDspPipeline.hpp"
#include "audio/dsp/CamillaDspManager.hpp"
#include "core/QmlSingletonSupport.hpp"
#include "core/SafeDispatch.hpp"
#include "platform/CapabilityProbe.hpp"

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <memory>

class QTimer;

namespace luma {

// Thin QML-backward-compatible audio facade (`PipeWire`) delegating all routing,
// Dual-Track PipeWire/ALSA Exclusive (`ReserveDevice1`), Atomic Bypass Invariants,
// wait-free DSP (`AudioDspPipeline`), managed CamillaDSP (`CamillaDspManager`), and
// RT ITU-R BS.1770-4 metering (`AudioMeterTap`) to the modular Wave 1 audio layer.
class PipeWireController : public QObject {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(PipeWire)
    Q_PROPERTY(bool available READ available NOTIFY stateChanged)
    Q_PROPERTY(QString runtimeVersion READ runtimeVersion NOTIFY stateChanged)
    Q_PROPERTY(QVariantList audioSinks READ audioSinks NOTIFY stateChanged)
    Q_PROPERTY(QVariantList alsaDevices READ alsaDevices NOTIFY stateChanged)
    Q_PROPERTY(bool passthroughEnabled READ passthroughEnabled WRITE setPassthroughEnabled NOTIFY stateChanged)
    Q_PROPERTY(QString sessionMode READ sessionMode WRITE setSessionMode NOTIFY stateChanged)
    Q_PROPERTY(bool bitPerfectActive READ bitPerfectActive NOTIFY stateChanged)
    Q_PROPERTY(QString reserveDeviceState READ reserveDeviceState NOTIFY stateChanged)
    Q_PROPERTY(bool nightModeEnabled READ nightModeEnabled WRITE setNightModeEnabled NOTIFY stateChanged)
    Q_PROPERTY(double dialogueBoostDb READ dialogueBoostDb WRITE setDialogueBoostDb NOTIFY stateChanged)
    Q_PROPERTY(QString spatialProfile READ spatialProfile WRITE setSpatialProfile NOTIFY stateChanged)
    Q_PROPERTY(bool loudnormEnabled READ loudnormEnabled WRITE setLoudnormEnabled NOTIFY stateChanged)
    Q_PROPERTY(bool soxrEnabled READ soxrEnabled WRITE setSoxrEnabled NOTIFY stateChanged)
    Q_PROPERTY(QString selectedSink READ selectedSink WRITE setSelectedSink NOTIFY stateChanged)
    Q_PROPERTY(bool sofaHrtfAvailable READ sofaHrtfAvailable NOTIFY stateChanged)

    // ADR-002: Managed CamillaDSP sidecar QML status & control
    Q_PROPERTY(bool camillaDspAvailable READ camillaDspAvailable NOTIFY stateChanged)
    Q_PROPERTY(bool camillaDspEnabled READ camillaDspEnabled WRITE setCamillaDspEnabled NOTIFY stateChanged)
    Q_PROPERTY(bool camillaDspActive READ camillaDspActive NOTIFY stateChanged)
    Q_PROPERTY(double camillaDspLatencyMs READ camillaDspLatencyMs NOTIFY stateChanged)
    Q_PROPERTY(QString camillaDspVersion READ camillaDspVersion NOTIFY stateChanged)
    Q_PROPERTY(QString camillaDspError READ camillaDspError NOTIFY stateChanged)
    Q_PROPERTY(bool camillaCrossoverEnabled READ camillaCrossoverEnabled WRITE setCamillaCrossoverEnabled NOTIFY stateChanged)
    Q_PROPERTY(QString camillaCrossoverFamily READ camillaCrossoverFamily WRITE setCamillaCrossoverFamily NOTIFY stateChanged)
    Q_PROPERTY(int camillaCrossoverOrder READ camillaCrossoverOrder WRITE setCamillaCrossoverOrder NOTIFY stateChanged)
    Q_PROPERTY(double camillaCrossoverFreqHz READ camillaCrossoverFreqHz WRITE setCamillaCrossoverFreqHz NOTIFY stateChanged)
    Q_PROPERTY(bool camillaDitherEnabled READ camillaDitherEnabled WRITE setCamillaDitherEnabled NOTIFY stateChanged)
    Q_PROPERTY(QString camillaDitherType READ camillaDitherType WRITE setCamillaDitherType NOTIFY stateChanged)
    Q_PROPERTY(int camillaDitherBits READ camillaDitherBits WRITE setCamillaDitherBits NOTIFY stateChanged)

    // Live PipeWire monitor telemetry (delegated to AudioMeterTap; 0% overhead when idle/hidden/bypassed)
    Q_PROPERTY(bool spectrumEnabled READ spectrumEnabled WRITE setSpectrumEnabled NOTIFY spectrumEnabledChanged)
    Q_PROPERTY(bool spectrumActive READ spectrumActive WRITE setSpectrumActive NOTIFY spectrumActiveChanged)
    Q_PROPERTY(QVariantList spectrumBands READ spectrumBands NOTIFY meterUpdated)
    Q_PROPERTY(QVariantList channelLevels READ channelLevels NOTIFY meterUpdated)
    Q_PROPERTY(double momentaryLufs READ momentaryLufs NOTIFY meterUpdated)
    Q_PROPERTY(double peakDbfs READ peakDbfs NOTIFY meterUpdated)

public:
    LUMA_QML_SINGLETON_INSTANCE(PipeWireController)
    static constexpr int kSpectrumBands = AudioMeterTap::kSpectrumBands;
    static constexpr int kMaxMeterChannels = AudioMeterTap::kMaxMeterChannels;

    explicit PipeWireController(QObject *parent);
    ~PipeWireController() override;

    // --- Existing QML/C++ getters (100% backward compatible) ---
    bool available() const { return m_available; }
    QString runtimeVersion() const { return m_runtimeVersion; }
    QVariantList audioSinks() const { return m_audioSinks; }
    QVariantList alsaDevices() const { return m_alsaDevices; }
    bool passthroughEnabled() const { return m_passthroughEnabled; }
    QString sessionMode() const { return audioSessionModeToString(m_arbiter.requestedSessionMode()); }
    bool bitPerfectActive() const;
    QString reserveDeviceState() const;
    bool nightModeEnabled() const { return m_nightModeEnabled; }
    double dialogueBoostDb() const { return m_dialogueBoostDb; }
    QString spatialProfile() const { return m_spatialProfile; }
    bool loudnormEnabled() const { return m_loudnormEnabled; }
    bool soxrEnabled() const { return m_soxrEnabled; }
    QString selectedSink() const { return m_selectedSink; }
    bool sofaHrtfAvailable() const;
    static bool hasLavfiFilter(const char *filterName);

    bool camillaDspAvailable() const { return m_arbiter.camillaDsp()->isAvailable(); }
    bool camillaDspEnabled() const { return m_arbiter.camillaDsp()->isEnabled(); }
    bool camillaDspActive() const { return m_arbiter.camillaDsp()->isActive(); }
    double camillaDspLatencyMs() const { return m_arbiter.camillaDsp()->reportedLatencyMs(); }
    QString camillaDspVersion() const { return m_arbiter.camillaDsp()->status().versionString; }
    QString camillaDspError() const { return m_arbiter.camillaDsp()->status().lastError; }
    bool camillaCrossoverEnabled() const { return m_crossoverEnabled; }
    QString camillaCrossoverFamily() const { return m_crossoverFamily; }
    int camillaCrossoverOrder() const { return m_crossoverOrder; }
    double camillaCrossoverFreqHz() const { return m_crossoverFreqHz; }
    bool camillaDitherEnabled() const { return m_ditherEnabled; }
    QString camillaDitherType() const { return m_ditherType; }
    int camillaDitherBits() const { return m_ditherBits; }

    bool spectrumEnabled() const { return m_arbiter.meterTap()->enabled(); }
    bool spectrumActive() const { return m_spectrumActive; }
    QVariantList spectrumBands() const { return m_arbiter.meterTap()->spectrumBands(); }
    QVariantList channelLevels() const { return m_arbiter.meterTap()->channelLevels(); }
    double momentaryLufs() const { return m_arbiter.meterTap()->momentaryLufs(); }
    double peakDbfs() const { return m_arbiter.meterTap()->peakDbfs(); }

    // --- QML/C++ mutators ---
    void setPassthroughEnabled(bool enabled);
    void setSessionMode(const QString &modeStr);
    void setNightModeEnabled(bool enabled);
    void setDialogueBoostDb(double db);
    void setSpatialProfile(const QString &profile);
    void setLoudnormEnabled(bool enabled);
    void setSoxrEnabled(bool enabled);
    void setCamillaDspEnabled(bool enabled);
    void setCamillaCrossoverEnabled(bool enabled);
    void setCamillaCrossoverFamily(const QString &family);
    void setCamillaCrossoverOrder(int order);
    void setCamillaCrossoverFreqHz(double freqHz);
    void setCamillaDitherEnabled(bool enabled);
    void setCamillaDitherType(const QString &type);
    void setCamillaDitherBits(int bits);
    void setSelectedSink(const QString &sinkName);
    Q_INVOKABLE void setPlaybackActive(bool active);
    Q_INVOKABLE void setSpectrumEnabled(bool enabled);
    Q_INVOKABLE void setSpectrumActive(bool active);
    Q_INVOKABLE void ensureAudioSubsystemInitialized();
    Q_INVOKABLE void refreshSinks();
    Q_INVOKABLE bool loadAutoEqText(const QString &autoEqText);
    Q_INVOKABLE bool loadFirImpulseFile(const QString &wavPath);
    Q_INVOKABLE void clearCustomDsp();

    bool audioSubsystemInitialized() const { return m_audioSubsystemInitialized; }
    bool audioProbeReady() const { return m_initialProbeCompleted; }

    // --- Backward-compatible mpv option builders (now backed by AudioDspPipeline + AudioOutputArbiter) ---
    QString buildMpvAudioFilter() const;
    QString buildMpvSpdifOption() const;
    QString buildMpvResamplerOption() const;

    // --- Modular Wave 1/2B bottom-layer accessors ---
    AudioOutputArbiter *outputArbiter() { return &m_arbiter; }
    const AudioOutputArbiter *outputArbiter() const { return &m_arbiter; }
    AudioDspPipeline *dspPipeline() { return m_arbiter.dspPipeline(); }
    const AudioDspPipeline *dspPipeline() const { return m_arbiter.dspPipeline(); }
    CamillaDspManager *camillaManager() { return m_arbiter.camillaDsp(); }
    const CamillaDspManager *camillaManager() const { return m_arbiter.camillaDsp(); }
    AudioMeterTap *meterTap() { return m_arbiter.meterTap(); }
    const AudioMeterTap *meterTap() const { return m_arbiter.meterTap(); }

    void applyEnvironment(const EnvironmentCapabilities &env);
    void setCurrentStreamSpec(const StreamAudioSpec &spec);
    const StreamAudioSpec &currentStreamSpec() const { return m_streamSpec; }
    AudioRoutePlan planCurrentRoute() const;
    AudioRoutePlan activateCurrentRoute();
    DspCompileResult compileCurrentDsp() const;
    QJsonObject audioTelemetryJson() const;

    // Pure ITU-R BS.1770-4 K-weighted momentary loudness reference (exposed for CTest unit verification)
    static double computeBs1770Lufs(const float *interleaved, int frames, int channels, double sampleRate);

signals:
    void stateChanged();
    void audioConfigChanged();
    void selectedSinkChanged(const QString &sinkName);
    void spectrumEnabledChanged();
    void spectrumActiveChanged();
    void meterUpdated();
    void capabilitiesProbed();

private:
    struct HotplugImpl;
    struct ProbeWorkerState;
    struct AudioProbeResult;
    void startHotplugLoop();
    void stopHotplugLoop();
    void scheduleReconnect();
    void scheduleHotplugRefresh();
    void requestAsyncProbe();
    void applyAsyncProbeResult(const AudioProbeResult &result);
    void publishDspSnapshot();
    void syncDeviceListsFromArbiter();

    AudioOutputArbiter m_arbiter;
    LavfiCapabilities m_lavfiCaps;
    StreamAudioSpec m_streamSpec;

    std::unique_ptr<HotplugImpl> m_hotplug;
    QTimer *m_reconnectTimer = nullptr;
    QTimer *m_hotplugDebounceTimer = nullptr;

    bool m_available = false;
    QString m_runtimeVersion;
    QVariantList m_audioSinks;
    QVariantList m_alsaDevices;

    bool m_passthroughEnabled = false;
    bool m_nightModeEnabled = false;
    double m_dialogueBoostDb = 0.0;
    QString m_spatialProfile = QStringLiteral("stereo");
    bool m_loudnormEnabled = false;
    bool m_soxrEnabled = false;
    QString m_selectedSink = QStringLiteral("auto");
    QString m_sofaPath;

    // Custom audiophile DSP overlays (AutoEQ PEQ + REW FIR + CamillaDSP crossover/dither)
    bool m_peqEnabled = false;
    QVector<PeqBand> m_peqBands;
    double m_peqPreampDb = 0.0;
    FirConvolutionSpec m_firSpec;
    bool m_crossoverEnabled = false;
    QString m_crossoverFamily = QStringLiteral("linkwitz-riley");
    int m_crossoverOrder = 4;
    double m_crossoverFreqHz = 80.0;
    bool m_ditherEnabled = false;
    QString m_ditherType = QStringLiteral("lipshitz");
    int m_ditherBits = 24;

    bool m_playbackActive = false;
    bool m_spectrumActive = false;
    bool m_audioSubsystemInitialized = false;
    bool m_initialProbeCompleted = false;
    bool m_activatingRoute = false;

    std::shared_ptr<ProbeWorkerState> m_probeState;
    std::shared_ptr<SafeEmitter<PipeWireController>> m_emitter;
};

} // namespace luma
