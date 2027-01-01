#include "audio/AudioOutputArbiter.hpp"

#include <algorithm>

namespace luma {

namespace {
constexpr uint32_t kMpvApiVersion26 = (2u << 16) | 6u; // mpv 0.42+ (`audio-spdif=dsd`)
}

AudioOutputArbiter::AudioOutputArbiter(QObject *parent)
    : QObject(parent),
      m_reserver(this),
      m_camilla(this),
      m_meterTap(this) {
    m_dsp.setExternalBridge(m_camilla.asExternalBridge());
    connect(&m_reserver, &AlsaDeviceReserver::releaseForPauseRequested,
            this, &AudioOutputArbiter::alsaDevicePauseReleased);
    connect(&m_reserver, &AlsaDeviceReserver::releasedExternally,
            this, [this](int cardIndex, int32_t /*prio*/) {
                emit alsaDevicePreempted(cardIndex);
            });
    connect(&m_reserver, &AlsaDeviceReserver::acquisitionFinished,
            this, &AudioOutputArbiter::onAlsaAcquisitionFinished);
    connect(&m_camilla, &CamillaDspManager::stoppingProcessesDrained,
            this, &AudioOutputArbiter::onCamillaStoppingDrained);

    m_camillaDrainFallbackTimer.setSingleShot(true);
    m_camillaDrainFallbackTimer.setInterval(950);
    connect(&m_camillaDrainFallbackTimer, &QTimer::timeout,
            this, &AudioOutputArbiter::onCamillaStoppingDrained);
}

AudioOutputArbiter::~AudioOutputArbiter() {
    releaseExclusiveResources();
}

void AudioOutputArbiter::setSandboxed(bool sandboxed, const QString &sandboxName) {
    m_sandboxed = sandboxed;
    m_sandboxName = sandboxName;
    clearFailedAlsaReservation();
    m_reserver.setSandboxed(sandboxed);
}

void AudioOutputArbiter::setMpvClientApiVersion(uint32_t packedVersion) {
    m_mpvApiVersion = packedVersion;
}

void AudioOutputArbiter::setCapabilities(const AudioCapabilitySnapshot &snapshot) {
    m_caps = snapshot;
    clearFailedAlsaReservation();
    if (m_mpvApiVersion == 0 && snapshot.mpvClientApiVersion > 0) {
        m_mpvApiVersion = snapshot.mpvClientApiVersion;
    }
    emit capabilitiesChanged();
}

void AudioOutputArbiter::refreshCapabilities() {
    m_camilla.probeBinary();
    AudioCapabilitySnapshot snap = AudioCapabilityProbe::probeAll(m_sandboxed);
    setCapabilities(snap);
}

QString AudioOutputArbiter::normalizeDeviceUri(const QString &raw) {
    const QString t = raw.trimmed();
    if (t.isEmpty() || t.compare(QStringLiteral("auto"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("auto");
    }
    if (t.startsWith(QStringLiteral("pipewire/"))
        || t.startsWith(QStringLiteral("alsa/"))
        || t.startsWith(QStringLiteral("pulse/"))
        || t.startsWith(QStringLiteral("null"))) {
        return t;
    }
    // Backward compatibility with legacy settings storing bare PipeWire node names
    return QStringLiteral("pipewire/") + t;
}

void AudioOutputArbiter::setSelectedDeviceUri(const QString &uriOrLegacyName) {
    const QString norm = normalizeDeviceUri(uriOrLegacyName);
    if (m_selectedDeviceUri != norm) {
        m_selectedDeviceUri = norm;
        clearFailedAlsaReservation();
    }
}

void AudioOutputArbiter::setRequestedSessionMode(AudioSessionMode mode) {
    if (m_requestedMode != mode) {
        m_requestedMode = mode;
        clearFailedAlsaReservation();
    }
}

std::optional<AudioDeviceDescriptor> AudioOutputArbiter::findDeviceByUri(const QString &uri) const {
    for (const auto &d : m_caps.pipewireSinks) {
        if (d.uri == uri || d.nodeName == uri) return d;
    }
    for (const auto &d : m_caps.alsaDevices) {
        if (d.uri == uri || d.nodeName == uri) return d;
    }
    return std::nullopt;
}

std::optional<AudioDeviceDescriptor> AudioOutputArbiter::findMatchingAlsaDevice(const AudioDeviceDescriptor &pwSink) const {
    if (pwSink.alsaCardIndex < 0) return std::nullopt;
    for (const auto &d : m_caps.alsaDevices) {
        if (d.alsaCardIndex == pwSink.alsaCardIndex
            && (pwSink.alsaDeviceIndex < 0 || d.alsaDeviceIndex == pwSink.alsaDeviceIndex)) {
            return d;
        }
    }
    for (const auto &d : m_caps.alsaDevices) {
        if (d.alsaCardIndex == pwSink.alsaCardIndex && d.isHdmi == pwSink.isHdmi) {
            return d;
        }
    }
    return std::nullopt;
}

std::optional<AudioDeviceDescriptor> AudioOutputArbiter::findPreferredAlsaHdmiDevice() const {
    for (const auto &d : m_caps.alsaDevices) {
        if (d.isHdmi) return d;
    }
    return std::nullopt;
}

QString AudioOutputArbiter::buildSpdifOption(AudioSessionMode mode, const StreamAudioSpec &stream) const {
    const bool supportsDsd = (m_mpvApiVersion == 0)
                                 ? m_caps.supportsMpvDsdDoP()
                                 : (m_mpvApiVersion >= kMpvApiVersion26);

    if (mode == AudioSessionMode::DsdDoP) {
        return supportsDsd ? QStringLiteral("dsd") : QString();
    }
    if (mode == AudioSessionMode::BitstreamPassthrough) {
        QStringList codecs{
            QStringLiteral("ac3"),
            QStringLiteral("eac3"),
            QStringLiteral("dts"),
            QStringLiteral("dts-hd"),
            QStringLiteral("truehd"),
        };
        if (supportsDsd && stream.isDsd) {
            codecs << QStringLiteral("dsd");
        }
        return codecs.join(QLatin1Char(','));
    }
    return {};
}

AudioRoutePlan AudioOutputArbiter::planRoute(const StreamAudioSpec &stream) const {
    AudioRoutePlan plan;
    plan.requestedMode = m_requestedMode;
    plan.effectiveMode = m_requestedMode;
    plan.mpvMediaRole = stream.isAudioOnly ? QStringLiteral("Music") : QStringLiteral("Movie");
    plan.effectiveOutSampleRateHz = (stream.sampleRateHz >= 8000u) ? stream.sampleRateHz : 48000u;

    const bool explicitAlsa = m_selectedDeviceUri.startsWith(QStringLiteral("alsa/"));
    const bool explicitPulse = m_selectedDeviceUri.startsWith(QStringLiteral("pulse/"));
    const auto matchedDev = (m_selectedDeviceUri != QStringLiteral("auto"))
                                ? findDeviceByUri(m_selectedDeviceUri)
                                : std::nullopt;

    // 1. Sandbox gate: ALSA exclusive raw /dev/snd access is blocked inside Flatpak/Snap
    if (explicitAlsa && m_sandboxed) {
        plan.backend = m_caps.pipewireAvailable ? AudioBackendKind::PipeWire : AudioBackendKind::PulseFallback;
        plan.deviceUri = QStringLiteral("auto");
        plan.mpvAo = m_caps.pipewireAvailable ? QStringLiteral("pipewire,pulse") : QStringLiteral("pulse,null");
        plan.mpvAudioDevice = QStringLiteral("auto");
        plan.fallbackUsed = true;
        plan.diagnosticReason = QStringLiteral(
            "ALSA exclusive blocked inside %1 sandbox; fell back to PipeWire native")
                                    .arg(m_sandboxName.isEmpty() ? QStringLiteral("container") : m_sandboxName);
    } else if (explicitAlsa) {
        plan.backend = AudioBackendKind::AlsaExclusive;
        plan.deviceUri = m_selectedDeviceUri;
        plan.mpvAo = QStringLiteral("alsa");
        plan.mpvAudioDevice = m_selectedDeviceUri;
        plan.mpvAudioExclusive = true;
        plan.requiresAlsaReservation = true;
        if (matchedDev.has_value()) {
            plan.alsaCardIndex = matchedDev->alsaCardIndex;
            plan.alsaReserveDeviceName = matchedDev->nodeName;
        }
    } else if (explicitPulse || (!m_caps.pipewireAvailable && m_caps.pulseFallbackAvailable)) {
        plan.backend = AudioBackendKind::PulseFallback;
        plan.deviceUri = explicitPulse ? m_selectedDeviceUri : QStringLiteral("auto");
        plan.mpvAo = QStringLiteral("pulse,alsa");
        plan.mpvAudioDevice = plan.deviceUri;
    } else if (m_caps.pipewireAvailable) {
        plan.backend = AudioBackendKind::PipeWire;
        plan.deviceUri = m_selectedDeviceUri;
        plan.mpvAo = QStringLiteral("pipewire,pulse,alsa");
        plan.mpvAudioDevice = m_selectedDeviceUri;
    } else if (m_caps.alsaAvailable && !m_sandboxed) {
        plan.backend = AudioBackendKind::AlsaExclusive;
        plan.deviceUri = m_caps.alsaDevices.first().uri;
        plan.mpvAo = QStringLiteral("alsa");
        plan.mpvAudioDevice = plan.deviceUri;
        plan.mpvAudioExclusive = true;
        plan.requiresAlsaReservation = true;
        plan.alsaCardIndex = m_caps.alsaDevices.first().alsaCardIndex;
        plan.alsaReserveDeviceName = m_caps.alsaDevices.first().nodeName;
        plan.fallbackUsed = true;
        plan.diagnosticReason = QStringLiteral("PipeWire unavailable; using direct ALSA hardware output");
    } else {
        plan.backend = AudioBackendKind::Null;
        plan.deviceUri = QStringLiteral("null");
        plan.mpvAo = QStringLiteral("null");
        plan.mpvAudioDevice = QStringLiteral("auto");
        plan.fallbackUsed = true;
        plan.diagnosticReason = QStringLiteral("No active audio daemon or ALSA hardware detected; null output");
    }

    // 2. Detect PipeWire 2ch HDMI HBR negotiation hazard for TrueHD / DTS-HD MA
    const bool isHbrStream = stream.isHbrBitstream || StreamAudioSpec::isCodecHbr(stream.codec);
    if (plan.backend == AudioBackendKind::PipeWire) {
        std::optional<AudioDeviceDescriptor> pwTarget = matchedDev;
        if (!pwTarget.has_value() && !m_caps.pipewireSinks.isEmpty()) {
            // Inspect any HDMI sink when on "auto"
            for (const auto &s : m_caps.pipewireSinks) {
                if (s.isHdmi) {
                    pwTarget = s;
                    break;
                }
            }
        }
        if (pwTarget.has_value()) {
            plan.hbr2chRiskDetected = pwTarget->hbr2chRiskDetected;
        }
        if (plan.effectiveMode == AudioSessionMode::BitstreamPassthrough && isHbrStream && plan.hbr2chRiskDetected) {
            if (!m_sandboxed && m_autoAlsaOnHbrRisk) {
                const auto alsaMatch = pwTarget.has_value()
                                           ? findMatchingAlsaDevice(*pwTarget)
                                           : findPreferredAlsaHdmiDevice();
                if (alsaMatch.has_value()) {
                    plan.backend = AudioBackendKind::AlsaExclusive;
                    plan.deviceUri = alsaMatch->uri;
                    plan.mpvAo = QStringLiteral("alsa");
                    plan.mpvAudioDevice = alsaMatch->uri;
                    plan.mpvAudioExclusive = true;
                    plan.requiresAlsaReservation = true;
                    plan.alsaCardIndex = alsaMatch->alsaCardIndex;
                    plan.alsaReserveDeviceName = alsaMatch->nodeName;
                    plan.fallbackUsed = true;
                    plan.diagnosticReason = QStringLiteral(
                        "PipeWire HDMI sink flagged 2ch HBR risk; auto-routed TrueHD/DTS-HD MA to ALSA Exclusive + ReserveDevice1");
                }
            } else if (m_sandboxed) {
                plan.diagnosticReason = QStringLiteral(
                    "PipeWire HDMI sink lacks 8ch/HBR profile and ALSA Exclusive is blocked by sandbox; switch sink to Digital Surround 7.1 / Pro Audio");
            }
        }
    }

    // 3. Validate DSD modes against mpv API version & backend capability
    if (plan.effectiveMode == AudioSessionMode::DsdNative) {
        if (plan.backend != AudioBackendKind::AlsaExclusive || m_sandboxed) {
            // Graceful demotion: DSD Native requires raw ALSA -> try DoP if mpv >= 0.42, else high-precision PCM
            const QString dopOpt = buildSpdifOption(AudioSessionMode::DsdDoP, stream);
            if (!dopOpt.isEmpty()) {
                plan.effectiveMode = AudioSessionMode::DsdDoP;
                plan.fallbackUsed = true;
                plan.diagnosticReason = QStringLiteral("Native DSD requires ALSA Exclusive; using DSD-over-PCM (DoP)");
            } else {
                plan.effectiveMode = AudioSessionMode::BitPerfectPcm;
                plan.fallbackUsed = true;
                plan.diagnosticReason = QStringLiteral("Native DSD/DoP unsupported by current backend/libmpv; using Bit-Perfect PCM decode");
            }
        }
    } else if (plan.effectiveMode == AudioSessionMode::DsdDoP) {
        if (buildSpdifOption(AudioSessionMode::DsdDoP, stream).isEmpty()) {
            plan.effectiveMode = AudioSessionMode::BitPerfectPcm;
            plan.fallbackUsed = true;
            plan.diagnosticReason = QStringLiteral("libmpv < 2.6 (mpv 0.42) lacks audio-spdif=dsd; using Bit-Perfect PCM decode");
        }
    }

    // 4. Populate passthrough option string
    plan.mpvSpdif = buildSpdifOption(plan.effectiveMode, stream);
    if (!plan.mpvSpdif.isEmpty()) {
        plan.passthroughCodecs = plan.mpvSpdif.split(QLatin1Char(','), Qt::SkipEmptyParts);
    }

    // 5. Enforce Atomic Bypass Invariants whenever non-standard-PCM audiophile/passthrough mode is active!
    if (audioSessionModeRequiresBypass(plan.effectiveMode)) {
        plan.bypassDsp = true;
        plan.lockUnityVolume = true;
        plan.lockSpeedUnity = true;
        plan.suppressMeterTap = true;
        plan.forbidDisplayResample = true;
        plan.camillaDspUsed = false;
        if (plan.backend == AudioBackendKind::PipeWire) {
            // PipeWire exclusive / rate-following hint when supported
            plan.mpvAudioExclusive = (plan.effectiveMode == AudioSessionMode::BitPerfectPcm
                                      || plan.effectiveMode == AudioSessionMode::BitstreamPassthrough);
        }
    } else if (m_camilla.isEnabled() && m_camilla.isAvailable()
               && plan.backend == AudioBackendKind::PipeWire) {
        // ADR-002: Route StandardPcm through managed CamillaDSP PipeWire capture node
        plan.camillaDspUsed = true;
        plan.camillaCaptureNode = m_camilla.captureNodeName();
    }

    return plan;
}

void AudioOutputArbiter::applyAlsaFallbackToPipeWire(AudioRoutePlan &plan, const QString &error) const {
    if (!m_caps.pipewireAvailable) {
        return;
    }
    plan.backend = AudioBackendKind::PipeWire;
    plan.mpvAo = QStringLiteral("pipewire,pulse");
    plan.mpvAudioDevice = QStringLiteral("auto");
    plan.deviceUri = QStringLiteral("auto");
    plan.mpvAudioExclusive = false;
    plan.requiresAlsaReservation = false;
    plan.fallbackUsed = true;
    plan.diagnosticReason = QStringLiteral("ALSA ReserveDevice1 failed (%1); fell back to PipeWire")
                                .arg(error.isEmpty() ? m_reserver.lastError() : error);
}

void AudioOutputArbiter::clearFailedAlsaReservation() {
    m_failedAlsaCardIndex = -1;
    m_failedAlsaError.clear();
}

void AudioOutputArbiter::startPendingAlsaReservation(uint64_t gen) {
    if (gen != m_routeActivationGen) {
        return;
    }
    AudioRoutePlan plan = m_pendingAlsaPlan;
    const bool initiated = m_reserver.acquire(plan.alsaCardIndex, plan.alsaReserveDeviceName);
    if (!initiated) {
        const QString err = m_reserver.lastError();
        m_failedAlsaCardIndex = plan.alsaCardIndex;
        m_failedAlsaError = err;
        applyAlsaFallbackToPipeWire(plan, err);
        m_lastPlan = plan;
        emit routeChanged(plan);
        return;
    }
    if (m_reserver.state() == ReserveDeviceState::Acquired) {
        clearFailedAlsaReservation();
        m_lastPlan = plan;
        emit routeChanged(plan);
        return;
    }
    // Async acquisition in flight; onAlsaAcquisitionFinished will settle m_lastPlan and emit routeChanged.
    m_waitingForAlsaAcquire = true;
    m_lastPlan = plan;
}

void AudioOutputArbiter::onCamillaStoppingDrained() {
    if (!m_waitingForCamillaDrain) {
        return;
    }
    m_waitingForCamillaDrain = false;
    m_camillaDrainFallbackTimer.stop();
    startPendingAlsaReservation(m_routeActivationGen);
}

void AudioOutputArbiter::onAlsaAcquisitionFinished(int cardIndex, bool acquired, const QString &error) {
    if (m_waitingForAlsaAcquire) {
        if (m_pendingAlsaPlan.alsaCardIndex != cardIndex && cardIndex >= 0) {
            return;
        }
        m_waitingForAlsaAcquire = false;
        AudioRoutePlan settled = m_pendingAlsaPlan;
        if (!acquired) {
            m_failedAlsaCardIndex = settled.alsaCardIndex;
            m_failedAlsaError = error.isEmpty() ? m_reserver.lastError() : error;
            applyAlsaFallbackToPipeWire(settled, m_failedAlsaError);
        } else {
            clearFailedAlsaReservation();
        }
        m_lastPlan = settled;
        emit routeChanged(settled);
        return;
    }

    // Also handle async re-acquisition initiated by notifyPlaybackState(true) from ReleasedOnPause
    if (m_lastPlan.requiresAlsaReservation && m_lastPlan.alsaCardIndex == cardIndex) {
        AudioRoutePlan settled = m_lastPlan;
        if (!acquired) {
            m_failedAlsaCardIndex = settled.alsaCardIndex;
            m_failedAlsaError = error.isEmpty() ? m_reserver.lastError() : error;
            applyAlsaFallbackToPipeWire(settled, m_failedAlsaError);
        } else {
            clearFailedAlsaReservation();
        }
        m_lastPlan = settled;
        emit routeChanged(settled);
    }
}

AudioRoutePlan AudioOutputArbiter::activateRoute(const StreamAudioSpec &stream) {
    const uint64_t gen = ++m_routeActivationGen;
    m_waitingForCamillaDrain = false;
    m_waitingForAlsaAcquire = false;
    m_camillaDrainFallbackTimer.stop();

    AudioRoutePlan plan = planRoute(stream);

    // Suppress PipeWire monitor stream whenever bypassing DSP or using ALSA exclusive
    m_meterTap.setSuppressed(plan.suppressMeterTap || plan.backend == AudioBackendKind::AlsaExclusive);

    // ADR-002 Atomic Bypass & Handoff: suspend/stop CamillaDSP BEFORE acquiring ALSA ReserveDevice1
    // so CamillaDSP never outputs static bursts or contends for the ALSA sound card!
    if (plan.bypassDsp) {
        m_camilla.setBypassSuspended(true);
    } else if (plan.camillaDspUsed) {
        m_camilla.setBypassSuspended(false);
        CamillaBackendConfig camCfg;
        camCfg.captureBackend = CamillaCaptureBackend::PipeWire;
        camCfg.playbackBackend = AudioBackendKind::PipeWire;
        camCfg.captureNodeName = plan.camillaCaptureNode;
        camCfg.playbackTarget = m_selectedDeviceUri;
        camCfg.sampleRateHz = plan.effectiveOutSampleRateHz;
        camCfg.captureSampleRateHz = (stream.sampleRateHz >= 8000u) ? stream.sampleRateHz : 48000u;
        camCfg.channels = std::clamp<uint32_t>(stream.channels ? stream.channels : 2u, 1u, 8u);
        const auto dspCfg = m_dsp.currentConfig();
        if (!dspCfg || !m_camilla.applyAndStart(*dspCfg, camCfg)) {
            // Clean fallback to direct PipeWire + in-graph lavfi DSP if sidecar fails to start
            plan.camillaDspUsed = false;
            plan.mpvAudioDevice = m_camilla.restoredDeviceUri();
            plan.fallbackUsed = true;
            plan.diagnosticReason = QStringLiteral("CamillaDSP unavailable/failed; fell back to in-graph lavfi DSP");
        } else if (m_camilla.isActive()) {
            plan.camillaCaptureNode = m_camilla.captureNodeName();
            plan.mpvAudioDevice = QStringLiteral("pipewire/") + plan.camillaCaptureNode;
        } else {
            plan.camillaDspUsed = false;
            plan.diagnosticReason = QStringLiteral("Confirming DSP links; retaining original output and in-graph DSP");
        }
    } else {
        m_camilla.setBypassSuspended(false);
        m_camilla.stop(false);
    }

    if (plan.requiresAlsaReservation && plan.alsaCardIndex >= 0) {
        // Avoid re-triggering D-Bus reservation loop when re-evaluating immediately after a fallback
        if (m_failedAlsaCardIndex == plan.alsaCardIndex && m_caps.pipewireAvailable) {
            applyAlsaFallbackToPipeWire(plan, m_failedAlsaError);
            m_lastPlan = plan;
            emit routeChanged(plan);
            return plan;
        }

        m_pendingAlsaPlan = plan;
        if (m_camilla.hasStoppingProcesses()) {
            // Defer ALSA ReserveDevice1 until CamillaDSP child processes exit or the 900 ms kill timer finishes
            m_waitingForCamillaDrain = true;
            m_camillaDrainFallbackTimer.start(950);
            m_lastPlan = plan;
            return plan;
        }

        const bool initiated = m_reserver.acquire(plan.alsaCardIndex, plan.alsaReserveDeviceName);
        if (!initiated) {
            // Clean automatic fallback to PipeWire native if sandboxed or D-Bus session bus unavailable!
            const QString err = m_reserver.lastError();
            m_failedAlsaCardIndex = plan.alsaCardIndex;
            m_failedAlsaError = err;
            applyAlsaFallbackToPipeWire(plan, err);
            m_lastPlan = plan;
            emit routeChanged(plan);
            return plan;
        }
        if (m_reserver.state() == ReserveDeviceState::Acquiring) {
            // Wait for async acquisitionFinished() to settle routeChanged & PipeWireController::audioConfigChanged
            m_waitingForAlsaAcquire = true;
            m_lastPlan = plan;
            return plan;
        }
        clearFailedAlsaReservation();
    } else if (m_reserver.state() == ReserveDeviceState::Acquired
               || m_reserver.state() == ReserveDeviceState::Acquiring
               || m_reserver.state() == ReserveDeviceState::PausedGrace
               || m_reserver.state() == ReserveDeviceState::ReleasedOnPause) {
        m_reserver.releaseNow();
    }

    if (gen == m_routeActivationGen) {
        m_lastPlan = plan;
        emit routeChanged(plan);
    }
    return plan;
}

void AudioOutputArbiter::notifyPlaybackState(bool playing) {
    m_meterTap.setPlaybackActive(playing);
    m_camilla.setPlaybackActive(playing);
    if (playing) {
        clearFailedAlsaReservation();
    }
    if (m_lastPlan.requiresAlsaReservation) {
        m_reserver.notifyPlaybackState(playing);
    }
}

void AudioOutputArbiter::releaseExclusiveResources() {
    ++m_routeActivationGen;
    m_waitingForCamillaDrain = false;
    m_waitingForAlsaAcquire = false;
    m_camillaDrainFallbackTimer.stop();
    clearFailedAlsaReservation();
    m_meterTap.setPlaybackActive(false);
    m_camilla.setPlaybackActive(false);
    m_camilla.stop(true);
    m_reserver.releaseNow();
}

AudioPipelineTelemetry AudioOutputArbiter::buildTelemetry(const StreamAudioSpec &stream,
                                                          const DspCompileResult &dspCompiled) const {
    AudioPipelineTelemetry t;
    t.backend = audioBackendKindToString(m_lastPlan.backend);
    t.activeSink = m_lastPlan.deviceUri;
    t.detectedSinks = m_caps.allDevices();
    t.sessionMode = m_lastPlan.effectiveMode;
    t.bitPerfectActive = (m_lastPlan.effectiveMode == AudioSessionMode::BitPerfectPcm
                          || m_lastPlan.effectiveMode == AudioSessionMode::DsdDoP
                          || m_lastPlan.effectiveMode == AudioSessionMode::DsdNative);
    t.sampleRateSrcHz = stream.sampleRateHz;
    t.sampleRateOutHz = m_lastPlan.effectiveOutSampleRateHz;
    t.bitDepth = stream.bitDepth;
    t.passthroughCodecs = m_lastPlan.passthroughCodecs;
    t.hbr2chRiskDetected = m_lastPlan.hbr2chRiskDetected;
    t.reserveDeviceState = m_sandboxed ? ReserveDeviceState::BlockedSandbox : m_reserver.state();
    t.dspBypassed = m_lastPlan.bypassDsp || (m_dsp.currentConfig() && m_dsp.currentConfig()->bypass);
    t.dspStagesActive = t.dspBypassed ? QStringList{} : dspCompiled.activeStages;
    if (!t.dspBypassed && m_camilla.isActive() && !t.dspStagesActive.contains(QStringLiteral("camilladsp"))) {
        t.dspStagesActive.prepend(QStringLiteral("camilladsp"));
    }
    t.camillaDspAvailable = m_camilla.isAvailable();
    t.camillaDspActive = m_camilla.isActive();
    t.camillaDspLatencyMs = m_camilla.reportedLatencyMs();
    t.camillaDspConfigPath = m_camilla.configPath();
    t.camillaDspVersion = m_camilla.status().versionString;
    t.camillaDspError = m_camilla.status().lastError;
    t.dspLatencyMs = t.dspBypassed
                         ? 0.0
                         : (m_camilla.isActive()
                                ? m_camilla.reportedLatencyMs()
                                : (dspCompiled.estimatedLatencyMs + m_dsp.externalBridgeLatencyMs()));
    t.momentaryLufs = m_meterTap.momentaryLufs();
    t.peakDbfs = m_meterTap.peakDbfs();
    return t;
}

QJsonObject AudioOutputArbiter::toTelemetryJson(const StreamAudioSpec &stream,
                                                const DspCompileResult &dspCompiled) const {
    return buildTelemetry(stream, dspCompiled).toJson();
}

} // namespace luma
