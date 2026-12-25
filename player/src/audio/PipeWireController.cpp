#include "audio/PipeWireController.hpp"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/builder.h>
#include <spa/utils/dict.h>

#include <QMap>
#include <QTimer>
#include <QVariantMap>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>

namespace luma {

namespace {

constexpr double kPi = 3.14159265358979323846;

// Log-spaced 16 center frequencies (45 Hz -> 14 kHz) for musical turntable spectrum
constexpr std::array<float, PipeWireController::kSpectrumBands> kBandCenterHz = {
    48.0f, 75.0f, 115.0f, 175.0f, 260.0f, 380.0f, 540.0f, 760.0f,
    1080.0f, 1520.0f, 2150.0f, 3050.0f, 4300.0f, 6100.0f, 8800.0f, 13200.0f
};

} // namespace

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

    // On-demand RT monitor stream (ZERO allocations inside onMeterProcess!)
    pw_stream *meterStream = nullptr;
    spa_hook meterListener{};
    spa_audio_info_raw meterFormat{};
    std::array<std::atomic<float>, kSpectrumBands> rtBands{};
    std::array<std::atomic<float>, kMaxMeterChannels> rtChannels{};
    std::atomic<float> rtRms{0.0f};
    std::atomic<float> rtPeak{0.0f};
    std::atomic<uint32_t> rtFrameCounter{0};

    HotplugImpl() {
        for (auto &b : rtBands) b.store(0.0f, std::memory_order_relaxed);
        for (auto &c : rtChannels) c.store(0.0f, std::memory_order_relaxed);
    }

