#include "NativeAudioOutput.hpp"
#include "NativePlaybackBuffers.hpp"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>

namespace luma {
namespace {
constexpr int64_t unsetPts = std::numeric_limits<int64_t>::min();
constexpr int64_t nanosecondsPerSecond = 1000000000;
int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

struct NativeAudioOutput::State {
    State() {
        static std::once_flag initialized;
        std::call_once(initialized, [] { pw_init(nullptr, nullptr); });
    }
    ~State() { close(); }
    void close() {
        closing.store(true, std::memory_order_release);
        paused.store(true, std::memory_order_release);
        if (loopStarted) {
            pw_thread_loop_lock(loop);
            if (stream) pw_stream_set_active(stream, false);
            pw_thread_loop_unlock(loop);
            pw_thread_loop_stop(loop);
        }
        if (stream) { spa_hook_remove(&listener); pw_stream_destroy(stream); stream = nullptr; }
        if (routeLossTimer && loop) { pw_loop_destroy_source(pw_thread_loop_get_loop(loop), routeLossTimer); routeLossTimer = nullptr; }
        if (registry) { spa_hook_remove(&registryListener); pw_proxy_destroy(reinterpret_cast<pw_proxy *>(registry)); registry = nullptr; }
        if (core) { spa_hook_remove(&coreListener); pw_core_disconnect(core); core = nullptr; }
        if (context) { pw_context_destroy(context); context = nullptr; }
        if (loop) { pw_thread_loop_destroy(loop); loop = nullptr; }
        loopStarted = false;
    }
    bool fail(const QString &reason) {
        {
            std::lock_guard lock(mutex);
            if (errorFlag.load(std::memory_order_acquire)) return false;
            lastError = reason.left(512);
            errorFlag.store(true, std::memory_order_release);
        }
        notify();
        return false;
    }
    void notify() {
        std::function<void()> callback;
        { std::lock_guard lock(mutex); callback = stateChanged; }
        if (callback) callback();
    }
    void armRouteLossTimer() noexcept {
        if (!loop || !routeLossTimer) return;
        struct timespec timeout{};
        timeout.tv_sec = 0;
        timeout.tv_nsec = 300000000; // 300 ms grace for transient WirePlumber sink relink / quantum renegotiation
        pw_loop_update_timer(pw_thread_loop_get_loop(loop), routeLossTimer, &timeout, nullptr, false);
    }
    void disarmRouteLossTimer() noexcept {
        if (!loop || !routeLossTimer) return;
        pw_loop_update_timer(pw_thread_loop_get_loop(loop), routeLossTimer, nullptr, nullptr, false);
    }
    static void onRouteLossTimeout(void *opaque, uint64_t) {
        auto &state = *static_cast<State *>(opaque);
        if (state.closing.load(std::memory_order_acquire)
            || state.paused.load(std::memory_order_acquire)
            || state.ended.load(std::memory_order_acquire)) return;
        if (state.streamState.load(std::memory_order_acquire) == PW_STREAM_STATE_PAUSED) {
            state.fail(QStringLiteral("Native PipeWire active output lost its graph route"));
        }
    }
    static void onStateChanged(void *opaque, pw_stream_state previous, pw_stream_state current, const char *error) {
        auto &state = *static_cast<State *>(opaque);
        state.streamState.store(current, std::memory_order_release);
        if (!state.closing.load(std::memory_order_acquire)) {
            if (current == PW_STREAM_STATE_STREAMING) state.disarmRouteLossTimer();
            if (current == PW_STREAM_STATE_ERROR) {
                state.disarmRouteLossTimer();
                state.fail(QStringLiteral("Native PipeWire stream failed: %1").arg(QString::fromUtf8(error ? error : "unknown")));
            } else if (current == PW_STREAM_STATE_UNCONNECTED && previous >= PW_STREAM_STATE_PAUSED) {
                state.disarmRouteLossTimer();
                state.fail(QStringLiteral("Native PipeWire stream disconnected"));
            } else if (current == PW_STREAM_STATE_PAUSED && previous == PW_STREAM_STATE_STREAMING
                && !state.paused.load(std::memory_order_acquire) && !state.ended.load(std::memory_order_acquire)) {
                if (state.routeLossTimer) state.armRouteLossTimer();
                else state.fail(QStringLiteral("Native PipeWire active output lost its graph route"));
            } else state.notify();
        }
    }
    static void onGlobal(void *opaque, uint32_t identifier, uint32_t, const char *type, uint32_t, const spa_dict *properties) {
        auto &state = *static_cast<State *>(opaque);
        if (!type || std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0 || !properties
            || state.targetBytes.isEmpty() || state.targetBytes == "auto") return;
        const char *name = spa_dict_lookup(properties, PW_KEY_NODE_NAME);
        const char *serial = spa_dict_lookup(properties, PW_KEY_OBJECT_SERIAL);
        if ((name && state.targetBytes == name) || (serial && state.targetBytes == serial))
            state.targetNode.store(identifier, std::memory_order_release);
    }
    static void onGlobalRemoved(void *opaque, uint32_t identifier) {
        auto &state = *static_cast<State *>(opaque);
        if (identifier == state.targetNode.load(std::memory_order_acquire) && !state.closing.load(std::memory_order_acquire))
            state.fail(QStringLiteral("Native PipeWire selected output device disappeared"));
    }
    static void onParamChanged(void *opaque, uint32_t identifier, const spa_pod *parameter) {
        auto &state = *static_cast<State *>(opaque);
        if (identifier != SPA_PARAM_Format || !parameter) return;
        spa_audio_info_raw format{};
        if (spa_format_audio_raw_parse(parameter, &format) < 0 || format.format != SPA_AUDIO_FORMAT_S16_LE
            || format.rate != NativePcmRing::sampleRate || format.channels != NativePcmRing::channels) {
            state.fail(QStringLiteral("Native PipeWire did not negotiate 48 kHz stereo S16 PCM"));
            return;
        }
        state.formatReady.store(true, std::memory_order_release);
        state.notify();
    }
    static void onCoreError(void *opaque, uint32_t identifier, int, int result, const char *) {
        auto &state = *static_cast<State *>(opaque);
        if (identifier == PW_ID_CORE && result < 0 && !state.closing.load(std::memory_order_acquire))
            state.fail(QStringLiteral("Native PipeWire server/graph connection failed (%1)").arg(result));
    }
    void publishClock() noexcept {
        const int64_t first = firstPtsNs.load(std::memory_order_acquire);
        if (first == unsetPts || ring.consumedFrames() == 0) return;
        pw_time timing{};
        if (pw_stream_get_time_n(stream, &timing, sizeof(timing)) < 0 || timing.rate.denom == 0 || timing.rate.num == 0) return;
        const auto current = static_cast<int64_t>(pw_stream_get_nsec(stream));
        const int64_t elapsed = std::max<int64_t>(0, current - timing.now);
        const long double graphDelay = static_cast<long double>(timing.delay) * timing.rate.num
            * nanosecondsPerSecond / timing.rate.denom - elapsed;
        const long double queuedDelay = (static_cast<long double>(timing.queued) + timing.buffered)
            * nanosecondsPerSecond / NativePcmRing::sampleRate;
        const int64_t delay = static_cast<int64_t>(std::clamp(graphDelay + queuedDelay, 0.0L, 10.0L * nanosecondsPerSecond));
        const uint64_t consumed = ring.consumedFrames();
        const int64_t tail = first + static_cast<int64_t>(consumed / NativePcmRing::sampleRate * nanosecondsPerSecond
            + consumed % NativePcmRing::sampleRate * nanosecondsPerSecond / NativePcmRing::sampleRate);
        clockSequence.fetch_add(1, std::memory_order_acq_rel);
        clockPtsNs.store(tail - delay, std::memory_order_relaxed);
        clockTimeNs.store(current, std::memory_order_relaxed);
        clockTailNs.store(tail, std::memory_order_relaxed);
        clockDelayNs.store(delay, std::memory_order_relaxed);
        clockPausedNs.store(totalPausedNs.load(std::memory_order_acquire), std::memory_order_relaxed);
        clockSequence.fetch_add(1, std::memory_order_release);
        clockValid.store(true, std::memory_order_release);
    }
    static void onProcess(void *opaque) noexcept {
        auto &state = *static_cast<State *>(opaque);
        state.processCallbacks.fetch_add(1, std::memory_order_relaxed);
        auto *queued = pw_stream_dequeue_buffer(state.stream);
        if (!queued) return;
        auto *buffer = queued->buffer;
        if (!buffer || buffer->n_datas != 1 || !buffer->datas[0].data || !buffer->datas[0].chunk) {
            state.realtimeError.store(1, std::memory_order_release);
            queued->size = 0;
            pw_stream_queue_buffer(state.stream, queued);
            return;
        }
        auto &data = buffer->datas[0];
        size_t requested = data.maxsize / (NativePcmRing::channels * sizeof(int16_t));
        if (queued->requested > 0) requested = std::min(requested, static_cast<size_t>(queued->requested));
        auto *samples = static_cast<int16_t *>(data.data);
        const size_t frames = state.paused.load(std::memory_order_acquire) ? 0 : state.ring.pull(samples, requested);
        if (frames < requested && !state.paused.load(std::memory_order_relaxed) && !state.ended.load(std::memory_order_relaxed))
            state.underruns.fetch_add(1, std::memory_order_relaxed);
        const int gain = state.gain.load(std::memory_order_relaxed);
        if (state.muted.load(std::memory_order_relaxed) || gain == 0)
            std::memset(samples, 0, frames * NativePcmRing::channels * sizeof(int16_t));
        else if (gain != 32768) {
            for (size_t sample = 0; sample < frames * NativePcmRing::channels; ++sample)
                samples[sample] = static_cast<int16_t>(std::clamp(static_cast<int32_t>(samples[sample]) * gain / 32768, -32768, 32767));
        }
        data.chunk->offset = 0;
        data.chunk->stride = NativePcmRing::channels * sizeof(int16_t);
        data.chunk->size = static_cast<uint32_t>(frames * NativePcmRing::channels * sizeof(int16_t));
        queued->size = frames;
        if (pw_stream_queue_buffer(state.stream, queued) < 0) state.realtimeError.store(2, std::memory_order_release);
        if (frames > 0) state.publishClock();
    }
    bool readClock(double &seconds) const {
        if (!clockValid.load(std::memory_order_acquire)) return false;
        if (paused.load(std::memory_order_acquire)) {
            seconds = static_cast<double>(frozenPtsNs.load(std::memory_order_acquire)) / nanosecondsPerSecond;
            return true;
        }
        for (int attempt = 0; attempt < 8; ++attempt) {
            const auto sequence = clockSequence.load(std::memory_order_acquire);
            if (sequence & 1U) continue;
            const auto position = clockPtsNs.load(std::memory_order_relaxed);
            const auto timestamp = clockTimeNs.load(std::memory_order_relaxed);
            const auto tail = clockTailNs.load(std::memory_order_relaxed);
            const auto publishedPause = clockPausedNs.load(std::memory_order_relaxed);
            if (sequence != clockSequence.load(std::memory_order_acquire)) continue;
            const int64_t elapsed = std::max<int64_t>(0, nowNs() - timestamp
                - (totalPausedNs.load(std::memory_order_acquire) - publishedPause));
            seconds = static_cast<double>(std::min(tail, position + elapsed)) / nanosecondsPerSecond;
            return std::isfinite(seconds);
        }
        return false;
    }

