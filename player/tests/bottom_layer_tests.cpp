#include "audio/AudioCapabilityProbe.hpp"
#include "audio/AudioOutputArbiter.hpp"
#include "audio/AudioTypes.hpp"
#include "audio/dsp/AudioDspPipeline.hpp"
#include "audio/dsp/CamillaDspManager.hpp"
#include "audio/dsp/DspConfig.hpp"
#include "backend/MpvPlayerController.hpp"
#include "backend/MpvIpcProtocol.hpp"
#include "core/DisplayColorProbe.hpp"
#include "core/HwDecRouter.hpp"
#include "core/PipelineDiagnostics.hpp"
#include "core/WaylandNativeBridge.hpp"
#include "display/HeadlessDisplayAdapter.hpp"
#include "display/WaylandDisplayAdapter.hpp"
#include "display/WaylandSubsurfaceMpvHost.hpp"
#include "gpu/VulkanTelemetry.hpp"
#include "gpu/GpuDeviceIdentity.hpp"
#include "platform/CapabilityProbe.hpp"
#include "platform/IdleInhibitCoordinator.hpp"
#include "platform/PortalAdapter.hpp"
#include "sync/AvSyncArbiter.hpp"
#include "sync/CacheBudgetPolicy.hpp"
#include "video/ColorPipelineController.hpp"
#include "video/DecodePolicyEngine.hpp"
#include "video/FramePacer.hpp"
#include "video/ShaderChainManager.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>
#include <limits>
#include <type_traits>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#if defined(Q_OS_UNIX) && defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER) && defined(LUMA_HAS_WL_XDG_SHELL)
#include <wayland-client.h>
#include <wayland-server.h>
#include "wayland-xdg-shell-client-protocol.h"
#ifdef LUMA_HAS_WL_LINUX_DMABUF
#include "wayland-linux-dmabuf-v1-client-protocol.h"
#include "wayland-linux-dmabuf-v1-server-protocol.h"
#endif
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
#include "wayland-color-management-v1-client-protocol.h"
#include "wayland-color-management-v1-server-protocol.h"
#endif
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
#include "wayland-color-representation-v1-client-protocol.h"
#include "wayland-color-representation-v1-server-protocol.h"
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
#include "wayland-presentation-time-client-protocol.h"
#include "wayland-presentation-time-server-protocol.h"
#endif
#endif

static_assert(std::is_base_of_v<luma::IVideoEngine, luma::MpvPlayerController>);
static_assert(!std::is_abstract_v<luma::MpvPlayerController>);
static_assert(std::is_base_of_v<luma::IVideoSurfaceHost, luma::VideoViewportItem>);
static_assert(std::is_base_of_v<luma::IVideoSurfaceHost, luma::WaylandSubsurfaceMpvHost>);
static_assert(!std::is_abstract_v<luma::WaylandSubsurfaceMpvHost>);

namespace {

int g_passed = 0;
int g_failed = 0;

void expect(bool cond, const char *desc) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::cerr << "[FAIL] " << desc << std::endl;
    }
}

using namespace luma;

void testGpuDeviceIdentity() {
    GpuDeviceIdentity vulkan;
    GpuDeviceIdentity egl;
    expect(matchGpuDeviceIdentity(vulkan, egl) == GpuIdentityMatch::Unverified,
           "Unknown identities and all-zero UUIDs cannot establish GPU sharing");
    vulkan.uuid[0] = 1;
    expect(matchGpuDeviceIdentity(vulkan, egl) == GpuIdentityMatch::Unverified,
           "One-sided UUID evidence cannot establish GPU sharing");
    egl.uuid = vulkan.uuid;
    expect(matchGpuDeviceIdentity(vulkan, egl) == GpuIdentityMatch::Uuid,
           "A nonzero exact UUID establishes device identity without DRM access");
    egl.uuid[15] = 2;
    expect(matchGpuDeviceIdentity(vulkan, egl) == GpuIdentityMatch::Conflicting,
           "Two adapters with different UUIDs cannot share based on the same model name");
    vulkan.renderNode = egl.renderNode = {226, 128};
    expect(matchGpuDeviceIdentity(vulkan, egl) == GpuIdentityMatch::Conflicting,
           "Matching DRM numbers do not override conflicting known UUIDs");
    vulkan.uuid = egl.uuid = {};
    expect(matchGpuDeviceIdentity(vulkan, egl) == GpuIdentityMatch::RenderNode,
           "Exact DRM render-node evidence works when UUID is unavailable");
    egl.renderNode.minor = 129;
    expect(matchGpuDeviceIdentity(vulkan, egl) == GpuIdentityMatch::Conflicting,
           "Render nodes for two same-vendor adapters must remain distinct");
    vulkan.uuid[0] = egl.uuid[0] = 1;
    expect(matchGpuDeviceIdentity(vulkan, egl) == GpuIdentityMatch::Conflicting,
           "Matching UUIDs cannot override contradictory render-node evidence");
    vulkan.uuid = egl.uuid = {};
    vulkan.renderNode = egl.renderNode = {};
    vulkan.primaryNode = egl.primaryNode = {226, 0};
    expect(matchGpuDeviceIdentity(vulkan, egl) == GpuIdentityMatch::PrimaryNode,
           "Exact primary-node evidence supports older EGL implementations");
    egl.primaryNode.minor = 1;
    expect(matchGpuDeviceIdentity(vulkan, egl) == GpuIdentityMatch::Conflicting,
           "Conflicting primary-node evidence rejects sharing");
    egl.primaryNode = {};
    egl.renderNode = vulkan.primaryNode;
    expect(matchGpuDeviceIdentity(vulkan, egl) == GpuIdentityMatch::Unverified,
           "Explicit primary and render node roles cannot be interchanged");
}

void testCapabilityProbeAndJson() {
    const EnvironmentCapabilities env = CapabilityProbe::probeEnvironment(QStringLiteral("offscreen"), false);
    expect(!env.kernel.isEmpty(), "CapabilityProbe::probeEnvironment detects kernel version");
    expect(env.displayServer == DisplayServerKind::Offscreen && env.isOffscreen(),
           "CapabilityProbe classifies explicit offscreen QPA platform");
    const QJsonObject envJson = env.toJson();
    expect(envJson.contains(QStringLiteral("distro"))
               && envJson.contains(QStringLiteral("kernel"))
               && envJson.contains(QStringLiteral("sandboxKind"))
               && envJson.contains(QStringLiteral("qpaPlatform"))
               && envJson.contains(QStringLiteral("displayServer"))
               && envJson.contains(QStringLiteral("desktop")),
           "EnvironmentCapabilities::toJson exposes all ADR-001 env keys");

    VulkanVideoCodecCaps vkCaps;
    vkCaps.h264 = true;
    vkCaps.hevc10 = true;
    vkCaps.av1_10 = true;
    vkCaps.vp9_8 = true;
    expect(vkCaps.supports(QStringLiteral("h264"), 8) && !vkCaps.supports(QStringLiteral("h264"), 10),
           "VulkanVideoCodecCaps distinguishes H.264 8-bit vs Hi10P");
    expect(vkCaps.supports(QStringLiteral("hevc"), 10) && vkCaps.supports(QStringLiteral("av1"), 10),
           "VulkanVideoCodecCaps reports HEVC 10-bit and AV1 10-bit");
    expect(vkCaps.supports(QStringLiteral("vp9"), 8) && !vkCaps.supports(QStringLiteral("vp9"), 10),
           "VulkanVideoCodecCaps distinguishes VP9 8-bit vs 10-bit");
    for (const QString &codec : {QStringLiteral("h264"), QStringLiteral("hevc"),
                                 QStringLiteral("av1"), QStringLiteral("vp9")}) {
        expect(!vkCaps.supports(codec, 9) && !vkCaps.supports(codec, 12),
               "Vulkan capability booleans admit only the exact probed 8/10-bit profiles");
    }

    const GpuCapabilities gpu = CapabilityProbe::probeGpu();
    const QJsonObject gpuJson = gpu.toJson();
    expect(gpuJson.contains(QStringLiteral("vulkanDevice"))
               && gpuJson.contains(QStringLiteral("driverId"))
               && gpuJson.contains(QStringLiteral("deviceUuid"))
               && gpuJson.contains(QStringLiteral("renderNode"))
               && gpuJson.contains(QStringLiteral("vulkanVideoCodecs"))
               && gpuJson.contains(QStringLiteral("vaapiProfiles"))
               && gpuJson.contains(QStringLiteral("isSoftwareRasterizer")),
           "GpuCapabilities::toJson exposes all ADR-001 gpu keys");
}

void testDecodePolicyEngineAndQuirks() {
    // 1. AMD RADV AV1/VP9 prefers Tier 0 Vulkan Video (sidesteps Mesa 26.2/26.3 VA-API color shift)
    GpuCapabilities radv;
    radv.vendorId = 0x1002u;
    radv.driverIdName = QStringLiteral("radv");
    radv.vulkanVideo.av1_10 = true;
    radv.vulkanVideo.vp9_8 = true;
    radv.vaapiAvailable = true;
    radv.vaapiProfiles = {QStringLiteral("AV1Profile0"), QStringLiteral("VP9Profile0"), QStringLiteral("HEVCMain10")};

    DecodePolicyRequest req;
    req.hwdecEnabled = true;
    req.renderApi = RenderApiTarget::VulkanNative;
    req.stream.codec = QStringLiteral("av1");
    req.stream.bitDepth = 10;
    const DecodePlan radvAv1 = DecodePolicyEngine::plan(radv, req);
    expect(radvAv1.activeTier == DecodeTier::Tier0ZeroCopySameApi
               && radvAv1.primaryBackend == QLatin1String("vulkan")
               && radvAv1.quirkId == QLatin1String("radv-prefer-vkvideo-av1-vp9"),
           "RADV AV1 10-bit prefers Tier 0 Vulkan Video over VA-API");

    // 2. Intel Xe2/Xe3 VVC (H.266) routes to VA-API iHD VVCMain10
    GpuCapabilities intel;
    intel.vendorId = 0x8086u;
    intel.driverIdName = QStringLiteral("anv");
    intel.vaapiAvailable = true;
    intel.vaapiProfiles = {QStringLiteral("H264High"), QStringLiteral("HEVCMain10"), QStringLiteral("VVCMain10")};
    req.stream.codec = QStringLiteral("vvc");
    req.stream.bitDepth = 10;
    const DecodePlan intelVvc = DecodePolicyEngine::plan(intel, req);
    expect(intelVvc.primaryBackend == QLatin1String("vaapi")
               && intelVvc.quirkId == QLatin1String("intel-vvc-vaapi"),
           "Intel VVC (H.266) routes cleanly to verified VA-API iHD VVCMain10");

    // 3. Mesa NVK: H.264 8-bit Vulkan Video allowed; HEVC/AV1/VP9 demoted cleanly to SW
    GpuCapabilities nvk;
    nvk.vendorId = 0x10DEu;
    nvk.driverIdName = QStringLiteral("nvk");
    nvk.vulkanVideo.h264 = true;
    req.stream.codec = QStringLiteral("h264");
    req.stream.bitDepth = 8;
    const DecodePlan nvkH264 = DecodePolicyEngine::plan(nvk, req);
    expect(nvkH264.primaryBackend == QLatin1String("vulkan") && !nvkH264.quirkApplied,
           "Mesa NVK allows verified H.264 Vulkan Video");
    req.stream.codec = QStringLiteral("hevc");
    req.stream.bitDepth = 10;
    const DecodePlan nvkHevc = DecodePolicyEngine::plan(nvk, req);
    expect(nvkHevc.activeTier == DecodeTier::Tier3Software && nvkHevc.mpvHwdecOption == QLatin1String("no"),
           "Mesa NVK demotes unsupported HEVC cleanly to SW decode");
    nvk.vulkanVideo.hevc10 = true;
    expect(DecodePolicyEngine::plan(nvk, req).primaryBackend == QLatin1String("vulkan"),
           "NVK enables new HEVC profiles based on runtime evidence, not a driver-name restriction");
    expect(!nvk.vulkanVideo.supports(QStringLiteral("hevc"), 12),
           "10-bit profile evidence cannot enable unprobed 12-bit decode");

    // 4. NVIDIA proprietary: H.264 -> NVDEC, never VA-API, OpenGL fallback -> SW
    GpuCapabilities nv;
    nv.vendorId = 0x10DEu;
    nv.driverIdName = QStringLiteral("nvidia_proprietary");
    nv.nvdecAvailable = true;
    nv.vulkanVideo.h264 = true;
    nv.vulkanVideo.hevc10 = true;
    req.stream.codec = QStringLiteral("h264");
    req.stream.bitDepth = 8;
    const DecodePlan nvH264 = DecodePolicyEngine::plan(nv, req);
    expect(nvH264.primaryBackend == QLatin1String("nvdec")
               && !nvH264.mpvHwdecOption.contains(QStringLiteral("vaapi"))
               && nvH264.quirkId == QLatin1String("nvidia-vk-h264"),
           "NVIDIA H.264 routes to NVDEC and never emits vaapi");

    req.renderApi = RenderApiTarget::OpenGlFallback;
    req.stream.codec = QStringLiteral("hevc");
    const DecodePlan nvGlFallback = DecodePolicyEngine::plan(nv, req);
    expect(nvGlFallback.activeTier == DecodeTier::Tier3Software && nvGlFallback.mpvHwdecOption == QLatin1String("no"),
           "NVIDIA under OpenGL QRhi fallback disables NVDEC to avoid corruption");

    // 5. Software rasterizer (lavapipe / CI) -> clean Tier 3 SW
    GpuCapabilities lava;
    lava.driverIdName = QStringLiteral("lavapipe");
    lava.isSoftwareRasterizer = true;
    req.renderApi = RenderApiTarget::VulkanNative;
    req.stream.codec = QStringLiteral("h264");
    const DecodePlan lavaPlan = DecodePolicyEngine::plan(lava, req);
    expect(lavaPlan.activeTier == DecodeTier::Tier3Software && lavaPlan.mpvHwdecOption == QLatin1String("no"),
           "Software rasterizer (lavapipe) plans Tier 3 SW cleanly");

    // 6. Runtime DecodeFallbackWatchdog multi-step demotion Tier 0 -> 1 -> 2 -> 3
    DecodePolicyEngine watchdog;
    req.renderApi = RenderApiTarget::VulkanNative;
    req.stream.codec = QStringLiteral("av1");
    req.stream.bitDepth = 10;
    const DecodePlan p0 = watchdog.selectForStream(radv, req);
    expect(p0.primaryBackend == QLatin1String("vulkan"), "Watchdog starts at Tier 0 vulkan");
    const DecodePlan p1 = watchdog.demoteOnFailure(radv, req, p0.primaryBackend, QStringLiteral("vk_decode_init_err"));
    expect(p1.primaryBackend == QLatin1String("vaapi"), "Watchdog demotes vulkan -> Tier 1 vaapi");
    const DecodePlan p2 = watchdog.demoteOnFailure(radv, req, p1.primaryBackend, QStringLiteral("vaapi_dmabuf_err"));
    expect(p2.activeTier == DecodeTier::Tier2HwCopyBack, "Watchdog demotes vaapi -> Tier 2 copy-back");
    const DecodePlan p3 = watchdog.demoteOnFailure(radv, req, p2.primaryBackend, QStringLiteral("copy_err"));
    const DecodePlan p4 = (p3.activeTier == DecodeTier::Tier3Software)
                              ? p3
                              : watchdog.demoteOnFailure(radv, req, p3.primaryBackend, QStringLiteral("copy2_err"));
    expect(p4.activeTier == DecodeTier::Tier3Software && p4.mpvHwdecOption == QLatin1String("no"),
           "Watchdog ultimately demotes cleanly to Tier 3 SW decode");
    expect(watchdog.fallbackEvents().size() >= 3 && watchdog.fallbackEventsJson().size() >= 3,
           "Watchdog records complete fallback event ledger for telemetry JSON");

    // Profile precision and failure isolation: higher precision is a different
    // hardware profile, even when the codec and decoder name are identical.
    GpuCapabilities precisionGpu;
    precisionGpu.vaapiAvailable = true;
    precisionGpu.vaapiProfiles = {QStringLiteral("HEVCMain10"), QStringLiteral("HEVCMain12")};
    req.stream.codec = QStringLiteral("hevc");
    req.stream.bitDepth = 12;
    DecodePolicyEngine precisionWatchdog;
    expect(precisionWatchdog.selectForStream(precisionGpu, req).primaryBackend == QLatin1String("vaapi"),
           "Explicit HEVCMain12 evidence admits 12-bit VA-API");
    precisionWatchdog.demoteOnFailure(precisionGpu, req, QStringLiteral("vaapi"),
                                     QStringLiteral("12-bit import failed"));
    expect(precisionWatchdog.selectForStream(precisionGpu, req).primaryBackend != QLatin1String("vaapi"),
           "Failed 12-bit backend remains excluded for the same profile");
    req.stream.bitDepth = 10;
    expect(precisionWatchdog.selectForStream(precisionGpu, req).primaryBackend == QLatin1String("vaapi"),
           "12-bit failure does not blacklist the working 10-bit profile");
    req.stream.bitDepth = 16;
    expect(DecodePolicyEngine::plan(precisionGpu, req).activeTier == DecodeTier::Tier3Software,
           "12-bit capability cannot admit unprobed 16-bit input");
    req.stream.bitDepth = 12;
    precisionGpu.vaapiProfiles = {QStringLiteral("AV1Profile0"), QStringLiteral("H264High10"),
                                 QStringLiteral("VVCMain10")};
    for (const QString &codec : {QStringLiteral("av1"), QStringLiteral("h264"), QStringLiteral("vvc")}) {
        req.stream.codec = codec;
        expect(DecodePolicyEngine::plan(precisionGpu, req).activeTier == DecodeTier::Tier3Software,
               "10-bit VA-API profile cannot admit 12-bit input");
    }
    precisionGpu.vaapiProfiles = {QStringLiteral("AV1Profile2")};
    req.stream.codec = QStringLiteral("av1");
    expect(DecodePolicyEngine::plan(precisionGpu, req).primaryBackend == QLatin1String("vaapi"),
           "AV1 professional profile admits 12-bit input with explicit evidence");

    // 8. HwDecRouter backward-compat facade
    expect(HwDecRouter::normalizeActiveName(QStringLiteral("no")) == QLatin1String("software")
               && HwDecRouter::displayLabel(QStringLiteral("no")) == QStringLiteral("软件解码")
               && HwDecRouter::displayLabel(QStringLiteral("vulkan")) == QStringLiteral("Vulkan 硬解"),
           "HwDecRouter facade delegates P2-08 normalizers to DecodePolicyEngine");
}

