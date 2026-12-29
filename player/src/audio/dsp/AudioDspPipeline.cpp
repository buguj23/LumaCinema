#include "audio/dsp/AudioDspPipeline.hpp"

#include <QFile>
#include <QFileInfo>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef Q_OS_UNIX
#include <dlfcn.h>
#endif

namespace luma {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr qint64 kMaxWavInspectBytes = 16 * 1024 * 1024; // 16 MiB cap

double dbToLinear(double db) noexcept {
    return std::pow(10.0, db / 20.0);
}

// Lightweight xorshift64* for RT-safe TPDF dither (zero allocs, branchless).
double nextUnitRandom(uint64_t &state) noexcept {
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    const uint64_t r = state * 2685821657736338717ULL;
    return static_cast<double>(r >> 11) * (1.0 / 9007199254740992.0);
}

uint16_t readU16Le(const uchar *p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readU32Le(const uchar *p) noexcept {
    return static_cast<uint32_t>(p[0])
         | (static_cast<uint32_t>(p[1]) << 8)
         | (static_cast<uint32_t>(p[2]) << 16)
         | (static_cast<uint32_t>(p[3]) << 24);
}

int32_t readS24Le(const uchar *p) noexcept {
    int32_t v = static_cast<int32_t>(p[0])
              | (static_cast<int32_t>(p[1]) << 8)
              | (static_cast<int32_t>(p[2]) << 16);
    if (v & 0x00800000) {
        v |= ~0x00FFFFFF;
    }
    return v;
}

} // namespace

bool LavfiCapabilities::probeFilter(const char *filterName) {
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
        return true; // Defer cleanly to mpv runtime self-healing if libavfilter isn't loaded yet
    }
    return fn(filterName) != nullptr;
#else
    Q_UNUSED(filterName);
    return true;
#endif
}

LavfiCapabilities LavfiCapabilities::probeRuntime() {
    LavfiCapabilities caps;
    caps.hasEqualizer = probeFilter("equalizer");
    caps.hasLowShelf = probeFilter("lowshelf");
    caps.hasHighShelf = probeFilter("highshelf");
    caps.hasHighPass = probeFilter("highpass");
    caps.hasLowPass = probeFilter("lowpass");
    caps.hasVolume = probeFilter("volume");
    caps.hasAcompressor = probeFilter("acompressor");
    caps.hasAlimiter = probeFilter("alimiter");
    caps.hasAresample = probeFilter("aresample");
    caps.hasLoudnorm = probeFilter("loudnorm");
    caps.hasBs2b = probeFilter("bs2b");
    caps.hasSofalizer = probeFilter("sofalizer");
    caps.hasAfir = probeFilter("afir");
    caps.hasRubberband = probeFilter("rubberband");
#ifdef Q_OS_UNIX
    // Probe libsoxr presence cleanly without pulling a hard link dependency.
    // Note: if libavfilter/libswresample is not loaded or libsoxr is statically linked,
    // default to true and rely on mpv's LNX-04 runtime self-healing fallback.
    static const bool kSoxrFound = []() {
        if (dlsym(RTLD_DEFAULT, "soxr_create") != nullptr) {
            return true;
        }
        for (const char *lib : {"libsoxr.so.0", "libsoxr.so"}) {
            if (void *h = dlopen(lib, RTLD_LAZY | RTLD_LOCAL)) {
                const bool ok = dlsym(h, "soxr_create") != nullptr;
                dlclose(h);
                if (ok) return true;
            }
        }
        return true;
    }();
    caps.hasSoxr = kSoxrFound;
#endif
    return caps;
}

AudioDspPipeline::AudioDspPipeline()
    : m_config(std::make_shared<DspConfigSnapshot>()) {
    rebuildRtSlotLocked(*m_config, 48000);
}

void AudioDspPipeline::publishConfig(std::shared_ptr<const DspConfigSnapshot> cfg) {
    if (!cfg) {
        cfg = std::make_shared<DspConfigSnapshot>();
    }
    std::lock_guard<std::mutex> lock(m_cfgMutex);
    m_config = std::move(cfg);
    rebuildRtSlotLocked(*m_config, 48000);
}