    pw_thread_loop *loop = nullptr;
    pw_context *context = nullptr;
    pw_core *core = nullptr;
    pw_registry *registry = nullptr;
    pw_stream *stream = nullptr;
    spa_source *routeLossTimer = nullptr;
    spa_hook listener{};
    spa_hook coreListener{};
    spa_hook registryListener{};
    bool loopStarted = false;
    NativePcmRing ring;
    QString target;
    QByteArray targetBytes;
    std::atomic<uint32_t> targetNode{PW_ID_ANY};
    mutable std::mutex mutex;
    QString lastError;
    std::function<void()> stateChanged;
    std::atomic<pw_stream_state> streamState{PW_STREAM_STATE_UNCONNECTED};
    std::atomic<bool> formatReady{false};
    std::atomic<bool> errorFlag{false};
    std::atomic<bool> closing{false};
    std::atomic<bool> paused{true};
    std::atomic<bool> muted{false};
    std::atomic<bool> ended{false};
    std::atomic<int> gain{32768};
    std::atomic<int> realtimeError{0};
    std::atomic<int64_t> firstPtsNs{unsetPts};
    std::atomic<uint64_t> underruns{0};
    std::atomic<uint64_t> processCallbacks{0};
    std::atomic<uint64_t> clockSequence{0};
    std::atomic<int64_t> clockPtsNs{0};
    std::atomic<int64_t> clockTimeNs{0};
    std::atomic<int64_t> clockTailNs{0};
    std::atomic<int64_t> clockDelayNs{0};
    std::atomic<int64_t> clockPausedNs{0};
    std::atomic<int64_t> frozenPtsNs{0};
    std::atomic<int64_t> pauseStartNs{0};
    std::atomic<int64_t> totalPausedNs{0};
    std::atomic<bool> clockValid{false};
};

NativeAudioOutput::NativeAudioOutput() : m_state(std::make_unique<State>()) {}
NativeAudioOutput::~NativeAudioOutput() = default;

bool NativeAudioOutput::open(const QString &target) {
    auto &state = *m_state;
    if (state.loop || target.size() > 512 || target.contains(QChar::Null)
        || target.contains(QLatin1Char('\n')) || target.contains(QLatin1Char('\r')))
        return state.fail(QStringLiteral("Invalid/already opened native PCM output"));
    state.target = target;
    state.targetBytes = target.toUtf8();
    state.loop = pw_thread_loop_new("luma-native-audio", nullptr);
    if (!state.loop) return state.fail(QStringLiteral("Native PipeWire loop creation failed"));
    state.routeLossTimer = pw_loop_add_timer(pw_thread_loop_get_loop(state.loop), State::onRouteLossTimeout, &state);
    state.context = pw_context_new(pw_thread_loop_get_loop(state.loop), nullptr, 0);
    if (!state.context) return state.fail(QStringLiteral("Native PipeWire context creation failed"));
    state.core = pw_context_connect(state.context, nullptr, 0);
    if (!state.core) return state.fail(QStringLiteral("Native PipeWire server connection failed"));
    static const pw_core_events coreEvents = [] {
        pw_core_events result{};
        result.version = PW_VERSION_CORE_EVENTS;
        result.error = State::onCoreError;
        return result;
    }();
    pw_core_add_listener(state.core, &state.coreListener, &coreEvents, &state);
    state.registry = pw_core_get_registry(state.core, PW_VERSION_REGISTRY, 0);
    if (!state.registry) return state.fail(QStringLiteral("Native PipeWire device registry creation failed"));
    static const pw_registry_events registryEvents = [] {
        pw_registry_events result{};
        result.version = PW_VERSION_REGISTRY_EVENTS;
        result.global = State::onGlobal;
        result.global_remove = State::onGlobalRemoved;
        return result;
    }();
    pw_registry_add_listener(state.registry, &state.registryListener, &registryEvents, &state);
    auto *properties = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_MEDIA_ROLE, "Movie", PW_KEY_APP_NAME, "LumaCinema", PW_KEY_NODE_NAME, "luma-native-video-audio",
        PW_KEY_NODE_LATENCY, "1024/48000", nullptr);
    if (!properties) return state.fail(QStringLiteral("Native PipeWire properties allocation failed"));
    if (!target.isEmpty() && target != QLatin1String("auto"))
        pw_properties_set(properties, PW_KEY_TARGET_OBJECT, target.toUtf8().constData());
    state.stream = pw_stream_new(state.core, "LumaCinema native PCM", properties);
    if (!state.stream) return state.fail(QStringLiteral("Native PipeWire stream creation failed"));
    static const pw_stream_events events = [] {
        pw_stream_events result{};
        result.version = PW_VERSION_STREAM_EVENTS;
        result.state_changed = State::onStateChanged;
        result.param_changed = State::onParamChanged;
        result.process = State::onProcess;
        return result;
    }();
    pw_stream_add_listener(state.stream, &state.listener, &events, &state);
    std::array<uint8_t, 1024> storage{};
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage.data(), storage.size());
    spa_audio_info_raw format{};
    format.format = SPA_AUDIO_FORMAT_S16_LE;
    format.rate = NativePcmRing::sampleRate;
    format.channels = NativePcmRing::channels;
    format.position[0] = SPA_AUDIO_CHANNEL_FL;
    format.position[1] = SPA_AUDIO_CHANNEL_FR;
    const spa_pod *parameters[]{spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &format)};
    const auto flags = static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS
        | PW_STREAM_FLAG_RT_PROCESS | PW_STREAM_FLAG_INACTIVE | PW_STREAM_FLAG_DONT_RECONNECT);
    if (pw_stream_connect(state.stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, parameters, 1) < 0)
        return state.fail(QStringLiteral("Native PipeWire output connection failed"));
    if (pw_thread_loop_start(state.loop) < 0) return state.fail(QStringLiteral("Native PipeWire loop start failed"));
    state.loopStarted = true;
    return true;
}