void testColorPipelineController() {
    ColorDisplayInput disp;
    disp.isWayland = true;
    disp.compositorManagesColor = true;
    disp.displayHdrCapable = true;
    disp.sourceKind = QStringLiteral("wayland_cm_v1");
    disp.detectedGamut = QStringLiteral("display-p3");
    disp.maxLuminanceNits = 1000.0;

    VideoStreamSpec hdr;
    hdr.isHdr = true;
    hdr.gamma = QStringLiteral("pq");
    hdr.hdrFormat = QStringLiteral("HDR10");

    ColorUserSettings user;
    user.displayColorMode = QStringLiteral("auto");
    user.toneMapping = QStringLiteral("spline");
    user.gamutMapping = QStringLiteral("perceptual");
    user.hdrSubtitleDim = true;

    // 1. Native Wayland HDR passthrough
    const ColorPipelineDecision hdrPass = ColorPipelineController::resolve(disp, hdr, user, true, true);
    expect(hdrPass.hdrPassThroughActive && hdrPass.noDoubleIccInvariant && hdrPass.iccProfilePath.isEmpty()
               && hdrPass.subHdrPeak == QLatin1String("sdr") && hdrPass.transfer == QLatin1String("pq"),
           "ColorPipelineController enables Wayland HDR passthrough with zero double-ICC and SDR subtitle cap");

    // 2. SDR escape override (Intel experimental HDR / NVIDIA Gamescope HDR guard)
    user.sdrEscapeOverride = true;
    const ColorPipelineDecision escaped = ColorPipelineController::resolve(disp, hdr, user, true, true);
    expect(!escaped.hdrPassThroughActive && escaped.noDoubleIccInvariant
               && escaped.targetColorspaceHint == QLatin1String("no"),
           "ColorPipelineController honors sdrEscapeOverride even when compositor advertises HDR");

    // 3. Embedded legacy vo_gpu tone/gamut normalization + single-pass SDR->HDR guard
    user.sdrEscapeOverride = false;
    user.sdrToHdrEnabled = true;
    VideoStreamSpec sdr;
    sdr.isHdr = false;
    const ColorPipelineDecision voGpuSdr = ColorPipelineController::resolve(disp, sdr, user, false, false);
    expect(voGpuSdr.effectiveToneMapping == QLatin1String("bt.2390")
               && voGpuSdr.effectiveGamutMapping == QLatin1String("desaturate")
               && !voGpuSdr.inverseToneMappingInEngine && voGpuSdr.applyShaderSdrBoost,
           "ColorPipelineController normalizes spline/perceptual for vo_gpu and avoids double SDR->HDR boost");

    const ColorPipelineDecision lpHdrBoost = ColorPipelineController::resolve(disp, sdr, user, true, true);
    expect(lpHdrBoost.inverseToneMappingInEngine && !lpHdrBoost.applyShaderSdrBoost,
           "ColorPipelineController uses engine inverse-tone-mapping without stacking shader sdrBoost");
}

void testFramePacerAndShaders() {
    expect(!FramePacer::isExactIntegerCadence(std::numeric_limits<double>::quiet_NaN(), 60.0)
               && !FramePacer::isExactIntegerCadence(24.0, std::numeric_limits<double>::infinity())
               && !FramePacer::recommendCadence(0.0, 60.0, true).enableInterpolation,
           "FramePacer rejects invalid rates without integer-conversion undefined behavior");
    // 1. Exact integer cadence (24 fps @ 120 Hz -> 5x exact, bypasses oversample)
    int mult = 0;
    expect(FramePacer::isExactIntegerCadence(24.0, 120.0, &mult) && mult == 5,
           "FramePacer detects exact 5x cadence for 24 fps @ 120 Hz");
    expect(!FramePacer::isExactIntegerCadence(23.976, 60.0, &mult),
           "FramePacer detects non-integer 3:2 pulldown for 23.976 fps @ 60 Hz");

    const auto rec120 = FramePacer::recommendCadence(24.0, 120.0, true);
    expect(rec120.integerCadenceMatch && !rec120.enableInterpolation && rec120.recommendedVideoSync == QLatin1String("audio"),
           "FramePacer bypasses redundant oversample on exact integer cadence");

    const auto rec60 = FramePacer::recommendCadence(23.976, 60.0, true);
    expect(!rec60.integerCadenceMatch && rec60.enableInterpolation
               && rec60.recommendedVideoSync == QLatin1String("display-resample"),
           "FramePacer recommends display-resample + oversample on non-integer 60 Hz cadence");

    // 2. wp_presentation timing ring & ZERO_COPY detection
    FramePacer pacer;
    for (int i = 0; i < 10; ++i) {
        PresentationFeedbackEvent ev;
        ev.presentedNs = static_cast<uint64_t>(i + 1) * 8333333ULL;
        ev.refreshNs = 8333333ULL;
        ev.zeroCopy = true;
        pacer.recordPresentationFeedback(ev);
    }
    PresentationFeedbackEvent disc;
    disc.discarded = true;
    pacer.recordPresentationFeedback(disc);

    const FramePacingStats st = pacer.stats();
    expect(st.sampleCount == 9 && st.zeroCopyScanout && st.discardedCount == 1
               && std::abs(st.p50FrameMs - 8.333) < 0.05 && std::abs(st.p99FrameMs - 8.333) < 0.05,
           "FramePacer computes exact p50/p99 hardware presentation cadence and ZERO_COPY status");
    expect(st.hasPresentationFeedback && !st.hasHardwarePresentation,
           "Presentation feedback does not invent a hardware-clock flag");
    PresentationFeedbackEvent delayed;
    delayed.presentedNs = 8333333ULL;
    pacer.recordPresentationFeedback(delayed);
    delayed.presentedNs = 11 * 8333333ULL;
    delayed.hwClock = true;
    pacer.recordPresentationFeedback(delayed);
    const auto delayedStats = pacer.stats();
    expect(delayedStats.sampleCount == 10 && delayedStats.hasHardwarePresentation
               && delayedStats.maxFrameMs < 9.0,
           "Out-of-order presentation feedback cannot move the timing baseline backwards");
    PresentationFeedbackEvent longGap;
    longGap.presentedNs = delayed.presentedNs + 800000000ULL;
    longGap.hwClock = true;
    longGap.zeroCopy = false;
    pacer.recordPresentationFeedback(longGap);
    const auto longGapStats = pacer.stats();
    expect(longGapStats.sampleCount == 11 && longGapStats.longIntervalCount == 1
               && longGapStats.maxFrameMs == 800.0 && longGapStats.p99FrameMs == 800.0
               && !longGapStats.zeroCopyScanout,
           "Long presentation gaps stay in quantiles and loss of ZERO_COPY is immediate");
    delayed.zeroCopy = true;
    delayed.hwClock = false;
    delayed.refreshNs = 16666667ULL;
    pacer.recordPresentationFeedback(delayed);
    const auto staleStats = pacer.stats();
    expect(staleStats.presentedCount == longGapStats.presentedCount
               && staleStats.outOfOrderFeedbackCount == 2 && staleStats.hasHardwarePresentation
               && !staleStats.zeroCopyScanout && staleStats.presentationRefreshNs == 8333333ULL,
           "Stale feedback cannot overwrite current scanout, clock or refresh evidence");
    pacer.reset();
    const auto resetStats = pacer.stats();
    expect(resetStats.sampleCount == 0 && resetStats.longIntervalCount == 0
               && resetStats.outOfOrderFeedbackCount == 0 && !resetStats.zeroCopyScanout,
           "A new pacing session clears cumulative gap and stale-feedback counters");

    // 3. ShaderChainManager: active DP4a selection + SSimDownscaler linear-downscaling=no + path safety
    ShaderChainRequest sreq;
    sreq.preset = QStringLiteral("cunny");
    const QString repoShadersDir =
        QDir::cleanPath(QFileInfo(QString::fromUtf8(__FILE__)).absolutePath() + QStringLiteral("/../../shaders"));
    sreq.searchDirs = {repoShadersDir};
    sreq.rendererSupportsDp4a = true;
    const ResolvedShaderChain dp4aChain = ShaderChainManager::resolve(sreq);
    expect(dp4aChain.usedDp4aVariant && !dp4aChain.linearDownscaling && dp4aChain.neuralScalerActive,
           "ShaderChainManager selects CuNNy-dp4a when active renderer supports DP4a and disables linear-downscaling for SSim");

    sreq.rendererSupportsDp4a = false;
    const ResolvedShaderChain noDp4aChain = ShaderChainManager::resolve(sreq);
    expect(!noDp4aChain.usedDp4aVariant && !noDp4aChain.linearDownscaling,
           "ShaderChainManager falls back to non-DP4a CuNNy when renderer lacks DP4a");

    sreq.rendererSupportsDp4a = true;
    sreq.openGlCompat = true;
    const ResolvedShaderChain glCompatChain = ShaderChainManager::resolve(sreq);
    bool glCompatStripped = !glCompatChain.usedDp4aVariant && !glCompatChain.shaderPaths.isEmpty();
    for (const QString &p : glCompatChain.shaderPaths) {
        QFile f(p);
        if (f.open(QIODevice::ReadOnly)
            && f.readAll().contains("#extension GL_EXT_shader_explicit_arithmetic_types_float16 : enable")) {
            glCompatStripped = false;
        }
    }
    expect(glCompatStripped,
           "ShaderChainManager openGlCompat forces non-DP4a CuNNy and strips optional float16 #extension into cache");

    sreq.preset = QStringLiteral("artcnn");
    sreq.highVramHeadroom = true;
    sreq.openGlCompat = true;
    const ResolvedShaderChain artCompatChain = ShaderChainManager::resolve(sreq);
    bool artComponentsFixed = !artCompatChain.shaderPaths.isEmpty();
    if (artComponentsFixed) {
        QFile f(artCompatChain.shaderPaths.first());
        if (f.open(QIODevice::ReadOnly)) {
            const QByteArray content = f.readAll();
            const int d2sIdx = content.indexOf("//!DESC ArtCNN C4F32 (Depth-To-Space)");
            artComponentsFixed = d2sIdx > 0
                && content.left(d2sIdx).contains("//!COMPONENTS 4")
                && content.mid(d2sIdx).contains("//!COMPONENTS 1")
                && !content.mid(d2sIdx).contains("//!COMPONENTS 4")
                && !content.contains("#extension GL_EXT_shader_explicit_arithmetic_types_float16 : enable");
        } else {
            artComponentsFixed = false;
        }
    }
    expect(artComponentsFixed,
           "ShaderChainManager openGlCompat rewrites ArtCNN final HOOK LUMA pass from COMPONENTS 4 to COMPONENTS 1");

    expect(!ShaderChainManager::isSafeShaderFilename(QStringLiteral("../etc/passwd.glsl"))
               && !ShaderChainManager::isSafeShaderFilename(QStringLiteral("/abs/shader.glsl"))
               && ShaderChainManager::isSafeShaderFilename(QStringLiteral("my_custom_lut.glsl")),
           "ShaderChainManager rejects path traversal shader filenames");
}

void testDisplayAndVulkanFacades() {
    HeadlessDisplayAdapter headless(120.0);
    DisplayColorProbe probe(nullptr);
    probe.setDisplayAdapter(&headless);
    expect(probe.connectorName() == QLatin1String("headless-0"),
           "DisplayColorProbe consumes attached IDisplayAdapter connector metadata");
    expect(probe.toColorDisplayInput().sourceKind == probe.sourceKind(),
           "DisplayColorProbe::toColorDisplayInput mirrors active report cleanly");

    expect(std::abs(VulkanTelemetry::computeAvailableVramMB(8192.0, 5824.0, 2364.0, true) - 5824.0) < 0.5,
           "VulkanTelemetry::computeAvailableVramMB preserves zero double-subtraction invariant");
}

