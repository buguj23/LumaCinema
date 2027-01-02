#include "display/WaylandDisplayAdapter.hpp"

#include <QAbstractEventDispatcher>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QQuickWindow>
#include <QScreen>
#include <QSocketNotifier>
#include <QTimer>
#include <QVariantMap>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

#ifdef Q_OS_UNIX
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#ifdef LUMA_HAS_WAYLAND_NATIVE
#include <qpa/qplatformnativeinterface.h>
#include <wayland-client.h>

#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
#include "wayland-color-management-v1-client-protocol.h"
#endif
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
#include "wayland-color-representation-v1-client-protocol.h"
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
#include "wayland-presentation-time-client-protocol.h"
#endif
#ifdef LUMA_HAS_WL_LINUX_DMABUF
#include "wayland-linux-dmabuf-v1-client-protocol.h"
#endif
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
#include "wayland-idle-inhibit-unstable-v1-client-protocol.h"
#endif
#ifdef LUMA_HAS_WL_CONTENT_TYPE
#include "wayland-content-type-v1-client-protocol.h"
#endif
#ifdef LUMA_HAS_WL_BG_EFFECT
#include "wayland-ext-background-effect-v1-client-protocol.h"
#endif
#ifdef LUMA_HAS_WL_FRACTIONAL_SCALE
#include "wayland-fractional-scale-v1-client-protocol.h"
#endif
#ifdef LUMA_HAS_WL_VIEWPORTER
#include "wayland-viewporter-client-protocol.h"
#endif
#endif

namespace luma {

namespace {

#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WL_COLOR_MANAGEMENT)
QString cmPrimariesName(uint32_t named) {
    switch (named) {
    case WP_COLOR_MANAGER_V1_PRIMARIES_SRGB: return QStringLiteral("bt.709");
    case WP_COLOR_MANAGER_V1_PRIMARIES_BT2020: return QStringLiteral("bt.2020");
    case WP_COLOR_MANAGER_V1_PRIMARIES_DCI_P3: return QStringLiteral("dci-p3");
    case WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3: return QStringLiteral("display-p3");
    case WP_COLOR_MANAGER_V1_PRIMARIES_ADOBE_RGB: return QStringLiteral("adobe");
    case WP_COLOR_MANAGER_V1_PRIMARIES_NTSC: return QStringLiteral("bt.601-525");
    case WP_COLOR_MANAGER_V1_PRIMARIES_PAL: return QStringLiteral("bt.601-625");
    default: return QStringLiteral("custom");
    }
}

QString cmTransferName(uint32_t tf) {
    switch (tf) {
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886: return QStringLiteral("bt.1886");
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22: return QStringLiteral("gamma2.2");
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA28: return QStringLiteral("gamma2.8");
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR: return QStringLiteral("linear");
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB: return QStringLiteral("srgb");
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_SRGB: return QStringLiteral("scrgb");
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ: return QStringLiteral("pq");
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG: return QStringLiteral("hlg");
#ifdef WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4: return QStringLiteral("gamma2.4");
#endif
    default: return QStringLiteral("unknown");
    }
}
#endif

} // namespace

struct WaylandDisplayAdapter::Impl {
    WaylandDisplayAdapter *owner = nullptr;
    QPointer<QQuickWindow> window;

#ifdef LUMA_HAS_WAYLAND_NATIVE
    enum class InitSyncStage {
        Idle,
        GlobalsSync,
        InitialEventsSync,
        ColorInfoSync,
        Complete,
    };

    wl_display *display = nullptr;
    wl_display *wrappedDisplay = nullptr;
    wl_event_queue *eventQueue = nullptr;
    wl_registry *registry = nullptr;
    wl_callback *initSyncCallback = nullptr;
    InitSyncStage initSyncStage = InitSyncStage::Idle;
    bool externalDisplay = false;
    bool destroying = false;
    QSocketNotifier *externalSocketNotifier = nullptr;
    QTimer *syncPumpTimer = nullptr;
    QMetaObject::Connection awakeConn;
    QMetaObject::Connection aboutToBlockConn;

    wl_compositor *compositor = nullptr;
    uint32_t compositorName = 0;
    wl_subcompositor *subcompositor = nullptr;
    uint32_t subcompositorName = 0;
    wl_surface *boundSurface = nullptr;
    wl_surface *externalParentSurface = nullptr;

    struct TrackedOutput {
        Impl *parent = nullptr;
        uint32_t globalName = 0;
        wl_output *output = nullptr;
        QString connectorName;
        double refreshHz = 60.0;
        WaylandColorOutputInfo colorInfo;
        QByteArray iccBytes;
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
        wp_color_management_output_v1 *cmOutput = nullptr;
        wp_image_description_v1 *pendingDesc = nullptr;
        wp_image_description_info_v1 *pendingInfo = nullptr;
#endif
        void cleanupColor() {
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
            if (pendingInfo) {
                wp_image_description_info_v1_destroy(pendingInfo);
                pendingInfo = nullptr;
            }
            if (pendingDesc) {
                wp_image_description_v1_destroy(pendingDesc);
                pendingDesc = nullptr;
            }
            if (cmOutput) {
                wp_color_management_output_v1_destroy(cmOutput);
                cmOutput = nullptr;
            }
#endif
        }

        ~TrackedOutput() {
            cleanupColor();
            if (output) {
                if (wl_output_get_version(output) >= WL_OUTPUT_RELEASE_SINCE_VERSION) {
                    wl_output_release(output);
                } else {
                    wl_output_destroy(output);
                }
                output = nullptr;
            }
        }
    };
    std::vector<std::unique_ptr<TrackedOutput>> outputs;

    // Reverse lookup map from registry global name -> interface string for global_remove
    QMap<uint32_t, QString> globalNamesById;

#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
    wp_color_manager_v1 *colorMgr = nullptr;
    uint32_t colorMgrName = 0;
#endif

#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
    wp_color_representation_manager_v1 *colorReprMgr = nullptr;
    uint32_t colorReprMgrName = 0;
#endif

#ifdef LUMA_HAS_WL_PRESENTATION_TIME
    struct PendingFeedback {
        Impl *parent = nullptr;
        struct wp_presentation_feedback *fb = nullptr;
    };
    wp_presentation *presentation = nullptr;
    uint32_t presentationName = 0;
    uint32_t presentationClockId = 0;
    std::vector<std::unique_ptr<PendingFeedback>> pendingFeedbacks;
#endif

#ifdef LUMA_HAS_WL_LINUX_DMABUF
    zwp_linux_dmabuf_v1 *dmabuf = nullptr;
    uint32_t dmabufName = 0;
    zwp_linux_dmabuf_feedback_v1 *dmabufFeedback = nullptr;
    struct RawFormatEntry {
        uint32_t fourcc;
        uint32_t pad;
        uint64_t modifier;
    };
    std::vector<RawFormatEntry> dmabufTable;
    QVector<WaylandDmabufFormat> stagedDmabufFormats;
    bool currentTrancheScanout = false;
    std::vector<uint16_t> currentTrancheIndices;
#endif

#ifdef LUMA_HAS_WL_IDLE_INHIBIT
    zwp_idle_inhibit_manager_v1 *idleInhibitMgr = nullptr;
    zwp_idle_inhibitor_v1 *idleInhibitor = nullptr;
    uint32_t idleInhibitName = 0;
#endif

#ifdef LUMA_HAS_WL_CONTENT_TYPE
    wp_content_type_manager_v1 *contentTypeMgr = nullptr;
    wp_content_type_v1 *contentTypeSurf = nullptr;
    uint32_t contentTypeName = 0;
#endif

#ifdef LUMA_HAS_WL_BG_EFFECT
    ext_background_effect_manager_v1 *bgEffectMgr = nullptr;
    ext_background_effect_surface_v1 *bgEffectSurf = nullptr;
    uint32_t bgEffectName = 0;
    bool bgEffectSupportsBlur = false;
#endif

#ifdef LUMA_HAS_WL_FRACTIONAL_SCALE
    wp_fractional_scale_manager_v1 *fractionalScaleMgr = nullptr;
    uint32_t fractionalScaleMgrName = 0;
#endif

#ifdef LUMA_HAS_WL_VIEWPORTER
    wp_viewporter *viewporter = nullptr;
    uint32_t viewporterName = 0;
#endif

