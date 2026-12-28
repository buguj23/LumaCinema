#include "audio/PipeWireController.hpp"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/builder.h>
#include <spa/utils/dict.h>

#include <QDir>
#include <QFileInfo>
#include <QMap>
#include <QTimer>
#include <QVariantMap>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>

#ifdef Q_OS_UNIX
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace luma {

namespace {

constexpr double kPi = 3.14159265358979323846;

// Log-spaced 16 center frequencies (45 Hz -> 14 kHz) for musical turntable spectrum
constexpr std::array<float, PipeWireController::kSpectrumBands> kBandCenterHz = {
    48.0f, 75.0f, 115.0f, 175.0f, 260.0f, 380.0f, 540.0f, 760.0f,
    1080.0f, 1520.0f, 2150.0f, 3050.0f, 4300.0f, 6100.0f, 8800.0f, 13200.0f
};

// Direct Form II Transposed biquad filter (zero heap allocation, RT-safe!)
struct Biquad {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0;
    double a1 = 0.0, a2 = 0.0;
    double z1 = 0.0, z2 = 0.0;

    void reset() { z1 = z2 = 0.0; }

    inline double process(double x) {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

// Exact ITU-R BS.1770-4 K-weighting coefficient synthesizer for ANY sample rate (8 kHz .. 384 kHz):
//   Stage 1: +3.99984385 dB acoustic head-diffraction high-shelf (f0 = 1681.97445 Hz, Q = 0.70717524)
//   Stage 2: 2nd-order RLB high-pass filter (f0 = 38.1354709 Hz, Q = 0.50032704)
// At 48 kHz this matches ITU-R BS.1770-4 Tables 1 & 2 to >6 decimal digits; at 192 kHz scales accurately!
struct KWeightCoefs {
    Biquad shelf;
    Biquad hpf;

    static KWeightCoefs design(double sampleRate) {
        const double fs = std::clamp(sampleRate, 8000.0, 384000.0);
        KWeightCoefs c;

        // Stage 1: ITU-R BS.1770-4 pre-filter high-shelf (bilinear transform)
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

        // Stage 2: ITU-R BS.1770-4 RLB high-pass (bilinear transform)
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

// ITU-R BS.1770-4 channel weighting G_i (0.0 for LFE channel 3 in 5.1/7.1, 1.41 for surrounds Ls/Rs)
inline double bs1770ChannelGain(int chIndex, int totalChannels) {
    if (totalChannels <= 2) return 1.0;
    if (totalChannels >= 6) {
        if (chIndex == 3) return 0.0;                  // LFE excluded from loudness
        if (chIndex == 4 || chIndex == 5) return 1.41; // Ls, Rs (+1.5 dB)
    }
    return 1.0;
}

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

} // namespace

struct PipeWireController::HotplugImpl {
    static constexpr int kRingSize = 2048; // ~42.7 ms at 48 kHz -> Δf ≈ 23.4 Hz (ZERO 30 Hz spectral leakage!)
    static constexpr int kLufsBlocks = 40; // 40 x 10ms = exact 400ms ITU-R BS.1770-4 momentary loudness window!

    pw_thread_loop *loop = nullptr;
    pw_context *context = nullptr;
    pw_core *core = nullptr;
    pw_registry *registry = nullptr;
    spa_hook registryListener{};
    spa_hook coreListener{};
    QMap<uint32_t, QVariantMap> sinksById;
    uint32_t ownPlaybackNodeId = 0;
    QString ownPlaybackNodeName;
    std::shared_ptr<SafeEmitter<PipeWireController>> emitter;
    bool connected = false;
    std::atomic<bool> playbackActive{false};

    // On-demand RT monitor stream (ZERO allocations inside onMeterProcess!)
    pw_stream *meterStream = nullptr;
    spa_hook meterListener{};
    spa_audio_info_raw meterFormat{};
    double filterSampleRate = 0.0;
    std::array<Biquad, kMaxMeterChannels> kShelf{};
    std::array<Biquad, kMaxMeterChannels> kHpf{};

    // 400ms sliding energy accumulator (40 buckets of ~10ms each)
    std::array<double, kLufsBlocks> lufsBlockPower{};
    int lufsBlockIdx = 0;
    double curBlockSum = 0.0;
    int curBlockFrames = 0;
    int framesPer10ms = 480;

    // Decimated 2048-sample mono ring buffer for narrow-band Blackman-Harris Goertzel spectrum
    std::array<float, kRingSize> monoRing{};
    std::array<float, kRingSize> bhWindow{};
    int ringWrite = 0;
    int ringFilled = 0;
    int decimAccumCount = 0;
    float decimAccumSum = 0.0f;
    int samplesSinceSpecUpdate = 0;

    std::array<std::atomic<float>, kSpectrumBands> rtBands{};
    std::array<std::atomic<float>, kMaxMeterChannels> rtChannels{};
    std::atomic<float> rtLufs{-72.0f};
    std::atomic<float> rtPeak{0.0f};
    std::atomic<uint32_t> rtFrameCounter{0};

    HotplugImpl() {
        for (auto &b : rtBands) b.store(0.0f, std::memory_order_relaxed);
        for (auto &c : rtChannels) c.store(0.0f, std::memory_order_relaxed);
        lufsBlockPower.fill(0.0);
        monoRing.fill(0.0f);
        // Precompute 4-term Blackman-Harris window (-92 dB sidelobe suppression!)
        for (int i = 0; i < kRingSize; ++i) {
            const double p = (2.0 * kPi * i) / static_cast<double>(kRingSize - 1);
            bhWindow[static_cast<size_t>(i)] = static_cast<float>(
                0.35875 - 0.48829 * std::cos(p) + 0.14128 * std::cos(2.0 * p) - 0.01168 * std::cos(3.0 * p));
        }
    }

    void resetDsp(double sr) {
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
        if (!mediaClass) return;

        // Track our own LumaCinema playback output node so the monitor captures ONLY our app, not browsers/system!
        if (std::strcmp(mediaClass, "Stream/Output/Audio") == 0) {
#ifdef Q_OS_UNIX
            const char *pidStr = spa_dict_lookup(props, PW_KEY_APP_PROCESS_ID);
            const char *appName = spa_dict_lookup(props, PW_KEY_APP_NAME);
            const bool isOwnPid = pidStr && (std::strtol(pidStr, nullptr, 10) == static_cast<long>(::getpid()));
            const bool isOwnName = appName && (std::strcmp(appName, "LumaCinema") == 0);
            if (isOwnPid || isOwnName) {
                const char *nname = spa_dict_lookup(props, PW_KEY_NODE_NAME);
                hp->ownPlaybackNodeId = id;
                hp->ownPlaybackNodeName = nname ? QString::fromUtf8(nname) : QString();
            }
#endif
            return;
        }

        if (std::strcmp(mediaClass, "Audio/Sink") != 0) {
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
        if (id == hp->ownPlaybackNodeId) {
            hp->ownPlaybackNodeId = 0;
            hp->ownPlaybackNodeName.clear();
        }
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
            const double sr = (info.rate >= 8000u && info.rate <= 384000u) ? static_cast<double>(info.rate) : 48000.0;
            if (std::abs(sr - hp->filterSampleRate) > 1.0) {
                hp->resetDsp(sr);
            }
        }
    }

    static void onMeterProcess(void *data) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp || !hp->meterStream) return;
        pw_buffer *b = pw_stream_dequeue_buffer(hp->meterStream);
        if (!b) return;

        // If our player is paused/stopped, do NOT bleed other desktop apps' audio into LumaCinema's HUD!
        if (!hp->playbackActive.load(std::memory_order_relaxed)) {
            hp->rtLufs.store(-72.0f, std::memory_order_relaxed);
            hp->rtPeak.store(0.0f, std::memory_order_relaxed);
            for (int i = 0; i < kSpectrumBands; ++i) hp->rtBands[static_cast<size_t>(i)].store(0.0f, std::memory_order_relaxed);
            for (int c = 0; c < kMaxMeterChannels; ++c) hp->rtChannels[static_cast<size_t>(c)].store(0.0f, std::memory_order_relaxed);
            pw_stream_queue_buffer(hp->meterStream, b);
            return;
        }

        spa_buffer *buf = b->buffer;
        if (buf && buf->n_datas > 0 && buf->datas[0].data && buf->datas[0].chunk) {
            const float *samples = static_cast<const float *>(buf->datas[0].data);
            const uint32_t nBytes = buf->datas[0].chunk->size;
            const uint32_t ch = std::clamp<uint32_t>(hp->meterFormat.channels ? hp->meterFormat.channels : 2u, 1u, 8u);
            const uint32_t totalFloats = nBytes / sizeof(float);
            const uint32_t nFrames = totalFloats / ch;
            const double sampleRate = (hp->meterFormat.rate >= 8000u && hp->meterFormat.rate <= 384000u)
                                          ? static_cast<double>(hp->meterFormat.rate)
                                          : 48000.0;
            if (std::abs(sampleRate - hp->filterSampleRate) > 1.0) {
                hp->resetDsp(sampleRate);
            }

            if (nFrames >= 16) {
                // Integer decimation factor for Hi-Res rates (96kHz->2x, 192kHz->4x, 384kHz->8x) -> effFs ~48kHz!
                const int decim = std::max(1, static_cast<int>(std::floor(sampleRate / 52000.0 + 0.5)));
                const float effFs = static_cast<float>(sampleRate / static_cast<double>(decim));

                std::array<double, kMaxMeterChannels> chSumSq{};
                float peakAll = 0.0f;

                for (uint32_t i = 0; i < nFrames; ++i) {
                    float monoSample = 0.0f;
                    double kWeightedFramePower = 0.0;
                    for (uint32_t c = 0; c < ch; ++c) {
                        const float v = samples[i * ch + c];
                        const float av = std::abs(v);
                        if (av > peakAll) peakAll = av;
                        monoSample += v;
                        if (c < static_cast<uint32_t>(kMaxMeterChannels)) {
                            chSumSq[c] += static_cast<double>(v) * static_cast<double>(v);
                            const double kw = hp->kHpf[c].process(hp->kShelf[c].process(static_cast<double>(v)));
                            const double gi = bs1770ChannelGain(static_cast<int>(c), static_cast<int>(ch));
                            kWeightedFramePower += gi * kw * kw;
                        }
                    }

                    // Accumulate exact 400ms ITU-R BS.1770-4 momentary loudness sliding window
                    hp->curBlockSum += kWeightedFramePower;
                    hp->curBlockFrames += 1;
                    if (hp->curBlockFrames >= hp->framesPer10ms) {
                        hp->lufsBlockPower[static_cast<size_t>(hp->lufsBlockIdx)] =
                            hp->curBlockSum / static_cast<double>(hp->curBlockFrames);
                        hp->lufsBlockIdx = (hp->lufsBlockIdx + 1) % kLufsBlocks;
                        hp->curBlockSum = 0.0;
                        hp->curBlockFrames = 0;
                    }

                    // Anti-aliased boxcar decimation into 2048-sample mono spectrum ring buffer
                    hp->decimAccumSum += monoSample / static_cast<float>(ch);
                    hp->decimAccumCount += 1;
                    if (hp->decimAccumCount >= decim) {
                        hp->monoRing[static_cast<size_t>(hp->ringWrite)] =
                            hp->decimAccumSum / static_cast<float>(hp->decimAccumCount);
                        hp->ringWrite = (hp->ringWrite + 1) % kRingSize;
                        if (hp->ringFilled < kRingSize) hp->ringFilled += 1;
                        hp->decimAccumSum = 0.0f;
                        hp->decimAccumCount = 0;
                        hp->samplesSinceSpecUpdate += 1;
                    }
                }

                // Publish true ITU-R BS.1770-4 Momentary LUFS (-0.691 + 10*log10(mean_400ms(sum(G_i * z_i))))
                double mean400 = 0.0;
                for (double bp : hp->lufsBlockPower) mean400 += bp;
                mean400 /= static_cast<double>(kLufsBlocks);
                const float lufs = (mean400 > 1e-8)
                                       ? static_cast<float>(std::clamp(-0.691 + 10.0 * std::log10(mean400), -72.0, 0.0))
                                       : -72.0f;
                hp->rtLufs.store(lufs, std::memory_order_relaxed);
                hp->rtPeak.store(peakAll, std::memory_order_relaxed);
                for (uint32_t c = 0; c < static_cast<uint32_t>(kMaxMeterChannels); ++c) {
                    const float cRms = (c < ch) ? static_cast<float>(std::sqrt(chSumSq[c] / static_cast<double>(nFrames))) : 0.0f;
                    hp->rtChannels[c].store(cRms, std::memory_order_relaxed);
                }

                // Run narrow-band 2048-pt Blackman-Harris Goertzel every ~512 decimated samples (~94 Hz max)
                if (hp->ringFilled >= kRingSize && hp->samplesSinceSpecUpdate >= 512) {
                    hp->samplesSinceSpecUpdate = 0;
                    const int start = hp->ringWrite;
                    for (int bi = 0; bi < kSpectrumBands; ++bi) {
                        const float freq = kBandCenterHz[static_cast<size_t>(bi)];
                        if (freq >= effFs * 0.48f) {
                            hp->rtBands[static_cast<size_t>(bi)].store(0.0f, std::memory_order_relaxed);
                            continue;
                        }
                        const double omega = 2.0 * kPi * static_cast<double>(freq) / static_cast<double>(effFs);
                        const double coeff = 2.0 * std::cos(omega);
                        double s0 = 0.0, s1 = 0.0, s2 = 0.0;
                        for (int k = 0; k < kRingSize; ++k) {
                            const int idx = (start + k) & (kRingSize - 1);
                            const double x = static_cast<double>(hp->monoRing[static_cast<size_t>(idx)]
                                                                 * hp->bhWindow[static_cast<size_t>(k)]);
                            s0 = x + coeff * s1 - s2;
                            s2 = s1;
                            s1 = s0;
                        }
                        const double power = std::max(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2);
                        // Normalize by coherent gain of Blackman-Harris window (~0.35875 * N/2)
                        const double mag = std::sqrt(power) / (static_cast<double>(kRingSize) * 0.179375);
                        const double tilt = 1.0 + static_cast<double>(bi) * 0.10;
                        const double db = 20.0 * std::log10(std::max(1e-6, mag * tilt));
                        const float norm = static_cast<float>(std::clamp((db + 54.0) / 48.0, 0.0, 1.0));
                        hp->rtBands[static_cast<size_t>(bi)].store(norm, std::memory_order_relaxed);
                    }
                }
                hp->rtFrameCounter.fetch_add(1u, std::memory_order_release);
            }
        }
        pw_stream_queue_buffer(hp->meterStream, b);
    }
};

double PipeWireController::computeBs1770Lufs(const float *interleaved, int frames, int channels, double sampleRate) {
    if (!interleaved || frames <= 0 || channels <= 0 || sampleRate < 8000.0) return -72.0;
    const int ch = std::min(channels, kMaxMeterChannels);
    const KWeightCoefs coefs = KWeightCoefs::design(sampleRate);
    std::array<Biquad, kMaxMeterChannels> shelf{};
    std::array<Biquad, kMaxMeterChannels> hpf{};
    for (int c = 0; c < ch; ++c) {
        shelf[static_cast<size_t>(c)] = coefs.shelf;
        hpf[static_cast<size_t>(c)] = coefs.hpf;
    }
    // Skip brief filter warm-up (first 10% up to 25ms) when evaluating long steady-state buffers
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

PipeWireController::PipeWireController(QObject *parent)
    : QObject(parent),
      m_hotplug(std::make_unique<HotplugImpl>()),
      m_sofaPath(probeSystemSofaHrtf()),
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
        PW_KEY_NODE_PASSIVE, "true",
        nullptr);
    // Prefer capturing our own playback stream node (never other desktop apps) when discovered!
    if (!m_hotplug->ownPlaybackNodeName.isEmpty()) {
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, m_hotplug->ownPlaybackNodeName.toUtf8().constData());
    } else if (m_hotplug->ownPlaybackNodeId > 0) {
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, QByteArray::number(m_hotplug->ownPlaybackNodeId).constData());
    } else {
        pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");
    }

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

void PipeWireController::setPlaybackActive(bool active) {
    if (m_playbackActive == active) return;
    m_playbackActive = active;
    if (m_hotplug) {
        m_hotplug->playbackActive.store(active, std::memory_order_relaxed);
    }
}

void PipeWireController::setSpectrumEnabled(bool enabled) {
    if (m_spectrumEnabled == enabled) return;
    m_spectrumEnabled = enabled;
    if (!m_spectrumEnabled) {
        setSpectrumActive(false);
    }
    emit spectrumEnabledChanged();
}

void PipeWireController::setSpectrumActive(bool active) {
    const bool eff = active && m_spectrumEnabled;
    if (m_spectrumActive == eff) return;
    m_spectrumActive = eff;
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
        m_momentaryLufs = -72.0;
        m_peakDbfs = -72.0;
        emit meterUpdated();
    }
    emit spectrumActiveChanged();
}