void testAudioArbiterDspCamillaSyncAndInhibit() {
    QTemporaryDir binaryDirectory;
    const QByteArray previousBinary = qgetenv("LUMA_CAMILLADSP_BIN");
    const bool hadBinary = qEnvironmentVariableIsSet("LUMA_CAMILLADSP_BIN");
    const QStringList helpOutputs{
        QStringLiteral("CamillaDSP v4.1.0\nBuilt with features: websocket\nCapture: Alsa, PipeWire\nPlayback: Alsa, PipeWire"),
        QStringLiteral("CamillaDSP v4.1.0\nBuilt with features: websocket\nCapture: Alsa\nPlayback: Alsa"),
        QStringLiteral("CamillaDSP v4.1.0\nBuilt with features: none\nCapture: PipeWire\nPlayback: PipeWire")};
    for (int index = 0; index < helpOutputs.size(); ++index) {
        const QString path = binaryDirectory.filePath(QStringLiteral("camilladsp-%1").arg(index));
        QFile binary(path);
        expect(binary.open(QIODevice::WriteOnly), "Camilla capability mock opens");
        binary.write((QStringLiteral("#!/bin/sh\n[ \"$1\" = --help ] || exit 2\nprintf '%s\\n' '") + helpOutputs[index] + QStringLiteral("'\n")).toUtf8());
        binary.close();
        binary.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        qputenv("LUMA_CAMILLADSP_BIN", path.toUtf8());
        CamillaDspManager manager;
        manager.probeBinary();
        QElapsedTimer probeWait;
        probeWait.start();
        while (manager.isBinaryProbeInFlight() && probeWait.elapsed() < 2000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 15);
            QThread::msleep(5);
        }
        expect(!manager.isBinaryProbeInFlight() && manager.isAvailable() == (index == 0),
               "Camilla capability probe requires both PipeWire backends and websocket");
        expect(!manager.isActive(), "Executable discovery never implies a routed active DSP");
    }
    if (hadBinary) qputenv("LUMA_CAMILLADSP_BIN", previousBinary);
    else qunsetenv("LUMA_CAMILLADSP_BIN");
    // 1. AudioOutputArbiter: Dual-Track HBR -> ALSA Exclusive + Flatpak sandbox gate + Atomic Bypass
    AudioCapabilitySnapshot caps;
    caps.pipewireAvailable = true;
    caps.alsaAvailable = true;

    AudioDeviceDescriptor pwHdmi;
    pwHdmi.uri = QStringLiteral("pipewire/alsa_output.pci-hdmi");
    pwHdmi.backend = AudioBackendKind::PipeWire;
    pwHdmi.nodeName = QStringLiteral("alsa_output.pci-hdmi");
    pwHdmi.alsaCardIndex = 1;
    pwHdmi.isHdmi = true;
    pwHdmi.isDefault = true;
    pwHdmi.maxChannels = 2;
    pwHdmi.hbr2chRiskDetected = true;
    caps.pipewireSinks.append(pwHdmi);

    AudioDeviceDescriptor alsaHdmi;
    alsaHdmi.uri = QStringLiteral("alsa/hdmi:CARD=NVidia,DEV=0");
    alsaHdmi.backend = AudioBackendKind::AlsaExclusive;
    alsaHdmi.nodeName = QStringLiteral("hdmi:CARD=NVidia,DEV=0");
    alsaHdmi.alsaCardIndex = 1;
    alsaHdmi.isHdmi = true;
    alsaHdmi.supportsExclusive = true;
    alsaHdmi.maxChannels = 8;
    alsaHdmi.supportedCodecs = {QStringLiteral("pcm"), QStringLiteral("ac3"), QStringLiteral("eac3"),
                                QStringLiteral("dts"), QStringLiteral("dts-hd"), QStringLiteral("truehd")};
    caps.alsaDevices.append(alsaHdmi);

    AudioOutputArbiter arbiter;
    arbiter.setCapabilities(caps);
    arbiter.setMpvClientApiVersion((2u << 16) | 6u);
    arbiter.setRequestedSessionMode(AudioSessionMode::BitstreamPassthrough);

    StreamAudioSpec truehd;
    truehd.codec = QStringLiteral("truehd");
    truehd.sampleRateHz = 192000;
    truehd.bitDepth = 24;
    truehd.channels = 8;
    truehd.isHbrBitstream = true;

    const AudioRoutePlan nativeHbr = arbiter.planRoute(truehd);
    expect(nativeHbr.backend == AudioBackendKind::AlsaExclusive
               && nativeHbr.requiresAlsaReservation
               && nativeHbr.bypassDsp && nativeHbr.lockUnityVolume
               && nativeHbr.lockSpeedUnity && nativeHbr.suppressMeterTap
               && nativeHbr.forbidDisplayResample,
           "AudioOutputArbiter auto-routes HBR TrueHD on 2ch-risk PipeWire sink to ALSA Exclusive with full atomic bypass");

    arbiter.setSandboxed(true, QStringLiteral("flatpak"));
    const AudioRoutePlan flatpakHbr = arbiter.planRoute(truehd);
    expect(flatpakHbr.backend != AudioBackendKind::AlsaExclusive && !flatpakHbr.requiresAlsaReservation,
           "AudioOutputArbiter gates ALSA Exclusive safely inside Flatpak sandbox");

    // 2. AudioDspPipeline: AutoEQ + Native-rate loudnorm (192 kHz preserved!) + RT F64 processing
    double preamp = 0.0;
    const QVector<PeqBand> bands = DspConfigSnapshot::parseAutoEqText(
        QStringLiteral("Preamp: -4.5 dB\nFilter 1: ON PK Fc 105 Hz Gain 3.5 dB Q 0.71\nFilter 2: ON HSC Fc 8000 Hz Gain -1.5 dB Q 0.71\n"),
        &preamp);
    expect(bands.size() == 2 && std::abs(preamp - (-4.5)) < 1e-3,
           "DspConfigSnapshot::parseAutoEqText parses Preamp and PEQ bands");

    AudioDspPipeline dsp;
    auto cfg = std::make_shared<DspConfigSnapshot>();
    cfg->peqEnabled = true;
    cfg->peqBands = bands;
    cfg->preampDb = preamp;
    cfg->loudness = LoudnessMode::EbuR128Live;
    cfg->resampler.mode = ResamplerMode::SoXR;
    cfg->resampler.precision = 28;
    dsp.publishConfig(cfg);

    StreamAudioSpec flac192;
    flac192.codec = QStringLiteral("flac");
    flac192.sampleRateHz = 192000;
    flac192.bitDepth = 24;
    flac192.channels = 2;
    flac192.isAudioOnly = true;
    flac192.isLossless = true;

    LavfiCapabilities lavfi;
    lavfi.hasLoudnorm = true;
    lavfi.hasSoxr = true;
    const DspCompileResult compiled = dsp.compileForMpv(flac192, lavfi);
    expect(compiled.mpvAf.contains(QStringLiteral("aresample=192000"))
               && !compiled.mpvAf.contains(QStringLiteral("aresample=48000")),
           "AudioDspPipeline preserves native 192 kHz sample rate after loudnorm (fixes hardcoded 48000)");
    expect(compiled.mpvResamplerOpts.contains(QStringLiteral("resampler=soxr,precision=28")),
           "AudioDspPipeline emits comma-separated SoXR options (LNX-04)");

    std::vector<double> buf(128 * 2, 0.25);
    dsp.processInterleavedF64(buf.data(), 128, 2, 48000);
    expect(std::isfinite(buf[255]) && std::abs(buf[255]) < 0.25,
           "AudioDspPipeline RT 64-bit float path executes lock-free with finite attenuated output");

    // 3. CamillaDspManager (ADR-002): YAML + 65k FIR group delay + RFC 6455 WS framing + bypass suspend
    DspConfigSnapshot camCfg = *cfg;
    camCfg.fir.enabled = true;
    camCfg.fir.impulsePath = QStringLiteral("/tmp/room_65k.wav");
    camCfg.fir.measuredTaps = 65536;
    camCfg.fir.measuredPeakSample = 32768;
    camCfg.fir.measuredSampleRate = 48000;
    camCfg.spatial = SpatialMode::Bs2b;

    CamillaBackendConfig backendCfg;
    backendCfg.sampleRateHz = 48000;
    backendCfg.chunkSize = 1024;
    backendCfg.queueLimit = 2;
    const QString yaml = CamillaDspManager::generateConfigYaml(camCfg, backendCfg);
    expect(yaml.contains(QStringLiteral("type: PipeWire"))
               && yaml.contains(QStringLiteral("type: Biquad"))
               && yaml.contains(QStringLiteral("type: Conv"))
               && yaml.contains(QStringLiteral("type: Limiter")),
           "CamillaDspManager generates valid v3/v4 YAML with PipeWire, Biquad, Conv FIR, and Limiter");

    const double camDelay = CamillaDspManager::computeGroupDelayMs(camCfg, backendCfg);
    expect(camDelay > 700.0 && camDelay < 800.0,
           "CamillaDspManager computes accurate chunk+queue+FIR group delay (~725ms for 65k linear-phase IR)");

    const uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    const QByteArray payload = QByteArrayLiteral("\"GetState\"");
    QByteArray frame = CamillaDspManager::buildWebSocketTextFrame(payload, mask);
    uint8_t op = 0;
    QByteArray decoded;
    expect(CamillaDspManager::tryParseWebSocketFrame(frame, &op, &decoded)
               && op == 0x1u && decoded == payload,
           "CamillaDspManager RFC 6455 WebSocket frame build & parse roundtrips cleanly");

    // 3b. CamillaDspManager: disabled crossover & dither emit zero extra filters/mixers
    expect(!yaml.contains(QStringLiteral("luma_crossover"))
               && !yaml.contains(QStringLiteral("luma_xover_"))
               && !yaml.contains(QStringLiteral("BiquadCombo"))
               && !yaml.contains(QStringLiteral("luma_dither"))
               && !yaml.contains(QStringLiteral("type: Dither")),
           "CamillaDspManager emits zero crossover/dither filters when disabled");

    // 3c. CamillaDspManager: active 2-way Linkwitz-Riley crossover + Lipshitz dither after limiter
    DspConfigSnapshot xoverCfg;
    xoverCfg.truePeakLimiter = true;
    xoverCfg.truePeakCeilingDbfs = -1.0;
    xoverCfg.crossover.enabled = true;
    xoverCfg.crossover.family = CrossoverFilterFamily::LinkwitzRiley;
    xoverCfg.crossover.order = 4;
    xoverCfg.crossover.splitFrequenciesHz = {80.0};
    xoverCfg.dither.enabled = true;
    xoverCfg.dither.bits = 24;
    xoverCfg.dither.type = DitherType::Lipshitz;

    const QString xoverYaml = CamillaDspManager::generateConfigYaml(xoverCfg, backendCfg);
    const qsizetype limiterPipePos = xoverYaml.indexOf(QStringLiteral("- luma_limiter"));
    const qsizetype xoverMixerPipePos = xoverYaml.indexOf(QStringLiteral("name: luma_crossover"));
    const qsizetype ditherPipePos = xoverYaml.indexOf(QStringLiteral("- luma_dither"));
    expect(CamillaDspManager::effectivePlaybackChannels(xoverCfg, backendCfg) == 4u
               && xoverYaml.contains(QStringLiteral("out: 4"))
               && xoverYaml.contains(QStringLiteral("type: BiquadCombo"))
               && xoverYaml.contains(QStringLiteral("type: LinkwitzRileyLowpass"))
               && xoverYaml.contains(QStringLiteral("type: LinkwitzRileyHighpass"))
               && xoverYaml.contains(QStringLiteral("order: 4"))
               && xoverYaml.contains(QStringLiteral("type: Dither"))
               && xoverYaml.contains(QStringLiteral("type: Lipshitz48"))
               && xoverYaml.contains(QStringLiteral("bits: 24"))
               && limiterPipePos > 0 && xoverMixerPipePos > limiterPipePos && ditherPipePos > xoverMixerPipePos,
           "CamillaDspManager emits deterministic 2-way LR4 crossover and Lipshitz48 dither after limiter");

    // 3d. CamillaDspManager: 3-way Butterworth crossover + 44.1 kHz Shibata dither + Flat dither
    DspConfigSnapshot bw3Cfg;
    bw3Cfg.crossover.enabled = true;
    bw3Cfg.crossover.family = CrossoverFilterFamily::Butterworth;
    bw3Cfg.crossover.order = 2;
    bw3Cfg.crossover.splitFrequenciesHz = {250.0, 2500.0};
    bw3Cfg.dither.enabled = true;
    bw3Cfg.dither.bits = 16;
    bw3Cfg.dither.type = DitherType::Shibata;
    CamillaBackendConfig backend441 = backendCfg;
    backend441.sampleRateHz = 44100;
    backend441.captureSampleRateHz = 44100;
    const QString bw3Yaml = CamillaDspManager::generateConfigYaml(bw3Cfg, backend441);
    expect(CamillaDspManager::effectivePlaybackChannels(bw3Cfg, backend441) == 6u
               && bw3Yaml.contains(QStringLiteral("out: 6"))
               && bw3Yaml.contains(QStringLiteral("type: ButterworthLowpass"))
               && bw3Yaml.contains(QStringLiteral("type: ButterworthHighpass"))
               && bw3Yaml.contains(QStringLiteral("type: Shibata441"))
               && bw3Yaml.contains(QStringLiteral("bits: 16")),
           "CamillaDspManager emits 3-way 6ch Butterworth crossover and rate-aware Shibata441 dither");

    DspConfigSnapshot flatDitherCfg;
    flatDitherCfg.truePeakLimiter = false;
    flatDitherCfg.dither.enabled = true;
    flatDitherCfg.dither.bits = 16;
    flatDitherCfg.dither.type = DitherType::Flat;
    flatDitherCfg.dither.amplitude = 1.5;
    const QString flatYaml = CamillaDspManager::generateConfigYaml(flatDitherCfg, backendCfg);
    expect(flatYaml.contains(QStringLiteral("type: Flat"))
               && flatYaml.contains(QStringLiteral("amplitude: 1.50"))
               && !flatYaml.contains(QStringLiteral("luma_crossover")),
           "CamillaDspManager emits Flat dither with amplitude and zero crossover mixers when crossover disabled");

    // 3e. CamillaDspManager: crossover group delay increases deterministically
    DspConfigSnapshot baseDelayCfg;
    baseDelayCfg.truePeakLimiter = true;
    const double baseDelayMs = CamillaDspManager::computeGroupDelayMs(baseDelayCfg, backendCfg);
    const double xoverDelayMs = CamillaDspManager::computeGroupDelayMs(xoverCfg, backendCfg);
    expect(xoverDelayMs > baseDelayMs + 3.0 && xoverDelayMs < baseDelayMs + 10.0,
           "CamillaDspManager computeGroupDelayMs accounts for active crossover group delay");

    // 3f. CamillaDspManager: structural device key vs DSP pipeline key split & preamp-only diff
    DspConfigSnapshot liveEditA;
    liveEditA.preampDb = -6.0;
    liveEditA.peqEnabled = true;
    liveEditA.peqBands = bands;
    DspConfigSnapshot liveEditB = liveEditA;
    liveEditB.preampDb = -3.0;
    DspConfigSnapshot liveEditC = liveEditA;
    liveEditC.dither.enabled = true;
    liveEditC.dither.type = DitherType::Highpass;
    CamillaBackendConfig structuralDiffBackend = backendCfg;
    structuralDiffBackend.channels = 4;

    expect(CamillaDspManager::buildStructuralDeviceKey(liveEditA, backendCfg)
               == CamillaDspManager::buildStructuralDeviceKey(liveEditB, backendCfg)
               && CamillaDspManager::buildDspPipelineKey(liveEditA, backendCfg)
                      != CamillaDspManager::buildDspPipelineKey(liveEditB, backendCfg)
               && CamillaDspManager::isPreampOnlyDiff(liveEditA, liveEditB)
               && !CamillaDspManager::isPreampOnlyDiff(liveEditA, liveEditC),
           "CamillaDspManager splits structural vs DSP pipeline keys and detects preamp-only diffs");
    expect(CamillaDspManager::buildStructuralDeviceKey(liveEditA, backendCfg)
               != CamillaDspManager::buildStructuralDeviceKey(liveEditA, structuralDiffBackend)
               && CamillaDspManager::buildStructuralDeviceKey(liveEditA, backendCfg)
                      != CamillaDspManager::buildStructuralDeviceKey(xoverCfg, backendCfg),
           "CamillaDspManager structural device key changes on channel count or crossover channel expansion");

    // 3g. CamillaDspManager: SetConfig & SetVolume WebSocket frame encoding and response handling
    const QByteArray setCfgPayload = CamillaDspManager::buildSetConfigCommand(flatYaml);
    QByteArray setCfgFrame = CamillaDspManager::buildWebSocketTextFrame(setCfgPayload, mask);
    QByteArray setCfgDecoded;
    expect(CamillaDspManager::tryParseWebSocketFrame(setCfgFrame, &op, &setCfgDecoded)
               && op == 0x1u && setCfgDecoded == setCfgPayload
               && setCfgDecoded.contains("\"SetConfig\":"),
           "CamillaDspManager encodes and roundtrips SetConfig WebSocket frames cleanly");

    const QByteArray setVolPayload = CamillaDspManager::buildSetVolumeCommand(-9.5);
    QByteArray setVolFrame = CamillaDspManager::buildWebSocketTextFrame(setVolPayload, mask);
    QByteArray setVolDecoded;
    expect(CamillaDspManager::tryParseWebSocketFrame(setVolFrame, &op, &setVolDecoded)
               && op == 0x1u && setVolDecoded == setVolPayload
               && setVolDecoded.contains("\"SetVolume\":-9.5"),
           "CamillaDspManager encodes and roundtrips SetVolume WebSocket frames cleanly");

    {
        CamillaDspManager wsMgr;
        QString capturedErr;
        QObject::connect(&wsMgr, &CamillaDspManager::processError, [&](const QString &err) { capturedErr = err; });
        wsMgr.handleWsTextMessage(QByteArrayLiteral(R"({"SetConfig":{"result":"Error","value":"invalid filter"}})"));
        expect(wsMgr.status().lastError.contains(QStringLiteral("invalid filter"))
                   && capturedErr.contains(QStringLiteral("invalid filter")),
               "CamillaDspManager records SetConfig Error response in status.lastError and emits processError");

        wsMgr.handleWsTextMessage(QByteArrayLiteral(R"({"SetConfig":{"result":"Ok"}})"));
        expect(wsMgr.status().lastError.isEmpty() && wsMgr.status().liveReloadCount == 1u,
               "CamillaDspManager clears lastError and increments liveReloadCount on SetConfig Ok");

        capturedErr.clear();
        wsMgr.handleWsTextMessage(QByteArrayLiteral(R"({"SetVolume":{"result":"Error","value":"volume out of range"}})"));
        expect(wsMgr.status().lastError.contains(QStringLiteral("volume out of range"))
                   && capturedErr.contains(QStringLiteral("volume out of range")),
               "CamillaDspManager records SetVolume Error response in status.lastError");

        wsMgr.handleWsTextMessage(QByteArrayLiteral(R"({"SetVolume":{"result":"Ok"}})"));
        expect(wsMgr.status().lastError.isEmpty(),
               "CamillaDspManager clears lastError on SetVolume Ok");
    }

    // 4. AvSyncArbiter: forbids display-resample on passthrough & honors external CamillaDSP latency
    AvSyncArbiter sync;
    sync.setDeviceOffsetMs(alsaHdmi.uri, 35.0);
    FramePacingInput videoIn;
    videoIn.displayRefreshHz = 60.0;
    videoIn.videoFps = 23.976;
    videoIn.displaySyncRequested = true;

    const SyncDecision passthroughSync = sync.decide(videoIn, nativeHbr, 0.0, true, 5.0);
    expect(passthroughSync.mpvVideoSync == QLatin1String("audio")
               && passthroughSync.passthroughNoDisplayResampleInvariant
               && std::abs(passthroughSync.effectiveAudioDelayMs - 40.0) < 0.01,
           "AvSyncArbiter forbids display-resample during HBR passthrough and applies per-device offset");

    AudioRoutePlan stdPcm;
    stdPcm.deviceUri = pwHdmi.uri;
    const SyncDecision camSync = sync.decide(videoIn, stdPcm, camDelay, false, 0.0);
    expect(std::abs(camSync.effectiveAudioDelayMs - (-camDelay)) < 0.5,
           "AvSyncArbiter shifts audio negatively by external out-of-graph CamillaDSP latency");
    const SyncDecision inGraphSync = sync.decide(videoIn, stdPcm, camDelay, true, 0.0);
    expect(std::abs(inGraphSync.effectiveAudioDelayMs) < 0.01,
           "AvSyncArbiter does not double-compensate in-graph lavfi DSP latency");

    FramePacingInput audioOnlyIn;
    audioOnlyIn.isAudioOnly = true;
    const SyncDecision musicSync = sync.decide(audioOnlyIn, stdPcm);
    expect(musicSync.clockMaster == ClockMasterMode::PureAudioFreeRun
               && musicSync.gaplessActive && musicSync.usePlaylistPreQueue,
           "AvSyncArbiter enables PureAudioFreeRun and gapless playlist pre-queue for audio");

    // 5. CacheBudgetPolicy: Idle 1 MiB shrink & bounded pure-audio RAM preload
    CacheBudgetRequest idleReq;
    idleReq.profile = MediaCacheProfile::Idle;
    idleReq.availableRamMBOverride = 4096;
    const CacheBudgetDecision idleCache = CacheBudgetPolicy::compute(idleReq);
    expect(idleCache.demuxerMaxBytesMB == 1 && idleCache.demuxerMaxBackBytesMB == 1,
           "CacheBudgetPolicy preserves P2-05 1 MiB idle shrink");

    CacheBudgetRequest audioReq;
    audioReq.profile = MediaCacheProfile::PureAudioRemote;
    audioReq.fileSizeBytes = 64LL * 1024 * 1024;
    audioReq.userAudioRamCapMB = 256;
    audioReq.availableRamMBOverride = 8192;
    const CacheBudgetDecision audioCache = CacheBudgetPolicy::compute(audioReq);
    expect(audioCache.audioRamPreloadEnabled && audioCache.audioRamPreloadCapMB >= 64,
           "CacheBudgetPolicy enables bounded full-track RAM preload for 64 MiB Hi-Res FLAC");

    // 6. IdleInhibitCoordinator: single-owner noDoubleInhibit invariant, desktop-agnostic Wayland/portal tiers, X11-only fallback
    {
        struct ScopedEnvVar {
            QByteArray name;
            bool hadOriginal = false;
            QByteArray original;
            explicit ScopedEnvVar(const char *varName) : name(varName) {
                hadOriginal = qEnvironmentVariableIsSet(varName);
                if (hadOriginal) {
                    original = qgetenv(varName);
                }
            }
            ~ScopedEnvVar() {
                if (hadOriginal) {
                    qputenv(name.constData(), original);
                } else {
                    qunsetenv(name.constData());
                }
            }
        };

        ScopedEnvVar savedDesktop("XDG_CURRENT_DESKTOP");
        const QStringList desktops = {
            QStringLiteral("KDE"),
            QStringLiteral("GNOME"),
            QStringLiteral("XFCE"),
            QStringLiteral("Hyprland"),
            QStringLiteral("niri"),
            QString(),
        };

        for (const QString &de : desktops) {
            if (de.isEmpty()) {
                qunsetenv("XDG_CURRENT_DESKTOP");
            } else {
                qputenv("XDG_CURRENT_DESKTOP", de.toUtf8());
            }

            // Tier 1: Wayland zwp_idle_inhibit_manager_v1 behaves identically regardless of XDG_CURRENT_DESKTOP
            IdleInhibitCoordinator wlInhibit;
            bool wlState = false;
            IdleEnvironmentFlags wlFlags;
            wlFlags.isWayland = true;
            wlInhibit.configure(wlFlags, [&](bool active) {
                wlState = active;
                return true;
            });
            wlInhibit.setInhibitRequested(true, QStringLiteral("Unit test"));
            expect(wlState && wlInhibit.isActive() && wlInhibit.activeBackendCount() == 1
                       && wlInhibit.noDoubleInhibitInvariant()
                       && wlInhibit.activeBackend() == QLatin1String("wayland:zwp_idle_inhibit_v1"),
                   "IdleInhibitCoordinator activates Wayland single-owner inhibitor identically across desktops");
            wlInhibit.setInhibitRequested(false);
            expect(!wlState && !wlInhibit.isActive() && wlInhibit.activeBackendCount() == 0,
                   "IdleInhibitCoordinator cleanly releases Wayland inhibitor on pause/stop");

            // Tier 2: Portal org.freedesktop.portal.Inhibit behaves identically regardless of XDG_CURRENT_DESKTOP
            PortalAdapter portal;
            IdleInhibitCoordinator portalInhibit;
            IdleEnvironmentFlags portalFlags;
            portalFlags.isWayland = true;
            portalFlags.hasPortalInhibit = true;
            portalInhibit.configure(portalFlags, [](bool) { return false; }, &portal);
            portalInhibit.setInhibitRequested(true, QStringLiteral("Unit test"));
            emit portal.inhibitStateChanged(true);
            expect(portalInhibit.isActive() && portalInhibit.activeBackendCount() == 1
                       && portalInhibit.noDoubleInhibitInvariant()
                       && portalInhibit.activeBackend() == QLatin1String("portal:org.freedesktop.portal.Inhibit"),
                   "IdleInhibitCoordinator activates Portal single-owner inhibitor identically across desktops");
            portalInhibit.setInhibitRequested(false);
            expect(!portalInhibit.isActive() && portalInhibit.activeBackendCount() == 0,
                   "IdleInhibitCoordinator cleanly releases Portal inhibitor on pause/stop");
        }

        // ADR-001 mutual exclusion: Wayland active ignores late Portal activation
        {
            PortalAdapter portal;
            IdleInhibitCoordinator inhibit;
            IdleEnvironmentFlags flags;
            flags.isWayland = true;
            flags.hasPortalInhibit = true;
            inhibit.configure(flags, [](bool) { return true; }, &portal);
            inhibit.setInhibitRequested(true, QStringLiteral("Mutual exclusion test"));
            emit portal.inhibitStateChanged(true);
            expect(inhibit.activeBackendCount() == 1 && inhibit.noDoubleInhibitInvariant()
                       && inhibit.activeBackend() == QLatin1String("wayland:zwp_idle_inhibit_v1"),
                   "IdleInhibitCoordinator preserves ADR-001 noDoubleInhibit when portal activates while Wayland is active");
            inhibit.setInhibitRequested(false);
        }

        // Tier 3: X11 xdg-screensaver fallback runs ONLY when isX11 is true and session is unsandboxed
        {
            QTemporaryDir fakeBinDir;
            const QString stubPath = fakeBinDir.filePath(QStringLiteral("xdg-screensaver"));
            const QString trueBin = QStandardPaths::findExecutable(QStringLiteral("true"));
            if (!trueBin.isEmpty()) {
                expect(QFile::link(trueBin, stubPath),
                       "Create temporary executable xdg-screensaver symlink for X11 fallback test");
            } else {
                QFile stub(stubPath);
                expect(stub.open(QIODevice::WriteOnly | QIODevice::Truncate)
                           && stub.write("#!/bin/sh\nexit 0\n") > 0,
                       "Create temporary executable xdg-screensaver stub for X11 fallback test");
                stub.close();
                expect(stub.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner),
                       "Mark temporary xdg-screensaver stub executable");
            }

            ScopedEnvVar savedPath("PATH");
            const QByteArray newPath = fakeBinDir.path().toUtf8() + ":" + qgetenv("PATH");
            qputenv("PATH", newPath);

            // Wayland session with no Wayland callback and no portal must NOT run X11 fallback or legacy D-Bus
            IdleInhibitCoordinator wlNoFallback;
            IdleEnvironmentFlags wlOnlyFlags;
            wlOnlyFlags.isWayland = true;
            wlOnlyFlags.isX11 = false;
            wlOnlyFlags.hasSessionDbus = true;
            wlNoFallback.configure(wlOnlyFlags);
            wlNoFallback.setInhibitRequested(true, QStringLiteral("Wayland no fallback"));
            expect(!wlNoFallback.isActive() && wlNoFallback.activeBackendCount() == 0
                       && wlNoFallback.activeBackend() == QLatin1String("unavailable"),
                   "IdleInhibitCoordinator never invokes X11 xdg-screensaver fallback when isX11 is false");

            // Sandboxed X11 session must NOT run xdg-screensaver
            IdleInhibitCoordinator x11Sandboxed;
            IdleEnvironmentFlags sandboxFlags;
            sandboxFlags.isX11 = true;
            sandboxFlags.isSandboxed = true;
            x11Sandboxed.configure(sandboxFlags);
            x11Sandboxed.setInhibitRequested(true, QStringLiteral("Sandboxed X11"));
            expect(!x11Sandboxed.isActive() && x11Sandboxed.activeBackendCount() == 0
                       && x11Sandboxed.activeBackend() == QLatin1String("unavailable"),
                   "IdleInhibitCoordinator never invokes X11 xdg-screensaver fallback when sandboxed");

            // Unsandboxed X11 session activates x11:xdg-screensaver fallback and releases cleanly
            IdleInhibitCoordinator x11Fallback;
            IdleEnvironmentFlags x11Flags;
            x11Flags.isX11 = true;
            x11Flags.isSandboxed = false;
            x11Flags.isFlatpak = false;
            x11Fallback.configure(x11Flags);
            x11Fallback.setInhibitRequested(true, QStringLiteral("Unsandboxed X11"));
            expect(x11Fallback.isActive() && x11Fallback.activeBackendCount() == 1
                       && x11Fallback.noDoubleInhibitInvariant()
                       && x11Fallback.activeBackend() == QLatin1String("x11:xdg-screensaver"),
                   "IdleInhibitCoordinator activates x11:xdg-screensaver fallback only on unsandboxed X11");
            x11Fallback.setInhibitRequested(false);
            expect(!x11Fallback.isActive() && x11Fallback.activeBackendCount() == 0,
                   "IdleInhibitCoordinator cleanly stops X11 xdg-screensaver fallback on release");
        }
    }
}