std::shared_ptr<const DspConfigSnapshot> AudioDspPipeline::currentConfig() const {
    std::lock_guard<std::mutex> lock(m_cfgMutex);
    return m_config;
}

void AudioDspPipeline::setExternalBridge(std::shared_ptr<IExternalDspBridge> bridge) {
    std::lock_guard<std::mutex> lock(m_cfgMutex);
    m_externalBridge = std::move(bridge);
}

std::shared_ptr<IExternalDspBridge> AudioDspPipeline::externalBridge() const {
    std::lock_guard<std::mutex> lock(m_cfgMutex);
    return m_externalBridge;
}

double AudioDspPipeline::externalBridgeLatencyMs() const {
    const auto bridge = externalBridge();
    // Use isActive() (not isConnected()) so deterministic chunk/FIR group delay is
    // supplied immediately at playback start before async WebSocket telemetry connects!
    if (bridge && bridge->isActive()) {
        return std::max(0.0, bridge->reportedLatencyMs());
    }
    return 0.0;
}

QString AudioDspPipeline::escapeLavfiPath(const QString &path) {
    QString esc = path;
    esc.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
    esc.replace(QLatin1Char(':'), QStringLiteral("\\:"));
    esc.replace(QLatin1Char('\''), QStringLiteral("\\'"));
    esc.replace(QLatin1Char(','), QStringLiteral("\\,"));
    esc.replace(QLatin1Char('['), QStringLiteral("\\["));
    esc.replace(QLatin1Char(']'), QStringLiteral("\\]"));
    return esc;
}

