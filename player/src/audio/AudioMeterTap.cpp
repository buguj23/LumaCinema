#include "audio/AudioMeterTap.hpp"
#include "audio/PipeWireInit.hpp"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/builder.h>
#include <spa/utils/dict.h>

#include <QTimer>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>

#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

namespace luma {

namespace {

constexpr double kPi = 3.14159265358979323846;

constexpr std::array<float, AudioMeterTap::kSpectrumBands> kBandCenterHz = {
    48.0f, 75.0f, 115.0f, 175.0f, 260.0f, 380.0f, 540.0f, 760.0f,
    1080.0f, 1520.0f, 2150.0f, 3050.0f, 4300.0f, 6100.0f, 8800.0f, 13200.0f
};

struct Biquad {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0;
    double a1 = 0.0, a2 = 0.0;
    double z1 = 0.0, z2 = 0.0;

    inline double process(double x) noexcept {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

struct KWeightCoefs {
    Biquad shelf;
    Biquad hpf;

    static KWeightCoefs design(double sampleRate) {
        const double fs = std::clamp(sampleRate, 8000.0, 384000.0);
        KWeightCoefs c;

        constexpr double f0Shelf = 1681.974450955533;
        constexpr double gDb = 3.999843853973347;
        constexpr double qShelf = 0.7071752369554196;
        const double K1 = std::tan(kPi * f0Shelf / fs);
        const double Vh = std::pow(10.0, gDb / 20.0);
        const double Vb = std::pow(Vh, 0.4996667741545416);
        const double a0_1 = 1.0 + K1 / qShelf + K1 * K1;
        c.shelf.b0 = (Vh + Vb * K1 / qShelf + K1 * K1) / a0_1;
        c.shelf.b1 = 2.0 * (K1 * K1 - Vh) / a0_1;
        c.shelf.b2 = (Vh - Vb * K1 / qShelf + K1 * K1) / a0_1;
        c.shelf.a1 = 2.0 * (K1 * K1 - 1.0) / a0_1;
        c.shelf.a2 = (1.0 - K1 / qShelf + K1 * K1) / a0_1;

        constexpr double f0Hpf = 38.13547087602444;
        constexpr double qHpf = 0.5003270373238773;
        const double K2 = std::tan(kPi * f0Hpf / fs);
        const double a0_2 = 1.0 + K2 / qHpf + K2 * K2;
        c.hpf.b0 = 1.0 / a0_2;
        c.hpf.b1 = -2.0 / a0_2;
        c.hpf.b2 = 1.0 / a0_2;
        c.hpf.a1 = 2.0 * (K2 * K2 - 1.0) / a0_2;
        c.hpf.a2 = (1.0 - K2 / qHpf + K2 * K2) / a0_2;
        return c;
    }
};

inline double bs1770ChannelGain(int chIndex, int totalChannels) noexcept {
    if (totalChannels <= 2) return 1.0;
    if (totalChannels >= 6) {
        if (chIndex == 3) return 0.0;                  // LFE excluded
        if (chIndex == 4 || chIndex == 5) return 1.41; // Ls, Rs (+1.5 dB)
    }
    return 1.0;
}

} // namespace

struct AudioMeterTap::Impl {
    static constexpr int kRingSize = 2048;
    static constexpr int kLufsBlocks = 40; // 40 x 10ms = exact 400ms BS.1770-4 window

    pw_thread_loop *loop = nullptr;
    pw_context *context = nullptr;
    pw_core *core = nullptr;
    pw_registry *registry = nullptr;
    spa_hook registryListener{};
    pw_stream *stream = nullptr;
    spa_hook streamListener{};
    spa_audio_info_raw format{};
    uint32_t ownNodeId = 0;
    QString ownNodeName;

    double filterSampleRate = 0.0;
    std::array<Biquad, kMaxMeterChannels> kShelf{};
    std::array<Biquad, kMaxMeterChannels> kHpf{};
    std::array<double, kLufsBlocks> lufsBlockPower{};
    int lufsBlockIdx = 0;
    double curBlockSum = 0.0;
    int curBlockFrames = 0;
    int framesPer10ms = 480;

