#include "NativeVideoEngine.hpp"
#include "NativeAudioOutput.hpp"
#include "NativeVulkanContext.hpp"

#include <QPointer>
#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <vector>

namespace luma {
namespace {
constexpr size_t videoQueueLimit = 6;
constexpr size_t audioQueueLimit = 2 * 1024 * 1024;
constexpr size_t audioChunkLimit = 1024 * 1024;
constexpr size_t frameReservation = NativeMediaDecoder::maxFrameBytes + 16 * 1024 * 1024;
}

struct NativeVideoEngine::Work {
    struct Control {
        double position = 0.0;
        uint64_t generation = 0;
        int audio = -2;
        int subtitle = -2;
        std::optional<NativeMediaDecoder::HwdecOptions> hwdec;
    };
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> eventQueued{false};
    std::deque<std::shared_ptr<const NativeVideoFrame>> video;
    std::deque<NativeAudioChunk> audio;
    std::optional<Control> control;
    NativeMediaInfo info;
    QString error;
    size_t audioBytes = 0;
    size_t peakAudioBytes = 0;
    size_t peakVideoQueue = 0;
    uint64_t decodedFrames = 0;
    uint64_t decodedAudioChunks = 0;
    uint64_t generation = 0;
    uint64_t metadataGeneration = 0;
    uint64_t decoderInfoGeneration = 0;
    bool opened = false;
    bool ended = false;
    bool stopping = false;
    bool paused = false;
    bool preview = true;
    QVariantMap stats() const {
        std::lock_guard lock(mutex);
        return {{QStringLiteral("videoQueueFrames"), static_cast<qulonglong>(video.size())},
            {QStringLiteral("videoQueueLimit"), static_cast<qulonglong>(videoQueueLimit)},
            {QStringLiteral("audioQueueBytes"), static_cast<qulonglong>(audioBytes)},
            {QStringLiteral("audioQueueLimitBytes"), static_cast<qulonglong>(audioQueueLimit)},
            {QStringLiteral("peakVideoQueueFrames"), static_cast<qulonglong>(peakVideoQueue)},
            {QStringLiteral("peakAudioQueueBytes"), static_cast<qulonglong>(peakAudioBytes)},
            {QStringLiteral("decodedFrames"), static_cast<qulonglong>(decodedFrames)},
            {QStringLiteral("decodedAudioChunks"), static_cast<qulonglong>(decodedAudioChunks)},
            {QStringLiteral("inputEnded"), ended}};
    }
};

NativeVideoEngine::NativeVideoEngine(std::shared_ptr<NativeVideoBridge> bridge, QObject *parent)
    : QObject(parent), m_bridge(bridge ? std::move(bridge) : std::make_shared<NativeVideoBridge>()) {
    m_timer.setSingleShot(true);
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, &NativeVideoEngine::pump);
    const QPointer<NativeVideoEngine> owner(this);
    m_bridge->setFailureCallback([owner](uint64_t generation, const QString &reason) {
        if (owner) QMetaObject::invokeMethod(owner, [owner, generation, reason] {
            if (owner && owner->m_generation == generation && owner->m_hasMedia) owner->fail(reason);
        }, Qt::QueuedConnection);
    });
    m_bridge->setPresentationCallback([owner](uint64_t generation, uint64_t, bool freshFrame) {
        if (owner) QMetaObject::invokeMethod(owner, [owner, generation, freshFrame] {
            if (owner) owner->framePresented(generation, freshFrame);
        }, Qt::QueuedConnection);
    });
}

NativeVideoEngine::~NativeVideoEngine() {
    m_bridge->setFailureCallback({});
    m_bridge->setPresentationCallback({});
    stop();
}

VideoEngineKind NativeVideoEngine::engineKind() const {
    return m_bridge->renderReady() ? m_bridge->engineKind()
        : (m_bridge->snapshot().vulkan ? VideoEngineKind::PlaceboVulkanNative : VideoEngineKind::PlaceboOpenGlNative);
}
bool NativeVideoEngine::supportsVulkanDirectSurface() const {
    const auto context = m_bridge->snapshot().vulkan;
    return context && context->ready();
}

void NativeVideoEngine::wake(const std::shared_ptr<Work> &work) {
    if (m_work == work && m_hasMedia) scheduleAt(0);
}