    wl_surface *currentSurface() const {
        if (!window) return externalParentSurface;
        auto *pni = QGuiApplication::platformNativeInterface();
        if (!pni) return externalParentSurface;
        auto *surf = static_cast<wl_surface *>(
            pni->nativeResourceForWindow(QByteArrayLiteral("surface"), window));
        return surf ? surf : externalParentSurface;
    }

    void releaseSurfaceObjects() {
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
        for (auto &pf : pendingFeedbacks) {
            if (pf && pf->fb) {
                wp_presentation_feedback_destroy(pf->fb);
                pf->fb = nullptr;
            }
        }
        pendingFeedbacks.clear();
#endif
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
        if (idleInhibitor) {
            zwp_idle_inhibitor_v1_destroy(idleInhibitor);
            idleInhibitor = nullptr;
        }
#endif
#ifdef LUMA_HAS_WL_CONTENT_TYPE
        if (contentTypeSurf) {
            wp_content_type_v1_destroy(contentTypeSurf);
            contentTypeSurf = nullptr;
        }
#endif
#ifdef LUMA_HAS_WL_BG_EFFECT
        if (bgEffectSurf) {
            ext_background_effect_surface_v1_destroy(bgEffectSurf);
            bgEffectSurf = nullptr;
        }
#endif
        boundSurface = nullptr;
    }

#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
    static void onCmSupportedIntent(void *, wp_color_manager_v1 *, uint32_t) {}
    static void onCmSupportedFeature(void *, wp_color_manager_v1 *, uint32_t) {}
    static void onCmSupportedTfNamed(void *, wp_color_manager_v1 *, uint32_t) {}
    static void onCmSupportedPrimariesNamed(void *, wp_color_manager_v1 *, uint32_t) {}
    static void onCmDone(void *, wp_color_manager_v1 *) {}

    static void onImgDescInfoDone(void *data, wp_image_description_info_v1 *info) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (!out) return;
        out->colorInfo.valid = true;
        out->colorInfo.outputName = out->connectorName;
        if (out->colorInfo.transferName == QStringLiteral("pq")
            || out->colorInfo.transferName == QStringLiteral("hlg")
            || out->colorInfo.transferName == QStringLiteral("scrgb")
            || out->colorInfo.maxLuminanceNits > 250.0) {
            out->colorInfo.hdrCapable = true;
        }
        if (out->colorInfo.primariesName == QStringLiteral("display-p3")
            || out->colorInfo.primariesName == QStringLiteral("dci-p3")
            || out->colorInfo.primariesName == QStringLiteral("bt.2020")
            || out->colorInfo.primariesName == QStringLiteral("adobe")
            || out->colorInfo.hdrCapable) {
            out->colorInfo.wideColorGamut = true;
        }
        if (out->pendingInfo == info) {
            wp_image_description_info_v1_destroy(info);
            out->pendingInfo = nullptr;
        }
        if (out->pendingDesc) {
            wp_image_description_v1_destroy(out->pendingDesc);
            out->pendingDesc = nullptr;
        }
        if (out->parent && out->parent->owner) {
            out->parent->owner->syncOutputMetricsFromActiveScreen();
        }
    }

    static void onImgDescInfoIccFile(void *data, wp_image_description_info_v1 *,
                                     int32_t fd, uint32_t size) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (fd < 0) return;
#ifdef Q_OS_UNIX
        constexpr uint32_t kMaxIccBytes = 8u * 1024u * 1024u;
        if (out && size >= 132 && size <= kMaxIccBytes) {
            void *mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (mapped != MAP_FAILED) {
                out->iccBytes = QByteArray(static_cast<const char *>(mapped), static_cast<qsizetype>(size));
                ::munmap(mapped, size);
            }
        }
        ::close(fd);
#else
        Q_UNUSED(out);
        Q_UNUSED(size);
#endif
    }

    static void onImgDescInfoPrimaries(void *data, wp_image_description_info_v1 *,
                                       int32_t rx, int32_t ry, int32_t gx, int32_t gy,
                                       int32_t bx, int32_t by, int32_t wx, int32_t wy) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (!out) return;
        out->colorInfo.rx = static_cast<double>(rx) / 1000000.0;
        out->colorInfo.ry = static_cast<double>(ry) / 1000000.0;
        out->colorInfo.gx = static_cast<double>(gx) / 1000000.0;
        out->colorInfo.gy = static_cast<double>(gy) / 1000000.0;
        out->colorInfo.bx = static_cast<double>(bx) / 1000000.0;
        out->colorInfo.by = static_cast<double>(by) / 1000000.0;
        out->colorInfo.wx = static_cast<double>(wx) / 1000000.0;
        out->colorInfo.wy = static_cast<double>(wy) / 1000000.0;
    }

    static void onImgDescInfoPrimariesNamed(void *data, wp_image_description_info_v1 *, uint32_t named) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (out) out->colorInfo.primariesName = cmPrimariesName(named);
    }

    static void onImgDescInfoTfPower(void *data, wp_image_description_info_v1 *, uint32_t eexp) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (out && out->colorInfo.transferName.isEmpty()) {
            out->colorInfo.transferName = QStringLiteral("gamma%1").arg(static_cast<double>(eexp) / 10000.0, 0, 'f', 2);
        }
    }

    static void onImgDescInfoTfNamed(void *data, wp_image_description_info_v1 *, uint32_t tf) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (out) out->colorInfo.transferName = cmTransferName(tf);
    }

    static void onImgDescInfoLuminances(void *data, wp_image_description_info_v1 *,
                                        uint32_t minLum, uint32_t maxLum, uint32_t refLum) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (!out) return;
        out->colorInfo.minLuminanceNits = static_cast<double>(minLum) / 10000.0;
        out->colorInfo.maxLuminanceNits = static_cast<double>(maxLum);
        out->colorInfo.referenceLuminanceNits = refLum > 0 ? static_cast<double>(refLum) : 203.0;
    }

    static void onImgDescInfoTargetPrimaries(void *data, wp_image_description_info_v1 *,
                                             int32_t rx, int32_t ry, int32_t gx, int32_t gy,
                                             int32_t bx, int32_t by, int32_t wx, int32_t wy) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (!out) return;
        out->colorInfo.rx = static_cast<double>(rx) / 1000000.0;
        out->colorInfo.ry = static_cast<double>(ry) / 1000000.0;
        out->colorInfo.gx = static_cast<double>(gx) / 1000000.0;
        out->colorInfo.gy = static_cast<double>(gy) / 1000000.0;
        out->colorInfo.bx = static_cast<double>(bx) / 1000000.0;
        out->colorInfo.by = static_cast<double>(by) / 1000000.0;
        out->colorInfo.wx = static_cast<double>(wx) / 1000000.0;
        out->colorInfo.wy = static_cast<double>(wy) / 1000000.0;
    }

    static void onImgDescInfoTargetLuminance(void *data, wp_image_description_info_v1 *,
                                             uint32_t minLum, uint32_t maxLum) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (!out) return;
        if (maxLum > 0) out->colorInfo.maxLuminanceNits = static_cast<double>(maxLum);
        out->colorInfo.minLuminanceNits = static_cast<double>(minLum) / 10000.0;
    }

    static void onImgDescInfoTargetMaxCll(void *data, wp_image_description_info_v1 *, uint32_t maxCll) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (out) out->colorInfo.targetMaxCll = static_cast<double>(maxCll);
    }

    static void onImgDescInfoTargetMaxFall(void *data, wp_image_description_info_v1 *, uint32_t maxFall) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (out) out->colorInfo.targetMaxFall = static_cast<double>(maxFall);
    }

    static void requestInfoForReadyDesc(TrackedOutput *out, wp_image_description_v1 *desc) {
        if (!out || !desc) return;
        if (out->pendingInfo) {
            wp_image_description_info_v1_destroy(out->pendingInfo);
            out->pendingInfo = nullptr;
        }
        out->pendingInfo = wp_image_description_v1_get_information(desc);
        if (out->pendingInfo) {
            static const wp_image_description_info_v1_listener kInfoListener = {
                &Impl::onImgDescInfoDone,
                &Impl::onImgDescInfoIccFile,
                &Impl::onImgDescInfoPrimaries,
                &Impl::onImgDescInfoPrimariesNamed,
                &Impl::onImgDescInfoTfPower,
                &Impl::onImgDescInfoTfNamed,
                &Impl::onImgDescInfoLuminances,
                &Impl::onImgDescInfoTargetPrimaries,
                &Impl::onImgDescInfoTargetLuminance,
                &Impl::onImgDescInfoTargetMaxCll,
                &Impl::onImgDescInfoTargetMaxFall,
            };
            wp_image_description_info_v1_add_listener(out->pendingInfo, &kInfoListener, out);
        }
    }

    static void onImgDescFailed(void *data, wp_image_description_v1 *desc, uint32_t, const char *) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (out && out->pendingDesc == desc) {
            wp_image_description_v1_destroy(desc);
            out->pendingDesc = nullptr;
        }
    }

    static void onImgDescReady(void *data, wp_image_description_v1 *desc, uint32_t) {
        requestInfoForReadyDesc(static_cast<TrackedOutput *>(data), desc);
    }

