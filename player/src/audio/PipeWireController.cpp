#include "audio/PipeWireController.hpp"

#include <pipewire/pipewire.h>
#include <spa/utils/dict.h>

#include <QDir>
#include <QFileInfo>
#include <QMap>
#include <QTimer>
#include <QVariantMap>
#include <algorithm>
#include <cstring>

namespace luma {

namespace {

QString probeSystemSofaHrtf() {
    const QStringList searchDirs = {
        QStringLiteral("/usr/share/libmysofa"),
        QStringLiteral("/usr/share/pipewire"),
        QStringLiteral("/usr/share/sounds/sofa"),
        QDir::homePath() + QStringLiteral("/.local/share/lumacinema/hrtf"),
    };
    for (const QString &dirPath : searchDirs) {
        QDir d(dirPath);
        if (!d.exists()) continue;
        const QStringList files = d.entryList({QStringLiteral("*.sofa")}, QDir::Files);
        if (!files.isEmpty()) {
            return d.filePath(files.first());
        }
    }
    return {};
}

AudioSessionMode parseSessionMode(const QString &raw) {
    const QString s = raw.trimmed().toLower();
    if (s == QStringLiteral("bit-perfect-pcm") || s == QStringLiteral("bitperfect")) {
        return AudioSessionMode::BitPerfectPcm;
    }
    if (s == QStringLiteral("bitstream-passthrough") || s == QStringLiteral("passthrough")) {
        return AudioSessionMode::BitstreamPassthrough;
    }
    if (s == QStringLiteral("dsd-dop") || s == QStringLiteral("dop")) {
        return AudioSessionMode::DsdDoP;
    }
    if (s == QStringLiteral("dsd-native") || s == QStringLiteral("dsd")) {
        return AudioSessionMode::DsdNative;
    }
    return AudioSessionMode::StandardPcm;
}

SpatialMode parseSpatialProfile(const QString &profile) {
    if (profile == QStringLiteral("headphones-sofa")) {
        return SpatialMode::SofaHrtf;
    }
    if (profile == QStringLiteral("headphones-hrtf") || profile == QStringLiteral("headphones-crossfeed")) {
        return SpatialMode::Bs2b;
    }
    return SpatialMode::Stereo;
}

} // namespace

// Lightweight background PipeWire registry listener strictly for live Audio/Sink hot-plug notifications.
// All RT metering lives in AudioMeterTap; all device capability probing lives in AudioCapabilityProbe.
struct PipeWireController::HotplugImpl {
    pw_thread_loop *loop = nullptr;
    pw_context *context = nullptr;
    pw_core *core = nullptr;
    pw_registry *registry = nullptr;
    spa_hook registryListener{};
    spa_hook coreListener{};
    QMap<uint32_t, QVariantMap> sinksById;
    std::shared_ptr<SafeEmitter<PipeWireController>> emitter;
    bool connected = false;

    void notifyHotplug() const {
        if (!emitter) return;
        QVariantList list;
        list.reserve(sinksById.size());
        for (auto it = sinksById.cbegin(); it != sinksById.cend(); ++it) {
            list.append(it.value());
        }
        const bool ok = connected;
        emitter->post([ok, list = std::move(list)](PipeWireController *self) {
            self->m_available = ok;
            self->m_audioSinks = list;
            self->scheduleHotplugRefresh();
            emit self->stateChanged();
        });
    }

    static void onRegistryGlobal(void *data, uint32_t id, uint32_t /*permissions*/,
                                 const char *type, uint32_t /*version*/, const spa_dict *props) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp || !type || !props || std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0) {
            return;
        }
        const char *mediaClass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (!mediaClass || std::strcmp(mediaClass, "Audio/Sink") != 0) {
            return;
        }
        const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        const char *desc = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
        const char *nick = spa_dict_lookup(props, PW_KEY_NODE_NICK);

        QVariantMap entry;
        entry[QStringLiteral("id")] = static_cast<int>(id);
        entry[QStringLiteral("name")] = name ? QString::fromUtf8(name) : QString::number(id);
        entry[QStringLiteral("uri")] = QStringLiteral("pipewire/") + entry[QStringLiteral("name")].toString();
        entry[QStringLiteral("description")] = desc ? QString::fromUtf8(desc)
                                                    : (nick ? QString::fromUtf8(nick) : entry[QStringLiteral("name")]);
        hp->sinksById.insert(id, entry);
        hp->notifyHotplug();
    }

    static void onRegistryGlobalRemove(void *data, uint32_t id) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp) return;
        if (hp->sinksById.remove(id) > 0) {
            hp->notifyHotplug();
        }
    }

    static void onCoreError(void *data, uint32_t /*id*/, int /*seq*/, int /*res*/, const char * /*message*/) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp) return;
        hp->connected = false;
        hp->sinksById.clear();
        hp->notifyHotplug();
        if (hp->emitter) {
            hp->emitter->post([](PipeWireController *self) {
                self->scheduleReconnect();
            });
        }
    }
};

