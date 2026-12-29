#include "platform/CapabilityProbe.hpp"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QSysInfo>
#include <QVariant>

#include <algorithm>
#include <cstring>
#include <vector>
#include <vulkan/vulkan.h>

#ifdef Q_OS_UNIX
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/videodev2.h>
#endif
#endif

namespace luma {

namespace {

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

QString vaProfileToString(int profile) {
    switch (profile) {
    case 6: return QStringLiteral("H264Main");
    case 7: return QStringLiteral("H264High");
    case 13: return QStringLiteral("H264ConstrainedBaseline");
    case 17: return QStringLiteral("HEVCMain");
    case 18: return QStringLiteral("HEVCMain10");
    case 19: return QStringLiteral("VP9Profile0");
    case 20: return QStringLiteral("VP9Profile1");
    case 21: return QStringLiteral("VP9Profile2");
    case 22: return QStringLiteral("VP9Profile3");
    case 23: return QStringLiteral("HEVCMain12");
    case 24: return QStringLiteral("HEVCMain422_10");
    case 26: return QStringLiteral("HEVCMain444");
    case 27: return QStringLiteral("HEVCMain444_10");
    case 32: return QStringLiteral("AV1Profile0");
    case 33: return QStringLiteral("AV1Profile1");
    case 36: return QStringLiteral("H264High10");
    case 37: return QStringLiteral("VVCMain10");
    case 38: return QStringLiteral("VVCMultilayerMain10");
    case 39: return QStringLiteral("AV1Profile2");
    case 40: return QStringLiteral("H264High422");
    default: return QString();
    }
}

void silentVaLogCallback(void *, const char *) {}

QString vkDeviceTypeToString(VkPhysicalDeviceType t) {
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return QStringLiteral("discrete");
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return QStringLiteral("integrated");
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return QStringLiteral("virtual");
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return QStringLiteral("cpu");
    default: return QStringLiteral("other");
    }
}

bool queryVkVideoProfile(PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR fnQuery,
                         VkPhysicalDevice dev,
                         const VkVideoProfileInfoKHR &profileInfo,
                         void *codecCapsPNext) {
    if (!fnQuery) return false;
    VkVideoDecodeCapabilitiesKHR decodeCaps{};
    decodeCaps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR;
    decodeCaps.pNext = codecCapsPNext;

    VkVideoCapabilitiesKHR caps{};
    caps.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
    caps.pNext = &decodeCaps;

    const VkResult res = fnQuery(dev, &profileInfo, &caps);
    return res == VK_SUCCESS && caps.maxCodedExtent.width > 0 && caps.maxCodedExtent.height > 0;
}

} // namespace

QString sandboxKindToString(SandboxKind kind) {
    switch (kind) {
    case SandboxKind::None: return QStringLiteral("none");
    case SandboxKind::Flatpak: return QStringLiteral("flatpak");
    case SandboxKind::Snap: return QStringLiteral("snap");
    case SandboxKind::AppImage: return QStringLiteral("appimage");
    }
    return QStringLiteral("none");
}

QString displayServerKindToString(DisplayServerKind kind) {
    switch (kind) {
    case DisplayServerKind::Wayland: return QStringLiteral("wayland");
    case DisplayServerKind::X11: return QStringLiteral("x11");
    case DisplayServerKind::Offscreen: return QStringLiteral("offscreen");
    case DisplayServerKind::Unknown: return QStringLiteral("unknown");
    }
    return QStringLiteral("unknown");
}

QJsonObject PortalCapabilities::toJson() const {
    return QJsonObject{
        {QStringLiteral("sessionDbus"), sessionDbusAvailable},
        {QStringLiteral("desktopPortal"), desktopPortalAvailable},
        {QStringLiteral("inhibitVersion"), static_cast<int>(inhibitVersion)},
        {QStringLiteral("openUriVersion"), static_cast<int>(openUriVersion)},
        {QStringLiteral("fileChooserVersion"), static_cast<int>(fileChooserVersion)},
        {QStringLiteral("backgroundVersion"), static_cast<int>(backgroundVersion)},
        {QStringLiteral("globalShortcutsVersion"), static_cast<int>(globalShortcutsVersion)},
        {QStringLiteral("secretVersion"), static_cast<int>(secretVersion)},
        {QStringLiteral("colord"), colordAvailable},
    };
}

