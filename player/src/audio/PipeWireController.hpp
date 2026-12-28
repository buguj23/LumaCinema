#pragma once

#include "core/QmlSingletonSupport.hpp"

#include "core/SafeDispatch.hpp"

#include <QObject>
#include <QString>
#include <QVariantList>
#include <array>
#include <atomic>
#include <memory>

class QTimer;

namespace luma {

// Persistent PipeWire 1.6 audio controller:
// - Maintains a lightweight background pw_thread_loop with registry global / global_remove
//   hot-plug listeners so plugging/unplugging headphones or HDMI sinks updates live!
// - On-demand zero-allocation RT PipeWire monitor stream for genuine 16-band audio spectrum,
//   per-channel active topology meters, and momentary LUFS readout (0% overhead when idle!).
// - Automatically reconnects if the PipeWire daemon restarts.
class PipeWireController : public QObject {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(PipeWire)
    Q_PROPERTY(bool available READ available NOTIFY stateChanged)
    Q_PROPERTY(QString runtimeVersion READ runtimeVersion NOTIFY stateChanged)
    Q_PROPERTY(QVariantList audioSinks READ audioSinks NOTIFY stateChanged)
    Q_PROPERTY(bool passthroughEnabled READ passthroughEnabled WRITE setPassthroughEnabled NOTIFY stateChanged)
    Q_PROPERTY(bool nightModeEnabled READ nightModeEnabled WRITE setNightModeEnabled NOTIFY stateChanged)
    Q_PROPERTY(double dialogueBoostDb READ dialogueBoostDb WRITE setDialogueBoostDb NOTIFY stateChanged)
    Q_PROPERTY(QString spatialProfile READ spatialProfile WRITE setSpatialProfile NOTIFY stateChanged)
    Q_PROPERTY(bool loudnormEnabled READ loudnormEnabled WRITE setLoudnormEnabled NOTIFY stateChanged)
    Q_PROPERTY(bool soxrEnabled READ soxrEnabled WRITE setSoxrEnabled NOTIFY stateChanged)
    Q_PROPERTY(QString selectedSink READ selectedSink WRITE setSelectedSink NOTIFY stateChanged)
    Q_PROPERTY(bool sofaHrtfAvailable READ sofaHrtfAvailable CONSTANT)

    // Live PipeWire monitor telemetry (on-demand for MusicStage turntable & Cinema Viewfinder HUD)
    Q_PROPERTY(bool spectrumEnabled READ spectrumEnabled WRITE setSpectrumEnabled NOTIFY spectrumEnabledChanged)
    Q_PROPERTY(bool spectrumActive READ spectrumActive WRITE setSpectrumActive NOTIFY spectrumActiveChanged)
    Q_PROPERTY(QVariantList spectrumBands READ spectrumBands NOTIFY meterUpdated)
    Q_PROPERTY(QVariantList channelLevels READ channelLevels NOTIFY meterUpdated)
    Q_PROPERTY(double momentaryLufs READ momentaryLufs NOTIFY meterUpdated)
    Q_PROPERTY(double peakDbfs READ peakDbfs NOTIFY meterUpdated)

public:
    LUMA_QML_SINGLETON_INSTANCE(PipeWireController)
    static constexpr int kSpectrumBands = 16;
    static constexpr int kMaxMeterChannels = 6;

    explicit PipeWireController(QObject *parent);
    ~PipeWireController() override;

    bool available() const { return m_available; }
    QString runtimeVersion() const { return m_runtimeVersion; }
    QVariantList audioSinks() const { return m_audioSinks; }
    bool passthroughEnabled() const { return m_passthroughEnabled; }
    bool nightModeEnabled() const { return m_nightModeEnabled; }
    double dialogueBoostDb() const { return m_dialogueBoostDb; }
    QString spatialProfile() const { return m_spatialProfile; }
    bool loudnormEnabled() const { return m_loudnormEnabled; }
    bool soxrEnabled() const { return m_soxrEnabled; }
    QString selectedSink() const { return m_selectedSink; }
    bool sofaHrtfAvailable() const;
    static bool hasLavfiFilter(const char *filterName);

    bool spectrumEnabled() const { return m_spectrumEnabled; }
    bool spectrumActive() const { return m_spectrumActive; }
    QVariantList spectrumBands() const { return m_spectrumBands; }
    QVariantList channelLevels() const { return m_channelLevels; }
    double momentaryLufs() const { return m_momentaryLufs; }
    double peakDbfs() const { return m_peakDbfs; }

    void setPassthroughEnabled(bool enabled);
    void setNightModeEnabled(bool enabled);
    void setDialogueBoostDb(double db);
    void setSpatialProfile(const QString &profile);
    void setLoudnormEnabled(bool enabled);
    void setSoxrEnabled(bool enabled);
    void setSelectedSink(const QString &sinkName);
    Q_INVOKABLE void setPlaybackActive(bool active);
    Q_INVOKABLE void setSpectrumEnabled(bool enabled);
    Q_INVOKABLE void setSpectrumActive(bool active);
    Q_INVOKABLE void refreshSinks();

    QString buildMpvAudioFilter() const;
    QString buildMpvSpdifOption() const;
    QString buildMpvResamplerOption() const;

    // Pure ITU-R BS.1770-4 K-weighted momentary loudness reference (exposed for CTest unit verification)
    static double computeBs1770Lufs(const float *interleaved, int frames, int channels, double sampleRate);

signals:
    void stateChanged();
    void audioConfigChanged();
    void selectedSinkChanged(const QString &sinkName);
    void spectrumEnabledChanged();
    void spectrumActiveChanged();
    void meterUpdated();

private:
    struct HotplugImpl;
    void startHotplugLoop();
    void stopHotplugLoop();
    void startMeterStreamLocked();
    void stopMeterStreamLocked();
    void scheduleReconnect();
    void publishMeterFrame();

    std::unique_ptr<HotplugImpl> m_hotplug;
    QTimer *m_reconnectTimer = nullptr;
    QTimer *m_meterTimer = nullptr;

    bool m_available = false;
    QString m_runtimeVersion;
    QVariantList m_audioSinks;
    bool m_passthroughEnabled = false;
    bool m_nightModeEnabled = false;
    double m_dialogueBoostDb = 0.0;
    QString m_spatialProfile = QStringLiteral("stereo");
    bool m_loudnormEnabled = false;
    bool m_soxrEnabled = false;
    QString m_selectedSink = QStringLiteral("auto");
    QString m_sofaPath;
    bool m_playbackActive = false;

    bool m_spectrumEnabled = true;
    bool m_spectrumActive = false;
    QVariantList m_spectrumBands;
    QVariantList m_channelLevels;
    std::array<float, kSpectrumBands> m_smoothBands{};
    std::array<float, kMaxMeterChannels> m_smoothChannels{};
    double m_momentaryLufs = -72.0;
    double m_peakDbfs = -72.0;

    std::shared_ptr<SafeEmitter<PipeWireController>> m_emitter;
};

} // namespace luma