FirConvolutionSpec AudioDspPipeline::inspectWavImpulseResponse(const QString &wavPath,
                                                               bool preferMinPhaseInVideo) {
    FirConvolutionSpec spec;
    spec.impulsePath = wavPath.trimmed();
    spec.preferMinPhaseInVideo = preferMinPhaseInVideo;
    if (spec.impulsePath.isEmpty()) {
        return spec;
    }

    QFile f(spec.impulsePath);
    if (!f.exists() || f.size() < 44 || f.size() > kMaxWavInspectBytes || !f.open(QIODevice::ReadOnly)) {
        return spec;
    }
    const QByteArray bytes = f.readAll();
    const auto *raw = reinterpret_cast<const uchar *>(bytes.constData());
    const size_t len = static_cast<size_t>(bytes.size());
    if (len < 44 || std::memcmp(raw, "RIFF", 4) != 0 || std::memcmp(raw + 8, "WAVE", 4) != 0) {
        return spec;
    }

    uint16_t audioFmt = 0;
    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint16_t bitsPerSample = 0;
    size_t dataOffset = 0;
    size_t dataSize = 0;

    size_t pos = 12;
    while (pos + 8 <= len) {
        const uint32_t chunkSize = readU32Le(raw + pos + 4);
        const size_t payload = pos + 8;
        if (payload > len) break;
        const size_t avail = std::min<size_t>(chunkSize, len - payload);

        if (std::memcmp(raw + pos, "fmt ", 4) == 0 && avail >= 16) {
            audioFmt = readU16Le(raw + payload + 0);
            channels = readU16Le(raw + payload + 2);
            sampleRate = readU32Le(raw + payload + 4);
            bitsPerSample = readU16Le(raw + payload + 14);
        } else if (std::memcmp(raw + pos, "data", 4) == 0) {
            dataOffset = payload;
            dataSize = avail;
            break;
        }
        const size_t step = 8 + static_cast<size_t>(chunkSize) + (chunkSize & 1u);
        if (step == 0 || pos + step <= pos) break;
        pos += step;
    }

    const bool supportedFmt = (audioFmt == 1 || audioFmt == 3); // PCM or IEEE float
    if (!supportedFmt || channels == 0 || channels > 8 || sampleRate < 8000 || sampleRate > 384000
        || (bitsPerSample != 16 && bitsPerSample != 24 && bitsPerSample != 32 && bitsPerSample != 64)
        || dataOffset == 0 || dataSize == 0) {
        return spec;
    }

    const size_t bytesPerSample = static_cast<size_t>(bitsPerSample / 8);
    const size_t frameBytes = bytesPerSample * channels;
    if (frameBytes == 0) {
        return spec;
    }
    const size_t totalFrames = std::min<size_t>(dataSize / frameBytes, FirConvolutionSpec::kMaxSupportedTaps);
    if (totalFrames == 0) {
        return spec;
    }

    double peakMag = -1.0;
    size_t peakIdx = 0;
    for (size_t i = 0; i < totalFrames; ++i) {
        const uchar *fp = raw + dataOffset + i * frameBytes;
        double frameMag = 0.0;
        for (uint16_t c = 0; c < channels; ++c) {
            const uchar *sp = fp + c * bytesPerSample;
            double v = 0.0;
            if (audioFmt == 3 && bitsPerSample == 32) {
                float fv = 0.0f;
                std::memcpy(&fv, sp, sizeof(float));
                v = static_cast<double>(fv);
            } else if (audioFmt == 3 && bitsPerSample == 64) {
                double dv = 0.0;
                std::memcpy(&dv, sp, sizeof(double));
                v = dv;
            } else if (audioFmt == 1 && bitsPerSample == 16) {
                const int16_t sv = static_cast<int16_t>(readU16Le(sp));
                v = static_cast<double>(sv) / 32768.0;
            } else if (audioFmt == 1 && bitsPerSample == 24) {
                v = static_cast<double>(readS24Le(sp)) / 8388608.0;
            } else if (audioFmt == 1 && bitsPerSample == 32) {
                const int32_t sv = static_cast<int32_t>(readU32Le(sp));
                v = static_cast<double>(sv) / 2147483648.0;
            }
            if (std::isfinite(v)) {
                frameMag = std::max(frameMag, std::abs(v));
            }
        }
        if (frameMag > peakMag) {
            peakMag = frameMag;
            peakIdx = i;
        }
    }

    spec.enabled = true;
    spec.measuredTaps = static_cast<uint32_t>(totalFrames);
    spec.measuredPeakSample = static_cast<uint32_t>(peakIdx);
    spec.measuredSampleRate = sampleRate;
    spec.measuredChannels = channels;
    return spec;
}

