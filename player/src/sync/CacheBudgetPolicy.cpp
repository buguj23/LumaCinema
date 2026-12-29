#include "sync/CacheBudgetPolicy.hpp"

#include <QFile>
#include <algorithm>
#include <cmath>

namespace luma {

int CacheBudgetPolicy::parseMemAvailableMB(const QByteArray &meminfoContent) {
    qint64 memAvailKb = -1;
    qint64 memFreeKb = -1;
    for (const QByteArray &line : meminfoContent.split('\n')) {
        if (line.startsWith("MemAvailable:")) {
            const QList<QByteArray> parts = line.mid(13).trimmed().split(' ');
            if (!parts.isEmpty()) {
                bool ok = false;
                const qint64 v = parts.first().toLongLong(&ok);
                if (ok && v > 0) memAvailKb = v;
            }
            break;
        }
        if (line.startsWith("MemFree:")) {
            const QList<QByteArray> parts = line.mid(8).trimmed().split(' ');
            if (!parts.isEmpty()) {
                bool ok = false;
                const qint64 v = parts.first().toLongLong(&ok);
                if (ok && v > 0) memFreeKb = v;
            }
        }
    }
    const qint64 kb = (memAvailKb > 0) ? memAvailKb : memFreeKb;
    if (kb <= 0) {
        return 4096; // Conservative fallback if /proc/meminfo is unavailable
    }
    return static_cast<int>(std::clamp<qint64>(kb / 1024, 256, 1024 * 1024));
}

int CacheBudgetPolicy::queryAvailableRamMB() {
    QFile f(QStringLiteral("/proc/meminfo"));
    if (!f.open(QIODevice::ReadOnly)) {
        return 4096;
    }
    return parseMemAvailableMB(f.read(4096));
}

CacheBudgetDecision CacheBudgetPolicy::compute(const CacheBudgetRequest &req) {
    CacheBudgetDecision out;
    out.availableRamMB = (req.availableRamMBOverride >= 0)
                             ? std::max(256, req.availableRamMBOverride)
                             : queryAvailableRamMB();

    // Hard safety ceilings proportional to available RAM so media buffers never push system into swap
    const int tenPctRamMB = std::max(32, out.availableRamMB / 10);
    const int fifteenPctRamMB = std::max(48, (out.availableRamMB * 15) / 100);

    switch (req.profile) {
    case MediaCacheProfile::Idle:
        out.demuxerMaxBytesMB = 1;
        out.demuxerMaxBackBytesMB = 1;
        out.audioRamPreloadEnabled = false;
        out.audioRamPreloadCapMB = 0;
        out.readaheadSecs = 0;
        out.reason = QStringLiteral("Idle state: shrunk demuxer ceilings to 1 MiB (P2-05)");
        return out;

    case MediaCacheProfile::PureAudioLocal:
    case MediaCacheProfile::PureAudioRemote: {
        const int capMB = std::clamp(req.userAudioRamCapMB, 32, std::min(512, tenPctRamMB));
        out.audioRamPreloadCapMB = capMB;
        const qint64 capBytes = static_cast<qint64>(capMB) * 1024 * 1024;
        const bool fitsInRam = (req.fileSizeBytes > 0 && req.fileSizeBytes <= capBytes);
        if (fitsInRam) {
            const int needMB = std::clamp(static_cast<int>((req.fileSizeBytes + (1024 * 1024 - 1)) / (1024 * 1024)) + 4,
                                          16, capMB);
            out.audioRamPreloadEnabled = true;
            out.demuxerMaxBytesMB = needMB;
            out.demuxerMaxBackBytesMB = std::min(needMB, 64);
            out.readaheadSecs = 600;
            out.reason = QStringLiteral("Pure-audio track (%1 MiB) fits within RAM preload cap (%2 MiB)")
                             .arg(needMB)
                             .arg(capMB);
        } else {
            const bool remote = (req.profile == MediaCacheProfile::PureAudioRemote);
            out.audioRamPreloadEnabled = false;
            out.demuxerMaxBytesMB = std::min(remote ? 128 : 64, tenPctRamMB);
            out.demuxerMaxBackBytesMB = 16;
            out.readaheadSecs = remote ? 60 : 30;
            out.reason = QStringLiteral("Pure-audio streaming read-ahead (file exceeds RAM preload cap or size unknown)");
        }
        return out;
    }

    case MediaCacheProfile::LocalVideo: {
        const int maxLocal = std::min(512, tenPctRamMB);
        out.demuxerMaxBytesMB = std::clamp(req.userLocalVideoMB, 16, std::max(16, maxLocal));
        out.demuxerMaxBackBytesMB = std::clamp(out.demuxerMaxBytesMB / 4, 16, 32);
        out.readaheadSecs = 20;
        out.reason = QStringLiteral("Local video bounded by 10%% available RAM (%1 MiB avail)").arg(out.availableRamMB);
        return out;
    }

    case MediaCacheProfile::RemoteVideo: {
        const int maxRemote = std::min(1024, fifteenPctRamMB);
        out.demuxerMaxBytesMB = std::clamp(req.userRemoteVideoMB, 32, std::max(32, maxRemote));
        out.demuxerMaxBackBytesMB = std::clamp(out.demuxerMaxBytesMB / 4, 16, 64);
        out.readaheadSecs = 45;
        out.reason = QStringLiteral("Remote video bounded by 15%% available RAM (%1 MiB avail)").arg(out.availableRamMB);
        return out;
    }

    case MediaCacheProfile::LiveStream:
        out.demuxerMaxBytesMB = std::clamp(64, 32, std::min(128, tenPctRamMB));
        out.demuxerMaxBackBytesMB = 16;
        out.readaheadSecs = 10;
        out.reason = QStringLiteral("Live stream low-latency bounded buffer");
        return out;
    }

    return out;
}

} // namespace luma