void testShaderExtensionManifests() {
    QTemporaryDir directory;
    QTemporaryDir outside;
    const QString shaderPath = directory.filePath(QStringLiteral("identity.glsl"));
    QFile shader(shaderPath);
    expect(shader.open(QIODevice::WriteOnly) && shader.write("//!HOOK MAIN\n//!BIND HOOKED\nvec4 hook() { return HOOKED_tex(HOOKED_pos); }\n") > 0,
           "Create a real shader asset for extension validation");
    shader.close();
    const QString manifestPath = directory.filePath(QStringLiteral("identity.json"));
    QJsonObject manifest{{QStringLiteral("schemaVersion"), 1},
        {QStringLiteral("kind"), QStringLiteral("shader-chain")},
        {QStringLiteral("id"), QStringLiteral("local.identity")},
        {QStringLiteral("name"), QStringLiteral("Identity")},
        {QStringLiteral("permissions"), QJsonArray{QStringLiteral("gpu-shader")}},
        {QStringLiteral("shaders"), QJsonArray{QStringLiteral("identity.glsl")}}};
    const auto writeManifest = [&]() {
        QFile file(manifestPath);
        expect(file.open(QIODevice::WriteOnly | QIODevice::Truncate)
                   && file.write(QJsonDocument(manifest).toJson()) > 0, "Write extension manifest");
    };
    writeManifest();
    QString error;
    const auto extension = ShaderChainManager::loadExtension(manifestPath, directory.path(), &error);
    expect(extension && extension->shaderNames == QStringList{QStringLiteral("identity.glsl")} && error.isEmpty(),
           "Schema v1 shader extension resolves confined real assets");
    manifest[QStringLiteral("permissions")] = QJsonArray{QStringLiteral("network")};
    writeManifest();
    expect(!ShaderChainManager::loadExtension(manifestPath, directory.path(), &error) && !error.isEmpty(),
           "Shader extensions cannot request unimplemented network or executable permissions");
    manifest[QStringLiteral("permissions")] = QJsonArray{QStringLiteral("gpu-shader")};
    manifest[QStringLiteral("shaders")] = QJsonArray{QStringLiteral("../identity.glsl")};
    writeManifest();
    expect(!ShaderChainManager::loadExtension(manifestPath, directory.path()), "Reject extension path traversal");
    manifest[QStringLiteral("shaders")] = QJsonArray{QStringLiteral("escape.glsl")};
    QFile external(outside.filePath(QStringLiteral("outside.glsl")));
    expect(external.open(QIODevice::WriteOnly) && external.write("shader") > 0, "Create an out-of-root asset");
    external.close();
    expect(QFile::link(outside.filePath(QStringLiteral("outside.glsl")), directory.filePath(QStringLiteral("escape.glsl"))),
           "Create a symlink escape fixture");
    writeManifest();
    expect(!ShaderChainManager::loadExtension(manifestPath, directory.path()), "Reject extension symlink escape");
    expect(!ShaderChainManager::isSafeShaderFilename(QStringLiteral("split:chain.glsl"))
        && !ShaderChainManager::isSafeShaderFilename(QStringLiteral("newline\n.glsl")),
        "Shader filenames cannot inject mpv list separators or command lines");
}