bool NativeVideoEngine::openMedia(const MediaOpenRequest &request) {
    stop();
    m_error.clear();
    if (request.targetUri.trimmed().isEmpty() || !std::isfinite(request.startPositionSec)
        || request.startPositionSec < 0.0 || request.startPositionSec > 100000000.0) {
        fail(QStringLiteral("Invalid native media request"));
        return false;
    }
    m_hasMedia = true;
    m_paused = false;
    m_muted = request.muted;
    m_position = m_origin = m_lastVideoEnd = request.startPositionSec;
    m_metadataGeneration = 0;
    m_presentedFrames = m_issuedFrames = m_droppedFrames = m_schedulerWakeups = 0;
    m_audioTrack = m_subtitleTrack = -2;
    m_info = {};
    m_lastWorkStats.clear();
    m_startDeadline = NativePlaybackClock::Clock::now() + std::chrono::seconds(15);
    m_clock.reset(m_position, true);
    m_bridge->reset(m_generation, true);
    m_bridge->setSettings(m_settings);
    auto work = m_work = std::make_shared<Work>();
    work->generation = m_generation;
    const std::weak_ptr<Work> weak = work;
    m_budget.setReleaseCallback([weak] {
        if (const auto state = weak.lock()) {
            std::lock_guard lock(state->mutex);
            state->changed.notify_all();
        }
    });
    const QPointer<NativeVideoEngine> owner(this);
    auto notify = [owner, weak] {
        const auto state = weak.lock();
        if (!state || state->eventQueued.exchange(true, std::memory_order_acq_rel)) return;
        if (owner) QMetaObject::invokeMethod(owner, [owner, weak] {
            const auto current = weak.lock();
            if (!current) return;
            current->eventQueued.store(false, std::memory_order_release);
            if (owner) owner->wake(current);
        }, Qt::QueuedConnection);
    };
    QString hwdecFallback;
    const auto hwdecOptions = effectiveHwdecOptions(&hwdecFallback);
    m_hwdecFallbackReason = hwdecFallback;
    m_worker = std::thread([this, work, request, hwdecOptions, notify] {
        NativeMediaDecoder decoder(work->cancelled);
        uint64_t generation;
        { std::lock_guard lock(work->mutex); generation = work->generation; }
        auto publishError = [&](const QString &reason) {
            { std::lock_guard lock(work->mutex); if (!work->stopping) work->error = reason; }
            notify();
        };
        if (!decoder.open(request, hwdecOptions)) { publishError(decoder.error()); return; }
        double discardBefore = request.startPositionSec;
        QVariantMap publishedVideoDecoder = decoder.info().videoDecoder;
        QString publishedHdrFormat = decoder.info().video.hdrFormat;
        bool publishedIsHdr = decoder.info().video.isHdr;
        {
            std::lock_guard lock(work->mutex);
            work->info = decoder.info();
            work->opened = true;
            work->metadataGeneration = generation;
            ++work->decoderInfoGeneration;
        }
        notify();
        for (;;) {
            const bool hwDecodeActive = publishedVideoDecoder.value(QStringLiteral("vulkanActive")).toBool()
                || publishedVideoDecoder.value(QStringLiteral("vaapiActive")).toBool();
            const size_t pendingReservation = hwDecodeActive ? 0 : frameReservation;
            std::optional<Work::Control> control;
            {
                std::unique_lock lock(work->mutex);
                work->changed.wait(lock, [&] {
                    return work->stopping || work->control || (!work->ended && work->error.isEmpty()
                        && (!work->paused || work->preview) && work->video.size() < videoQueueLimit
                        && work->audioBytes <= audioQueueLimit - audioChunkLimit && m_budget.canReserve(pendingReservation));
                });
                if (work->stopping) return;
                if (work->control) {
                    control = work->control;
                    work->control.reset();
                    work->cancelled.store(false, std::memory_order_release);
                    generation = control->generation;
                }
            }
            if (control) {
                const bool hwdecApplied = !control->hwdec || decoder.reconfigureVideoHwdec(*control->hwdec);
                const bool selected = hwdecApplied
                    && (control->audio == -2 || control->audio == decoder.info().audioTrack || decoder.selectAudio(control->audio))
                    && (control->subtitle == -2 || control->subtitle == decoder.info().subtitleTrack || decoder.selectSubtitle(control->subtitle));
                const bool sought = selected && decoder.seek(control->position);
                {
                    std::lock_guard lock(work->mutex);
                    if (work->stopping) return;
                    if (generation != work->generation || work->control) continue;
                    if (!sought) work->error = decoder.error();
                    else {
                        work->info = decoder.info();
                        publishedVideoDecoder = work->info.videoDecoder;
                        publishedHdrFormat = work->info.video.hdrFormat;
                        publishedIsHdr = work->info.video.isHdr;
                        work->metadataGeneration = generation;
                        ++work->decoderInfoGeneration;
                        work->ended = false;
                        discardBefore = control->position;
                    }
                }
                notify();
                continue;
            }
            auto lease = m_budget.reserve(pendingReservation);
            if (!lease) continue;
            NativeVideoFrame video;
            NativeAudioChunk audio;
            const auto result = decoder.next(video, audio);
            {
                std::lock_guard lock(work->mutex);
                if (work->stopping) return;
                if (generation != work->generation || work->control) continue;
            }
            if (result == NativeMediaDecoder::Result::Video) {
                if (std::abs(video.pts) > 100000000.0 || video.duration > 3600.0) {
                    publishError(QStringLiteral("Native video timestamp/duration exceeds scheduling limits")); return;
                }
                if (video.pts + video.duration <= discardBefore) continue;
                if (video.bytes > pendingReservation) {
                    lease.reset();
                    lease = m_budget.reserve(video.bytes);
                    if (!lease) { publishError(QStringLiteral("Native decoded ownership exceeds reservation")); return; }
                } else if (!lease->shrinkTo(video.bytes)) {
                    publishError(QStringLiteral("Native decoded ownership exceeds reservation")); return;
                }
                if (!video.attachLease(std::move(lease))) {
                    publishError(QStringLiteral("Native AVFrame lifetime lease allocation/opaque metadata requires mpv")); return;
                }
                video.generation = generation;
                auto frame = std::make_shared<const NativeVideoFrame>(std::move(video));
                const bool decoderChanged = decoder.info().videoDecoder != publishedVideoDecoder;
                const bool hdrChanged = decoder.info().video.hdrFormat != publishedHdrFormat
                    || decoder.info().video.isHdr != publishedIsHdr;
                {
                    std::lock_guard lock(work->mutex);
                    if (work->stopping) return;
                    if (generation != work->generation || work->control) continue;
                    if (decoderChanged || hdrChanged) {
                        work->info.videoDecoder = decoder.info().videoDecoder;
                        work->info.video.hdrFormat = decoder.info().video.hdrFormat;
                        work->info.video.isHdr = decoder.info().video.isHdr;
                        work->info.mediaInfo = decoder.info().mediaInfo;
                        publishedVideoDecoder = work->info.videoDecoder;
                        publishedHdrFormat = work->info.video.hdrFormat;
                        publishedIsHdr = work->info.video.isHdr;
                        ++work->decoderInfoGeneration;
                    }
                    work->video.push_back(std::move(frame));
                    ++work->decodedFrames;
                    work->peakVideoQueue = std::max(work->peakVideoQueue, work->video.size());
                }
            } else if (result == NativeMediaDecoder::Result::Audio) {
                if (!std::isfinite(audio.pts) || std::abs(audio.pts) > 100000000.0 || audio.pcm.size() % 4 != 0
                    || static_cast<size_t>(audio.pcm.size()) > audioChunkLimit) {
                    publishError(QStringLiteral("Native decoded PCM timestamp/size requires mpv")); return;
                }
                if (audio.pts < discardBefore) {
                    const double count = std::ceil((discardBefore - audio.pts) * 48000);
                    const qsizetype removed = static_cast<qsizetype>(std::min(count, static_cast<double>(audio.pcm.size() / 4))) * 4;
                    audio.pcm.remove(0, removed);
                    audio.pts += static_cast<double>(removed / 4) / 48000;
                }
                if (audio.pcm.isEmpty()) continue;
                {
                    std::lock_guard lock(work->mutex);
                    if (work->stopping) return;
                    if (generation != work->generation || work->control) continue;
                    work->audioBytes += static_cast<size_t>(audio.pcm.size());
                    work->peakAudioBytes = std::max(work->peakAudioBytes, work->audioBytes);
                    work->audio.push_back(std::move(audio));
                    ++work->decodedAudioChunks;
                }
            } else if (result == NativeMediaDecoder::Result::End) {
                std::lock_guard lock(work->mutex);
                if (generation == work->generation) work->ended = true;
            } else if (result == NativeMediaDecoder::Result::Error) {
                publishError(decoder.error()); return;
            } else continue;
            notify();
        }
    });
    scheduleAt(0);
    emit pausedChanged(false);
    return true;
}