QJsonObject EnvironmentCapabilities::toJson() const {
    return QJsonObject{
        {QStringLiteral("distro"), distro},
        {QStringLiteral("kernel"), kernel},
        {QStringLiteral("sandboxKind"), sandboxKindToString(sandboxKind)},
        {QStringLiteral("qpaPlatform"), qpaPlatform},
        {QStringLiteral("displayServer"), displayServerKindToString(displayServer)},
        {QStringLiteral("desktop"), desktop},
        {QStringLiteral("hasDevSnd"), hasDevSnd},
        {QStringLiteral("hasDevDri"), hasDevDri},
        {QStringLiteral("hasPipeWireSocket"), hasPipeWireSocket},
    };
}

QJsonObject WaylandColorOutputInfo::toJson() const {
    return QJsonObject{
        {QStringLiteral("outputName"), outputName},
        {QStringLiteral("valid"), valid},
        {QStringLiteral("hdrCapable"), hdrCapable},
        {QStringLiteral("wideColorGamut"), wideColorGamut},
        {QStringLiteral("transfer"), transferName},
        {QStringLiteral("primaries"), primariesName},
        {QStringLiteral("minLuminanceNits"), minLuminanceNits},
        {QStringLiteral("maxLuminanceNits"), maxLuminanceNits},
        {QStringLiteral("referenceLuminanceNits"), referenceLuminanceNits},
        {QStringLiteral("targetMaxCll"), targetMaxCll},
        {QStringLiteral("targetMaxFall"), targetMaxFall},
    };
}

QJsonObject WaylandCapabilities::toJson() const {
    QJsonObject globalsObj;
    for (auto it = globals.cbegin(); it != globals.cend(); ++it) {
        globalsObj.insert(it.key(), static_cast<int>(it.value()));
    }
    QJsonArray activeArr;
    for (const QString &p : activeProtocols) {
        activeArr.append(p);
    }
    QJsonObject out{
        {QStringLiteral("connected"), connected},
        {QStringLiteral("globals"), globalsObj},
        {QStringLiteral("activeProtocols"), activeArr},
    };
    if (primaryColorOutput.valid) {
        out.insert(QStringLiteral("primaryColorOutput"), primaryColorOutput.toJson());
    }
    return out;
}

QStringList VulkanVideoCodecCaps::toCodecList() const {
    QStringList out;
    if (h264) out << QStringLiteral("h264");
    if (hevc8) out << QStringLiteral("hevc_8");
    if (hevc10) out << QStringLiteral("hevc_10");
    if (av1_8) out << QStringLiteral("av1_8");
    if (av1_10) out << QStringLiteral("av1_10");
    if (vp9_8) out << QStringLiteral("vp9_8");
    if (vp9_10) out << QStringLiteral("vp9_10");
    return out;
}

bool VulkanVideoCodecCaps::supports(const QString &codec, int bitDepth) const {
    if (bitDepth != 8 && bitDepth != 10) return false;
    const QString c = codec.trimmed().toLower();
    const bool is10 = bitDepth >= 10;
    if (c.contains(QStringLiteral("h264")) || c.contains(QStringLiteral("avc"))) {
        return !is10 && h264;
    }
    if (c.contains(QStringLiteral("hevc")) || c.contains(QStringLiteral("h265"))) {
        return is10 ? hevc10 : (hevc8 || hevc10);
    }
    if (c.contains(QStringLiteral("av1"))) {
        return is10 ? av1_10 : (av1_8 || av1_10);
    }
    if (c.contains(QStringLiteral("vp9"))) {
        return is10 ? vp9_10 : (vp9_8 || vp9_10);
    }
    return false;
}