    std::array<float, kRingSize> monoRing{};
    std::array<float, kRingSize> bhWindow{};
    int ringWrite = 0;
    int ringFilled = 0;
    int decimAccumCount = 0;
    float decimAccumSum = 0.0f;
    int samplesSinceSpecUpdate = 0;

    std::atomic<bool> gateActive{false};
    std::array<std::atomic<float>, kSpectrumBands> rtBands{};
    std::array<std::atomic<float>, kMaxMeterChannels> rtChannels{};
    std::atomic<float> rtLufs{-72.0f};
    std::atomic<float> rtPeak{0.0f};

    Impl() {
        for (auto &b : rtBands) b.store(0.0f, std::memory_order_relaxed);
        for (auto &c : rtChannels) c.store(0.0f, std::memory_order_relaxed);
        lufsBlockPower.fill(0.0);
        monoRing.fill(0.0f);
        for (int i = 0; i < kRingSize; ++i) {
            const double p = (2.0 * kPi * i) / static_cast<double>(kRingSize - 1);
            bhWindow[static_cast<size_t>(i)] = static_cast<float>(
                0.35875 - 0.48829 * std::cos(p) + 0.14128 * std::cos(2.0 * p) - 0.01168 * std::cos(3.0 * p));
        }
    }

    void resetDsp(double sr) noexcept {
        filterSampleRate = sr;
        const KWeightCoefs coefs = KWeightCoefs::design(sr);
        for (int c = 0; c < kMaxMeterChannels; ++c) {
            kShelf[static_cast<size_t>(c)] = coefs.shelf;
            kHpf[static_cast<size_t>(c)] = coefs.hpf;
        }
        lufsBlockPower.fill(0.0);
        lufsBlockIdx = 0;
        curBlockSum = 0.0;
        curBlockFrames = 0;
        framesPer10ms = std::max(80, static_cast<int>(std::lround(sr * 0.010)));
        monoRing.fill(0.0f);
        ringWrite = 0;
        ringFilled = 0;
        decimAccumCount = 0;
        decimAccumSum = 0.0f;
        samplesSinceSpecUpdate = 0;
    }

    static void onRegistryGlobal(void *data, uint32_t id, uint32_t /*perms*/,
                                 const char *type, uint32_t /*ver*/, const spa_dict *props) {
        auto *im = static_cast<Impl *>(data);
        if (!im || !type || !props || std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0) return;
        const char *mediaClass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (!mediaClass || std::strcmp(mediaClass, "Stream/Output/Audio") != 0) return;
#ifdef Q_OS_UNIX
        const char *pidStr = spa_dict_lookup(props, PW_KEY_APP_PROCESS_ID);
        const char *appName = spa_dict_lookup(props, PW_KEY_APP_NAME);
        const bool isOwnPid = pidStr && (std::strtol(pidStr, nullptr, 10) == static_cast<long>(::getpid()));
        const bool isOwnName = appName && (std::strcmp(appName, "LumaCinema") == 0);
        if (isOwnPid || isOwnName) {
            const char *nname = spa_dict_lookup(props, PW_KEY_NODE_NAME);
            im->ownNodeId = id;
            im->ownNodeName = nname ? QString::fromUtf8(nname) : QString();
        }
#endif
    }

    static void onParamChanged(void *data, uint32_t id, const struct spa_pod *param) {
        auto *im = static_cast<Impl *>(data);
        if (!im || !param || id != SPA_PARAM_Format) return;
        spa_audio_info_raw info{};
        if (spa_format_audio_raw_parse(param, &info) >= 0) {
            im->format = info;
            const double sr = (info.rate >= 8000u && info.rate <= 384000u) ? static_cast<double>(info.rate) : 48000.0;
            if (std::abs(sr - im->filterSampleRate) > 1.0) {
                im->resetDsp(sr);
            }
        }
    }