void NativeVideoEngine::shutdownWorker() {
    auto work = m_work;
    if (work) {
        { std::lock_guard lock(work->mutex); work->stopping = true; work->cancelled.store(true, std::memory_order_release); }
        work->changed.notify_all();
    }
    if (m_worker.joinable()) m_worker.join();
    if (work) {
        m_lastWorkStats = work->stats();
        m_lastWorkStats.insert(QStringLiteral("videoQueueFrames"), 0);
        m_lastWorkStats.insert(QStringLiteral("audioQueueBytes"), 0);
    }
    m_budget.setReleaseCallback({});
    m_work.reset();
}

void NativeVideoEngine::stop() {
    ++m_generation;
    m_timer.stop();
    m_audio.reset();
    m_pendingAudio.reset();
    m_audioOffset = 0;
    m_bridge->reset(m_generation, false);
    shutdownWorker();
    m_hasMedia = m_started = m_frameIssued = m_seekPending = m_audioTimelineStarted = m_audioClockFinished = m_eof = false;
    m_paused = true;
    m_clock.reset(m_position, true);
}

void NativeVideoEngine::fail(const QString &reason) {
    if (!m_error.isEmpty()) return;
    m_error = reason.isEmpty() ? QStringLiteral("Native playback failed") : reason.left(512);
    stop();
    emit failure(m_error);
}