bool NativeAudioOutput::failed() const { return m_state->errorFlag.load(std::memory_order_acquire) || m_state->realtimeError.load(std::memory_order_acquire) != 0; }
bool NativeAudioOutput::ready() const { return !failed() && m_state->formatReady.load(std::memory_order_acquire) && m_state->streamState.load(std::memory_order_acquire) >= PW_STREAM_STATE_PAUSED; }

bool NativeAudioOutput::setPaused(bool paused) {
    auto &state = *m_state;
    if (!state.loopStarted || !state.stream) return state.fail(QStringLiteral("Native PipeWire output is not open"));
    if (state.paused.load(std::memory_order_acquire) == paused) return !failed();
    pw_thread_loop_lock(state.loop);
    const int result = pw_stream_set_active(state.stream, !paused);
    if (result >= 0) {
        if (paused) {
            state.disarmRouteLossTimer();
            double position = 0.0;
            state.readClock(position);
            state.frozenPtsNs.store(static_cast<int64_t>(std::llround(position * nanosecondsPerSecond)), std::memory_order_release);
            state.pauseStartNs.store(nowNs(), std::memory_order_release);
        } else {
            const auto started = state.pauseStartNs.load(std::memory_order_acquire);
            if (started > 0) state.totalPausedNs.fetch_add(std::max<int64_t>(0, nowNs() - started), std::memory_order_acq_rel);
        }
        state.paused.store(paused, std::memory_order_release);
    }
    pw_thread_loop_unlock(state.loop);
    return result >= 0 || state.fail(QStringLiteral("Native PipeWire pause/activation failed"));
}
void NativeAudioOutput::setVolume(double volume) {
    if (std::isfinite(volume)) m_state->gain.store(static_cast<int>(std::llround(std::clamp(volume, 0.0, 150.0) * 32768 / 100.0)), std::memory_order_relaxed);
}
void NativeAudioOutput::setMuted(bool muted) { m_state->muted.store(muted, std::memory_order_relaxed); }
void NativeAudioOutput::setStateChangedCallback(std::function<void()> callback) { std::lock_guard lock(m_state->mutex); m_state->stateChanged = std::move(callback); }