    static void onProcess(void *data) {
        auto *im = static_cast<Impl *>(data);
        if (!im || !im->stream) return;
        pw_buffer *b = pw_stream_dequeue_buffer(im->stream);
        if (!b) return;

        if (!im->gateActive.load(std::memory_order_relaxed)) {
            im->rtLufs.store(-72.0f, std::memory_order_relaxed);
            im->rtPeak.store(0.0f, std::memory_order_relaxed);
            for (auto &band : im->rtBands) band.store(0.0f, std::memory_order_relaxed);
            for (auto &ch : im->rtChannels) ch.store(0.0f, std::memory_order_relaxed);
            pw_stream_queue_buffer(im->stream, b);
            return;
        }

        spa_buffer *buf = b->buffer;
        if (buf && buf->n_datas > 0 && buf->datas[0].data && buf->datas[0].chunk) {
            const float *samples = static_cast<const float *>(buf->datas[0].data);
            const uint32_t nBytes = buf->datas[0].chunk->size;
            const uint32_t ch = std::clamp<uint32_t>(im->format.channels ? im->format.channels : 2u, 1u, 8u);
            const uint32_t nFrames = (nBytes / sizeof(float)) / ch;
            const double sr = (im->format.rate >= 8000u && im->format.rate <= 384000u)
                                  ? static_cast<double>(im->format.rate)
                                  : 48000.0;
            if (std::abs(sr - im->filterSampleRate) > 1.0) {
                im->resetDsp(sr);
            }

            if (nFrames >= 16) {
                const int decim = std::max(1, static_cast<int>(std::floor(sr / 52000.0 + 0.5)));
                const float effFs = static_cast<float>(sr / static_cast<double>(decim));
                std::array<double, kMaxMeterChannels> chSumSq{};
                float peakAll = 0.0f;

                for (uint32_t i = 0; i < nFrames; ++i) {
                    float mono = 0.0f;
                    double kPow = 0.0;
                    for (uint32_t c = 0; c < ch; ++c) {
                        const float v = samples[i * ch + c];
                        peakAll = std::max(peakAll, std::abs(v));
                        mono += v;
                        if (c < static_cast<uint32_t>(kMaxMeterChannels)) {
                            chSumSq[c] += static_cast<double>(v) * static_cast<double>(v);
                            const double kw = im->kHpf[c].process(im->kShelf[c].process(static_cast<double>(v)));
                            kPow += bs1770ChannelGain(static_cast<int>(c), static_cast<int>(ch)) * kw * kw;
                        }
                    }

                    im->curBlockSum += kPow;
                    im->curBlockFrames += 1;
                    if (im->curBlockFrames >= im->framesPer10ms) {
                        im->lufsBlockPower[static_cast<size_t>(im->lufsBlockIdx)] =
                            im->curBlockSum / static_cast<double>(im->curBlockFrames);
                        im->lufsBlockIdx = (im->lufsBlockIdx + 1) % kLufsBlocks;
                        im->curBlockSum = 0.0;
                        im->curBlockFrames = 0;
                    }

                    im->decimAccumSum += mono / static_cast<float>(ch);
                    im->decimAccumCount += 1;
                    if (im->decimAccumCount >= decim) {
                        im->monoRing[static_cast<size_t>(im->ringWrite)] =
                            im->decimAccumSum / static_cast<float>(im->decimAccumCount);
                        im->ringWrite = (im->ringWrite + 1) % kRingSize;
                        if (im->ringFilled < kRingSize) im->ringFilled += 1;
                        im->decimAccumSum = 0.0f;
                        im->decimAccumCount = 0;
                        im->samplesSinceSpecUpdate += 1;
                    }
                }

                double mean400 = 0.0;
                for (double bp : im->lufsBlockPower) mean400 += bp;
                mean400 /= static_cast<double>(kLufsBlocks);
                const float lufs = (mean400 > 1e-8)
                                       ? static_cast<float>(std::clamp(-0.691 + 10.0 * std::log10(mean400), -72.0, 0.0))
                                       : -72.0f;
                im->rtLufs.store(lufs, std::memory_order_relaxed);
                im->rtPeak.store(peakAll, std::memory_order_relaxed);
                for (uint32_t c = 0; c < static_cast<uint32_t>(kMaxMeterChannels); ++c) {
                    const float rms = (c < ch) ? static_cast<float>(std::sqrt(chSumSq[c] / static_cast<double>(nFrames))) : 0.0f;
                    im->rtChannels[c].store(rms, std::memory_order_relaxed);
                }

                if (im->ringFilled >= kRingSize && im->samplesSinceSpecUpdate >= 512) {
                    im->samplesSinceSpecUpdate = 0;
                    const int start = im->ringWrite;
                    for (int bi = 0; bi < kSpectrumBands; ++bi) {
                        const float freq = kBandCenterHz[static_cast<size_t>(bi)];
                        if (freq >= effFs * 0.48f) {
                            im->rtBands[static_cast<size_t>(bi)].store(0.0f, std::memory_order_relaxed);
                            continue;
                        }
                        const double omega = 2.0 * kPi * static_cast<double>(freq) / static_cast<double>(effFs);
                        const double coeff = 2.0 * std::cos(omega);
                        double s0 = 0.0, s1 = 0.0, s2 = 0.0;
                        for (int k = 0; k < kRingSize; ++k) {
                            const int idx = (start + k) & (kRingSize - 1);
                            const double x = static_cast<double>(im->monoRing[static_cast<size_t>(idx)]
                                                                 * im->bhWindow[static_cast<size_t>(k)]);
                            s0 = x + coeff * s1 - s2;
                            s2 = s1;
                            s1 = s0;
                        }
                        const double power = std::max(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2);
                        const double mag = std::sqrt(power) / (static_cast<double>(kRingSize) * 0.179375);
                        const double tilt = 1.0 + static_cast<double>(bi) * 0.10;
                        const double db = 20.0 * std::log10(std::max(1e-6, mag * tilt));
                        const float norm = static_cast<float>(std::clamp((db + 54.0) / 48.0, 0.0, 1.0));
                        im->rtBands[static_cast<size_t>(bi)].store(norm, std::memory_order_relaxed);
                    }
                }
            }
        }
        pw_stream_queue_buffer(im->stream, b);
    }
};

double AudioMeterTap::computeBs1770Lufs(const float *interleaved, int frames, int channels, double sampleRate) {
    if (!interleaved || frames <= 0 || channels <= 0 || sampleRate < 8000.0) return -72.0;
    const int ch = std::min(channels, kMaxMeterChannels);
    const KWeightCoefs coefs = KWeightCoefs::design(sampleRate);
    std::array<Biquad, kMaxMeterChannels> shelf{};
    std::array<Biquad, kMaxMeterChannels> hpf{};
    for (int c = 0; c < ch; ++c) {
        shelf[static_cast<size_t>(c)] = coefs.shelf;
        hpf[static_cast<size_t>(c)] = coefs.hpf;
    }
    const int settle = std::min(frames / 5, static_cast<int>(sampleRate * 0.025));
    double weightedSum = 0.0;
    int counted = 0;
    for (int i = 0; i < frames; ++i) {
        double framePow = 0.0;
        for (int c = 0; c < ch; ++c) {
            const double x = static_cast<double>(interleaved[i * channels + c]);
            const double kw = hpf[static_cast<size_t>(c)].process(shelf[static_cast<size_t>(c)].process(x));
            framePow += bs1770ChannelGain(c, channels) * kw * kw;
        }
        if (i >= settle) {
            weightedSum += framePow;
            ++counted;
        }
    }
    if (counted <= 0) return -72.0;
    const double meanPower = weightedSum / static_cast<double>(counted);
    if (meanPower <= 1e-8) return -72.0;
    return std::clamp(-0.691 + 10.0 * std::log10(meanPower), -72.0, 0.0);
}

AudioMeterTap::AudioMeterTap(QObject *parent)
    : QObject(parent),
      m_impl(std::make_unique<Impl>()),
      m_emitter(std::make_shared<SafeEmitter<AudioMeterTap>>(this)) {
    m_spectrumBands.reserve(kSpectrumBands);
    for (int i = 0; i < kSpectrumBands; ++i) m_spectrumBands.append(0.0);
    m_channelLevels.reserve(kMaxMeterChannels);
    for (int i = 0; i < kMaxMeterChannels; ++i) m_channelLevels.append(0.0);

    m_uiTimer = new QTimer(this);
    m_uiTimer->setInterval(33);
    connect(m_uiTimer, &QTimer::timeout, this, &AudioMeterTap::publishFrame);
}

AudioMeterTap::~AudioMeterTap() {
    m_emitter->invalidate();
    if (m_uiTimer) m_uiTimer->stop();
    stopLoopAndStream();
}

void AudioMeterTap::setEnabled(bool enabled) {
    if (m_enabled == enabled) return;
    m_enabled = enabled;
    evaluateActivation();
}

void AudioMeterTap::setUiVisible(bool visible) {
    if (m_uiVisible == visible) return;
    m_uiVisible = visible;
    evaluateActivation();
}

void AudioMeterTap::setPlaybackActive(bool active) {
    if (m_playbackActive == active) return;
    m_playbackActive = active;
    evaluateActivation();
}

void AudioMeterTap::setSuppressed(bool suppressed) {
    if (m_suppressed == suppressed) return;
    m_suppressed = suppressed;
    evaluateActivation();
}

void AudioMeterTap::evaluateActivation() {
    const bool want = m_enabled && m_uiVisible && m_playbackActive && !m_suppressed;
    if (m_impl) {
        m_impl->gateActive.store(want, std::memory_order_relaxed);
    }
    if (want == m_streamActive) {
        return;
    }
    if (want) {
        startLoopAndStream();
        if (m_streamActive && m_uiTimer && !m_uiTimer->isActive()) {
            m_uiTimer->start();
        }
    } else {
        if (m_uiTimer) m_uiTimer->stop();
        stopLoopAndStream();
        resetPublishedMeters();
    }
    emit activeChanged(m_streamActive);
}

void AudioMeterTap::startLoopAndStream() {
    if (!m_impl || m_impl->loop) return;
    ensurePipeWireInitialized();
    m_impl->loop = pw_thread_loop_new("luma-audio-meter", nullptr);
    if (!m_impl->loop) return;
    m_impl->context = pw_context_new(pw_thread_loop_get_loop(m_impl->loop), nullptr, 0);
    if (!m_impl->context) {
        stopLoopAndStream();
        return;
    }
    m_impl->core = pw_context_connect(m_impl->context, nullptr, 0);
    if (!m_impl->core) {
        stopLoopAndStream();
        return;
    }

    m_impl->registry = pw_core_get_registry(m_impl->core, PW_VERSION_REGISTRY, 0);
    static const pw_registry_events kRegEvents = []() {
        pw_registry_events ev{};
        ev.version = PW_VERSION_REGISTRY_EVENTS;
        ev.global = &Impl::onRegistryGlobal;
        return ev;
    }();
    pw_registry_add_listener(m_impl->registry, &m_impl->registryListener, &kRegEvents, m_impl.get());

    pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "Music",
        PW_KEY_NODE_NAME, "lumacinema-spectrum-monitor",
        PW_KEY_NODE_PASSIVE, "true",
        nullptr);
    if (!m_impl->ownNodeName.isEmpty()) {
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, m_impl->ownNodeName.toUtf8().constData());
    } else if (m_impl->ownNodeId > 0) {
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, QByteArray::number(m_impl->ownNodeId).constData());
    } else {
        pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");
    }