DspCompileResult AudioDspPipeline::compileForMpv(const StreamAudioSpec &stream,
                                                 const LavfiCapabilities &caps) const {
    DspCompileResult out;
    const auto cfg = currentConfig();
    if (!cfg || cfg->bypass) {
        out.mpvReplayGain = QStringLiteral("no");
        out.mpvPitchCorrection = false;
        out.inGraphCompensated = true;
        return out;
    }

    const uint32_t nativeRate = (stream.sampleRateHz >= 8000u && stream.sampleRateHz <= 384000u)
                                    ? stream.sampleRateHz
                                    : 48000u;

    // 1. Pitch-preserving playback speed
    out.mpvPitchCorrection = cfg->pitchCorrection;

    // 2. Resampler options (LNX-04: strictly comma-separated AVOptions!)
    if (cfg->resampler.mode == ResamplerMode::SoXR && caps.hasSoxr) {
        const int prec = (cfg->resampler.precision >= 32) ? 32 : (cfg->resampler.precision >= 28 ? 28 : 20);
        QStringList rs;
        rs << QStringLiteral("resampler=soxr")
           << QStringLiteral("precision=%1").arg(prec);
        if (cfg->resampler.cheby) {
            rs << QStringLiteral("cheby=1");
        }
        if (!cfg->resampler.linearPhase) {
            rs << QStringLiteral("phase_response=0");
        }
        out.mpvResamplerOpts = rs.join(QLatin1Char(','));
        out.activeStages << QStringLiteral("soxr:%1bit").arg(prec);
        out.estimatedLatencyMs += cfg->resampler.linearPhase ? 6.0 : 1.5;
    }

    // 3. ReplayGain metadata vs live EBU R128 loudnorm
    if (cfg->loudness == LoudnessMode::ReplayGainTrack) {
        out.mpvReplayGain = QStringLiteral("track");
        out.activeStages << QStringLiteral("replaygain:track");
    } else if (cfg->loudness == LoudnessMode::ReplayGainAlbum) {
        out.mpvReplayGain = QStringLiteral("album");
        out.activeStages << QStringLiteral("replaygain:album");
    }

    // Compute automatic headroom preamp so positive PEQ / dialogue gains do not clip upstream of limiter
    double maxPositiveGain = 0.0;
    if (cfg->peqEnabled) {
        for (const auto &b : cfg->peqBands) {
            if (b.enabled && b.gainDb > maxPositiveGain) {
                maxPositiveGain = b.gainDb;
            }
        }
    }
    if (cfg->dialogueBoostDb > 0.1) {
        maxPositiveGain = std::max(maxPositiveGain, cfg->dialogueBoostDb);
    }
    double effectivePreamp = cfg->preampDb;
    if (cfg->autoPreampHeadroom && maxPositiveGain > 0.1) {
        effectivePreamp = std::min(effectivePreamp, -maxPositiveGain - 0.5);
    }
    effectivePreamp = std::clamp(effectivePreamp, -24.0, 12.0);
    out.effectivePreampDb = effectivePreamp;

    QStringList lavfiParts;
    bool modifiesGain = false;

    if (std::abs(effectivePreamp) > 0.05 && caps.hasVolume) {
        lavfiParts << QStringLiteral("volume=%1dB:precision=double").arg(effectivePreamp, 0, 'f', 2);
        out.activeStages << QStringLiteral("preamp:%1dB").arg(effectivePreamp, 0, 'f', 1);
        modifiesGain = true;
    }

    // 4. Parametric EQ / AutoEQ (10+ bands supported)
    if (cfg->peqEnabled && !cfg->peqBands.isEmpty()) {
        int activeBands = 0;
        for (const auto &b : cfg->peqBands) {
            if (!b.enabled) continue;
            if ((b.type == PeqFilterType::Peak || b.type == PeqFilterType::LowShelf || b.type == PeqFilterType::HighShelf)
                && std::abs(b.gainDb) < 0.05) {
                continue;
            }
            const double freq = std::clamp(b.freqHz, 10.0, static_cast<double>(nativeRate) * 0.47);
            const double q = std::clamp(b.q, 0.1, 24.0);
            const double gain = std::clamp(b.gainDb, -24.0, 24.0);
            if (b.type == PeqFilterType::Peak && caps.hasEqualizer) {
                lavfiParts << QStringLiteral("equalizer=f=%1:t=q:w=%2:g=%3")
                                  .arg(freq, 0, 'f', 1)
                                  .arg(q, 0, 'f', 3)
                                  .arg(gain, 0, 'f', 2);
                ++activeBands;
            } else if (b.type == PeqFilterType::LowShelf && caps.hasLowShelf) {
                lavfiParts << QStringLiteral("lowshelf=f=%1:t=q:w=%2:g=%3")
                                  .arg(freq, 0, 'f', 1)
                                  .arg(q, 0, 'f', 3)
                                  .arg(gain, 0, 'f', 2);
                ++activeBands;
            } else if (b.type == PeqFilterType::HighShelf && caps.hasHighShelf) {
                lavfiParts << QStringLiteral("highshelf=f=%1:t=q:w=%2:g=%3")
                                  .arg(freq, 0, 'f', 1)
                                  .arg(q, 0, 'f', 3)
                                  .arg(gain, 0, 'f', 2);
                ++activeBands;
            } else if (b.type == PeqFilterType::HighPass && caps.hasHighPass) {
                lavfiParts << QStringLiteral("highpass=f=%1:t=q:w=%2")
                                  .arg(freq, 0, 'f', 1)
                                  .arg(q, 0, 'f', 3);
                ++activeBands;
            } else if (b.type == PeqFilterType::LowPass && caps.hasLowPass) {
                lavfiParts << QStringLiteral("lowpass=f=%1:t=q:w=%2")
                                  .arg(freq, 0, 'f', 1)
                                  .arg(q, 0, 'f', 3);
                ++activeBands;
            }
        }
        if (activeBands > 0) {
            out.activeStages << QStringLiteral("peq:%1bands").arg(activeBands);
            modifiesGain = true;
        }
    }

    // 5. Unified single-pass Night Mode + Dialogue Boost (preserves BUG-08 anti-double-peak fix)
    if (cfg->nightMode && caps.hasAcompressor) {
        const double vocalGain = std::max(2.5, std::clamp(cfg->dialogueBoostDb, 0.0, 12.0));
        if (caps.hasHighPass) {
            lavfiParts << QStringLiteral("highpass=f=42");
        }
        if (caps.hasEqualizer) {
            lavfiParts << QStringLiteral("equalizer=f=2300:width_type=o:width=1.5:g=%1").arg(vocalGain, 0, 'f', 1);
        }
        lavfiParts << QStringLiteral("acompressor=threshold=-20dB:ratio=3.5:attack=15:release=180:knee=6:makeup=3.5dB");
        out.activeStages << QStringLiteral("night-mode");
        out.estimatedLatencyMs += 15.0;
        modifiesGain = true;
    } else if (cfg->dialogueBoostDb > 0.1 && caps.hasEqualizer) {
        lavfiParts << QStringLiteral("equalizer=f=2200:width_type=o:width=1.6:g=%1")
                          .arg(std::clamp(cfg->dialogueBoostDb, 0.0, 12.0), 0, 'f', 1);
        out.activeStages << QStringLiteral("dialogue:+%1dB").arg(cfg->dialogueBoostDb, 0, 'f', 1);
        modifiesGain = true;
    }

    // 6. Live EBU R128 loudnorm (preserving native stream sample rate! Fixes LNX-15 48kHz hardcode!)
    if (cfg->loudness == LoudnessMode::EbuR128Live && caps.hasLoudnorm) {
        const double targetLufs = std::clamp(cfg->loudnessTargetLufs, -24.0, -9.0);
        const double ceiling = std::clamp(cfg->truePeakCeilingDbfs, -6.0, -0.1);
        const uint32_t targetRate = (cfg->resampler.targetSampleRateHz >= 8000u)
                                        ? cfg->resampler.targetSampleRateHz
                                        : nativeRate;
        const QString lufsStr = (std::abs(targetLufs - std::round(targetLufs)) < 0.05)
                                    ? QString::number(static_cast<int>(std::llround(targetLufs)))
                                    : QString::number(targetLufs, 'f', 1);
        lavfiParts << QStringLiteral("loudnorm=I=%1:TP=%2:LRA=11")
                          .arg(lufsStr)
                          .arg(ceiling, 0, 'f', 1);
        if (caps.hasAresample) {
            if (cfg->resampler.mode == ResamplerMode::SoXR && caps.hasSoxr) {
                lavfiParts << QStringLiteral("aresample=%1:resampler=soxr:precision=28").arg(targetRate);
            } else {
                lavfiParts << QStringLiteral("aresample=%1").arg(targetRate);
            }
        }
        lavfiParts << QStringLiteral("aformat=sample_fmts=fltp");
        out.activeStages << QStringLiteral("ebu-r128-live:%1Hz").arg(targetRate);
        out.estimatedLatencyMs += 50.0;
        modifiesGain = true;
    } else if (cfg->resampler.targetSampleRateHz >= 8000u
               && cfg->resampler.targetSampleRateHz != nativeRate
               && caps.hasAresample) {
        if (cfg->resampler.mode == ResamplerMode::SoXR && caps.hasSoxr) {
            lavfiParts << QStringLiteral("aresample=%1:resampler=soxr:precision=%2")
                              .arg(cfg->resampler.targetSampleRateHz)
                              .arg(cfg->resampler.precision >= 28 ? 28 : 20);
        } else {
            lavfiParts << QStringLiteral("aresample=%1").arg(cfg->resampler.targetSampleRateHz);
        }
        out.activeStages << QStringLiteral("upsample:%1Hz").arg(cfg->resampler.targetSampleRateHz);
    }

    // 7. True Peak Limiter (guardrail when any gain stage is active)
    if (cfg->truePeakLimiter && modifiesGain && caps.hasAlimiter) {
        const double limitLin = std::clamp(dbToLinear(std::clamp(cfg->truePeakCeilingDbfs, -6.0, -0.1)), 0.5, 0.99);
        lavfiParts << QStringLiteral("alimiter=limit=%1:attack=5:release=50:level=disabled").arg(limitLin, 0, 'f', 4);
        out.activeStages << QStringLiteral("true-peak-limiter");
        out.estimatedLatencyMs += 5.0;
    }

    QStringList chain;
    if (!lavfiParts.isEmpty()) {
        chain << (QStringLiteral("lavfi=[") + lavfiParts.join(QLatin1Char(',')) + QLatin1Char(']'));
    }

    // 8. Partitioned FFT FIR Convolution via FFmpeg `afir` (automatic PTS latency compensation in mpv!)
    if (cfg->fir.enabled && !cfg->fir.impulsePath.isEmpty() && QFileInfo::exists(cfg->fir.impulsePath) && caps.hasAfir) {
        const double firDelayMs = cfg->fir.estimatedGroupDelayMs(nativeRate);
        if (!stream.isAudioOnly && firDelayMs > FirConvolutionSpec::kVideoGroupDelayWarnMs) {
            out.videoLatencyWarning = QStringLiteral(
                "Linear-phase FIR (%1 taps) adds ~%2 ms group delay; prefer minimum-phase IR for video playback")
                                          .arg(cfg->fir.measuredTaps)
                                          .arg(static_cast<int>(std::lround(firDelayMs)));
        }
        const QString escIr = escapeLavfiPath(cfg->fir.impulsePath);
        const double wet = std::clamp(cfg->fir.dryWet, 0.0, 1.0);
        const double dry = std::clamp(1.0 - wet, 0.0, 1.0);
        chain << QStringLiteral("lavfi=[amovie='%1'[ir];[in][ir]afir=dry=%2:wet=%3:gtype=gn]")
                     .arg(escIr)
                     .arg(dry, 0, 'f', 3)
                     .arg(wet, 0, 'f', 3);
        out.activeStages << QStringLiteral("fir:%1taps").arg(cfg->fir.measuredTaps);
        out.estimatedLatencyMs += firDelayMs;
    }

    // 9. Headphone Spatialization (SOFA HRTF -> bs2b fallback)
    if (cfg->spatial == SpatialMode::SofaHrtf && !cfg->sofaPath.isEmpty()
        && QFileInfo::exists(cfg->sofaPath) && caps.hasSofalizer) {
        chain << QStringLiteral("lavfi=[sofalizer=sofa='%1':type=freq:radius=1.5]")
                     .arg(escapeLavfiPath(cfg->sofaPath));
        out.activeStages << QStringLiteral("spatial:sofa-hrtf");
        out.estimatedLatencyMs += 8.0;
    } else if ((cfg->spatial == SpatialMode::Bs2b || cfg->spatial == SpatialMode::SofaHrtf) && caps.hasBs2b) {
        chain << QStringLiteral("lavfi=[aformat=channel_layouts=stereo,bs2b=profile=jmeier]");
        out.activeStages << QStringLiteral("spatial:bs2b");
    }

    // 10. Optional Rubberband high-quality pitch-preserving tempo engine
    if (cfg->pitchCorrection && cfg->pitchEngine == PitchTempoEngine::Rubberband && caps.hasRubberband) {
        chain << QStringLiteral("rubberband");
        out.activeStages << QStringLiteral("pitch:rubberband");
    }

    out.mpvAf = chain.join(QLatin1Char(','));
    out.inGraphCompensated = true;
    return out;
}