#ifdef WP_IMAGE_DESCRIPTION_V1_READY2_SINCE_VERSION
    static void onImgDescReady2(void *data, wp_image_description_v1 *desc, uint32_t, uint32_t) {
        requestInfoForReadyDesc(static_cast<TrackedOutput *>(data), desc);
    }
#endif

    void queryOutputImageDescription(TrackedOutput *out) {
        if (!out || !out->cmOutput) return;
        if (out->pendingInfo) {
            wp_image_description_info_v1_destroy(out->pendingInfo);
            out->pendingInfo = nullptr;
        }
        if (out->pendingDesc) {
            wp_image_description_v1_destroy(out->pendingDesc);
            out->pendingDesc = nullptr;
        }
        out->colorInfo = WaylandColorOutputInfo{};
        out->colorInfo.outputName = out->connectorName;
        out->pendingDesc = wp_color_management_output_v1_get_image_description(out->cmOutput);
        if (out->pendingDesc) {
            static const wp_image_description_v1_listener kDescListener = {
                &Impl::onImgDescFailed,
                &Impl::onImgDescReady,
#ifdef WP_IMAGE_DESCRIPTION_V1_READY2_SINCE_VERSION
                &Impl::onImgDescReady2,
#endif
            };
            wp_image_description_v1_add_listener(out->pendingDesc, &kDescListener, out);
        }
    }

    static void onCmOutputDescChanged(void *data, wp_color_management_output_v1 *) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (out && out->parent) {
            out->parent->queryOutputImageDescription(out);
        }
    }

    void attachColorManagerToOutput(TrackedOutput *out) {
        if (!colorMgr || !out || !out->output || out->cmOutput) return;
        out->cmOutput = wp_color_manager_v1_get_output(colorMgr, out->output);
        if (out->cmOutput) {
            static const wp_color_management_output_v1_listener kOutListener = {
                &Impl::onCmOutputDescChanged,
            };
            wp_color_management_output_v1_add_listener(out->cmOutput, &kOutListener, out);
            queryOutputImageDescription(out);
        }
    }
#endif

#ifdef LUMA_HAS_WL_PRESENTATION_TIME
    static void onPresentationClockId(void *data, wp_presentation *, uint32_t clkId) {
        auto *impl = static_cast<Impl *>(data);
        if (impl) impl->presentationClockId = clkId;
    }

    static void onFeedbackSyncOutput(void *, struct wp_presentation_feedback *, wl_output *) {}

    static void onFeedbackPresented(void *data, struct wp_presentation_feedback *fb,
                                    uint32_t tvSecHi, uint32_t tvSecLo, uint32_t tvNsec,
                                    uint32_t refreshNs, uint32_t seqHi, uint32_t seqLo,
                                    uint32_t flags) {
        auto *pf = static_cast<PendingFeedback *>(data);
        if (!pf || !pf->parent) return;
        Impl *impl = pf->parent;

        PresentationFeedbackEvent ev;
        const uint64_t sec = (static_cast<uint64_t>(tvSecHi) << 32) | static_cast<uint64_t>(tvSecLo);
        ev.presentedNs = sec * 1000000000ULL + static_cast<uint64_t>(tvNsec);
        ev.refreshNs = static_cast<uint64_t>(refreshNs);
        ev.sequence = (static_cast<uint64_t>(seqHi) << 32) | static_cast<uint64_t>(seqLo);
        ev.zeroCopy = (flags & WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY) != 0;
        ev.vsync = (flags & WP_PRESENTATION_FEEDBACK_KIND_VSYNC) != 0;
        ev.hwClock = (flags & WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK) != 0;
        ev.discarded = false;

        if (impl->owner) {
            if (ev.refreshNs > 1000000ULL && ev.refreshNs < 100000000ULL) {
                impl->owner->m_metrics.refreshNs = ev.refreshNs;
                impl->owner->m_metrics.refreshHz = 1e9 / static_cast<double>(ev.refreshNs);
                impl->owner->m_hasPresentationRefresh = true;
            }
            emit impl->owner->presentationFeedback(ev);
        }

        wp_presentation_feedback_destroy(fb);
        pf->fb = nullptr;
        auto &vec = impl->pendingFeedbacks;
        vec.erase(std::remove_if(vec.begin(), vec.end(),
                                 [pf](const auto &p) { return p.get() == pf; }),
                  vec.end());
    }

    static void onFeedbackDiscarded(void *data, struct wp_presentation_feedback *fb) {
        auto *pf = static_cast<PendingFeedback *>(data);
        if (!pf || !pf->parent) return;
        Impl *impl = pf->parent;

        PresentationFeedbackEvent ev;
        ev.discarded = true;
        if (impl->owner) {
            emit impl->owner->presentationFeedback(ev);
        }

        wp_presentation_feedback_destroy(fb);
        pf->fb = nullptr;
        auto &vec = impl->pendingFeedbacks;
        vec.erase(std::remove_if(vec.begin(), vec.end(),
                                 [pf](const auto &p) { return p.get() == pf; }),
                  vec.end());
    }
#endif