void NativeVideoEngine::scheduleAt(int milliseconds) {
    if (!m_hasMedia) return;
    milliseconds = std::max(0, milliseconds);
    if (!m_timer.isActive() || m_timer.remainingTime() > milliseconds) m_timer.start(milliseconds);
}

void NativeVideoEngine::setPaused(bool paused) {
    if (!m_hasMedia || m_paused == paused) return;
    if (m_eof && !paused) requestSeek(0.0);
    m_position = position();
    m_paused = paused;
    m_clock.reset(m_position, paused || !m_started);
    if (m_audio && m_started && !m_audio->setPaused(paused)) { fail(m_audio->error()); return; }
    if (m_work) {
        { std::lock_guard lock(m_work->mutex); m_work->paused = paused; }
        m_work->changed.notify_all();
    }
    if (paused) m_timer.stop();
    else { m_startDeadline = NativePlaybackClock::Clock::now() + std::chrono::seconds(5); scheduleAt(0); }
    emit pausedChanged(paused);
    emit positionChanged(m_position);
}

double NativeVideoEngine::position() const {
    if (!m_hasMedia || !m_started || m_paused) return m_position;
    double current = m_clock.position();
    if (m_audio && !m_audioClockFinished) {
        if (!m_audio->clockPosition(current)) return m_position;
    }
    return std::max(m_origin, current);
}

void NativeVideoEngine::requestSeek(double seconds, std::optional<NativeMediaDecoder::HwdecOptions> hwdec) {
    if (!m_work) return;
    if (m_info.duration > 0 && seconds >= m_info.duration)
        seconds = std::max(0.0, m_info.duration - 1.0 / std::max(1.0, m_info.video.fps));
    ++m_generation;
    m_timer.stop();
    m_audio.reset();
    m_pendingAudio.reset();
    m_audioOffset = 0;
    m_position = m_origin = m_lastVideoEnd = seconds;
    m_clock.reset(seconds, true);
    m_started = m_frameIssued = m_audioTimelineStarted = m_audioClockFinished = m_eof = false;
    m_seekPending = true;
    m_startDeadline = NativePlaybackClock::Clock::now() + std::chrono::seconds(15);
    m_bridge->reset(m_generation, true);
    std::deque<std::shared_ptr<const NativeVideoFrame>> retired;
    {
        std::lock_guard lock(m_work->mutex);
        retired.swap(m_work->video);
        m_work->audio.clear();
        m_work->audioBytes = 0;
        m_work->generation = m_generation;
        m_work->ended = false;
        m_work->preview = true;
        m_work->control = Work::Control{seconds, m_generation, m_audioTrack, m_subtitleTrack, std::move(hwdec)};
        if (m_work->opened) m_work->cancelled.store(true, std::memory_order_release);
    }
    m_work->changed.notify_all();
    scheduleAt(0);
    emit frameRequested();
    emit positionChanged(m_position);
}

void NativeVideoEngine::seekAbsolute(double seconds) {
    if (!m_hasMedia || !std::isfinite(seconds) || seconds < 0.0 || seconds > 100000000.0) return;
    if (m_info.duration > 0 && seconds >= m_info.duration)
        seconds = std::max(0.0, m_info.duration - 1.0 / std::max(1.0, m_info.video.fps));
    requestSeek(seconds);
}

