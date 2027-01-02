#include "platform/CapabilityProbe.hpp"
#include "platform/CapabilityProbePrivate.hpp"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QSysInfo>
#include <QVariant>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>
#include <vulkan/vulkan.h>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#endif

namespace luma {

using detail::makeScopeExit;

namespace {

std::atomic<uint64_t> g_vkInstanceCreateCount{0};

QString readOsReleaseDistro() {
    QFile f(QStringLiteral("/etc/os-release"));
    if (!f.open(QIODevice::ReadOnly)) {
        return QSysInfo::prettyProductName();
    }
    QString pretty;
    QString id;
    while (!f.atEnd()) {
        const QString line = QString::fromUtf8(f.readLine()).trimmed();
        if (line.startsWith(QStringLiteral("PRETTY_NAME="))) {
            pretty = line.mid(12).trimmed();
            if (pretty.size() >= 2 && pretty.front() == QLatin1Char('"') && pretty.back() == QLatin1Char('"')) {
                pretty = pretty.mid(1, pretty.size() - 2);
            }
        } else if (line.startsWith(QStringLiteral("ID="))) {
            id = line.mid(3).trimmed();
            if (id.size() >= 2 && id.front() == QLatin1Char('"') && id.back() == QLatin1Char('"')) {
                id = id.mid(1, id.size() - 2);
            }
        }
    }
    if (!pretty.isEmpty()) return pretty;
    if (!id.isEmpty()) return id;
    return QSysInfo::prettyProductName();
}

SandboxKind detectSandboxKind() {
    if (QFileInfo::exists(QStringLiteral("/.flatpak-info"))
        || !qEnvironmentVariable("FLATPAK_ID").trimmed().isEmpty()) {
        return SandboxKind::Flatpak;
    }
    if (!qEnvironmentVariable("SNAP").trimmed().isEmpty()
        || !qEnvironmentVariable("SNAP_NAME").trimmed().isEmpty()) {
        return SandboxKind::Snap;
    }
    if (!qEnvironmentVariable("APPIMAGE").trimmed().isEmpty()
        || !qEnvironmentVariable("APPDIR").trimmed().isEmpty()) {
        return SandboxKind::AppImage;
    }
    return SandboxKind::None;
}

DisplayServerKind classifyDisplayServer(const QString &qpaPlatform) {
    const QString p = qpaPlatform.trimmed().toLower();
    if (p.contains(QStringLiteral("wayland"))) return DisplayServerKind::Wayland;
    if (p == QStringLiteral("xcb") || p.contains(QStringLiteral("x11"))) return DisplayServerKind::X11;
    if (p == QStringLiteral("offscreen") || p == QStringLiteral("minimal") || p == QStringLiteral("headless")) {
        return DisplayServerKind::Offscreen;
    }
    return DisplayServerKind::Unknown;
}

bool checkReadableNodes(const QString &dirPath, const QStringList &nameFilters) {
    QDir dir(dirPath);
    if (!dir.exists()) return false;
    const QFileInfoList entries = dir.entryInfoList(nameFilters, QDir::System | QDir::Files | QDir::NoDotAndDotDot);
    for (const QFileInfo &fi : entries) {
        if (fi.isReadable()) return true;
    }
    return false;
}

uint32_t queryPortalInterfaceVersion(QDBusConnection &bus, const QString &iface, int timeoutMs) {
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.portal.Desktop"),
        QStringLiteral("/org/freedesktop/portal/desktop"),
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("Get"));
    call << iface << QStringLiteral("version");
    const QDBusMessage reply = bus.call(call, QDBus::Block, timeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        return 0;
    }
    const QVariant v = reply.arguments().first();
    if (v.canConvert<QDBusVariant>()) {
        return v.value<QDBusVariant>().variant().toUInt();
    }
    return v.toUInt();
}

// Headerless VA-API ABI definitions matching <va/va.h> exactly.

QString vkDeviceTypeToString(VkPhysicalDeviceType t) {
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return QStringLiteral("discrete");
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return QStringLiteral("integrated");
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return QStringLiteral("virtual");
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return QStringLiteral("cpu");
    default: return QStringLiteral("other");
    }
}