    m_impl->stream = pw_stream_new(m_impl->core, "LumaCinema Audio Meter", props);
    if (!m_impl->stream) {
        stopLoopAndStream();
        return;
    }

    static const pw_stream_events kStreamEvents = []() {
        pw_stream_events ev{};
        ev.version = PW_VERSION_STREAM_EVENTS;
        ev.param_changed = &Impl::onParamChanged;
        ev.process = &Impl::onProcess;
        return ev;
    }();
    pw_stream_add_listener(m_impl->stream, &m_impl->streamListener, &kStreamEvents, m_impl.get());

    uint8_t buffer[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32;
    const spa_pod *params[1];
    params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);

    const uint32_t flags = static_cast<uint32_t>(
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS);
    if (pw_stream_connect(m_impl->stream, PW_DIRECTION_INPUT, PW_ID_ANY,
                          static_cast<pw_stream_flags>(flags), params, 1) < 0
        || pw_thread_loop_start(m_impl->loop) < 0) {
        stopLoopAndStream();
        return;
    }
    m_streamActive = true;
}

void AudioMeterTap::stopLoopAndStream() {
    if (!m_impl) return;
    if (m_impl->loop) {
        pw_thread_loop_lock(m_impl->loop);
        if (m_impl->stream) {
            spa_hook_remove(&m_impl->streamListener);
            pw_stream_disconnect(m_impl->stream);
            pw_stream_destroy(m_impl->stream);
            m_impl->stream = nullptr;
        }
        pw_thread_loop_unlock(m_impl->loop);
        pw_thread_loop_stop(m_impl->loop);
    }
    if (m_impl->registry) {
        spa_hook_remove(&m_impl->registryListener);
        pw_proxy_destroy(reinterpret_cast<pw_proxy *>(m_impl->registry));
        m_impl->registry = nullptr;
    }
    if (m_impl->core) {
        pw_core_disconnect(m_impl->core);
        m_impl->core = nullptr;
    }
    if (m_impl->context) {
        pw_context_destroy(m_impl->context);
        m_impl->context = nullptr;
    }
    if (m_impl->loop) {
        pw_thread_loop_destroy(m_impl->loop);
        m_impl->loop = nullptr;
    }
    m_streamActive = false;
}

