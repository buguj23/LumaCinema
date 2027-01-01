#include "core/PipelineDiagnostics.hpp"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <cstdio>

namespace luma {

QJsonObject VideoPipelineTelemetry::toJson() const {
    return QJsonObject{
        {QStringLiteral("engine"), engine},
        {QStringLiteral("surfaceHost"), surfaceHost},
        {QStringLiteral("requestedTier"), requestedTier},
        {QStringLiteral("activeTier"), activeTier},
        {QStringLiteral("hwdecSelected"), hwdecSelected},
        {QStringLiteral("hwdecActive"), DecodePolicyEngine::normalizeActiveName(hwdecActive)},
        {QStringLiteral("fallbackReason"), fallbackReason},
        {QStringLiteral("fallbackEvents"), fallbackEvents},
        {QStringLiteral("fboCopiesPerFrame"), fboCopiesPerFrame},
        {QStringLiteral("interopSyncMode"), interopSyncMode},
        {QStringLiteral("codec"), codec},
        {QStringLiteral("pixFmt"), pixFmt},
        {QStringLiteral("hdrFormat"), hdrFormat},
        {QStringLiteral("decodedFrames"), static_cast<qint64>(decodedFrames)},
        {QStringLiteral("renderedFrames"), static_cast<qint64>(renderedFrames)},
        {QStringLiteral("reusedRenderFrames"), static_cast<qint64>(reusedRenderFrames)},
        {QStringLiteral("renderFailures"), static_cast<qint64>(renderFailures)},
        {QStringLiteral("lastRenderError"), lastRenderError},
        {QStringLiteral("surfacePixelFormat"), surfacePixelFormat},
        {QStringLiteral("interopFallbackReason"), interopFallbackReason},
        {QStringLiteral("droppedFrames"), static_cast<qint64>(droppedFrames)},
        {QStringLiteral("presentationRefreshNs"), static_cast<qint64>(presentationRefreshNs)},
        {QStringLiteral("zeroCopyScanout"), zeroCopyScanout},
        {QStringLiteral("presentationFeedbackActive"), presentationFeedbackActive},
        {QStringLiteral("surfaceReady"), surfaceReady},
        {QStringLiteral("sharedGpuFrames"), sharedGpuFrames},
        {QStringLiteral("bitDepth"), bitDepth},
        {QStringLiteral("shaderExtensionId"), shaderExtensionId},
        {QStringLiteral("sessionPhase"), sessionPhase},
        {QStringLiteral("streamProxyActive"), streamProxyActive},
        {QStringLiteral("shaderExtensionState"), shaderExtensionId.isEmpty()
            ? QStringLiteral("none") : QStringLiteral("selected")},
        {QStringLiteral("outputTransfer"), outputTransfer},
        {QStringLiteral("p50FrameMs"), p50FrameMs},
        {QStringLiteral("p99FrameMs"), p99FrameMs},
        {QStringLiteral("maxFrameMs"), maxFrameMs},
        {QStringLiteral("frameTimingSampleCount"), static_cast<qint64>(frameTimingSampleCount)},
        {QStringLiteral("longFrameIntervalCount"), static_cast<qint64>(longFrameIntervalCount)},
        {QStringLiteral("outOfOrderFeedbackCount"), static_cast<qint64>(outOfOrderFeedbackCount)},
        {QStringLiteral("frameTimingSource"), frameTimingSource},
        {QStringLiteral("nativeEngine"), nativeEngine},
    };
}

QJsonObject SubsurfaceTelemetry::toJson() const {
    QJsonArray globalsArr;
    for (const QString &g : forwardedGlobals) {
        globalsArr.append(g);
    }
    return QJsonObject{
        {QStringLiteral("available"), available},
        {QStringLiteral("attached"), attached},
        {QStringLiteral("placedBelowParent"), placedBelowParent},
        {QStringLiteral("emptyInputRegion"), emptyInputRegion},
        {QStringLiteral("colorManagementAdvertised"), colorManagementAdvertised},
        {QStringLiteral("colorManagementForwarded"), colorManagementForwarded},
        {QStringLiteral("rapidPausedResizeTested"), rapidPausedResizeTested},
        {QStringLiteral("rapidPausedResizeCompleted"), rapidPausedResizeCompleted},
        {QStringLiteral("rapidPausedResizeSteps"), rapidPausedResizeSteps},
        {QStringLiteral("completedSyncResizeCount"), completedSyncResizeCount},
        {QStringLiteral("finalLogicalWidth"), finalLogicalWidth},
        {QStringLiteral("finalLogicalHeight"), finalLogicalHeight},
        {QStringLiteral("fallbackMode"), fallbackMode},
        {QStringLiteral("fallbackReason"), fallbackReason},
        {QStringLiteral("forwardedGlobals"), globalsArr},
    };
}

QJsonObject ProcessTelemetry::toJson() const {
    return QJsonObject{
        {QStringLiteral("rssMB"), rssMB},
        {QStringLiteral("threads"), threads},
        {QStringLiteral("fdCount"), fdCount},
        {QStringLiteral("startupMs"), static_cast<qint64>(startupMs)},
        {QStringLiteral("firstFrameMs"), static_cast<qint64>(firstFrameMs)},
        {QStringLiteral("qmlErrorCount"), qmlErrorCount},
    };
}

QJsonObject PipelineInvariants::toJson() const {
    return QJsonObject{
        {QStringLiteral("noDoubleInhibit"), noDoubleInhibit},
        {QStringLiteral("noDoubleIcc"), noDoubleIcc},
        {QStringLiteral("bitPerfectNoResample"), bitPerfectNoResample},
        {QStringLiteral("passthroughNoDisplayResample"), passthroughNoDisplayResample},
        {QStringLiteral("zeroGlFinishStall"), zeroGlFinishStall},
        {QStringLiteral("zeroCrash"), zeroCrash},
    };
}

ProcessTelemetry PipelineDiagnostics::readCurrentProcessTelemetry(int64_t startupMs,
                                                                  int64_t firstFrameMs,
                                                                  int qmlErrorCount) {
    ProcessTelemetry st;
    st.startupMs = startupMs;
    st.firstFrameMs = firstFrameMs;
    st.qmlErrorCount = qmlErrorCount;

    QFile fStatus(QStringLiteral("/proc/self/status"));
    if (fStatus.open(QIODevice::ReadOnly)) {
        for (const QByteArray &line : fStatus.readAll().split('\n')) {
            if (line.startsWith("VmRSS:")) {
                const QByteArray rest = line.mid(6).trimmed();
                const int sp = rest.indexOf(' ');
                const qint64 kb = (sp > 0 ? rest.left(sp) : rest).toLongLong();
                st.rssMB = static_cast<double>(kb) / 1024.0;
            } else if (line.startsWith("Threads:")) {
                st.threads = line.mid(8).trimmed().toInt();
            }
        }
    }
    QDir fdDir(QStringLiteral("/proc/self/fd"));
    if (fdDir.exists()) {
        st.fdCount = static_cast<int>(fdDir.entryList(QDir::NoDotAndDotDot | QDir::AllEntries).size());
    }
    return st;
}

QJsonObject PipelineDiagnostics::defaultAudioSection() {
    return QJsonObject{
        {QStringLiteral("backend"), QStringLiteral("pipewire")},
        {QStringLiteral("activeSink"), QStringLiteral("auto")},
        {QStringLiteral("detectedSinks"), QJsonArray{}},
        {QStringLiteral("sessionMode"), QStringLiteral("standard-pcm")},
        {QStringLiteral("bitPerfectActive"), false},
        {QStringLiteral("sampleRateSrcHz"), 0},
        {QStringLiteral("sampleRateOutHz"), 0},
        {QStringLiteral("bitDepth"), 0},
        {QStringLiteral("passthroughCodecs"), QJsonArray{}},
        {QStringLiteral("hbr2chRiskDetected"), false},
        {QStringLiteral("reserveDeviceState"), QStringLiteral("inactive")},
        {QStringLiteral("dspBypassed"), false},
        {QStringLiteral("dspStagesActive"), QJsonArray{}},
        {QStringLiteral("dspLatencyMs"), 0.0},
        {QStringLiteral("camillaDspAvailable"), false},
        {QStringLiteral("camillaDspActive"), false},
        {QStringLiteral("camillaDspLatencyMs"), 0.0},
        {QStringLiteral("camillaDspConfigPath"), QString()},
        {QStringLiteral("camillaDspVersion"), QString()},
        {QStringLiteral("camillaDspError"), QString()},
        {QStringLiteral("momentaryLufs"), -70.0},
        {QStringLiteral("peakDbfs"), -70.0},
    };
}

QJsonObject PipelineDiagnostics::defaultSyncSection() {
    return QJsonObject{
        {QStringLiteral("clockMaster"), QStringLiteral("audio")},
        {QStringLiteral("mpvVideoSync"), QStringLiteral("audio")},
        {QStringLiteral("effectiveAudioDelayMs"), 0.0},
        {QStringLiteral("gaplessActive"), true},
        {QStringLiteral("cacheBudgetMB"), 64},
        {QStringLiteral("reason"), QStringLiteral("default_audio_master")},
    };
}

QJsonObject PipelineDiagnostics::defaultDesktopSection(const PortalCapabilities &portals) {
    return QJsonObject{
        {QStringLiteral("mprisBusName"), QString()},
        {QStringLiteral("mprisRegistered"), false},
        {QStringLiteral("idleInhibitBackend"), QStringLiteral("none")},
        {QStringLiteral("idleInhibitActive"), false},
        {QStringLiteral("portals"), portals.toJson()},
        {QStringLiteral("landlockAbi"), 0},
    };
}

PipelineInvariants PipelineDiagnostics::evaluateInvariants(const PipelineDiagnosticReport &report) {
    PipelineInvariants inv = report.invariants;

    // 1. No double ICC profiling
    inv.noDoubleIcc = report.displayColor.noDoubleIccInvariant;

    // 2. Zero glFinish() stall in video surface host
    inv.zeroGlFinishStall = report.video.zeroGlFinishStall;

    // 3. Bit-perfect PCM must not resample (when both source & out rates known)
    const QJsonObject audio = report.audioSection.isEmpty() ? defaultAudioSection() : report.audioSection;
    const bool bitPerfect = audio.value(QStringLiteral("bitPerfectActive")).toBool(false);
    const int srcHz = audio.value(QStringLiteral("sampleRateSrcHz")).toInt(0);
    const int outHz = audio.value(QStringLiteral("sampleRateOutHz")).toInt(0);
    if (bitPerfect && srcHz > 0 && outHz > 0 && srcHz != outHz) {
        inv.bitPerfectNoResample = false;
    }

    // 4. Bitstream passthrough / bit-perfect MUST NOT use display-resample video sync
    const QJsonObject sync = report.syncSection.isEmpty() ? defaultSyncSection() : report.syncSection;
    const QString sessionMode = audio.value(QStringLiteral("sessionMode")).toString();
    const QString mpvVideoSync = sync.value(QStringLiteral("mpvVideoSync")).toString();
    const bool isExclusiveOrPassthrough = bitPerfect
                                          || sessionMode == QLatin1String("bit-perfect-pcm")
                                          || sessionMode == QLatin1String("bitstream-passthrough")
                                          || sessionMode == QLatin1String("bitstream_passthrough")
                                          || sessionMode == QLatin1String("dsd-dop")
                                          || sessionMode == QLatin1String("dsd_dop")
                                          || sessionMode == QLatin1String("dsd-native")
                                          || sessionMode == QLatin1String("dsd_native");
    if (isExclusiveOrPassthrough && mpvVideoSync.startsWith(QLatin1String("display-resample"))) {
        inv.passthroughNoDisplayResample = false;
    }

    // 5. No double idle-inhibit: if desktopSection provides activeInhibitorCount, assert <= 1
    if (report.desktopSection.contains(QStringLiteral("activeInhibitorCount"))) {
        inv.noDoubleInhibit = (report.desktopSection.value(QStringLiteral("activeInhibitorCount")).toInt(0) <= 1);
    }

    // 6. Zero QML runtime errors
    inv.zeroCrash = inv.zeroCrash && (report.process.qmlErrorCount == 0);
    return inv;
}

QJsonObject PipelineDiagnostics::capabilityLevels(const PipelineDiagnosticReport &report) {
    auto level = [](bool available, bool selected, bool active, const QString &reason) {
        const QString state = active ? QStringLiteral("active") : selected ? QStringLiteral("selected")
            : available ? QStringLiteral("available") : QStringLiteral("unavailable");
        return QJsonObject{{QStringLiteral("available"), available},
            {QStringLiteral("selected"), selected}, {QStringLiteral("active"), active},
            {QStringLiteral("state"), state}, {QStringLiteral("reason"), reason}};
    };
    const auto &gpu = report.system.gpu;
    const auto &wayland = report.system.wayland;
    const auto &video = report.video;
    const bool external = video.surfaceHost == QLatin1String("external_window");
    const bool native = video.nativeEngine.value(QStringLiteral("selected")).toBool();
    const bool hardware = DecodePolicyEngine::isHardwareBackend(video.hwdecActive);
    const bool decodeAvailable = hardware || gpu.vulkanVideo.supports(video.codec, video.bitDepth) || gpu.vaapiAvailable
        || gpu.nvdecAvailable;
    const bool dmaSelected = !external && !native && gpu.rhiBackend == QLatin1String("vulkan") && gpu.dmabufZeroCopy;
    const bool dmaActive = dmaSelected && video.surfaceReady && video.sharedGpuFrames && video.lastRenderError.isEmpty()
        && video.interopFallbackReason.isEmpty()
        && video.interopSyncMode != QLatin1String("none");
    const bool hdrAvailable = wayland.hasColorManagement && wayland.primaryColorOutput.valid
        && wayland.primaryColorOutput.hdrCapable;
    const bool hdrSelected = external && report.displayColor.hdrPassThroughActive;
    const bool hdrActive = hdrSelected && video.decodedFrames > 0
        && (video.outputTransfer == QLatin1String("pq") || video.outputTransfer == QLatin1String("hlg"));
    auto nativeLevel = level(video.nativeEngine.value(QStringLiteral("available")).toBool(), native,
        video.nativeEngine.value(QStringLiteral("active")).toBool(), video.nativeEngine.value(QStringLiteral("reason")).toString(
            QStringLiteral("Native engine has not been probed on an actual Qt surface")));
    for (const auto *key : {"compiled", "requested", "probed"})
        nativeLevel.insert(QString::fromLatin1(key), video.nativeEngine.value(QString::fromLatin1(key)).toBool());
    return QJsonObject{
        {QStringLiteral("hardwareDecode"), level(decodeAvailable, !video.hwdecSelected.isEmpty() && video.hwdecSelected != QLatin1String("no"),
            hardware, video.fallbackReason)},
        {QStringLiteral("dmabufInterop"), level(gpu.dmabufZeroCopy, dmaSelected, dmaActive,
            dmaActive ? QStringLiteral("Shared GPU image with measured interop synchronization; not scanout evidence")
                      : (!video.interopFallbackReason.isEmpty() ? video.interopFallbackReason
                          : QStringLiteral("DMA-BUF capability alone does not prove active frame sharing")))},
        {QStringLiteral("directScanout"), level(wayland.hasLinuxDmabuf, false, video.zeroCopyScanout,
            QStringLiteral("Only compositor ZERO_COPY feedback is activation evidence"))},
        {QStringLiteral("hdrOutput"), level(hdrAvailable, hdrSelected, hdrActive,
            QStringLiteral("Requires output-transfer telemetry; physical HDR accuracy remains a HIL gate"))},
        {QStringLiteral("presentationFeedback"), level(wayland.hasPresentationTime, wayland.hasPresentationTime,
            video.presentationFeedbackActive, QStringLiteral("Compositor presentation feedback, distinct from hardware-clock flags"))},
        {QStringLiteral("waylandExplicitSync"), level(wayland.hasLinuxDrmSyncobj, false, false,
            QStringLiteral("Qt/WSI owns the surface; protocol advertisement is not activation evidence"))},
        {QStringLiteral("idleInhibit"), level(wayland.hasIdleInhibit || report.system.env.portals.inhibitVersion > 0
            || report.desktopSection.value(QStringLiteral("idleInhibitActive")).toBool(),
            report.desktopSection.value(QStringLiteral("idleInhibitActive")).toBool(),
            report.desktopSection.value(QStringLiteral("idleInhibitActive")).toBool(),
            report.desktopSection.value(QStringLiteral("idleInhibitBackend")).toString())},
        {QStringLiteral("nativePlaceboEngine"), nativeLevel}};
}

QJsonObject PipelineDiagnostics::serialize(const PipelineDiagnosticReport &report) {
    const QJsonObject audio = report.audioSection.isEmpty() ? defaultAudioSection() : report.audioSection;
    const QJsonObject sync = report.syncSection.isEmpty() ? defaultSyncSection() : report.syncSection;
    const QJsonObject desktop = report.desktopSection.isEmpty()
                                    ? defaultDesktopSection(report.system.env.portals)
                                    : report.desktopSection;
    const PipelineInvariants evaluated = evaluateInvariants(report);

    return QJsonObject{
        {QStringLiteral("schemaVersion"), PipelineDiagnosticReport::kSchemaVersion},
        {QStringLiteral("env"), report.system.env.toJson()},
        {QStringLiteral("wayland"), report.system.wayland.toJson()},
        {QStringLiteral("gpu"), report.system.gpu.toJson()},
        {QStringLiteral("displayColor"), report.displayColor.toJson()},
        {QStringLiteral("video"), report.video.toJson()},
        {QStringLiteral("subsurface"), report.subsurface.toJson()},
        {QStringLiteral("audio"), audio},
        {QStringLiteral("sync"), sync},
        {QStringLiteral("desktop"), desktop},
        {QStringLiteral("process"), report.process.toJson()},
        {QStringLiteral("capabilities"), capabilityLevels(report)},
        {QStringLiteral("invariants"), evaluated.toJson()},
    };
}

QByteArray PipelineDiagnostics::serializePrettyJson(const PipelineDiagnosticReport &report) {
    return QJsonDocument(serialize(report)).toJson(QJsonDocument::Indented);
}

bool PipelineDiagnostics::writeJsonToFileOrStdout(const PipelineDiagnosticReport &report,
                                                  const QString &outputPath,
                                                  QString *errorOut) {
    const QByteArray payload = serializePrettyJson(report);
    if (outputPath.isEmpty() || outputPath == QLatin1String("-")) {
        const size_t n = std::fwrite(payload.constData(), 1, static_cast<size_t>(payload.size()), stdout);
        std::fflush(stdout);
        if (n != static_cast<size_t>(payload.size())) {
            if (errorOut) *errorOut = QStringLiteral("Short write to stdout");
            return false;
        }
        return true;
    }

    QFile f(outputPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (errorOut) *errorOut = f.errorString();
        return false;
    }
    if (f.write(payload) != payload.size()) {
        if (errorOut) *errorOut = QStringLiteral("Short write to %1").arg(outputPath);
        return false;
    }
    return true;
}

} // namespace luma