    void publish() const {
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
            emit self->stateChanged();
        });
    }

    static void onRegistryGlobal(void *data, uint32_t id, uint32_t /*permissions*/,
                                 const char *type, uint32_t /*version*/, const spa_dict *props) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp || !type || std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0 || !props) {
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
        entry[QStringLiteral("description")] = desc ? QString::fromUtf8(desc)
                                                    : (nick ? QString::fromUtf8(nick) : entry[QStringLiteral("name")]);
        hp->sinksById.insert(id, entry);
        hp->publish();
    }

    static void onRegistryGlobalRemove(void *data, uint32_t id) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp) return;
        if (hp->sinksById.remove(id) > 0) {
            hp->publish();
        }
    }

    static void onCoreError(void *data, uint32_t /*id*/, int /*seq*/, int /*res*/, const char * /*message*/) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp) return;
        hp->connected = false;
        hp->sinksById.clear();
        hp->publish();
        if (hp->emitter) {
            hp->emitter->post([](PipeWireController *self) {
                self->scheduleReconnect();
            });
        }
    }

    static void onMeterParamChanged(void *data, uint32_t id, const struct spa_pod *param) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp || !param || id != SPA_PARAM_Format) return;
        spa_audio_info_raw info{};
        if (spa_format_audio_raw_parse(param, &info) >= 0) {
            hp->meterFormat = info;
        }
    }

    static void onMeterProcess(void *data) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp || !hp->meterStream) return;
        pw_buffer *b = pw_stream_dequeue_buffer(hp->meterStream);
        if (!b) return;

        spa_buffer *buf = b->buffer;
        if (buf && buf->n_datas > 0 && buf->datas[0].data && buf->datas[0].chunk) {
            const float *samples = static_cast<const float *>(buf->datas[0].data);
            const uint32_t nBytes = buf->datas[0].chunk->size;
            const uint32_t ch = std::clamp<uint32_t>(hp->meterFormat.channels ? hp->meterFormat.channels : 2u, 1u, 8u);
            const uint32_t totalFloats = nBytes / sizeof(float);
            const uint32_t nFrames = totalFloats / ch;
            const float sampleRate = (hp->meterFormat.rate >= 8000u && hp->meterFormat.rate <= 384000u)
                                         ? static_cast<float>(hp->meterFormat.rate)
                                         : 48000.0f;

            if (nFrames >= 32) {
                // 1. Per-channel RMS & overall peak + RMS (stack-only, zero heap allocations)
                std::array<float, kMaxMeterChannels> chSumSq{};
                float sumSqAll = 0.0f;
                float peakAll = 0.0f;
                const uint32_t monoCount = std::min<uint32_t>(nFrames, 256u);
                std::array<float, 256> mono{};

                for (uint32_t i = 0; i < nFrames; ++i) {
                    float m = 0.0f;
                    for (uint32_t c = 0; c < ch; ++c) {
                        const float v = samples[i * ch + c];
                        const float av = std::abs(v);
                        if (av > peakAll) peakAll = av;
                        sumSqAll += v * v;
                        if (c < kMaxMeterChannels) chSumSq[c] += v * v;
                        m += v;
                    }
                    if (i < monoCount) {
                        // Hann window for clean spectral leakage suppression
                        const float w = 0.5f * (1.0f - std::cos(2.0f * static_cast<float>(kPi) * i / (monoCount - 1)));
                        mono[i] = (m / static_cast<float>(ch)) * w;
                    }
                }

                const float rmsAll = std::sqrt(sumSqAll / static_cast<float>(std::max<uint32_t>(1u, nFrames * ch)));
                hp->rtRms.store(rmsAll, std::memory_order_relaxed);
                hp->rtPeak.store(peakAll, std::memory_order_relaxed);
                for (uint32_t c = 0; c < kMaxMeterChannels; ++c) {
                    const float cRms = (c < ch) ? std::sqrt(chSumSq[c] / static_cast<float>(nFrames)) : 0.0f;
                    hp->rtChannels[c].store(cRms, std::memory_order_relaxed);
                }

                // 2. 16-band Goertzel resonator bank (O(16 * 256) = ~4k FLOPs, < 3 microseconds on CPU!)
                for (int bi = 0; bi < kSpectrumBands; ++bi) {
                    const float freq = kBandCenterHz[bi];
                    const float omega = 2.0f * static_cast<float>(kPi) * freq / sampleRate;
                    const float coeff = 2.0f * std::cos(omega);
                    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f;
                    for (uint32_t i = 0; i < monoCount; ++i) {
                        s0 = mono[i] + coeff * s1 - s2;
                        s2 = s1;
                        s1 = s0;
                    }
                    const float power = std::max(0.0f, s1 * s1 + s2 * s2 - coeff * s1 * s2);
                    const float mag = std::sqrt(power) / (static_cast<float>(monoCount) * 0.25f);
                    // Perceptual dB scaling (-54 dB .. -4 dB -> 0.0 .. 1.0) with slight high-freq tilt compensation
                    const float tilt = 1.0f + static_cast<float>(bi) * 0.14f;
                    const float db = 20.0f * std::log10(std::max(1e-5f, mag * tilt));
                    const float norm = std::clamp((db + 52.0f) / 46.0f, 0.0f, 1.0f);
                    hp->rtBands[bi].store(norm, std::memory_order_relaxed);
                }
                hp->rtFrameCounter.fetch_add(1u, std::memory_order_release);
            }
        }
        pw_stream_queue_buffer(hp->meterStream, b);
    }
};

PipeWireController::PipeWireController(QObject *parent)
    : QObject(parent),
      m_hotplug(std::make_unique<HotplugImpl>()),
      m_emitter(std::make_shared<SafeEmitter<PipeWireController>>(this)) {
    pw_init(nullptr, nullptr);
    const char *ver = pw_get_library_version();
    if (ver) {
        m_runtimeVersion = QString::fromUtf8(ver);
        m_available = true;
    }

    m_spectrumBands.reserve(kSpectrumBands);
    for (int i = 0; i < kSpectrumBands; ++i) m_spectrumBands.append(0.0);
    m_channelLevels.reserve(kMaxMeterChannels);
    for (int i = 0; i < kMaxMeterChannels; ++i) m_channelLevels.append(0.0);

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

    m_meterTimer = new QTimer(this);
    m_meterTimer->setInterval(33); // ~30 Hz smooth UI meter cadence (ONLY runs when spectrumActive!)
    connect(m_meterTimer, &QTimer::timeout, this, &PipeWireController::publishMeterFrame);

    startHotplugLoop();
}

PipeWireController::~PipeWireController() {
    m_emitter->invalidate();
    if (m_meterTimer) m_meterTimer->stop();
    if (m_reconnectTimer) m_reconnectTimer->stop();
    stopHotplugLoop();
    m_hotplug.reset();
    // Do NOT call pw_deinit() here: libmpv or other in-process PipeWire clients may still hold global state!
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
        return;
    }

    if (m_spectrumActive) {
        pw_thread_loop_lock(m_hotplug->loop);
        startMeterStreamLocked();
        pw_thread_loop_unlock(m_hotplug->loop);
    }
}