uint64_t AudioDspPipeline::reportedLatencySamples(uint32_t sampleRateHz) const {
    const uint32_t fs = (sampleRateHz >= 8000u && sampleRateHz <= 384000u) ? sampleRateHz : 48000u;
    const auto cfg = currentConfig();
    double totalMs = 0.0;
    if (cfg && !cfg->bypass) {
        if (cfg->fir.enabled) {
            totalMs += cfg->fir.estimatedGroupDelayMs(fs);
        }
        if (cfg->truePeakLimiter) {
            totalMs += 5.0;
        }
    }
    totalMs += externalBridgeLatencyMs();
    return static_cast<uint64_t>(std::llround((totalMs * static_cast<double>(fs)) / 1000.0));
}

bool AudioDspPipeline::isLatencyInGraphCompensated() const {
    return externalBridgeLatencyMs() <= 0.01;
}

AudioDspPipeline::RtBiquadCoef AudioDspPipeline::designBiquad(const PeqBand &band, double sampleRateHz) noexcept {
    RtBiquadCoef c;
    const double fs = std::clamp(sampleRateHz, 8000.0, 384000.0);
    const double f0 = std::clamp(band.freqHz, 10.0, fs * 0.47);
    const double q = std::clamp(band.q, 0.1, 24.0);
    const double w0 = 2.0 * kPi * f0 / fs;
    const double cosW0 = std::cos(w0);
    const double sinW0 = std::sin(w0);
    const double alpha = sinW0 / (2.0 * q);
    const double A = std::pow(10.0, band.gainDb / 40.0);

    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a0 = 1.0, a1 = 0.0, a2 = 0.0;
    switch (band.type) {
    case PeqFilterType::Peak:
        b0 = 1.0 + alpha * A;
        b1 = -2.0 * cosW0;
        b2 = 1.0 - alpha * A;
        a0 = 1.0 + alpha / A;
        a1 = -2.0 * cosW0;
        a2 = 1.0 - alpha / A;
        break;
    case PeqFilterType::LowShelf: {
        const double twoSqrtAAlpha = 2.0 * std::sqrt(A) * alpha;
        b0 = A * ((A + 1.0) - (A - 1.0) * cosW0 + twoSqrtAAlpha);
        b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * cosW0);
        b2 = A * ((A + 1.0) - (A - 1.0) * cosW0 - twoSqrtAAlpha);
        a0 = (A + 1.0) + (A - 1.0) * cosW0 + twoSqrtAAlpha;
        a1 = -2.0 * ((A - 1.0) + (A + 1.0) * cosW0);
        a2 = (A + 1.0) + (A - 1.0) * cosW0 - twoSqrtAAlpha;
        break;
    }
    case PeqFilterType::HighShelf: {
        const double twoSqrtAAlpha = 2.0 * std::sqrt(A) * alpha;
        b0 = A * ((A + 1.0) + (A - 1.0) * cosW0 + twoSqrtAAlpha);
        b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cosW0);
        b2 = A * ((A + 1.0) + (A - 1.0) * cosW0 - twoSqrtAAlpha);
        a0 = (A + 1.0) - (A - 1.0) * cosW0 + twoSqrtAAlpha;
        a1 = 2.0 * ((A - 1.0) - (A + 1.0) * cosW0);
        a2 = (A + 1.0) - (A - 1.0) * cosW0 - twoSqrtAAlpha;
        break;
    }
    case PeqFilterType::LowPass:
        b0 = (1.0 - cosW0) * 0.5;
        b1 = 1.0 - cosW0;
        b2 = (1.0 - cosW0) * 0.5;
        a0 = 1.0 + alpha;
        a1 = -2.0 * cosW0;
        a2 = 1.0 - alpha;
        break;
    case PeqFilterType::HighPass:
        b0 = (1.0 + cosW0) * 0.5;
        b1 = -(1.0 + cosW0);
        b2 = (1.0 + cosW0) * 0.5;
        a0 = 1.0 + alpha;
        a1 = -2.0 * cosW0;
        a2 = 1.0 - alpha;
        break;
    }

    if (std::abs(a0) > 1e-12) {
        c.b0 = b0 / a0;
        c.b1 = b1 / a0;
        c.b2 = b2 / a0;
        c.a1 = a1 / a0;
        c.a2 = a2 / a0;
    }
    return c;
}