#ifdef LUMA_HAS_WL_LINUX_DMABUF
    static void onDmabufFormatTable(void *data, zwp_linux_dmabuf_feedback_v1 *,
                                    int32_t fd, uint32_t size) {
        auto *impl = static_cast<Impl *>(data);
        if (fd < 0) return;
#ifdef Q_OS_UNIX
        constexpr uint32_t kMaxTableBytes = 4u * 1024u * 1024u;
        if (impl && size >= 16 && size <= kMaxTableBytes) {
            void *mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (mapped != MAP_FAILED) {
                const size_t count = size / 16u;
                impl->dmabufTable.resize(count);
                std::memcpy(impl->dmabufTable.data(), mapped, count * 16u);
                ::munmap(mapped, size);
            }
        }
        ::close(fd);
#else
        Q_UNUSED(impl);
        Q_UNUSED(size);
#endif
    }

    static void onDmabufMainDevice(void *data, zwp_linux_dmabuf_feedback_v1 *, wl_array *devArr) {
        auto *impl = static_cast<Impl *>(data);
        if (!impl || !impl->owner || !devArr || devArr->size < sizeof(dev_t)) return;
        dev_t devId = 0;
        std::memcpy(&devId, devArr->data, sizeof(dev_t));
        impl->owner->m_caps.dmabufMainDevice = static_cast<uint64_t>(devId);
    }

    static void onDmabufTrancheTargetDevice(void *, zwp_linux_dmabuf_feedback_v1 *, wl_array *) {}

    static void onDmabufTrancheFlags(void *data, zwp_linux_dmabuf_feedback_v1 *, uint32_t flags) {
        auto *impl = static_cast<Impl *>(data);
        if (impl) {
            impl->currentTrancheScanout = (flags & ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT) != 0;
        }
    }

    static void onDmabufTrancheFormats(void *data, zwp_linux_dmabuf_feedback_v1 *, wl_array *indices) {
        auto *impl = static_cast<Impl *>(data);
        if (!impl || !indices) return;
        const size_t count = indices->size / sizeof(uint16_t);
        const auto *raw = static_cast<const uint16_t *>(indices->data);
        impl->currentTrancheIndices.assign(raw, raw + count);
    }

    static void onDmabufTrancheDone(void *data, zwp_linux_dmabuf_feedback_v1 *) {
        auto *impl = static_cast<Impl *>(data);
        if (!impl) return;
        for (uint16_t idx : impl->currentTrancheIndices) {
            if (idx < impl->dmabufTable.size()) {
                const auto &entry = impl->dmabufTable[idx];
                impl->stagedDmabufFormats.append(WaylandDmabufFormat{
                    entry.fourcc,
                    entry.modifier,
                    impl->currentTrancheScanout,
                });
            }
        }
        impl->currentTrancheIndices.clear();
        impl->currentTrancheScanout = false;
    }

    static void onDmabufDone(void *data, zwp_linux_dmabuf_feedback_v1 *) {
        auto *impl = static_cast<Impl *>(data);
        if (!impl || !impl->owner) return;
        impl->owner->m_caps.dmabufFormats = impl->stagedDmabufFormats;
        impl->stagedDmabufFormats.clear();
    }
#endif

#ifdef LUMA_HAS_WL_BG_EFFECT
    static void onBgCapabilities(void *data, ext_background_effect_manager_v1 *, uint32_t caps) {
        auto *impl = static_cast<Impl *>(data);
        if (!impl) return;
        impl->bgEffectSupportsBlur = (caps & EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR) != 0;
        if (impl->owner && impl->owner->m_connected) {
            impl->owner->recomputeCapabilities(true);
        }
    }
#endif

    // wl_output listener (tracks connector name + native refresh rate)
    static void onOutputGeometry(void *, wl_output *, int32_t, int32_t, int32_t, int32_t,
                                 int32_t, const char *, const char *, int32_t) {}
    static void onOutputMode(void *data, wl_output *, uint32_t flags, int32_t, int32_t, int32_t refreshMHz) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (out && (flags & WL_OUTPUT_MODE_CURRENT) && refreshMHz > 0) {
            out->refreshHz = static_cast<double>(refreshMHz) / 1000.0;
        }
    }
    static void onOutputDone(void *data, wl_output *) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (out && out->parent && out->parent->owner) {
            out->parent->owner->syncOutputMetricsFromActiveScreen();
        }
    }
    static void onOutputScale(void *, wl_output *, int32_t) {}
    static void onOutputName(void *data, wl_output *, const char *name) {
        auto *out = static_cast<TrackedOutput *>(data);
        if (out && name) {
            out->connectorName = QString::fromUtf8(name);
            out->colorInfo.outputName = out->connectorName;
        }
    }
    static void onOutputDescription(void *, wl_output *, const char *) {}

    static void onRegistryGlobal(void *data, wl_registry *reg, uint32_t name,
                                 const char *interface, uint32_t version) {
        auto *impl = static_cast<Impl *>(data);
        if (!impl || !interface || !impl->owner) return;

        const QString iface = QString::fromLatin1(interface);
        impl->globalNamesById.insert(name, iface);
        impl->owner->m_caps.globals.insert(iface, version);

        // Read-only global capability inventory (works across ALL distros regardless of XMLs!)
        if (iface == QLatin1String("wp_color_manager_v1")) impl->owner->m_caps.hasColorManagement = true;
        else if (iface == QLatin1String("wp_color_representation_manager_v1")) impl->owner->m_caps.hasColorRepresentation = true;
        else if (iface == QLatin1String("wp_presentation")) impl->owner->m_caps.hasPresentationTime = true;
        else if (iface == QLatin1String("zwp_linux_dmabuf_v1")) impl->owner->m_caps.hasLinuxDmabuf = true;
        else if (iface == QLatin1String("wp_fifo_manager_v1")) impl->owner->m_caps.hasFifo = true;
        else if (iface == QLatin1String("wp_commit_timing_manager_v1")) impl->owner->m_caps.hasCommitTiming = true;
        else if (iface == QLatin1String("wp_linux_drm_syncobj_manager_v1")) impl->owner->m_caps.hasLinuxDrmSyncobj = true;
        else if (iface == QLatin1String("wp_content_type_manager_v1")) impl->owner->m_caps.hasContentType = true;
        else if (iface == QLatin1String("zwp_idle_inhibit_manager_v1")) impl->owner->m_caps.hasIdleInhibit = true;
        else if (iface == QLatin1String("wp_viewporter")) impl->owner->m_caps.hasViewporter = true;
        else if (iface == QLatin1String("wp_fractional_scale_manager_v1")) impl->owner->m_caps.hasFractionalScale = true;
        else if (iface == QLatin1String("wp_tearing_control_manager_v1")) impl->owner->m_caps.hasTearingControl = true;
        else if (iface == QLatin1String("wl_subcompositor")) impl->owner->m_caps.hasSubcompositor = true;
        else if (iface == QLatin1String("ext_background_effect_manager_v1")) impl->owner->m_caps.hasBackgroundEffect = true;

        bool changed = true;
        if (std::strcmp(interface, wl_compositor_interface.name) == 0 && !impl->compositor) {
            impl->compositor = static_cast<wl_compositor *>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min<uint32_t>(version, 4)));
            impl->compositorName = name;
        } else if (std::strcmp(interface, wl_subcompositor_interface.name) == 0 && !impl->subcompositor) {
            impl->subcompositor = static_cast<wl_subcompositor *>(
                wl_registry_bind(reg, name, &wl_subcompositor_interface, 1));
            impl->subcompositorName = name;
        } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
            auto tracked = std::make_unique<TrackedOutput>();
            tracked->parent = impl;
            tracked->globalName = name;
            tracked->output = static_cast<wl_output *>(
                wl_registry_bind(reg, name, &wl_output_interface, std::min<uint32_t>(version, 4)));
            static const wl_output_listener kWlOutListener = {
                &Impl::onOutputGeometry,
                &Impl::onOutputMode,
                &Impl::onOutputDone,
                &Impl::onOutputScale,
#ifdef WL_OUTPUT_NAME_SINCE_VERSION
                &Impl::onOutputName,
                &Impl::onOutputDescription,
#endif
            };
            wl_output_add_listener(tracked->output, &kWlOutListener, tracked.get());
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
            if (impl->colorMgr) {
                impl->attachColorManagerToOutput(tracked.get());
            }
#endif
            impl->outputs.push_back(std::move(tracked));
        }
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
        else if (std::strcmp(interface, wp_color_manager_v1_interface.name) == 0 && !impl->colorMgr) {
            const uint32_t maxBindVer =
#ifdef WP_IMAGE_DESCRIPTION_V1_READY2_SINCE_VERSION
                2u;
#else
                1u;
#endif
            impl->colorMgr = static_cast<wp_color_manager_v1 *>(
                wl_registry_bind(reg, name, &wp_color_manager_v1_interface, std::min<uint32_t>(version, maxBindVer)));
            impl->colorMgrName = name;
            static const wp_color_manager_v1_listener kCmListener = {
                &Impl::onCmSupportedIntent,
                &Impl::onCmSupportedFeature,
                &Impl::onCmSupportedTfNamed,
                &Impl::onCmSupportedPrimariesNamed,
                &Impl::onCmDone,
            };
            wp_color_manager_v1_add_listener(impl->colorMgr, &kCmListener, impl);
            for (auto &out : impl->outputs) {
                impl->attachColorManagerToOutput(out.get());
            }
        }