double PipeWireController::computeBs1770Lufs(const float *interleaved, int frames, int channels, double sampleRate) {
    return AudioMeterTap::computeBs1770Lufs(interleaved, frames, channels, sampleRate);
}

bool PipeWireController::hasLavfiFilter(const char *filterName) {
    return LavfiCapabilities::probeFilter(filterName);
}

PipeWireController::PipeWireController(QObject *parent)
    : QObject(parent),
      m_arbiter(this),
      m_lavfiCaps(LavfiCapabilities::probeRuntime()),
      m_hotplug(std::make_unique<HotplugImpl>()),
      m_sofaPath(probeSystemSofaHrtf()),
      m_emitter(std::make_shared<SafeEmitter<PipeWireController>>(this)) {
    pw_init(nullptr, nullptr);
    if (const char *ver = pw_get_library_version()) {
        m_runtimeVersion = QString::fromUtf8(ver);
        m_available = true;
    }

    // Detect sandbox immediately as a safe default before Wave 2B injects full EnvironmentCapabilities
    const bool inSandbox = QFileInfo::exists(QStringLiteral("/.flatpak-info"))
                        || !qEnvironmentVariableIsEmpty("FLATPAK_ID")
                        || !qEnvironmentVariableIsEmpty("SNAP");
    if (inSandbox) {
        m_arbiter.setSandboxed(true, !qEnvironmentVariableIsEmpty("SNAP") ? QStringLiteral("snap") : QStringLiteral("flatpak"));
    }
    m_arbiter.setMpvClientApiVersion(AudioCapabilityProbe::probeMpvClientApiVersion());

    connect(m_arbiter.meterTap(), &AudioMeterTap::meterUpdated, this, &PipeWireController::meterUpdated);
    connect(m_arbiter.reserver(), &AlsaDeviceReserver::stateChanged, this, [this](ReserveDeviceState) {
        emit stateChanged();
    });
    connect(m_arbiter.camillaDsp(), &CamillaDspManager::statusChanged, this, [this, wasActive = false](const CamillaDspStatus &) mutable {
        const bool active = camillaDspActive();
        const bool changed = wasActive != active;
        wasActive = active;
        emit stateChanged();
        if (changed) emit audioConfigChanged();
    });
    connect(&m_arbiter, &AudioOutputArbiter::capabilitiesChanged, this, [this]() {
        syncDeviceListsFromArbiter();
        emit stateChanged();
    });

    m_reconnectTimer = new QTimer(this);
    m_reconnectTimer->setSingleShot(true);
    m_reconnectTimer->setInterval(2000);
    connect(m_reconnectTimer, &QTimer::timeout, this, [this]() {
        stopHotplugLoop();
        startHotplugLoop();
        if (!m_hotplug || !m_hotplug->connected) {
            scheduleReconnect();
        }
    });

    m_hotplugDebounceTimer = new QTimer(this);
    m_hotplugDebounceTimer->setSingleShot(true);
    m_hotplugDebounceTimer->setInterval(120);
    connect(m_hotplugDebounceTimer, &QTimer::timeout, this, [this]() {
        m_arbiter.refreshCapabilities();
    });

    publishDspSnapshot();
    m_arbiter.refreshCapabilities();
    startHotplugLoop();
}

PipeWireController::~PipeWireController() {
    m_emitter->invalidate();
    if (m_reconnectTimer) m_reconnectTimer->stop();
    if (m_hotplugDebounceTimer) m_hotplugDebounceTimer->stop();
    m_arbiter.releaseExclusiveResources();
    stopHotplugLoop();
    m_hotplug.reset();
}

