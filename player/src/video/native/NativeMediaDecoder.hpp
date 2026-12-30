#pragma once

#include "video/IVideoEngine.hpp"
#include "NativePlaybackBuffers.hpp"

#include <QByteArray>
#include <QImage>
#include <QRect>
#include <QVariantList>
#include <QVariantMap>
#include <atomic>
#include <memory>

struct AVFrame;

namespace luma {

struct NativeFrameColor {
    int primaries;
    int transfer;
    int matrix;
    int range;
    QVariantMap diagnostics() const;
};

struct NativeVideoFrame {
    std::shared_ptr<AVFrame> frame;
    std::shared_ptr<NativeFrameBudget::Lease> lease;
    double pts = 0.0;
    double duration = 0.0;
    uint64_t generation = 0;
    uint64_t serial = 0;
    size_t bytes = 0;
    QImage subtitle;
    QRect subtitleRect;
    bool attachLease(std::shared_ptr<NativeFrameBudget::Lease> value);
    NativeFrameColor color() const;
};

struct NativeAudioChunk {
    QByteArray pcm;
    double pts = 0.0;
};

struct NativeMediaInfo {
    VideoStreamSpec video;
    QVariantMap videoDecoder;
    QVariantMap sourceColor;
    QVariantMap mediaInfo;
    QVariantList audioTracks;
    QVariantList subtitleTracks;
    QVariantList chapters;
    double duration = 0.0;
    double audioStartPosition = 0.0;
    int audioTrack = -1;
    int subtitleTrack = -1;
    bool hasAudio = false;
};

class NativeMediaDecoder {
public:
    enum class Result { Video, Audio, End, Cancelled, Error };
    static constexpr size_t maxFrameBytes = 64 * 1024 * 1024;
    static constexpr int audioSampleRate = 48000;
    static constexpr int audioChannels = 2;
    static constexpr int audioBytesPerFrame = 4;

    explicit NativeMediaDecoder(std::atomic<bool> &cancelled);
    ~NativeMediaDecoder();
    NativeMediaDecoder(const NativeMediaDecoder &) = delete;
    NativeMediaDecoder &operator=(const NativeMediaDecoder &) = delete;

    bool open(const MediaOpenRequest &request);
    Result next(NativeVideoFrame &video, NativeAudioChunk &audio);
    bool seek(double seconds);
    bool selectAudio(int streamIndex);
    bool selectSubtitle(int streamIndex);
    const NativeMediaInfo &info() const;
    QString error() const;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace luma
