#pragma once

#include "audio/AlsaDeviceReserver.hpp"
#include "audio/AudioCapabilityProbe.hpp"
#include "audio/AudioMeterTap.hpp"
#include "audio/AudioTypes.hpp"
#include "audio/dsp/AudioDspPipeline.hpp"
#include "audio/dsp/CamillaDspManager.hpp"
#include "platform/CapabilityProbe.hpp"

#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QString>
#include <QTimer>
#include <cstdint>
#include <optional>

namespace luma {

// Dual-Track Audiophile Audio Output Arbiter:
// - Track A: Native PipeWire (`media.role=Music|Movie`, dynamic allowed-rates, IEC958 probe)
// - Track B: ALSA Exclusive (`hw:` / `hdmi:` + D-Bus `org.freedesktop.ReserveDevice1.Audio<N>`
//            with 3s pause auto-release) for Bit-Perfect PCM, DSD Native/DoP, and TrueHD/DTS-HD MA
//            HBR passthrough (avoiding PipeWire's 2ch IEC958 HBR negotiation bug).
// - Sandbox-gated: automatically disables Track B under Flatpak/Snap with explicit diagnostic
//   telemetry (`reserveDeviceState = "blocked-sandbox"`) instead of cryptic EACCES/EBUSY errors.
// - Enforces Atomic Bypass Invariants whenever `sessionMode != StandardPcm`:
//     DSP bypassed, ReplayGain off, unity volume (100%), speed=1.0, meter tap detached,
//     and `display-resample` forbidden in AvSyncArbiter.
class AudioOutputArbiter : public QObject {
    Q_OBJECT

public:
    explicit AudioOutputArbiter(QObject *parent = nullptr);
    ~AudioOutputArbiter() override;

    void setSandboxed(bool sandboxed, const QString &sandboxName = QString());
    void applyEnvironment(const EnvironmentCapabilities &env) {
        setSandboxed(env.isSandboxed(), sandboxKindToString(env.sandboxKind));
        if (env.hasPipeWireSocket && !m_caps.pipewireAvailable) {
            m_caps.pipewireAvailable = true;
        }
    }
    bool isSandboxed() const { return m_sandboxed; }

    void setMpvClientApiVersion(uint32_t packedVersion);
    uint32_t mpvClientApiVersion() const { return m_mpvApiVersion; }

    void setAutoAlsaFallbackOnHbrRisk(bool enabled) { m_autoAlsaOnHbrRisk = enabled; }
    bool autoAlsaFallbackOnHbrRisk() const { return m_autoAlsaOnHbrRisk; }

    // Injects a pre-probed capability snapshot (useful for startup sharing & deterministic unit tests).
    void setCapabilities(const AudioCapabilitySnapshot &snapshot);
    void refreshCapabilities();
    const AudioCapabilitySnapshot &capabilities() const { return m_caps; }

    // Accepts canonical URIs ("auto", "pipewire/<node>", "alsa/hw:...", "alsa/hdmi:...", "pulse/<sink>")
    // or legacy bare PipeWire sink names (automatically normalized to "pipewire/<name>").
    void setSelectedDeviceUri(const QString &uriOrLegacyName);
    QString selectedDeviceUri() const { return m_selectedDeviceUri; }
    static QString normalizeDeviceUri(const QString &raw);

    void setRequestedSessionMode(AudioSessionMode mode);
    AudioSessionMode requestedSessionMode() const { return m_requestedMode; }

    AlsaDeviceReserver *reserver() { return &m_reserver; }
    const AlsaDeviceReserver *reserver() const { return &m_reserver; }
    AudioDspPipeline *dspPipeline() { return &m_dsp; }
    const AudioDspPipeline *dspPipeline() const { return &m_dsp; }
    CamillaDspManager *camillaDsp() { return &m_camilla; }
    const CamillaDspManager *camillaDsp() const { return &m_camilla; }
    AudioMeterTap *meterTap() { return &m_meterTap; }
    const AudioMeterTap *meterTap() const { return &m_meterTap; }

    // Pure deterministic route planner (no side effects — safe for unit tests & --self-test).
    AudioRoutePlan planRoute(const StreamAudioSpec &stream) const;

    // Applies route side effects (ReserveDevice1 acquire/release + AudioMeterTap suppression).
    AudioRoutePlan activateRoute(const StreamAudioSpec &stream);
    void notifyPlaybackState(bool playing);
    void releaseExclusiveResources();

    const AudioRoutePlan &lastRoutePlan() const { return m_lastPlan; }

    // Builds ADR-001 canonical `audio` JSON section.
    AudioPipelineTelemetry buildTelemetry(const StreamAudioSpec &stream,
                                          const DspCompileResult &dspCompiled) const;
    QJsonObject toTelemetryJson(const StreamAudioSpec &stream,
                                const DspCompileResult &dspCompiled) const;

signals:
    void capabilitiesChanged();
    void routeChanged(const luma::AudioRoutePlan &plan);
    void alsaDevicePauseReleased(int cardIndex);
    void alsaDevicePreempted(int cardIndex);

private:
    std::optional<AudioDeviceDescriptor> findDeviceByUri(const QString &uri) const;
    std::optional<AudioDeviceDescriptor> findMatchingAlsaDevice(const AudioDeviceDescriptor &pwSink) const;
    std::optional<AudioDeviceDescriptor> findPreferredAlsaHdmiDevice() const;
    QString buildSpdifOption(AudioSessionMode mode, const StreamAudioSpec &stream) const;
    void applyAlsaFallbackToPipeWire(AudioRoutePlan &plan, const QString &error) const;
    void clearFailedAlsaReservation();
    void startPendingAlsaReservation(uint64_t gen);
    void onCamillaStoppingDrained();
    void onAlsaAcquisitionFinished(int cardIndex, bool acquired, const QString &error);

    AudioCapabilitySnapshot m_caps;
    AlsaDeviceReserver m_reserver;
    AudioDspPipeline m_dsp;
    CamillaDspManager m_camilla;
    AudioMeterTap m_meterTap;

    bool m_sandboxed = false;
    QString m_sandboxName;
    uint32_t m_mpvApiVersion = 0;
    bool m_autoAlsaOnHbrRisk = true;
    QString m_selectedDeviceUri = QStringLiteral("auto");
    AudioSessionMode m_requestedMode = AudioSessionMode::StandardPcm;
    AudioRoutePlan m_lastPlan;

    uint64_t m_routeActivationGen = 0;
    bool m_waitingForCamillaDrain = false;
    bool m_waitingForAlsaAcquire = false;
    AudioRoutePlan m_pendingAlsaPlan;
    QTimer m_camillaDrainFallbackTimer;
    int m_failedAlsaCardIndex = -1;
    QString m_failedAlsaError;
};

} // namespace luma