#ifdef VK_KHR_video_decode_queue
bool queryVkVideoProfile(PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR fnQuery,
                         VkPhysicalDevice dev,
                         const VkVideoProfileInfoKHR &profileInfo,
                         void *codecCapsPNext,
                         CodecExtentBounds *boundsOut) {
    if (!fnQuery) return false;
    VkVideoDecodeCapabilitiesKHR decodeCaps{};
    decodeCaps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR;
    decodeCaps.pNext = codecCapsPNext;

    VkVideoCapabilitiesKHR caps{};
    caps.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
    caps.pNext = &decodeCaps;

    const VkResult res = fnQuery(dev, &profileInfo, &caps);
    if (res != VK_SUCCESS || caps.maxCodedExtent.width == 0 || caps.maxCodedExtent.height == 0) {
        return false;
    }
    if (boundsOut) {
        boundsOut->minCodedWidth = caps.minCodedExtent.width;
        boundsOut->minCodedHeight = caps.minCodedExtent.height;
        boundsOut->maxCodedWidth = caps.maxCodedExtent.width;
        boundsOut->maxCodedHeight = caps.maxCodedExtent.height;
        boundsOut->maxMacroblockCount = 0;
    }
    return true;
}

VkVideoChromaSubsamplingFlagBitsKHR toVkChromaBit(uint32_t chromaBit) {
    if (chromaBit == Chroma422) return VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR;
    if (chromaBit == Chroma444) return VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
    return VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
}

VkVideoComponentBitDepthFlagBitsKHR toVkDepthBit(int bitDepth) {
    if (bitDepth == 10) return VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
    if (bitDepth == 12) return VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR;
    return VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
}
#endif


