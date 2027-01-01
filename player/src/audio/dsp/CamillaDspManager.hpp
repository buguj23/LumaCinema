#pragma once

#include "audio/AudioTypes.hpp"
#include "audio/dsp/AudioDspPipeline.hpp"
#include "audio/dsp/DspConfig.hpp"
#include "audio/dsp/CamillaPipeWireRoute.hpp"

#include <QByteArray>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QTimer>
#include <cstdint>
#include <memory>

class QTcpSocket;

namespace luma {

enum class CamillaCaptureBackend {
    PipeWire,
    AlsaLoopback,
};

struct CamillaBackendConfig {
    CamillaCaptureBackend captureBackend = CamillaCaptureBackend::PipeWire;
    AudioBackendKind playbackBackend = AudioBackendKind::PipeWire;
    QString captureNodeName = QStringLiteral("luma-camilladsp-in");
    QString playbackNodeName = QStringLiteral("luma-camilladsp-out");
    QString playbackTarget;        // PipeWire sink node name (empty = default) OR ALSA device ("hw:CARD=...,DEV=0")
    uint32_t sampleRateHz = 48000;
    uint32_t captureSampleRateHz = 48000;
    uint32_t channels = 2;
    uint32_t chunkSize = 1024;
    uint32_t queueLimit = 2;
    QString alsaFormat = QStringLiteral("S32_LE"); // CamillaDSP v4 underscored ALSA format
    bool enableRateAdjust = false;
};

struct CamillaBinaryProbeResult {
    QString identity;
    QString binaryPath;
    QString versionString;
    QString lastError;
    bool available = false;
};

struct CamillaDspStatus {
    bool available = false;
    QString binaryPath;
    QString versionString;
    bool running = false;
    bool active = false;
    bool suspendedForBypass = false;
    bool wsConnected = false;
    quint16 wsPort = 0;
    QString configPath;
    QString captureNodeName = QStringLiteral("luma-camilladsp-in");
    double computedGroupDelayMs = 0.0;
    double processingLoadPct = 0.0;
    int bufferLevelFrames = 0;
    QString stateString = QStringLiteral("inactive");
    QString lastError;
    QString routeSource;
    QString routeTarget;
    bool routeTargetAvailable = false;
    qint64 sidecarPid = 0;
    uint64_t liveReloadCount = 0;

    QJsonObject toJson() const {
        return QJsonObject{
            {QStringLiteral("available"), available},
            {QStringLiteral("binaryPath"), binaryPath},
            {QStringLiteral("version"), versionString},
            {QStringLiteral("running"), running},
            {QStringLiteral("active"), active},
            {QStringLiteral("suspendedForBypass"), suspendedForBypass},
            {QStringLiteral("wsConnected"), wsConnected},
            {QStringLiteral("wsPort"), static_cast<int>(wsPort)},
            {QStringLiteral("configPath"), configPath},
            {QStringLiteral("captureNodeName"), captureNodeName},
            {QStringLiteral("latencyMs"), computedGroupDelayMs},
            {QStringLiteral("processingLoadPct"), processingLoadPct},
            {QStringLiteral("bufferLevelFrames"), bufferLevelFrames},
            {QStringLiteral("state"), stateString},
            {QStringLiteral("lastError"), lastError},
            {QStringLiteral("routeSource"), routeSource},
            {QStringLiteral("routeTarget"), routeTarget},
            {QStringLiteral("routeTargetAvailable"), routeTargetAvailable},
            {QStringLiteral("pid"), sidecarPid},
            {QStringLiteral("liveReloadCount"), static_cast<qint64>(liveReloadCount)},
        };
    }
};

// Built-in managed CamillaDSP v3/v4 sidecar controller implementing IExternalDspBridge (ADR-002):
// - Binary discovery: bundled `<libexec>/lumacinema/luma-camilladsp` / `<appdir>/camilladsp`
//   -> system `camilladsp` in `$PATH` (cleanly reports available=false and lets LumaCinema fall
//   back to in-graph `lavfi` DSP when absent).
// - Deterministic CamillaDSP v3/v4 YAML compiler (10+ band PEQ, 65k-131k tap REW `.wav` FIR,
//   headphone crossfeed matrix, SoXR/Rubato resampler, auto preamp headroom, true peak limiter).
// - Managed QProcess sidecar on an ephemeral 127.0.0.1 loopback WebSocket port with strict RAII
//   cleanup (zero orphan processes, 0600 private runtime YAML).
// - Lightweight RFC 6455 WebSocket telemetry client over QTcpSocket (zero Qt6::WebSockets dep!).
// - Exact deterministic group-delay calculation (`chunksize * queuelimit / fs + firPeakSample / fs`)
//   reported to AvSyncArbiter as `externalDspLatencyMs`.
// - Atomic bypass suspension whenever AudioOutputArbiter enters Bit-Perfect / HBR / DSD modes.
class CamillaDspManager : public QObject, public IExternalDspBridge {
    Q_OBJECT

public:
    explicit CamillaDspManager(QObject *parent = nullptr);
    ~CamillaDspManager() override;