void testPipelineDiagnosticsSchemaV1() {
    int observationCount = 0;
    for (const QByteArray &line : luma::MpvIpcProtocol::observationBatch().split('\n')) {
        if (line.isEmpty()) continue;
        const auto command = QJsonDocument::fromJson(line).object().value(QStringLiteral("command")).toArray();
        ++observationCount;
        expect(command.size() == 3 && command[0].toString() == QLatin1String("observe_property")
                   && command[1].toInt() == observationCount && !command[2].toString().isEmpty(),
               "External engine subscribes to distinct real mpv properties without polling");
    }
    expect(observationCount == luma::MpvIpcProtocol::kPropertyCount && luma::MpvIpcProtocol::propertyId(
        QJsonObject{{QStringLiteral("event"), QStringLiteral("property-change")}, {QStringLiteral("id"), 2}}) == 2
        && luma::MpvIpcProtocol::propertyId(QJsonObject{{QStringLiteral("request_id"), 2},
            {QStringLiteral("error"), QStringLiteral("success")}}) == 0,
        "Property events are distinct from command acknowledgments");
    PipelineDiagnosticReport rep;
    rep.system.env = CapabilityProbe::probeEnvironment(QStringLiteral("offscreen"), false);
    rep.system.gpu = CapabilityProbe::probeGpu();
    rep.video.fboCopiesPerFrame = 0;
    rep.video.interopSyncMode = QStringLiteral("dmabuf_sync_file");
    rep.video.zeroGlFinishStall = true;
    rep.process = PipelineDiagnostics::readCurrentProcessTelemetry(15, 32, 0);

    const QJsonObject root = PipelineDiagnostics::serialize(rep);
    expect(root.value(QStringLiteral("schemaVersion")).toInt() == 1,
           "PipelineDiagnostics emits schemaVersion == 1");
    for (const char *k : {"env", "wayland", "gpu", "displayColor", "video",
                          "audio", "sync", "desktop", "process", "invariants"}) {
        expect(root.contains(QLatin1String(k)) && root.value(QLatin1String(k)).isObject(),
               "PipelineDiagnostics contains all required ADR-001 top-level object keys");
    }
    const QJsonObject inv = root.value(QStringLiteral("invariants")).toObject();
    const QJsonObject levels = root.value(QStringLiteral("capabilities")).toObject();
    expect(!levels.value(QStringLiteral("nativePlaceboEngine")).toObject().value(QStringLiteral("available")).toBool()
               && !levels.value(QStringLiteral("waylandExplicitSync")).toObject().value(QStringLiteral("active")).toBool(),
           "Capability grading distinguishes reserved interfaces and advertised protocols from active features");
    PipelineDiagnosticReport sharing = rep;
    sharing.system.gpu.dmabufZeroCopy = true;
    sharing.system.gpu.rhiBackend = QStringLiteral("vulkan");
    expect(!PipelineDiagnostics::capabilityLevels(sharing).value(QStringLiteral("dmabufInterop")).toObject()
                .value(QStringLiteral("active")).toBool(),
           "Advertised DMA-BUF support alone cannot report active zero-copy");
    sharing.video.surfaceReady = true;
    sharing.video.decodedFrames = 5;
    sharing.video.sharedGpuFrames = true;
    sharing.video.interopSyncMode = QStringLiteral("external_semaphore_fd");
    expect(PipelineDiagnostics::capabilityLevels(sharing).value(QStringLiteral("dmabufInterop")).toObject()
                .value(QStringLiteral("active")).toBool(),
           "Measured sharing state activates interop without claiming direct scanout");
    sharing.video.renderFailures = 3;
    sharing.video.lastRenderError = QStringLiteral("unsupported format");
    sharing.video.surfacePixelFormat = QStringLiteral("RGBA16F");
    const QJsonObject failedSurface = sharing.video.toJson();
    expect(failedSurface.value(QStringLiteral("renderFailures")).toInt() == 3
               && failedSurface.value(QStringLiteral("surfacePixelFormat")).toString() == QLatin1String("RGBA16F")
               && !PipelineDiagnostics::capabilityLevels(sharing).value(QStringLiteral("dmabufInterop")).toObject()
                       .value(QStringLiteral("active")).toBool(),
           "Render failures remain observable and cannot advertise active DMA-BUF presentation");
    sharing.video.lastRenderError.clear();
    sharing.video.interopFallbackReason = QStringLiteral("No verified EGL device identity");
    const auto fallbackLevel = PipelineDiagnostics::capabilityLevels(sharing)
        .value(QStringLiteral("dmabufInterop")).toObject();
    expect(sharing.video.toJson().value(QStringLiteral("interopFallbackReason")).toString()
                   == sharing.video.interopFallbackReason
               && !fallbackLevel.value(QStringLiteral("active")).toBool()
               && fallbackLevel.value(QStringLiteral("reason")).toString() == sharing.video.interopFallbackReason,
           "Interop fallback preserves the actual identity failure and cannot claim activation");
    sharing.system.gpu.dmabufZeroCopy = false;
    // Isolate the legacy boolean-only capability path: real hardware probes now populate
    // detailed chroma/bit-depth profiles, which legitimately include 12-bit HEVC on some GPUs.
    sharing.system.gpu.vulkanVideo = VulkanVideoCodecCaps{};
    sharing.system.gpu.vulkanVideo.hevc10 = true;
    sharing.system.gpu.vaapiAvailable = false;
    sharing.system.gpu.nvdecAvailable = false;
    sharing.video.codec = QStringLiteral("hevc");
    sharing.video.bitDepth = 12;
    expect(!PipelineDiagnostics::capabilityLevels(sharing).value(QStringLiteral("hardwareDecode")).toObject()
                .value(QStringLiteral("available")).toBool(),
           "Capability grading uses the stream bit depth, not a default 8-bit profile");
    expect(inv.value(QStringLiteral("noDoubleInhibit")).toBool()
               && inv.value(QStringLiteral("noDoubleIcc")).toBool()
               && inv.value(QStringLiteral("bitPerfectNoResample")).toBool()
               && inv.value(QStringLiteral("passthroughNoDisplayResample")).toBool()
               && inv.value(QStringLiteral("zeroGlFinishStall")).toBool()
               && inv.value(QStringLiteral("zeroCrash")).toBool(),
           "PipelineDiagnostics invariants evaluate all true on valid report");

    // Negative invariant test: passthrough + display-resample MUST fail passthroughNoDisplayResample!
    PipelineDiagnosticReport broken = rep;
    broken.audioSection = PipelineDiagnostics::defaultAudioSection();
    broken.audioSection[QStringLiteral("sessionMode")] = QStringLiteral("bitstream-passthrough");
    broken.audioSection[QStringLiteral("bitPerfectActive")] = true;
    broken.audioSection[QStringLiteral("sampleRateSrcHz")] = 192000;
    broken.audioSection[QStringLiteral("sampleRateOutHz")] = 48000;
    broken.syncSection = PipelineDiagnostics::defaultSyncSection();
    broken.syncSection[QStringLiteral("mpvVideoSync")] = QStringLiteral("display-resample");
    const PipelineInvariants badInv = PipelineDiagnostics::evaluateInvariants(broken);
    expect(!badInv.passthroughNoDisplayResample && !badInv.bitPerfectNoResample && !badInv.allPassed(),
           "PipelineDiagnostics detects passthrough/display-resample and bit-perfect resample violations");

    // Latched cold-start latency: latches once on first frameSwapped, never grows with uptime.
    StartupLatencyLatch latch;
    expect(!latch.isLatched() && latch.valueOr(42) == 42 && latch.valueOr(-5) == 0,
           "StartupLatencyLatch falls back cleanly before first frame swap");
    expect(!latch.latchOnce(-10) && !latch.isLatched(),
           "StartupLatencyLatch ignores negative elapsed values");
    expect(latch.latchOnce(185) && latch.isLatched() && latch.valueOr(185) == 185,
           "StartupLatencyLatch latches initial presentation latency");
    expect(!latch.latchOnce(2185) && latch.valueOr(2185) == 185 && latch.valueOr(5000) == 185,
           "StartupLatencyLatch remains constant across repeated queries separated by 2+ seconds");

    // Dynamic fboCopiesPerFrame & zeroGlFinishStall telemetry computation.
    expect(computeSurfaceFboCopiesPerFrame(/*useSwFallback=*/false, /*directSceneGraphNode=*/true, 0) == 0,
           "Direct GPU ring presentation with no offscreen overlays reports 0 FBO copies");
    expect(computeSurfaceFboCopiesPerFrame(/*useSwFallback=*/true, /*directSceneGraphNode=*/false, 0) == 1,
           "Software fallback upload path reports 1 copy per frame");
    expect(computeSurfaceFboCopiesPerFrame(/*useSwFallback=*/false, /*directSceneGraphNode=*/true, 2) == 2,
           "Active offscreen/blur overlay passes increment fboCopiesPerFrame dynamically");
    expect(computeSurfaceFboCopiesPerFrame(/*useSwFallback=*/true, /*directSceneGraphNode=*/false, 1) == 2,
           "Software fallback combined with active offscreen overlay reports additive copy count");

    expect(computeSurfaceZeroGlFinishStall(InteropSyncMode::ExternalSemaphoreFd, false, false)
               && computeSurfaceZeroGlFinishStall(InteropSyncMode::DmabufSyncFile, false, false)
               && computeSurfaceZeroGlFinishStall(InteropSyncMode::GlFenceRing, false, false)
               && computeSurfaceZeroGlFinishStall(InteropSyncMode::SharedVulkanQueue, false, false)
               && computeSurfaceZeroGlFinishStall(InteropSyncMode::SharedOpenGlContext, false, false),
           "Explicit zero-glFinish GPU sync modes report zeroGlFinishStall == true");
    expect(computeSurfaceZeroGlFinishStall(InteropSyncMode::None, /*useSwFallback=*/true, false),
           "CPU software upload fallback without glFinish reports zeroGlFinishStall == true");
    expect(!computeSurfaceZeroGlFinishStall(InteropSyncMode::None, /*useSwFallback=*/false, false),
           "Unsynchronized GPU interop path reports zeroGlFinishStall == false");
    expect(!computeSurfaceZeroGlFinishStall(InteropSyncMode::GlFenceRing, false, /*usedGlFinishFallback=*/true),
           "Explicit glFinish fallback reports zeroGlFinishStall == false");
}