#endif
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
        else if (std::strcmp(interface, wp_color_representation_manager_v1_interface.name) == 0 && !impl->colorReprMgr) {
            impl->colorReprMgr = static_cast<wp_color_representation_manager_v1 *>(
                wl_registry_bind(reg, name, &wp_color_representation_manager_v1_interface, 1));
            impl->colorReprMgrName = name;
            static const wp_color_representation_manager_v1_listener kCrListener = {
                [](void *, wp_color_representation_manager_v1 *, uint32_t) {},
                [](void *, wp_color_representation_manager_v1 *, uint32_t, uint32_t) {},
                [](void *, wp_color_representation_manager_v1 *) {},
            };
            wp_color_representation_manager_v1_add_listener(impl->colorReprMgr, &kCrListener, impl);
        }
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
        else if (std::strcmp(interface, wp_presentation_interface.name) == 0 && !impl->presentation) {
            impl->presentation = static_cast<wp_presentation *>(
                wl_registry_bind(reg, name, &wp_presentation_interface, std::min<uint32_t>(version, 2)));
            impl->presentationName = name;
            static const wp_presentation_listener kPresListener = {
                &Impl::onPresentationClockId,
            };
            wp_presentation_add_listener(impl->presentation, &kPresListener, impl);
        }
#endif
#ifdef LUMA_HAS_WL_LINUX_DMABUF
        else if (std::strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0 && !impl->dmabuf) {
            const uint32_t bindVer = std::min<uint32_t>(version, 4);
            impl->dmabuf = static_cast<zwp_linux_dmabuf_v1 *>(
                wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, bindVer));
            impl->dmabufName = name;
            if (bindVer >= 4) {
                impl->dmabufFeedback = zwp_linux_dmabuf_v1_get_default_feedback(impl->dmabuf);
                if (impl->dmabufFeedback) {
                    static const zwp_linux_dmabuf_feedback_v1_listener kFbListener = {
                        &Impl::onDmabufDone,
                        &Impl::onDmabufFormatTable,
                        &Impl::onDmabufMainDevice,
                        &Impl::onDmabufTrancheDone,
                        &Impl::onDmabufTrancheTargetDevice,
                        &Impl::onDmabufTrancheFormats,
                        &Impl::onDmabufTrancheFlags,
                    };
                    zwp_linux_dmabuf_feedback_v1_add_listener(impl->dmabufFeedback, &kFbListener, impl);
                }
            }
        }
#endif
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
        else if (std::strcmp(interface, zwp_idle_inhibit_manager_v1_interface.name) == 0 && !impl->idleInhibitMgr) {
            impl->idleInhibitMgr = static_cast<zwp_idle_inhibit_manager_v1 *>(
                wl_registry_bind(reg, name, &zwp_idle_inhibit_manager_v1_interface, 1));
            impl->idleInhibitName = name;
        }
#endif
#ifdef LUMA_HAS_WL_CONTENT_TYPE
        else if (std::strcmp(interface, wp_content_type_manager_v1_interface.name) == 0 && !impl->contentTypeMgr) {
            impl->contentTypeMgr = static_cast<wp_content_type_manager_v1 *>(
                wl_registry_bind(reg, name, &wp_content_type_manager_v1_interface, 1));
            impl->contentTypeName = name;
        }
#endif
#ifdef LUMA_HAS_WL_BG_EFFECT
        else if (std::strcmp(interface, ext_background_effect_manager_v1_interface.name) == 0 && !impl->bgEffectMgr) {
            impl->bgEffectMgr = static_cast<ext_background_effect_manager_v1 *>(
                wl_registry_bind(reg, name, &ext_background_effect_manager_v1_interface, 1));
            impl->bgEffectName = name;
            static const ext_background_effect_manager_v1_listener kBgListener = {
                &Impl::onBgCapabilities,
            };
            ext_background_effect_manager_v1_add_listener(impl->bgEffectMgr, &kBgListener, impl);
        }
#endif
#ifdef LUMA_HAS_WL_FRACTIONAL_SCALE
        else if (std::strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0 && !impl->fractionalScaleMgr) {
            // Bind global manager only; NEVER attach wp_fractional_scale_v1 to Qt's top-level wl_surface.
            impl->fractionalScaleMgr = static_cast<wp_fractional_scale_manager_v1 *>(
                wl_registry_bind(reg, name, &wp_fractional_scale_manager_v1_interface, 1));
            impl->fractionalScaleMgrName = name;
        }
#endif
#ifdef LUMA_HAS_WL_VIEWPORTER
        else if (std::strcmp(interface, wp_viewporter_interface.name) == 0 && !impl->viewporter) {
            // Bind global manager only; NEVER attach wp_viewport to Qt's top-level wl_surface.
            impl->viewporter = static_cast<wp_viewporter *>(
                wl_registry_bind(reg, name, &wp_viewporter_interface, 1));
            impl->viewporterName = name;
        }