    // --- Discovery ---
    static QString discoverBinaryPath(const QString &appDirOverride = QString());
    static CamillaBinaryProbeResult probeBinarySnapshot(const QString &appDirOverride = QString(),
                                                        const QString &previousIdentity = QString(),
                                                        bool *unchangedOut = nullptr);
    bool applyBinaryProbeResult(const CamillaBinaryProbeResult &result);
    bool probeBinary(const QString &appDirOverride = QString());

    void setEnabled(bool enabled);
    bool isEnabled() const { return m_enabled; }
    bool isAvailable() const { return m_status.available; }
    bool isBinaryProbeInFlight() const { return m_probeProc != nullptr; }
    bool hasStoppingProcesses() const { return !m_stoppingProcs.isEmpty(); }
    QString binaryPath() const { return m_status.binaryPath; }
    QString configPath() const { return m_status.configPath; }
    QString captureNodeName() const { return m_status.captureNodeName; }
    QString restoredDeviceUri() const { return m_status.routeTargetAvailable ? m_lastBackend.playbackTarget : QStringLiteral("auto"); }
    const CamillaDspStatus &status() const { return m_status; }

    // --- Pure deterministic YAML & latency calculators (unit-testable without camilladsp binary!) ---
    static QString generateConfigYaml(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend);
    static double computeGroupDelayMs(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend);
    static uint32_t effectivePlaybackChannels(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend);
    static QString buildStructuralDeviceKey(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend);
    static QString buildDspPipelineKey(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend);
    static bool isPreampOnlyDiff(const DspConfigSnapshot &a, const DspConfigSnapshot &b);
    static QString escapeYamlSingleQuoted(const QString &raw);
    static QString normalizeAlsaFormatV4(const QString &raw);

    // --- Managed Sidecar Lifecycle ---
    // Writes YAML atomically (0600) and starts or hot-reloads the managed camilladsp process.
    bool applyAndStart(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend);
    // Sends a live CamillaDSP SetVolume command over the active loopback WebSocket.
    bool setLiveVolume(double volumeDb);
    // Suspends (stops) the sidecar atomically during Bit-Perfect / HBR / DSD modes so it never
    // injects noise or holds ALSA hardware locks.
    void setBypassSuspended(bool suspended);
    void setPlaybackActive(bool active);
    bool isPlaybackActive() const { return m_playbackActive; }
    void setTelemetryUiActive(bool active);
    bool isTelemetryUiActive() const { return m_telemetryUiActive; }
    void stop(bool waitSynchronously = false);

    // --- IExternalDspBridge implementation ---
    QString name() const override { return QStringLiteral("camilladsp"); }
    bool isConnected() const override { return m_status.running && m_status.wsConnected; }
    bool isActive() const override { return m_enabled && m_status.available && m_status.active && m_status.wsConnected && !m_status.suspendedForBypass; }
    double reportedLatencyMs() const override { return isActive() ? m_status.computedGroupDelayMs : 0.0; }
    QJsonObject toJson() const override { return m_status.toJson(); }

    // Returns a non-owning shared_ptr view safe to pass to AudioDspPipeline::setExternalBridge().
    std::shared_ptr<IExternalDspBridge> asExternalBridge();

    // RFC 6455 & CamillaDSP WebSocket command helpers (exposed for unit tests)
    static QByteArray buildWebSocketTextFrame(const QByteArray &payload, const uint8_t maskKey[4]);
    static bool tryParseWebSocketFrame(QByteArray &inBuffer, uint8_t *opcodeOut, QByteArray *payloadOut);
    static QByteArray buildSetConfigCommand(const QString &yaml);
    static QByteArray buildSetVolumeCommand(double volumeDb);
    void handleWsTextMessage(const QByteArray &msg);

