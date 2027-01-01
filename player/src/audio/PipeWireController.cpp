#include "audio/PipeWireController.hpp"

#include <pipewire/pipewire.h>
#include <spa/utils/dict.h>

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QMap>
#include <QTimer>
#include <QVariantMap>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <thread>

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

QString normalizeCrossoverFamily(const QString &raw) {
    const QString s = raw.trimmed().toLower();
    if (s == QStringLiteral("butterworth") || s == QStringLiteral("bw")) {
        return QStringLiteral("butterworth");
    }
    return QStringLiteral("linkwitz-riley");
}

CrossoverFilterFamily parseCrossoverFamily(const QString &raw) {
    return normalizeCrossoverFamily(raw) == QStringLiteral("butterworth")
        ? CrossoverFilterFamily::Butterworth
        : CrossoverFilterFamily::LinkwitzRiley;
}

QString normalizeDitherType(const QString &raw) {
    const QString s = raw.trimmed().toLower();
    if (s == QStringLiteral("flat")) return QStringLiteral("flat");
    if (s == QStringLiteral("highpass")) return QStringLiteral("highpass");
    if (s == QStringLiteral("shibata")) return QStringLiteral("shibata");
    if (s == QStringLiteral("shibata-low")) return QStringLiteral("shibata-low");
    if (s == QStringLiteral("fweighted")) return QStringLiteral("fweighted");
    if (s == QStringLiteral("none")) return QStringLiteral("none");
    return QStringLiteral("lipshitz");
}

DitherType parseDitherType(const QString &raw) {
    const QString s = normalizeDitherType(raw);
    if (s == QStringLiteral("flat")) return DitherType::Flat;
    if (s == QStringLiteral("highpass")) return DitherType::Highpass;
    if (s == QStringLiteral("shibata")) return DitherType::Shibata;
    if (s == QStringLiteral("shibata-low")) return DitherType::ShibataLow;
    if (s == QStringLiteral("fweighted")) return DitherType::Fweighted;
    if (s == QStringLiteral("none")) return DitherType::None;
    return DitherType::Lipshitz;
}

} // namespace

struct PipeWireController::ProbeWorkerState {
    std::mutex mutex;
    bool running = false;
    bool pending = false;
    bool cancelled = false;
    bool sandboxed = false;
    bool probeStaticDeps = true;
    QString appDir;
    QString camillaIdentity;
    uint64_t requestedGen = 0;
};

struct PipeWireController::AudioProbeResult {
    AudioCapabilitySnapshot capabilities;
    CamillaBinaryProbeResult camilla;
    bool camillaUnchanged = false;
    LavfiCapabilities lavfi;
    bool hasLavfi = false;
    QString sofaPath;
    bool hasSofa = false;
    uint64_t generation = 0;
};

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
    int initialSyncSeq = 0;
    bool initialSyncDone = false;

    void notifyHotplug(bool scheduleRefresh) const {
        if (!emitter) return;
        QVariantList list;
        list.reserve(sinksById.size());
        for (auto it = sinksById.cbegin(); it != sinksById.cend(); ++it) {
            list.append(it.value());
        }
        const bool ok = connected;
        emitter->post([ok, scheduleRefresh, list = std::move(list)](PipeWireController *self) {
            self->m_available = ok;
            self->m_audioSinks = list;
            if (scheduleRefresh) {
                self->scheduleHotplugRefresh();
            }
            emit self->stateChanged();
        });
    }

    static void onCoreDone(void *data, uint32_t id, int seq) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp) return;
        if (id == PW_ID_CORE && seq == hp->initialSyncSeq) {
            hp->initialSyncDone = true;
        }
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
        hp->notifyHotplug(hp->initialSyncDone);
    }

    static void onRegistryGlobalRemove(void *data, uint32_t id) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp) return;
        if (hp->sinksById.remove(id) > 0) {
            hp->notifyHotplug(hp->initialSyncDone);
        }
    }

    static void onCoreError(void *data, uint32_t /*id*/, int /*seq*/, int /*res*/, const char * /*message*/) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp) return;
        hp->connected = false;
        hp->initialSyncDone = false;
        hp->initialSyncSeq = 0;
        hp->sinksById.clear();
        hp->notifyHotplug(false);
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
      m_hotplug(std::make_unique<HotplugImpl>()),
      m_probeState(std::make_shared<ProbeWorkerState>()),
      m_emitter(std::make_shared<SafeEmitter<PipeWireController>>(this)) {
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
    connect(&m_arbiter, &AudioOutputArbiter::routeChanged, this, [this](const AudioRoutePlan &) {
        emit stateChanged();
        if (!m_activatingRoute) {
            emit audioConfigChanged();
        }
    });

    m_reconnectTimer = new QTimer(this);
    m_reconnectTimer->setSingleShot(true);
    m_reconnectTimer->setInterval(2000);
    connect(m_reconnectTimer, &QTimer::timeout, this, [this]() {
        if (!m_audioSubsystemInitialized) return;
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
        requestAsyncProbe();
    });

    publishDspSnapshot();
}