#endif

        if (changed && impl->owner->m_connected && impl->initSyncStage == InitSyncStage::Complete) {
            impl->owner->recomputeCapabilities(true);
        }
    }

    static void onRegistryGlobalRemove(void *data, wl_registry *, uint32_t name) {
        auto *impl = static_cast<Impl *>(data);
        if (!impl || !impl->owner || name == 0) return;

        const QString removedIface = impl->globalNamesById.take(name);
        if (!removedIface.isEmpty() && removedIface != QLatin1String("wl_output")) {
            impl->owner->m_caps.globals.remove(removedIface);
        }

        // Remove matching tracked wl_output
        impl->outputs.erase(
            std::remove_if(impl->outputs.begin(), impl->outputs.end(),
                           [name](const auto &o) { return o && o->globalName == name; }),
            impl->outputs.end());

        if (impl->compositor && impl->compositorName == name) {
            impl->releaseSurfaceObjects();
            wl_compositor_destroy(impl->compositor);
            impl->compositor = nullptr;
            impl->compositorName = 0;
        }
        if (impl->subcompositor && impl->subcompositorName == name) {
            wl_subcompositor_destroy(impl->subcompositor);
            impl->subcompositor = nullptr;
            impl->subcompositorName = 0;
            impl->owner->m_caps.hasSubcompositor = false;
        }
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
        if (impl->colorMgr && impl->colorMgrName == name) {
            for (auto &o : impl->outputs) {
                if (o) o->cleanupColor();
            }
            wp_color_manager_v1_destroy(impl->colorMgr);
            impl->colorMgr = nullptr;
            impl->colorMgrName = 0;
            impl->owner->m_caps.hasColorManagement = false;
        }
#endif
        if (removedIface == QLatin1String("wp_color_representation_manager_v1")) {
            impl->owner->m_caps.hasColorRepresentation = false;
        }
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
        if (impl->colorReprMgr && impl->colorReprMgrName == name) {
            wp_color_representation_manager_v1_destroy(impl->colorReprMgr);
            impl->colorReprMgr = nullptr;
            impl->colorReprMgrName = 0;
            impl->owner->m_caps.hasColorRepresentation = false;
        }
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
        if (impl->presentation && impl->presentationName == name) {
            for (auto &pf : impl->pendingFeedbacks) {
                if (pf && pf->fb) {
                    wp_presentation_feedback_destroy(pf->fb);
                    pf->fb = nullptr;
                }
            }
            impl->pendingFeedbacks.clear();
            wp_presentation_destroy(impl->presentation);
            impl->presentation = nullptr;
            impl->presentationName = 0;
            impl->owner->m_caps.hasPresentationTime = false;
        }
#endif
#ifdef LUMA_HAS_WL_LINUX_DMABUF
        if (impl->dmabuf && impl->dmabufName == name) {
            if (impl->dmabufFeedback) {
                zwp_linux_dmabuf_feedback_v1_destroy(impl->dmabufFeedback);
                impl->dmabufFeedback = nullptr;
            }
            zwp_linux_dmabuf_v1_destroy(impl->dmabuf);
            impl->dmabuf = nullptr;
            impl->dmabufName = 0;
            impl->owner->m_caps.hasLinuxDmabuf = false;
        }
#endif
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
        if (impl->idleInhibitMgr && impl->idleInhibitName == name) {
            if (impl->idleInhibitor) {
                zwp_idle_inhibitor_v1_destroy(impl->idleInhibitor);
                impl->idleInhibitor = nullptr;
            }
            zwp_idle_inhibit_manager_v1_destroy(impl->idleInhibitMgr);
            impl->idleInhibitMgr = nullptr;
            impl->idleInhibitName = 0;
            impl->owner->m_caps.hasIdleInhibit = false;
        }
#endif
#ifdef LUMA_HAS_WL_CONTENT_TYPE
        if (impl->contentTypeMgr && impl->contentTypeName == name) {
            if (impl->contentTypeSurf) {
                wp_content_type_v1_destroy(impl->contentTypeSurf);
                impl->contentTypeSurf = nullptr;
            }
            wp_content_type_manager_v1_destroy(impl->contentTypeMgr);
            impl->contentTypeMgr = nullptr;
            impl->contentTypeName = 0;
            impl->owner->m_caps.hasContentType = false;
        }
#endif
#ifdef LUMA_HAS_WL_BG_EFFECT
        if (impl->bgEffectMgr && impl->bgEffectName == name) {
            if (impl->bgEffectSurf) {
                ext_background_effect_surface_v1_destroy(impl->bgEffectSurf);
                impl->bgEffectSurf = nullptr;
            }
            ext_background_effect_manager_v1_destroy(impl->bgEffectMgr);
            impl->bgEffectMgr = nullptr;
            impl->bgEffectName = 0;
            impl->bgEffectSupportsBlur = false;
            impl->owner->m_caps.hasBackgroundEffect = false;
        }
#endif
        if (removedIface == QLatin1String("wp_fractional_scale_manager_v1")) {
            impl->owner->m_caps.hasFractionalScale = false;
        }
#ifdef LUMA_HAS_WL_FRACTIONAL_SCALE
        if (impl->fractionalScaleMgr && impl->fractionalScaleMgrName == name) {
            wp_fractional_scale_manager_v1_destroy(impl->fractionalScaleMgr);
            impl->fractionalScaleMgr = nullptr;
            impl->fractionalScaleMgrName = 0;
            impl->owner->m_caps.hasFractionalScale = false;
        }
#endif
        if (removedIface == QLatin1String("wp_viewporter")) {
            impl->owner->m_caps.hasViewporter = false;
        }
#ifdef LUMA_HAS_WL_VIEWPORTER
        if (impl->viewporter && impl->viewporterName == name) {
            wp_viewporter_destroy(impl->viewporter);
            impl->viewporter = nullptr;
            impl->viewporterName = 0;
            impl->owner->m_caps.hasViewporter = false;
        }
#endif
        impl->owner->recomputeCapabilities(true);
    }

    void pumpEventQueue(bool allowSocketRead) {
        if (destroying || !display || !eventQueue) return;
        wl_display_dispatch_queue_pending(display, eventQueue);
        if (destroying || !display || !eventQueue) return;
#ifdef Q_OS_UNIX
        if (allowSocketRead && externalDisplay) {
            if (wl_display_prepare_read_queue(display, eventQueue) == 0) {
                struct pollfd pfd{};
                pfd.fd = wl_display_get_fd(display);
                pfd.events = POLLIN;
                if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
                    wl_display_read_events(display);
                } else {
                    wl_display_cancel_read(display);
                }
                if (!destroying && display && eventQueue) {
                    wl_display_dispatch_queue_pending(display, eventQueue);
                }
            }
        }
#else
        Q_UNUSED(allowSocketRead);
#endif
    }

    static void onInitSyncDone(void *data, wl_callback *cb, uint32_t) {
        auto *impl = static_cast<Impl *>(data);
        wl_callback_destroy(cb);
        if (!impl || impl->destroying || impl->initSyncCallback != cb) return;
        impl->initSyncCallback = nullptr;

        switch (impl->initSyncStage) {
        case InitSyncStage::GlobalsSync:
            if (impl->owner) {
                impl->owner->recomputeCapabilities(true);
            }
            impl->scheduleInitSync(InitSyncStage::InitialEventsSync);
            break;
        case InitSyncStage::InitialEventsSync:
            if (impl->owner) {
                impl->owner->recomputeCapabilities(true);
                impl->owner->syncOutputMetricsFromActiveScreen();
            }
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
            if (impl->colorMgr) {
                impl->scheduleInitSync(InitSyncStage::ColorInfoSync);
                break;
            }
#endif
            impl->initSyncStage = InitSyncStage::Complete;
            if (impl->syncPumpTimer) {
                impl->syncPumpTimer->stop();
            }
            break;
        case InitSyncStage::ColorInfoSync:
            if (impl->owner) {
                impl->owner->recomputeCapabilities(true);
                impl->owner->syncOutputMetricsFromActiveScreen();
            }
            impl->initSyncStage = InitSyncStage::Complete;
            if (impl->syncPumpTimer) {
                impl->syncPumpTimer->stop();
            }
            break;
        case InitSyncStage::Idle:
        case InitSyncStage::Complete:
            break;
        }
    }

    void scheduleInitSync(InitSyncStage stage) {
        if (destroying || !wrappedDisplay || !display) return;
        if (initSyncCallback) {
            wl_callback_destroy(initSyncCallback);
            initSyncCallback = nullptr;
        }
        initSyncStage = stage;
        initSyncCallback = wl_display_sync(wrappedDisplay);
        if (!initSyncCallback) {
            initSyncStage = InitSyncStage::Complete;
            if (syncPumpTimer) {
                syncPumpTimer->stop();
            }
            return;
        }
        static const wl_callback_listener kSyncListener = {
            &Impl::onInitSyncDone,
        };
        wl_callback_add_listener(initSyncCallback, &kSyncListener, this);
        wl_display_flush(display);
    }

    bool startAsyncConnection(wl_display *dpy, wl_surface *extParent, bool isExternal) {
        if (!dpy || registry) return false;

        wl_event_queue *q = wl_display_create_queue(dpy);
        if (!q) return false;

        auto *wrapped = static_cast<wl_display *>(wl_proxy_create_wrapper(dpy));
        if (!wrapped) {
            wl_event_queue_destroy(q);
            return false;
        }
        wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapped), q);

        wl_registry *reg = wl_display_get_registry(wrapped);
        if (!reg) {
            wl_proxy_wrapper_destroy(wrapped);
            wl_event_queue_destroy(q);
            return false;
        }

        display = dpy;
        wrappedDisplay = wrapped;
        eventQueue = q;
        registry = reg;
        externalParentSurface = extParent;
        externalDisplay = isExternal;

        static const wl_registry_listener kRegListener = {
            &Impl::onRegistryGlobal,
            &Impl::onRegistryGlobalRemove,
        };
        wl_registry_add_listener(registry, &kRegListener, this);

        if (auto *disp = QCoreApplication::eventDispatcher(); disp && owner) {
            awakeConn = QObject::connect(disp, &QAbstractEventDispatcher::awake, owner, [this]() {
                pumpEventQueue(externalDisplay);
            });
            aboutToBlockConn = QObject::connect(disp, &QAbstractEventDispatcher::aboutToBlock, owner, [this]() {
                pumpEventQueue(externalDisplay);
            });
        }

        if (externalDisplay && owner) {
            const int fd = wl_display_get_fd(display);
            if (fd >= 0) {
                externalSocketNotifier = new QSocketNotifier(fd, QSocketNotifier::Read, owner);
                QObject::connect(externalSocketNotifier, &QSocketNotifier::activated, owner, [this]() {
                    pumpEventQueue(true);
                });
            }
        } else if (owner) {
            syncPumpTimer = new QTimer(owner);
            syncPumpTimer->setInterval(2);
            QObject::connect(syncPumpTimer, &QTimer::timeout, owner, [this]() {
                pumpEventQueue(false);
                if (initSyncStage == InitSyncStage::Complete && syncPumpTimer) {
                    syncPumpTimer->stop();
                }
            });
            syncPumpTimer->start();
        }

        scheduleInitSync(InitSyncStage::GlobalsSync);
        return true;
    }

    ~Impl() {
        destroying = true;
        QObject::disconnect(awakeConn);
        QObject::disconnect(aboutToBlockConn);
        if (syncPumpTimer) {
            syncPumpTimer->stop();
            delete syncPumpTimer;
            syncPumpTimer = nullptr;
        }
        if (externalSocketNotifier) {
            externalSocketNotifier->setEnabled(false);
            delete externalSocketNotifier;
            externalSocketNotifier = nullptr;
        }
        if (initSyncCallback) {
            wl_callback_destroy(initSyncCallback);
            initSyncCallback = nullptr;
        }
        releaseSurfaceObjects();
        outputs.clear();
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
        if (colorMgr) wp_color_manager_v1_destroy(colorMgr);
#endif
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
        if (colorReprMgr) wp_color_representation_manager_v1_destroy(colorReprMgr);
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
        if (presentation) wp_presentation_destroy(presentation);
#endif
#ifdef LUMA_HAS_WL_LINUX_DMABUF
        if (dmabufFeedback) zwp_linux_dmabuf_feedback_v1_destroy(dmabufFeedback);
        if (dmabuf) zwp_linux_dmabuf_v1_destroy(dmabuf);
#endif
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
        if (idleInhibitMgr) zwp_idle_inhibit_manager_v1_destroy(idleInhibitMgr);
#endif
#ifdef LUMA_HAS_WL_CONTENT_TYPE
        if (contentTypeMgr) wp_content_type_manager_v1_destroy(contentTypeMgr);
#endif
#ifdef LUMA_HAS_WL_BG_EFFECT
        if (bgEffectMgr) ext_background_effect_manager_v1_destroy(bgEffectMgr);
#endif
#ifdef LUMA_HAS_WL_FRACTIONAL_SCALE
        if (fractionalScaleMgr) wp_fractional_scale_manager_v1_destroy(fractionalScaleMgr);
#endif
#ifdef LUMA_HAS_WL_VIEWPORTER
        if (viewporter) wp_viewporter_destroy(viewporter);
#endif
        if (subcompositor) wl_subcompositor_destroy(subcompositor);
        if (compositor) wl_compositor_destroy(compositor);
        if (registry) wl_registry_destroy(registry);
        if (wrappedDisplay) {
            wl_proxy_wrapper_destroy(wrappedDisplay);
            wrappedDisplay = nullptr;
        }
        if (eventQueue) {
            wl_event_queue_destroy(eventQueue);
            eventQueue = nullptr;
        }
        if (display) {
            wl_display_flush(display);
        }
    }