bool NativeVideoEngine::selectAudioTrack(int identifier) {
    const auto found = std::any_of(m_info.audioTracks.begin(), m_info.audioTracks.end(), [identifier](const QVariant &entry) {
        return entry.toMap().value(QStringLiteral("id")).toInt() == identifier;
    });
    if (!m_hasMedia || (identifier != -1 && !found)) return false;
    m_audioTrack = identifier;
    requestSeek(position());
    return true;
}
bool NativeVideoEngine::selectSubtitleTrack(int identifier) {
    const auto found = std::any_of(m_info.subtitleTracks.begin(), m_info.subtitleTracks.end(), [identifier](const QVariant &entry) {
        return entry.toMap().value(QStringLiteral("id")).toInt() == identifier;
    });
    if (!m_hasMedia || (identifier != -1 && !found)) return false;
    m_subtitleTrack = identifier;
    requestSeek(position());
    return true;
}
void NativeVideoEngine::setVolume(double volume) {
    if (!std::isfinite(volume)) return;
    m_volume = std::clamp(volume, 0.0, 150.0);
    if (m_audio) m_audio->setVolume(m_volume);
}
void NativeVideoEngine::setMuted(bool muted) { m_muted = muted; if (m_audio) m_audio->setMuted(muted); }
void NativeVideoEngine::setAudioTarget(const QString &target) {
    if (m_audioTarget == target) return;
    m_audioTarget = target;
    if (m_hasMedia) requestSeek(position());
}
void NativeVideoEngine::setVulkanContext(std::shared_ptr<NativeVulkanContext> context) { m_bridge->setVulkanContext(std::move(context)); }
void NativeVideoEngine::setRenderSettings(NativeRenderSettings settings) {
    m_settings = std::move(settings);
    m_bridge->setSettings(m_settings);
    if (m_hasMedia) emit frameRequested();
}
void NativeVideoEngine::applyShaderChain(const QStringList &paths, bool linearDownscaling) {
    auto settings = m_settings;
    settings.shaderPaths = paths;
    settings.linearDownscaling = linearDownscaling;
    setRenderSettings(std::move(settings));
}
NativeMediaDecoder::HwdecOptions NativeVideoEngine::effectiveHwdecOptions(QString *fallbackReason) const {
    if (fallbackReason) fallbackReason->clear();
    NativeMediaDecoder::HwdecOptions options;
    if (m_hwdecOption == QLatin1String("no")) {
        options.policy = NativeMediaDecoder::HwdecPolicy::Disabled;
        return options;
    }
    const auto vulkan = m_bridge->snapshot().vulkan;
    if (!vulkan || !vulkan->ready()) {
        if (fallbackReason) *fallbackReason = QStringLiteral("Native Vulkan context unavailable for hardware video decode; using software decode");
        return options;
    }
    if (!vulkan->hardwareDevice()) {
        if (fallbackReason) *fallbackReason = QStringLiteral("Software Vulkan device does not support hardware video decode; using software decode");
        return options;
    }
    const bool vkVideoOk = vulkan->vulkanVideoDecodeSupported();
    const bool vaapiOk = vulkan->dmaBufImportSupported() && vulkan->drmFormatModifierSupported();
    if (m_hwdecOption == QLatin1String("vulkan")) {
        if (!vkVideoOk) {
            if (fallbackReason) *fallbackReason = QStringLiteral("Vulkan Video decode extensions/queues unavailable on this GPU; using software decode");
            return options;
        }
        options.policy = NativeMediaDecoder::HwdecPolicy::Vulkan;
        options.vulkanContext = vulkan;
        return options;
    }
    if (m_hwdecOption == QLatin1String("vaapi")) {
        if (!vaapiOk) {
            if (fallbackReason) *fallbackReason = QStringLiteral("Vulkan device lacks DMA-BUF or DRM format-modifier import extensions; using software decode");
            return options;
        }
        options.policy = NativeMediaDecoder::HwdecPolicy::Vaapi;
        return options;
    }
    if (!vkVideoOk && !vaapiOk) {
        if (fallbackReason) *fallbackReason = QStringLiteral("Vulkan device lacks both Vulkan Video and DMA-BUF import support; using software decode");
        return options;
    }
    options.policy = NativeMediaDecoder::HwdecPolicy::Auto;
    if (vkVideoOk) options.vulkanContext = vulkan;
    return options;
}

void NativeVideoEngine::applyHwdecOption(const QString &option) {
    if (option != QLatin1String("no") && option != QLatin1String("auto")
        && option != QLatin1String("vulkan") && option != QLatin1String("vaapi")) {
        fail(QStringLiteral("Native hardware decoding backend '%1' is not implemented; use mpv").arg(option.left(64)));
        return;
    }
    if (m_hwdecOption == option) return;
    m_hwdecOption = option;
    QString hwdecFallback;
    const auto hwdecOptions = effectiveHwdecOptions(&hwdecFallback);
    m_hwdecFallbackReason = hwdecFallback;
    if (m_hasMedia && m_work) {
        requestSeek(position(), hwdecOptions);
    }
}