QString GpuCapabilities::deviceUuidHex() const {
    return QString::fromLatin1(deviceUuid.toHex());
}

QJsonObject GpuCapabilities::toJson() const {
    QJsonArray vkCodecs;
    for (const QString &c : vulkanVideo.toCodecList()) {
        vkCodecs.append(c);
    }
    QJsonArray vaArr;
    for (const QString &p : vaapiProfiles) {
        vaArr.append(p);
    }
    return QJsonObject{
        {QStringLiteral("rhiBackend"), rhiBackend},
        {QStringLiteral("renderPath"), renderPath},
        {QStringLiteral("vulkanDevice"), vulkanDevice},
        {QStringLiteral("vulkanDeviceType"), vulkanDeviceType},
        {QStringLiteral("driverId"), driverIdName},
        {QStringLiteral("driverVersion"), driverVersion},
        {QStringLiteral("deviceUuid"), deviceUuidHex()},
        {QStringLiteral("renderNode"), renderNode},
        {QStringLiteral("vulkanVideoCodecs"), vkCodecs},
        {QStringLiteral("vaapiProfiles"), vaArr},
        {QStringLiteral("dmabufZeroCopy"), dmabufZeroCopy},
        {QStringLiteral("dp4aSupported"), dp4aSupported},
        {QStringLiteral("isSoftwareRasterizer"), isSoftwareRasterizer},
    };
}

QJsonObject SystemCapabilities::toJson() const {
    return QJsonObject{
        {QStringLiteral("env"), env.toJson()},
        {QStringLiteral("wayland"), wayland.toJson()},
        {QStringLiteral("gpu"), gpu.toJson()},
    };
}

PortalCapabilities CapabilityProbe::probePortalsFast(int timeoutMs) {
    PortalCapabilities caps;
    QDBusConnection sessionBus = QDBusConnection::sessionBus();
    if (sessionBus.isConnected()) {
        caps.sessionDbusAvailable = true;
        QDBusMessage hasOwner = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("/org/freedesktop/DBus"),
            QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("NameHasOwner"));
        hasOwner << QStringLiteral("org.freedesktop.portal.Desktop");
        const QDBusMessage ownerReply = sessionBus.call(hasOwner, QDBus::Block, timeoutMs);
        if (ownerReply.type() == QDBusMessage::ReplyMessage && !ownerReply.arguments().isEmpty()
            && ownerReply.arguments().first().toBool()) {
            caps.desktopPortalAvailable = true;
            caps.inhibitVersion = queryPortalInterfaceVersion(sessionBus, QStringLiteral("org.freedesktop.portal.Inhibit"), timeoutMs);
            caps.openUriVersion = queryPortalInterfaceVersion(sessionBus, QStringLiteral("org.freedesktop.portal.OpenURI"), timeoutMs);
            caps.fileChooserVersion = queryPortalInterfaceVersion(sessionBus, QStringLiteral("org.freedesktop.portal.FileChooser"), timeoutMs);
            caps.backgroundVersion = queryPortalInterfaceVersion(sessionBus, QStringLiteral("org.freedesktop.portal.Background"), timeoutMs);
            caps.globalShortcutsVersion = queryPortalInterfaceVersion(sessionBus, QStringLiteral("org.freedesktop.portal.GlobalShortcuts"), timeoutMs);
            caps.secretVersion = queryPortalInterfaceVersion(sessionBus, QStringLiteral("org.freedesktop.portal.Secret"), timeoutMs);
        }
    }

    QDBusConnection sysBus = QDBusConnection::systemBus();
    if (sysBus.isConnected()) {
        QDBusMessage hasColord = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("/org/freedesktop/DBus"),
            QStringLiteral("org.freedesktop.DBus"),
            QStringLiteral("NameHasOwner"));
        hasColord << QStringLiteral("org.freedesktop.ColorManager");
        const QDBusMessage colordReply = sysBus.call(hasColord, QDBus::Block, timeoutMs);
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
    case VK_DRIVER_ID_MESA_TURNIP: return QStringLiteral("turnip");
    case VK_DRIVER_ID_MESA_V3DV: return QStringLiteral("v3dv");
    case VK_DRIVER_ID_MESA_PANVK: return QStringLiteral("panvk");