void PipeWireController::startHotplugLoop() {
    if (!m_hotplug) return;
    m_hotplug->emitter = m_emitter;
    m_hotplug->loop = pw_thread_loop_new("luma-pw-hotplug", nullptr);
    if (!m_hotplug->loop) {
        scheduleReconnect();
        return;
    }
    m_hotplug->context = pw_context_new(pw_thread_loop_get_loop(m_hotplug->loop), nullptr, 0);
    if (!m_hotplug->context) {
        stopHotplugLoop();
        scheduleReconnect();
        return;
    }
    m_hotplug->core = pw_context_connect(m_hotplug->context, nullptr, 0);
    if (!m_hotplug->core) {
        stopHotplugLoop();
        scheduleReconnect();
        return;
    }

    static const pw_core_events kCoreEvents = []() {
        pw_core_events ev{};
        ev.version = PW_VERSION_CORE_EVENTS;
        ev.error = &HotplugImpl::onCoreError;
        return ev;
    }();
    pw_core_add_listener(m_hotplug->core, &m_hotplug->coreListener, &kCoreEvents, m_hotplug.get());

    m_hotplug->registry = pw_core_get_registry(m_hotplug->core, PW_VERSION_REGISTRY, 0);
    static const pw_registry_events kRegistryEvents = []() {
        pw_registry_events ev{};
        ev.version = PW_VERSION_REGISTRY_EVENTS;
        ev.global = &HotplugImpl::onRegistryGlobal;
        ev.global_remove = &HotplugImpl::onRegistryGlobalRemove;
        return ev;
    }();
    pw_registry_add_listener(m_hotplug->registry, &m_hotplug->registryListener, &kRegistryEvents, m_hotplug.get());

    m_hotplug->connected = true;
    if (pw_thread_loop_start(m_hotplug->loop) < 0) {
        stopHotplugLoop();
        scheduleReconnect();
    }
}

void PipeWireController::stopHotplugLoop() {
    if (!m_hotplug) return;
    if (m_hotplug->loop) {
        pw_thread_loop_stop(m_hotplug->loop);
    }
    if (m_hotplug->registry) {
        spa_hook_remove(&m_hotplug->registryListener);
        pw_proxy_destroy(reinterpret_cast<pw_proxy *>(m_hotplug->registry));
        m_hotplug->registry = nullptr;
    }
    if (m_hotplug->core) {
        spa_hook_remove(&m_hotplug->coreListener);
        pw_core_disconnect(m_hotplug->core);
        m_hotplug->core = nullptr;
    }
    if (m_hotplug->context) {
        pw_context_destroy(m_hotplug->context);
        m_hotplug->context = nullptr;
    }
    if (m_hotplug->loop) {
        pw_thread_loop_destroy(m_hotplug->loop);
        m_hotplug->loop = nullptr;
    }
    m_hotplug->connected = false;
}

void PipeWireController::scheduleReconnect() {
    if (m_reconnectTimer && !m_reconnectTimer->isActive()) {
        m_reconnectTimer->start();
    }
}

void PipeWireController::scheduleHotplugRefresh() {
    if (m_hotplugDebounceTimer) {
        m_hotplugDebounceTimer->start();
    }
}

void PipeWireController::syncDeviceListsFromArbiter() {
    const auto &caps = m_arbiter.capabilities();
    if (!caps.pipewireRuntimeVersion.isEmpty()) {
        m_runtimeVersion = caps.pipewireRuntimeVersion;
    }
    m_available = caps.pipewireAvailable || (m_hotplug && m_hotplug->connected);

    QVariantList pwList;
    pwList.reserve(caps.pipewireSinks.size());
    for (const auto &d : caps.pipewireSinks) {
        QVariantMap entry;
        entry[QStringLiteral("id")] = static_cast<int>(d.nodeId);
        entry[QStringLiteral("name")] = d.nodeName;
        entry[QStringLiteral("uri")] = d.uri;
        entry[QStringLiteral("description")] = d.displayName;
        entry[QStringLiteral("isProAudio")] = d.isProAudio;
        entry[QStringLiteral("isHdmi")] = d.isHdmi;
        entry[QStringLiteral("hbr2chRisk")] = d.hbr2chRiskDetected;
        pwList.append(entry);
    }
    if (!pwList.isEmpty() || !m_available) {
        m_audioSinks = pwList;
    }

    QVariantList alsaList;
    alsaList.reserve(caps.alsaDevices.size());
    for (const auto &d : caps.alsaDevices) {
        QVariantMap entry;
        entry[QStringLiteral("name")] = d.uri;
        entry[QStringLiteral("uri")] = d.uri;
        entry[QStringLiteral("description")] = d.displayName;
        entry[QStringLiteral("cardIndex")] = d.alsaCardIndex;
        entry[QStringLiteral("deviceIndex")] = d.alsaDeviceIndex;
        entry[QStringLiteral("isHdmi")] = d.isHdmi;
        entry[QStringLiteral("supportsExclusive")] = d.supportsExclusive;
        alsaList.append(entry);
    }
    m_alsaDevices = alsaList;
}

