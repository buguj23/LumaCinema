#pragma once

#include "NativeMediaDecoder.hpp"
#include "NativePlaybackClock.hpp"
#include "NativeVideoBridge.hpp"

#include <QObject>
#include <QTimer>
#include <optional>
#include <thread>

namespace luma {

class NativeAudioOutput;

class NativeVideoEngine final : public QObject, public IVideoEngine {
    Q_OBJECT
public:
    explicit NativeVideoEngine(std::shared_ptr<NativeVideoBridge> bridge = {}, QObject *parent = nullptr);
    ~NativeVideoEngine() override;

    VideoEngineKind engineKind() const override;
    bool supportsLibplacebo() const override { return true; }
    bool supportsDolbyVisionP7() const override { return false; }
    bool supportsVulkanDirectSurface() const override;
    bool openMedia(const MediaOpenRequest &request) override;
    void stop() override;
    void setPaused(bool paused) override;
    void seekAbsolute(double seconds) override;
    void applyHwdecOption(const QString &option) override;
    void applyShaderChain(const QStringList &paths, bool linearDownscaling) override;
    VideoStreamSpec currentStreamSpec() const override { return m_info.video; }

    bool selectAudioTrack(int identifier);
    bool selectSubtitleTrack(int identifier);
    void setVolume(double volume);
    void setMuted(bool muted);
    void setAudioTarget(const QString &target);
    void setRenderSettings(NativeRenderSettings settings);
    void setVulkanContext(std::shared_ptr<NativeVulkanContext> context);
    QString hwdecOption() const { return m_hwdecOption; }
    const NativeMediaInfo &mediaInfo() const { return m_info; }
    std::shared_ptr<NativeVideoBridge> bridge() const { return m_bridge; }
    double position() const;
    bool paused() const { return m_paused; }
    bool hasMedia() const { return m_hasMedia; }
    bool eofReached() const { return m_eof; }
    QString error() const { return m_error; }
    QVariantMap diagnostics() const;

signals:
    void mediaOpened();
    void tracksChanged();
    void positionChanged(double seconds);
    void pausedChanged(bool paused);
    void seekCompleted(double seconds);
    void finished();
    void failure(const QString &reason);
    void frameRequested();
    void presentationChanged();

private:
    struct Work;
    void pump();
    void wake(const std::shared_ptr<Work> &work);
    void shutdownWorker();
    void fail(const QString &reason);
    void requestSeek(double seconds, std::optional<NativeMediaDecoder::HwdecOptions> hwdec = std::nullopt);
    bool feedAudio(const std::shared_ptr<Work> &work);
    void issueFrame(std::shared_ptr<const NativeVideoFrame> frame);
    void framePresented(uint64_t generation, bool freshFrame);
    void scheduleAt(int milliseconds);
    NativeMediaDecoder::HwdecOptions effectiveHwdecOptions(QString *fallbackReason = nullptr) const;

    std::shared_ptr<NativeVideoBridge> m_bridge;
    NativeFrameBudget m_budget;
    std::shared_ptr<Work> m_work;
    std::thread m_worker;
    std::unique_ptr<NativeAudioOutput> m_audio;
    std::optional<NativeAudioChunk> m_pendingAudio;
    qsizetype m_audioOffset = 0;
    NativePlaybackClock m_clock;
    QTimer m_timer;
    NativeMediaInfo m_info;
    NativeRenderSettings m_settings;
    QString m_audioTarget = QStringLiteral("auto");
    QString m_hwdecOption = QStringLiteral("no");
    QString m_hwdecFallbackReason;
    QString m_error;
    QVariantMap m_lastWorkStats;
    double m_position = 0.0;
    double m_origin = 0.0;
    double m_lastVideoEnd = 0.0;
    double m_volume = 100.0;
    uint64_t m_generation = 0;
    uint64_t m_metadataGeneration = 0;
    uint64_t m_presentedFrames = 0;
    uint64_t m_issuedFrames = 0;
    uint64_t m_droppedFrames = 0;
    uint64_t m_schedulerWakeups = 0;
    int m_audioTrack = -2;
    int m_subtitleTrack = -2;
    bool m_hasMedia = false;
    bool m_paused = true;
    bool m_muted = false;
    bool m_eof = false;
    bool m_started = false;
    bool m_frameIssued = false;
    bool m_seekPending = false;
    bool m_audioTimelineStarted = false;
    bool m_audioClockFinished = false;
    NativePlaybackClock::TimePoint m_startDeadline;
};

} // namespace luma
