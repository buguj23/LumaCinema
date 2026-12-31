#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QVector>
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace luma {

enum class PeqFilterType {
    Peak,
    LowShelf,
    HighShelf,
    LowPass,
    HighPass,
};

struct PeqBand {
    bool enabled = true;
    PeqFilterType type = PeqFilterType::Peak;
    double freqHz = 1000.0;
    double gainDb = 0.0;
    double q = 1.41;
};

struct FirConvolutionSpec {
    static constexpr uint32_t kMaxSupportedTaps = 131072;
    static constexpr double kVideoGroupDelayWarnMs = 150.0;

    bool enabled = false;
    QString impulsePath;
    uint32_t maxTaps = kMaxSupportedTaps;
    uint32_t measuredTaps = 0;
    uint32_t measuredPeakSample = 0;
    uint32_t measuredSampleRate = 0;
    uint32_t measuredChannels = 0;
    bool preferMinPhaseInVideo = true;
    double dryWet = 1.0;

    double estimatedGroupDelayMs(uint32_t activeSampleRateHz) const {
        if (!enabled || measuredTaps == 0) {
            return 0.0;
        }
        const uint32_t fs = (activeSampleRateHz >= 8000u)
                                ? activeSampleRateHz
                                : (measuredSampleRate >= 8000u ? measuredSampleRate : 48000u);
        const uint32_t effectivePeak = (measuredPeakSample > 0)
                                           ? std::min(measuredPeakSample, measuredTaps)
                                           : (measuredTaps / 2u);
        return (static_cast<double>(effectivePeak) * 1000.0) / static_cast<double>(fs);
    }
};

enum class SpatialMode {
    Stereo,
    Bs2b,
    SofaHrtf,
};

enum class LoudnessMode {
    Off,
    ReplayGainTrack,
    ReplayGainAlbum,
    EbuR128Live,
};

enum class ResamplerMode {
    Default,
    SoXR,
};

struct ResamplerSpec {
    ResamplerMode mode = ResamplerMode::Default;
    int precision = 28;                 // 20 (high), 28 (very high), 32 (ultra)
    bool cheby = false;
    bool linearPhase = true;            // phase_response: 50 (linear) vs 0 (minimum)
    uint32_t targetSampleRateHz = 0;    // 0 = preserve source sample rate
};

enum class PitchTempoEngine {
    ScaleTempo2,
    Rubberband,
};

enum class CrossoverFilterFamily {
    LinkwitzRiley,
    Butterworth,
};

struct CrossoverWay {
    QString name;                 // Optional descriptive label (e.g. "low", "mid", "high")
    uint32_t sourceChannel = 0;   // Input channel index (0 = L, 1 = R, ...)
    uint32_t outputChannel = 0;   // Output channel index (0..7)
    double lowCutHz = 0.0;        // High-pass corner frequency in Hz (0 = none)
    double highCutHz = 0.0;       // Low-pass corner frequency in Hz (0 = none)
    double gainDb = 0.0;          // Per-way trim gain in dB
    bool inverted = false;        // Optional polarity inversion
};

struct ActiveCrossoverSpec {
    bool enabled = false;
    CrossoverFilterFamily family = CrossoverFilterFamily::LinkwitzRiley;
    uint32_t order = 4;                   // Filter order (Linkwitz-Riley: even 2..8; Butterworth: 1..8)
    QVector<double> splitFrequenciesHz;   // Crossover split points (e.g. {80.0} for 2-way, {250.0, 2500.0} for 3-way)
    QVector<CrossoverWay> ways;           // Optional explicit output channel routing; derived from splitFrequenciesHz when empty

    bool isActive() const {
        return enabled && (!ways.isEmpty() || !splitFrequenciesHz.isEmpty());
    }

    uint32_t normalizedOrder() const {
        const uint32_t clamped = std::clamp<uint32_t>(order ? order : 4u, 1u, 8u);
        if (family == CrossoverFilterFamily::LinkwitzRiley) {
            const uint32_t even = (clamped % 2u == 0u) ? clamped : std::min<uint32_t>(clamped + 1u, 8u);
            return std::clamp<uint32_t>(even, 2u, 8u);
        }
        return clamped;
    }

    double estimatedGroupDelayMs() const {
        if (!isActive()) {
            return 0.0;
        }
        double lowestFreqHz = 0.0;
        auto considerFreq = [&lowestFreqHz](double f) {
            if (f >= 10.0 && f <= 96000.0) {
                lowestFreqHz = (lowestFreqHz <= 0.0) ? f : std::min(lowestFreqHz, f);
            }
        };
        if (!ways.isEmpty()) {
            for (const auto &w : ways) {
                considerFreq(w.lowCutHz);
                considerFreq(w.highCutHz);
            }
        } else {
            for (double f : splitFrequenciesHz) {
                considerFreq(f);
            }
        }
        if (lowestFreqHz <= 0.0) {
            return 0.0;
        }
        const double fc = std::clamp(lowestFreqHz, 20.0, 20000.0);
        const double n = static_cast<double>(normalizedOrder());
        // Characteristic IIR crossover group delay near the lowest crossover point (~0.1125 * N / fc)
        return (1000.0 * 0.1125 * n) / fc;
    }
};

enum class DitherType {
    None,
    Flat,
    Highpass,
    Lipshitz,
    Shibata,
    ShibataLow,
    Fweighted,
};

struct DitherSpec {
    bool enabled = false;
    uint32_t bits = 24;                    // Target output bit depth (e.g. 16 or 24; clamped to 8..32)
    DitherType type = DitherType::Lipshitz;
    double amplitude = 2.0;                // Dither amplitude in LSBs (used for Flat dither)
};

// Immutable DSP configuration snapshot published wait-free from UI/control thread.
struct DspConfigSnapshot {
    bool bypass = false;
    bool nightMode = false;
    double dialogueBoostDb = 0.0;

    bool peqEnabled = false;
    QVector<PeqBand> peqBands;
    double preampDb = 0.0;
    bool autoPreampHeadroom = true;

    FirConvolutionSpec fir;
    SpatialMode spatial = SpatialMode::Stereo;
    QString sofaPath;

    LoudnessMode loudness = LoudnessMode::Off;
    double loudnessTargetLufs = -16.0;
    bool truePeakLimiter = true;
    double truePeakCeilingDbfs = -1.0;

    ActiveCrossoverSpec crossover;
    DitherSpec dither;

    ResamplerSpec resampler;
    bool pitchCorrection = true;
    PitchTempoEngine pitchEngine = PitchTempoEngine::ScaleTempo2;

    // Parses standard AutoEQ / EqualizerAPO ParametricEQ.txt format:
    //   Preamp: -6.2 dB
    //   Filter 1: ON PK Fc 105 Hz Gain 4.1 dB Q 0.70
    //   Filter 2: ON LSC Fc 105 Hz Gain 5.5 dB Q 0.71
    //   Filter 3: ON HSC Fc 10000 Hz Gain -2.0 dB Q 0.71
    static QVector<PeqBand> parseAutoEqText(const QString &text, double *preampOut = nullptr) {
        QVector<PeqBand> bands;
        if (preampOut) {
            *preampOut = 0.0;
        }
        static const QRegularExpression kPreampRe(
            QStringLiteral(R"(^\s*Preamp\s*:\s*([+-]?\d+(?:\.\d+)?)\s*dB)"),
            QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression kFilterRe(
            QStringLiteral(R"(^\s*Filter\s+\d+\s*:\s*(ON|OFF)\s+(PK|LSC|HSC|LPQ|HPQ|LS|HS|LP|HP)\s+Fc\s+(\d+(?:\.\d+)?)\s*Hz\s+Gain\s+([+-]?\d+(?:\.\d+)?)\s*dB(?:\s+Q\s+(\d+(?:\.\d+)?))?)"),
            QRegularExpression::CaseInsensitiveOption);

        const QStringList lines = text.split(QLatin1Char('\n'));
        for (const QString &rawLine : lines) {
            const QString line = rawLine.trimmed();
            if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) {
                continue;
            }
            const auto pm = kPreampRe.match(line);
            if (pm.hasMatch()) {
                if (preampOut) {
                    *preampOut = std::clamp(pm.captured(1).toDouble(), -24.0, 12.0);
                }
                continue;
            }
            const auto fm = kFilterRe.match(line);
            if (!fm.hasMatch()) {
                continue;
            }
            PeqBand band;
            band.enabled = fm.captured(1).compare(QStringLiteral("ON"), Qt::CaseInsensitive) == 0;
            const QString kind = fm.captured(2).toUpper();
            if (kind == QStringLiteral("LSC") || kind == QStringLiteral("LS")) {
                band.type = PeqFilterType::LowShelf;
            } else if (kind == QStringLiteral("HSC") || kind == QStringLiteral("HS")) {
                band.type = PeqFilterType::HighShelf;
            } else if (kind == QStringLiteral("LPQ") || kind == QStringLiteral("LP")) {
                band.type = PeqFilterType::LowPass;
            } else if (kind == QStringLiteral("HPQ") || kind == QStringLiteral("HP")) {
                band.type = PeqFilterType::HighPass;
            } else {
                band.type = PeqFilterType::Peak;
            }
            band.freqHz = std::clamp(fm.captured(3).toDouble(), 10.0, 96000.0);
            band.gainDb = std::clamp(fm.captured(4).toDouble(), -24.0, 24.0);
            band.q = fm.captured(5).isEmpty() ? 0.707 : std::clamp(fm.captured(5).toDouble(), 0.1, 24.0);
            bands.append(band);
        }
        return bands;
    }
};

struct LavfiCapabilities {
    bool hasEqualizer = true;
    bool hasLowShelf = true;
    bool hasHighShelf = true;
    bool hasHighPass = true;
    bool hasLowPass = true;
    bool hasVolume = true;
    bool hasAcompressor = true;
    bool hasAlimiter = true;
    bool hasAresample = true;
    bool hasLoudnorm = false;
    bool hasBs2b = false;
    bool hasSofalizer = false;
    bool hasAfir = false;
    bool hasRubberband = false;
    bool hasSoxr = true;

    static LavfiCapabilities probeRuntime();
    static bool probeFilter(const char *filterName);
};

struct DspCompileResult {
    QString mpvAf;
    QString mpvResamplerOpts;
    QString mpvReplayGain = QStringLiteral("no");
    bool mpvPitchCorrection = true;
    QStringList activeStages;
    double estimatedLatencyMs = 0.0;
    bool inGraphCompensated = true;
    QString videoLatencyWarning;
    double effectivePreampDb = 0.0;

    QJsonObject toJson() const {
        QJsonArray stagesArr;
        for (const QString &s : activeStages) {
            stagesArr.append(s);
        }
        return QJsonObject{
            {QStringLiteral("mpvAf"), mpvAf},
            {QStringLiteral("mpvResamplerOpts"), mpvResamplerOpts},
            {QStringLiteral("mpvReplayGain"), mpvReplayGain},
            {QStringLiteral("mpvPitchCorrection"), mpvPitchCorrection},
            {QStringLiteral("activeStages"), stagesArr},
            {QStringLiteral("estimatedLatencyMs"), estimatedLatencyMs},
            {QStringLiteral("inGraphCompensated"), inGraphCompensated},
            {QStringLiteral("videoLatencyWarning"), videoLatencyWarning},
            {QStringLiteral("effectivePreampDb"), effectivePreampDb},
        };
    }
};

} // namespace luma
