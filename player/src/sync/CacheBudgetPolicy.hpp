#pragma once

#include <QJsonObject>
#include <QString>
#include <cstdint>

namespace luma {

enum class MediaCacheProfile {
    Idle,
    LocalVideo,
    RemoteVideo,
    LiveStream,
    PureAudioLocal,
    PureAudioRemote,
};

struct CacheBudgetRequest {
    MediaCacheProfile profile = MediaCacheProfile::Idle;
    int userLocalVideoMB = 64;
    int userRemoteVideoMB = 192;
    int userAudioRamCapMB = 256; // Cap for full-track RAM preload (max 512 MiB)
    qint64 fileSizeBytes = 0;    // >0 when known (enables full-track audio RAM preload check)
    int availableRamMBOverride = -1; // >=0 overrides /proc/meminfo for deterministic unit testing
};

struct CacheBudgetDecision {
    int demuxerMaxBytesMB = 1;
    int demuxerMaxBackBytesMB = 1;
    bool audioRamPreloadEnabled = false;
    int audioRamPreloadCapMB = 0;
    int readaheadSecs = 0;
    int availableRamMB = 0;
    QString reason;

    QJsonObject toJson() const {
        return QJsonObject{
            {QStringLiteral("demuxerMaxBytesMB"), demuxerMaxBytesMB},
            {QStringLiteral("demuxerMaxBackBytesMB"), demuxerMaxBackBytesMB},
            {QStringLiteral("audioRamPreloadEnabled"), audioRamPreloadEnabled},
            {QStringLiteral("audioRamPreloadCapMB"), audioRamPreloadCapMB},
            {QStringLiteral("readaheadSecs"), readaheadSecs},
            {QStringLiteral("availableRamMB"), availableRamMB},
            {QStringLiteral("reason"), reason},
        };
    }
};

// Profile-aware RAM-bounded media cache budget planner:
// - Reads `/proc/meminfo` `MemAvailable` so large 4K remuxes never OOM 8-16 GiB laptops.
// - Preserves P2-05 idle shrink (1 MiB forward / 1 MiB back on Idle).
// - Enables bounded full-track RAM preloading ONLY for Pure Audio tracks within budget.
class CacheBudgetPolicy {
public:
    static int queryAvailableRamMB();
    static int parseMemAvailableMB(const QByteArray &meminfoContent);
    static CacheBudgetDecision compute(const CacheBudgetRequest &req);
};

} // namespace luma