bool NativeVideoEngine::feedAudio(const std::shared_ptr<Work> &work) {
    if (!m_audio) return true;
    const std::array<int16_t, 8192> silence{};
    while (m_audio->freeFrames() > 0) {
        if (!m_pendingAudio) {
            {
                std::lock_guard lock(work->mutex);
                if (!work->audio.empty()) {
                    m_pendingAudio = std::move(work->audio.front());
                    work->audio.pop_front();
                    m_audioOffset = 0;
                }
            }
            if (!m_pendingAudio) {
                const double expected = m_audioTimelineStarted ? m_audio->submittedEndPosition() : m_origin;
                const double gap = m_info.audioStartPosition - expected;
                if (gap > 2.0) { fail(QStringLiteral("Native leading audio gap exceeds two seconds; use mpv")); return false; }
                if (gap <= 1.0 / 48000) break;
                const auto frames = std::min<size_t>({4096, m_audio->freeFrames(), static_cast<size_t>(std::llround(gap * 48000))});
                const auto written = m_audio->writePcm(reinterpret_cast<const char *>(silence.data()), static_cast<qsizetype>(frames * 4), expected);
                if (written < 0) { fail(m_audio->error()); return false; }
                if (written == 0) break;
                m_audioTimelineStarted = true;
                continue;
            }
        }
        auto &chunk = *m_pendingAudio;
        const double sourcePts = chunk.pts + static_cast<double>(m_audioOffset / 4) / 48000;
        const double expected = m_audioTimelineStarted ? m_audio->submittedEndPosition() : m_origin;
        const double gap = sourcePts - expected;
        if (std::abs(gap) > 2.0) { fail(QStringLiteral("Native PCM discontinuity exceeds two seconds; use mpv")); return false; }
        if (gap > 0.02) {
            const auto frames = std::min<size_t>({4096, m_audio->freeFrames(), static_cast<size_t>(std::llround(gap * 48000))});
            const auto written = m_audio->writePcm(reinterpret_cast<const char *>(silence.data()), static_cast<qsizetype>(frames * 4), expected);
            if (written < 0) { fail(m_audio->error()); return false; }
            if (written == 0) break;
            m_audioTimelineStarted = true;
            continue;
        }
        if (gap < -0.02) { fail(QStringLiteral("Native overlapping PCM timestamps require mpv")); return false; }
        const auto written = m_audio->writePcm(chunk.pcm.constData() + m_audioOffset, chunk.pcm.size() - m_audioOffset, expected);
        if (written < 0) { fail(m_audio->error()); return false; }
        if (written == 0) break;
        m_audioTimelineStarted = true;
        m_audioOffset += written;
        if (m_audioOffset == chunk.pcm.size()) {
            { std::lock_guard lock(work->mutex); work->audioBytes -= static_cast<size_t>(chunk.pcm.size()); }
            m_pendingAudio.reset();
            m_audioOffset = 0;
            work->changed.notify_all();
        }
    }
    return true;
}

void NativeVideoEngine::issueFrame(std::shared_ptr<const NativeVideoFrame> frame) {
    m_lastVideoEnd = frame->pts + frame->duration;
    m_frameIssued = true;
    ++m_issuedFrames;
    m_bridge->setFrame(std::move(frame));
    emit frameRequested();
}

void NativeVideoEngine::framePresented(uint64_t generation, bool freshFrame) {
    if (!m_hasMedia || generation != m_generation) return;
    if (freshFrame) {
        ++m_presentedFrames;
        emit presentationChanged();
    }
    if (m_eof) return;
    if (m_seekPending) { m_seekPending = false; emit seekCompleted(m_position); }
    scheduleAt(0);
}

