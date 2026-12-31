#include "core/HwDecRouter.hpp"
#include "gpu/GpuDeviceIdentity.hpp"
#include "gpu/VulkanTelemetry.hpp"
#include "platform/CapabilityProbe.hpp"
#include "video/DecodePolicyEngine.hpp"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <cstring>
#include <iostream>
#include <vector>
#include <vulkan/vulkan.h>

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

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a))
           | (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8)
           | (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16)
           | (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

using namespace luma;

CodecProfileEntry makeProfile(const QString &codec,
                              const QString &profileName,
                              uint32_t exactFormatMask,
                              uint32_t minW,
                              uint32_t minH,
                              uint32_t maxW,
                              uint32_t maxH,
                              uint32_t maxMb = 0) {
    CodecProfileEntry e;
    e.codec = codec;
    e.profileName = profileName;
    e.exactFormatMask = exactFormatMask;
    const uint32_t chromas[3] = {Chroma420, Chroma422, Chroma444};
    const int depths[3] = {8, 10, 12};
    for (uint32_t c : chromas) {
        for (int d : depths) {
            if (exactFormatMask & codecFormatCombinationBit(d, c)) {
                e.chromaMask |= c;
                e.bitDepthMask |= bitDepthToMask(d);
            }
        }
    }
    e.extent = {minW, minH, maxW, maxH, maxMb};
    return e;
}

void testExactPrecisionAndChromaHelpers() {
    // 1. Exact (chroma, bitDepth) pairing prevents Cartesian over-claiming
    CodecProfileEntry asymmetric = makeProfile(
        QStringLiteral("hevc"),
        QStringLiteral("hevc_asymmetric"),
        codecFormatCombinationBit(8, Chroma444) | codecFormatCombinationBit(10, Chroma420),
        64, 64, 4096, 2160);
    expect(asymmetric.supportsFormat(8, Chroma444) && asymmetric.supportsFormat(10, Chroma420),
           "Exact format mask admits explicitly probed (4:4:4, 8-bit) and (4:2:0, 10-bit)");
    expect(!asymmetric.supportsFormat(10, Chroma444) && !asymmetric.supportsFormat(8, Chroma420),
           "Exact format mask refuses Cartesian cross-pairs (4:4:4 10-bit and 4:2:0 8-bit)");
    expect(!asymmetric.supportsFormat(9, Chroma420) && !asymmetric.supportsFormat(12, Chroma420)
               && !asymmetric.supportsFormat(16, Chroma420),
           "Exact format mask refuses unprobed 9/12/16-bit depths");

    // 2. Legacy VulkanVideoCodecCaps booleans stay strict (1b0107e)
    VulkanVideoCodecCaps legacyVk;
    legacyVk.h264 = true;
    legacyVk.hevc10 = true;
    legacyVk.av1_10 = true;
    legacyVk.vp9_8 = true;
    expect(legacyVk.supports(QStringLiteral("hevc"), 10)
               && !legacyVk.supports(QStringLiteral("hevc"), 9)
               && !legacyVk.supports(QStringLiteral("hevc"), 12),
           "Legacy VulkanVideoCodecCaps booleans reject 9-bit and 12-bit");
    expect(!legacyVk.supportsProfile(QStringLiteral("hevc"), 10, Chroma422)
               && !legacyVk.supportsProfile(QStringLiteral("hevc"), 10, Chroma444),
           "Legacy VulkanVideoCodecCaps booleans never claim unprobed 4:2:2 or 4:4:4 chroma");

    // 3. Detailed VulkanVideoCodecDetail per-profile extents
    VulkanVideoCodecCaps vk;
    vk.hevc8 = true;
    vk.hevc10 = true;
    vk.hevcDetail.recordProfile(QStringLiteral("hevc"), QStringLiteral("vk_hevc_main10_420_10"),
                                10, Chroma420, {64, 64, 8192, 8192, 0});
    vk.hevcDetail.recordProfile(QStringLiteral("hevc"), QStringLiteral("vk_hevc_rext_444_10"),
                                10, Chroma444, {64, 64, 4096, 4096, 0});
    expect(vk.supportsProfile(QStringLiteral("hevc"), 10, Chroma420, 7680, 4320),
           "VulkanVideoCodecDetail admits 8K 4:2:0 10-bit when probed to 8192x8192");
    expect(vk.supportsProfile(QStringLiteral("hevc"), 10, Chroma444, 3840, 2160),
           "VulkanVideoCodecDetail admits 4K 4:4:4 10-bit when probed to 4096x4096");
    expect(!vk.supportsProfile(QStringLiteral("hevc"), 10, Chroma444, 7680, 4320),
           "VulkanVideoCodecDetail rejects 8K 4:4:4 10-bit when 4:4:4 profile is capped at 4096x4096");
    expect(!vk.supportsProfile(QStringLiteral("hevc"), 10, Chroma422, 1920, 1080),
           "VulkanVideoCodecDetail rejects unprobed 4:2:2 chroma");
    expect(!vk.supportsProfile(QStringLiteral("hevc"), 10, Chroma420, 32, 32),
           "VulkanVideoCodecDetail rejects stream smaller than minCodedExtent");

    // 4. Stream chroma inference from pixelFormat (MpvPlayerController path)
    VideoStreamSpec spec;
    spec.chroma = QStringLiteral("420");
    spec.pixelFormat = QStringLiteral("yuv422p10le");
    QString label;
    expect(DecodePolicyEngine::resolveStreamChroma(spec, &label) == Chroma422
               && label == QLatin1String("4:2:2"),
           "resolveStreamChroma infers 4:2:2 from yuv422p10le when chroma stays at default 420");
    spec.pixelFormat = QStringLiteral("yuv444p10le");
    expect(DecodePolicyEngine::resolveStreamChroma(spec, &label) == Chroma444
               && label == QLatin1String("4:4:4"),
           "resolveStreamChroma infers 4:4:4 from yuv444p10le when chroma stays at default 420");
    spec.chroma = QStringLiteral("4:1:1");
    spec.pixelFormat.clear();
    expect(DecodePolicyEngine::resolveStreamChroma(spec, &label) == ChromaNone,
           "resolveStreamChroma rejects unrecognized 4:1:1 chroma");

    // 5. Extent macroblock bound validation
    CodecExtentBounds mbBounds{48, 16, 4096, 4096, 36864};
    expect(mbBounds.admitsExtent(3840, 2160),
           "CodecExtentBounds admits 3840x2160 (32400 MBs <= 36864)");
    expect(!mbBounds.admitsExtent(4096, 4096),
           "CodecExtentBounds rejects 4096x4096 (65536 MBs > 36864)");
}

void testChromaAndExtentAdmissionRejection() {
    // 1. Vulkan Video + VA-API rejecting HEVC 4:2:2 10-bit & H.264 4:4:4 8-bit with explicit fallbackReason
    GpuCapabilities radv;
    radv.vendorId = 0x1002u;
    radv.driverIdName = QStringLiteral("radv");
    radv.vulkanVideo.h264 = true;
    radv.vulkanVideo.hevc10 = true;
    radv.vulkanVideo.h264Detail.recordProfile(QStringLiteral("h264"), QStringLiteral("vk_h264_high_420_8"),
                                              8, Chroma420, {64, 64, 4096, 2304, 0});
    radv.vulkanVideo.hevcDetail.recordProfile(QStringLiteral("hevc"), QStringLiteral("vk_hevc_main10_420_10"),
                                              10, Chroma420, {64, 64, 4096, 2160, 0});
    radv.vaapiAvailable = true;
    radv.vaapiProfiles = {QStringLiteral("H264High"), QStringLiteral("HEVCMain10")};
    radv.vaapiProfileDetails = {
        makeProfile(QStringLiteral("h264"), QStringLiteral("H264High"),
                    codecFormatCombinationBit(8, Chroma420), 64, 64, 4096, 2304),
        makeProfile(QStringLiteral("hevc"), QStringLiteral("HEVCMain10"),
                    codecFormatCombinationBit(8, Chroma420) | codecFormatCombinationBit(10, Chroma420),
                    64, 64, 4096, 2160),
    };

    DecodePolicyRequest req;
    req.hwdecEnabled = true;
    req.renderApi = RenderApiTarget::VulkanNative;
    req.stream.codec = QStringLiteral("hevc");
    req.stream.bitDepth = 10;
    req.stream.chroma = QStringLiteral("4:2:2");
    req.stream.width = 3840;
    req.stream.height = 2160;

    const DecodePlan hevc422 = DecodePolicyEngine::decide(radv, req);
    expect(hevc422.activeTier == DecodeTier::Tier3Software
               && hevc422.mpvHwdecOption == QLatin1String("no")
               && hevc422.rejectionCode == QLatin1String("unsupported_chroma")
               && hevc422.fallbackReason.contains(QStringLiteral("[unsupported_chroma]"))
               && hevc422.fallbackReason.contains(QStringLiteral("4:2:2")),
           "HEVC 4:2:2 10-bit is rejected cleanly with explicit unsupported_chroma fallbackReason");

    req.stream.codec = QStringLiteral("h264");
    req.stream.bitDepth = 8;
    req.stream.chroma = QStringLiteral("4:4:4");
    req.stream.width = 1920;
    req.stream.height = 1080;
    const DecodePlan h264_444 = DecodePolicyEngine::decide(radv, req);
    expect(h264_444.activeTier == DecodeTier::Tier3Software
               && h264_444.mpvHwdecOption == QLatin1String("no")
               && h264_444.rejectionCode == QLatin1String("unsupported_chroma")
               && h264_444.fallbackReason.contains(QStringLiteral("4:4:4")),
           "H.264 4:4:4 is rejected cleanly with explicit unsupported_chroma fallbackReason");

    // 2. Oversized 8K stream on 4K-capped decoder
    req.stream.codec = QStringLiteral("hevc");
    req.stream.bitDepth = 10;
    req.stream.chroma = QStringLiteral("4:2:0");
    req.stream.width = 7680;
    req.stream.height = 4320;
    const DecodePlan hevc8kRejected = DecodePolicyEngine::decide(radv, req);
    expect(hevc8kRejected.activeTier == DecodeTier::Tier3Software
               && hevc8kRejected.mpvHwdecOption == QLatin1String("no")
               && hevc8kRejected.rejectionCode == QLatin1String("exceeds_max_extent")
               && hevc8kRejected.fallbackReason.contains(QStringLiteral("[exceeds_max_extent]"))
               && hevc8kRejected.fallbackReason.contains(QStringLiteral("7680x4320"))
               && hevc8kRejected.fallbackReason.contains(QStringLiteral("4096x2160")),
           "8K HEVC on 4K-capped Vulkan/VA-API emits explicit exceeds_max_extent fallbackReason");

    // 3. Undersized stream below minCodedExtent
    req.stream.width = 32;
    req.stream.height = 32;
    const DecodePlan undersized = DecodePolicyEngine::decide(radv, req);
    expect(undersized.activeTier == DecodeTier::Tier3Software
               && undersized.rejectionCode == QLatin1String("below_min_extent"),
           "32x32 HEVC below 64x64 minCodedExtent emits explicit below_min_extent rejection");

    // 4. Backend handoff when Vulkan Video is 4K-capped but VA-API supports 8K
    radv.vaapiProfileDetails[1].extent.maxCodedWidth = 8192;
    radv.vaapiProfileDetails[1].extent.maxCodedHeight = 4320;
    req.stream.width = 7680;
    req.stream.height = 4320;
    const DecodePlan handoffVaapi = DecodePolicyEngine::decide(radv, req);
    expect(handoffVaapi.primaryBackend == QLatin1String("vaapi")
               && !handoffVaapi.mpvHwdecOption.contains(QStringLiteral("vulkan")),
           "8K HEVC bypasses 4K-capped Vulkan Video and cleanly selects 8K-capable VA-API");

    // 5. VA-API detailed profile with 4:2:2 10-bit capped at 4K + 4:2:0 10-bit up to 8K
    GpuCapabilities intel;
    intel.vendorId = 0x8086u;
    intel.driverIdName = QStringLiteral("anv");
    intel.vaapiAvailable = true;
    intel.vaapiProfiles = {QStringLiteral("HEVCMain10"), QStringLiteral("HEVCMain422_10")};
    intel.vaapiProfileDetails = {
        makeProfile(QStringLiteral("hevc"), QStringLiteral("HEVCMain10"),
                    codecFormatCombinationBit(8, Chroma420) | codecFormatCombinationBit(10, Chroma420),
                    64, 64, 8192, 8192),
        makeProfile(QStringLiteral("hevc"), QStringLiteral("HEVCMain422_10"),
                    codecFormatCombinationBit(8, Chroma422) | codecFormatCombinationBit(10, Chroma422),
                    64, 64, 4096, 4096),
    };
    req.renderApi = RenderApiTarget::OpenGlInterop;
    req.stream.codec = QStringLiteral("hevc");
    req.stream.bitDepth = 10;
    req.stream.chroma = QStringLiteral("4:2:0");
    req.stream.pixelFormat = QStringLiteral("yuv422p10le"); // MpvPlayerController style!
    req.stream.width = 3840;
    req.stream.height = 2160;
    expect(DecodePolicyEngine::decide(intel, req).primaryBackend == QLatin1String("vaapi"),
           "Intel VA-API with verified HEVCMain422_10 admits 4K yuv422p10le");
    req.stream.width = 7680;
    req.stream.height = 4320;
    const DecodePlan intel8k422 = DecodePolicyEngine::decide(intel, req);
    expect(intel8k422.activeTier == DecodeTier::Tier3Software
               && intel8k422.rejectionCode == QLatin1String("exceeds_max_extent"),
           "Intel VA-API rejects 8K 4:2:2 when HEVCMain422_10 is capped at 4096x4096");
    req.stream.pixelFormat = QStringLiteral("yuv420p10le");
    expect(DecodePolicyEngine::decide(intel, req).primaryBackend == QLatin1String("vaapi"),
           "Intel VA-API admits 8K 4:2:0 via 8K-capable HEVCMain10");
    req.stream.pixelFormat = QStringLiteral("yuv444p10le");
    req.stream.width = 1920;
    req.stream.height = 1080;
    expect(DecodePolicyEngine::decide(intel, req).rejectionCode == QLatin1String("unsupported_chroma"),
           "Intel VA-API rejects 1080p 4:4:4 when only 4:2:0 and 4:2:2 profiles exist");

    // 6. NVDEC structured cuvidGetDecoderCaps admission (Ada Lovelace / RTX 4060 matrix)
    GpuCapabilities nv;
    nv.vendorId = 0x10DEu;
    nv.driverIdName = QStringLiteral("nvidia_proprietary");
    nv.nvdecAvailable = true;
    nv.nvdecProfiles = {
        makeProfile(QStringLiteral("h264"), QStringLiteral("nvdec_h264_420_8"),
                    codecFormatCombinationBit(8, Chroma420), 48, 16, 4096, 4096, 65536),
        makeProfile(QStringLiteral("hevc"), QStringLiteral("nvdec_hevc_420_10"),
                    codecFormatCombinationBit(10, Chroma420), 144, 144, 8192, 8192, 262144),
        makeProfile(QStringLiteral("hevc"), QStringLiteral("nvdec_hevc_444_10"),
                    codecFormatCombinationBit(10, Chroma444), 144, 144, 8192, 8192, 262144),
        makeProfile(QStringLiteral("av1"), QStringLiteral("nvdec_av1_420_10"),
                    codecFormatCombinationBit(10, Chroma420), 128, 128, 8192, 8192, 262144),
    };

    DecodePolicyRequest nvReq;
    nvReq.hwdecEnabled = true;
    nvReq.renderApi = RenderApiTarget::OpenGlInterop;
    nvReq.stream.codec = QStringLiteral("hevc");
    nvReq.stream.bitDepth = 10;
    nvReq.stream.chroma = QStringLiteral("4:4:4");
    nvReq.stream.width = 7680;
    nvReq.stream.height = 4320;
    expect(DecodePolicyEngine::decide(nv, nvReq).primaryBackend == QLatin1String("nvdec"),
           "NVDEC with verified HEVC 4:4:4 10-bit 8K caps admits 8K HEVC 4:4:4");

    nvReq.stream.chroma = QStringLiteral("4:2:2");
    nvReq.stream.width = 3840;
    nvReq.stream.height = 2160;
    const DecodePlan nv422 = DecodePolicyEngine::decide(nv, nvReq);
    expect(nv422.activeTier == DecodeTier::Tier3Software
               && nv422.rejectionCode == QLatin1String("unsupported_chroma")
               && nv422.fallbackReason.contains(QStringLiteral("4:2:2")),
           "NVDEC without 4:2:2 caps rejects HEVC 4:2:2 10-bit with explicit fallbackReason");

    nvReq.stream.codec = QStringLiteral("h264");
    nvReq.stream.bitDepth = 8;
    nvReq.stream.chroma = QStringLiteral("4:2:0");
    nvReq.stream.width = 7680;
    nvReq.stream.height = 4320;
    const DecodePlan nvH264_8k = DecodePolicyEngine::decide(nv, nvReq);
    expect(nvH264_8k.activeTier == DecodeTier::Tier3Software
               && nvH264_8k.rejectionCode == QLatin1String("exceeds_max_extent"),
           "NVDEC rejects 8K H.264 on 4096x4096-capped H.264 decoder");

    // Copy-back filter path must also enforce NVDEC extent & chroma admission!
    nvReq.filterNeedsCpuFrames = true;
    expect(DecodePolicyEngine::decide(nv, nvReq).activeTier == DecodeTier::Tier3Software,
           "VapourSynth copy-back path enforces NVDEC extent admission rather than blindly emitting nvdec-copy");
    nvReq.stream.width = 1920;
    nvReq.stream.height = 1080;
    expect(DecodePolicyEngine::decide(nv, nvReq).primaryBackend == QLatin1String("nvdec-copy"),
           "VapourSynth copy-back path emits nvdec-copy when stream meets NVDEC caps");

    // Macroblock count bound enforcement
    nv.nvdecProfiles[0].extent.maxMacroblockCount = 36864;
    nvReq.filterNeedsCpuFrames = false;
    nvReq.stream.width = 4096;
    nvReq.stream.height = 4096;
    expect(DecodePolicyEngine::decide(nv, nvReq).rejectionCode == QLatin1String("exceeds_max_macroblocks"),
           "NVDEC enforces nMaxMBCount even when width/height individually <= nMaxWidth/nMaxHeight");

    // 7. V4L2 structured format builder & admission (ARM SoC stateless/M2M)
    V4l2RawFormatProbeInput webcamOrEncoder;
    webcamOrEncoder.deviceNode = QStringLiteral("/dev/video0");
    webcamOrEncoder.outputFormats = {{fourcc('N', 'V', '1', '2'), {64, 64, 1920, 1080, 0}}};
    webcamOrEncoder.captureFourccs = {fourcc('H', '2', '6', '4')};
    expect(CapabilityProbe::buildV4l2CodecProfiles(webcamOrEncoder).isEmpty(),
           "V4L2 parser rejects encoders/webcams (raw OUTPUT + compressed CAPTURE)");

    V4l2RawFormatProbeInput armSoc;
    armSoc.deviceNode = QStringLiteral("/dev/video10");
    armSoc.outputFormats = {
        {fourcc('S', '2', '6', '4'), {48, 48, 4096, 2304, 0}}, // H264_SLICE
        {fourcc('S', '2', '6', '5'), {64, 64, 7680, 4320, 0}}, // HEVC_SLICE
    };
    armSoc.captureFourccs = {
        fourcc('N', 'V', '1', '2'), // 8-bit 4:2:0
        fourcc('P', '0', '1', '0'), // 10-bit 4:2:0
    };
    const QVector<CodecProfileEntry> v4l2Caps = CapabilityProbe::buildV4l2CodecProfiles(armSoc);
    expect(v4l2Caps.size() == 2 && v4l2Caps[0].stateless && v4l2Caps[1].stateless,
           "V4L2 parser builds stateless H.264 & HEVC profiles from OUTPUT+CAPTURE formats");
    expect(v4l2Caps[0].supportsFormat(8, Chroma420) && !v4l2Caps[0].supportsFormat(10, Chroma420),
           "V4L2 node P010 capture format does not falsely admit Hi10P H.264");
    expect(v4l2Caps[1].supportsFormat(10, Chroma420) && !v4l2Caps[1].supportsFormat(12, Chroma420)
               && !v4l2Caps[1].supportsFormat(10, Chroma422),
           "V4L2 HEVC profile admits 8/10-bit 4:2:0 and rejects 12-bit & 4:2:2");

    GpuCapabilities armGpu;
    armGpu.driverIdName = QStringLiteral("turnip");
    armGpu.v4l2DecodeAvailable = true;
    armGpu.v4l2Profiles = v4l2Caps;
    DecodePolicyRequest armReq;
    armReq.hwdecEnabled = true;
    armReq.renderApi = RenderApiTarget::VulkanNative;
    armReq.stream.codec = QStringLiteral("hevc");
    armReq.stream.bitDepth = 10;
    armReq.stream.chroma = QStringLiteral("4:2:0");
    armReq.stream.width = 7680;
    armReq.stream.height = 4320;
    expect(DecodePolicyEngine::decide(armGpu, armReq).primaryBackend == QLatin1String("drm"),
           "ARM SoC V4L2 admits 8K HEVC 10-bit 4:2:0 within probed frame size bounds");

    armReq.stream.codec = QStringLiteral("h264");
    armReq.stream.bitDepth = 8;
    const DecodePlan armH264_8k = DecodePolicyEngine::decide(armGpu, armReq);
    expect(armH264_8k.activeTier == DecodeTier::Tier3Software
               && armH264_8k.rejectionCode == QLatin1String("exceeds_max_extent"),
           "ARM SoC V4L2 rejects 8K H.264 exceeding 4096x2304 V4L2 frame size bound");

    // 8. ARM SoC copy-back (VapourSynth / OpenGL fallback) uses v4l2request-copy for stateless V4L2 with strict extent enforcement
    DecodePolicyRequest armCopyReq = armReq;
    armCopyReq.filterNeedsCpuFrames = true;
    armCopyReq.stream.codec = QStringLiteral("hevc");
    armCopyReq.stream.bitDepth = 10;
    armCopyReq.stream.width = 3840;
    armCopyReq.stream.height = 2160;
    const DecodePlan armCopyOk = DecodePolicyEngine::decide(armGpu, armCopyReq);
    expect(armCopyOk.activeTier == DecodeTier::Tier2HwCopyBack
               && armCopyOk.primaryBackend == QLatin1String("v4l2request-copy"),
           "ARM SoC copy-back filter graph selects v4l2request-copy when stateless V4L2 admits stream");
    armCopyReq.stream.codec = QStringLiteral("h264");
    armCopyReq.stream.bitDepth = 8;
    armCopyReq.stream.width = 7680;
    armCopyReq.stream.height = 4320;
    expect(DecodePolicyEngine::decide(armGpu, armCopyReq).rejectionCode == QLatin1String("exceeds_max_extent"),
           "ARM SoC copy-back filter graph rejects oversized 8K H.264 exceeding V4L2 frame size bound");

    // 9. Intel VVC quirk only marked applied when VA-API actually admits VVCMain10
    GpuCapabilities intelNoVvc = intel;
    DecodePolicyRequest vvcReq;
    vvcReq.hwdecEnabled = true;
    vvcReq.renderApi = RenderApiTarget::VulkanNative;
    vvcReq.stream.codec = QStringLiteral("vvc");
    vvcReq.stream.bitDepth = 10;
    vvcReq.stream.chroma = QStringLiteral("4:2:0");
    vvcReq.stream.width = 3840;
    vvcReq.stream.height = 2160;
    const DecodePlan vvcRejected = DecodePolicyEngine::decide(intelNoVvc, vvcReq);
    expect(vvcRejected.activeTier == DecodeTier::Tier3Software
               && !vvcRejected.quirkApplied && vvcRejected.quirkId.isEmpty(),
           "Rejected Intel VVC fallback does not claim intel-vvc-vaapi quirk was applied");

    // 10. HwDecRouter::routeForCapabilities delegates strict rejection cleanly
    const DecodePlan routed = HwDecRouter::routeForCapabilities(armGpu, armReq);
    expect(routed.activeTier == DecodeTier::Tier3Software
               && routed.rejectionCode == QLatin1String("exceeds_max_extent"),
           "HwDecRouter::routeForCapabilities preserves strict extent rejection");
}

void testWatchdogDemotionAndCrossProfileIsolation() {
    GpuCapabilities radv;
    radv.vendorId = 0x1002u;
    radv.driverIdName = QStringLiteral("radv");
    radv.vulkanVideo.hevc8 = true;
    radv.vulkanVideo.hevc10 = true;
    radv.vulkanVideo.av1_10 = true;
    radv.vulkanVideo.hevcDetail.recordProfile(QStringLiteral("hevc"), QStringLiteral("vk_hevc_420_8"),
                                              8, Chroma420, {64, 64, 8192, 4320, 0});
    radv.vulkanVideo.hevcDetail.recordProfile(QStringLiteral("hevc"), QStringLiteral("vk_hevc_420_10"),
                                              10, Chroma420, {64, 64, 8192, 4320, 0});
    radv.vulkanVideo.hevcDetail.recordProfile(QStringLiteral("hevc"), QStringLiteral("vk_hevc_444_10"),
                                              10, Chroma444, {64, 64, 8192, 4320, 0});
    radv.vulkanVideo.av1Detail.recordProfile(QStringLiteral("av1"), QStringLiteral("vk_av1_420_10"),
                                             10, Chroma420, {64, 64, 8192, 4320, 0});
    radv.vaapiAvailable = true;
    radv.vaapiProfileDetails = {
        makeProfile(QStringLiteral("hevc"), QStringLiteral("HEVCMain10"),
                    codecFormatCombinationBit(8, Chroma420) | codecFormatCombinationBit(10, Chroma420),
                    64, 64, 8192, 4320),
        makeProfile(QStringLiteral("hevc"), QStringLiteral("HEVCMain444_10"),
                    codecFormatCombinationBit(10, Chroma444),
                    64, 64, 8192, 4320),
        makeProfile(QStringLiteral("av1"), QStringLiteral("AV1Profile0"),
                    codecFormatCombinationBit(10, Chroma420),
                    64, 64, 8192, 4320),
    };

    DecodeFallbackWatchdog watchdog;
    DecodePolicyRequest req8k;
    req8k.hwdecEnabled = true;
    req8k.renderApi = RenderApiTarget::VulkanNative;
    req8k.stream.codec = QStringLiteral("hevc");
    req8k.stream.bitDepth = 10;
    req8k.stream.chroma = QStringLiteral("4:2:0");
    req8k.stream.width = 7680;
    req8k.stream.height = 4320;

    const QString expectedScope = QStringLiteral("radv|hevc|10|4:2:0|8k");
    const DecodePlan p0 = watchdog.selectForStream(radv, req8k);
    expect(p0.activeTier == DecodeTier::Tier0ZeroCopySameApi
               && p0.primaryBackend == QLatin1String("vulkan")
               && p0.failureScope == expectedScope,
           "Watchdog starts 8K HEVC 10-bit 4:2:0 at Tier 0 vulkan with structured 5-tuple scope");

    // Stepwise mid-stream demotion Tier 0 -> Tier 1 -> Tier 2 -> Tier 3
    const DecodePlan p1 = watchdog.demoteOnFailure(radv, req8k, p0.primaryBackend, QStringLiteral("vk_midstream_reset"));
    expect(p1.activeTier == DecodeTier::Tier1ZeroCopyAlt && p1.primaryBackend == QLatin1String("vaapi"),
           "Watchdog demotes Tier 0 vulkan -> Tier 1 vaapi");
    const DecodePlan p2 = watchdog.demoteOnFailure(radv, req8k, p1.primaryBackend, QStringLiteral("vaapi_dmabuf_oom"));
    expect(p2.activeTier == DecodeTier::Tier2HwCopyBack && p2.primaryBackend == QLatin1String("vulkan-copy"),
           "Watchdog demotes Tier 1 vaapi -> Tier 2 vulkan-copy");
    const DecodePlan p3 = watchdog.demoteOnFailure(radv, req8k, p2.primaryBackend, QStringLiteral("vk_copy_err"));
    expect(p3.activeTier == DecodeTier::Tier2HwCopyBack && p3.primaryBackend == QLatin1String("vaapi-copy"),
           "Watchdog demotes Tier 2 vulkan-copy -> Tier 2 vaapi-copy");
    const DecodePlan p4 = watchdog.demoteOnFailure(radv, req8k, p3.primaryBackend, QStringLiteral("vaapi_copy_err"));
    expect(p4.activeTier == DecodeTier::Tier3Software
               && p4.mpvHwdecOption == QLatin1String("no")
               && p4.rejectionCode == QLatin1String("watchdog_exhausted")
               && p4.fallbackReason.contains(expectedScope),
           "Watchdog cleanly exhausts to Tier 3 SW with failureScope recorded in fallbackReason");

    // Structured demotion history evidence
    const QVector<DecodeFallbackEvent> hist = watchdog.demotionHistoryForScope(expectedScope);
    expect(hist.size() == 4
               && hist.first().fromTier == 0 && hist.first().toTier == 1
               && hist.last().toTier == 3
               && hist.last().failureScope == expectedScope
               && hist.last().resolutionTier == QLatin1String("8k")
               && hist.last().chromaSubsampling == QLatin1String("4:2:0")
               && hist.last().bitDepth == 10,
           "Watchdog records complete structured demotion history for scope");

    const QJsonObject stateJson = watchdog.watchdogStateJson();
    expect(stateJson.value(QStringLiteral("eventCount")).toInt() == 4
               && stateJson.value(QStringLiteral("activeFailedScopes")).toArray().size() == 4
               && watchdog.failedBackendsForStream(radv, req8k.stream).size() == 4,
           "Watchdog exposes activeFailedScopes and event ledger JSON");

    // Cross-profile isolation across ALL 5 scope dimensions (subsequent files stay healthy!)
    DecodePolicyRequest req4k = req8k;
    req4k.stream.width = 3840;
    req4k.stream.height = 2160;
    expect(watchdog.selectForStream(radv, req4k).primaryBackend == QLatin1String("vulkan"),
           "8K failure does NOT poison healthy 4K stream of same codec/depth/chroma");

    DecodePolicyRequest req444 = req8k;
    req444.stream.chroma = QStringLiteral("4:4:4");
    expect(watchdog.selectForStream(radv, req444).primaryBackend == QLatin1String("vulkan"),
           "4:2:0 failure does NOT poison healthy 4:4:4 profile at same resolution");

    DecodePolicyRequest req8bit = req8k;
    req8bit.stream.bitDepth = 8;
    expect(watchdog.selectForStream(radv, req8bit).primaryBackend == QLatin1String("vulkan"),
           "10-bit failure does NOT poison healthy 8-bit profile");

    DecodePolicyRequest reqAv1 = req8k;
    reqAv1.stream.codec = QStringLiteral("av1");
    expect(watchdog.selectForStream(radv, reqAv1).primaryBackend == QLatin1String("vulkan"),
           "HEVC failure does NOT poison healthy AV1 profile");

    GpuCapabilities intel = radv;
    intel.vendorId = 0x8086u;
    intel.driverIdName = QStringLiteral("anv");
    expect(watchdog.selectForStream(intel, req8k).primaryBackend == QLatin1String("vulkan"),
           "RADV driver failure does NOT poison healthy Intel ANV driver on hybrid host");

    // Re-selecting the failed 8K scope still remembers it is demoted
    expect(watchdog.selectForStream(radv, req8k).activeTier == DecodeTier::Tier3Software,
           "Previously exhausted 8K scope remains demoted until cleared");

    // Scoped reset restores only the cleared scope
    watchdog.demoteOnFailure(radv, req4k, QStringLiteral("vulkan"), QStringLiteral("transient_4k"));
    watchdog.clearFailuresForScope(expectedScope);
    expect(watchdog.selectForStream(radv, req8k).primaryBackend == QLatin1String("vulkan"),
           "clearFailuresForScope restores cleared 8K scope back to Tier 0");
    expect(watchdog.selectForStream(radv, req4k).primaryBackend == QLatin1String("vaapi"),
           "clearFailuresForScope leaves other failed scopes intact");
}

void testAuthoritativeGpuIdentity() {
    const QByteArray zeroUuid(16, '\0');
    QByteArray uuidA(16, '\0');
    uuidA[0] = 0x11;
    uuidA[15] = 0xAA;
    QByteArray uuidB = uuidA;
    uuidB[15] = 0xBB;

    expect(!CapabilityProbe::isNonZeroUuid(QByteArray())
               && !CapabilityProbe::isNonZeroUuid(QByteArray("short"))
               && !CapabilityProbe::isNonZeroUuid(zeroUuid),
           "isNonZeroUuid rejects empty, short, and all-zero UUIDs");
    expect(CapabilityProbe::isNonZeroUuid(uuidA),
           "isNonZeroUuid accepts non-zero 16-byte UUIDs");

    GpuCapabilities gpuA;
    gpuA.vulkanDevice = QStringLiteral("Identical GPU Model");
    gpuA.vendorId = 0x10DEu;
    gpuA.deviceId = 0x28A0u;
    gpuA.deviceUuid = uuidA;
    gpuA.drmRenderMajor = 226;
    gpuA.drmRenderMinor = 128;

    GpuCapabilities gpuB = gpuA;
    gpuB.deviceUuid = uuidB;
    expect(matchGpuDeviceIdentity(gpuA.deviceIdentity(), gpuB.deviceIdentity())
               == GpuIdentityMatch::Conflicting,
           "Two identical GPUs with distinct UUIDs are Conflicting (never name-matched)");

    GpuCapabilities gpuZeroA;
    gpuZeroA.vulkanDevice = QStringLiteral("Identical GPU Model");
    gpuZeroA.deviceUuid = zeroUuid;
    GpuCapabilities gpuZeroB = gpuZeroA;
    expect(matchGpuDeviceIdentity(gpuZeroA.deviceIdentity(), gpuZeroB.deviceIdentity())
               == GpuIdentityMatch::Unverified,
           "All-zero UUIDs cannot establish identity even on identical model names");

    // Authoritative NVDEC UUID matching (968e90d):
    // non-matching, all-zero, and malformed UUIDs MUST be rejected without probing CUDA device 0
    QVector<CodecProfileEntry> bogusNvdec;
    QByteArray bogusUuid(16, static_cast<char>(0x5A));
    expect(!CapabilityProbe::probeNvdecCaps(bogusUuid, &bogusNvdec) && bogusNvdec.isEmpty(),
           "probeNvdecCaps rejects non-matching authoritative UUID without falling back to GPU 0");
    expect(!CapabilityProbe::probeNvdecCaps(zeroUuid, &bogusNvdec) && bogusNvdec.isEmpty(),
           "probeNvdecCaps rejects explicit all-zero UUID without falling back to CUDA device 0");
    expect(!CapabilityProbe::probeNvdecCaps(QByteArray("bad-uuid"), &bogusNvdec) && bogusNvdec.isEmpty(),
           "probeNvdecCaps rejects malformed non-empty UUID without falling back to CUDA device 0");
}

void testLiveLocalHostHardwareProbe() {
    const QVector<GpuCapabilities> gpus = CapabilityProbe::probeAllGpus();
    std::cout << "=== Live Host GPU Probe (" << gpus.size() << " Vulkan device(s)) ===" << std::endl;

    bool sawNvidia = false;
    bool sawIntel = false;

    for (const GpuCapabilities &g : gpus) {
        std::cout << "GPU: " << g.vulkanDevice.toStdString()
                  << " | type=" << g.vulkanDeviceType.toStdString()
                  << " | vendor=0x" << std::hex << g.vendorId
                  << " device=0x" << g.deviceId << std::dec
                  << " | driver=" << g.driverIdName.toStdString()
                  << " (" << g.driverVersion.toStdString() << ")"
                  << " | uuid=" << g.deviceUuidHex().toStdString()
                  << " | renderNode=" << g.renderNode.toStdString() << std::endl;
        std::cout << "  VulkanVideo codecs=" << g.vulkanVideo.toCodecList().join(',').toStdString()
                  << " | H264=" << g.vulkanVideo.h264Detail.maxCodedWidth << "x" << g.vulkanVideo.h264Detail.maxCodedHeight
                  << " chroma=[" << chromaMaskToStrings(g.vulkanVideo.h264Detail.chromaMask).join(',').toStdString() << "]"
                  << " | HEVC=" << g.vulkanVideo.hevcDetail.maxCodedWidth << "x" << g.vulkanVideo.hevcDetail.maxCodedHeight
                  << " chroma=[" << chromaMaskToStrings(g.vulkanVideo.hevcDetail.chromaMask).join(',').toStdString() << "]"
                  << " | AV1=" << g.vulkanVideo.av1Detail.maxCodedWidth << "x" << g.vulkanVideo.av1Detail.maxCodedHeight
                  << " chroma=[" << chromaMaskToStrings(g.vulkanVideo.av1Detail.chromaMask).join(',').toStdString() << "]"
                  << " | VP9=" << g.vulkanVideo.vp9Detail.maxCodedWidth << "x" << g.vulkanVideo.vp9Detail.maxCodedHeight
                  << std::endl;
        std::cout << "  VA-API avail=" << g.vaapiAvailable
                  << " driver='" << g.vaapiDriver.toStdString() << "'"
                  << " profiles=" << g.vaapiProfiles.size()
                  << " detailed=" << g.vaapiProfileDetails.size() << std::endl;
        for (const auto &vp : g.vaapiProfileDetails) {
            std::cout << "    [VA] " << vp.profileName.toStdString()
                      << " (" << vp.codec.toStdString() << ")"
                      << " chroma=[" << chromaMaskToStrings(vp.chromaMask).join(',').toStdString() << "]"
                      << " depth=[";
            const auto ds = bitDepthMaskToList(vp.bitDepthMask);
            for (qsizetype i = 0; i < ds.size(); ++i) std::cout << (i ? "," : "") << ds[i];
            std::cout << "] extent=" << vp.extent.minCodedWidth << "x" << vp.extent.minCodedHeight
                      << ".." << vp.extent.maxCodedWidth << "x" << vp.extent.maxCodedHeight << std::endl;
        }
        std::cout << "  NVDEC avail=" << g.nvdecAvailable
                  << " detailed=" << g.nvdecProfiles.size() << std::endl;
        for (const auto &np : g.nvdecProfiles) {
            std::cout << "    [NVDEC] " << np.profileName.toStdString()
                      << " chroma=[" << chromaMaskToStrings(np.chromaMask).join(',').toStdString() << "]"
                      << " depth=[";
            const auto ds = bitDepthMaskToList(np.bitDepthMask);
            for (qsizetype i = 0; i < ds.size(); ++i) std::cout << (i ? "," : "") << ds[i];
            std::cout << "] extent=" << np.extent.minCodedWidth << "x" << np.extent.minCodedHeight
                      << ".." << np.extent.maxCodedWidth << "x" << np.extent.maxCodedHeight
                      << " maxMB=" << np.extent.maxMacroblockCount << std::endl;
        }
        std::cout << "  V4L2 avail=" << g.v4l2DecodeAvailable
                  << " profiles=" << g.v4l2Profiles.size() << std::endl;

        const QJsonObject j = g.toJson();
        expect(j.contains(QStringLiteral("vulkanVideoDetails"))
                   && j.contains(QStringLiteral("vaapiProfileDetails"))
                   && j.contains(QStringLiteral("nvdecProfiles"))
                   && j.contains(QStringLiteral("v4l2Profiles")),
               "Live GpuCapabilities::toJson exposes all structured codec detail arrays");

        if (!g.isSoftwareRasterizer && g.vendorId == 0x10DEu
            && g.driverIdName == QLatin1String("nvidia_proprietary")) {
            sawNvidia = true;
            expect(CapabilityProbe::isNonZeroUuid(g.deviceUuid),
                   "Live NVIDIA GPU exposes a non-zero authoritative Vulkan device UUID");
            const GpuCapabilities targeted = CapabilityProbe::probeGpu(g.vendorId, g.deviceId, g.deviceUuid);
            expect(targeted.deviceUuid == g.deviceUuid,
                   "probeGpu with authoritative NVIDIA UUID selects exact NVIDIA GPU");

            if (g.nvdecAvailable) {
                expect(!g.nvdecProfiles.isEmpty(),
                       "Live NVIDIA NVDEC probe returns concrete cuvidGetDecoderCaps profiles");
                DecodePolicyRequest r;
                r.hwdecEnabled = true;
                r.renderApi = RenderApiTarget::OpenGlInterop;
                r.stream.codec = QStringLiteral("hevc");
                r.stream.bitDepth = 10;
                r.stream.chroma = QStringLiteral("4:2:0");
                r.stream.width = 3840;
                r.stream.height = 2160;
                expect(DecodePolicyEngine::decide(g, r).primaryBackend == QLatin1String("nvdec"),
                       "Live NVIDIA GPU admits 4K HEVC 10-bit 4:2:0 via NVDEC");

                r.stream.width = 32768;
                r.stream.height = 18432;
                expect(DecodePolicyEngine::decide(g, r).rejectionCode == QLatin1String("exceeds_max_extent"),
                       "Live NVIDIA GPU rejects 32K oversized HEVC via real cuvidGetDecoderCaps max extent");
            }
        }

        if (!g.isSoftwareRasterizer && g.vendorId == 0x8086u) {
            sawIntel = true;
            expect(CapabilityProbe::isNonZeroUuid(g.deviceUuid),
                   "Live Intel GPU exposes a non-zero authoritative Vulkan device UUID");
            const GpuCapabilities targeted = CapabilityProbe::probeGpu(g.vendorId, g.deviceId, g.deviceUuid);
            expect(targeted.deviceUuid == g.deviceUuid && targeted.vendorId == 0x8086u,
                   "probeGpu with authoritative Intel UUID selects Intel GPU (not discrete GPU)");
            expect(!targeted.nvdecAvailable && targeted.nvdecProfiles.isEmpty(),
                   "Intel GPU never claims NVIDIA NVDEC capabilities");

            if (g.vaapiAvailable) {
                expect(!g.vaapiDriver.isEmpty() && !g.vaapiProfiles.isEmpty() && !g.vaapiProfileDetails.isEmpty(),
                       "Live Intel VA-API probe returns driver string, profiles, and detailed RT/extent caps");
                expect(!g.vaapiDriver.contains(QStringLiteral("NVDEC"), Qt::CaseInsensitive)
                           && !g.vaapiDriver.contains(QStringLiteral("nvidia"), Qt::CaseInsensitive),
                       "Live Intel VA-API probe resolves Intel's own VA-API driver even if LIBVA_DRIVER_NAME=nvidia is set");
                bool anyHasMaxExtent = false;
                for (const auto &vp : g.vaapiProfileDetails) {
                    expect(vp.exactFormatMask != 0u,
                           "Every live Intel VA-API detailed profile has non-zero exactFormatMask");
                    if (vp.extent.maxCodedWidth >= 1920 && vp.extent.maxCodedHeight >= 1080) {
                        anyHasMaxExtent = true;
                    }
                }
                expect(anyHasMaxExtent,
                       "Live Intel VA-API vaQuerySurfaceAttributes returns real max coded extents");
            }
        }
    }

    // Verify VulkanTelemetry switches cleanly between real GPUs without cross-contamination
    VulkanTelemetry telemetry(nullptr);
    telemetry.ensureInitialized();
    const QVariantMap snap = telemetry.snapshot();
    expect(snap.contains(QStringLiteral("vulkanVideoDetails"))
               && snap.contains(QStringLiteral("vaapiProfileDetails"))
               && snap.contains(QStringLiteral("nvdecProfiles"))
               && snap.contains(QStringLiteral("v4l2Profiles")),
           "VulkanTelemetry::snapshot exposes all extended decode capability fields");

    if (sawNvidia && sawIntel) {
        const GpuCapabilities nvGpu = CapabilityProbe::probeGpu(0x10DEu);
        const GpuCapabilities intelGpu = CapabilityProbe::probeGpu(0x8086u);

        // First pin RTX 4060 by authoritative UUID, then switch to Intel UHD WITHOUT a UUID
        // (OpenGL RHI / Qt 6.7 fallback path): stale RTX 4060 UUID MUST be cleared!
        telemetry.syncActiveSceneGraphDevice(nvGpu.vendorId, nvGpu.deviceId,
                                             nvGpu.vulkanDevice, nvGpu.deviceUuid);
        expect(telemetry.isNvidiaPrimary() && telemetry.gpuCapabilities().deviceUuid == nvGpu.deviceUuid,
               "VulkanTelemetry pins RTX 4060 by authoritative UUID");

        telemetry.syncActiveSceneGraphDevice(intelGpu.vendorId, intelGpu.deviceId,
                                             intelGpu.vulkanDevice, QByteArray());
        expect(telemetry.isIntelPrimary() && telemetry.gpuCapabilities().vendorId == 0x8086u
                   && !telemetry.gpuCapabilities().nvdecAvailable,
               "VulkanTelemetry switches from UUID-pinned RTX 4060 to Intel UHD when switching with empty UUID");

        // Also test switching back to RTX 4060 with UUID, then Intel UHD with explicit all-zero UUID
        telemetry.syncActiveSceneGraphDevice(nvGpu.vendorId, nvGpu.deviceId,
                                             nvGpu.vulkanDevice, nvGpu.deviceUuid);
        telemetry.syncActiveSceneGraphDevice(intelGpu.vendorId, intelGpu.deviceId,
                                             intelGpu.vulkanDevice, QByteArray(16, '\0'));
        expect(telemetry.isIntelPrimary() && telemetry.gpuCapabilities().vendorId == 0x8086u
                   && !telemetry.gpuCapabilities().nvdecAvailable,
               "VulkanTelemetry clears stale RTX 4060 UUID when switching to Intel UHD with all-zero UUID");

        // Finally confirm explicit authoritative UUID switch to Intel UHD works cleanly
        telemetry.syncActiveSceneGraphDevice(intelGpu.vendorId, intelGpu.deviceId,
                                             intelGpu.vulkanDevice, intelGpu.deviceUuid);
        expect(telemetry.isIntelPrimary() && telemetry.gpuCapabilities().deviceUuid == intelGpu.deviceUuid
                   && !telemetry.gpuCapabilities().nvdecAvailable,
               "VulkanTelemetry switches cleanly from RTX 4060 to Intel UHD by authoritative UUID");
    }

    // Verify live V4L2 probe runs cleanly without crashing (and webcams are never misclassified as decoders)
    QVector<CodecProfileEntry> liveV4l2;
    const bool hasV4l2 = CapabilityProbe::probeV4l2Decoders(&liveV4l2);
    expect(hasV4l2 == !liveV4l2.isEmpty(),
           "probeV4l2Decoders boolean return matches populated profile list invariant");
}

void testSharedVulkanInstanceAndDeferredProbes() {
    uint32_t loaderApi = VK_API_VERSION_1_2;
    if (auto enumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
            vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"))) {
        enumVer(&loaderApi);
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "LumaCinemaTest";
    appInfo.apiVersion = loaderApi;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &appInfo;

    VkInstance sharedInst = VK_NULL_HANDLE;
    const bool createdShared =
        (vkCreateInstance(&ci, nullptr, &sharedInst) == VK_SUCCESS && sharedInst != VK_NULL_HANDLE);

    if (createdShared) {
        const uint64_t capBefore = CapabilityProbe::vulkanInstanceCreateCount();
        GpuCapabilities borrowedCaps = CapabilityProbe::probeGpu(
            0, 0, QByteArray(),
            QStringLiteral("vulkan"), QStringLiteral("unified_scenegraph"),
            sharedInst, nullptr, /*includeExternalCodecProbes=*/false);
        expect(CapabilityProbe::vulkanInstanceCreateCount() == capBefore,
               "CapabilityProbe::probeGpu with borrowed VkInstance creates zero additional VkInstances");

        uint32_t devCount = 0;
        vkEnumeratePhysicalDevices(sharedInst, &devCount, nullptr);
        if (devCount > 0) {
            std::vector<VkPhysicalDevice> devs(devCount);
            vkEnumeratePhysicalDevices(sharedInst, &devCount, devs.data());
            GpuCapabilities directCaps = CapabilityProbe::probeGpu(
                0, 0, QByteArray(),
                QStringLiteral("vulkan"), QStringLiteral("unified_scenegraph"),
                sharedInst, devs[0], /*includeExternalCodecProbes=*/false);
            expect(CapabilityProbe::vulkanInstanceCreateCount() == capBefore,
                   "CapabilityProbe::probeGpu with borrowed VkInstance+VkPhysicalDevice creates zero VkInstances");
            expect(!directCaps.vulkanDevice.isEmpty() && directCaps.vulkanDevice != QLatin1String("none"),
                   "CapabilityProbe::probeGpu with borrowed VkPhysicalDevice populates device metadata");

            CapabilityProbe::probeExternalCodecCaps(directCaps);
            expect(CapabilityProbe::vulkanInstanceCreateCount() == capBefore,
                   "CapabilityProbe::probeExternalCodecCaps creates zero VkInstances");
        }

        // Adopt sharedInst into VulkanTelemetry and verify zero additional VkInstance creations
        const uint64_t telBefore = VulkanTelemetry::vulkanInstanceCreateCount();
        {
            VulkanTelemetry adopted(nullptr);
            adopted.adoptVulkanInstance(sharedInst);
            sharedInst = VK_NULL_HANDLE; // ownership transferred
            adopted.ensureInitialized();
            adopted.refresh();
            adopted.waitForPendingProbes(5000);
            expect(adopted.initialized(), "Adopted VulkanTelemetry initializes cleanly");
            expect(CapabilityProbe::vulkanInstanceCreateCount() == capBefore,
                   "Adopted VulkanTelemetry triggers zero CapabilityProbe VkInstance creations");
            expect(VulkanTelemetry::vulkanInstanceCreateCount() == telBefore,
                   "Adopted VulkanTelemetry creates zero additional VkInstances");
            adopted.shutdownWorker();
            adopted.shutdownWorker(); // idempotent
        }
        (void)borrowedCaps;
    }

    // Standalone VulkanTelemetry must create at most 1 VkInstance across init + refresh + scene-graph switch
    const uint64_t capStandaloneBefore = CapabilityProbe::vulkanInstanceCreateCount();
    const uint64_t telStandaloneBefore = VulkanTelemetry::vulkanInstanceCreateCount();
    {
        VulkanTelemetry standalone(nullptr);
        standalone.ensureInitialized();
        standalone.refresh();
        standalone.syncActiveSceneGraphDevice(0x10DEu, 0, QStringLiteral("Synthetic Switch"), QByteArray());
        standalone.waitForPendingProbes(5000);
        expect(CapabilityProbe::vulkanInstanceCreateCount() == capStandaloneBefore,
               "Standalone VulkanTelemetry never triggers throwaway CapabilityProbe VkInstance creation");
        expect(VulkanTelemetry::vulkanInstanceCreateCount() <= telStandaloneBefore + 1,
               "Standalone VulkanTelemetry creates at most one VkInstance across init, refresh, and device sync");
        standalone.shutdownWorker();
    }
}

void testV4l2StatelessAndStatefulRouting() {
    // 1. All 6 stateless V4L2 fourccs (S264, S265, VP8F, VP9F, AV1F, MG2S) route to drm + v4l2request + v4l2request-copy
    V4l2RawFormatProbeInput statelessDev;
    statelessDev.deviceNode = QStringLiteral("/dev/video10");
    statelessDev.outputFormats = {
        {fourcc('S', '2', '6', '4'), {48, 48, 4096, 2304, 0}},
        {fourcc('S', '2', '6', '5'), {64, 64, 7680, 4320, 0}},
        {fourcc('V', 'P', '8', 'F'), {48, 48, 1920, 1080, 0}},
        {fourcc('V', 'P', '9', 'F'), {64, 64, 4096, 2160, 0}},
        {fourcc('A', 'V', '1', 'F'), {64, 64, 4096, 2160, 0}},
        {fourcc('M', 'G', '2', 'S'), {48, 48, 1920, 1080, 0}},
    };
    statelessDev.captureFourccs = {
        fourcc('N', 'V', '1', '2'),
        fourcc('P', '0', '1', '0'),
    };
    const QVector<CodecProfileEntry> statelessProfiles = CapabilityProbe::buildV4l2CodecProfiles(statelessDev);
    expect(statelessProfiles.size() == 6,
           "V4L2 builder emits profiles for all 6 stateless fourccs (S264/S265/VP8F/VP9F/AV1F/MG2S)");
    for (const auto &p : statelessProfiles) {
        expect(p.stateless, "Every probed stateless V4L2 fourcc sets entry.stateless = true");
    }

    struct CodecCase {
        const char *codec;
        int bitDepth;
        int width;
        int height;
    };
    const CodecCase allCodecs[] = {
        {"h264", 8, 1920, 1080},
        {"hevc", 10, 3840, 2160},
        {"vp8", 8, 1280, 720},
        {"vp9", 10, 3840, 2160},
        {"av1", 10, 3840, 2160},
        {"mpeg2", 8, 1920, 1080},
    };
    const QStringList armDrivers = {QStringLiteral("v3dv"), QStringLiteral("panvk"), QStringLiteral("turnip")};

    for (const QString &driver : armDrivers) {
        GpuCapabilities gpu;
        gpu.driverIdName = driver;
        gpu.v4l2DecodeAvailable = true;
        gpu.v4l2Profiles = statelessProfiles;

        for (const auto &tc : allCodecs) {
            DecodePolicyRequest req;
            req.hwdecEnabled = true;
            req.renderApi = RenderApiTarget::VulkanNative;
            req.stream.codec = QString::fromLatin1(tc.codec);
            req.stream.bitDepth = tc.bitDepth;
            req.stream.chroma = QStringLiteral("4:2:0");
            req.stream.width = tc.width;
            req.stream.height = tc.height;

            const DecodePlan zc = DecodePolicyEngine::decide(gpu, req);
            expect(zc.primaryBackend == QLatin1String("drm")
                       && zc.candidateChain == QStringList({QStringLiteral("drm"),
                                                            QStringLiteral("v4l2request"),
                                                            QStringLiteral("v4l2request-copy"),
                                                            QStringLiteral("software")})
                       && zc.mpvHwdecOption == QLatin1String("drm,v4l2request,v4l2request-copy"),
                   "ARM SoC stateless V4L2 zero-copy prefers drm, v4l2request, v4l2request-copy");

            DecodePolicyRequest cpuFilterReq = req;
            cpuFilterReq.filterNeedsCpuFrames = true;
            const DecodePlan cbFilter = DecodePolicyEngine::decide(gpu, cpuFilterReq);
            expect(cbFilter.activeTier == DecodeTier::Tier2HwCopyBack
                       && cbFilter.primaryBackend == QLatin1String("v4l2request-copy")
                       && cbFilter.candidateChain == QStringList({QStringLiteral("v4l2request-copy"),
                                                                  QStringLiteral("software")})
                       && cbFilter.mpvHwdecOption == QLatin1String("v4l2request-copy"),
                   "ARM SoC stateless V4L2 copy-back (CPU filter) selects v4l2request-copy");

            DecodePolicyRequest glFallbackReq = req;
            glFallbackReq.renderApi = RenderApiTarget::OpenGlFallback;
            const DecodePlan cbGl = DecodePolicyEngine::decide(gpu, glFallbackReq);
            expect(cbGl.activeTier == DecodeTier::Tier2HwCopyBack
                       && cbGl.primaryBackend == QLatin1String("v4l2request-copy")
                       && cbGl.candidateChain == QStringList({QStringLiteral("v4l2request-copy"),
                                                              QStringLiteral("software")})
                       && cbGl.mpvHwdecOption == QLatin1String("v4l2request-copy"),
                   "ARM SoC stateless V4L2 copy-back (OpenGL fallback) selects v4l2request-copy");
        }
    }

    // 2. All 6 stateful V4L2 fourccs (H264, HEVC, VP80, VP90, AV01, MPG2) preserve v4l2m2m / v4l2m2m-copy
    V4l2RawFormatProbeInput statefulDev;
    statefulDev.deviceNode = QStringLiteral("/dev/video11");
    statefulDev.outputFormats = {
        {fourcc('H', '2', '6', '4'), {48, 48, 4096, 2304, 0}},
        {fourcc('H', 'E', 'V', 'C'), {64, 64, 7680, 4320, 0}},
        {fourcc('V', 'P', '8', '0'), {48, 48, 1920, 1080, 0}},
        {fourcc('V', 'P', '9', '0'), {64, 64, 4096, 2160, 0}},
        {fourcc('A', 'V', '0', '1'), {64, 64, 4096, 2160, 0}},
        {fourcc('M', 'P', 'G', '2'), {48, 48, 1920, 1080, 0}},
    };
    statefulDev.captureFourccs = {
        fourcc('N', 'V', '1', '2'),
        fourcc('P', '0', '1', '0'),
    };
    const QVector<CodecProfileEntry> statefulProfiles = CapabilityProbe::buildV4l2CodecProfiles(statefulDev);
    expect(statefulProfiles.size() == 6,
           "V4L2 builder emits profiles for all 6 stateful fourccs (H264/HEVC/VP80/VP90/AV01/MPG2)");
    for (const auto &p : statefulProfiles) {
        expect(!p.stateless, "Every probed stateful V4L2 fourcc sets entry.stateless = false");
    }

    GpuCapabilities statefulGpu;
    statefulGpu.driverIdName = QStringLiteral("turnip");
    statefulGpu.v4l2DecodeAvailable = true;
    statefulGpu.v4l2Profiles = statefulProfiles;

    for (const auto &tc : allCodecs) {
        DecodePolicyRequest req;
        req.hwdecEnabled = true;
        req.renderApi = RenderApiTarget::VulkanNative;
        req.stream.codec = QString::fromLatin1(tc.codec);
        req.stream.bitDepth = tc.bitDepth;
        req.stream.chroma = QStringLiteral("4:2:0");
        req.stream.width = tc.width;
        req.stream.height = tc.height;

        const DecodePlan zc = DecodePolicyEngine::decide(statefulGpu, req);
        expect(zc.primaryBackend == QLatin1String("drm")
                   && zc.candidateChain == QStringList({QStringLiteral("drm"),
                                                        QStringLiteral("v4l2m2m"),
                                                        QStringLiteral("v4l2m2m-copy"),
                                                        QStringLiteral("software")})
                   && zc.mpvHwdecOption == QLatin1String("drm,v4l2m2m,v4l2m2m-copy"),
               "ARM SoC stateful V4L2 zero-copy preserves drm, v4l2m2m, v4l2m2m-copy");

        req.filterNeedsCpuFrames = true;
        const DecodePlan cb = DecodePolicyEngine::decide(statefulGpu, req);
        expect(cb.activeTier == DecodeTier::Tier2HwCopyBack
                   && cb.primaryBackend == QLatin1String("v4l2m2m-copy")
                   && cb.candidateChain == QStringList({QStringLiteral("v4l2m2m-copy"),
                                                        QStringLiteral("software")})
                   && cb.mpvHwdecOption == QLatin1String("v4l2m2m-copy"),
               "ARM SoC stateful V4L2 copy-back preserves v4l2m2m-copy");
    }

    // 3. Legacy boolean-only V4L2 probing (empty v4l2Profiles) preserves v4l2m2m / v4l2m2m-copy
    GpuCapabilities legacyArm;
    legacyArm.driverIdName = QStringLiteral("panvk");
    legacyArm.v4l2DecodeAvailable = true;
    DecodePolicyRequest legacyReq;
    legacyReq.hwdecEnabled = true;
    legacyReq.renderApi = RenderApiTarget::VulkanNative;
    legacyReq.stream.codec = QStringLiteral("hevc");
    legacyReq.stream.bitDepth = 10;
    legacyReq.stream.chroma = QStringLiteral("4:2:0");
    legacyReq.stream.width = 3840;
    legacyReq.stream.height = 2160;
    const DecodePlan legacyZc = DecodePolicyEngine::decide(legacyArm, legacyReq);
    expect(legacyZc.candidateChain == QStringList({QStringLiteral("drm"),
                                                   QStringLiteral("v4l2m2m"),
                                                   QStringLiteral("v4l2m2m-copy"),
                                                   QStringLiteral("software")}),
           "Legacy boolean-only V4L2 zero-copy preserves drm, v4l2m2m, v4l2m2m-copy");
    legacyReq.filterNeedsCpuFrames = true;
    expect(DecodePolicyEngine::decide(legacyArm, legacyReq).primaryBackend == QLatin1String("v4l2m2m-copy"),
           "Legacy boolean-only V4L2 copy-back preserves v4l2m2m-copy");

    // 4. Mixed device: separate nodes with stateless HEVC (/dev/video10) and stateful H.264 (/dev/video11)
    V4l2RawFormatProbeInput mixedStatelessNode;
    mixedStatelessNode.deviceNode = QStringLiteral("/dev/video10");
    mixedStatelessNode.outputFormats = {{fourcc('S', '2', '6', '5'), {64, 64, 4096, 2160, 0}}};
    mixedStatelessNode.captureFourccs = {fourcc('N', 'V', '1', '2'), fourcc('P', '0', '1', '0')};

    V4l2RawFormatProbeInput mixedStatefulNode;
    mixedStatefulNode.deviceNode = QStringLiteral("/dev/video11");
    mixedStatefulNode.outputFormats = {{fourcc('H', '2', '6', '4'), {48, 48, 4096, 2160, 0}}};
    mixedStatefulNode.captureFourccs = {fourcc('N', 'V', '1', '2')};

    GpuCapabilities mixedGpu;
    mixedGpu.driverIdName = QStringLiteral("panvk");
    mixedGpu.v4l2DecodeAvailable = true;
    mixedGpu.v4l2Profiles = CapabilityProbe::buildV4l2CodecProfiles(mixedStatelessNode);
    mixedGpu.v4l2Profiles.append(CapabilityProbe::buildV4l2CodecProfiles(mixedStatefulNode));

    DecodePolicyRequest mixedHevcReq;
    mixedHevcReq.hwdecEnabled = true;
    mixedHevcReq.renderApi = RenderApiTarget::VulkanNative;
    mixedHevcReq.stream.codec = QStringLiteral("hevc");
    mixedHevcReq.stream.bitDepth = 10;
    mixedHevcReq.stream.chroma = QStringLiteral("4:2:0");
    mixedHevcReq.stream.width = 3840;
    mixedHevcReq.stream.height = 2160;
    expect(DecodePolicyEngine::decide(mixedGpu, mixedHevcReq).candidateChain
               == QStringList({QStringLiteral("drm"),
                               QStringLiteral("v4l2request"),
                               QStringLiteral("v4l2request-copy"),
                               QStringLiteral("software")}),
           "Mixed device routes stateless HEVC node to v4l2request");
    mixedHevcReq.filterNeedsCpuFrames = true;
    expect(DecodePolicyEngine::decide(mixedGpu, mixedHevcReq).primaryBackend == QLatin1String("v4l2request-copy"),
           "Mixed device routes stateless HEVC copy-back to v4l2request-copy");

    DecodePolicyRequest mixedH264Req;
    mixedH264Req.hwdecEnabled = true;
    mixedH264Req.renderApi = RenderApiTarget::VulkanNative;
    mixedH264Req.stream.codec = QStringLiteral("h264");
    mixedH264Req.stream.bitDepth = 8;
    mixedH264Req.stream.chroma = QStringLiteral("4:2:0");
    mixedH264Req.stream.width = 1920;
    mixedH264Req.stream.height = 1080;
    expect(DecodePolicyEngine::decide(mixedGpu, mixedH264Req).candidateChain
               == QStringList({QStringLiteral("drm"),
                               QStringLiteral("v4l2m2m"),
                               QStringLiteral("v4l2m2m-copy"),
                               QStringLiteral("software")}),
           "Mixed device routes stateful H.264 node to v4l2m2m");
    mixedH264Req.filterNeedsCpuFrames = true;
    expect(DecodePolicyEngine::decide(mixedGpu, mixedH264Req).primaryBackend == QLatin1String("v4l2m2m-copy"),
           "Mixed device routes stateful H.264 copy-back to v4l2m2m-copy");

    // 5. Mixed same-codec device with distinct extents: stateless 1080p + stateful 4K
    V4l2RawFormatProbeInput sameCodecMixed;
    sameCodecMixed.deviceNode = QStringLiteral("/dev/video12");
    sameCodecMixed.outputFormats = {
        {fourcc('S', '2', '6', '4'), {48, 48, 1920, 1080, 0}}, // stateless up to 1080p
        {fourcc('H', '2', '6', '4'), {48, 48, 4096, 2160, 0}}, // stateful up to 4K
    };
    sameCodecMixed.captureFourccs = {fourcc('N', 'V', '1', '2')};

    GpuCapabilities sameCodecGpu;
    sameCodecGpu.driverIdName = QStringLiteral("v3dv");
    sameCodecGpu.v4l2DecodeAvailable = true;
    sameCodecGpu.v4l2Profiles = CapabilityProbe::buildV4l2CodecProfiles(sameCodecMixed);

    DecodePolicyRequest req1080 = mixedH264Req;
    req1080.filterNeedsCpuFrames = false;
    req1080.stream.width = 1920;
    req1080.stream.height = 1080;
    expect(DecodePolicyEngine::decide(sameCodecGpu, req1080).candidateChain
               == QStringList({QStringLiteral("drm"),
                               QStringLiteral("v4l2request"),
                               QStringLiteral("v4l2request-copy"),
                               QStringLiteral("software")}),
           "Mixed same-codec device prefers stateless v4l2request when stateless profile admits 1080p");

    DecodePolicyRequest req4k = req1080;
    req4k.stream.width = 3840;
    req4k.stream.height = 2160;
    expect(DecodePolicyEngine::decide(sameCodecGpu, req4k).candidateChain
               == QStringList({QStringLiteral("drm"),
                               QStringLiteral("v4l2m2m"),
                               QStringLiteral("v4l2m2m-copy"),
                               QStringLiteral("software")}),
           "Mixed same-codec device falls back to stateful v4l2m2m when only stateful profile admits 4K");
    req4k.filterNeedsCpuFrames = true;
    expect(DecodePolicyEngine::decide(sameCodecGpu, req4k).primaryBackend == QLatin1String("v4l2m2m-copy"),
           "Mixed same-codec device selects v4l2m2m-copy when only stateful profile admits 4K");

    // 6. Watchdog stepwise demotion on stateless ARM SoC: drm -> v4l2request -> v4l2request-copy -> software
    GpuCapabilities rpi5;
    rpi5.driverIdName = QStringLiteral("v3dv");
    rpi5.v4l2DecodeAvailable = true;
    rpi5.v4l2Profiles = statelessProfiles;

    DecodeFallbackWatchdog watchdog;
    DecodePolicyRequest wdReq;
    wdReq.hwdecEnabled = true;
    wdReq.renderApi = RenderApiTarget::OpenGlInterop;
    wdReq.stream.codec = QStringLiteral("hevc");
    wdReq.stream.bitDepth = 10;
    wdReq.stream.chroma = QStringLiteral("4:2:0");
    wdReq.stream.width = 3840;
    wdReq.stream.height = 2160;

    const DecodePlan s0 = watchdog.selectForStream(rpi5, wdReq);
    expect(s0.activeTier == DecodeTier::Tier0ZeroCopySameApi && s0.primaryBackend == QLatin1String("drm"),
           "Stateless ARM SoC watchdog starts at Tier 0 drm");
    const DecodePlan s1 = watchdog.demoteOnFailure(rpi5, wdReq, s0.primaryBackend, QStringLiteral("drm_import_err"));
    expect(s1.activeTier == DecodeTier::Tier0ZeroCopySameApi && s1.primaryBackend == QLatin1String("v4l2request"),
           "Stateless ARM SoC watchdog demotes drm -> v4l2request");
    const DecodePlan s2 = watchdog.demoteOnFailure(rpi5, wdReq, s1.primaryBackend, QStringLiteral("v4l2req_err"));
    expect(s2.activeTier == DecodeTier::Tier2HwCopyBack && s2.primaryBackend == QLatin1String("v4l2request-copy"),
           "Stateless ARM SoC watchdog demotes v4l2request -> Tier 2 v4l2request-copy");
    const DecodePlan s3 = watchdog.demoteOnFailure(rpi5, wdReq, s2.primaryBackend, QStringLiteral("v4l2req_copy_err"));
    expect(s3.activeTier == DecodeTier::Tier3Software && s3.mpvHwdecOption == QLatin1String("no"),
           "Stateless ARM SoC watchdog exhausts cleanly to Tier 3 software");
}

} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);

    testExactPrecisionAndChromaHelpers();
    testChromaAndExtentAdmissionRejection();
    testV4l2StatelessAndStatefulRouting();
    testWatchdogDemotionAndCrossProfileIsolation();
    testAuthoritativeGpuIdentity();
    testLiveLocalHostHardwareProbe();
    testSharedVulkanInstanceAndDeferredProbes();

    std::cout << "decode_probe_tests: " << g_passed << " passed, " << g_failed << " failed." << std::endl;
    return g_failed == 0 ? 0 : 1;
}