qsizetype NativeAudioOutput::writePcm(const char *samples, qsizetype bytes, double pts) {
    auto &state = *m_state;
    if (failed()) return -1;
    if (!samples || bytes < 0 || bytes % 4 != 0 || !std::isfinite(pts) || std::abs(pts) > 100000000.0) {
        state.fail(QStringLiteral("Native PCM data/timestamp is invalid"));
        return -1;
    }
    if (bytes == 0 || state.ring.freeFrames() == 0) return 0;
    const auto first = state.firstPtsNs.load(std::memory_order_acquire);
    if (first != unsetPts) {
        const double expected = static_cast<double>(first) / nanosecondsPerSecond
            + static_cast<double>(state.ring.writtenFrames()) / NativePcmRing::sampleRate;
        if (std::abs(pts - expected) > 0.02) {
            state.fail(QStringLiteral("Native PCM timestamp discontinuity requires mpv"));
            return -1;
        }
    } else state.firstPtsNs.store(static_cast<int64_t>(std::llround(pts * nanosecondsPerSecond)), std::memory_order_release);
    const size_t frames = state.ring.push(reinterpret_cast<const int16_t *>(samples), static_cast<size_t>(bytes / 4));
    return static_cast<qsizetype>(frames * 4);
}
size_t NativeAudioOutput::freeFrames() const { return m_state->ring.freeFrames(); }
void NativeAudioOutput::markEndOfInput() { m_state->ended.store(true, std::memory_order_release); }
bool NativeAudioOutput::clockPosition(double &seconds) const { return m_state->readClock(seconds); }
double NativeAudioOutput::submittedEndPosition() const {
    const auto first = m_state->firstPtsNs.load(std::memory_order_acquire);
    return first == unsetPts ? 0.0 : static_cast<double>(first) / nanosecondsPerSecond
        + static_cast<double>(m_state->ring.writtenFrames()) / NativePcmRing::sampleRate;
}
QString NativeAudioOutput::error() const {
    const int realtime = m_state->realtimeError.load(std::memory_order_acquire);
    if (realtime == 1) return QStringLiteral("Native PipeWire returned an invalid PCM buffer");
    if (realtime == 2) return QStringLiteral("Native PipeWire buffer submission failed");
    std::lock_guard lock(m_state->mutex);
    return m_state->lastError;
}
QVariantMap NativeAudioOutput::diagnostics() const {
    double position = 0.0;
    const bool valid = clockPosition(position);
    return {{QStringLiteral("backend"), QStringLiteral("pipewire_native_pcm")},
        {QStringLiteral("ready"), ready()}, {QStringLiteral("failed"), failed()},
        {QStringLiteral("state"), QString::fromLatin1(pw_stream_state_as_string(m_state->streamState.load(std::memory_order_acquire)))},
        {QStringLiteral("sampleRate"), 48000}, {QStringLiteral("channels"), 2}, {QStringLiteral("sampleFormat"), QStringLiteral("s16")},
        {QStringLiteral("target"), m_state->target}, {QStringLiteral("queueCapacityFrames"), static_cast<qulonglong>(NativePcmRing::capacityFrames)},
        {QStringLiteral("targetObserved"), m_state->targetNode.load(std::memory_order_acquire) != PW_ID_ANY},
        {QStringLiteral("queuedFrames"), static_cast<qulonglong>(m_state->ring.availableFrames())},
        {QStringLiteral("writtenFrames"), static_cast<qulonglong>(m_state->ring.writtenFrames())},
        {QStringLiteral("consumedFrames"), static_cast<qulonglong>(m_state->ring.consumedFrames())},
        {QStringLiteral("underruns"), static_cast<qulonglong>(m_state->underruns.load(std::memory_order_relaxed))},
        {QStringLiteral("processCallbacks"), static_cast<qulonglong>(m_state->processCallbacks.load(std::memory_order_relaxed))},
        {QStringLiteral("clockValid"), valid}, {QStringLiteral("clockPosition"), position},
        {QStringLiteral("clockSource"), QStringLiteral("estimated_pipewire_audible")},
        {QStringLiteral("estimatedDelayMs"), static_cast<double>(m_state->clockDelayNs.load(std::memory_order_relaxed)) / 1000000.0},
        {QStringLiteral("lastError"), error()}};
}

} // namespace luma