#endif
};

WaylandDisplayAdapter::WaylandDisplayAdapter(QObject *parent)
    : IDisplayAdapter(parent), m_impl(std::make_unique<Impl>()) {
    m_impl->owner = this;

#ifdef LUMA_HAS_WAYLAND_NATIVE
    if (!QGuiApplication::platformName().contains(QStringLiteral("wayland"), Qt::CaseInsensitive)) {
        return;
    }
    auto *pni = QGuiApplication::platformNativeInterface();
    if (!pni) return;
    auto *dpy = static_cast<wl_display *>(
        pni->nativeResourceForIntegration(QByteArrayLiteral("wl_display")));
    if (!dpy) return;

    if (!m_impl->startAsyncConnection(dpy, nullptr, /*isExternal=*/false)) {
        return;
    }

    m_connected = true;
    m_caps.connected = true;
    recomputeCapabilities(false);
    syncOutputMetricsFromActiveScreen();
#endif
}

WaylandDisplayAdapter::~WaylandDisplayAdapter() = default;

wp_fractional_scale_manager_v1 *WaylandDisplayAdapter::fractionalScaleManager() const {
#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WL_FRACTIONAL_SCALE)
    return m_impl ? m_impl->fractionalScaleMgr : nullptr;
#else
    return nullptr;
#endif
}

wp_viewporter *WaylandDisplayAdapter::viewporter() const {
#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WL_VIEWPORTER)
    return m_impl ? m_impl->viewporter : nullptr;
#else
    return nullptr;
#endif
}

wl_display *WaylandDisplayAdapter::nativeDisplay() const {
#ifdef LUMA_HAS_WAYLAND_NATIVE
    return m_impl ? m_impl->display : nullptr;
#else
    return nullptr;
#endif
}

wl_compositor *WaylandDisplayAdapter::compositor() const {
#ifdef LUMA_HAS_WAYLAND_NATIVE
    return m_impl ? m_impl->compositor : nullptr;
#else
    return nullptr;
#endif
}

wl_subcompositor *WaylandDisplayAdapter::subcompositor() const {
#ifdef LUMA_HAS_WAYLAND_NATIVE
    return m_impl ? m_impl->subcompositor : nullptr;
#else
    return nullptr;
#endif
}

wl_surface *WaylandDisplayAdapter::parentSurface() const {
#ifdef LUMA_HAS_WAYLAND_NATIVE
    return m_impl ? m_impl->currentSurface() : nullptr;
#else
    return nullptr;
#endif
}

QQuickWindow *WaylandDisplayAdapter::attachedWindow() const {
    return m_impl ? m_impl->window.data() : nullptr;
}

bool WaylandDisplayAdapter::connectExternalDisplay(wl_display *display, wl_surface *parentSurface) {
#ifdef LUMA_HAS_WAYLAND_NATIVE
    if (!m_impl || !display) return false;
    if (!m_impl->startAsyncConnection(display, parentSurface, /*isExternal=*/true)) {
        return false;
    }

    m_connected = true;
    m_caps.connected = true;
    recomputeCapabilities(false);
    return true;
#else
    Q_UNUSED(display);
    Q_UNUSED(parentSurface);
    return false;
#endif
}

bool WaylandDisplayAdapter::isInitialSyncComplete() const {
#ifdef LUMA_HAS_WAYLAND_NATIVE
    return m_impl && m_impl->initSyncStage == Impl::InitSyncStage::Complete;
#else
    return true;
#endif
}

bool WaylandDisplayAdapter::isExternalDisplay() const {
#ifdef LUMA_HAS_WAYLAND_NATIVE
    return m_impl && m_impl->externalDisplay;
#else
    return false;
#endif
}

void WaylandDisplayAdapter::recomputeCapabilities(bool emitSignal) {
    QStringList active;
#ifdef LUMA_HAS_WAYLAND_NATIVE
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
    if (m_impl->colorMgr) active << QStringLiteral("wp_color_manager_v1");
#endif
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
    if (m_impl->colorReprMgr) active << QStringLiteral("wp_color_representation_manager_v1");
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
    if (m_impl->presentation) active << QStringLiteral("wp_presentation");
#endif
#ifdef LUMA_HAS_WL_LINUX_DMABUF
    if (m_impl->dmabuf) active << QStringLiteral("zwp_linux_dmabuf_v1");
#endif
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
    if (m_impl->idleInhibitMgr) active << QStringLiteral("zwp_idle_inhibit_manager_v1");
#endif
#ifdef LUMA_HAS_WL_CONTENT_TYPE
    if (m_impl->contentTypeMgr) active << QStringLiteral("wp_content_type_manager_v1");
#endif
    bool hasBlurProto = false;
#ifdef LUMA_HAS_WL_BG_EFFECT
    if (m_impl->bgEffectMgr && m_impl->bgEffectSupportsBlur) {
        hasBlurProto = true;
        active << QStringLiteral("ext_background_effect_manager_v1");
    }
#endif
#ifdef LUMA_HAS_WL_FRACTIONAL_SCALE
    if (m_impl->fractionalScaleMgr) active << QStringLiteral("wp_fractional_scale_manager_v1");
#endif
#ifdef LUMA_HAS_WL_VIEWPORTER
    if (m_impl->viewporter) active << QStringLiteral("wp_viewporter");
#endif
    if (m_impl->subcompositor) active << QStringLiteral("wl_subcompositor");
    m_nativeBlurAvailable = (m_impl->compositor != nullptr) && hasBlurProto;
    if (!m_nativeBlurAvailable) m_nativeBlurActive = false;
#endif
    m_caps.activeProtocols = active;
    if (emitSignal) {
        emit capabilitiesChanged();
    }
}

