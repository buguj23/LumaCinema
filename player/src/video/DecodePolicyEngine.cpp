#include "video/DecodePolicyEngine.hpp"

#include <QDateTime>

namespace luma {

namespace {

QString canonicalCodec(const QString &raw) {
    const QString c = raw.trimmed().toLower();
    if (c.contains(QStringLiteral("h264")) || c.contains(QStringLiteral("avc"))) return QStringLiteral("h264");
    if (c.contains(QStringLiteral("hevc")) || c.contains(QStringLiteral("h265"))) return QStringLiteral("hevc");
    if (c.contains(QStringLiteral("av1"))) return QStringLiteral("av1");
    if (c.contains(QStringLiteral("vp9"))) return QStringLiteral("vp9");
    if (c.contains(QStringLiteral("vvc")) || c.contains(QStringLiteral("h266"))) return QStringLiteral("vvc");
    if (c.contains(QStringLiteral("vp8"))) return QStringLiteral("vp8");
    return c;
}

bool vaapiSupportsCodec(const QStringList &profiles, const QString &codec, int bitDepth) {
    if (profiles.isEmpty()) return false;
    const bool is10 = bitDepth >= 10;
    if (codec == QLatin1String("h264")) {
        if (is10) return profiles.contains(QStringLiteral("H264High10"));
        return profiles.contains(QStringLiteral("H264High"))
               || profiles.contains(QStringLiteral("H264Main"))
               || profiles.contains(QStringLiteral("H264ConstrainedBaseline"));
    }
    if (codec == QLatin1String("hevc")) {
        if (bitDepth >= 12) return profiles.contains(QStringLiteral("HEVCMain12"));
        if (is10) return profiles.contains(QStringLiteral("HEVCMain10"));
        return profiles.contains(QStringLiteral("HEVCMain")) || profiles.contains(QStringLiteral("HEVCMain10"));
    }
    if (codec == QLatin1String("av1")) {
        return profiles.contains(QStringLiteral("AV1Profile0"))
               || profiles.contains(QStringLiteral("AV1Profile1"))
               || profiles.contains(QStringLiteral("AV1Profile2"));
    }
    if (codec == QLatin1String("vp9")) {
        if (is10) return profiles.contains(QStringLiteral("VP9Profile2")) || profiles.contains(QStringLiteral("VP9Profile3"));
        return profiles.contains(QStringLiteral("VP9Profile0")) || profiles.contains(QStringLiteral("VP9Profile2"));
    }
    if (codec == QLatin1String("vvc")) {
        return profiles.contains(QStringLiteral("VVCMain10"))
               || profiles.contains(QStringLiteral("VVCMultilayerMain10"));
    }
    return false;
}

DecodeTier tierOfBackend(const QString &backend, RenderApiTarget api) {
    if (backend == QLatin1String("no") || backend == QLatin1String("software")) {
        return DecodeTier::Tier3Software;
    }
    if (backend.endsWith(QLatin1String("-copy")) || backend == QLatin1String("auto-copy-safe")) {
        return DecodeTier::Tier2HwCopyBack;
    }
    if (api == RenderApiTarget::VulkanNative) {
        if (backend == QLatin1String("vulkan")) return DecodeTier::Tier0ZeroCopySameApi;
        return DecodeTier::Tier1ZeroCopyAlt;
    }
    if (backend == QLatin1String("vaapi") || backend == QLatin1String("nvdec")
        || backend == QLatin1String("drm") || backend == QLatin1String("v4l2m2m")) {
        return DecodeTier::Tier0ZeroCopySameApi;
    }
    return DecodeTier::Tier1ZeroCopyAlt;
}

} // namespace

QJsonObject DecodeFallbackEvent::toJson() const {
    return QJsonObject{
        {QStringLiteral("fromTier"), fromTier},
        {QStringLiteral("toTier"), toTier},
        {QStringLiteral("fromBackend"), fromBackend},
        {QStringLiteral("toBackend"), toBackend},
        {QStringLiteral("codec"), codec},
        {QStringLiteral("reason"), reason},
        {QStringLiteral("timestampMs"), static_cast<qint64>(timestampMs)},
    };
}

QString DecodePolicyEngine::failureKey(const QString &driverId,
                                       const QString &codec,
                                       int bitDepth,
                                       const QString &backend) {
    return QStringLiteral("%1|%2|%3|%4")
        .arg(driverId.toLower(), canonicalCodec(codec))
        .arg(bitDepth >= 10 ? 10 : 8)
        .arg(backend.toLower());
}

DecodePlan DecodePolicyEngine::plan(const GpuCapabilities &gpu,
                                    const DecodePolicyRequest &req,
                                    const QSet<QString> &failedBackends) {
    DecodePlan out;
    const QString codec = canonicalCodec(req.stream.codec);
    const int bitDepth = std::max(8, req.stream.bitDepth);
    const QString drv = gpu.driverIdName.toLower();
    const bool isNvidia = (gpu.vendorId == 0x10DEu) || (drv == QLatin1String("nvidia_proprietary"));
    const bool isNvk = (drv == QLatin1String("nvk"));
    const bool isRadv = (drv == QLatin1String("radv"));
    const bool isIntel = (gpu.vendorId == 0x8086u) || (drv == QLatin1String("anv")) || (drv == QLatin1String("hasvk"));
    const bool isArmSoc = (drv == QLatin1String("turnip") || drv == QLatin1String("panvk")
                           || drv == QLatin1String("v3dv"));

    if (!req.hwdecEnabled) {
        out.requestedTier = DecodeTier::Tier3Software;
        out.activeTier = DecodeTier::Tier3Software;
        out.mpvHwdecOption = QStringLiteral("no");
        out.primaryBackend = QStringLiteral("software");
        out.candidateChain = {QStringLiteral("software")};
        out.reason = QStringLiteral("Software decode explicitly selected by user");
        return out;
    }

    // Quirk: Software rasterizer (lavapipe / llvmpipe / Asahi M3 / headless CI) -> clean SW decode
    if (gpu.isSoftwareRasterizer || req.renderApi == RenderApiTarget::Software) {
        out.requestedTier = DecodeTier::Tier3Software;
        out.activeTier = DecodeTier::Tier3Software;
        out.mpvHwdecOption = QStringLiteral("no");
        out.primaryBackend = QStringLiteral("software");
        out.candidateChain = {QStringLiteral("software")};
        out.quirkApplied = true;
        out.quirkId = QStringLiteral("software-rasterizer-sw");
        out.reason = QStringLiteral("Software rasterizer detected (%1); routed cleanly to bounded CPU decode").arg(drv);
        return out;
    }

    // Quirk: Qt OpenGL QRhi fallback corrupts NVIDIA NVDEC/CUDA interop surfaces
    if (req.renderApi == RenderApiTarget::OpenGlFallback && isNvidia) {
        out.requestedTier = DecodeTier::Tier3Software;
        out.activeTier = DecodeTier::Tier3Software;
        out.mpvHwdecOption = QStringLiteral("no");
        out.primaryBackend = QStringLiteral("software");
        out.candidateChain = {QStringLiteral("software")};
        out.quirkApplied = true;
        out.quirkId = QStringLiteral("nvidia-gl-rhi-fallback");
        out.reason = QStringLiteral("NVIDIA under OpenGL QRhi fallback: NVDEC disabled to avoid surface corruption");
        return out;
    }

    // Quirk: H.264 10-bit (Hi10P) has no mainstream desktop HW decoder unless VA-API reports H264High10
    if (codec == QLatin1String("h264") && bitDepth >= 10
        && !vaapiSupportsCodec(gpu.vaapiProfiles, codec, bitDepth)) {
        out.requestedTier = DecodeTier::Tier3Software;
        out.activeTier = DecodeTier::Tier3Software;
        out.mpvHwdecOption = QStringLiteral("no");
        out.primaryBackend = QStringLiteral("software");
        out.candidateChain = {QStringLiteral("software")};
        out.quirkApplied = true;
        out.quirkId = QStringLiteral("hi10p-h264-sw");
        out.reason = QStringLiteral("H.264 10-bit (Hi10P) lacks HW decode profile; routed directly to SW decode");
        return out;
    }

    const bool vkCodecOk = codec.isEmpty()
                               ? (gpu.vulkanVideo.h264 || gpu.vulkanVideo.hevc8 || gpu.vulkanVideo.av1_8)
                               : gpu.vulkanVideo.supports(codec, bitDepth);
    const bool vaCodecOk = gpu.vaapiAvailable
                           && (codec.isEmpty() || vaapiSupportsCodec(gpu.vaapiProfiles, codec, bitDepth));

    QStringList rawCandidates;
    auto pushUnique = [&](const QString &b) {
        if (!b.isEmpty() && !rawCandidates.contains(b)) {
            rawCandidates.append(b);
        }
    };

    // CPU filter graph (VapourSynth MVTools/RIFE/NVOF) or OpenGL fallback requires copy-back hwdec
    if (req.filterNeedsCpuFrames || req.renderApi == RenderApiTarget::OpenGlFallback) {
        out.requestedTier = DecodeTier::Tier2HwCopyBack;
        if (isNvidia && gpu.nvdecAvailable) {
            pushUnique(QStringLiteral("nvdec-copy"));
        } else if (isNvk) {
            if (codec == QLatin1String("h264") && bitDepth == 8 && gpu.vulkanVideo.h264) {
                pushUnique(QStringLiteral("vulkan-copy"));
            }
        } else {
            if (vaCodecOk) pushUnique(QStringLiteral("vaapi-copy"));
            if (vkCodecOk) pushUnique(QStringLiteral("vulkan-copy"));
            if (!isNvidia && !vaCodecOk && gpu.vaapiAvailable && codec.isEmpty()) {
                pushUnique(QStringLiteral("vaapi-copy"));
            }
        }
        out.reason = req.filterNeedsCpuFrames
                         ? QStringLiteral("CPU filter graph active (VapourSynth): copy-back HW decode required")
                         : QStringLiteral("OpenGL RHI fallback: safe copy-back HW decode");
    } else if (isNvk) {
        // Quirk: Mesa NVK 26.3 exposes initial H.264 Vulkan Video only; demote HEVC/AV1/VP9 cleanly to SW
        out.quirkApplied = true;
        out.quirkId = QStringLiteral("nvk-h264-only");
        if (codec == QLatin1String("h264") && bitDepth == 8 && gpu.vulkanVideo.h264
            && req.renderApi == RenderApiTarget::VulkanNative) {
            pushUnique(QStringLiteral("vulkan"));
            pushUnique(QStringLiteral("vulkan-copy"));
            out.reason = QStringLiteral("Mesa NVK verified H.264 Vulkan Video decode");
        } else {
            out.reason = QStringLiteral("Mesa NVK lacks %1 %2-bit HW decode; falling back to SW decode")
                             .arg(codec.isEmpty() ? QStringLiteral("stream") : codec.toUpper())
                             .arg(bitDepth);
        }
    } else if (isNvidia) {
        // NVIDIA: never depend on community nvidia-vaapi-driver; use NVDEC and verified Vulkan Video
        if (req.renderApi == RenderApiTarget::VulkanNative) {
            if (codec == QLatin1String("h264")) {
                out.quirkApplied = true;
                out.quirkId = QStringLiteral("nvidia-vk-h264");
                pushUnique(QStringLiteral("nvdec"));
                pushUnique(QStringLiteral("nvdec-copy"));
                out.reason = QStringLiteral("NVIDIA H.264 routed to NVDEC (avoids Linux Vulkan Video H.264 artifacts)");
            } else if (vkCodecOk) {
                pushUnique(QStringLiteral("vulkan"));
                if (gpu.nvdecAvailable) {
                    pushUnique(QStringLiteral("nvdec"));
                    pushUnique(QStringLiteral("nvdec-copy"));
                }
                out.reason = QStringLiteral("NVIDIA verified Vulkan Video Tier 0 with NVDEC fallback");
            } else if (gpu.nvdecAvailable) {
                pushUnique(QStringLiteral("nvdec"));
                pushUnique(QStringLiteral("nvdec-copy"));
                out.reason = QStringLiteral("NVIDIA NVDEC zero-copy decode");
            }
        } else {
            // OpenGL interop path: CUDA->GL (`nvdec`) is true same-API zero-copy!
            if (gpu.nvdecAvailable || gpu.vendorId == 0x10DEu) {
                pushUnique(QStringLiteral("nvdec"));
                pushUnique(QStringLiteral("nvdec-copy"));
                out.reason = QStringLiteral("NVIDIA NVDEC/CUDA zero-copy OpenGL interop");
            }
        }
    } else if (isArmSoc) {
        // ARM SoCs (Qualcomm Turnip / Mali PanVK / RPi5 V3DV): V4L2-stateless / DRM PRIME DMABUF first!
        if (gpu.v4l2DecodeAvailable) {
            pushUnique(QStringLiteral("drm"));
            pushUnique(QStringLiteral("v4l2m2m"));
            pushUnique(QStringLiteral("v4l2m2m-copy"));
            out.reason = QStringLiteral("ARM SoC V4L2-stateless / DRM DMABUF zero-copy decode");
        }
        if (vkCodecOk && req.renderApi == RenderApiTarget::VulkanNative) {
            pushUnique(QStringLiteral("vulkan"));
        }
    } else if (isIntel && codec == QLatin1String("vvc")) {
        // Quirk: Intel Xe2/Xe3 VVC (H.266) HW decode is VA-API iHD only (no Vulkan Video VVC yet)
        out.quirkApplied = true;
        out.quirkId = QStringLiteral("intel-vvc-vaapi");
        if (vaCodecOk) {
            pushUnique(QStringLiteral("vaapi"));
            pushUnique(QStringLiteral("vaapi-copy"));
            out.reason = QStringLiteral("Intel VVC (H.266) routed to verified VA-API iHD VVCMain10");
        } else {
            out.reason = QStringLiteral("Intel VA-API lacks VVCMain10 profile; falling back to SW decode");
        }
    } else {
        // AMD (RADV) & Intel (ANV/iHD)
        if (req.renderApi == RenderApiTarget::VulkanNative) {
            if (isRadv && (codec == QLatin1String("av1") || codec == QLatin1String("vp9")) && vkCodecOk) {
                // Quirk: sidestep Mesa 26.2/26.3 RX 7900 XTX VA-API AV1/VP9 color-shift bug!
                out.quirkApplied = true;
                out.quirkId = QStringLiteral("radv-prefer-vkvideo-av1-vp9");
                pushUnique(QStringLiteral("vulkan"));
                if (vaCodecOk) pushUnique(QStringLiteral("vaapi"));
                pushUnique(QStringLiteral("vulkan-copy"));
                if (vaCodecOk) pushUnique(QStringLiteral("vaapi-copy"));
                out.reason = QStringLiteral("AMD RADV AV1/VP9 routed to Vulkan Video Tier 0 (avoids Mesa VA-API color shift)");
            } else {
                if (vkCodecOk) pushUnique(QStringLiteral("vulkan"));
                if (vaCodecOk) pushUnique(QStringLiteral("vaapi"));
                if (vkCodecOk) pushUnique(QStringLiteral("vulkan-copy"));
                if (vaCodecOk) pushUnique(QStringLiteral("vaapi-copy"));
                out.reason = vkCodecOk
                                 ? QStringLiteral("Verified Vulkan Video Tier 0 with VA-API DMABUF fallback")
                                 : (vaCodecOk ? QStringLiteral("Verified VA-API DMABUF zero-copy decode")
                                              : QStringLiteral("No verified HW decode profile for stream; SW fallback"));
            }
        } else {
            // OpenGL interop path: VA-API EGL DMABUF is native same-API zero-copy!
            if (vaCodecOk || (gpu.vaapiAvailable && codec.isEmpty())) {
                pushUnique(QStringLiteral("vaapi"));
                pushUnique(QStringLiteral("vaapi-copy"));
                out.reason = QStringLiteral("VA-API EGL DMABUF zero-copy decode");
            } else if (vkCodecOk) {
                pushUnique(QStringLiteral("vulkan-copy"));
                out.reason = QStringLiteral("Vulkan Video copy-back fallback (VA-API profile missing)");
            } else {
                out.reason = QStringLiteral("No verified VA-API/Vulkan profile for %1 %2-bit; SW decode")
                                 .arg(codec.isEmpty() ? QStringLiteral("stream") : codec.toUpper())
                                 .arg(bitDepth);
            }
        }
    }

    // Filter out any backend that already failed in this session for (driver, codec, bitDepth)
    QStringList filtered;
    for (const QString &cand : rawCandidates) {
        if (!failedBackends.contains(failureKey(drv, codec, bitDepth, cand))
            && !failedBackends.contains(cand)) {
            filtered.append(cand);
        }
    }

    if (filtered.isEmpty()) {
        out.activeTier = DecodeTier::Tier3Software;
        out.mpvHwdecOption = QStringLiteral("no");
        out.primaryBackend = QStringLiteral("software");
        out.candidateChain = {QStringLiteral("software")};
        if (out.reason.isEmpty()) {
            out.reason = QStringLiteral("All HW decode candidates exhausted; bounded CPU SW decode");
        }
        return out;
    }

    out.primaryBackend = filtered.first();
    out.activeTier = tierOfBackend(out.primaryBackend, req.renderApi);
    out.candidateChain = filtered;
    out.candidateChain.append(QStringLiteral("software"));
    out.mpvHwdecOption = filtered.join(QLatin1Char(','));
    return out;
}

DecodePlan DecodePolicyEngine::selectForStream(const GpuCapabilities &gpu,
                                               const DecodePolicyRequest &req) {
    m_lastPlan = plan(gpu, req, m_failedSessionKeys);
    return m_lastPlan;
}

DecodePlan DecodePolicyEngine::demoteOnFailure(const GpuCapabilities &gpu,
                                               const DecodePolicyRequest &req,
                                               const QString &failedBackend,
                                               const QString &failureReason) {
    const int prevTier = static_cast<int>(m_lastPlan.activeTier);
    const QString prevBackend = failedBackend.isEmpty() ? m_lastPlan.primaryBackend : failedBackend;
    const QString codec = canonicalCodec(req.stream.codec);
    const int bitDepth = std::max(8, req.stream.bitDepth);

    if (!prevBackend.isEmpty() && prevBackend != QLatin1String("software") && prevBackend != QLatin1String("no")) {
        m_failedSessionKeys.insert(failureKey(gpu.driverIdName, codec, bitDepth, prevBackend));
    }

    const DecodePlan next = plan(gpu, req, m_failedSessionKeys);
    DecodeFallbackEvent ev;
    ev.fromTier = prevTier;
    ev.toTier = static_cast<int>(next.activeTier);
    ev.fromBackend = prevBackend;
    ev.toBackend = next.primaryBackend;
    ev.codec = codec;
    ev.reason = failureReason;
    ev.timestampMs = QDateTime::currentMSecsSinceEpoch();
    if (m_fallbackEvents.size() < 64) {
        m_fallbackEvents.append(ev);
    }

    m_lastPlan = next;
    return m_lastPlan;
}

void DecodePolicyEngine::resetSessionFailures() {
    m_failedSessionKeys.clear();
    m_fallbackEvents.clear();
}

QJsonArray DecodePolicyEngine::fallbackEventsJson() const {
    QJsonArray arr;
    for (const auto &ev : m_fallbackEvents) {
        arr.append(ev.toJson());
    }
    return arr;
}

QString DecodePolicyEngine::normalizeActiveName(const QString &raw) {
    const QString norm = raw.trimmed().toLower();
    if (norm.isEmpty()
        || norm == QLatin1String("no")
        || norm == QLatin1String("false")
        || norm == QLatin1String("none")
        || norm == QLatin1String("sw")
        || norm == QLatin1String("software")
        || norm.startsWith(QLatin1String("auto"))) {
        return QStringLiteral("software");
    }
    return norm;
}

bool DecodePolicyEngine::isHardwareBackend(const QString &rawOrNormalized) {
    return normalizeActiveName(rawOrNormalized) != QLatin1String("software");
}

QString DecodePolicyEngine::displayLabel(const QString &rawOrNormalized) {
    const QString norm = normalizeActiveName(rawOrNormalized);
    if (norm == QLatin1String("software")) return QStringLiteral("软件解码");
    if (norm.startsWith(QLatin1String("vulkan"))) return QStringLiteral("Vulkan 硬解");
    if (norm.startsWith(QLatin1String("vaapi"))) return QStringLiteral("VAAPI 硬解");
    if (norm.startsWith(QLatin1String("nvdec")) || norm.startsWith(QLatin1String("cuda"))) {
        return QStringLiteral("NVDEC 硬解");
    }
    if (norm.startsWith(QLatin1String("drm")) || norm.startsWith(QLatin1String("v4l2"))) {
        return QStringLiteral("V4L2/DRM 硬解");
    }
    if (norm.startsWith(QLatin1String("vdpau"))) return QStringLiteral("VDPAU 硬解");
    return norm.toUpper() + QStringLiteral(" 硬解");
}

} // namespace luma
