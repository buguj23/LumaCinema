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
