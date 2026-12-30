#pragma once

#include "display/IVideoSurfaceHost.hpp"
#include "platform/CapabilityProbe.hpp"
#include "video/ColorPipelineController.hpp"
#include "video/DecodePolicyEngine.hpp"
#include "video/FramePacer.hpp"
#include "video/IVideoEngine.hpp"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <cstdint>

namespace luma {

struct VideoPipelineTelemetry {
    QString engine = QStringLiteral("libmpv_gl_interop");
    QString surfaceHost = QStringLiteral("unified_scenegraph");
    int requestedTier = 0;
    int activeTier = 3;
    QString hwdecSelected = QStringLiteral("no");
    QString hwdecActive = QStringLiteral("software");
    QString fallbackReason;
    QJsonArray fallbackEvents;
    int fboCopiesPerFrame = 0;
    QString interopSyncMode = QStringLiteral("none");
    QString codec;
    QString pixFmt;
    int bitDepth = 8;
    QString shaderExtensionId;
    QString sessionPhase = QStringLiteral("idle");
    bool streamProxyActive = false;
    QString hdrFormat;
    uint64_t decodedFrames = 0;
    uint64_t renderedFrames = 0;
    uint64_t reusedRenderFrames = 0;
    uint64_t renderFailures = 0;
    QString lastRenderError;
    QString surfacePixelFormat;
    QString interopFallbackReason;
    uint64_t droppedFrames = 0;
    uint64_t presentationRefreshNs = 16666667ULL;
    bool zeroCopyScanout = false;
    bool presentationFeedbackActive = false;
    bool surfaceReady = false;
    bool sharedGpuFrames = false;
    QString outputTransfer;
    double p50FrameMs = 0.0;
    double p99FrameMs = 0.0;
    double maxFrameMs = 0.0;
    uint64_t frameTimingSampleCount = 0;
    uint64_t longFrameIntervalCount = 0;
    uint64_t outOfOrderFeedbackCount = 0;
    QString frameTimingSource = QStringLiteral("none");
    QJsonObject nativeEngine;
    bool zeroGlFinishStall = true;

    QJsonObject toJson() const;
};

struct ProcessTelemetry {
    double rssMB = 0.0;
    int threads = 0;
    int fdCount = 0;
    int64_t startupMs = 0;
    int64_t firstFrameMs = -1;
    int qmlErrorCount = 0;

    QJsonObject toJson() const;
};

struct PipelineInvariants {
    bool noDoubleInhibit = true;
    bool noDoubleIcc = true;
    bool bitPerfectNoResample = true;
    bool passthroughNoDisplayResample = true;
    bool zeroGlFinishStall = true;
    bool zeroCrash = true;

    bool allPassed() const {
        return noDoubleInhibit && noDoubleIcc && bitPerfectNoResample
               && passthroughNoDisplayResample && zeroGlFinishStall && zeroCrash;
    }

    QJsonObject toJson() const;
};

// Complete ADR-001 schemaVersion=1 diagnostic report shared identically by:
//  1. `luma-cinema --self-test --dump-pipeline-json <path|->`
//  2. `VerificationServer` JSON-RPC inspection
//  3. `StatsOverlay.qml` live telemetry HUD
struct PipelineDiagnosticReport {
    static constexpr int kSchemaVersion = 1;

    SystemCapabilities system;
    ColorPipelineDecision displayColor;
    VideoPipelineTelemetry video;

    // Decoupled JSON section builders populated by audio/sync/desktop modules (zero circular includes!)
    QJsonObject audioSection;
    QJsonObject syncSection;
    QJsonObject desktopSection;

    ProcessTelemetry process;
    PipelineInvariants invariants;
};

class PipelineDiagnostics {
public:
    static ProcessTelemetry readCurrentProcessTelemetry(int64_t startupMs = 0,
                                                        int64_t firstFrameMs = -1,
                                                        int qmlErrorCount = 0);

    static QJsonObject defaultAudioSection();
    static QJsonObject defaultSyncSection();
    static QJsonObject defaultDesktopSection(const PortalCapabilities &portals);
    static QJsonObject capabilityLevels(const PipelineDiagnosticReport &report);

    static PipelineInvariants evaluateInvariants(const PipelineDiagnosticReport &report);

    static QJsonObject serialize(const PipelineDiagnosticReport &report);
    static QByteArray serializePrettyJson(const PipelineDiagnosticReport &report);
    static bool writeJsonToFileOrStdout(const PipelineDiagnosticReport &report,
                                        const QString &outputPath,
                                        QString *errorOut = nullptr);
};

} // namespace luma
