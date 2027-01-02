#pragma once

#include "backend/PlaybackSession.hpp"
#include "video/native/NativeVideoBridge.hpp"

#include <QList>
#include <QPointer>
#include <QTimer>
#include <functional>
#include <memory>

class QQuickWindow;

namespace luma {

class NativeVideoEngine;
class NativeVulkanContext;
class VideoViewportItem;

struct NativePlaybackState {
    struct Action {
        QString key;
        std::function<void()> execute;
    };
    NativePlaybackState();
    ~NativePlaybackState();
    std::shared_ptr<NativeVideoBridge> bridge;
#if LUMA_HAS_NATIVE_PLACEBO
    std::unique_ptr<NativeVideoEngine> engine;
#endif
    std::shared_ptr<NativeVulkanContext> vulkan;
    QPointer<QQuickWindow> window;
    QPointer<VideoViewportItem> probeSurface;
    QTimer deadline;
    std::optional<PlaybackSession::Request> pendingNative;
    std::optional<PlaybackSession::Request> pendingMpv;
    QList<Action> actions;
    std::optional<QStringList> shaderOverride;
    bool overrideLinearDownscaling = true;
    QVariantMap lastEngineDiagnostics;
    QString fallbackReason;
    uint64_t generation = 0;
    uint64_t nextReply = uint64_t{1} << 62;
    uint64_t stopReply = 0;
    uint64_t loadReply = 0;
    int64_t playlistEntry = -1;
    int64_t activeFallbackEntry = -1;
    int fallbackAudio = -2;
    int fallbackSubtitle = -2;
    int pendingAudioSelection = -2;
    int pendingSubtitleSelection = -2;
    bool requested = false;
    bool cliOverride = false;
    bool selected = false;
    bool suppressMpv = false;
    bool startingMpv = false;
    bool restoringFallbackTracks = false;
    bool startSeen = false;
    bool desiredPaused = false;
    bool mpvContextReady = true;
    bool fallbackRetryUsed = false;
    double fallbackPosition = 0.0;
    bool pauseAfterFallbackSeek = false;
    uint64_t pauseAfterFallbackSeekGeneration = 0;
};

}
