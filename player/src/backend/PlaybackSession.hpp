#pragma once

#include <QString>
#include <QStringList>
#include <cstdint>
#include <optional>
#include <utility>

namespace luma {

// Owns the identity, pending render-context load, and lifecycle phase of one playback
// session. Both embedded and Direct HDR paths produce the same normalized Request and
// advance through the same phase transitions; generation() lets async callbacks reject
// results from a superseded load without duplicating per-path state fields.
class PlaybackSession {
public:
    enum class Phase { Idle, Resolving, Loading, Ready, Playing, Paused, DirectHdr, Ended, Error };

    struct Request {
        QString target;        // Private unredacted URL used for actual playback
        QString originalTarget; // Private upstream URL; reacquire proxy leases on transport changes
        QString safePath;      // Sanitized path safe to expose to UI/Hub/logs
        QString title;
        QStringList httpHeaders;
        int sourceId = 0;
        double resumeSec = 0.0;
        double clipStartSec = 0.0;
        double clipEndSec = 0.0;
        bool liveStream = false;
        bool audioOnly = false;
        bool explicitTitle = false;
        bool confinedProxy = false;

        bool isBoundedClip() const {
            return (clipStartSec > 0.0) || (clipEndSec > clipStartSec);
        }
    };

    struct PendingRequest {
        QString target;
        QString logicalPath;
        QString title;
        QStringList httpHeaders;
        double resumeSec = 0.0;
        double clipStartSec = 0.0;
        double clipEndSec = 0.0;
        int sourceId = 0;
        bool liveStream = false;
    };

    uint64_t generation() const { return m_generation; }

    const Request &request() const { return m_request; }
    Request &request() { return m_request; }

    Phase phase() const { return m_phase; }
    void setPhase(Phase phase) { m_phase = phase; }

    QString phaseName() const {
        switch (m_phase) {
        case Phase::Idle: return QStringLiteral("idle");
        case Phase::Resolving: return QStringLiteral("resolving");
        case Phase::Loading: return QStringLiteral("loading");
        case Phase::Ready: return QStringLiteral("ready");
        case Phase::Playing: return QStringLiteral("playing");
        case Phase::Paused: return QStringLiteral("paused");
        case Phase::DirectHdr: return QStringLiteral("direct-hdr");
        case Phase::Ended: return QStringLiteral("ended");
        case Phase::Error: return QStringLiteral("error");
        }
        return QStringLiteral("idle");
    }

    void reset() {
        ++m_generation;
        m_request = Request{};
        m_pending.reset();
        m_pendingDirectReturnPos = -1.0;
        m_resumedFromSec = 0.0;
        m_embeddedLoadedForCurrent = false;
        m_phase = Phase::Idle;
    }

    void beginLoad(Request request, bool embedded, double resumedFromSec) {
        ++m_generation;
        m_request = std::move(request);
        m_pending.reset();
        m_pendingDirectReturnPos = -1.0;
        m_embeddedLoadedForCurrent = embedded;
        m_resumedFromSec = resumedFromSec;
        m_phase = Phase::Loading;
    }

    void deferUntilRenderContextReady(const Request &request) {
        PendingRequest pending;
        pending.target = request.target;
        pending.logicalPath = request.safePath;
        pending.title = request.title;
        pending.httpHeaders = request.httpHeaders;
        pending.resumeSec = request.resumeSec;
        pending.clipStartSec = request.clipStartSec;
        pending.clipEndSec = request.clipEndSec;
        pending.sourceId = request.sourceId;
        pending.liveStream = request.liveStream;
        m_pending = std::move(pending);
    }

    bool hasPending() const { return m_pending.has_value(); }
    const PendingRequest *pending() const { return m_pending ? &*m_pending : nullptr; }
    std::optional<PendingRequest> takePending() {
        std::optional<PendingRequest> out = std::move(m_pending);
        m_pending.reset();
        return out;
    }
    void clearPending() { m_pending.reset(); }

    bool embeddedLoadedForCurrent() const { return m_embeddedLoadedForCurrent; }
    void setEmbeddedLoadedForCurrent(bool loaded) { m_embeddedLoadedForCurrent = loaded; }

    double pendingDirectReturnPos() const { return m_pendingDirectReturnPos; }
    void setPendingDirectReturnPos(double pos) { m_pendingDirectReturnPos = pos; }
    void clearPendingDirectReturnPos() { m_pendingDirectReturnPos = -1.0; }

    double resumedFromSec() const { return m_resumedFromSec; }
    void setResumedFromSec(double sec) { m_resumedFromSec = sec; }

private:
    uint64_t m_generation = 0;
    Request m_request;
    std::optional<PendingRequest> m_pending;
    Phase m_phase = Phase::Idle;
    bool m_embeddedLoadedForCurrent = false;
    double m_pendingDirectReturnPos = -1.0;
    double m_resumedFromSec = 0.0;
};

} // namespace luma