#ifdef VK_DRIVER_ID_MESA_NVK
    case VK_DRIVER_ID_MESA_NVK: return QStringLiteral("nvk");
#endif
#ifdef VK_DRIVER_ID_MESA_HONEYKRISP
    case VK_DRIVER_ID_MESA_HONEYKRISP: return QStringLiteral("honeykrisp");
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

bool CapabilityProbe::probeVaapiProfiles(const QString &renderNodePath,
                                         QString *driverOut,
                                         QStringList *profilesOut) {
    if (driverOut) driverOut->clear();
    if (profilesOut) profilesOut->clear();
#ifdef Q_OS_UNIX
    QString node = renderNodePath;
    if (node.isEmpty()) {
        QDir driDir(QStringLiteral("/dev/dri"));
        const QStringList nodes = driDir.entryList({QStringLiteral("renderD*")},
                                                   QDir::System | QDir::Files | QDir::NoDotAndDotDot,
                                                   QDir::Name);
        if (!nodes.isEmpty()) {
            node = driDir.filePath(nodes.first());
        }
    }
    if (node.isEmpty()) return false;

    const int drmFd = ::open(node.toLocal8Bit().constData(), O_RDWR | O_CLOEXEC);
    if (drmFd < 0) return false;

    void *libva = ::dlopen("libva.so.2", RTLD_LAZY | RTLD_LOCAL);
    void *libvaDrm = ::dlopen("libva-drm.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!libva || !libvaDrm) {
        if (libvaDrm) ::dlclose(libvaDrm);
        if (libva) ::dlclose(libva);
        ::close(drmFd);
        return false;
    }

    using VaDisplay = void *;
    using VaStatus = int;
    using VaProfile = int;
    using VaEntrypoint = int;
    using VaMsgCb = void (*)(void *, const char *);
    using FnGetDisplayDrm = VaDisplay (*)(int);
    using FnSetCb = VaMsgCb (*)(VaDisplay, VaMsgCb, void *);
    using FnInitialize = VaStatus (*)(VaDisplay, int *, int *);
    using FnTerminate = VaStatus (*)(VaDisplay);
    using FnQueryVendor = const char *(*)(VaDisplay);
    using FnMaxNum = int (*)(VaDisplay);
    using FnQueryProfiles = VaStatus (*)(VaDisplay, VaProfile *, int *);
    using FnQueryEntrypoints = VaStatus (*)(VaDisplay, VaProfile, VaEntrypoint *, int *);

    auto fnGetDpy = reinterpret_cast<FnGetDisplayDrm>(::dlsym(libvaDrm, "vaGetDisplayDRM"));
    auto fnSetErr = reinterpret_cast<FnSetCb>(::dlsym(libva, "vaSetErrorCallback"));
    auto fnSetInfo = reinterpret_cast<FnSetCb>(::dlsym(libva, "vaSetInfoCallback"));
    auto fnInit = reinterpret_cast<FnInitialize>(::dlsym(libva, "vaInitialize"));
    auto fnTerm = reinterpret_cast<FnTerminate>(::dlsym(libva, "vaTerminate"));
    auto fnVendor = reinterpret_cast<FnQueryVendor>(::dlsym(libva, "vaQueryVendorString"));
    auto fnMaxProf = reinterpret_cast<FnMaxNum>(::dlsym(libva, "vaMaxNumProfiles"));
    auto fnMaxEp = reinterpret_cast<FnMaxNum>(::dlsym(libva, "vaMaxNumEntrypoints"));
    auto fnQueryProf = reinterpret_cast<FnQueryProfiles>(::dlsym(libva, "vaQueryConfigProfiles"));
    auto fnQueryEp = reinterpret_cast<FnQueryEntrypoints>(::dlsym(libva, "vaQueryConfigEntrypoints"));

    bool ok = false;
    if (fnGetDpy && fnInit && fnTerm && fnMaxProf && fnMaxEp && fnQueryProf && fnQueryEp) {
        VaDisplay dpy = fnGetDpy(drmFd);
        if (dpy) {
            if (fnSetErr) fnSetErr(dpy, silentVaLogCallback, nullptr);
            if (fnSetInfo) fnSetInfo(dpy, silentVaLogCallback, nullptr);
            int major = 0, minor = 0;
            if (fnInit(dpy, &major, &minor) == 0) {
                ok = true;
                if (driverOut && fnVendor) {
                    const char *v = fnVendor(dpy);
                    if (v) *driverOut = QString::fromUtf8(v);
                }
                const int maxP = std::clamp(fnMaxProf(dpy), 0, 256);
                const int maxE = std::clamp(fnMaxEp(dpy), 0, 64);
                if (profilesOut && maxP > 0 && maxE > 0) {
                    std::vector<VaProfile> profs(static_cast<size_t>(maxP));
                    int numP = 0;
                    if (fnQueryProf(dpy, profs.data(), &numP) == 0 && numP > 0) {
                        std::vector<VaEntrypoint> eps(static_cast<size_t>(maxE));
                        for (int i = 0; i < numP; ++i) {
                            const QString pName = vaProfileToString(profs[static_cast<size_t>(i)]);
                            if (pName.isEmpty()) continue;
                            int numE = 0;
                            if (fnQueryEp(dpy, profs[static_cast<size_t>(i)], eps.data(), &numE) == 0) {
                                for (int e = 0; e < numE; ++e) {
                                    if (eps[static_cast<size_t>(e)] == 1) { // VAEntrypointVLD
                                        if (!profilesOut->contains(pName)) {
                                            profilesOut->append(pName);
                                        }
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
                fnTerm(dpy);
            }
        }
    }

    ::dlclose(libvaDrm);
    ::dlclose(libva);
    ::close(drmFd);
    return ok;
#else
    Q_UNUSED(renderNodePath);
    return false;
#endif
}

bool CapabilityProbe::probeNvdecRuntime() {
#ifdef Q_OS_UNIX
    void *h = ::dlopen("libnvcuvid.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!h) return false;
    const bool hasFn = (::dlsym(h, "cuvidCreateDecoder") != nullptr);
    ::dlclose(h);
    return hasFn;
#else
    return false;
#endif
}

bool CapabilityProbe::probeV4l2StatelessDecoders() {
#if defined(Q_OS_UNIX) && defined(__linux__)
    QDir devDir(QStringLiteral("/dev"));
    const QStringList nodes = devDir.entryList({QStringLiteral("video*")},
                                               QDir::System | QDir::Files | QDir::NoDotAndDotDot);
    for (const QString &name : nodes) {
        const QString fullPath = devDir.filePath(name);
        const int fd = ::open(fullPath.toLocal8Bit().constData(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        v4l2_capability cap{};
        const bool ok = (::ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0);
        ::close(fd);
        if (!ok) continue;
        const uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
        if ((caps & V4L2_CAP_VIDEO_M2M_MPLANE) || (caps & V4L2_CAP_VIDEO_M2M)) {
            return true;
        }
    }
#endif
    return false;
}

GpuCapabilities CapabilityProbe::probeGpu(uint32_t preferredVendorId,
                                          uint32_t preferredDeviceId,
                                          const QByteArray &preferredUuid,
                                          const QString &rhiBackend,
                                          const QString &renderPath) {
    GpuCapabilities out;
    out.rhiBackend = rhiBackend;
    out.renderPath = renderPath;
    out.v4l2DecodeAvailable = probeV4l2StatelessDecoders();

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
    if (vkCreateInstance(&ci, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        out.vulkanDevice = QStringLiteral("none");
        out.vulkanDeviceType = QStringLiteral("none");
        out.isSoftwareRasterizer = true;
        return out;
    }

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    if (count == 0) {
        vkDestroyInstance(instance, nullptr);
        out.vulkanDevice = QStringLiteral("none");
        out.vulkanDeviceType = QStringLiteral("none");
        out.isSoftwareRasterizer = true;
        return out;
    }

    std::vector<VkPhysicalDevice> devs(count);
    vkEnumeratePhysicalDevices(instance, &count, devs.data());

    auto fnQueryVideoCaps = reinterpret_cast<PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR>(
        vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR"));

    int bestScore = -1;
    GpuCapabilities bestCaps = out;

    for (VkPhysicalDevice dev : devs) {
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
        const QByteArray devUuid(reinterpret_cast<const char *>(idProps.deviceUUID), VK_UUID_SIZE);
        const QByteArray drvUuid(reinterpret_cast<const char *>(idProps.driverUUID), VK_UUID_SIZE);

        int score = 0;
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score += 1000;
        else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score += 700;
        else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU) score += 300;
        else if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) score += 50;

        if (!preferredUuid.isEmpty() && devUuid == preferredUuid) {
            score += 20000;
        } else if (preferredVendorId != 0 && p.vendorID == preferredVendorId
                   && (preferredDeviceId == 0 || p.deviceID == preferredDeviceId)) {
            score += 10000;
        }

        if (score <= bestScore) {
            continue;
        }

        GpuCapabilities cand;
        cand.rhiBackend = rhiBackend;
        cand.renderPath = renderPath;
        cand.vulkanDevice = QString::fromUtf8(p.deviceName);
        cand.vulkanDeviceType = vkDeviceTypeToString(p.deviceType);
        cand.vendorId = p.vendorID;
        cand.deviceId = p.deviceID;
        cand.driverId = static_cast<uint32_t>(driverProps.driverID);
        cand.driverIdName = driverIdToName(cand.driverId, p.vendorID,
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
        cand.deviceUuid = devUuid;
        cand.driverUuid = drvUuid;
        if (hasDrmProps && drmProps.hasRender) {
            cand.drmRenderMajor = drmProps.renderMajor;
            cand.drmRenderMinor = drmProps.renderMinor;
            cand.renderNode = resolveDrmRenderNode(drmProps.renderMajor, drmProps.renderMinor);
        }

        cand.dmabufZeroCopy = hasExtMemFd && hasExtMemDmabuf && hasDrmMod;
        cand.externalSemaphoreFd = hasExtSemFd;
        cand.samplerYcbcrConversion = (p.apiVersion >= VK_API_VERSION_1_1) || hasYcbcrExt;
        cand.presentTiming = hasPresentTiming;
        cand.nvOpticalFlowSupported = hasNvOf;
        cand.isSoftwareRasterizer = (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
                                    || (cand.driverIdName == QStringLiteral("lavapipe"));
        cand.v4l2DecodeAvailable = out.v4l2DecodeAvailable;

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

        // True per-codec, per-bit-depth Vulkan Video capability verification (not extension-name guessing!)
        if (hasVkVideoQueue && fnQueryVideoCaps) {
#ifdef VK_KHR_video_decode_h264
            if (hasVkH264) {
                VkVideoDecodeH264ProfileInfoKHR h264Prof{};
                h264Prof.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR;
                h264Prof.stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
                h264Prof.pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR;

                VkVideoProfileInfoKHR prof{};
                prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
                prof.pNext = &h264Prof;
                prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
                prof.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
                prof.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
                prof.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;

                VkVideoDecodeH264CapabilitiesKHR h264Caps{};
                h264Caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR;
                cand.vulkanVideo.h264 = queryVkVideoProfile(fnQueryVideoCaps, dev, prof, &h264Caps);
            }
#else
            Q_UNUSED(hasVkH264);
#endif
#ifdef VK_KHR_video_decode_h265
            if (hasVkH265) {
                auto probeHevc = [&](StdVideoH265ProfileIdc idc, VkVideoComponentBitDepthFlagsKHR depth) {
                    VkVideoDecodeH265ProfileInfoKHR h265Prof{};
                    h265Prof.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR;
                    h265Prof.stdProfileIdc = idc;

                    VkVideoProfileInfoKHR prof{};
                    prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
                    prof.pNext = &h265Prof;
                    prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
                    prof.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
                    prof.lumaBitDepth = depth;
                    prof.chromaBitDepth = depth;

                    VkVideoDecodeH265CapabilitiesKHR h265Caps{};
                    h265Caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR;
                    return queryVkVideoProfile(fnQueryVideoCaps, dev, prof, &h265Caps);
                };
                cand.vulkanVideo.hevc8 = probeHevc(STD_VIDEO_H265_PROFILE_IDC_MAIN, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR);
                cand.vulkanVideo.hevc10 = probeHevc(STD_VIDEO_H265_PROFILE_IDC_MAIN_10, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR);
            }
#else
            Q_UNUSED(hasVkH265);
#endif
#ifdef VK_KHR_video_decode_av1
            if (hasVkAv1) {
                auto probeAv1 = [&](VkVideoComponentBitDepthFlagsKHR depth) {
                    VkVideoDecodeAV1ProfileInfoKHR av1Prof{};
                    av1Prof.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR;
                    av1Prof.stdProfile = STD_VIDEO_AV1_PROFILE_MAIN;
                    av1Prof.filmGrainSupport = VK_FALSE;

                    VkVideoProfileInfoKHR prof{};
                    prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
                    prof.pNext = &av1Prof;
                    prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
                    prof.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
                    prof.lumaBitDepth = depth;
                    prof.chromaBitDepth = depth;

                    VkVideoDecodeAV1CapabilitiesKHR av1Caps{};
                    av1Caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR;
                    return queryVkVideoProfile(fnQueryVideoCaps, dev, prof, &av1Caps);
                };
                cand.vulkanVideo.av1_8 = probeAv1(VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR);
                cand.vulkanVideo.av1_10 = probeAv1(VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR);
            }
#else
            Q_UNUSED(hasVkAv1);
#endif
#ifdef VK_KHR_video_decode_vp9
            if (hasVkVp9) {
                auto probeVp9 = [&](StdVideoVP9Profile vp9Idc, VkVideoComponentBitDepthFlagsKHR depth) {
                    VkVideoDecodeVP9ProfileInfoKHR vp9Prof{};
                    vp9Prof.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR;
                    vp9Prof.stdProfile = vp9Idc;

                    VkVideoProfileInfoKHR prof{};
                    prof.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
                    prof.pNext = &vp9Prof;
                    prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
                    prof.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
                    prof.lumaBitDepth = depth;
                    prof.chromaBitDepth = depth;

                    VkVideoDecodeVP9CapabilitiesKHR vp9Caps{};
                    vp9Caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR;
                    return queryVkVideoProfile(fnQueryVideoCaps, dev, prof, &vp9Caps);
                };
                cand.vulkanVideo.vp9_8 = probeVp9(STD_VIDEO_VP9_PROFILE_0, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR);
                cand.vulkanVideo.vp9_10 = probeVp9(STD_VIDEO_VP9_PROFILE_2, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR);
            }
#else
            Q_UNUSED(hasVkVp9);
#endif
        }

        bestScore = score;
        bestCaps = std::move(cand);
    }

    vkDestroyInstance(instance, nullptr);

    // Probe VA-API / NVDEC strictly for the active GPU without spawning external subprocesses!
    if (!bestCaps.isSoftwareRasterizer) {
        if (bestCaps.vendorId == 0x10DEu) {
            bestCaps.nvdecAvailable = probeNvdecRuntime();
        }
        // Only run VA-API probe on non-NVIDIA DRM render nodes (NVIDIA has no official native VA-API)
        if (bestCaps.vendorId != 0x10DEu && !bestCaps.renderNode.isEmpty()) {
            bestCaps.vaapiAvailable = probeVaapiProfiles(bestCaps.renderNode,
                                                         &bestCaps.vaapiDriver,
                                                         &bestCaps.vaapiProfiles);
        }
    }

    return bestCaps;
}

} // namespace luma
