#include "audio/dsp/CamillaDspManager.hpp"

#include <QFileInfo>
#include <algorithm>
#include <cmath>
#include <map>

namespace luma {

namespace {

QString formatNum(double v, int prec = 4) {
    return QString::number(v, 'f', prec);
}


QVector<CrossoverWay> resolveCrossoverWays(const DspConfigSnapshot &dsp, uint32_t inputChannels, uint32_t outRate) {
    QVector<CrossoverWay> resolved;
    if (dsp.bypass || !dsp.crossover.isActive()) {
        return resolved;
    }
    const double maxFreq = static_cast<double>(outRate) * 0.47;
    if (!dsp.crossover.ways.isEmpty()) {
        resolved.reserve(dsp.crossover.ways.size());
        for (const auto &w : dsp.crossover.ways) {
            CrossoverWay item = w;
            item.sourceChannel = std::min<uint32_t>(w.sourceChannel, inputChannels - 1u);
            item.outputChannel = std::min<uint32_t>(w.outputChannel, 7u);
            item.lowCutHz = (w.lowCutHz >= 10.0) ? std::clamp(w.lowCutHz, 10.0, maxFreq) : 0.0;
            item.highCutHz = (w.highCutHz >= 10.0) ? std::clamp(w.highCutHz, 10.0, maxFreq) : 0.0;
            if (item.lowCutHz > 0.0 && item.highCutHz > 0.0 && item.lowCutHz >= item.highCutHz) {
                item.highCutHz = 0.0;
            }
            item.gainDb = std::clamp(w.gainDb, -24.0, 24.0);
            resolved.append(item);
        }
        return resolved;
    }

    QVector<double> splits;
    for (double f : dsp.crossover.splitFrequenciesHz) {
        if (f >= 10.0 && f <= maxFreq) {
            splits.append(f);
        }
    }
    if (splits.isEmpty()) {
        return resolved;
    }
    std::sort(splits.begin(), splits.end());
    QVector<double> uniqueSplits;
    for (double f : splits) {
        if (uniqueSplits.isEmpty() || std::abs(f - uniqueSplits.last()) >= 0.5) {
            uniqueSplits.append(f);
        }
    }

    const int bands = uniqueSplits.size() + 1;
    for (int bandIdx = 0; bandIdx < bands; ++bandIdx) {
        const double lowCut = (bandIdx == 0) ? 0.0 : uniqueSplits.at(bandIdx - 1);
        const double highCut = (bandIdx + 1 == bands) ? 0.0 : uniqueSplits.at(bandIdx);
        for (uint32_t ch = 0; ch < inputChannels; ++ch) {
            const uint32_t outCh = static_cast<uint32_t>(bandIdx) * inputChannels + ch;
            if (outCh >= 8u) {
                break;
            }
            CrossoverWay way;
            way.name = QStringLiteral("band%1_ch%2").arg(bandIdx).arg(ch);
            way.sourceChannel = ch;
            way.outputChannel = outCh;
            way.lowCutHz = lowCut;
            way.highCutHz = highCut;
            way.gainDb = 0.0;
            way.inverted = false;
            resolved.append(way);
        }
    }
    return resolved;
}

QString crossoverBiquadComboType(CrossoverFilterFamily family, bool highPass) {
    if (family == CrossoverFilterFamily::Butterworth) {
        return highPass ? QStringLiteral("ButterworthHighpass") : QStringLiteral("ButterworthLowpass");
    }
    return highPass ? QStringLiteral("LinkwitzRileyHighpass") : QStringLiteral("LinkwitzRileyLowpass");
}

QString ditherTypeYamlName(DitherType type, uint32_t outRate) {
    const bool is441Family = (outRate % 44100u == 0u);
    switch (type) {
    case DitherType::None: return QStringLiteral("None");
    case DitherType::Flat: return QStringLiteral("Flat");
    case DitherType::Highpass: return QStringLiteral("Highpass");
    case DitherType::Lipshitz: return is441Family ? QStringLiteral("Lipshitz441") : QStringLiteral("Lipshitz48");
    case DitherType::Shibata: return is441Family ? QStringLiteral("Shibata441") : QStringLiteral("Shibata48");
    case DitherType::ShibataLow: return is441Family ? QStringLiteral("ShibataLow441") : QStringLiteral("ShibataLow48");
    case DitherType::Fweighted: return QStringLiteral("Fweighted441");
    }
    return is441Family ? QStringLiteral("Lipshitz441") : QStringLiteral("Lipshitz48");
}

bool almostEqual(double a, double b, double eps = 1e-6) {
    return std::abs(a - b) <= eps;
}

bool peqBandsEqual(const QVector<PeqBand> &a, const QVector<PeqBand> &b) {
    if (a.size() != b.size()) return false;
    for (int i = 0; i < a.size(); ++i) {
        if (a[i].enabled != b[i].enabled
            || a[i].type != b[i].type
            || !almostEqual(a[i].freqHz, b[i].freqHz)
            || !almostEqual(a[i].gainDb, b[i].gainDb)
            || !almostEqual(a[i].q, b[i].q)) {
            return false;
        }
    }
    return true;
}

bool crossoverEqual(const ActiveCrossoverSpec &a, const ActiveCrossoverSpec &b) {
    if (a.enabled != b.enabled || a.family != b.family || a.order != b.order) return false;
    if (a.splitFrequenciesHz.size() != b.splitFrequenciesHz.size()) return false;
    for (int i = 0; i < a.splitFrequenciesHz.size(); ++i) {
        if (!almostEqual(a.splitFrequenciesHz[i], b.splitFrequenciesHz[i])) return false;
    }
    if (a.ways.size() != b.ways.size()) return false;
    for (int i = 0; i < a.ways.size(); ++i) {
        if (a.ways[i].sourceChannel != b.ways[i].sourceChannel
            || a.ways[i].outputChannel != b.ways[i].outputChannel
            || !almostEqual(a.ways[i].lowCutHz, b.ways[i].lowCutHz)
            || !almostEqual(a.ways[i].highCutHz, b.ways[i].highCutHz)
            || !almostEqual(a.ways[i].gainDb, b.ways[i].gainDb)
            || a.ways[i].inverted != b.ways[i].inverted) {
            return false;
        }
    }
    return true;
}

bool ditherEqual(const DitherSpec &a, const DitherSpec &b) {
    return a.enabled == b.enabled
        && a.bits == b.bits
        && a.type == b.type
        && almostEqual(a.amplitude, b.amplitude);
}

} // namespace


QString CamillaDspManager::escapeYamlSingleQuoted(const QString &raw) {
    QString out = raw;
    out.remove(QLatin1Char('\0'));
    out.remove(QLatin1Char('\r'));
    out.remove(QLatin1Char('\n'));
    out.replace(QLatin1Char('\''), QStringLiteral("''"));
    return out;
}

QString CamillaDspManager::normalizeAlsaFormatV4(const QString &raw) {
    const QString up = raw.trimmed().toUpper();
    if (up.isEmpty() || up == QStringLiteral("S32LE") || up == QStringLiteral("S32_LE")) {
        return QStringLiteral("S32_LE");
    }
    if (up == QStringLiteral("S16LE") || up == QStringLiteral("S16_LE")) {
        return QStringLiteral("S16_LE");
    }
    if (up == QStringLiteral("S24LE3") || up == QStringLiteral("S24_3_LE")) {
        return QStringLiteral("S24_3_LE");
    }
    if (up == QStringLiteral("S24LE") || up == QStringLiteral("S24_4_LE") || up == QStringLiteral("S24_LE")) {
        return QStringLiteral("S24_4_LE");
    }
    if (up == QStringLiteral("FLOAT32LE") || up == QStringLiteral("F32LE") || up == QStringLiteral("F32_LE")) {
        return QStringLiteral("F32_LE");
    }
    if (up == QStringLiteral("FLOAT64LE") || up == QStringLiteral("F64LE") || up == QStringLiteral("F64_LE")) {
        return QStringLiteral("F64_LE");
    }
    return raw.trimmed();
}


double CamillaDspManager::computeGroupDelayMs(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend) {
    const uint32_t fs = std::clamp<uint32_t>(
        (dsp.resampler.targetSampleRateHz >= 8000u)
            ? dsp.resampler.targetSampleRateHz
            : (backend.sampleRateHz ? backend.sampleRateHz : 48000u),
        8000u, 384000u);
    const uint32_t chunk = std::clamp<uint32_t>(backend.chunkSize ? backend.chunkSize : 1024u, 64u, 16384u);
    const uint32_t qLim = std::clamp<uint32_t>(backend.queueLimit ? backend.queueLimit : 2u, 1u, 16u);

    // PipeWire/ALSA capture + playback buffering: (chunksize * queuelimit) + 1 processing chunk
    double delayMs = (static_cast<double>(chunk) * static_cast<double>(qLim + 1u) * 1000.0) / static_cast<double>(fs);

    if (!dsp.bypass) {
        if (dsp.fir.enabled && dsp.fir.measuredTaps > 0) {
            delayMs += dsp.fir.estimatedGroupDelayMs(fs);
        }
        if (dsp.resampler.mode == ResamplerMode::SoXR) {
            delayMs += dsp.resampler.linearPhase ? 6.0 : 1.5;
        }
        if (dsp.truePeakLimiter) {
            delayMs += 2.0;
        }
        if (dsp.crossover.isActive()) {
            delayMs += dsp.crossover.estimatedGroupDelayMs();
        }
    }
    return delayMs;
}

uint32_t CamillaDspManager::effectivePlaybackChannels(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend) {
    const uint32_t outRate = std::clamp<uint32_t>(
        (dsp.resampler.targetSampleRateHz >= 8000u)
            ? dsp.resampler.targetSampleRateHz
            : (backend.sampleRateHz ? backend.sampleRateHz : 48000u),
        8000u, 384000u);
    const uint32_t captureChannels = std::clamp<uint32_t>(backend.channels ? backend.channels : 2u, 1u, 8u);
    const QVector<CrossoverWay> ways = resolveCrossoverWays(dsp, captureChannels, outRate);
    uint32_t playbackChannels = captureChannels;
    for (const auto &w : ways) {
        playbackChannels = std::max<uint32_t>(playbackChannels, w.outputChannel + 1u);
    }
    return std::clamp<uint32_t>(playbackChannels, 1u, 8u);
}

QString CamillaDspManager::buildStructuralDeviceKey(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend) {
    const uint32_t outRate = std::clamp<uint32_t>(
        (dsp.resampler.targetSampleRateHz >= 8000u)
            ? dsp.resampler.targetSampleRateHz
            : (backend.sampleRateHz ? backend.sampleRateHz : 48000u),
        8000u, 384000u);
    const uint32_t capRate = std::clamp<uint32_t>(
        backend.captureSampleRateHz ? backend.captureSampleRateHz : outRate,
        8000u, 384000u);
    const uint32_t captureChannels = std::clamp<uint32_t>(backend.channels ? backend.channels : 2u, 1u, 8u);
    const uint32_t playbackChannels = effectivePlaybackChannels(dsp, backend);
    const uint32_t chunkSize = std::clamp<uint32_t>(backend.chunkSize ? backend.chunkSize : 1024u, 64u, 16384u);
    const uint32_t queueLimit = std::clamp<uint32_t>(backend.queueLimit ? backend.queueLimit : 2u, 1u, 16u);
    const bool needResample = (capRate != outRate) || backend.enableRateAdjust;
    const QString resamplerKey = needResample
                                     ? QStringLiteral("%1:%2")
                                           .arg(static_cast<int>(dsp.resampler.mode))
                                           .arg(dsp.resampler.precision >= 28 ? 1 : 0)
                                     : QStringLiteral("none");
    return QStringLiteral("cap=%1|play=%2|target=%3|outRate=%4|capRate=%5|capCh=%6|playCh=%7|chunk=%8|q=%9|fmt=%10|ra=%11|rs=%12")
        .arg(static_cast<int>(backend.captureBackend))
        .arg(static_cast<int>(backend.playbackBackend))
        .arg(backend.playbackTarget.trimmed())
        .arg(outRate)
        .arg(capRate)
        .arg(captureChannels)
        .arg(playbackChannels)
        .arg(chunkSize)
        .arg(queueLimit)
        .arg(normalizeAlsaFormatV4(backend.alsaFormat))
        .arg(backend.enableRateAdjust ? 1 : 0)
        .arg(resamplerKey);
}

QString CamillaDspManager::buildDspPipelineKey(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend) {
    const QString yaml = generateConfigYaml(dsp, backend);
    const qsizetype filtersIdx = yaml.indexOf(QStringLiteral("\nfilters:\n"));
    const qsizetype processorsIdx = yaml.indexOf(QStringLiteral("\nprocessors:\n"));
    const qsizetype mixersIdx = yaml.indexOf(QStringLiteral("\nmixers:\n"));
    const qsizetype pipelineIdx = yaml.indexOf(QStringLiteral("\npipeline:"));
    qsizetype start = yaml.size();
    for (qsizetype idx : {filtersIdx, processorsIdx, mixersIdx, pipelineIdx}) {
        if (idx >= 0 && idx < start) {
            start = idx;
        }
    }
    return (start < yaml.size()) ? yaml.mid(start) : yaml;
}

bool CamillaDspManager::isPreampOnlyDiff(const DspConfigSnapshot &a, const DspConfigSnapshot &b) {
    if (almostEqual(a.preampDb, b.preampDb)) {
        return false;
    }
    return a.bypass == b.bypass
        && a.nightMode == b.nightMode
        && almostEqual(a.dialogueBoostDb, b.dialogueBoostDb)
        && a.peqEnabled == b.peqEnabled
        && peqBandsEqual(a.peqBands, b.peqBands)
        && a.autoPreampHeadroom == b.autoPreampHeadroom
        && a.fir.enabled == b.fir.enabled
        && a.fir.impulsePath == b.fir.impulsePath
        && a.fir.measuredTaps == b.fir.measuredTaps
        && a.fir.measuredPeakSample == b.fir.measuredPeakSample
        && a.fir.measuredSampleRate == b.fir.measuredSampleRate
        && a.fir.measuredChannels == b.fir.measuredChannels
        && a.spatial == b.spatial
        && a.sofaPath == b.sofaPath
        && a.loudness == b.loudness
        && almostEqual(a.loudnessTargetLufs, b.loudnessTargetLufs)
        && a.truePeakLimiter == b.truePeakLimiter
        && almostEqual(a.truePeakCeilingDbfs, b.truePeakCeilingDbfs)
        && crossoverEqual(a.crossover, b.crossover)
        && ditherEqual(a.dither, b.dither)
        && a.resampler.mode == b.resampler.mode
        && a.resampler.precision == b.resampler.precision
        && a.resampler.cheby == b.resampler.cheby
        && a.resampler.linearPhase == b.resampler.linearPhase
        && a.resampler.targetSampleRateHz == b.resampler.targetSampleRateHz;
}

QString CamillaDspManager::generateConfigYaml(const DspConfigSnapshot &dsp, const CamillaBackendConfig &backend) {
    const uint32_t outRate = std::clamp<uint32_t>(
        (dsp.resampler.targetSampleRateHz >= 8000u)
            ? dsp.resampler.targetSampleRateHz
            : (backend.sampleRateHz ? backend.sampleRateHz : 48000u),
        8000u, 384000u);
    const uint32_t capRate = std::clamp<uint32_t>(
        backend.captureSampleRateHz ? backend.captureSampleRateHz : outRate,
        8000u, 384000u);
    const uint32_t captureChannels = std::clamp<uint32_t>(backend.channels ? backend.channels : 2u, 1u, 8u);
    const QVector<CrossoverWay> crossoverWays = resolveCrossoverWays(dsp, captureChannels, outRate);
    const bool useCrossover = !crossoverWays.isEmpty();
    uint32_t playbackChannels = captureChannels;
    for (const auto &w : crossoverWays) {
        playbackChannels = std::max<uint32_t>(playbackChannels, w.outputChannel + 1u);
    }
    playbackChannels = std::clamp<uint32_t>(playbackChannels, 1u, 8u);
    const uint32_t channels = captureChannels;
    const uint32_t chunkSize = std::clamp<uint32_t>(backend.chunkSize ? backend.chunkSize : 1024u, 64u, 16384u);
    const uint32_t queueLimit = std::clamp<uint32_t>(backend.queueLimit ? backend.queueLimit : 2u, 1u, 16u);
    const QString capNode = backend.captureNodeName.trimmed().isEmpty()
                                ? QStringLiteral("luma-camilladsp-in")
                                : backend.captureNodeName.trimmed();

    QString yaml;
    yaml.reserve(4096);
    yaml += QStringLiteral("# Auto-generated by LumaCinema CamillaDspManager (CamillaDSP v3/v4 YAML)\n");
    yaml += QStringLiteral("devices:\n");
    yaml += QStringLiteral("  samplerate: %1\n").arg(outRate);
    yaml += QStringLiteral("  chunksize: %1\n").arg(chunkSize);
    yaml += QStringLiteral("  queuelimit: %1\n").arg(queueLimit);

    const bool needResample = (capRate != outRate) || backend.enableRateAdjust;
    if (backend.enableRateAdjust) {
        yaml += QStringLiteral("  enable_rate_adjust: true\n");
    }
    if (needResample) {
        yaml += QStringLiteral("  capture_samplerate: %1\n").arg(capRate);
        yaml += QStringLiteral("  resampler:\n");
        if (dsp.resampler.mode == ResamplerMode::SoXR) {
            yaml += QStringLiteral("    type: AsyncSinc\n");
            yaml += QStringLiteral("    profile: %1\n")
                        .arg(dsp.resampler.precision >= 28 ? QStringLiteral("Accurate") : QStringLiteral("Balanced"));
        } else {
            yaml += QStringLiteral("    type: AsyncPoly\n");
            yaml += QStringLiteral("    interpolation: Cubic\n");
        }
    }

    // Capture device
    const QString alsaFmtV4 = normalizeAlsaFormatV4(backend.alsaFormat);
    yaml += QStringLiteral("  capture:\n");
    if (backend.captureBackend == CamillaCaptureBackend::PipeWire) {
        yaml += QStringLiteral("    type: PipeWire\n");
        yaml += QStringLiteral("    channels: %1\n").arg(channels);
        yaml += QStringLiteral("    node_name: '%1'\n").arg(escapeYamlSingleQuoted(capNode));
        yaml += QStringLiteral("    node_description: 'LumaCinema CamillaDSP Input'\n");
        yaml += QStringLiteral("    node_group_name: 'lumacinema-dsp'\n");
    } else {
        yaml += QStringLiteral("    type: Alsa\n");
        yaml += QStringLiteral("    channels: %1\n").arg(channels);
        yaml += QStringLiteral("    device: 'hw:Loopback,1,0'\n");
        yaml += QStringLiteral("    format: %1\n").arg(escapeYamlSingleQuoted(alsaFmtV4));
    }

    // Playback device
    yaml += QStringLiteral("  playback:\n");
    if (backend.playbackBackend == AudioBackendKind::AlsaExclusive && !backend.playbackTarget.trimmed().isEmpty()) {
        QString alsaDev = backend.playbackTarget.trimmed();
        if (alsaDev.startsWith(QStringLiteral("alsa/"))) {
            alsaDev = alsaDev.mid(5);
        }
        yaml += QStringLiteral("    type: Alsa\n");
        yaml += QStringLiteral("    channels: %1\n").arg(playbackChannels);
        yaml += QStringLiteral("    device: '%1'\n").arg(escapeYamlSingleQuoted(alsaDev));
        yaml += QStringLiteral("    format: %1\n").arg(escapeYamlSingleQuoted(alsaFmtV4));
    } else {
        yaml += QStringLiteral("    type: PipeWire\n");
        yaml += QStringLiteral("    channels: %1\n").arg(playbackChannels);
        yaml += QStringLiteral("    node_name: '%1'\n").arg(escapeYamlSingleQuoted(backend.playbackNodeName));
        yaml += QStringLiteral("    node_description: 'LumaCinema CamillaDSP Output'\n");
        yaml += QStringLiteral("    node_group_name: 'lumacinema-dsp'\n");
        QString pwTarget = backend.playbackTarget.trimmed();
        if (pwTarget.startsWith(QStringLiteral("pipewire/"))) {
            pwTarget = pwTarget.mid(9);
        }
        if (!pwTarget.isEmpty() && pwTarget != QStringLiteral("auto")) {
            // CamillaDSP v4 PipeWire playback key is `autoconnect_to` (NOT `target_node`)
            yaml += QStringLiteral("    autoconnect_to: '%1'\n").arg(escapeYamlSingleQuoted(pwTarget));
        }
    }

    // Compute auto preamp headroom
    double maxPosGain = 0.0;
    if (!dsp.bypass && dsp.peqEnabled) {
        for (const auto &b : dsp.peqBands) {
            if (b.enabled && b.gainDb > maxPosGain) {
                maxPosGain = b.gainDb;
            }
        }
    }
    if (!dsp.bypass && dsp.dialogueBoostDb > 0.1) {
        maxPosGain = std::max(maxPosGain, dsp.dialogueBoostDb);
    }
    double effectivePreamp = dsp.preampDb;
    if (dsp.autoPreampHeadroom && maxPosGain > 0.1) {
        effectivePreamp = std::min(effectivePreamp, -maxPosGain - 0.5);
    }
    effectivePreamp = std::clamp(effectivePreamp, -24.0, 12.0);

    QStringList filterDefs;
    QStringList processorDefs;
    QStringList mixerDefs;
    QStringList allChannelFilters;
    QStringList firLeftFilters;
    QStringList firRightFilters;
    std::map<uint32_t, QStringList> crossoverChannelFilters;
    bool emitDither = false;

    if (!dsp.bypass) {
        if (std::abs(effectivePreamp) > 0.05) {
            filterDefs << QStringLiteral(
                "  luma_preamp:\n"
                "    type: Gain\n"
                "    parameters:\n"
                "      gain: %1\n"
                "      inverted: false\n")
                              .arg(formatNum(effectivePreamp, 2));
            allChannelFilters << QStringLiteral("luma_preamp");
        }

        // 10+ Band Parametric EQ / AutoEQ
        if (dsp.peqEnabled) {
            int idx = 0;
            for (const auto &b : dsp.peqBands) {
                if (!b.enabled) continue;
                const double freq = std::clamp(b.freqHz, 10.0, static_cast<double>(outRate) * 0.47);
                const double q = std::clamp(b.q, 0.1, 24.0);
                const double gain = std::clamp(b.gainDb, -24.0, 24.0);
                const QString fname = QStringLiteral("luma_peq_%1").arg(++idx);
                QString btype = QStringLiteral("Peaking");
                bool usesGain = true;
                switch (b.type) {
                case PeqFilterType::Peak: btype = QStringLiteral("Peaking"); break;
                case PeqFilterType::LowShelf: btype = QStringLiteral("Lowshelf"); break;
                case PeqFilterType::HighShelf: btype = QStringLiteral("Highshelf"); break;
                case PeqFilterType::LowPass: btype = QStringLiteral("Lowpass"); usesGain = false; break;
                case PeqFilterType::HighPass: btype = QStringLiteral("Highpass"); usesGain = false; break;
                }
                if (usesGain && std::abs(gain) < 0.05) {
                    --idx;
                    continue;
                }
                QString def = QStringLiteral(
                    "  %1:\n"
                    "    type: Biquad\n"
                    "    parameters:\n"
                    "      type: %2\n"
                    "      freq: %3\n"
                    "      q: %4\n")
                                  .arg(fname, btype, formatNum(freq, 2), formatNum(q, 4));
                if (usesGain) {
                    def += QStringLiteral("      gain: %1\n").arg(formatNum(gain, 2));
                }
                filterDefs << def;
                allChannelFilters << fname;
            }
        }

        // Night Mode / Dialogue Boost
        if (dsp.nightMode || dsp.dialogueBoostDb > 0.1) {
            const double vocalGain = dsp.nightMode ? std::max(2.5, dsp.dialogueBoostDb) : dsp.dialogueBoostDb;
            if (dsp.nightMode) {
                filterDefs << QStringLiteral(
                    "  luma_night_hpf:\n"
                    "    type: Biquad\n"
                    "    parameters:\n"
                    "      type: Highpass\n"
                    "      freq: 42.0\n"
                    "      q: 0.7071\n");
                allChannelFilters << QStringLiteral("luma_night_hpf");
            }
            if (vocalGain > 0.1) {
                filterDefs << QStringLiteral(
                    "  luma_dialogue:\n"
                    "    type: Biquad\n"
                    "    parameters:\n"
                    "      type: Peaking\n"
                    "      freq: 2250.0\n"
                    "      q: 0.90\n"
                    "      gain: %1\n")
                                  .arg(formatNum(std::clamp(vocalGain, 0.0, 12.0), 2));
                allChannelFilters << QStringLiteral("luma_dialogue");
            }
            if (dsp.nightMode && channels >= 2u) {
                // CamillaDSP v3/v4: Compressor MUST live under top-level `processors:`, never `filters:`!
                processorDefs << QStringLiteral(
                    "  luma_night_comp:\n"
                    "    type: Compressor\n"
                    "    parameters:\n"
                    "      channels: %1\n"
                    "      monitor_channels: [0, 1]\n"
                    "      process_channels: [0, 1]\n"
                    "      attack: 0.015\n"
                    "      release: 0.180\n"
                    "      threshold: -20.0\n"
                    "      factor: 3.5\n"
                    "      makeup_gain: 3.5\n"
                    "      soft_clip: true\n")
                                     .arg(channels);
            }
        }

        // REW / AutoEQ WAV FIR Convolution (up to 131k taps, partitioned FFT inside CamillaDSP)
        if (dsp.fir.enabled && !dsp.fir.impulsePath.trimmed().isEmpty()) {
            const QString escWav = escapeYamlSingleQuoted(dsp.fir.impulsePath.trimmed());
            const int rightChannelIdx = (dsp.fir.measuredChannels >= 2u) ? 1 : 0;
            filterDefs << QStringLiteral(
                "  luma_fir_l:\n"
                "    type: Conv\n"
                "    parameters:\n"
                "      type: Wav\n"
                "      filename: '%1'\n"
                "      channel: 0\n")
                              .arg(escWav);
            firLeftFilters << QStringLiteral("luma_fir_l");
            if (channels >= 2u) {
                filterDefs << QStringLiteral(
                    "  luma_fir_r:\n"
                    "    type: Conv\n"
                    "    parameters:\n"
                    "      type: Wav\n"
                    "      filename: '%1'\n"
                    "      channel: %2\n")
                                  .arg(escWav)
                                  .arg(rightChannelIdx);
                firRightFilters << QStringLiteral("luma_fir_r");
            }
        }

        // True Peak / Hard Clip Limiter guardrail
        if (dsp.truePeakLimiter) {
            const double ceilDb = std::clamp(dsp.truePeakCeilingDbfs, -6.0, -0.1);
            filterDefs << QStringLiteral(
                "  luma_limiter:\n"
                "    type: Limiter\n"
                "    parameters:\n"
                "      soft_clip: true\n"
                "      clip_limit: %1\n")
                              .arg(formatNum(ceilDb, 2));
            allChannelFilters << QStringLiteral("luma_limiter");
        }

        // Active multi-way crossover (BiquadCombo Linkwitz-Riley / Butterworth per output channel)
        if (useCrossover) {
            const uint32_t xoverOrder = dsp.crossover.normalizedOrder();
            std::map<uint32_t, QVector<CrossoverWay>> waysByOutput;
            for (const auto &w : crossoverWays) {
                waysByOutput[w.outputChannel].append(w);
            }
            for (const auto &[destCh, destWays] : waysByOutput) {
                double lowCutHz = 0.0;
                double highCutHz = 0.0;
                for (const auto &w : destWays) {
                    if (w.lowCutHz > 0.0 && lowCutHz <= 0.0) lowCutHz = w.lowCutHz;
                    if (w.highCutHz > 0.0 && highCutHz <= 0.0) highCutHz = w.highCutHz;
                }
                if (lowCutHz > 0.0) {
                    const QString hpName = QStringLiteral("luma_xover_ch%1_hp").arg(destCh);
                    filterDefs << QStringLiteral(
                        "  %1:\n"
                        "    type: BiquadCombo\n"
                        "    parameters:\n"
                        "      type: %2\n"
                        "      freq: %3\n"
                        "      order: %4\n")
                                      .arg(hpName,
                                           crossoverBiquadComboType(dsp.crossover.family, true),
                                           formatNum(lowCutHz, 2))
                                      .arg(xoverOrder);
                    crossoverChannelFilters[destCh] << hpName;
                }
                if (highCutHz > 0.0) {
                    const QString lpName = QStringLiteral("luma_xover_ch%1_lp").arg(destCh);
                    filterDefs << QStringLiteral(
                        "  %1:\n"
                        "    type: BiquadCombo\n"
                        "    parameters:\n"
                        "      type: %2\n"
                        "      freq: %3\n"
                        "      order: %4\n")
                                      .arg(lpName,
                                           crossoverBiquadComboType(dsp.crossover.family, false),
                                           formatNum(highCutHz, 2))
                                      .arg(xoverOrder);
                    crossoverChannelFilters[destCh] << lpName;
                }
            }
        }

        // Final-stage noise-shaping Dither (always emitted after limiter and crossover)
        if (dsp.dither.enabled) {
            const uint32_t bits = std::clamp<uint32_t>(dsp.dither.bits ? dsp.dither.bits : 24u, 8u, 32u);
            const QString ditherType = ditherTypeYamlName(dsp.dither.type, outRate);
            QString def = QStringLiteral(
                "  luma_dither:\n"
                "    type: Dither\n"
                "    parameters:\n"
                "      type: %1\n"
                "      bits: %2\n")
                              .arg(ditherType)
                              .arg(bits);
            if (dsp.dither.type == DitherType::Flat) {
                const double amp = std::clamp(dsp.dither.amplitude, 0.1, 8.0);
                def += QStringLiteral("      amplitude: %1\n").arg(formatNum(amp, 2));
            }
            filterDefs << def;
            emitDither = true;
        }
    }

    if (!filterDefs.isEmpty()) {
        yaml += QStringLiteral("\nfilters:\n");
        for (const QString &def : filterDefs) {
            yaml += def;
        }
    }
    if (!processorDefs.isEmpty()) {
        yaml += QStringLiteral("\nprocessors:\n");
        for (const QString &def : processorDefs) {
            yaml += def;
        }
    }

    // Crossfeed stereo mixer (gentle acoustic crossfeed matrix when headphone spatial active)
    const bool useCrossfeedMixer = !dsp.bypass && channels == 2u
                                && (dsp.spatial == SpatialMode::Bs2b || dsp.spatial == SpatialMode::SofaHrtf);
    if (useCrossfeedMixer) {
        mixerDefs << QStringLiteral(
            "  luma_crossfeed:\n"
            "    channels:\n"
            "      in: 2\n"
            "      out: 2\n"
            "    mapping:\n"
            "      - dest: 0\n"
            "        sources:\n"
            "          - channel: 0\n"
            "            gain: -1.5\n"
            "            inverted: false\n"
            "          - channel: 1\n"
            "            gain: -11.5\n"
            "            inverted: false\n"
            "      - dest: 1\n"
            "        sources:\n"
            "          - channel: 1\n"
            "            gain: -1.5\n"
            "            inverted: false\n"
            "          - channel: 0\n"
            "            gain: -11.5\n"
            "            inverted: false\n");
    }

    // Active crossover channel-splitting mixer
    if (useCrossover) {
        std::map<uint32_t, QVector<CrossoverWay>> waysByOutput;
        for (const auto &w : crossoverWays) {
            waysByOutput[w.outputChannel].append(w);
        }
        QString mixerDef = QStringLiteral(
            "  luma_crossover:\n"
            "    channels:\n"
            "      in: %1\n"
            "      out: %2\n"
            "    mapping:\n")
                               .arg(captureChannels)
                               .arg(playbackChannels);
        for (const auto &[destCh, destWays] : waysByOutput) {
            mixerDef += QStringLiteral("      - dest: %1\n").arg(destCh);
            mixerDef += QStringLiteral("        sources:\n");
            for (const auto &w : destWays) {
                mixerDef += QStringLiteral(
                    "          - channel: %1\n"
                    "            gain: %2\n"
                    "            inverted: %3\n")
                                .arg(w.sourceChannel)
                                .arg(formatNum(w.gainDb, 2), w.inverted ? QStringLiteral("true") : QStringLiteral("false"));
            }
        }
        mixerDefs << mixerDef;
    }

    if (!mixerDefs.isEmpty()) {
        yaml += QStringLiteral("\nmixers:\n");
        for (const QString &def : mixerDefs) {
            yaml += def;
        }
    }

    // Pipeline stage graph
    const bool hasProcessor = (!dsp.bypass && dsp.nightMode && channels >= 2u);
    const bool emptyPipeline = !useCrossfeedMixer && !useCrossover && !emitDither
                            && firLeftFilters.isEmpty() && allChannelFilters.isEmpty() && !hasProcessor;
    if (emptyPipeline) {
        yaml += QStringLiteral("\npipeline: []\n");
        return yaml;
    }

    yaml += QStringLiteral("\npipeline:\n");
    if (useCrossfeedMixer) {
        yaml += QStringLiteral(
            "  - type: Mixer\n"
            "    name: luma_crossfeed\n");
    }
    if (!firLeftFilters.isEmpty()) {
        yaml += QStringLiteral(
            "  - type: Filter\n"
            "    channels: [0]\n"
            "    names:\n"
            "      - luma_fir_l\n");
    }
    if (!firRightFilters.isEmpty()) {
        yaml += QStringLiteral(
            "  - type: Filter\n"
            "    channels: [1]\n"
            "    names:\n"
            "      - luma_fir_r\n");
    }
    if (!allChannelFilters.isEmpty()) {
        QStringList chNums;
        for (uint32_t c = 0; c < channels; ++c) {
            chNums << QString::number(c);
        }
        yaml += QStringLiteral("  - type: Filter\n");
        yaml += QStringLiteral("    channels: [%1]\n").arg(chNums.join(QStringLiteral(", ")));
        yaml += QStringLiteral("    names:\n");
        for (const QString &fn : allChannelFilters) {
            yaml += QStringLiteral("      - %1\n").arg(fn);
        }
    }
    if (hasProcessor) {
        yaml += QStringLiteral(
            "  - type: Processor\n"
            "    name: luma_night_comp\n");
    }
    if (useCrossover) {
        yaml += QStringLiteral(
            "  - type: Mixer\n"
            "    name: luma_crossover\n");
        for (const auto &[destCh, fnames] : crossoverChannelFilters) {
            if (fnames.isEmpty()) continue;
            yaml += QStringLiteral("  - type: Filter\n");
            yaml += QStringLiteral("    channels: [%1]\n").arg(destCh);
            yaml += QStringLiteral("    names:\n");
            for (const QString &fn : fnames) {
                yaml += QStringLiteral("      - %1\n").arg(fn);
            }
        }
    }
    if (emitDither) {
        QStringList outChNums;
        for (uint32_t c = 0; c < playbackChannels; ++c) {
            outChNums << QString::number(c);
        }
        yaml += QStringLiteral("  - type: Filter\n");
        yaml += QStringLiteral("    channels: [%1]\n").arg(outChNums.join(QStringLiteral(", ")));
        yaml += QStringLiteral(
            "    names:\n"
            "      - luma_dither\n");
    }
    return yaml;
}


} // namespace luma