    // Lightweight timer/route/WS test hooks for deterministic unit tests without PipeWire or camilladsp binary
    bool isRouteTimerActiveForTest() const { return m_routeTimer && m_routeTimer->isActive(); }
    bool isPollTimerActiveForTest() const { return m_pollTimer && m_pollTimer->isActive(); }
    void setPollIntervalForTest(int intervalMs);
    void armRouteForTest(bool wsConnected);
    void applyRouteStateForTest(const CamillaRouteState &route);
    void notifyRouteTopologyChangedForTest(const CamillaRouteState &route);
    void connectWsToPortForTest(quint16 port);
    void attachRunningProcessForTest(QProcess *proc, const QString &configPath = QString());
    void attachStoppingProcessForTest(QProcess *proc, const QString &configPath = QString());

signals:
    void statusChanged(const luma::CamillaDspStatus &status);
    void latencyChanged(double latencyMs);
    void processError(const QString &error);
    void binaryProbeFinished(bool available);
    void stoppingProcessesDrained();

private:
    static QString computeBinaryIdentity(const QString &binPath);
    static CamillaBinaryProbeResult parseHelpOutput(const QString &binPath,
                                                    const QString &identity,
                                                    const QByteArray &stdoutData);
    void cancelInFlightProbe();
    void finishAsyncProbe(uint64_t gen, const CamillaBinaryProbeResult &result);
    void onProbeTimeout(uint64_t gen);
    void scheduleStoppingProcessCleanup(QProcess *proc, const QString &configPath, bool sendTerminate);
    static quint16 pickEphemeralLoopbackPort();
    static bool writePrivateFile0600(const QString &path, const QByteArray &data);
    void cleanupConfigFile();
    bool sendLiveConfigReload(const QString &yaml,
                              const QString &fullKey,
                              const QString &structuralKey,
                              const QString &pipelineKey,
                              const DspConfigSnapshot &dsp,
                              double delayMs,
                              bool delayChanged);
    void flushPendingLiveReload();
    void scheduleControlledRestartFallback();
    void startWebSocketConnect();
    void resetWebSocket();
    void sendWebSocketJson(const QByteArray &jsonText);
    void onWsConnected();
    void onWsReadyRead();
    void pollRoute();
    void applyRoutePollResult(const CamillaRouteState &route, bool requireRunningProc);
    void onRouteTopologyChanged();
    bool shouldPollTelemetry() const;
    void syncPollTimer(bool pollImmediatelyOnStart = true);
    void pollTelemetry();
    void emitStatus();

    bool m_enabled = false;
    bool m_playbackActive = false;
    bool m_telemetryUiActive = false;
    CamillaDspStatus m_status;
    DspConfigSnapshot m_lastDsp;
    CamillaBackendConfig m_lastBackend;
    bool m_hasLastConfig = false;

    struct StoppingProcess {
        QPointer<QProcess> proc;
        QString configPath;
    };

    QProcess *m_proc = nullptr;
    QProcess *m_probeProc = nullptr;
    QTimer *m_probeTimeoutTimer = nullptr;
    QString m_inFlightProbeIdentity;
    QString m_inFlightProbeBinary;
    uint64_t m_probeGen = 0;
    bool m_pendingApplyAfterProbe = false;
    DspConfigSnapshot m_pendingProbeDsp;
    CamillaBackendConfig m_pendingProbeBackend;
    QList<StoppingProcess> m_stoppingProcs;
    QTcpSocket *m_ws = nullptr;
    bool m_wsHandshakeDone = false;
    QByteArray m_wsReadBuf;
    QString m_wsExpectedAccept;
    QTimer *m_wsRetryTimer = nullptr;
    QTimer *m_pollTimer = nullptr;
    QTimer *m_routeTimer = nullptr;
    QTimer *m_liveReloadTimer = nullptr;
    QElapsedTimer m_routeElapsed;
    QElapsedTimer m_lastLiveReloadElapsed;
    CamillaPipeWireRoute m_route;
    QString m_nodePrefix;
    QString m_runningYaml;
    QString m_runningStructuralKey;
    QString m_runningPipelineKey;
    DspConfigSnapshot m_runningDsp;
    bool m_hasRunningDsp = false;
    QString m_failedYaml;
    QString m_probeIdentity;
    uint64_t m_launchGen = 0;

    bool m_hasPendingLiveReload = false;
    QString m_pendingLiveYaml;
    QString m_pendingLiveFullKey;
    QString m_pendingLiveStructuralKey;
    QString m_pendingLivePipelineKey;
    DspConfigSnapshot m_pendingLiveDsp;
    double m_pendingLiveDelayMs = 0.0;
    bool m_pendingLiveReloadAck = false;
    bool m_liveReloadFallbackAttempted = false;
    bool m_forceRestartNextApply = false;
    bool m_pendingRestartFallback = false;
};

} // namespace luma