void WaylandDisplayAdapter::syncOutputMetricsFromActiveScreen() {
    DisplayOutputMetrics next = m_metrics;
    QScreen *scr = m_impl->window ? m_impl->window->screen() : QGuiApplication::primaryScreen();
    if (scr) {
        next.connectorName = scr->name();
        const double qHz = scr->refreshRate();
        if (qHz >= 23.0 && qHz <= 360.0 && !m_hasPresentationRefresh) {
            next.refreshHz = qHz;
            next.refreshNs = static_cast<uint64_t>(std::llround(1e9 / qHz));
        }
    }

#ifdef LUMA_HAS_WAYLAND_NATIVE
    const Impl::TrackedOutput *matched = nullptr;
    for (const auto &o : m_impl->outputs) {
        if (!o) continue;
        if (!matched) matched = o.get();
        if (!next.connectorName.isEmpty()
            && o->connectorName.compare(next.connectorName, Qt::CaseInsensitive) == 0) {
            matched = o.get();
            break;
        }
    }
    if (matched) {
        if (next.connectorName.isEmpty() && !matched->connectorName.isEmpty()) {
            next.connectorName = matched->connectorName;
        }
        if (matched->refreshHz >= 23.0 && matched->refreshHz <= 360.0 && !m_hasPresentationRefresh) {
            next.refreshHz = matched->refreshHz;
            next.refreshNs = static_cast<uint64_t>(std::llround(1e9 / matched->refreshHz));
        }
        if (matched->colorInfo.valid) {
            next.waylandColor = matched->colorInfo;
            next.compositorManagesColor = true;
            next.hdrEnabled = matched->colorInfo.hdrCapable;
            next.wideColorGamut = matched->colorInfo.wideColorGamut;
            m_caps.primaryColorOutput = matched->colorInfo;
        }
        if (!matched->iccBytes.isEmpty()) {
            next.iccProfileBytes = matched->iccBytes;
        }
    }
#endif

    m_metrics = next;
    emit outputMetricsChanged();
}

void WaylandDisplayAdapter::attachWindow(QQuickWindow *window) {
    m_impl->window = window;
    if (window) {
        connect(window, &QWindow::screenChanged, this, [this](QScreen *) {
            m_hasPresentationRefresh = false;
            syncOutputMetricsFromActiveScreen();
        });
#ifdef LUMA_HAS_WAYLAND_NATIVE
        connect(window, &QObject::destroyed, this, [this]() {
            m_impl->releaseSurfaceObjects();
        });
#endif
    }
    syncOutputMetricsFromActiveScreen();
    emit capabilitiesChanged();
}

bool WaylandDisplayAdapter::setIdleInhibit(bool active) {
    m_idleInhibitActive = active;
#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WL_IDLE_INHIBIT)
    if (!m_connected || !m_impl->display || !m_impl->idleInhibitMgr) {
        return false;
    }
    wl_surface *surf = m_impl->currentSurface();
    if (!surf) return false;
    if (surf != m_impl->boundSurface) {
        m_impl->releaseSurfaceObjects();
        m_impl->boundSurface = surf;
    }
    if (active && !m_impl->idleInhibitor) {
        m_impl->idleInhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(m_impl->idleInhibitMgr, surf);
    } else if (!active && m_impl->idleInhibitor) {
        zwp_idle_inhibitor_v1_destroy(m_impl->idleInhibitor);
        m_impl->idleInhibitor = nullptr;
    }
    wl_display_flush(m_impl->display);
    return active ? (m_impl->idleInhibitor != nullptr) : true;
#else
    return false;
#endif
}

void WaylandDisplayAdapter::setVideoContentType(bool isVideo) {
    m_videoContentActive = isVideo;
#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WL_CONTENT_TYPE)
    if (!m_connected || !m_impl->display || !m_impl->contentTypeMgr) return;
    wl_surface *surf = m_impl->currentSurface();
    if (!surf) return;
    if (surf != m_impl->boundSurface) {
        m_impl->releaseSurfaceObjects();
        m_impl->boundSurface = surf;
    }
    if (!m_impl->contentTypeSurf) {
        m_impl->contentTypeSurf = wp_content_type_manager_v1_get_surface_content_type(
            m_impl->contentTypeMgr, surf);
    }
    if (m_impl->contentTypeSurf) {
        wp_content_type_v1_set_content_type(
            m_impl->contentTypeSurf,
            isVideo ? WP_CONTENT_TYPE_V1_TYPE_VIDEO : WP_CONTENT_TYPE_V1_TYPE_NONE);
        wl_display_flush(m_impl->display);
    }
#endif
}

void WaylandDisplayAdapter::setBlurRegions(const QVariantList &rects) {
#ifdef LUMA_HAS_WAYLAND_NATIVE
    if (!m_connected || !m_nativeBlurAvailable || !m_impl->compositor || !m_impl->display) return;
    wl_surface *surf = m_impl->currentSurface();
    if (!surf) return;
    if (surf != m_impl->boundSurface) {
        m_impl->releaseSurfaceObjects();
        m_impl->boundSurface = surf;
    }

    wl_region *region = nullptr;
    if (!rects.isEmpty()) {
        region = wl_compositor_create_region(m_impl->compositor);
        for (const QVariant &v : rects) {
            const QVariantMap m = v.toMap();
            const int x = qRound(m.value(QStringLiteral("x")).toDouble());
            const int y = qRound(m.value(QStringLiteral("y")).toDouble());
            const int w = qRound(m.value(QStringLiteral("w")).toDouble());
            const int h = qRound(m.value(QStringLiteral("h")).toDouble());
            if (w > 0 && h > 0) {
                wl_region_add(region, x, y, w, h);
            }
        }
    }

    bool applied = false;
#ifdef LUMA_HAS_WL_BG_EFFECT
    if (m_impl->bgEffectMgr && m_impl->bgEffectSupportsBlur) {
        if (!m_impl->bgEffectSurf && region) {
            m_impl->bgEffectSurf = ext_background_effect_manager_v1_get_background_effect(
                m_impl->bgEffectMgr, surf);
        }
        if (m_impl->bgEffectSurf) {
            ext_background_effect_surface_v1_set_blur_region(m_impl->bgEffectSurf, region);
        }
        applied = true;
    }
#endif
    if (region) wl_region_destroy(region);
    wl_display_flush(m_impl->display);

    const bool nowActive = applied && !rects.isEmpty();
    if (m_nativeBlurActive != nowActive) {
        m_nativeBlurActive = nowActive;
        emit capabilitiesChanged();
    }
#else
    Q_UNUSED(rects);
#endif
}

void WaylandDisplayAdapter::requestPresentationFeedback() {
#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WL_PRESENTATION_TIME)
    if (!m_connected || !m_impl->display || !m_impl->presentation) return;
    // Cap outstanding feedback proxies so detached/hidden windows never leak
    if (m_impl->pendingFeedbacks.size() >= 8) return;
    wl_surface *surf = m_impl->currentSurface();
    if (!surf) return;

    struct wp_presentation_feedback *fb = wp_presentation_feedback(m_impl->presentation, surf);
    if (!fb) return;

    auto entry = std::make_unique<Impl::PendingFeedback>();
    entry->parent = m_impl.get();
    entry->fb = fb;
    static const wp_presentation_feedback_listener kFbListener = {
        &Impl::onFeedbackSyncOutput,
        &Impl::onFeedbackPresented,
        &Impl::onFeedbackDiscarded,
    };
    wp_presentation_feedback_add_listener(fb, &kFbListener, entry.get());
    m_impl->pendingFeedbacks.push_back(std::move(entry));
    wl_display_flush(m_impl->display);
#endif
}

} // namespace luma