void PipeWireController::startMeterStreamLocked() {
    if (!m_hotplug || !m_hotplug->core || m_hotplug->meterStream) return;

    pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "Music",
        PW_KEY_NODE_NAME, "lumacinema-spectrum-monitor",
        PW_KEY_STREAM_CAPTURE_SINK, "true",
        PW_KEY_NODE_PASSIVE, "true",
        nullptr);

    m_hotplug->meterStream = pw_stream_new(m_hotplug->core, "LumaCinema Audio Meter", props);
    if (!m_hotplug->meterStream) return;

    static const pw_stream_events kMeterEvents = []() {
        pw_stream_events ev{};
        ev.version = PW_VERSION_STREAM_EVENTS;
        ev.param_changed = &HotplugImpl::onMeterParamChanged;
        ev.process = &HotplugImpl::onMeterProcess;
        return ev;
    }();
    pw_stream_add_listener(m_hotplug->meterStream, &m_hotplug->meterListener, &kMeterEvents, m_hotplug.get());

    uint8_t buffer[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32;
    const spa_pod *params[1];
    params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);

    const uint32_t flags = static_cast<uint32_t>(
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS);
    if (pw_stream_connect(m_hotplug->meterStream, PW_DIRECTION_INPUT, PW_ID_ANY,
                          static_cast<pw_stream_flags>(flags), params, 1) < 0) {
        pw_stream_destroy(m_hotplug->meterStream);
        m_hotplug->meterStream = nullptr;
    }
}

void PipeWireController::stopMeterStreamLocked() {
    if (!m_hotplug || !m_hotplug->meterStream) return;
    spa_hook_remove(&m_hotplug->meterListener);
    pw_stream_disconnect(m_hotplug->meterStream);
    pw_stream_destroy(m_hotplug->meterStream);
    m_hotplug->meterStream = nullptr;
}