void testWaylandSubsurfaceMpvHost() {
    WaylandSubsurfaceMpvHost host;
    expect(host.hostKind() == SurfaceHostKind::WaylandSubsurface,
           "WaylandSubsurfaceMpvHost reports SurfaceHostKind::WaylandSubsurface");
    expect(surfaceHostKindToString(host.hostKind()) == QLatin1String("wl_subsurface"),
           "SurfaceHostKind::WaylandSubsurface maps to wl_subsurface string");

    const SurfaceHostStats initStats = host.stats();
    expect(initStats.hostKind == SurfaceHostKind::WaylandSubsurface
               && initStats.fboCopiesPerFrame == 0
               && initStats.zeroGlFinishStall
               && !initStats.rendererName.isEmpty(),
           "WaylandSubsurfaceMpvHost reports valid SurfaceHostStats");

    const QStringList globals = WaylandSubsurfaceMpvHost::supportedForwardedGlobals();
    expect(globals.contains(QStringLiteral("wl_compositor"))
               && globals.contains(QStringLiteral("wl_shm"))
               && globals.contains(QStringLiteral("zwp_linux_dmabuf_v1"))
               && globals.contains(QStringLiteral("wp_linux_drm_syncobj_manager_v1"))
               && globals.contains(QStringLiteral("wp_color_manager_v1"))
               && globals.contains(QStringLiteral("wp_color_representation_manager_v1"))
               && globals.contains(QStringLiteral("wp_viewporter"))
               && globals.contains(QStringLiteral("wp_presentation"))
               && globals.contains(QStringLiteral("wp_fractional_scale_manager_v1")),
           "WaylandSubsurfaceMpvHost advertises all 9 required zero-copy Wayland globals");

    VideoPostParams post;
    post.enabled = true;
    host.setPostParams(post);
    host.setResizeDebounceMs(15);
    expect(host.resizeDebounceMs() == 15, "WaylandSubsurfaceMpvHost updates resize debounce interval");

#if defined(Q_OS_UNIX) && defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER) && defined(LUMA_HAS_WL_XDG_SHELL)
    auto countOpenFds = []() -> int {
        return static_cast<int>(QDir(QStringLiteral("/proc/self/fd")).entryList(QDir::NoDotAndDotDot | QDir::AllEntries).size());
    };
    const int baselineFds = countOpenFds();

    // 1. Real in-process wayland-server + wayland-client handshake, synchronized resize, and EOF teardown
    {
        bool disconnectedSignal = false;
        bool surfaceLostSignal = false;
        QObject::connect(&host, &WaylandSubsurfaceMpvHost::clientDisconnected, &host,
                         [&]() { disconnectedSignal = true; });
        QObject::connect(&host, &WaylandSubsurfaceMpvHost::surfaceLost, &host,
                         [&](const QString &) { surfaceLostSignal = true; });

        expect(host.start() && host.isServerRunning(),
               "WaylandSubsurfaceMpvHost::start() starts private wl_display server and socketpair");

        const int clientFd = host.takeClientSocketFd();
        expect(clientFd >= 0, "WaylandSubsurfaceMpvHost::takeClientSocketFd() returns valid client FD");
        const int fdFlags = ::fcntl(clientFd, F_GETFD);
        expect(fdFlags >= 0 && (fdFlags & FD_CLOEXEC) != 0,
               "WaylandSubsurfaceMpvHost client socket FD has FD_CLOEXEC set");
        expect(host.takeClientSocketFd() == -1,
               "WaylandSubsurfaceMpvHost::takeClientSocketFd() transfers ownership once");

        struct MockClientState {
            wl_display *dpy = nullptr;
            wl_compositor *compositor = nullptr;
            xdg_wm_base *wmBase = nullptr;
            wl_surface *surface = nullptr;
            xdg_surface *xdgSurf = nullptr;
            xdg_toplevel *toplevel = nullptr;
            std::atomic<int> configureCount{0};
            std::atomic<int32_t> lastWidth{0};
            std::atomic<int32_t> lastHeight{0};
            std::atomic<uint32_t> lastSerial{0};
            std::atomic<bool> sawXdgWmBase{false};
            std::atomic<bool> readyToResize{false};
            std::atomic<bool> shouldAckResize{false};
            std::atomic<bool> shouldDisconnect{false};
        };
        MockClientState clientState;

        std::jthread clientThread([clientFd, &clientState]() {
            wl_display *dpy = wl_display_connect_to_fd(clientFd);
            if (!dpy) {
                ::close(clientFd);
                return;
            }
            clientState.dpy = dpy;
            wl_registry *reg = wl_display_get_registry(dpy);
            static const wl_registry_listener kRegListener = {
                [](void *data, wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
                    auto *st = static_cast<MockClientState *>(data);
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0 && !st->compositor) {
                        st->compositor = static_cast<wl_compositor *>(
                            wl_registry_bind(r, name, &wl_compositor_interface, std::min<uint32_t>(ver, 4)));
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0 && !st->wmBase) {
                        st->sawXdgWmBase.store(true);
                        st->wmBase = static_cast<xdg_wm_base *>(
                            wl_registry_bind(r, name, &xdg_wm_base_interface, std::min<uint32_t>(ver, 3)));
                    }
                },
                [](void *, wl_registry *, uint32_t) {},
            };
            wl_registry_add_listener(reg, &kRegListener, &clientState);
            wl_display_roundtrip(dpy);

            if (clientState.compositor && clientState.wmBase) {
                static const xdg_wm_base_listener kWmListener = {
                    [](void *, xdg_wm_base *wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); },
                };
                xdg_wm_base_add_listener(clientState.wmBase, &kWmListener, &clientState);

                clientState.surface = wl_compositor_create_surface(clientState.compositor);
                clientState.xdgSurf = xdg_wm_base_get_xdg_surface(clientState.wmBase, clientState.surface);
                static const xdg_surface_listener kXdgSurfListener = {
                    [](void *data, xdg_surface *xs, uint32_t serial) {
                        auto *st = static_cast<MockClientState *>(data);
                        st->lastSerial.store(serial);
                        st->configureCount.fetch_add(1);
                        xdg_surface_ack_configure(xs, serial);
                        wl_surface_commit(st->surface);
                        if (st->dpy) wl_display_flush(st->dpy);
                    },
                };
                xdg_surface_add_listener(clientState.xdgSurf, &kXdgSurfListener, &clientState);

                clientState.toplevel = xdg_surface_get_toplevel(clientState.xdgSurf);
                static const xdg_toplevel_listener kToplevelListener = {
                    [](void *data, xdg_toplevel *, int32_t w, int32_t h, wl_array *) {
                        auto *st = static_cast<MockClientState *>(data);
                        st->lastWidth.store(w);
                        st->lastHeight.store(h);
                    },
                    [](void *, xdg_toplevel *) {},
#ifdef XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION
                    [](void *, xdg_toplevel *, int32_t, int32_t) {},
#endif
#ifdef XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION
                    [](void *, xdg_toplevel *, wl_array *) {},
#endif
                };
                xdg_toplevel_add_listener(clientState.toplevel, &kToplevelListener, &clientState);
                wl_display_roundtrip(dpy);
                clientState.readyToResize.store(true);

                // Dispatch incoming resize configure until main thread asks us to disconnect
                while (!clientState.shouldDisconnect.load()) {
                    wl_display_flush(dpy);
                    wl_display_dispatch_pending(dpy);
                    if (wl_display_prepare_read(dpy) == 0) {
                        struct timeval tv{0, 5000};
                        fd_set rfds;
                        FD_ZERO(&rfds);
                        const int dpyFd = wl_display_get_fd(dpy);
                        FD_SET(dpyFd, &rfds);
                        if (::select(dpyFd + 1, &rfds, nullptr, nullptr, &tv) > 0) {
                            wl_display_read_events(dpy);
                            wl_display_dispatch_pending(dpy);
                        } else {
                            wl_display_cancel_read(dpy);
                        }
                    }
                }
            }

            if (clientState.toplevel) xdg_toplevel_destroy(clientState.toplevel);
            if (clientState.xdgSurf) xdg_surface_destroy(clientState.xdgSurf);
            if (clientState.surface) wl_surface_destroy(clientState.surface);
            if (clientState.wmBase) xdg_wm_base_destroy(clientState.wmBase);
            if (clientState.compositor) wl_compositor_destroy(clientState.compositor);
            wl_registry_destroy(reg);
            wl_display_flush(dpy);
            wl_display_disconnect(dpy);
        });

        auto pumpUntil = [](const std::function<bool()> &pred, int timeoutMs = 2000) -> bool {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
            while (!pred() && std::chrono::steady_clock::now() < deadline) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            return pred();
        };

        expect(pumpUntil([&]() { return clientState.readyToResize.load() && host.isReady(); }),
               "Mock wayland-client binds xdg_wm_base, attaches subsurface, and completes initial configure");
        expect(clientState.sawXdgWmBase.load() && host.isSubsurfaceAttached(),
               "WaylandSubsurfaceMpvHost advertises xdg_wm_base and attaches subsurface on get_toplevel");

        // Trigger rapid resizes -> sync mode -> debounced configure -> ack + commit -> desync mode
        const int beforeConfigureCount = clientState.configureCount.load();
        host.setViewportGeometry(QRectF(0, 0, 1440, 810), 1.25);
        host.setViewportGeometry(QRectF(0, 0, 1920, 1080), 1.5);
        expect(host.isSyncResizeActive(),
               "WaylandSubsurfaceMpvHost enters synchronized resize mode on viewport resize");
        expect(host.stats().surfacePixelSize == QSize(2880, 1620),
               "WaylandSubsurfaceMpvHost computes exact physical-pixel viewport dimensions");

        expect(pumpUntil([&]() {
                   return clientState.configureCount.load() > beforeConfigureCount
                          && clientState.lastWidth.load() == 1920
                          && clientState.lastHeight.load() == 1080
                          && !host.isSyncResizeActive();
               }),
               "Debounced xdg_toplevel configure + ack_configure + commit exits sync resize cleanly");
        expect(host.lastAckedConfigureSerial() >= host.lastSentConfigureSerial() && host.lastSentConfigureSerial() >= 2,
               "WaylandSubsurfaceMpvHost tracks configure serial acknowledgements");
        expect(host.stats().presentedFrames >= 2,
               "WaylandSubsurfaceMpvHost tracks committed frames in SurfaceHostStats");

        // Disconnect client (EOF) and verify clean signal + teardown
        clientState.shouldDisconnect.store(true);
        clientThread.join();

        expect(pumpUntil([&]() { return disconnectedSignal && surfaceLostSignal && !host.isReady(); }),
               "WaylandSubsurfaceMpvHost detects client socket EOF and emits clientDisconnected/surfaceLost");
        host.teardown();
        host.disconnect();
    }

    // 2. Parent window hide teardown + repeated start/teardown FD hygiene
    {
        bool hiddenLost = false;
        QObject::connect(&host, &WaylandSubsurfaceMpvHost::surfaceLost, &host,
                         [&](const QString &) { hiddenLost = true; });
        expect(host.start() && host.isServerRunning(),
               "WaylandSubsurfaceMpvHost restarts cleanly after teardown");
        host.handleParentWindowHidden();
        expect(hiddenLost && !host.isServerRunning() && !host.isReady(),
               "WaylandSubsurfaceMpvHost tears down cleanly on parent window hide");
        host.disconnect();
    }

    for (int i = 0; i < 5; ++i) {
        expect(host.start(), "WaylandSubsurfaceMpvHost repeated start() succeeds");
        const int fd = host.takeClientSocketFd();
        if (fd >= 0) ::close(fd);
        host.teardown();
    }
    const int afterFds = countOpenFds();
    expect(afterFds <= baselineFds,
           "WaylandSubsurfaceMpvHost leaks zero file descriptors across start/resize/teardown cycles");
#endif
}

#if defined(Q_OS_UNIX) && defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER) && defined(LUMA_HAS_WL_XDG_SHELL)
class DelayedWaylandServer {
public:
    explicit DelayedWaylandServer(int delayMs) : m_delayMs(delayMs) {}
    ~DelayedWaylandServer() { stop(); }

    int start() {
        int fds[2] = {-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) return -1;
        if (::pipe2(m_wakePipe, O_CLOEXEC | O_NONBLOCK) != 0) {
            ::close(fds[0]);
            ::close(fds[1]);
            return -1;
        }
        m_display = wl_display_create();
        if (!m_display) {
            ::close(fds[0]);
            ::close(fds[1]);
            closeWakePipe();
            return -1;
        }
        wl_global_create(m_display, &wl_compositor_interface, 4, this, &onCompBind);
        wl_global_create(m_display, &wl_subcompositor_interface, 1, this, &onSubcompBind);
        wl_global_create(m_display, &wl_shm_interface, 1, this, &onShmBind);
        wl_global_create(m_display, &wl_output_interface, 4, this, &onOutputBind);
#ifdef LUMA_HAS_WL_LINUX_DMABUF
        wl_global_create(m_display, &zwp_linux_dmabuf_v1_interface, 4, this, &onDmabufBind);
#endif
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
        wl_global_create(m_display, &wp_color_manager_v1_interface, 1, this, &onCmBind);
#endif
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
        wl_global_create(m_display, &wp_color_representation_manager_v1_interface, 1, this, &onCrBind);
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
        wl_global_create(m_display, &wp_presentation_interface, 1, this, &onPresBind);
#endif
        if (!wl_client_create(m_display, fds[0])) {
            ::close(fds[0]);
            ::close(fds[1]);
            stop();
            return -1;
        }
        m_running.store(true, std::memory_order_release);
        m_thread = std::thread([this]() {
            wl_event_loop *loop = wl_display_get_event_loop(m_display);
            const int loopFd = wl_event_loop_get_fd(loop);
            while (m_running.load(std::memory_order_acquire)) {
                wl_display_flush_clients(m_display);
                struct pollfd pfds[2] = {{loopFd, POLLIN, 0}, {m_wakePipe[0], POLLIN, 0}};
                if (::poll(pfds, 2, 10) > 0 && (pfds[0].revents & POLLIN)) {
                    if (m_delayMs > 0) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(m_delayMs));
                    }
                    if (!m_running.load(std::memory_order_acquire)) break;
                    wl_event_loop_dispatch(loop, 0);
                    wl_display_flush_clients(m_display);
                }
            }
        });
        return fds[1];
    }

    void stop() {
        m_running.store(false, std::memory_order_release);
        if (m_wakePipe[1] >= 0) {
            const char b = 'q';
            const ssize_t n = ::write(m_wakePipe[1], &b, 1);
            (void)n;
        }
        if (m_thread.joinable()) m_thread.join();
        if (m_display) {
            wl_display_destroy_clients(m_display);
            wl_display_destroy(m_display);
            m_display = nullptr;
        }
        closeWakePipe();
    }

private:
    void closeWakePipe() {
        for (int &fd : m_wakePipe) {
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        }
    }

    static int genericDestroy(const void *, void *target, uint32_t, const wl_message *msg, wl_argument *) {
        auto *res = static_cast<wl_resource *>(target);
        if (msg && msg->name
            && (std::strcmp(msg->name, "destroy") == 0 || std::strcmp(msg->name, "release") == 0)) {
            wl_resource_destroy(res);
        }
        return 0;
    }

    static int compReq(const void *, void *target, uint32_t, const wl_message *msg, wl_argument *args) {
        auto *res = static_cast<wl_resource *>(target);
        if (!msg || !msg->name) return 0;
        if (std::strcmp(msg->name, "create_surface") == 0) {
            auto *s = wl_resource_create(wl_resource_get_client(res), &wl_surface_interface, 4, args[0].n);
            if (s) wl_resource_set_dispatcher(s, &genericDestroy, nullptr, nullptr, nullptr);
        } else if (std::strcmp(msg->name, "create_region") == 0) {
            auto *r = wl_resource_create(wl_resource_get_client(res), &wl_region_interface, 1, args[0].n);
            if (r) wl_resource_set_dispatcher(r, &genericDestroy, nullptr, nullptr, nullptr);
        }
        return 0;
    }

    static void onCompBind(wl_client *c, void *d, uint32_t v, uint32_t id) {
        auto *r = wl_resource_create(c, &wl_compositor_interface, static_cast<int>(std::min<uint32_t>(v, 4)), id);
        if (r) wl_resource_set_dispatcher(r, &compReq, nullptr, d, nullptr);
    }
    static void onSubcompBind(wl_client *c, void *d, uint32_t, uint32_t id) {
        auto *r = wl_resource_create(c, &wl_subcompositor_interface, 1, id);
        if (r) wl_resource_set_dispatcher(r, &genericDestroy, nullptr, d, nullptr);
    }
    static void onShmBind(wl_client *c, void *d, uint32_t, uint32_t id) {
        auto *r = wl_resource_create(c, &wl_shm_interface, 1, id);
        if (!r) return;
        wl_resource_set_dispatcher(r, &genericDestroy, nullptr, d, nullptr);
        wl_shm_send_format(r, WL_SHM_FORMAT_ARGB8888);
        wl_shm_send_format(r, WL_SHM_FORMAT_XRGB8888);
    }
    static void onOutputBind(wl_client *c, void *d, uint32_t v, uint32_t id) {
        auto *r = wl_resource_create(c, &wl_output_interface, static_cast<int>(std::min<uint32_t>(v, 4)), id);
        if (!r) return;
        wl_resource_set_dispatcher(r, &genericDestroy, nullptr, d, nullptr);
        wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT, 2560, 1440, 120000);