PipeWireController::~PipeWireController() {
    m_emitter->invalidate();
    if (m_probeState) {
        std::lock_guard<std::mutex> lock(m_probeState->mutex);
        m_probeState->cancelled = true;
        m_probeState->pending = false;
    }
    if (m_reconnectTimer) m_reconnectTimer->stop();
    if (m_hotplugDebounceTimer) m_hotplugDebounceTimer->stop();
    m_arbiter.releaseExclusiveResources();
    stopHotplugLoop();
    m_hotplug.reset();
}

void PipeWireController::ensureAudioSubsystemInitialized() {
    if (m_audioSubsystemInitialized) return;
    m_audioSubsystemInitialized = true;
    startHotplugLoop();
    requestAsyncProbe();
}

void PipeWireController::requestAsyncProbe() {
    if (!m_probeState) return;
    const QString appDir = QCoreApplication::instance() ? QCoreApplication::applicationDirPath() : QString();
    {
        std::lock_guard<std::mutex> lock(m_probeState->mutex);
        if (m_probeState->cancelled) return;
        m_probeState->sandboxed = m_arbiter.isSandboxed();
        if (m_probeState->appDir.isEmpty() && !appDir.isEmpty()) {
            m_probeState->appDir = appDir;
        }
        ++m_probeState->requestedGen;
        if (m_probeState->running) {
            m_probeState->pending = true;
            return;
        }
        m_probeState->running = true;
        m_probeState->pending = false;
    }

    auto state = m_probeState;
    auto emitter = m_emitter;
    std::thread([state = std::move(state), emitter = std::move(emitter)]() {
        for (;;) {
            bool sandboxed = false;
            bool needStatic = false;
            QString localAppDir;
            QString camillaId;
            uint64_t gen = 0;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->cancelled) {
                    state->running = false;
                    state->pending = false;
                    return;
                }
                sandboxed = state->sandboxed;
                needStatic = state->probeStaticDeps;
                localAppDir = state->appDir;
                camillaId = state->camillaIdentity;
                gen = state->requestedGen;
                state->pending = false;
            }

            AudioProbeResult result;
            result.generation = gen;
            result.capabilities = AudioCapabilityProbe::probeAll(sandboxed);

            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->cancelled) {
                    state->running = false;
                    state->pending = false;
                    return;
                }
            }

            result.camilla = CamillaDspManager::probeBinarySnapshot(localAppDir, camillaId, &result.camillaUnchanged);

            if (needStatic) {
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->cancelled) {
                        state->running = false;
                        state->pending = false;
                        return;
                    }
                }
                result.lavfi = LavfiCapabilities::probeRuntime();
                result.hasLavfi = true;
                result.sofaPath = probeSystemSofaHrtf();
                result.hasSofa = true;
            }

            bool runAgain = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->cancelled) {
                    state->running = false;
                    state->pending = false;
                    return;
                }
                if (!result.camillaUnchanged) {
                    state->camillaIdentity = result.camilla.identity;
                }
                if (needStatic) {
                    state->probeStaticDeps = false;
                }
                runAgain = state->pending;
                if (!runAgain) {
                    state->running = false;
                }
            }

            if (emitter) {
                emitter->post([res = std::move(result)](PipeWireController *self) {
                    self->applyAsyncProbeResult(res);
                });
            }

            if (!runAgain) {
                return;
            }
        }
    }).detach();
}

void PipeWireController::applyAsyncProbeResult(const AudioProbeResult &result) {
    QString prevAf;
    if (m_playbackActive) {
        prevAf = m_arbiter.dspPipeline()->compileForMpv(m_streamSpec, m_lavfiCaps).mpvAf;
    }

    bool dspInputsChanged = false;
    if (result.hasLavfi) {
        m_lavfiCaps = result.lavfi;
        dspInputsChanged = true;
    }
    if (result.hasSofa && m_sofaPath != result.sofaPath) {
        m_sofaPath = result.sofaPath;
        publishDspSnapshot();
        dspInputsChanged = true;
    }

    if (!result.camillaUnchanged) {
        m_arbiter.camillaDsp()->applyBinaryProbeResult(result.camilla);
    }
    m_arbiter.setCapabilities(result.capabilities);
    m_initialProbeCompleted = true;

    if (m_playbackActive && dspInputsChanged) {
        const QString newAf = m_arbiter.dspPipeline()->compileForMpv(m_streamSpec, m_lavfiCaps).mpvAf;
        if (newAf != prevAf) {
            emit audioConfigChanged();
        }
    }
    emit capabilitiesProbed();
}