void PipeWireController::stopHotplugLoop() {
    if (!m_hotplug) return;
    if (m_hotplug->loop) {
        pw_thread_loop_lock(m_hotplug->loop);
        stopMeterStreamLocked();
        pw_thread_loop_unlock(m_hotplug->loop);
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

void PipeWireController::setSpectrumActive(bool active) {
    if (m_spectrumActive == active) return;
    m_spectrumActive = active;
    if (m_hotplug && m_hotplug->loop && m_hotplug->connected) {
        pw_thread_loop_lock(m_hotplug->loop);
        if (m_spectrumActive) startMeterStreamLocked();
        else stopMeterStreamLocked();
        pw_thread_loop_unlock(m_hotplug->loop);
    }
    if (m_spectrumActive) {
        if (m_meterTimer && !m_meterTimer->isActive()) m_meterTimer->start();
    } else {
        if (m_meterTimer) m_meterTimer->stop();
        m_smoothBands.fill(0.0f);
        m_smoothChannels.fill(0.0f);
        for (int i = 0; i < kSpectrumBands; ++i) m_spectrumBands[i] = 0.0;
        for (int i = 0; i < kMaxMeterChannels; ++i) m_channelLevels[i] = 0.0;
        m_momentaryLufs = -60.0;
        m_peakDbfs = -60.0;
        emit meterUpdated();
    }
    emit spectrumActiveChanged();
}

void PipeWireController::publishMeterFrame() {
    if (!m_hotplug || !m_spectrumActive) return;

    for (int i = 0; i < kSpectrumBands; ++i) {
        const float target = m_hotplug->rtBands[i].load(std::memory_order_relaxed);
        // Fast attack, smooth ballistics decay (studio PPM feel)
        const float cur = m_smoothBands[i];
        const float next = (target > cur) ? (cur + (target - cur) * 0.58f) : (cur * 0.82f);
        m_smoothBands[i] = (next < 0.004f) ? 0.0f : next;
        m_spectrumBands[i] = static_cast<double>(m_smoothBands[i]);
    }
    for (int c = 0; c < kMaxMeterChannels; ++c) {
        const float raw = m_hotplug->rtChannels[c].load(std::memory_order_relaxed);
        const float db = 20.0f * std::log10(std::max(1e-5f, raw));
        const float norm = std::clamp((db + 54.0f) / 54.0f, 0.0f, 1.0f);
        const float cur = m_smoothChannels[c];
        const float next = (norm > cur) ? (cur + (norm - cur) * 0.6f) : (cur * 0.84f);
        m_smoothChannels[c] = (next < 0.004f) ? 0.0f : next;
        m_channelLevels[c] = static_cast<double>(m_smoothChannels[c]);
    }

    const float rms = m_hotplug->rtRms.load(std::memory_order_relaxed);
    const float pk = m_hotplug->rtPeak.load(std::memory_order_relaxed);
    const double targetLufs = std::clamp(20.0 * std::log10(std::max(1e-4, static_cast<double>(rms))) - 0.691, -60.0, 0.0);
    const double targetPeak = std::clamp(20.0 * std::log10(std::max(1e-4, static_cast<double>(pk))), -60.0, 0.0);
    m_momentaryLufs = m_momentaryLufs * 0.72 + targetLufs * 0.28;
    m_peakDbfs = (targetPeak > m_peakDbfs) ? targetPeak : (m_peakDbfs * 0.85 + targetPeak * 0.15);

    emit meterUpdated();
}

void PipeWireController::refreshSinks() {
    if (!m_hotplug || !m_hotplug->loop || !m_hotplug->core) {
        startHotplugLoop();
        return;
    }
    pw_thread_loop_lock(m_hotplug->loop);
    pw_core_sync(m_hotplug->core, PW_ID_CORE, 0);
    m_hotplug->publish();
    pw_thread_loop_unlock(m_hotplug->loop);
}

void PipeWireController::setPassthroughEnabled(bool enabled) {
    if (m_passthroughEnabled == enabled) return;
    m_passthroughEnabled = enabled;
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setNightModeEnabled(bool enabled) {
    if (m_nightModeEnabled == enabled) return;
    m_nightModeEnabled = enabled;
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setDialogueBoostDb(double db) {
    db = std::clamp(db, 0.0, 12.0);
    if (qFuzzyCompare(m_dialogueBoostDb + 1.0, db + 1.0)) return;
    m_dialogueBoostDb = db;
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setSpatialProfile(const QString &profile) {
    if (m_spatialProfile == profile) return;
    m_spatialProfile = profile;
    emit stateChanged();
    emit audioConfigChanged();
}

QString PipeWireController::buildMpvAudioFilter() const {
    if (m_passthroughEnabled) {
        return {};
    }

    QStringList chain;
    if (m_nightModeEnabled) {
        // Midnight Screening smooth soft-knee compressor + gentle vocal clarity + transparent true-peak limiter
        // (Zero breathing/pumping artifacts unlike aggressive dynaudnorm!)
        chain << QStringLiteral("lavfi=[highpass=f=42,equalizer=f=2400:width_type=o:width=1.4:g=2.5,acompressor=threshold=-20dB:ratio=3.5:attack=15:release=180:knee=6:makeup=3.5dB,alimiter=limit=0.90:attack=5:release=50]");
    }
    if (m_dialogueBoostDb > 0.1) {
        // Presence-band dialogue EQ followed by transparent true-peak limiter to prevent digital clipping
        chain << QStringLiteral("lavfi=[equalizer=f=2200:width_type=o:width=1.6:g=%1,alimiter=limit=0.95]")
                     .arg(m_dialogueBoostDb, 0, 'f', 1);
    }
    if (m_spatialProfile == QStringLiteral("headphones-hrtf") || m_spatialProfile == QStringLiteral("headphones-crossfeed")) {
        // Jan Meier natural headphone crossfeed (preserves stereo imaging without artificial reverb)
        chain << QStringLiteral("lavfi=[aformat=channel_layouts=stereo,bs2b=profile=jmeier]");
    }
    return chain.join(QLatin1Char(','));
}

QString PipeWireController::buildMpvSpdifOption() const {
    if (!m_passthroughEnabled) {
        return QString();
    }
    return QStringLiteral("ac3,eac3,dts,dts-hd,truehd,dsd");
}

} // namespace luma
