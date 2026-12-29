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
// (ZERO distro/DE hardcoding!) and a stateful runtime auto-demotion watchdog.
class DecodePolicyEngine {
public:
    DecodePolicyEngine() = default;

    // Pure stateless planner (easy to unit-test across all GPU/codec/driver matrices!)
    static DecodePlan plan(const GpuCapabilities &gpu,
                           const DecodePolicyRequest &req,
                           const QSet<QString> &failedBackends = {});

    // Stateful watchdog entry points: tracks failures per (driver, codec, bitDepth, backend)
    // and automatically demotes Tier 0 -> Tier 1 -> Tier 2 -> Tier 3 with structured ledger.
    DecodePlan selectForStream(const GpuCapabilities &gpu, const DecodePolicyRequest &req);
    DecodePlan demoteOnFailure(const GpuCapabilities &gpu,
                               const DecodePolicyRequest &req,
                               const QString &failedBackend,
                               const QString &failureReason);
    void resetSessionFailures();

    const DecodePlan &lastPlan() const { return m_lastPlan; }
    const QVector<DecodeFallbackEvent> &fallbackEvents() const { return m_fallbackEvents; }
    QJsonArray fallbackEventsJson() const;

    // Canonical hwdec-current normalizer & display label (P2-08 contract)
    static QString normalizeActiveName(const QString &raw);
    static bool isHardwareBackend(const QString &rawOrNormalized);
    static QString displayLabel(const QString &rawOrNormalized);

private:
    static QString failureKey(const QString &driverId,
                              const QString &codec,
                              int bitDepth,
                              const QString &backend);

    DecodePlan m_lastPlan;
    QSet<QString> m_failedSessionKeys;
    QVector<DecodeFallbackEvent> m_fallbackEvents;
};

} // namespace luma