void AudioDspPipeline::rebuildRtSlotLocked(const DspConfigSnapshot &cfg, uint32_t sampleRateHz) {
    const uint32_t nextIdx = 1u - m_rtActiveIdx.load(std::memory_order_relaxed);
    RtPlanSlot &slot = m_rtSlots[nextIdx];
    slot = RtPlanSlot{};
    slot.bypass = cfg.bypass;
    slot.designedSampleRate = sampleRateHz;
    slot.preampLinear = dbToLinear(std::clamp(cfg.preampDb, -24.0, 12.0));
    slot.limiterEnabled = cfg.truePeakLimiter;
    slot.limiterCeilingLinear = std::clamp(dbToLinear(std::clamp(cfg.truePeakCeilingDbfs, -6.0, -0.1)), 0.5, 0.999);

    int count = 0;
    if (!cfg.bypass && cfg.peqEnabled) {
        for (const auto &band : cfg.peqBands) {
            if (!band.enabled || count >= kMaxRtBiquads) continue;
            slot.coefs[static_cast<size_t>(count)] = designBiquad(band, static_cast<double>(sampleRateHz));
            ++count;
        }
    }
    slot.numBiquads = count;

    m_rtActiveIdx.store(nextIdx, std::memory_order_release);
    m_rtGeneration.fetch_add(1u, std::memory_order_release);
}