void AudioMeterTap::resetPublishedMeters() {
    m_smoothBands.fill(0.0f);
    m_smoothChannels.fill(0.0f);
    for (int i = 0; i < kSpectrumBands; ++i) m_spectrumBands[i] = 0.0;
    for (int i = 0; i < kMaxMeterChannels; ++i) m_channelLevels[i] = 0.0;
    m_momentaryLufs = -72.0;
    m_peakDbfs = -72.0;
    emit meterUpdated();
}

void AudioMeterTap::publishFrame() {
    if (!m_impl || !m_streamActive) return;

    for (int i = 0; i < kSpectrumBands; ++i) {
        const float target = m_impl->rtBands[static_cast<size_t>(i)].load(std::memory_order_relaxed);
        const float cur = m_smoothBands[static_cast<size_t>(i)];
        const float next = (target > cur) ? (cur + (target - cur) * 0.58f) : (cur * 0.82f);
        m_smoothBands[static_cast<size_t>(i)] = (next < 0.004f) ? 0.0f : next;
        m_spectrumBands[i] = static_cast<double>(m_smoothBands[static_cast<size_t>(i)]);
    }
    for (int c = 0; c < kMaxMeterChannels; ++c) {
        const float raw = m_impl->rtChannels[static_cast<size_t>(c)].load(std::memory_order_relaxed);
        const float db = 20.0f * std::log10(std::max(1e-5f, raw));
        const float norm = std::clamp((db + 54.0f) / 54.0f, 0.0f, 1.0f);
        const float cur = m_smoothChannels[static_cast<size_t>(c)];
        const float next = (norm > cur) ? (cur + (norm - cur) * 0.60f) : (cur * 0.84f);
        m_smoothChannels[static_cast<size_t>(c)] = (next < 0.004f) ? 0.0f : next;
        m_channelLevels[c] = static_cast<double>(m_smoothChannels[static_cast<size_t>(c)]);
    }

    const double targetLufs = std::clamp(static_cast<double>(m_impl->rtLufs.load(std::memory_order_relaxed)), -72.0, 0.0);
    const float pk = m_impl->rtPeak.load(std::memory_order_relaxed);
    const double targetPeak = (pk > 1e-4f) ? std::clamp(20.0 * std::log10(static_cast<double>(pk)), -72.0, 0.0) : -72.0;
    if (targetLufs <= -71.5 && m_momentaryLufs < -68.0) {
        m_momentaryLufs = -72.0;
    } else {
        m_momentaryLufs = m_momentaryLufs * 0.70 + targetLufs * 0.30;
    }
    m_peakDbfs = (targetPeak > m_peakDbfs) ? targetPeak : (m_peakDbfs * 0.85 + targetPeak * 0.15);
    emit meterUpdated();
}

} // namespace luma