#ifdef WL_OUTPUT_NAME_SINCE_VERSION
        if (v >= WL_OUTPUT_NAME_SINCE_VERSION) {
            wl_output_send_name(r, "DP-1");
        }
#endif
        wl_output_send_done(r);
    }
#ifdef LUMA_HAS_WL_LINUX_DMABUF
    static int dmabufReq(const void *, void *target, uint32_t, const wl_message *msg, wl_argument *args) {
        auto *res = static_cast<wl_resource *>(target);
        if (!msg || !msg->name) return 0;
        if (std::strcmp(msg->name, "destroy") == 0) {
            wl_resource_destroy(res);
        } else if (std::strcmp(msg->name, "get_default_feedback") == 0
                   || std::strcmp(msg->name, "get_surface_feedback") == 0) {
            auto *fb = wl_resource_create(
                wl_resource_get_client(res), &zwp_linux_dmabuf_feedback_v1_interface, 4, args[0].n);
            if (fb) {
                wl_resource_set_dispatcher(fb, &genericDestroy, nullptr, nullptr, nullptr);
                wl_array devArr;
                wl_array_init(&devArr);
                dev_t devId = 0xE280u;
                if (auto *p = static_cast<dev_t *>(wl_array_add(&devArr, sizeof(dev_t)))) {
                    *p = devId;
                }
                zwp_linux_dmabuf_feedback_v1_send_main_device(fb, &devArr);
                wl_array_release(&devArr);
                zwp_linux_dmabuf_feedback_v1_send_tranche_flags(
                    fb, ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT);
                zwp_linux_dmabuf_feedback_v1_send_tranche_done(fb);
                zwp_linux_dmabuf_feedback_v1_send_done(fb);
            }
        }
        return 0;
    }
    static void onDmabufBind(wl_client *c, void *d, uint32_t v, uint32_t id) {
        auto *r = wl_resource_create(c, &zwp_linux_dmabuf_v1_interface, static_cast<int>(std::min<uint32_t>(v, 4)), id);
        if (r) wl_resource_set_dispatcher(r, &dmabufReq, nullptr, d, nullptr);
    }