void PipeWireController::publishDspSnapshot() {
    auto cfg = std::make_shared<DspConfigSnapshot>();
    cfg->bypass = audioSessionModeRequiresBypass(m_arbiter.requestedSessionMode()) || m_passthroughEnabled;
    cfg->nightMode = m_nightModeEnabled;
    cfg->dialogueBoostDb = m_dialogueBoostDb;
    cfg->peqEnabled = m_peqEnabled;
    cfg->peqBands = m_peqBands;
    cfg->preampDb = m_peqPreampDb;
    // Keep auto preamp off when only simple dialogue/night mode is active without PEQ so legacy filter graph stays clean
    cfg->autoPreampHeadroom = m_peqEnabled;
    cfg->fir = m_firSpec;
    cfg->spatial = parseSpatialProfile(m_spatialProfile);
    cfg->sofaPath = m_sofaPath;
    cfg->loudness = m_loudnormEnabled ? LoudnessMode::EbuR128Live : LoudnessMode::Off;
    cfg->loudnessTargetLufs = -16.0;
    cfg->truePeakCeilingDbfs = -1.5;
    cfg->truePeakLimiter = m_nightModeEnabled || m_dialogueBoostDb > 0.1 || m_peqEnabled;
    cfg->resampler.mode = m_soxrEnabled ? ResamplerMode::SoXR : ResamplerMode::Default;
    cfg->resampler.precision = 28;
    m_arbiter.dspPipeline()->publishConfig(std::move(cfg));
}

bool PipeWireController::bitPerfectActive() const {
    const auto m = m_arbiter.lastRoutePlan().effectiveMode;
    return m == AudioSessionMode::BitPerfectPcm
        || m == AudioSessionMode::DsdDoP
        || m == AudioSessionMode::DsdNative;
}

QString PipeWireController::reserveDeviceState() const {
    if (m_arbiter.isSandboxed()) {
        return reserveDeviceStateToString(ReserveDeviceState::BlockedSandbox);
    }
    return reserveDeviceStateToString(m_arbiter.reserver()->state());
}

bool PipeWireController::sofaHrtfAvailable() const {
    return !m_sofaPath.isEmpty() && m_lavfiCaps.hasSofalizer;
}

void PipeWireController::applyEnvironment(const EnvironmentCapabilities &env) {
    m_arbiter.applyEnvironment(env);
    m_arbiter.refreshCapabilities();
    emit stateChanged();
}

void PipeWireController::setCurrentStreamSpec(const StreamAudioSpec &spec) {
    m_streamSpec = spec;
}

AudioRoutePlan PipeWireController::planCurrentRoute() const {
    return m_arbiter.planRoute(m_streamSpec);
}

AudioRoutePlan PipeWireController::activateCurrentRoute() {
    publishDspSnapshot();
    const AudioRoutePlan plan = m_arbiter.activateRoute(m_streamSpec);
    emit stateChanged();
    return plan;
}

DspCompileResult PipeWireController::compileCurrentDsp() const {
    if (m_arbiter.camillaDsp()->isActive()) {
        // Avoid double-DSP when managed CamillaDSP owns the processing chain
        DspCompileResult empty;
        empty.inGraphCompensated = false;
        empty.estimatedLatencyMs = m_arbiter.camillaDsp()->reportedLatencyMs();
        empty.activeStages << QStringLiteral("camilladsp");
        return empty;
    }
    return m_arbiter.dspPipeline()->compileForMpv(m_streamSpec, m_lavfiCaps);
}

QJsonObject PipeWireController::audioTelemetryJson() const {
    return m_arbiter.toTelemetryJson(m_streamSpec, compileCurrentDsp());
}

void PipeWireController::setPlaybackActive(bool active) {
    if (m_playbackActive == active) return;
    m_playbackActive = active;
    m_arbiter.notifyPlaybackState(active);
}

void PipeWireController::setSpectrumEnabled(bool enabled) {
    if (m_arbiter.meterTap()->enabled() == enabled) return;
    m_arbiter.meterTap()->setEnabled(enabled);
    if (!enabled) {
        setSpectrumActive(false);
    }
    emit spectrumEnabledChanged();
}

