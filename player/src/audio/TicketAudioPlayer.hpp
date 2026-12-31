#pragma once

#include "core/QmlSingletonSupport.hpp"

#include <QAudioOutput>
#include <QMediaPlayer>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <array>
#include <vector>

class QTimer;

namespace luma {

// Isolated Qt6::Multimedia soundtrack preview player for the Ticket Wallet.
// Completely independent from libmpv so audio clip previews never conflict
// with movie playback or disturb PipeWire/mpv state.
class TicketAudioPlayer : public QObject {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(TicketAudio)
    Q_PROPERTY(bool playing READ playing NOTIFY playbackStateChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    Q_PROPERTY(bool hasClip READ hasClip NOTIFY clipChanged)
    Q_PROPERTY(int sourceTicketId READ sourceTicketId NOTIFY clipChanged)
    Q_PROPERTY(QString clipTitle READ clipTitle NOTIFY clipChanged)
    Q_PROPERTY(double clipTimestampSec READ clipTimestampSec NOTIFY clipChanged)
    Q_PROPERTY(double positionSec READ positionSec NOTIFY positionChanged)
    Q_PROPERTY(double durationSec READ durationSec NOTIFY durationChanged)
    Q_PROPERTY(double volume READ volume WRITE setVolume NOTIFY volumeChanged)
    Q_PROPERTY(double energyLevel READ energyLevel NOTIFY visualizerTick)
    Q_PROPERTY(QVariantList spectrumBands READ spectrumBands NOTIFY visualizerTick)
    Q_PROPERTY(QString audioError READ audioError NOTIFY errorChanged)

public:
    LUMA_QML_SINGLETON_INSTANCE(TicketAudioPlayer)
    static constexpr int kSpectrumBands = 16;

    explicit TicketAudioPlayer(QObject *parent);
    ~TicketAudioPlayer() override;

    bool playing() const { return m_playing; }
    bool loading() const { return m_loading; }
    bool hasClip() const { return m_hasClip; }
    int sourceTicketId() const { return m_sourceTicketId; }
    QString clipTitle() const { return m_clipTitle; }
    double clipTimestampSec() const { return m_clipTimestampSec; }
    double positionSec() const { return m_positionSec; }
    double durationSec() const { return m_durationSec; }
    double volume() const { return m_volume; }
    double energyLevel() const { return m_energyLevel; }
    QVariantList spectrumBands() const { return m_spectrumBands; }
    QString audioError() const { return m_audioError; }

    void setVolume(double volume);

    Q_INVOKABLE void playClip(int ticketId,
                              const QString &title,
                              const QString &audioPath,
                              double timestampSec,
                              const QVariantList &waveform);
    Q_INVOKABLE void togglePlay();
    Q_INVOKABLE void stop();
    Q_INVOKABLE void seekRatio(double ratio);
    Q_INVOKABLE void setLoading(bool loading);

signals:
    void playbackStateChanged();
    void loadingChanged();
    void clipChanged();
    void positionChanged();
    void durationChanged();
    void volumeChanged();
    void visualizerTick();
    void errorChanged();

private:
    void ensureBackendInitialized();
    double sampleWaveform(double posNorm) const;
    void updateVisualizer();
    void resetVisualizer();
    void setAudioError(const QString &msg);

    QMediaPlayer *m_mediaPlayer = nullptr;
    QAudioOutput *m_audioOutput = nullptr;
    QTimer *m_vizTimer = nullptr;

    bool m_playing = false;
    bool m_loading = false;
    bool m_hasClip = false;
    int m_sourceTicketId = 0;
    QString m_clipTitle;
    QString m_clipPath;
    double m_clipTimestampSec = 0.0;
    double m_positionSec = 0.0;
    double m_durationSec = 0.0;
    double m_volume = 0.85;
    double m_energyLevel = 0.0;
    double m_vizPhase = 0.0;
    std::vector<double> m_waveform;
    std::array<double, kSpectrumBands> m_smoothBands{};
    QVariantList m_spectrumBands;
    QString m_audioError;
};

} // namespace luma