GpuCapabilities probeSingleVulkanDevice(VkPhysicalDevice dev,
                                        PFN_vkVoidFunction fnQueryVideoCapsRaw,
                                        const QString &rhiBackend,
                                        const QString &renderPath,
                                        bool includeExternalCodecProbes = true) {
    uint32_t extCount = 0;
    vkEnumerateDeviceExtensionProperties(dev, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> exts(extCount);
    if (extCount > 0) {
        vkEnumerateDeviceExtensionProperties(dev, nullptr, &extCount, exts.data());
    }

    auto hasExt = [&](const char *name) -> bool {
        for (const auto &e : exts) {
            if (std::strcmp(e.extensionName, name) == 0) return true;
        }
        return false;
    };

    const bool hasDrmProps = hasExt(VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
    const bool hasExtMemFd = hasExt(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    const bool hasExtMemDmabuf = hasExt(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    const bool hasDrmMod = hasExt(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    const bool hasExtSemFd = hasExt(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
    const bool hasYcbcrExt = hasExt(VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME);
    const bool hasDp4aExt = hasExt(VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME);
    const bool hasPresentTiming = hasExt("VK_EXT_present_timing");
    const bool hasNvOf = hasExt("VK_NV_optical_flow");
    const bool hasVkVideoQueue = hasExt("VK_KHR_video_decode_queue");
    const bool hasVkH264 = hasExt("VK_KHR_video_decode_h264");
    const bool hasVkH265 = hasExt("VK_KHR_video_decode_h265");
    const bool hasVkAv1 = hasExt("VK_KHR_video_decode_av1");
    const bool hasVkVp9 = hasExt("VK_KHR_video_decode_vp9");

    VkPhysicalDeviceDrmPropertiesEXT drmProps{};
    drmProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;

    VkPhysicalDeviceIDProperties idProps{};
    idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    idProps.pNext = hasDrmProps ? static_cast<void *>(&drmProps) : nullptr;

    VkPhysicalDeviceDriverProperties driverProps{};
    driverProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    driverProps.pNext = &idProps;

    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &driverProps;
    vkGetPhysicalDeviceProperties2(dev, &props2);

    const auto &p = props2.properties;

    GpuCapabilities cand;
    cand.rhiBackend = rhiBackend;
    cand.renderPath = renderPath;
    cand.vulkanDevice = QString::fromUtf8(p.deviceName);
    cand.vulkanDeviceType = vkDeviceTypeToString(p.deviceType);
    cand.vendorId = p.vendorID;
    cand.deviceId = p.deviceID;
    cand.driverId = static_cast<uint32_t>(driverProps.driverID);
    cand.driverIdName = CapabilityProbe::driverIdToName(cand.driverId, p.vendorID,
                                                        QString::fromUtf8(driverProps.driverName),
                                                        cand.vulkanDevice);
    cand.driverVersion = QStringLiteral("%1 %2")
                             .arg(QString::fromUtf8(driverProps.driverName),
                                  QString::fromUtf8(driverProps.driverInfo))
                             .trimmed();
    cand.vulkanApiVersion = QStringLiteral("%1.%2.%3")
                                .arg(VK_API_VERSION_MAJOR(p.apiVersion))
                                .arg(VK_API_VERSION_MINOR(p.apiVersion))
                                .arg(VK_API_VERSION_PATCH(p.apiVersion));
    cand.deviceUuid = QByteArray(reinterpret_cast<const char *>(idProps.deviceUUID), VK_UUID_SIZE);
    cand.driverUuid = QByteArray(reinterpret_cast<const char *>(idProps.driverUUID), VK_UUID_SIZE);
    if (hasDrmProps && drmProps.hasRender) {
        cand.drmRenderMajor = drmProps.renderMajor;
        cand.drmRenderMinor = drmProps.renderMinor;
        cand.renderNode = CapabilityProbe::resolveDrmRenderNode(drmProps.renderMajor, drmProps.renderMinor);
    }

    cand.dmabufZeroCopy = hasExtMemFd && hasExtMemDmabuf && hasDrmMod;
    cand.externalSemaphoreFd = hasExtSemFd;
    cand.samplerYcbcrConversion = (p.apiVersion >= VK_API_VERSION_1_1) || hasYcbcrExt;
    cand.presentTiming = hasPresentTiming;
    cand.nvOpticalFlowSupported = hasNvOf;
    cand.isSoftwareRasterizer = (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
                                || (cand.driverIdName == QStringLiteral("lavapipe"));

    if (p.apiVersion >= VK_API_VERSION_1_3 || hasDp4aExt) {
        VkPhysicalDeviceFeatures2 feats2{};
        feats2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        VkPhysicalDeviceShaderIntegerDotProductFeatures dp4aFeats{};
        dp4aFeats.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES;
        feats2.pNext = &dp4aFeats;
        vkGetPhysicalDeviceFeatures2(dev, &feats2);
        cand.dp4aSupported = (dp4aFeats.shaderIntegerDotProduct == VK_TRUE);
    }

    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(dev, &memProps);
    uint64_t localBytes = 0;
    for (uint32_t i = 0; i < memProps.memoryHeapCount; ++i) {
        if (memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
            localBytes += memProps.memoryHeaps[i].size;
        }
    }
    cand.vramTotalMB = static_cast<double>(localBytes) / (1024.0 * 1024.0);

    // True per-codec, per-bit-depth, per-chroma, per-extent Vulkan Video probing
    // (Vulkan 1.3 header-safe via #ifdef guards!)
#ifdef VK_KHR_video_decode_queue
    auto fnQueryVideoCaps = reinterpret_cast<PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR>(fnQueryVideoCapsRaw);
    if (hasVkVideoQueue && fnQueryVideoCaps) {
#ifdef VK_KHR_video_decode_h264
        if (hasVkH264) {
            auto probeH264 = [&](int profileIdcRaw,
                                 const char *label,
                                 int bitDepth,
                                 uint32_t chromaBit) -> bool {
                VkVideoDecodeH264ProfileInfoKHR h264Prof{};
                h264Prof.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR;
                h264Prof.stdProfileIdc = static_cast<StdVideoH264ProfileIdc>(profileIdcRaw);
                h264Prof.pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR;

                VkVideoProfileInfoKHR prof{};
                prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
                prof.pNext = &h264Prof;
                prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
                prof.chromaSubsampling = toVkChromaBit(chromaBit);
                prof.lumaBitDepth = toVkDepthBit(bitDepth);
                prof.chromaBitDepth = toVkDepthBit(bitDepth);

                VkVideoDecodeH264CapabilitiesKHR h264Caps{};
                h264Caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR;
                CodecExtentBounds bounds;
                if (!queryVkVideoProfile(fnQueryVideoCaps, dev, prof, &h264Caps, &bounds)) {
                    return false;
                }
                cand.vulkanVideo.h264Detail.recordProfile(
                    QStringLiteral("h264"), QString::fromLatin1(label), bitDepth, chromaBit, bounds);
                return true;
            };

            // Standard ITU-T H.264 profile_idc values: 100=High, 77=Main, 110=High10, 122=High422, 244=High444Predictive
            bool h264Base = probeH264(100, "vk_h264_high_420_8", 8, Chroma420);
            if (!h264Base) {
                h264Base = probeH264(77, "vk_h264_main_420_8", 8, Chroma420);
            }
            cand.vulkanVideo.h264 = h264Base;
            probeH264(110, "vk_h264_high10_420_10", 10, Chroma420);
            probeH264(122, "vk_h264_high422_422_8", 8, Chroma422);
            probeH264(122, "vk_h264_high422_422_10", 10, Chroma422);
            probeH264(244, "vk_h264_high444_444_8", 8, Chroma444);
            probeH264(244, "vk_h264_high444_444_10", 10, Chroma444);
        }
#else
        Q_UNUSED(hasVkH264);
#endif
#ifdef VK_KHR_video_decode_h265
        if (hasVkH265) {
            auto probeHevc = [&](int profileIdcRaw,
                                 const char *label,
                                 int bitDepth,
                                 uint32_t chromaBit) -> bool {
                VkVideoDecodeH265ProfileInfoKHR h265Prof{};
                h265Prof.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR;
                h265Prof.stdProfileIdc = static_cast<StdVideoH265ProfileIdc>(profileIdcRaw);

                VkVideoProfileInfoKHR prof{};
                prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
                prof.pNext = &h265Prof;
                prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
                prof.chromaSubsampling = toVkChromaBit(chromaBit);
                prof.lumaBitDepth = toVkDepthBit(bitDepth);
                prof.chromaBitDepth = toVkDepthBit(bitDepth);

                VkVideoDecodeH265CapabilitiesKHR h265Caps{};
                h265Caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR;
                CodecExtentBounds bounds;
                if (!queryVkVideoProfile(fnQueryVideoCaps, dev, prof, &h265Caps, &bounds)) {
                    return false;
                }
                cand.vulkanVideo.hevcDetail.recordProfile(
                    QStringLiteral("hevc"), QString::fromLatin1(label), bitDepth, chromaBit, bounds);
                return true;
            };

            // H.265 profile_idc: 1=Main, 2=Main10, 4=FormatRangeExtensions (4:2:2 / 4:4:4 / 12-bit)
            cand.vulkanVideo.hevc8 = probeHevc(1, "vk_hevc_main_420_8", 8, Chroma420);
            cand.vulkanVideo.hevc10 = probeHevc(2, "vk_hevc_main10_420_10", 10, Chroma420);
            probeHevc(4, "vk_hevc_rext_420_12", 12, Chroma420);
            probeHevc(4, "vk_hevc_rext_422_8", 8, Chroma422);
            probeHevc(4, "vk_hevc_rext_422_10", 10, Chroma422);
            probeHevc(4, "vk_hevc_rext_422_12", 12, Chroma422);
            probeHevc(4, "vk_hevc_rext_444_8", 8, Chroma444);
            probeHevc(4, "vk_hevc_rext_444_10", 10, Chroma444);
            probeHevc(4, "vk_hevc_rext_444_12", 12, Chroma444);
        }
#else
        Q_UNUSED(hasVkH265);
#endif
#ifdef VK_KHR_video_decode_av1
        if (hasVkAv1) {
            auto probeAv1 = [&](int stdProfileRaw,
                                const char *label,
                                int bitDepth,
                                uint32_t chromaBit) -> bool {
                VkVideoDecodeAV1ProfileInfoKHR av1Prof{};
                av1Prof.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR;
                av1Prof.stdProfile = static_cast<StdVideoAV1Profile>(stdProfileRaw);
                av1Prof.filmGrainSupport = VK_FALSE;

                VkVideoProfileInfoKHR prof{};
                prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
                prof.pNext = &av1Prof;
                prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
                prof.chromaSubsampling = toVkChromaBit(chromaBit);
                prof.lumaBitDepth = toVkDepthBit(bitDepth);
                prof.chromaBitDepth = toVkDepthBit(bitDepth);

                VkVideoDecodeAV1CapabilitiesKHR av1Caps{};
                av1Caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR;
                CodecExtentBounds bounds;
                if (!queryVkVideoProfile(fnQueryVideoCaps, dev, prof, &av1Caps, &bounds)) {
                    return false;
                }
                cand.vulkanVideo.av1Detail.recordProfile(
                    QStringLiteral("av1"), QString::fromLatin1(label), bitDepth, chromaBit, bounds);
                return true;
            };

            // AV1 stdProfile: 0=Main (4:2:0 8/10), 1=High (4:4:4 8/10), 2=Professional (4:2:0/4:2:2/4:4:4 8/10/12)
            cand.vulkanVideo.av1_8 = probeAv1(0, "vk_av1_main_420_8", 8, Chroma420);
            cand.vulkanVideo.av1_10 = probeAv1(0, "vk_av1_main_420_10", 10, Chroma420);
            probeAv1(1, "vk_av1_high_444_8", 8, Chroma444);
            probeAv1(1, "vk_av1_high_444_10", 10, Chroma444);
            probeAv1(2, "vk_av1_pro_420_12", 12, Chroma420);
            probeAv1(2, "vk_av1_pro_422_8", 8, Chroma422);
            probeAv1(2, "vk_av1_pro_422_10", 10, Chroma422);
            probeAv1(2, "vk_av1_pro_422_12", 12, Chroma422);
            probeAv1(2, "vk_av1_pro_444_12", 12, Chroma444);
        }
#else
        Q_UNUSED(hasVkAv1);
#endif
#ifdef VK_KHR_video_decode_vp9
        if (hasVkVp9) {
            auto probeVp9 = [&](int vp9ProfileRaw,
                                const char *label,
                                int bitDepth,
                                uint32_t chromaBit) -> bool {
                VkVideoDecodeVP9ProfileInfoKHR vp9Prof{};
                vp9Prof.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR;
                vp9Prof.stdProfile = static_cast<StdVideoVP9Profile>(vp9ProfileRaw);

                VkVideoProfileInfoKHR prof{};
                prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
                prof.pNext = &vp9Prof;
                prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
                prof.chromaSubsampling = toVkChromaBit(chromaBit);
                prof.lumaBitDepth = toVkDepthBit(bitDepth);
                prof.chromaBitDepth = toVkDepthBit(bitDepth);

                VkVideoDecodeVP9CapabilitiesKHR vp9Caps{};
                vp9Caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR;
                CodecExtentBounds bounds;
                if (!queryVkVideoProfile(fnQueryVideoCaps, dev, prof, &vp9Caps, &bounds)) {
                    return false;
                }
                cand.vulkanVideo.vp9Detail.recordProfile(
                    QStringLiteral("vp9"), QString::fromLatin1(label), bitDepth, chromaBit, bounds);
                return true;
            };

            cand.vulkanVideo.vp9_8 = probeVp9(0, "vk_vp9_p0_420_8", 8, Chroma420);
            probeVp9(1, "vk_vp9_p1_422_8", 8, Chroma422);
            probeVp9(1, "vk_vp9_p1_444_8", 8, Chroma444);
            cand.vulkanVideo.vp9_10 = probeVp9(2, "vk_vp9_p2_420_10", 10, Chroma420);
            probeVp9(2, "vk_vp9_p2_420_12", 12, Chroma420);
            probeVp9(3, "vk_vp9_p3_422_10", 10, Chroma422);
            probeVp9(3, "vk_vp9_p3_422_12", 12, Chroma422);
            probeVp9(3, "vk_vp9_p3_444_10", 10, Chroma444);
            probeVp9(3, "vk_vp9_p3_444_12", 12, Chroma444);
        }
#else
        Q_UNUSED(hasVkVp9);
#endif
    }
#else
    Q_UNUSED(fnQueryVideoCapsRaw);
    Q_UNUSED(hasVkVideoQueue);
    Q_UNUSED(hasVkH264);
    Q_UNUSED(hasVkH265);
    Q_UNUSED(hasVkAv1);
    Q_UNUSED(hasVkVp9);
#endif

    // Probe VA-API / NVDEC strictly for this physical GPU without spawning subprocesses!
    if (includeExternalCodecProbes && !cand.isSoftwareRasterizer) {
        if (cand.vendorId == 0x10DEu && cand.driverIdName != QLatin1String("nvk")) {
            cand.nvdecAvailable = CapabilityProbe::probeNvdecCaps(cand.deviceUuid, &cand.nvdecProfiles);
        }
        // Only run VA-API probe on non-NVIDIA DRM render nodes (NVIDIA has no official native VA-API)
        if (cand.vendorId != 0x10DEu && !cand.renderNode.isEmpty()) {
            cand.vaapiAvailable = CapabilityProbe::probeVaapiProfiles(
                cand.renderNode,
                &cand.vaapiDriver,
                &cand.vaapiProfiles,
                &cand.vaapiProfileDetails);
        }
    }

    return cand;
}

} // namespace


bool CapabilityProbe::isNonZeroUuid(const QByteArray &uuid) {
    if (uuid.size() != 16) return false;
    return std::any_of(uuid.cbegin(), uuid.cend(), [](char byte) { return byte != 0; });
}

PortalCapabilities CapabilityProbe::probePortalsFast(int timeoutMs) {
    return probePortalsFast(timeoutMs, std::stop_token{});
}

PortalCapabilities CapabilityProbe::probePortalsFast(int timeoutMs, const std::stop_token &stopToken) {
    if (stopToken.stop_requested()) {
        return {};
    }
    return probePortalsOnConnections(
        QDBusConnection::sessionBus(),
        QDBusConnection::systemBus(),
        timeoutMs,
        stopToken);
}

PortalCapabilities CapabilityProbe::probePortalsOnConnections(const QDBusConnection &sessionBus,
                                                              const QDBusConnection &systemBus,
                                                              int timeoutMs,
                                                              const std::stop_token &stopToken) {
    PortalCapabilities caps;
    if (stopToken.stop_requested()) {
        return caps;
    }
    QDBusConnection session = sessionBus;
    if (session.isConnected()) {
        caps.sessionDbusAvailable = true;
        QDBusMessage hasOwner = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("/org/freedesktop/DBus"),
            QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("NameHasOwner"));
        hasOwner << QStringLiteral("org.freedesktop.portal.Desktop");
        const QDBusMessage ownerReply = session.call(hasOwner, QDBus::Block, timeoutMs);
        if (ownerReply.type() == QDBusMessage::ReplyMessage && !ownerReply.arguments().isEmpty()
            && ownerReply.arguments().first().toBool()) {
            caps.desktopPortalAvailable = true;
            if (!stopToken.stop_requested()) {
                caps.inhibitVersion = queryPortalInterfaceVersion(session, QStringLiteral("org.freedesktop.portal.Inhibit"), timeoutMs);
            }
            if (!stopToken.stop_requested()) {
                caps.openUriVersion = queryPortalInterfaceVersion(session, QStringLiteral("org.freedesktop.portal.OpenURI"), timeoutMs);
            }
            if (!stopToken.stop_requested()) {
                caps.fileChooserVersion = queryPortalInterfaceVersion(session, QStringLiteral("org.freedesktop.portal.FileChooser"), timeoutMs);
            }
            if (!stopToken.stop_requested()) {
                caps.backgroundVersion = queryPortalInterfaceVersion(session, QStringLiteral("org.freedesktop.portal.Background"), timeoutMs);
            }
            if (!stopToken.stop_requested()) {
                caps.globalShortcutsVersion = queryPortalInterfaceVersion(session, QStringLiteral("org.freedesktop.portal.GlobalShortcuts"), timeoutMs);
            }
            if (!stopToken.stop_requested()) {
                caps.secretVersion = queryPortalInterfaceVersion(session, QStringLiteral("org.freedesktop.portal.Secret"), timeoutMs);
            }
        }
    }

    if (!stopToken.stop_requested() && systemBus.isConnected()) {
        QDBusMessage hasColord = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("/org/freedesktop/DBus"),
            QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("NameHasOwner"));
        hasColord << QStringLiteral("org.freedesktop.ColorManager");
        const QDBusMessage colordReply = systemBus.call(hasColord, QDBus::Block, timeoutMs);
        if (colordReply.type() == QDBusMessage::ReplyMessage && !colordReply.arguments().isEmpty()) {
            caps.colordAvailable = colordReply.arguments().first().toBool();
        }
    }
    return caps;
}

EnvironmentCapabilities CapabilityProbe::probeEnvironment(const QString &qpaPlatformOverride,
                                                          bool probeDbusPortals) {
    EnvironmentCapabilities env;
    env.distro = readOsReleaseDistro();
    env.kernel = QSysInfo::kernelVersion();
    env.sandboxKind = detectSandboxKind();
    env.desktop = qEnvironmentVariable("XDG_CURRENT_DESKTOP").trimmed();

    if (!qpaPlatformOverride.isEmpty()) {
        env.qpaPlatform = qpaPlatformOverride.trimmed();
    } else if (qobject_cast<QGuiApplication *>(QCoreApplication::instance()) != nullptr) {
        env.qpaPlatform = QGuiApplication::platformName();
    } else {
        env.qpaPlatform = qEnvironmentVariable("QT_QPA_PLATFORM").trimmed();
        if (env.qpaPlatform.isEmpty()) {
            if (!qEnvironmentVariable("WAYLAND_DISPLAY").isEmpty()) {
                env.qpaPlatform = QStringLiteral("wayland");
            } else if (!qEnvironmentVariable("DISPLAY").isEmpty()) {
                env.qpaPlatform = QStringLiteral("xcb");
            } else {
                env.qpaPlatform = QStringLiteral("offscreen");
            }
        }
    }
    env.displayServer = classifyDisplayServer(env.qpaPlatform);

    env.hasDevSnd = checkReadableNodes(QStringLiteral("/dev/snd"), {QStringLiteral("controlC*"), QStringLiteral("pcmC*")});
    env.hasDevDri = checkReadableNodes(QStringLiteral("/dev/dri"), {QStringLiteral("renderD*"), QStringLiteral("card*")});

    const QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR").trimmed();
    QString pwRemote = qEnvironmentVariable("PIPEWIRE_REMOTE").trimmed();
    if (pwRemote.isEmpty()) pwRemote = QStringLiteral("pipewire-0");
    if (!runtimeDir.isEmpty()) {
        env.hasPipeWireSocket = QFileInfo::exists(runtimeDir + QLatin1Char('/') + pwRemote);
    }

    if (probeDbusPortals) {
        env.portals = probePortalsFast(150);
    }
    return env;
}

QString CapabilityProbe::resolveDrmRenderNode(int64_t majorNum, int64_t minorNum) {
#ifdef Q_OS_UNIX
    if (majorNum < 0 || minorNum < 0) return {};
    QDir driDir(QStringLiteral("/dev/dri"));
    if (!driDir.exists()) return {};
    const QStringList entries = driDir.entryList({QStringLiteral("renderD*"), QStringLiteral("card*")},
                                                 QDir::System | QDir::Files | QDir::NoDotAndDotDot);
    for (const QString &name : entries) {
        const QString fullPath = driDir.filePath(name);
        struct stat st{};
        if (::stat(fullPath.toLocal8Bit().constData(), &st) == 0) {
            if (static_cast<int64_t>(major(st.st_rdev)) == majorNum
                && static_cast<int64_t>(minor(st.st_rdev)) == minorNum) {
                return fullPath;
            }
        }
    }
#else
    Q_UNUSED(majorNum);
    Q_UNUSED(minorNum);
#endif
    return {};
}

QString CapabilityProbe::driverIdToName(uint32_t vkDriverId,
                                        uint32_t vendorId,
                                        const QString &driverName,
                                        const QString &deviceName) {
    switch (vkDriverId) {
    case VK_DRIVER_ID_MESA_RADV: return QStringLiteral("radv");
    case VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA: return QStringLiteral("anv");
    case VK_DRIVER_ID_NVIDIA_PROPRIETARY: return QStringLiteral("nvidia_proprietary");
    case VK_DRIVER_ID_MESA_LLVMPIPE: return QStringLiteral("lavapipe");
#ifdef VK_DRIVER_ID_MESA_NVK
    case VK_DRIVER_ID_MESA_NVK: return QStringLiteral("nvk");
#endif
#ifdef VK_DRIVER_ID_MESA_HASVK
    case VK_DRIVER_ID_MESA_HASVK: return QStringLiteral("hasvk");
#endif
    case VK_DRIVER_ID_AMD_OPEN_SOURCE: return QStringLiteral("amdvlk");
    case VK_DRIVER_ID_AMD_PROPRIETARY: return QStringLiteral("amdgpu_pro");
    default: break;
    }

    const QString low = (driverName + QLatin1Char(' ') + deviceName).toLower();
    if (low.contains(QStringLiteral("llvmpipe")) || low.contains(QStringLiteral("lavapipe"))) {
        return QStringLiteral("lavapipe");
    }
    if (low.contains(QStringLiteral("nvk"))) return QStringLiteral("nvk");
    if (low.contains(QStringLiteral("radv"))) return QStringLiteral("radv");
    if (low.contains(QStringLiteral("anv")) || low.contains(QStringLiteral("intel"))) return QStringLiteral("anv");
    if (vendorId == 0x10DEu) return QStringLiteral("nvidia_proprietary");
    if (vendorId == 0x1002u || vendorId == 0x1022u) return QStringLiteral("radv");
    if (vendorId == 0x8086u) return QStringLiteral("anv");
    return QStringLiteral("unknown");
}


QVector<GpuCapabilities> CapabilityProbe::probeAllGpus(const QString &rhiBackend,
                                                       const QString &renderPath) {
    QVector<GpuCapabilities> results;

    uint32_t loaderApi = VK_API_VERSION_1_2;
    if (auto enumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
            vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"))) {
        enumVer(&loaderApi);
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "LumaCinema";
    appInfo.apiVersion = loaderApi;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &appInfo;

    VkInstance instance = VK_NULL_HANDLE;
    g_vkInstanceCreateCount.fetch_add(1, std::memory_order_relaxed);
    if (vkCreateInstance(&ci, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        return results;
    }
    auto destroyInst = makeScopeExit([&]() { vkDestroyInstance(instance, nullptr); });

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    if (count == 0) return results;

    std::vector<VkPhysicalDevice> devs(count);
    vkEnumeratePhysicalDevices(instance, &count, devs.data());

    const PFN_vkVoidFunction fnQueryVideoCaps =
        vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");

    results.reserve(static_cast<qsizetype>(count));
    for (VkPhysicalDevice dev : devs) {
        results.append(probeSingleVulkanDevice(dev, fnQueryVideoCaps, rhiBackend, renderPath));
    }
    return results;
}

uint64_t CapabilityProbe::vulkanInstanceCreateCount() {
    return g_vkInstanceCreateCount.load(std::memory_order_relaxed);
}


GpuCapabilities CapabilityProbe::probeGpu(uint32_t preferredVendorId,
                                          uint32_t preferredDeviceId,
                                          const QByteArray &preferredUuid,
                                          const QString &rhiBackend,
                                          const QString &renderPath,
                                          VkInstance_T *borrowedInstance,
                                          VkPhysicalDevice_T *borrowedPhysicalDevice,
                                          bool includeExternalCodecProbes) {
    GpuCapabilities out;
    out.rhiBackend = rhiBackend;
    out.renderPath = renderPath;

    VkInstance instance = borrowedInstance;
    bool ownsInstance = false;
    if (instance == VK_NULL_HANDLE) {
        uint32_t loaderApi = VK_API_VERSION_1_2;
        if (auto enumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
                vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"))) {
            enumVer(&loaderApi);
        }

        VkApplicationInfo appInfo{};
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "LumaCinema";
        appInfo.apiVersion = loaderApi;

        VkInstanceCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ci.pApplicationInfo = &appInfo;

        g_vkInstanceCreateCount.fetch_add(1, std::memory_order_relaxed);
        if (vkCreateInstance(&ci, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
            out.vulkanDevice = QStringLiteral("none");
            out.vulkanDeviceType = QStringLiteral("none");
            out.isSoftwareRasterizer = true;
            return out;
        }
        ownsInstance = true;
    }
    auto destroyInst = makeScopeExit([&]() {
        if (ownsInstance && instance != VK_NULL_HANDLE) {
            vkDestroyInstance(instance, nullptr);
        }
    });

    VkPhysicalDevice bestDev = VK_NULL_HANDLE;
    if (!ownsInstance && borrowedPhysicalDevice != VK_NULL_HANDLE) {
        bestDev = borrowedPhysicalDevice;
    } else {
        uint32_t count = 0;
        vkEnumeratePhysicalDevices(instance, &count, nullptr);
        if (count == 0) {
            out.vulkanDevice = QStringLiteral("none");
            out.vulkanDeviceType = QStringLiteral("none");
            out.isSoftwareRasterizer = true;
            return out;
        }

        std::vector<VkPhysicalDevice> devs(count);
        vkEnumeratePhysicalDevices(instance, &count, devs.data());

        const bool hasPreferredUuid = isNonZeroUuid(preferredUuid);
        int bestScore = -1;

        for (VkPhysicalDevice dev : devs) {
            VkPhysicalDeviceIDProperties idProps{};
            idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;

            VkPhysicalDeviceProperties2 props2{};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = &idProps;
            vkGetPhysicalDeviceProperties2(dev, &props2);

            const auto &p = props2.properties;
            const QByteArray devUuid(reinterpret_cast<const char *>(idProps.deviceUUID), VK_UUID_SIZE);
            const bool devHasUuid = isNonZeroUuid(devUuid);

            int score = 0;
            if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score += 1000;
            else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score += 700;
            else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU) score += 300;
            else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) score += 50;

            // Authoritative GPU identity matching (968e90d):
            // - All-zero UUIDs NEVER match.
            // - When a non-zero preferred UUID is specified and conflicts with a device's non-zero UUID,
            //   identical vendor/device IDs must NEVER override the UUID conflict!
            if (hasPreferredUuid && devHasUuid && devUuid == preferredUuid) {
                score += 20000;
            } else if (hasPreferredUuid && devHasUuid && devUuid != preferredUuid) {
                // Explicit identity conflict: do not award vendor/device bonus.
            } else if (preferredVendorId != 0 && p.vendorID == preferredVendorId
                       && (preferredDeviceId == 0 || p.deviceID == preferredDeviceId)) {
                score += 10000;
            }

            if (score > bestScore) {
                bestScore = score;
                bestDev = dev;
            }
        }
    }

    if (bestDev == VK_NULL_HANDLE) {
        out.vulkanDevice = QStringLiteral("none");
        out.vulkanDeviceType = QStringLiteral("none");
        out.isSoftwareRasterizer = true;
        return out;
    }

    const PFN_vkVoidFunction fnQueryVideoCaps =
        vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");

    return probeSingleVulkanDevice(bestDev, fnQueryVideoCaps, rhiBackend, renderPath,
                                   includeExternalCodecProbes);
}

} // namespace luma
