#pragma once

#include "platform/CapabilityProbe.hpp"
#include "video/IVideoEngine.hpp"

#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>
#include <cstdint>

namespace luma {

enum class DecodeTier {
    Tier0ZeroCopySameApi = 0,
    Tier1ZeroCopyAlt = 1,
    Tier2HwCopyBack = 2,
    Tier3Software = 3,
};

enum class RenderApiTarget {
    VulkanNative,   // libplacebo / gpu-next native Vulkan pipeline
    OpenGlInterop,  // libmpv OpenGL context -> VulkanRingInterop DMA-BUF
    OpenGlFallback, // Qt OpenGL QRhi fallback (NVDEC stripe-corruption guarded!)
    Software,       // llvmpipe / lavapipe / headless software rendering
};

struct DecodeFallbackEvent {
    int fromTier = 0;
    int toTier = 0;
    QString fromBackend;
    QString toBackend;
    QString codec;
    int bitDepth = 8;
    QString chromaSubsampling = QStringLiteral("4:2:0");
    QString resolutionTier = QStringLiteral("unknown");
    QString failureScope; // "<driverId>|<codec>|<bitDepth>|<chroma>|<resolutionTier>"
    QString reason;
    int64_t timestampMs = 0;

    QJsonObject toJson() const;
};

struct DecodePlan {
    DecodeTier requestedTier = DecodeTier::Tier0ZeroCopySameApi;
    DecodeTier activeTier = DecodeTier::Tier0ZeroCopySameApi;
    QString mpvHwdecOption = QStringLiteral("no");
    QString primaryBackend = QStringLiteral("software");
    QStringList candidateChain;
    QString reason;
    QString fallbackReason;  // Explicit human- & machine-readable rejection/demotion reason
    QString rejectionCode;   // Machine-readable code: "", "unsupported_chroma", "exceeds_max_extent", etc.
    QString failureScope;    // Tightly-scoped watchdog key: "<driverId>|<codec>|<bitDepth>|<chroma>|<resolutionTier>"
    bool quirkApplied = false;
    QString quirkId;
};

struct DecodePolicyRequest {
    bool hwdecEnabled = true;
    bool filterNeedsCpuFrames = false; // e.g., VapourSynth MVTools / RIFE / NVOF
    RenderApiTarget renderApi = RenderApiTarget::OpenGlInterop;
    VideoStreamSpec stream;
};

// Pure deterministic 2D capability-driven HW decode planner with data-driven driver quirks
// (ZERO distro/DE hardcoding!) and a tightly-scoped runtime auto-demotion watchdog.
class DecodePolicyEngine {
public:
    DecodePolicyEngine() = default;

    // Pure stateless planners enforcing exact codec, bit-depth, chroma, and coded-extent admission
    // across Vulkan Video, VA-API, NVDEC, and V4L2.
    static DecodePlan decide(const GpuCapabilities &gpu,
                             const DecodePolicyRequest &req,
                             const QSet<QString> &failedBackends = {});

    static DecodePlan plan(const GpuCapabilities &gpu,
                           const DecodePolicyRequest &req,
                           const QSet<QString> &failedBackends = {});

    // Structured watchdog scope & stream classification helpers
    static QString classifyResolutionTier(int width, int height);
    static uint32_t resolveStreamChroma(const VideoStreamSpec &stream, QString *canonicalLabelOut = nullptr);
    static QString streamFailureScope(const QString &driverId, const VideoStreamSpec &stream);

    // Stateful watchdog entry points: tracks failures tightly scoped to
    // (driverId, codec, bitDepth, chromaSubsampling, resolutionTier, backend)
    // and automatically demotes Tier 0 -> Tier 1 -> Tier 2 -> Tier 3 without
    // poisoning healthy profiles on subsequent files.
    DecodePlan selectForStream(const GpuCapabilities &gpu, const DecodePolicyRequest &req);
    DecodePlan demoteOnFailure(const GpuCapabilities &gpu,
                               const DecodePolicyRequest &req,
                               const QString &failedBackend,
                               const QString &failureReason);
    void resetSessionFailures();
    void clearFailuresForScope(const QString &scope);

    const DecodePlan &lastPlan() const { return m_lastPlan; }
    const QVector<DecodeFallbackEvent> &fallbackEvents() const { return m_fallbackEvents; }
    QVector<DecodeFallbackEvent> demotionHistoryForScope(const QString &scope) const;
    QStringList failedBackendsForStream(const GpuCapabilities &gpu, const VideoStreamSpec &stream) const;
    QJsonArray fallbackEventsJson() const;
    QJsonObject watchdogStateJson() const;

    // Canonical hwdec-current normalizer & display label (P2-08 contract)
    static QString normalizeActiveName(const QString &raw);
    static bool isHardwareBackend(const QString &rawOrNormalized);
    static QString displayLabel(const QString &rawOrNormalized);

private:
    static QString failureKey(const QString &scope, const QString &backend);
    static QString legacyFailureKey(const QString &driverId,
                                    const QString &codec,
                                    int bitDepth,
                                    const QString &backend);

    DecodePlan m_lastPlan;
    QSet<QString> m_failedSessionKeys;
    QVector<DecodeFallbackEvent> m_fallbackEvents;
};

using DecodeFallbackWatchdog = DecodePolicyEngine;

} // namespace luma