void PipeWireController::publishMeterFrame() {
    if (!m_hotplug || !m_spectrumActive) return;

    for (int i = 0; i < kSpectrumBands; ++i) {
        const float target = m_hotplug->rtBands[static_cast<size_t>(i)].load(std::memory_order_relaxed);
        const float cur = m_smoothBands[static_cast<size_t>(i)];
        const float next = (target > cur) ? (cur + (target - cur) * 0.58f) : (cur * 0.82f);
        m_smoothBands[static_cast<size_t>(i)] = (next < 0.004f) ? 0.0f : next;
        m_spectrumBands[i] = static_cast<double>(m_smoothBands[static_cast<size_t>(i)]);
    }
    for (int c = 0; c < kMaxMeterChannels; ++c) {
        const float raw = m_hotplug->rtChannels[static_cast<size_t>(c)].load(std::memory_order_relaxed);
        const float db = 20.0f * std::log10(std::max(1e-5f, raw));
        const float norm = std::clamp((db + 54.0f) / 54.0f, 0.0f, 1.0f);
        const float cur = m_smoothChannels[static_cast<size_t>(c)];
        const float next = (norm > cur) ? (cur + (norm - cur) * 0.6f) : (cur * 0.84f);
        m_smoothChannels[static_cast<size_t>(c)] = (next < 0.004f) ? 0.0f : next;
        m_channelLevels[c] = static_cast<double>(m_smoothChannels[static_cast<size_t>(c)]);
    }

    const double targetLufs = std::clamp(static_cast<double>(m_hotplug->rtLufs.load(std::memory_order_relaxed)), -72.0, 0.0);
    const float pk = m_hotplug->rtPeak.load(std::memory_order_relaxed);
    const double targetPeak = (pk > 1e-4f) ? std::clamp(20.0 * std::log10(static_cast<double>(pk)), -72.0, 0.0) : -72.0;
    if (targetLufs <= -71.5 && m_momentaryLufs < -68.0) {
        m_momentaryLufs = -72.0;
    } else {
        m_momentaryLufs = m_momentaryLufs * 0.70 + targetLufs * 0.30;
    }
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

void PipeWireController::setLoudnormEnabled(bool enabled) {
    if (m_loudnormEnabled == enabled) return;
    m_loudnormEnabled = enabled;
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setSoxrEnabled(bool enabled) {
    if (m_soxrEnabled == enabled) return;
    m_soxrEnabled = enabled;
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setSelectedSink(const QString &sinkName) {
    const QString clean = sinkName.trimmed().isEmpty() ? QStringLiteral("auto") : sinkName.trimmed();
    if (m_selectedSink == clean) return;
    m_selectedSink = clean;
    emit stateChanged();
    emit selectedSinkChanged(m_selectedSink);
}

bool PipeWireController::hasLavfiFilter(const char *filterName) {
#ifdef Q_OS_UNIX
    using AvFilterGetByNameFn = const void *(*)(const char *);
    static AvFilterGetByNameFn fn = []() -> AvFilterGetByNameFn {
        if (void *sym = dlsym(RTLD_DEFAULT, "avfilter_get_by_name")) {
            return reinterpret_cast<AvFilterGetByNameFn>(sym);
        }
        static const char *kLibNames[] = {
            "libavfilter.so",
            "libavfilter.so.12",
            "libavfilter.so.11",
            "libavfilter.so.10",
            "libavfilter.so.9",
            "libavfilter.so.8",
        };
        for (const char *lib : kLibNames) {
            if (void *h = dlopen(lib, RTLD_LAZY | RTLD_LOCAL)) {
                if (void *sym = dlsym(h, "avfilter_get_by_name")) {
                    return reinterpret_cast<AvFilterGetByNameFn>(sym);
                }
            }
        }
        return nullptr;
    }();
    if (!fn || !filterName || !*filterName) {
        return true; // Unable to probe libavfilter symbol in current process -> defer to mpv runtime guard
    }
    return fn(filterName) != nullptr;
#else
    Q_UNUSED(filterName);
    return true;
#endif
}

bool PipeWireController::sofaHrtfAvailable() const {
    return !m_sofaPath.isEmpty() && hasLavfiFilter("sofalizer");
}

QString PipeWireController::buildMpvAudioFilter() const {
    if (m_passthroughEnabled) {
        return {};
    }

    QStringList lavfiParts;
    // Unified single-pass EQ + Dynamics (eliminates BUG-08 double +6.5 dB 2.2-2.4kHz nasal peak & dual alimiter!)
    if (m_nightModeEnabled) {
        const double vocalGain = std::max(2.5, m_dialogueBoostDb);
        lavfiParts << QStringLiteral("highpass=f=42")
                   << QStringLiteral("equalizer=f=2300:width_type=o:width=1.5:g=%1").arg(vocalGain, 0, 'f', 1)
                   << QStringLiteral("acompressor=threshold=-20dB:ratio=3.5:attack=15:release=180:knee=6:makeup=3.5dB")
                   << QStringLiteral("alimiter=limit=0.92:attack=5:release=50");
    } else if (m_dialogueBoostDb > 0.1) {
        lavfiParts << QStringLiteral("equalizer=f=2200:width_type=o:width=1.6:g=%1").arg(m_dialogueBoostDb, 0, 'f', 1)
                   << QStringLiteral("alimiter=limit=0.95:attack=5:release=50");
    }

    // LNX-15: FFmpeg `loudnorm` oversamples internally to 192 kHz double; ALWAYS follow with
    // `aresample=48000,aformat=sample_fmts=fltp` so DAC/PipeWire doesn't jump to 192 kHz!
    if (m_loudnormEnabled && hasLavfiFilter("loudnorm")) {
        lavfiParts << QStringLiteral("loudnorm=I=-16:TP=-1.5:LRA=11")
                   << QStringLiteral("aresample=48000")
                   << QStringLiteral("aformat=sample_fmts=fltp");
    }

    QStringList chain;
    if (!lavfiParts.isEmpty()) {
        chain << (QStringLiteral("lavfi=[") + lavfiParts.join(QLatin1Char(',')) + QLatin1Char(']'));
    }

    // LNX-15: Verify `sofalizer` / `bs2b` actually exist in system libavfilter before emitting into `af`
    // (missing filter otherwise causes mpv to drop the entire audio track to aid=no!)
    if (m_spatialProfile == QStringLiteral("headphones-sofa") && sofaHrtfAvailable()) {
        QString esc = m_sofaPath;
        esc.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
        esc.replace(QLatin1Char(':'), QStringLiteral("\\:"));
        esc.replace(QLatin1Char('\''), QStringLiteral("\\'"));
        chain << QStringLiteral("lavfi=[sofalizer=sofa='%1':type=freq:radius=1.5]").arg(esc);
    } else if ((m_spatialProfile == QStringLiteral("headphones-hrtf")
                || m_spatialProfile == QStringLiteral("headphones-crossfeed")
                || m_spatialProfile == QStringLiteral("headphones-sofa"))
               && hasLavfiFilter("bs2b")) {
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

QString PipeWireController::buildMpvResamplerOption() const {
    // LNX-04: mpv's --audio-swresample-o takes comma-separated FFmpeg AVOptions (NOT colon-separated)!
    return m_soxrEnabled ? QStringLiteral("resampler=soxr,precision=28") : QString();
}

} // namespace luma