void NativeVideoEngine::pump() {
    if (!m_hasMedia || !m_work || m_eof) return;
    ++m_schedulerWakeups;
    const auto work = m_work;
    QString error;
    NativeMediaInfo metadata;
    uint64_t metadataGeneration = 0;
    QVariantMap updatedVideoDecoder;
    QVariantMap updatedMediaInfo;
    QString updatedHdrFormat;
    bool updatedIsHdr = false;
    bool hasDecoderUpdate = false;
    bool hasHdrUpdate = false;
    bool ended;
    {
        std::lock_guard lock(work->mutex);
        error = work->error;
        ended = work->ended;
        if (work->opened && work->metadataGeneration != m_metadataGeneration) {
            metadata = work->info;
            metadataGeneration = work->metadataGeneration;
        } else if (work->opened && work->generation == m_generation
                   && (work->info.videoDecoder != m_info.videoDecoder
                       || work->info.video.hdrFormat != m_info.video.hdrFormat
                       || work->info.video.isHdr != m_info.video.isHdr)) {
            updatedVideoDecoder = work->info.videoDecoder;
            updatedMediaInfo = work->info.mediaInfo;
            updatedHdrFormat = work->info.video.hdrFormat;
            updatedIsHdr = work->info.video.isHdr;
            hasDecoderUpdate = true;
            hasHdrUpdate = (updatedHdrFormat != m_info.video.hdrFormat || updatedIsHdr != m_info.video.isHdr);
        }
    }
    if (!error.isEmpty()) { fail(error); return; }
    if (hasDecoderUpdate) {
        m_info.videoDecoder = std::move(updatedVideoDecoder);
        m_info.video.hdrFormat = std::move(updatedHdrFormat);
        m_info.video.isHdr = updatedIsHdr;
        if (!updatedMediaInfo.isEmpty()) m_info.mediaInfo = std::move(updatedMediaInfo);
        if (hasHdrUpdate) emit tracksChanged();
    }
    if (metadataGeneration && metadataGeneration == m_generation) {
        const bool firstMetadata = m_metadataGeneration == 0;
        m_metadataGeneration = metadataGeneration;
        m_info = std::move(metadata);
        if (m_info.audioTrack >= 0) {
            m_audio = std::make_unique<NativeAudioOutput>();
            const QPointer<NativeVideoEngine> owner(this);
            const auto generation = m_generation;
            m_audio->setStateChangedCallback([owner, generation] {
                if (owner) QMetaObject::invokeMethod(owner, [owner, generation] {
                    if (owner && generation == owner->m_generation) owner->scheduleAt(0);
                }, Qt::QueuedConnection);
            });
            m_audio->setVolume(m_volume);
            m_audio->setMuted(m_muted);
            if (!m_audio->open(m_audioTarget)) { fail(m_audio->error()); return; }
        }
        if (firstMetadata) emit mediaOpened();
        else emit tracksChanged();
        if (m_work != work) return;
    }
    if (m_audio && m_audio->failed()) { fail(m_audio->error()); return; }
    if (!feedAudio(work) || m_work != work) return;
    if (!m_frameIssued) {
        std::shared_ptr<const NativeVideoFrame> frame;
        {
            std::lock_guard lock(work->mutex);
            if (!work->video.empty()) { frame = std::move(work->video.front()); work->video.pop_front(); work->preview = false; }
        }
        if (frame) { issueFrame(std::move(frame)); work->changed.notify_all(); if (m_work != work) return; }
    }
    if (m_paused) {
        if ((!m_frameIssued || !m_bridge->renderReady()) && !ended) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(m_startDeadline - NativePlaybackClock::Clock::now()).count();
            if (remaining <= 0) fail(QStringLiteral("Native paused preview timed out"));
            else scheduleAt(static_cast<int>(remaining));
        }
        return;
    }
    if (!m_started) {
        if (m_frameIssued && m_bridge->renderReady() && (!m_audio || m_audioTimelineStarted)) {
            if (m_audio && !m_audio->setPaused(false)) { fail(m_audio->error()); return; }
            m_clock.reset(m_origin, false);
            m_started = true;
        } else {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(m_startDeadline - NativePlaybackClock::Clock::now()).count();
            if (remaining <= 0) fail(QStringLiteral("Native decode/surface/PCM startup timed out"));
            else scheduleAt(static_cast<int>(remaining));
            return;
        }
    }
    if (m_audio && !m_audio->ready()) {
        if (NativePlaybackClock::Clock::now() >= m_startDeadline) fail(QStringLiteral("Native PCM format/graph activation timed out"));
        else scheduleAt(50);
        return;
    }
    m_position = position();
    if (ended && m_audio && !m_pendingAudio) {
        bool noAudio;
        { std::lock_guard lock(work->mutex); noAudio = work->audio.empty(); }
        if (noAudio) {
            m_audio->markEndOfInput();
            double audible;
            if (!m_audioClockFinished && m_audio->freeFrames() == NativePcmRing::capacityFrames
                && m_audio->clockPosition(audible) && audible >= m_audio->submittedEndPosition() - 0.002) {
                m_audioClockFinished = true;
                m_clock.reset(audible, false);
                m_position = audible;
            }
        }
    }
    std::shared_ptr<const NativeVideoFrame> selected;
    std::vector<std::shared_ptr<const NativeVideoFrame>> dropped;
    double nextPts = -1.0;
    bool queuesEmpty;
    {
        std::lock_guard lock(work->mutex);
        while (!work->video.empty() && work->video.front()->pts <= m_position + 0.002) {
            if (selected) { dropped.push_back(std::move(selected)); ++m_droppedFrames; }
            selected = std::move(work->video.front());
            work->video.pop_front();
        }
        if (!work->video.empty()) nextPts = work->video.front()->pts;
        queuesEmpty = work->video.empty() && work->audio.empty() && !m_pendingAudio;
    }
    if (selected) { issueFrame(std::move(selected)); work->changed.notify_all(); if (m_work != work) return; }
    emit positionChanged(m_position);
    if (m_work != work) return;
    const bool audioFinished = !m_audio || m_audioClockFinished;
    if (ended && queuesEmpty && audioFinished && m_position + 0.002 >= m_lastVideoEnd) {
        m_position = std::max(m_lastVideoEnd, m_audio ? m_audio->submittedEndPosition() : m_lastVideoEnd);
        m_eof = m_paused = true;
        m_timer.stop();
        m_clock.reset(m_position, true);
        if (m_audio) m_audio->setPaused(true);
        { std::lock_guard lock(work->mutex); work->paused = true; }
        emit pausedChanged(true);
        if (m_work != work) return;
        emit positionChanged(m_position);
        if (m_work != work) return;
        emit finished();
        return;
    }
    int delay = m_audio ? 50 : 1000;
    if (nextPts >= 0) delay = static_cast<int>(std::clamp(std::ceil((nextPts - m_position) * 1000), 1.0, static_cast<double>(delay)));
    else if (ended) delay = static_cast<int>(std::clamp(std::ceil((m_lastVideoEnd - m_position) * 1000), 1.0, static_cast<double>(delay)));
    if (m_audio || nextPts >= 0 || ended) scheduleAt(delay);
}

