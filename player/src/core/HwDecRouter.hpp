#pragma once

#include "video/DecodePolicyEngine.hpp"

#include <QSet>
#include <QString>

namespace luma {

enum class RenderBackendMode {
    EmbeddedQtGL,
    CinemaDirectWaylandVk
};

struct HwDecDecision {
    QString hwdecOption;
    QString reason;
};

// Backward-compatible facade over DecodePolicyEngine (2D capability-driven Tier 0-3 planner
// + data-driven RuntimeQuirkTable + runtime auto-demotion watchdog).
class HwDecRouter {
public:
    // Legacy pure entry points preserved 100% for existing callers & unit tests.
    static HwDecDecision decide(RenderBackendMode mode,
                                const QString &videoCodec,
                                bool isNvidiaPrimary,
                                bool supportsVulkanVideo);

    static HwDecDecision computeEffectiveHwdec(bool enabled,
                                               bool interpolationActive,
                                               RenderBackendMode mode,
                                               const QString &videoCodec,
                                               bool isNvidiaPrimary,
                                               bool supportsVulkanVideo,
                                               bool glRhiFallback);

    // Full capability-driven routing delegating directly to DecodePolicyEngine.
    static DecodePlan routeForCapabilities(const GpuCapabilities &gpu,
                                           const DecodePolicyRequest &req,
                                           const QSet<QString> &failedBackends = {});

    // Canonical normalizers delegating directly to DecodePolicyEngine (P2-08).
    static QString normalizeActiveName(const QString &raw);
    static bool isHardwareBackend(const QString &normalized);
    static QString displayLabel(const QString &rawOrNormalized);
};

} // namespace luma