void PipeWireController::startHotplugLoop() {
    if (!m_hotplug) return;
    static std::once_flag pwInitOnce;
    std::call_once(pwInitOnce, []() { pw_init(nullptr, nullptr); });
    m_hotplug->emitter = m_emitter;
    m_hotplug->initialSyncDone = false;
    m_hotplug->initialSyncSeq = 0;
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
        ev.done = &HotplugImpl::onCoreDone;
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
    m_hotplug->initialSyncSeq = pw_core_sync(m_hotplug->core, PW_ID_CORE, 0);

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
    cfg->crossover.enabled = m_crossoverEnabled;
    cfg->crossover.family = parseCrossoverFamily(m_crossoverFamily);
    cfg->crossover.order = static_cast<uint32_t>(std::clamp(m_crossoverOrder, 1, 8));
    if (m_crossoverEnabled) {
        cfg->crossover.splitFrequenciesHz = {std::clamp(m_crossoverFreqHz, 20.0, 20000.0)};
    }
    cfg->dither.enabled = m_ditherEnabled;
    cfg->dither.type = parseDitherType(m_ditherType);
    cfg->dither.bits = static_cast<uint32_t>(std::clamp(m_ditherBits, 8, 32));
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
    const bool wasSandboxed = m_arbiter.isSandboxed();
    m_arbiter.applyEnvironment(env);
    if (m_audioSubsystemInitialized && wasSandboxed != m_arbiter.isSandboxed()) {
        requestAsyncProbe();
    }
    emit stateChanged();
}

void PipeWireController::setCurrentStreamSpec(const StreamAudioSpec &spec) {
    m_streamSpec = spec;
}

AudioRoutePlan PipeWireController::planCurrentRoute() const {
    return m_arbiter.planRoute(m_streamSpec);
}

AudioRoutePlan PipeWireController::activateCurrentRoute() {
    ensureAudioSubsystemInitialized();
    publishDspSnapshot();
    const bool prevActivating = m_activatingRoute;
    m_activatingRoute = true;
    const AudioRoutePlan plan = m_arbiter.activateRoute(m_streamSpec);
    m_activatingRoute = prevActivating;
    emit stateChanged();
    return plan;
}

DspCompileResult PipeWireController::compileCurrentDsp() const {
    const_cast<PipeWireController *>(this)->ensureAudioSubsystemInitialized();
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
    if (active) {
        ensureAudioSubsystemInitialized();
    }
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
    if (!m_audioSubsystemInitialized) {
        ensureAudioSubsystemInitialized();
        return;
    }
    if (!m_hotplug || !m_hotplug->loop || !m_hotplug->core) {
        startHotplugLoop();
    } else {
        pw_thread_loop_lock(m_hotplug->loop);
        pw_core_sync(m_hotplug->core, PW_ID_CORE, 0);
        pw_thread_loop_unlock(m_hotplug->loop);
    }
    requestAsyncProbe();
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

void PipeWireController::setCamillaCrossoverEnabled(bool enabled) {
    if (m_crossoverEnabled == enabled) return;
    m_crossoverEnabled = enabled;
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setCamillaCrossoverFamily(const QString &family) {
    const QString clean = normalizeCrossoverFamily(family);
    if (m_crossoverFamily == clean) return;
    m_crossoverFamily = clean;
    if (clean == QStringLiteral("linkwitz-riley") && (m_crossoverOrder % 2 != 0)) {
        m_crossoverOrder = std::clamp(m_crossoverOrder + 1, 2, 8);
    }
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setCamillaCrossoverOrder(int order) {
    int clamped = std::clamp(order, 1, 8);
    if (m_crossoverFamily == QStringLiteral("linkwitz-riley")) {
        clamped = (clamped % 2 == 0) ? clamped : std::min(clamped + 1, 8);
        clamped = std::clamp(clamped, 2, 8);
    }
    if (m_crossoverOrder == clamped) return;
    m_crossoverOrder = clamped;
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setCamillaCrossoverFreqHz(double freqHz) {
    const double clamped = std::clamp(freqHz, 20.0, 20000.0);
    if (qFuzzyCompare(m_crossoverFreqHz + 1.0, clamped + 1.0)) return;
    m_crossoverFreqHz = clamped;
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setCamillaDitherEnabled(bool enabled) {
    if (m_ditherEnabled == enabled) return;
    m_ditherEnabled = enabled;
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setCamillaDitherType(const QString &type) {
    const QString clean = normalizeDitherType(type);
    if (m_ditherType == clean) return;
    m_ditherType = clean;
    publishDspSnapshot();
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setCamillaDitherBits(int bits) {
    const int clamped = std::clamp(bits, 8, 32);
    if (m_ditherBits == clamped) return;
    m_ditherBits = clamped;
    publishDspSnapshot();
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
    m_crossoverEnabled = false;
    m_ditherEnabled = false;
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
