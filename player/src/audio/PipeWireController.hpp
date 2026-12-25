#pragma once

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
    Q_PROPERTY(bool available READ available NOTIFY stateChanged)
    Q_PROPERTY(QString runtimeVersion READ runtimeVersion NOTIFY stateChanged)
    Q_PROPERTY(QVariantList audioSinks READ audioSinks NOTIFY stateChanged)
    Q_PROPERTY(bool passthroughEnabled READ passthroughEnabled WRITE setPassthroughEnabled NOTIFY stateChanged)
    Q_PROPERTY(bool nightModeEnabled READ nightModeEnabled WRITE setNightModeEnabled NOTIFY stateChanged)
    Q_PROPERTY(double dialogueBoostDb READ dialogueBoostDb WRITE setDialogueBoostDb NOTIFY stateChanged)
    Q_PROPERTY(QString spatialProfile READ spatialProfile WRITE setSpatialProfile NOTIFY stateChanged)

    // Live PipeWire monitor telemetry (on-demand for MusicStage turntable & Cinema Viewfinder HUD)
    Q_PROPERTY(bool spectrumActive READ spectrumActive WRITE setSpectrumActive NOTIFY spectrumActiveChanged)
    Q_PROPERTY(QVariantList spectrumBands READ spectrumBands NOTIFY meterUpdated)
    Q_PROPERTY(QVariantList channelLevels READ channelLevels NOTIFY meterUpdated)
    Q_PROPERTY(double momentaryLufs READ momentaryLufs NOTIFY meterUpdated)
    Q_PROPERTY(double peakDbfs READ peakDbfs NOTIFY meterUpdated)

public:
    static constexpr int kSpectrumBands = 16;
    static constexpr int kMaxMeterChannels = 6;

    explicit PipeWireController(QObject *parent = nullptr);
    ~PipeWireController() override;

    bool available() const { return m_available; }
    QString runtimeVersion() const { return m_runtimeVersion; }
    QVariantList audioSinks() const { return m_audioSinks; }
    bool passthroughEnabled() const { return m_passthroughEnabled; }
    bool nightModeEnabled() const { return m_nightModeEnabled; }
    double dialogueBoostDb() const { return m_dialogueBoostDb; }
    QString spatialProfile() const { return m_spatialProfile; }

    bool spectrumActive() const { return m_spectrumActive; }
    QVariantList spectrumBands() const { return m_spectrumBands; }
    QVariantList channelLevels() const { return m_channelLevels; }
    double momentaryLufs() const { return m_momentaryLufs; }
    double peakDbfs() const { return m_peakDbfs; }

    void setPassthroughEnabled(bool enabled);
    void setNightModeEnabled(bool enabled);
    void setDialogueBoostDb(double db);
    void setSpatialProfile(const QString &profile);
    Q_INVOKABLE void setSpectrumActive(bool active);
    Q_INVOKABLE void refreshSinks();

    QString buildMpvAudioFilter() const;
    QString buildMpvSpdifOption() const;

signals:
    void stateChanged();
    void audioConfigChanged();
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

    bool m_spectrumActive = false;
    QVariantList m_spectrumBands;
    QVariantList m_channelLevels;
    std::array<float, kSpectrumBands> m_smoothBands{};
    std::array<float, kMaxMeterChannels> m_smoothChannels{};
    double m_momentaryLufs = -60.0;
    double m_peakDbfs = -60.0;

    std::shared_ptr<SafeEmitter<PipeWireController>> m_emitter;
};

} // namespace luma