QVariantMap NativeVideoEngine::diagnostics() const {
    const auto budget = m_budget.snapshot();
    QVariantMap result = m_work ? m_work->stats() : m_lastWorkStats;
    result.insert(QStringLiteral("generation"), static_cast<qulonglong>(m_generation));
    result.insert(QStringLiteral("active"), m_hasMedia);
    result.insert(QStringLiteral("paused"), m_paused);
    result.insert(QStringLiteral("eofReached"), m_eof);
    result.insert(QStringLiteral("schedulerTimerActive"), m_timer.isActive());
    result.insert(QStringLiteral("schedulerWakeups"), static_cast<qulonglong>(m_schedulerWakeups));
    result.insert(QStringLiteral("issuedFrames"), static_cast<qulonglong>(m_issuedFrames));
    result.insert(QStringLiteral("presentedFrames"), static_cast<qulonglong>(m_presentedFrames));
    result.insert(QStringLiteral("droppedFrames"), static_cast<qulonglong>(m_droppedFrames));
    result.insert(QStringLiteral("ownedFrameBytes"), static_cast<qulonglong>(budget.bytes));
    result.insert(QStringLiteral("ownedFrames"), static_cast<qulonglong>(budget.frames));
    result.insert(QStringLiteral("peakReservedFrameBytes"), static_cast<qulonglong>(budget.peakBytes));
    result.insert(QStringLiteral("peakOwnedFrames"), static_cast<qulonglong>(budget.peakFrames));
    result.insert(QStringLiteral("frameBudgetBytes"), static_cast<qulonglong>(budget.byteLimit));
    result.insert(QStringLiteral("frameBudgetCount"), static_cast<qulonglong>(budget.frameLimit));
    result.insert(QStringLiteral("position"), position());
    result.insert(QStringLiteral("clockSource"), m_audio && !m_audioClockFinished ? QStringLiteral("estimated_pipewire_audible") : QStringLiteral("monotonic"));
    const bool zeroCopy = m_bridge->zeroCopyImportActive();
    const bool vulkanDecoded = m_info.videoDecoder.value(QStringLiteral("vulkanActive")).toBool();
    const bool vaapiDecoded = m_info.videoDecoder.value(QStringLiteral("vaapiActive")).toBool();
    const bool vulkanZeroCopy = vulkanDecoded && zeroCopy;
    const bool vaapiZeroCopy = vaapiDecoded && zeroCopy;
    const bool hwZeroCopy = vulkanZeroCopy || vaapiZeroCopy;
    const QString activeMode = vulkanZeroCopy ? QStringLiteral("vulkan_video")
        : (vaapiZeroCopy ? QStringLiteral("vaapi_dmabuf") : QStringLiteral("software"));
    result.insert(QStringLiteral("hwdecOption"), m_hwdecOption);
    result.insert(QStringLiteral("cpuDecode"), !hwZeroCopy);
    result.insert(QStringLiteral("zeroCopy"), hwZeroCopy);
    if (!m_info.videoDecoder.isEmpty()) {
        QVariantMap videoDecoder = m_info.videoDecoder;
        videoDecoder.insert(QStringLiteral("mode"), activeMode);
        videoDecoder.insert(QStringLiteral("zeroCopy"), hwZeroCopy);
        videoDecoder.insert(QStringLiteral("requestedOption"), m_hwdecOption);
        if (!hwZeroCopy && videoDecoder.value(QStringLiteral("fallbackReason")).toString().isEmpty()
            && !m_hwdecFallbackReason.isEmpty()) {
            videoDecoder.insert(QStringLiteral("fallbackReason"), m_hwdecFallbackReason);
        }
        result.insert(QStringLiteral("videoDecoder"), videoDecoder);
    }
    if (!m_info.sourceColor.isEmpty()) result.insert(QStringLiteral("sourceColor"), m_info.sourceColor);
    result.insert(QStringLiteral("outputColorSpace"), QStringLiteral("rec709_bt1886_100nits_sdr"));
    result.insert(QStringLiteral("physicalHdrActive"), false);
    result.insert(QStringLiteral("lastError"), m_error);
    if (m_audio) result.insert(QStringLiteral("audio"), m_audio->diagnostics());
    return result;
}

} // namespace luma