void PipeWireController::setSpectrumActive(bool active) {
    const bool eff = active && m_arbiter.meterTap()->enabled();
    if (m_spectrumActive == eff) return;
    m_spectrumActive = eff;
    m_arbiter.meterTap()->setUiVisible(eff);
    emit spectrumActiveChanged();
}

void PipeWireController::refreshSinks() {
    if (!m_hotplug || !m_hotplug->loop || !m_hotplug->core) {
        startHotplugLoop();
    } else {
        pw_thread_loop_lock(m_hotplug->loop);
        pw_core_sync(m_hotplug->core, PW_ID_CORE, 0);
        pw_thread_loop_unlock(m_hotplug->loop);
    }
    m_arbiter.refreshCapabilities();
}

void PipeWireController::setPassthroughEnabled(bool enabled) {
    if (m_passthroughEnabled == enabled) return;
    m_passthroughEnabled = enabled;
    m_arbiter.setRequestedSessionMode(enabled ? AudioSessionMode::BitstreamPassthrough
                                              : AudioSessionMode::StandardPcm);
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setSessionMode(const QString &modeStr) {
    const AudioSessionMode mode = parseSessionMode(modeStr);
    if (m_arbiter.requestedSessionMode() == mode) return;
    m_arbiter.setRequestedSessionMode(mode);
    m_passthroughEnabled = (mode == AudioSessionMode::BitstreamPassthrough
                            || mode == AudioSessionMode::DsdDoP
                            || mode == AudioSessionMode::DsdNative);
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setNightModeEnabled(bool enabled) {
    if (m_nightModeEnabled == enabled) return;
    m_nightModeEnabled = enabled;
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setDialogueBoostDb(double db) {
    db = std::clamp(db, 0.0, 12.0);
    if (qFuzzyCompare(m_dialogueBoostDb + 1.0, db + 1.0)) return;
    m_dialogueBoostDb = db;
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setSpatialProfile(const QString &profile) {
    if (m_spatialProfile == profile) return;
    m_spatialProfile = profile;
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setLoudnormEnabled(bool enabled) {
    if (m_loudnormEnabled == enabled) return;
    m_loudnormEnabled = enabled;
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setSoxrEnabled(bool enabled) {
    if (m_soxrEnabled == enabled) return;
    m_soxrEnabled = enabled;
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setCamillaDspEnabled(bool enabled) {
    if (m_arbiter.camillaDsp()->isEnabled() == enabled) return;
    m_arbiter.camillaDsp()->setEnabled(enabled);
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setSelectedSink(const QString &sinkName) {
    const QString clean = sinkName.trimmed().isEmpty() ? QStringLiteral("auto") : sinkName.trimmed();
    if (m_selectedSink == clean) return;
    m_selectedSink = clean;
    m_arbiter.setSelectedDeviceUri(clean);
    emit stateChanged();
    emit selectedSinkChanged(m_selectedSink);
}

bool PipeWireController::loadAutoEqText(const QString &autoEqText) {
    double preamp = 0.0;
    const auto bands = DspConfigSnapshot::parseAutoEqText(autoEqText, &preamp);
    if (bands.isEmpty()) {
        return false;
    }
    m_peqBands = bands;
    m_peqPreampDb = preamp;
    m_peqEnabled = true;
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
    return true;
}

bool PipeWireController::loadFirImpulseFile(const QString &wavPath) {
    const FirConvolutionSpec spec = AudioDspPipeline::inspectWavImpulseResponse(wavPath);
    if (!spec.enabled) {
        return false;
    }
    m_firSpec = spec;
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
    return true;
}

void PipeWireController::clearCustomDsp() {
    m_peqEnabled = false;
    m_peqBands.clear();
    m_peqPreampDb = 0.0;
    m_firSpec = FirConvolutionSpec{};
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

QString PipeWireController::buildMpvAudioFilter() const {
    if (m_passthroughEnabled || audioSessionModeRequiresBypass(m_arbiter.requestedSessionMode())) {
        return {};
    }
    return compileCurrentDsp().mpvAf;
}

QString PipeWireController::buildMpvSpdifOption() const {
    return m_arbiter.planRoute(m_streamSpec).mpvSpdif;
}

QString PipeWireController::buildMpvResamplerOption() const {
    if (m_passthroughEnabled || audioSessionModeRequiresBypass(m_arbiter.requestedSessionMode())) {
        return {};
    }
    return m_arbiter.dspPipeline()->compileForMpv(m_streamSpec, m_lavfiCaps).mpvResamplerOpts;
}

} // namespace luma