void AudioDspPipeline::processInterleavedF64(double *samples,
                                             uint32_t frames,
                                             uint32_t channels,
                                             uint32_t sampleRateHz) noexcept {
    if (!samples || frames == 0 || channels == 0) {
        return;
    }
    const uint32_t idx = m_rtActiveIdx.load(std::memory_order_acquire);
    const RtPlanSlot &slot = m_rtSlots[idx];
    if (slot.bypass) {
        return;
    }

    const uint32_t gen = m_rtGeneration.load(std::memory_order_acquire);
    if (gen != m_audioSeenGeneration || sampleRateHz != m_audioSampleRate) {
        m_audioSeenGeneration = gen;
        m_audioSampleRate = sampleRateHz;
        for (auto &b : m_rtStates) {
            for (auto &ch : b) {
                ch.z1 = 0.0;
                ch.z2 = 0.0;
            }
        }
    }

    const uint32_t chCount = std::min<uint32_t>(channels, static_cast<uint32_t>(kMaxRtChannels));
    constexpr double kTpdf24BitScale = 1.0 / 8388608.0; // 1 LSB at 24-bit

    for (uint32_t i = 0; i < frames; ++i) {
        for (uint32_t c = 0; c < chCount; ++c) {
            double x = samples[i * channels + c] * slot.preampLinear;
            for (int b = 0; b < slot.numBiquads; ++b) {
                const RtBiquadCoef &co = slot.coefs[static_cast<size_t>(b)];
                RtBiquadState &st = m_rtStates[static_cast<size_t>(b)][c];
                const double y = co.b0 * x + st.z1;
                st.z1 = co.b1 * x - co.a1 * y + st.z2;
                st.z2 = co.b2 * x - co.a2 * y;
                x = y;
            }
            if (slot.limiterEnabled) {
                const double ceil = slot.limiterCeilingLinear;
                if (x > ceil) {
                    x = ceil * std::tanh(x / ceil);
                } else if (x < -ceil) {
                    x = -ceil * std::tanh(-x / ceil);
                }
            }
            // Subtle 24-bit TPDF dither to prevent quantization distortion when converting f64 -> PCM
            const double dither = (nextUnitRandom(m_prngState) - nextUnitRandom(m_prngState)) * kTpdf24BitScale;
            samples[i * channels + c] = std::clamp(x + dither, -1.0, 1.0);
        }
    }
}

} // namespace luma
