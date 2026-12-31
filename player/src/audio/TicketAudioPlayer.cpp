#include "audio/TicketAudioPlayer.hpp"

#include <QFileInfo>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <cmath>

namespace luma {

namespace {
constexpr double kMinBandLevel = 0.05;
}

TicketAudioPlayer::TicketAudioPlayer(QObject *parent)
    : QObject(parent) {
    m_smoothBands.fill(kMinBandLevel);
    m_spectrumBands.reserve(kSpectrumBands);
    for (int i = 0; i < kSpectrumBands; ++i) {
        m_spectrumBands.append(kMinBandLevel);
    }
}

void TicketAudioPlayer::ensureBackendInitialized() {
    if (m_mediaPlayer) {
        return;
    }

    m_audioOutput = new QAudioOutput(this);
    m_audioOutput->setVolume(static_cast<float>(m_volume));

    m_mediaPlayer = new QMediaPlayer(this);
    m_mediaPlayer->setAudioOutput(m_audioOutput);

    m_vizTimer = new QTimer(this);
    m_vizTimer->setInterval(33); // ~30 Hz, active strictly while playing
    connect(m_vizTimer, &QTimer::timeout, this, &TicketAudioPlayer::updateVisualizer);

    connect(m_mediaPlayer, &QMediaPlayer::playbackStateChanged, this,
            [this](QMediaPlayer::PlaybackState state) {
                const bool nowPlaying = (state == QMediaPlayer::PlayingState);
                if (nowPlaying) {
                    setLoading(false);
                    if (m_vizTimer && !m_vizTimer->isActive()) {
                        m_vizTimer->start();
                    }
                    updateVisualizer();
                } else {
                    if (m_vizTimer && m_vizTimer->isActive()) {
                        m_vizTimer->stop();
                    }
                    resetVisualizer();
                }
                if (m_playing != nowPlaying) {
                    m_playing = nowPlaying;
                    emit playbackStateChanged();
                }
            });

    connect(m_mediaPlayer, &QMediaPlayer::mediaStatusChanged, this,
            [this](QMediaPlayer::MediaStatus status) {
                if (status == QMediaPlayer::LoadedMedia || status == QMediaPlayer::BufferedMedia) {
                    setLoading(false);
                } else if (status == QMediaPlayer::EndOfMedia) {
                    setLoading(false);
                    if (m_vizTimer && m_vizTimer->isActive()) {
                        m_vizTimer->stop();
                    }
                    resetVisualizer();
                    if (m_playing) {
                        m_playing = false;
                        emit playbackStateChanged();
                    }
                    // Keep m_hasClip = true so clicking play replays cleanly from 0
                } else if (status == QMediaPlayer::InvalidMedia) {
                    setLoading(false);
                    if (m_vizTimer && m_vizTimer->isActive()) {
                        m_vizTimer->stop();
                    }
                    resetVisualizer();
                    if (m_audioError.isEmpty()) {
                        setAudioError(QStringLiteral("无法解码该票根原声片段"));
                    }
                }
            });

    connect(m_mediaPlayer, &QMediaPlayer::positionChanged, this, [this](qint64 ms) {
        const double sec = std::max(0.0, static_cast<double>(ms) / 1000.0);
        if (std::abs(sec - m_positionSec) > 0.001 || (sec == 0.0 && m_positionSec != 0.0)) {
            m_positionSec = sec;
            emit positionChanged();
        }
    });

    connect(m_mediaPlayer, &QMediaPlayer::durationChanged, this, [this](qint64 ms) {
        const double sec = std::max(0.0, static_cast<double>(ms) / 1000.0);
        if (std::abs(sec - m_durationSec) > 0.001 || (sec == 0.0 && m_durationSec != 0.0)) {
            m_durationSec = sec;
            emit durationChanged();
        }
    });

    connect(m_mediaPlayer, &QMediaPlayer::errorOccurred, this,
            [this](QMediaPlayer::Error err, const QString &errorString) {
                if (err == QMediaPlayer::NoError) return;
                setLoading(false);
                if (m_vizTimer && m_vizTimer->isActive()) {
                    m_vizTimer->stop();
                }
                resetVisualizer();
                if (m_playing) {
                    m_playing = false;
                    emit playbackStateChanged();
                }
                const QString msg = errorString.trimmed().isEmpty()
                                        ? QStringLiteral("票根音频播放失败")
                                        : errorString.trimmed();
                setAudioError(msg);
            });
}

TicketAudioPlayer::~TicketAudioPlayer() {
    if (m_vizTimer) {
        m_vizTimer->stop();
    }
    if (m_mediaPlayer) {
        m_mediaPlayer->disconnect(this);
        m_mediaPlayer->stop();
    }
}

void TicketAudioPlayer::setVolume(double volume) {
    const double clamped = std::clamp(volume, 0.0, 1.0);
    if (std::abs(clamped - m_volume) < 1e-4) return;
    m_volume = clamped;
    if (m_audioOutput) {
        m_audioOutput->setVolume(static_cast<float>(m_volume));
    }
    emit volumeChanged();
}

void TicketAudioPlayer::setLoading(bool loading) {
    if (m_loading == loading) return;
    m_loading = loading;
    emit loadingChanged();
}

void TicketAudioPlayer::setAudioError(const QString &msg) {
    if (m_audioError == msg) return;
    m_audioError = msg;
    emit errorChanged();
}

void TicketAudioPlayer::playClip(int ticketId,
                                 const QString &title,
                                 const QString &audioPath,
                                 double timestampSec,
                                 const QVariantList &waveform) {
    const QString trimmed = audioPath.trimmed();
    setAudioError(QString());

    const bool hasScheme = trimmed.contains(QStringLiteral("://"));
    if (trimmed.isEmpty() || (!hasScheme && !QFileInfo::exists(trimmed))) {
        setLoading(false);
        setAudioError(QStringLiteral("原声片段文件不存在或已失效"));
        return;
    }

    ensureBackendInitialized();

    m_waveform.clear();
    m_waveform.reserve(static_cast<size_t>(waveform.size()));
    for (const QVariant &v : waveform) {
        bool ok = false;
        const double val = v.toDouble(&ok);
        if (ok && std::isfinite(val)) {
            m_waveform.push_back(std::clamp(val, 0.0, 1.0));
        }
    }

    if (m_vizTimer && m_vizTimer->isActive()) {
        m_vizTimer->stop();
    }
    m_mediaPlayer->stop();

    m_sourceTicketId = ticketId;
    m_clipTitle = title;
    m_clipPath = trimmed;
    m_clipTimestampSec = std::max(0.0, timestampSec);
    m_hasClip = true;
    m_positionSec = 0.0;
    m_durationSec = 0.0;
    m_vizPhase = 0.0;

    emit clipChanged();
    emit positionChanged();
    emit durationChanged();
    resetVisualizer();

    setLoading(true);
    const QUrl url = hasScheme ? QUrl(trimmed) : QUrl::fromLocalFile(trimmed);
    m_mediaPlayer->setSource(url);
    m_mediaPlayer->setPosition(0);
    m_mediaPlayer->play();
}

void TicketAudioPlayer::togglePlay() {
    if (!m_hasClip || m_clipPath.isEmpty()) return;

    if (!m_mediaPlayer) {
        ensureBackendInitialized();
    }

    if (m_mediaPlayer->playbackState() == QMediaPlayer::PlayingState) {
        m_mediaPlayer->pause();
        return;
    }

    setAudioError(QString());
    if (m_mediaPlayer->source().isEmpty()) {
        const bool hasScheme = m_clipPath.contains(QStringLiteral("://"));
        m_mediaPlayer->setSource(hasScheme ? QUrl(m_clipPath) : QUrl::fromLocalFile(m_clipPath));
    }
    const bool atEnd = (m_mediaPlayer->mediaStatus() == QMediaPlayer::EndOfMedia)
                       || (m_durationSec > 0.05 && m_positionSec >= m_durationSec - 0.05);
    if (atEnd) {
        m_mediaPlayer->setPosition(0);
        m_positionSec = 0.0;
        emit positionChanged();
    }
    m_mediaPlayer->play();
}

void TicketAudioPlayer::stop() {
    if (m_vizTimer && m_vizTimer->isActive()) {
        m_vizTimer->stop();
    }
    setLoading(false);
    setAudioError(QString());

    if (m_mediaPlayer) {
        m_mediaPlayer->stop();
        m_mediaPlayer->setSource(QUrl());
    }

    const bool wasPlaying = m_playing;
    const bool hadClip = m_hasClip;
    const bool hadPos = (m_positionSec != 0.0);
    const bool hadDur = (m_durationSec != 0.0);

    m_playing = false;
    m_hasClip = false;
    m_sourceTicketId = 0;
    m_clipTitle.clear();
    m_clipPath.clear();
    m_clipTimestampSec = 0.0;
    m_positionSec = 0.0;
    m_durationSec = 0.0;
    m_vizPhase = 0.0;
    m_waveform.clear();

    resetVisualizer();

    if (wasPlaying) emit playbackStateChanged();
    if (hadClip) emit clipChanged();
    if (hadPos) emit positionChanged();
    if (hadDur) emit durationChanged();
}

void TicketAudioPlayer::seekRatio(double ratio) {
    if (!m_hasClip || !m_mediaPlayer) return;
    const double clamped = std::clamp(ratio, 0.0, 1.0);
    const qint64 durMs = m_mediaPlayer->duration();
    if (durMs <= 0) return;

    const qint64 targetMs = static_cast<qint64>(std::llround(clamped * static_cast<double>(durMs)));
    m_mediaPlayer->setPosition(targetMs);
    m_positionSec = static_cast<double>(targetMs) / 1000.0;
    emit positionChanged();

    if (m_playing) {
        updateVisualizer();
    }
}

double TicketAudioPlayer::sampleWaveform(double posNorm) const {
    if (m_waveform.empty()) {
        return std::clamp(0.24 + 0.14 * std::sin(m_vizPhase * 3.1 + posNorm * 6.28318), 0.0, 1.0);
    }
    if (m_waveform.size() == 1) {
        return m_waveform[0];
    }
    const double clamped = std::clamp(posNorm, 0.0, 1.0);
    const double scaled = clamped * static_cast<double>(m_waveform.size() - 1);
    const size_t i0 = static_cast<size_t>(std::floor(scaled));
    const size_t i1 = std::min(i0 + 1, m_waveform.size() - 1);
    const double frac = scaled - static_cast<double>(i0);
    return m_waveform[i0] * (1.0 - frac) + m_waveform[i1] * frac;
}

void TicketAudioPlayer::updateVisualizer() {
    m_vizPhase += 0.033;

    double progress = 0.0;
    if (m_durationSec > 0.05) {
        progress = std::clamp(m_positionSec / m_durationSec, 0.0, 1.0);
    } else if (m_mediaPlayer && m_mediaPlayer->duration() > 50) {
        progress = std::clamp(static_cast<double>(m_mediaPlayer->position()) /
                                  static_cast<double>(m_mediaPlayer->duration()),
                              0.0, 1.0);
    } else {
        progress = std::fmod(m_vizPhase * 0.05, 1.0);
    }

    const double centerRms = sampleWaveform(progress);
    const double targetEnergy = std::clamp(
        0.20 * sampleWaveform(progress - 0.008) + 0.60 * centerRms + 0.20 * sampleWaveform(progress + 0.008),
        0.0, 1.0);
    const double energyAlpha = (targetEnergy > m_energyLevel) ? 0.42 : 0.20;
    m_energyLevel = std::clamp(m_energyLevel + (targetEnergy - m_energyLevel) * energyAlpha, 0.0, 1.0);

    for (int i = 0; i < kSpectrumBands; ++i) {
        const double normBand = static_cast<double>(i) / static_cast<double>(kSpectrumBands - 1);
        const double offset = (normBand - 0.5) * 0.10;
        const double localRms = sampleWaveform(progress + offset);
        const double blended = 0.55 * localRms + 0.45 * centerRms;

        // Warm acoustic contour peaking slightly in bass/low-mid bands, delicate upper shimmer
        const double contour = 0.78 + 0.28 * std::exp(-std::pow((normBand - 0.34) / 0.42, 2.0));
        // Subtle organic phase modulation scaled by real signal energy
        const double phaseMod = 0.86 + 0.14 * std::sin(m_vizPhase * (3.2 + static_cast<double>(i) * 0.55) +
                                                       static_cast<double>(i) * 1.17);

        const double targetBand = std::clamp(kMinBandLevel + blended * contour * phaseMod * (1.0 - kMinBandLevel),
                                             kMinBandLevel, 1.0);
        const double bandAlpha = (targetBand > m_smoothBands[i]) ? 0.48 : 0.22;
        m_smoothBands[i] = std::clamp(m_smoothBands[i] + (targetBand - m_smoothBands[i]) * bandAlpha,
                                      kMinBandLevel, 1.0);
        m_spectrumBands[i] = m_smoothBands[i];
    }

    emit visualizerTick();
}

void TicketAudioPlayer::resetVisualizer() {
    bool changed = (m_energyLevel != 0.0);
    m_energyLevel = 0.0;
    for (int i = 0; i < kSpectrumBands; ++i) {
        if (m_smoothBands[i] != kMinBandLevel) {
            m_smoothBands[i] = kMinBandLevel;
            m_spectrumBands[i] = kMinBandLevel;
            changed = true;
        }
    }
    if (changed) {
        emit visualizerTick();
    }
}

} // namespace luma