#endif
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
    static int imgDescReq(const void *, void *target, uint32_t, const wl_message *msg, wl_argument *args) {
        auto *res = static_cast<wl_resource *>(target);
        if (!msg || !msg->name) return 0;
        if (std::strcmp(msg->name, "destroy") == 0) {
            wl_resource_destroy(res);
        } else if (std::strcmp(msg->name, "get_information") == 0) {
            auto *info = wl_resource_create(
                wl_resource_get_client(res), &wp_image_description_info_v1_interface, 1, args[0].n);
            if (info) {
                wp_image_description_info_v1_send_primaries_named(info, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
                wp_image_description_info_v1_send_tf_named(info, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
                wp_image_description_info_v1_send_luminances(info, 50, 1000, 203);
                wp_image_description_info_v1_send_done(info);
                wl_resource_destroy(info);
            }
        }
        return 0;
    }
    static int cmFeedbackReq(const void *, void *target, uint32_t, const wl_message *msg, wl_argument *args) {
        auto *res = static_cast<wl_resource *>(target);
        if (!msg || !msg->name) return 0;
        if (std::strcmp(msg->name, "destroy") == 0) {
            wl_resource_destroy(res);
        } else if (std::strcmp(msg->name, "get_preferred") == 0) {
            auto *desc = wl_resource_create(
                wl_resource_get_client(res), &wp_image_description_v1_interface, 1, args[0].n);
            if (desc) {
                wl_resource_set_dispatcher(desc, &imgDescReq, nullptr, nullptr, nullptr);
                wp_image_description_v1_send_ready(desc, 42);
            }
        }
        return 0;
    }
    static int cmOutputReq(const void *, void *target, uint32_t, const wl_message *msg, wl_argument *args) {
        auto *res = static_cast<wl_resource *>(target);
        if (!msg || !msg->name) return 0;
        if (std::strcmp(msg->name, "destroy") == 0) {
            wl_resource_destroy(res);
        } else if (std::strcmp(msg->name, "get_image_description") == 0) {
            auto *desc = wl_resource_create(
                wl_resource_get_client(res), &wp_image_description_v1_interface, 1, args[0].n);
            if (desc) {
                wl_resource_set_dispatcher(desc, &imgDescReq, nullptr, nullptr, nullptr);
                wp_image_description_v1_send_ready(desc, 7);
            }
        }
        return 0;
    }
    static int cmReq(const void *, void *target, uint32_t, const wl_message *msg, wl_argument *args) {
        auto *res = static_cast<wl_resource *>(target);
        if (!msg || !msg->name) return 0;
        if (std::strcmp(msg->name, "destroy") == 0) {
            wl_resource_destroy(res);
        } else if (std::strcmp(msg->name, "get_output") == 0) {
            auto *out = wl_resource_create(
                wl_resource_get_client(res), &wp_color_management_output_v1_interface, 1, args[0].n);
            if (out) wl_resource_set_dispatcher(out, &cmOutputReq, nullptr, nullptr, nullptr);
        } else if (std::strcmp(msg->name, "get_surface_feedback") == 0) {
            auto *fb = wl_resource_create(
                wl_resource_get_client(res), &wp_color_management_surface_feedback_v1_interface, 1, args[0].n);
            if (fb) wl_resource_set_dispatcher(fb, &cmFeedbackReq, nullptr, nullptr, nullptr);
        }
        return 0;
    }
    static void onCmBind(wl_client *c, void *d, uint32_t, uint32_t id) {
        auto *r = wl_resource_create(c, &wp_color_manager_v1_interface, 1, id);
        if (!r) return;
        wl_resource_set_dispatcher(r, &cmReq, nullptr, d, nullptr);
        wp_color_manager_v1_send_supported_intent(r, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
        wp_color_manager_v1_send_supported_feature(r, WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC);
        wp_color_manager_v1_send_supported_tf_named(r, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
        wp_color_manager_v1_send_supported_primaries_named(r, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
        wp_color_manager_v1_send_done(r);
    }
#endif
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
    static void onCrBind(wl_client *c, void *d, uint32_t, uint32_t id) {
        auto *r = wl_resource_create(c, &wp_color_representation_manager_v1_interface, 1, id);
        if (!r) return;
        wl_resource_set_dispatcher(r, &genericDestroy, nullptr, d, nullptr);
        wp_color_representation_manager_v1_send_done(r);
    }
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
    static void onPresBind(wl_client *c, void *d, uint32_t, uint32_t id) {
        auto *r = wl_resource_create(c, &wp_presentation_interface, 1, id);
        if (!r) return;
        wl_resource_set_dispatcher(r, &genericDestroy, nullptr, d, nullptr);
        wp_presentation_send_clock_id(r, 1);
    }
#endif

    int m_delayMs = 15;
    wl_display *m_display = nullptr;
    int m_wakePipe[2] = {-1, -1};
    std::atomic<bool> m_running{false};
    std::thread m_thread;
};

void testAsyncWaylandSyncBarriersAndOrdering() {
    using Clock = std::chrono::steady_clock;
    constexpr int kDelayMs = 15;
    DelayedWaylandServer server(kDelayMs);
    const int hostFd = server.start();
    expect(hostFd >= 0, "DelayedWaylandServer starts for async sync barrier ordering test");
    if (hostFd < 0) return;

    wl_display *hostDpy = wl_display_connect_to_fd(hostFd);
    expect(hostDpy != nullptr, "Host wl_display connects to DelayedWaylandServer");
    if (!hostDpy) {
        ::close(hostFd);
        server.stop();
        return;
    }

    {
        WaylandDisplayAdapter adapter;
        int capSignals = 0;
        int metricSignals = 0;
        QObject::connect(&adapter, &WaylandDisplayAdapter::capabilitiesChanged, &adapter, [&]() { ++capSignals; });
        QObject::connect(&adapter, &WaylandDisplayAdapter::outputMetricsChanged, &adapter, [&]() { ++metricSignals; });

        const auto tAdapter0 = Clock::now();
        expect(adapter.connectExternalDisplay(hostDpy, nullptr),
               "WaylandDisplayAdapter::connectExternalDisplay succeeds asynchronously");
        const double adapterInitCallMs = std::chrono::duration<double, std::milli>(Clock::now() - tAdapter0).count();
        expect(adapterInitCallMs < 4.0,
               "WaylandDisplayAdapter::connectExternalDisplay returns without blocking GUI thread (< 4 ms)");

        int heartbeatTicks = 0;
        QTimer heartbeat;
        heartbeat.setInterval(2);
        QObject::connect(&heartbeat, &QTimer::timeout, &heartbeat, [&]() { ++heartbeatTicks; });
        heartbeat.start();

        double maxEventLoopStallMs = 0.0;
        const auto adapterDeadline = Clock::now() + std::chrono::milliseconds(2000);
        while (!adapter.isInitialSyncComplete() && Clock::now() < adapterDeadline) {
            const auto s0 = Clock::now();
            QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
            const double dt = std::chrono::duration<double, std::milli>(Clock::now() - s0).count();
            maxEventLoopStallMs = std::max(maxEventLoopStallMs, dt);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        expect(adapter.isInitialSyncComplete(),
               "WaylandDisplayAdapter completes chained wl_display_sync state machine");
        expect(capSignals >= 2 && metricSignals >= 1,
               "WaylandDisplayAdapter emits capabilitiesChanged and outputMetricsChanged upon async sync stages");
        expect(heartbeatTicks >= 3,
               "Qt event loop stays unblocked (heartbeat QTimer ticks) during WaylandDisplayAdapter async init");
        expect(adapter.waylandCapabilities().hasLinuxDmabuf
                   && adapter.waylandCapabilities().hasColorManagement
                   && adapter.waylandCapabilities().hasColorRepresentation
                   && adapter.waylandCapabilities().hasPresentationTime,
               "WaylandDisplayAdapter populates all capability flags via isolated event queue");
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
        expect(adapter.outputMetrics().waylandColor.valid
                   && adapter.outputMetrics().waylandColor.hdrCapable
                   && adapter.outputMetrics().waylandColor.transferName == QLatin1String("pq"),
               "WaylandDisplayAdapter receives wp_image_description_info_v1 via 3rd chained async sync");
#endif

        WaylandSubsurfaceMpvHost host(&adapter);
        const auto tHost0 = Clock::now();
        expect(host.start() && host.isServerRunning(),
               "WaylandSubsurfaceMpvHost::start succeeds asynchronously");
        const double hostStartCallMs = std::chrono::duration<double, std::milli>(Clock::now() - tHost0).count();
        expect(hostStartCallMs < 4.0,
               "WaylandSubsurfaceMpvHost::start returns without blocking GUI thread (< 4 ms)");

        const int clientFd = host.takeClientSocketFd();
        expect(clientFd >= 0, "WaylandSubsurfaceMpvHost provides client socket FD immediately");

        struct ClientResults {
            std::atomic<int> shmFormatsBeforeSync{0};
            std::atomic<int> outputDoneBeforeSync{0};
            std::atomic<int> cmDoneBeforeSync{0};
            std::atomic<int> crDoneBeforeSync{0};
            std::atomic<int> presClockBeforeSync{0};
            std::atomic<int> dmabufFeedbackDoneBeforeSync{0};
            std::atomic<int> imgDescInfoDoneBeforeSync{0};
            std::atomic<bool> finished{false};
        } results;

        std::thread clientThread([clientFd, &results]() {
            wl_display *dpy = wl_display_connect_to_fd(clientFd);
            if (!dpy) {
                ::close(clientFd);
                results.finished.store(true);
                return;
            }
            struct Ctx {
                ClientResults *res = nullptr;
                wl_compositor *comp = nullptr;
                wl_shm *shm = nullptr;
                wl_output *out = nullptr;
#ifdef LUMA_HAS_WL_LINUX_DMABUF
                zwp_linux_dmabuf_v1 *dmabuf = nullptr;
                zwp_linux_dmabuf_feedback_v1 *dmabufFb = nullptr;
#endif
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
                wp_color_manager_v1 *cm = nullptr;
                wp_color_management_surface_feedback_v1 *cmFb = nullptr;
                wp_image_description_v1 *imgDesc = nullptr;
                wp_image_description_info_v1 *imgInfo = nullptr;
#endif
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
                wp_color_representation_manager_v1 *cr = nullptr;
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
                wp_presentation *pres = nullptr;
#endif
            } ctx;
            ctx.res = &results;

            wl_registry *reg = wl_display_get_registry(dpy);
            static const wl_registry_listener kReg = {
                [](void *d, wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
                    auto *c = static_cast<Ctx *>(d);
                    if (std::strcmp(iface, "wl_compositor") == 0 && !c->comp) {
                        c->comp = static_cast<wl_compositor *>(
                            wl_registry_bind(r, name, &wl_compositor_interface, std::min<uint32_t>(ver, 4)));
                    } else if (std::strcmp(iface, "wl_shm") == 0 && !c->shm) {
                        c->shm = static_cast<wl_shm *>(wl_registry_bind(r, name, &wl_shm_interface, 1));
                        static const wl_shm_listener kShm = {
                            [](void *ud, wl_shm *, uint32_t) {
                                static_cast<Ctx *>(ud)->res->shmFormatsBeforeSync.fetch_add(1);
                            },
                        };
                        wl_shm_add_listener(c->shm, &kShm, c);
                    } else if (std::strcmp(iface, "wl_output") == 0 && !c->out) {
                        c->out = static_cast<wl_output *>(
                            wl_registry_bind(r, name, &wl_output_interface, std::min<uint32_t>(ver, 4)));
                        static const wl_output_listener kOut = {
                            [](void *, wl_output *, int32_t, int32_t, int32_t, int32_t, int32_t, const char *, const char *, int32_t) {},
                            [](void *, wl_output *, uint32_t, int32_t, int32_t, int32_t) {},
                            [](void *ud, wl_output *) {
                                static_cast<Ctx *>(ud)->res->outputDoneBeforeSync.fetch_add(1);
                            },
                            [](void *, wl_output *, int32_t) {},
#ifdef WL_OUTPUT_NAME_SINCE_VERSION
                            [](void *, wl_output *, const char *) {},
                            [](void *, wl_output *, const char *) {},
#endif
                        };
                        wl_output_add_listener(c->out, &kOut, c);
                    }
#ifdef LUMA_HAS_WL_LINUX_DMABUF
                    else if (std::strcmp(iface, "zwp_linux_dmabuf_v1") == 0 && !c->dmabuf) {
                        c->dmabuf = static_cast<zwp_linux_dmabuf_v1 *>(
                            wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface, std::min<uint32_t>(ver, 4)));
                    }
#endif
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
                    else if (std::strcmp(iface, "wp_color_manager_v1") == 0 && !c->cm) {
                        c->cm = static_cast<wp_color_manager_v1 *>(
                            wl_registry_bind(r, name, &wp_color_manager_v1_interface, 1));
                        static const wp_color_manager_v1_listener kCm = {
                            [](void *, wp_color_manager_v1 *, uint32_t) {},
                            [](void *, wp_color_manager_v1 *, uint32_t) {},
                            [](void *, wp_color_manager_v1 *, uint32_t) {},
                            [](void *, wp_color_manager_v1 *, uint32_t) {},
                            [](void *ud, wp_color_manager_v1 *) {
                                static_cast<Ctx *>(ud)->res->cmDoneBeforeSync.fetch_add(1);
                            },
                        };
                        wp_color_manager_v1_add_listener(c->cm, &kCm, c);
                    }
#endif
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
                    else if (std::strcmp(iface, "wp_color_representation_manager_v1") == 0 && !c->cr) {
                        c->cr = static_cast<wp_color_representation_manager_v1 *>(
                            wl_registry_bind(r, name, &wp_color_representation_manager_v1_interface, 1));
                        static const wp_color_representation_manager_v1_listener kCr = {
                            [](void *, wp_color_representation_manager_v1 *, uint32_t) {},
                            [](void *, wp_color_representation_manager_v1 *, uint32_t, uint32_t) {},
                            [](void *ud, wp_color_representation_manager_v1 *) {
                                static_cast<Ctx *>(ud)->res->crDoneBeforeSync.fetch_add(1);
                            },
                        };
                        wp_color_representation_manager_v1_add_listener(c->cr, &kCr, c);
                    }
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
                    else if (std::strcmp(iface, "wp_presentation") == 0 && !c->pres) {
                        c->pres = static_cast<wp_presentation *>(
                            wl_registry_bind(r, name, &wp_presentation_interface, 1));
                        static const wp_presentation_listener kPres = {
                            [](void *ud, wp_presentation *, uint32_t) {
                                static_cast<Ctx *>(ud)->res->presClockBeforeSync.fetch_add(1);
                            },
                        };
                        wp_presentation_add_listener(c->pres, &kPres, c);
                    }
#endif
                },
                [](void *, wl_registry *, uint32_t) {},
            };
            wl_registry_add_listener(reg, &kReg, &ctx);

            // Roundtrip 1: deferred by server until initial host globals sync finishes.
            wl_display_roundtrip(dpy);
            // Roundtrip 2: deferred by server until all 6 bound globals finish initial host bursts!
            wl_display_roundtrip(dpy);

            // Now exercise dmabuf feedback + color-management surface feedback & image description info queries
            wl_surface *surf = ctx.comp ? wl_compositor_create_surface(ctx.comp) : nullptr;
#ifdef LUMA_HAS_WL_LINUX_DMABUF
            if (ctx.dmabuf) {
                ctx.dmabufFb = zwp_linux_dmabuf_v1_get_default_feedback(ctx.dmabuf);
                static const zwp_linux_dmabuf_feedback_v1_listener kFb = {
                    [](void *ud, zwp_linux_dmabuf_feedback_v1 *) {
                        static_cast<Ctx *>(ud)->res->dmabufFeedbackDoneBeforeSync.fetch_add(1);
                    },
                    [](void *, zwp_linux_dmabuf_feedback_v1 *, int32_t fd, uint32_t) {
                        if (fd >= 0) ::close(fd);
                    },
                    [](void *, zwp_linux_dmabuf_feedback_v1 *, wl_array *) {},
                    [](void *, zwp_linux_dmabuf_feedback_v1 *) {},
                    [](void *, zwp_linux_dmabuf_feedback_v1 *, wl_array *) {},
                    [](void *, zwp_linux_dmabuf_feedback_v1 *, wl_array *) {},
                    [](void *, zwp_linux_dmabuf_feedback_v1 *, uint32_t) {},
                };
                if (ctx.dmabufFb) zwp_linux_dmabuf_feedback_v1_add_listener(ctx.dmabufFb, &kFb, &ctx);
            }
#endif
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
            if (ctx.cm && surf) {
                ctx.cmFb = wp_color_manager_v1_get_surface_feedback(ctx.cm, surf);
                if (ctx.cmFb) {
                    ctx.imgDesc = wp_color_management_surface_feedback_v1_get_preferred(ctx.cmFb);
                    if (ctx.imgDesc) {
                        static const wp_image_description_v1_listener kDesc = {
                            [](void *, wp_image_description_v1 *, uint32_t, const char *) {},
                            [](void *ud, wp_image_description_v1 *desc, uint32_t) {
                                auto *c = static_cast<Ctx *>(ud);
                                c->imgInfo = wp_image_description_v1_get_information(desc);
                                if (c->imgInfo) {
                                    static const wp_image_description_info_v1_listener kInfo = {
                                        [](void *iud, wp_image_description_info_v1 *) {
                                            static_cast<Ctx *>(iud)->res->imgDescInfoDoneBeforeSync.fetch_add(1);
                                        },
                                        [](void *, wp_image_description_info_v1 *, int32_t fd, uint32_t) {
                                            if (fd >= 0) ::close(fd);
                                        },
                                        [](void *, wp_image_description_info_v1 *, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) {},
                                        [](void *, wp_image_description_info_v1 *, uint32_t) {},
                                        [](void *, wp_image_description_info_v1 *, uint32_t) {},
                                        [](void *, wp_image_description_info_v1 *, uint32_t) {},
                                        [](void *, wp_image_description_info_v1 *, uint32_t, uint32_t, uint32_t) {},
                                        [](void *, wp_image_description_info_v1 *, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) {},
                                        [](void *, wp_image_description_info_v1 *, uint32_t, uint32_t) {},
                                        [](void *, wp_image_description_info_v1 *, uint32_t) {},
                                        [](void *, wp_image_description_info_v1 *, uint32_t) {},
                                    };
                                    wp_image_description_info_v1_add_listener(c->imgInfo, &kInfo, c);
                                }
                            },
#ifdef WP_IMAGE_DESCRIPTION_V1_READY2_SINCE_VERSION
                            [](void *, wp_image_description_v1 *, uint32_t, uint32_t) {},
#endif
                        };
                        wp_image_description_v1_add_listener(ctx.imgDesc, &kDesc, &ctx);
                    }
                }
            }
#endif
            // Roundtrip 3: dmabuf feedback + imgDesc.ready (triggers get_information)
            wl_display_roundtrip(dpy);
            // Roundtrip 4: imgDescInfo.done
            wl_display_roundtrip(dpy);

#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
            if (ctx.imgInfo) wp_image_description_info_v1_destroy(ctx.imgInfo);
            if (ctx.imgDesc) wp_image_description_v1_destroy(ctx.imgDesc);
            if (ctx.cmFb) wp_color_management_surface_feedback_v1_destroy(ctx.cmFb);
            if (ctx.cm) wp_color_manager_v1_destroy(ctx.cm);
#endif
#ifdef LUMA_HAS_WL_LINUX_DMABUF
            if (ctx.dmabufFb) zwp_linux_dmabuf_feedback_v1_destroy(ctx.dmabufFb);
            if (ctx.dmabuf) zwp_linux_dmabuf_v1_destroy(ctx.dmabuf);
#endif
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
            if (ctx.cr) wp_color_representation_manager_v1_destroy(ctx.cr);
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
            if (ctx.pres) wp_presentation_destroy(ctx.pres);
#endif
            if (surf) wl_surface_destroy(surf);
            if (ctx.out) wl_output_destroy(ctx.out);
            if (ctx.shm) wl_shm_destroy(ctx.shm);
            if (ctx.comp) wl_compositor_destroy(ctx.comp);
            wl_registry_destroy(reg);
            wl_display_flush(dpy);
            wl_display_disconnect(dpy);
            results.finished.store(true);
        });

        const int ticksBeforeClient = heartbeatTicks;
        const auto clientDeadline = Clock::now() + std::chrono::milliseconds(3000);
        while (!results.finished.load() && Clock::now() < clientDeadline) {
            const auto s0 = Clock::now();
            QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
            const double dt = std::chrono::duration<double, std::milli>(Clock::now() - s0).count();
            maxEventLoopStallMs = std::max(maxEventLoopStallMs, dt);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        clientThread.join();
        heartbeat.stop();

        expect(results.finished.load(),
               "Mock Wayland client completed all forwarded global binds and feedback queries");
        expect(results.shmFormatsBeforeSync.load() >= 2,
               "wl_shm format burst arrived strictly before client wl_display.sync completion");
        expect(results.outputDoneBeforeSync.load() >= 1,
               "wl_output done burst arrived strictly before client wl_display.sync completion");
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
        expect(results.cmDoneBeforeSync.load() >= 1,
               "wp_color_manager_v1 capability burst arrived strictly before client wl_display.sync completion");
        expect(results.imgDescInfoDoneBeforeSync.load() >= 1,
               "wp_image_description_v1.get_information burst arrived strictly before client wl_display.sync completion");
#endif
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
        expect(results.crDoneBeforeSync.load() >= 1,
               "wp_color_representation_manager_v1 done arrived strictly before client wl_display.sync completion");
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
        expect(results.presClockBeforeSync.load() >= 1,
               "wp_presentation clock_id arrived strictly before client wl_display.sync completion");
#endif
#ifdef LUMA_HAS_WL_LINUX_DMABUF
        expect(results.dmabufFeedbackDoneBeforeSync.load() >= 1,
               "zwp_linux_dmabuf_v1.get_default_feedback burst arrived strictly before client wl_display.sync completion");
#endif
        expect(heartbeatTicks - ticksBeforeClient >= 3,
               "Qt event loop stayed unblocked (heartbeat ticks fired) while host global binds and feedback queries waited on delayed compositor");
        expect(maxEventLoopStallMs < 4.0,
               "Peak Qt GUI-thread event-loop stall remained below 4 ms under simulated 15 ms compositor latency");

        host.teardown();
    }

    wl_display_disconnect(hostDpy);
    server.stop();
}

void testPendingWaylandSyncTeardownStress() {
    auto countOpenFds = []() -> int {
        return static_cast<int>(
            QDir(QStringLiteral("/proc/self/fd")).entryList(QDir::NoDotAndDotDot | QDir::AllEntries).size());
    };

    DelayedWaylandServer server(/*delayMs=*/25);
    const int hostFd = server.start();
    expect(hostFd >= 0, "DelayedWaylandServer starts for pending-sync teardown stress test");
    if (hostFd < 0) return;

    wl_display *hostDpy = wl_display_connect_to_fd(hostFd);
    expect(hostDpy != nullptr, "Host wl_display connects for pending-sync teardown stress test");
    if (!hostDpy) {
        ::close(hostFd);
        server.stop();
        return;
    }

    // Warm up one cycle so lazy allocator FDs settle before checking FD invariance
    {
        WaylandDisplayAdapter warmAdapter;
        warmAdapter.connectExternalDisplay(hostDpy, nullptr);
    }
    const int baselineFds = countOpenFds();

    // 1. Repeatedly destroy WaylandDisplayAdapter while initial wl_display_sync chain is still pending
    for (int i = 0; i < 8; ++i) {
        auto adapter = std::make_unique<WaylandDisplayAdapter>();
        expect(adapter->connectExternalDisplay(hostDpy, nullptr),
               "WaylandDisplayAdapter starts async sync before immediate teardown");
        // Destroy immediately before the 25 ms delayed compositor can answer!
        adapter.reset();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
    }

    // 2. Repeatedly destroy WaylandSubsurfaceMpvHost while initial registry sync and bind/feedback
    //    host sync barriers + deferred client syncs are all in flight
    {
        WaylandDisplayAdapter adapter;
        adapter.connectExternalDisplay(hostDpy, nullptr);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
        while (!adapter.isInitialSyncComplete() && std::chrono::steady_clock::now() < deadline) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        expect(adapter.isInitialSyncComplete(),
               "WaylandDisplayAdapter completes init before host pending-sync teardown stress");

        for (int i = 0; i < 8; ++i) {
            auto host = std::make_unique<WaylandSubsurfaceMpvHost>(&adapter);
            expect(host->start(), "WaylandSubsurfaceMpvHost starts before pending-sync teardown");
            const int clientFd = host->takeClientSocketFd();
            if (i % 2 == 0) {
                // Case A: destroy host immediately while initial hostRegistry wl_display_sync is in flight
                if (clientFd >= 0) ::close(clientFd);
                host->teardown();
                host.reset();
            } else {
                // Case B: connect a client that pipelines binds + sync, pump briefly to enqueue
                // pending host barriers + deferred client sync, then destroy host mid-flight!
                std::thread cli([clientFd]() {
                    wl_display *dpy = wl_display_connect_to_fd(clientFd);
                    if (!dpy) {
                        ::close(clientFd);
                        return;
                    }
                    wl_registry *reg = wl_display_get_registry(dpy);
                    static const wl_registry_listener kReg = {
                        [](void *, wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
                            if (std::strcmp(iface, "wl_shm") == 0) {
                                auto *p = wl_registry_bind(r, name, &wl_shm_interface, 1);
                                if (p) wl_shm_destroy(static_cast<wl_shm *>(p));
                            } else if (std::strcmp(iface, "wl_output") == 0) {
                                auto *p = wl_registry_bind(r, name, &wl_output_interface, std::min<uint32_t>(ver, 4));
                                if (p) wl_output_destroy(static_cast<wl_output *>(p));
                            }
                        },
                        [](void *, wl_registry *, uint32_t) {},
                    };
                    wl_registry_add_listener(reg, &kReg, nullptr);
                    wl_display_roundtrip(dpy);
                    wl_registry_destroy(reg);
                    wl_display_disconnect(dpy);
                });
                QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
                host->teardown();
                host.reset();
                cli.join();
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
        }
    }

    // Drain any late compositor replies to verify cancelled wl_callbacks are safely ignored
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);

    const int afterFds = countOpenFds();
    expect(afterFds <= baselineFds,
           "Pending-sync teardown stress test leaks zero file descriptors");

    wl_display_disconnect(hostDpy);
    server.stop();
}
#endif

} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);

    testGpuDeviceIdentity();
    testCapabilityProbeAndJson();
    testDecodePolicyEngineAndQuirks();
    testColorPipelineController();
    testFramePacerAndShaders();
    testDisplayAndVulkanFacades();
    testAudioArbiterDspCamillaSyncAndInhibit();
    testShaderExtensionManifests();
    testPipelineDiagnosticsSchemaV1();
    testWaylandSubsurfaceMpvHost();
#if defined(Q_OS_UNIX) && defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER) && defined(LUMA_HAS_WL_XDG_SHELL)
    testAsyncWaylandSyncBarriersAndOrdering();
    testPendingWaylandSyncTeardownStress();
#endif

    std::cout << "[luma_bottom_layer_tests] passed=" << g_passed
              << " failed=" << g_failed << std::endl;
    return (g_failed == 0) ? 0 : 1;
}
