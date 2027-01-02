#include "display/WaylandSubsurfaceMpvHost.hpp"
#include "display/WaylandDisplayAdapter.hpp"
#include "display/WaylandSubsurfaceHostClient.hpp"

#include <QAbstractEventDispatcher>
#include <QCoreApplication>
#include <QDebug>
#include <QPointer>
#include <QQuickWindow>
#include <QSocketNotifier>
#include <QTimer>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
#include <wayland-client-core.h>
#include <wayland-server.h>

#ifdef LUMA_HAS_WL_XDG_SHELL
#include "wayland-xdg-shell-server-protocol.h"
#endif
#ifdef LUMA_HAS_WL_VIEWPORTER
#include "wayland-viewporter-server-protocol.h"
#endif
#ifdef LUMA_HAS_WL_FRACTIONAL_SCALE
#include "wayland-fractional-scale-v1-server-protocol.h"
#endif
#ifdef LUMA_HAS_WL_LINUX_DRM_SYNCOBJ
#include "wayland-linux-drm-syncobj-v1-server-protocol.h"
#endif
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
#include "wayland-color-management-v1-server-protocol.h"
#endif
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
#include "wayland-color-representation-v1-server-protocol.h"
#endif
#ifdef LUMA_HAS_WL_LINUX_DMABUF
#include "wayland-linux-dmabuf-v1-server-protocol.h"
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
#include "wayland-presentation-time-server-protocol.h"
#endif
#endif // LUMA_HAS_WAYLAND_NATIVE && LUMA_HAS_WAYLAND_SERVER

namespace luma {

namespace {

constexpr int kDefaultResizeDebounceMs = 16;
constexpr int kSyncResizeFallbackMs = 160;
constexpr int kMaxWaylandArgs = 20;

#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)

int parseSignatureTokens(const char *sig, char *outTokens, bool *outNullable, int maxTokens) {
    if (!sig) return 0;
    const char *p = sig;
    // Skip optional leading since-version digits
    while (*p >= '0' && *p <= '9') {
        ++p;
    }
    int count = 0;
    bool nullable = false;
    while (*p && count < maxTokens) {
        if (*p == '?') {
            nullable = true;
            ++p;
            continue;
        }
        outTokens[count] = *p;
        if (outNullable) outNullable[count] = nullable;
        nullable = false;
        ++count;
        ++p;
    }
    return count;
}

void closeAllMessageFds(const wl_message *msg, wl_argument *args) {
#ifdef Q_OS_UNIX
    if (!msg || !args) return;
    char tokens[kMaxWaylandArgs];
    const int n = parseSignatureTokens(msg->signature, tokens, nullptr, kMaxWaylandArgs);
    for (int i = 0; i < n; ++i) {
        if (tokens[i] == 'h' && args[i].h >= 0) {
            ::close(args[i].h);
            args[i].h = -1;
        }
    }
#else
    Q_UNUSED(msg);
    Q_UNUSED(args);
#endif
}

bool isDestructorRequest(const wl_interface *iface, const char *reqName) {
    if (!reqName) return false;
    if (std::strcmp(reqName, "destroy") == 0 || std::strcmp(reqName, "release") == 0) {
        return true;
    }
    if (iface && iface->name && std::strcmp(reqName, "create") == 0) {
        if (std::strcmp(iface->name, "wp_image_description_creator_params_v1") == 0
            || std::strcmp(iface->name, "wp_image_description_creator_icc_v1") == 0
            || std::strcmp(iface->name, "wp_image_description_creator_windows_scrgb_v1") == 0) {
            return true;
        }
    }
    return false;
}

bool isSelfDestroyingEvent(const wl_interface *iface, const char *evtName) {
    if (!iface || !iface->name || !evtName) return false;
    if (std::strcmp(iface->name, "wl_callback") == 0 && std::strcmp(evtName, "done") == 0) {
        return true;
    }
    if (std::strcmp(iface->name, "wp_presentation_feedback") == 0
        && (std::strcmp(evtName, "presented") == 0 || std::strcmp(evtName, "discarded") == 0)) {
        return true;
    }
    if (std::strcmp(iface->name, "wp_image_description_info_v1") == 0
        && std::strcmp(evtName, "done") == 0) {
        return true;
    }
    return false;
}

const wl_interface *resolveForwardedInterface(const char *ifaceName, uint32_t *maxVersionOut) {
    if (!ifaceName) return nullptr;
    auto match = [&](const wl_interface &iface, uint32_t cap) -> const wl_interface * {
        if (std::strcmp(ifaceName, iface.name) == 0) {
            if (maxVersionOut) *maxVersionOut = std::min<uint32_t>(cap, static_cast<uint32_t>(iface.version));
            return &iface;
        }
        return nullptr;
    };

    if (const auto *i = match(wl_compositor_interface, 6)) return i;
    if (const auto *i = match(wl_shm_interface, 2)) return i;
    if (const auto *i = match(wl_output_interface, 4)) return i;
#ifdef LUMA_HAS_WL_LINUX_DMABUF
    if (const auto *i = match(zwp_linux_dmabuf_v1_interface, 5)) return i;
#endif
#ifdef LUMA_HAS_WL_LINUX_DRM_SYNCOBJ
    if (const auto *i = match(wp_linux_drm_syncobj_manager_v1_interface, 1)) return i;
#endif
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
    if (const auto *i = match(wp_color_manager_v1_interface, 2)) return i;
#endif
#ifdef LUMA_HAS_WL_COLOR_REPRESENTATION
    if (const auto *i = match(wp_color_representation_manager_v1_interface, 1)) return i;
#endif
#ifdef LUMA_HAS_WL_VIEWPORTER
    if (const auto *i = match(wp_viewporter_interface, 1)) return i;
#endif
#ifdef LUMA_HAS_WL_PRESENTATION_TIME
    if (const auto *i = match(wp_presentation_interface, 2)) return i;
#endif
#ifdef LUMA_HAS_WL_FRACTIONAL_SCALE
    if (const auto *i = match(wp_fractional_scale_manager_v1_interface, 1)) return i;
#endif
    return nullptr;
}

#endif // LUMA_HAS_WAYLAND_NATIVE && LUMA_HAS_WAYLAND_SERVER

} // namespace

struct WaylandSubsurfaceMpvHost::Impl {
    WaylandSubsurfaceMpvHost *owner = nullptr;
    QPointer<WaylandDisplayAdapter> adapter;
    QPointer<QQuickWindow> observedWindow;
    QMetaObject::Connection winWidthConn;
    QMetaObject::Connection winHeightConn;
    QMetaObject::Connection winVisibleConn;
    QMetaObject::Connection winScreenConn;
    QMetaObject::Connection winDestroyedConn;

    QTimer *resizeDebounceTimer = nullptr;
    QTimer *syncFallbackTimer = nullptr;
    int resizeDebounceMs = kDefaultResizeDebounceMs;

    QRectF logicalRect{0.0, 0.0, 1280.0, 720.0};
    double devicePixelRatio = 1.0;
    VideoPostParams postParams;
    SurfaceHostStats stats;

    bool serverRunning = false;
    bool subsurfaceAttached = false;
    bool placedBelowParent = false;
    bool emptyInputRegion = false;
    bool syncResizeActive = false;
    bool resizeConfigurePending = false;
    bool tearingDown = false;
    bool ready = false;
    int completedSyncResizeCount = 0;
    uint32_t nextConfigureSerial = 1;
    uint32_t lastSentConfigureSerial = 0;
    uint32_t lastAckedConfigureSerial = 0;
    int clientSocketFd = -1;
    QString listeningSocketName;

#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
    struct ForwardedGlobal {
        Impl *impl = nullptr;
        uint32_t hostName = 0;
        uint32_t serverName = 0;
        uint32_t version = 1;
        const wl_interface *interface = nullptr;
    };

    struct ServerGlobalEntry {
        uint32_t serverName = 0;
        const wl_interface *interface = nullptr;
        uint32_t version = 1;
        void *bindData = nullptr;
        wl_global_bind_func_t bindFn = nullptr;
    };

    struct PendingHostSync {
        uint64_t seq = 0;
        wl_host::HostSyncBarrier *barrier = nullptr;
    };

    struct DeferredClientSync {
        Impl *impl = nullptr;
        wl_resource *callbackRes = nullptr;
        uint64_t waitForHostSeq = 0;
        wl_listener destroyListener{};
    };

    struct ProxyObject {
        Impl *impl = nullptr;
        const wl_interface *interface = nullptr;
        wl_resource *clientRes = nullptr;
        wl_proxy *hostProxy = nullptr;
        bool hostOwned = true;
    };

    struct LocalSurface {
        Impl *impl = nullptr;
        wl_resource *surfaceRes = nullptr;
        wl_surface *hostSurface = nullptr; // non-null when bridged to host compositor
        bool isSubsurface = false;
    };

    struct XdgSurfaceState {
        Impl *impl = nullptr;
        wl_resource *xdgSurfaceRes = nullptr;
        wl_resource *toplevelRes = nullptr;
        wl_resource *clientSurfaceRes = nullptr;
        wl_surface *hostSurface = nullptr;
    };

    wl_display *serverDisplay = nullptr;
    wl_client *client = nullptr;
    wl_listener clientCreatedListener{};
    bool clientCreatedListenerRegistered = false;
    wl_listener clientDestroyListener{};
    bool clientDestroyListenerRegistered = false;
    QSocketNotifier *socketNotifier = nullptr;
    QTimer *hostSyncPumpTimer = nullptr;
    wl_event_queue *hostQueue = nullptr;
    QMetaObject::Connection hostQueueAwakeConn;
    QMetaObject::Connection hostQueueBlockConn;

    wl_host::HostRegistry *hostRegistry = nullptr;
    std::vector<std::unique_ptr<ForwardedGlobal>> forwardedGlobals;
    uint32_t nextServerGlobalName = 1;
    std::vector<ServerGlobalEntry> serverGlobals;
    std::unordered_set<wl_resource *> clientRegistries;

    uint64_t nextHostSyncSeq = 0;
    uint64_t completedHostSyncSeq = 0;
    uint64_t initialGlobalsSyncSeq = 0;
    bool hostGlobalsReady = false;
    std::vector<PendingHostSync> pendingHostSyncs;
    std::vector<DeferredClientSync *> deferredClientSyncs;

    std::unordered_map<wl_resource *, ProxyObject *> resourceToProxy;
    std::unordered_map<wl_proxy *, ProxyObject *> hostToProxy;
    std::unordered_map<wl_resource *, LocalSurface *> localSurfaces;
    std::unordered_set<XdgSurfaceState *> xdgSurfaces;
    std::unordered_map<wl_surface *, wp_viewport *> clientOwnedViewports;

    wl_surface *activeMpvHostSurface = nullptr;
    wl_subsurface *hostSubsurface = nullptr;
    wp_viewport *hostViewport = nullptr;
    bool hostViewportOwned = false;
    XdgSurfaceState *activeXdgSurface = nullptr;

    wl_display *hostDisplay() const {
        return adapter ? adapter->nativeDisplay() : nullptr;
    }

    void flushHostDisplay() const {
        if (wl_display *dpy = hostDisplay()) {
            wl_display_flush(dpy);
        }
    }

    void flushServerClients() const {
        if (serverDisplay) {
            wl_display_flush_clients(serverDisplay);
        }
    }

    void pumpHostQueue() {
        if (tearingDown || !hostQueue) return;
        wl_display *dpy = hostDisplay();
        if (!dpy) return;
        wl_display_dispatch_queue_pending(dpy, hostQueue);
        if (tearingDown || !hostQueue) return;
#ifdef Q_OS_UNIX
        if (adapter && adapter->isExternalDisplay()) {
            if (wl_display_prepare_read_queue(dpy, hostQueue) == 0) {
                struct pollfd pfd{};
                pfd.fd = wl_display_get_fd(dpy);
                pfd.events = POLLIN;
                if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
                    wl_display_read_events(dpy);
                } else {
                    wl_display_cancel_read(dpy);
                }
                if (!tearingDown && hostQueue) {
                    wl_display_dispatch_queue_pending(dpy, hostQueue);
                }
            }
        }
#endif
        if (!tearingDown) {
            flushServerClients();
        }
    }

    uint32_t registerServerGlobal(const wl_interface *iface, uint32_t version,
                                  void *bindData, wl_global_bind_func_t bindFn) {
        if (!iface || !bindFn) return 0;
        const uint32_t sname = nextServerGlobalName++;
        serverGlobals.push_back(ServerGlobalEntry{sname, iface, version, bindData, bindFn});
        for (wl_resource *regRes : clientRegistries) {
            if (regRes) {
                wl_registry_send_global(regRes, sname, iface->name, version);
            }
        }
        flushServerClients();
        return sname;
    }

    void unregisterServerGlobal(uint32_t sname) {
        if (sname == 0) return;
        serverGlobals.erase(
            std::remove_if(serverGlobals.begin(), serverGlobals.end(),
                           [sname](const ServerGlobalEntry &e) { return e.serverName == sname; }),
            serverGlobals.end());
        for (wl_resource *regRes : clientRegistries) {
            if (regRes) {
                wl_registry_send_global_remove(regRes, sname);
            }
        }
        flushServerClients();
    }

    void resolveDeferredClientSyncs() {
        if (tearingDown || !serverDisplay) return;
        std::vector<DeferredClientSync *> readySyncs;
        for (auto it = deferredClientSyncs.begin(); it != deferredClientSyncs.end();) {
            DeferredClientSync *ds = *it;
            if (ds && ds->waitForHostSeq <= completedHostSyncSeq) {
                readySyncs.push_back(ds);
                it = deferredClientSyncs.erase(it);
            } else {
                ++it;
            }
        }
        for (DeferredClientSync *ds : readySyncs) {
            wl_list_remove(&ds->destroyListener.link);
            wl_resource *cbRes = ds->callbackRes;
            delete ds;
            if (cbRes) {
                wl_callback_send_done(cbRes, wl_display_next_serial(serverDisplay));
                wl_resource_destroy(cbRes);
            }
        }
        if (!readySyncs.empty()) {
            flushServerClients();
        }
    }

    void updateHostQueuePumpTimer() {
        if (!hostSyncPumpTimer) return;
        if (tearingDown || !hostQueue) {
            hostSyncPumpTimer->stop();
            return;
        }
        const bool syncPending = (!hostGlobalsReady || completedHostSyncSeq < nextHostSyncSeq);
        if (syncPending) {
            if (!hostSyncPumpTimer->isActive() || hostSyncPumpTimer->interval() != 2) {
                hostSyncPumpTimer->start(2);
            }
            return;
        }
        if (!hostToProxy.empty()) {
            if (!hostSyncPumpTimer->isActive() || hostSyncPumpTimer->interval() != 4) {
                hostSyncPumpTimer->start(4);
            }
            return;
        }
        hostSyncPumpTimer->stop();
    }

    void completeHostSyncBarrier(uint64_t seq) {
        if (tearingDown) return;
        for (auto it = pendingHostSyncs.begin(); it != pendingHostSyncs.end(); ++it) {
            if (it->seq == seq) {
                wl_host::HostSyncBarrier *b = it->barrier;
                pendingHostSyncs.erase(it);
                wl_host::destroyHostSyncBarrier(b);
                break;
            }
        }
        if (seq > completedHostSyncSeq) {
            completedHostSyncSeq = seq;
        }
        resolveDeferredClientSyncs();
        updateHostQueuePumpTimer();
    }

    void enqueueHostSyncBarrier() {
        if (tearingDown || !hostRegistry) return;
        const uint64_t seq = ++nextHostSyncSeq;
        wl_host::HostSyncBarrier *barrier = wl_host::createHostSyncBarrier(
            hostRegistry, [this, seq]() { completeHostSyncBarrier(seq); });
        if (!barrier) {
            completeHostSyncBarrier(seq);
            return;
        }
        pendingHostSyncs.push_back(PendingHostSync{seq, barrier});
        updateHostQueuePumpTimer();
    }

    void cancelPendingSyncsForTeardown() {
        for (auto &ps : pendingHostSyncs) {
            if (ps.barrier) {
                wl_host::destroyHostSyncBarrier(ps.barrier);
                ps.barrier = nullptr;
            }
        }
        pendingHostSyncs.clear();

        for (DeferredClientSync *ds : deferredClientSyncs) {
            if (ds) {
                wl_list_remove(&ds->destroyListener.link);
                delete ds;
            }
        }
        deferredClientSyncs.clear();
    }

    static void onDeferredClientSyncDestroyed(wl_listener *listener, void *) {
        DeferredClientSync *ds = wl_container_of(listener, ds, destroyListener);
        if (!ds) return;
        wl_list_remove(&ds->destroyListener.link);
        if (ds->impl) {
            auto &vec = ds->impl->deferredClientSyncs;
            vec.erase(std::remove(vec.begin(), vec.end(), ds), vec.end());
        }
        delete ds;
    }

    static void onClientRegistryDestroy(wl_resource *res) {
        auto *impl = static_cast<Impl *>(wl_resource_get_user_data(res));
        if (impl) {
            impl->clientRegistries.erase(res);
        }
    }

    static void clientRegistryBind(wl_client *wlClient, wl_resource *regRes, uint32_t name,
                                   const char *interfaceName, uint32_t version, uint32_t id) {
        auto *impl = static_cast<Impl *>(wl_resource_get_user_data(regRes));
        if (!impl || impl->tearingDown || !interfaceName) return;
        for (const auto &entry : impl->serverGlobals) {
            if (entry.serverName == name) {
                if (!entry.interface || std::strcmp(entry.interface->name, interfaceName) != 0
                    || version == 0 || version > entry.version) {
                    wl_resource_post_error(
                        regRes, WL_DISPLAY_ERROR_INVALID_OBJECT,
                        "invalid interface or version for global %u", name);
                    return;
                }
                entry.bindFn(wlClient, entry.bindData, version, id);
                return;
            }
        }
    }

    static void clientDisplaySync(wl_client *wlClient, wl_resource *displayRes, uint32_t callbackId) {
        auto *impl = static_cast<Impl *>(wl_resource_get_user_data(displayRes));
        if (!impl || impl->tearingDown || !impl->serverDisplay) return;
        wl_resource *cbRes = wl_resource_create(wlClient, &wl_callback_interface, 1, callbackId);
        if (!cbRes) {
            wl_client_post_no_memory(wlClient);
            return;
        }
        if (impl->hostDisplay() && impl->completedHostSyncSeq < impl->nextHostSyncSeq) {
            auto *ds = new DeferredClientSync();
            ds->impl = impl;
            ds->callbackRes = cbRes;
            ds->waitForHostSeq = impl->nextHostSyncSeq;
            ds->destroyListener.notify = &Impl::onDeferredClientSyncDestroyed;
            wl_resource_add_destroy_listener(cbRes, &ds->destroyListener);
            impl->deferredClientSyncs.push_back(ds);
            impl->updateHostQueuePumpTimer();
            return;
        }
        wl_callback_send_done(cbRes, wl_display_next_serial(impl->serverDisplay));
        wl_resource_destroy(cbRes);
    }

    static void clientDisplayGetRegistry(wl_client *wlClient, wl_resource *displayRes, uint32_t registryId) {
        auto *impl = static_cast<Impl *>(wl_resource_get_user_data(displayRes));
        if (!impl || impl->tearingDown) return;
        wl_resource *regRes = wl_resource_create(wlClient, &wl_registry_interface, 1, registryId);
        if (!regRes) {
            wl_client_post_no_memory(wlClient);
            return;
        }
        static const struct wl_registry_interface kRegImpl = {
            &Impl::clientRegistryBind,
        };
        wl_resource_set_implementation(regRes, &kRegImpl, impl, &Impl::onClientRegistryDestroy);
        impl->clientRegistries.insert(regRes);
        for (const auto &entry : impl->serverGlobals) {
            if (entry.interface && entry.interface->name) {
                wl_registry_send_global(regRes, entry.serverName, entry.interface->name, entry.version);
            }
        }
    }

    static void onClientCreated(wl_listener *listener, void *data) {
        Impl *impl = wl_container_of(listener, impl, clientCreatedListener);
        auto *wlClient = static_cast<wl_client *>(data);
        if (!impl || !wlClient || impl->tearingDown) return;
        wl_resource *displayRes = wl_client_get_object(wlClient, 1);
        if (displayRes) {
            static const struct wl_display_interface kDispImpl = {
                &Impl::clientDisplaySync,
                &Impl::clientDisplayGetRegistry,
            };
            wl_resource_set_implementation(displayRes, &kDispImpl, impl, nullptr);
        }
    }

    QSize computePhysicalPixelSize() const {
        const double scale = (std::isfinite(devicePixelRatio) && devicePixelRatio > 0.0) ? devicePixelRatio : 1.0;
        const int pw = std::max(1, static_cast<int>(std::lround(std::max(1.0, logicalRect.width()) * scale)));
        const int ph = std::max(1, static_cast<int>(std::lround(std::max(1.0, logicalRect.height()) * scale)));
        return QSize(pw, ph);
    }

    QSize computeLogicalSize() const {
        const int lw = std::max(1, static_cast<int>(std::lround(std::max(1.0, logicalRect.width()))));
        const int lh = std::max(1, static_cast<int>(std::lround(std::max(1.0, logicalRect.height()))));
        return QSize(lw, lh);
    }

    void updateStatsSnapshot() {
        stats.hostKind = SurfaceHostKind::WaylandSubsurface;
        stats.syncMode = InteropSyncMode::SharedVulkanQueue;
        stats.fboCopiesPerFrame = 0;
        stats.ringSlotCount = 0;
        stats.surfacePixelSize = computePhysicalPixelSize();
        stats.rendererName = QStringLiteral("mpv-waylandvk-subsurface");
        stats.zeroGlFinishStall = true;
    }

    void setReadyState(bool r) {
        if (ready != r) {
            ready = r;
            if (owner) emit owner->readyChanged(ready);
        }
    }

    void detachActiveSubsurface() {
        if (hostViewport && hostViewportOwned) {
            wl_host::destroyHostViewport(hostViewport);
        }
        hostViewport = nullptr;
        hostViewportOwned = false;
        if (hostSubsurface) {
            wl_host::destroyHostSubsurface(hostSubsurface);
            hostSubsurface = nullptr;
        }
        activeMpvHostSurface = nullptr;
        subsurfaceAttached = false;
        placedBelowParent = false;
        emptyInputRegion = false;
        syncResizeActive = false;
        resizeConfigurePending = false;
        flushHostDisplay();
    }

    void applyViewportDestination() {
        const QSize logical = computeLogicalSize();
        if (hostSubsurface) {
            wl_host::setSubsurfacePosition(
                hostSubsurface,
                static_cast<int32_t>(std::lround(logicalRect.x())),
                static_cast<int32_t>(std::lround(logicalRect.y())));
        }
        if (hostViewport && hostViewportOwned) {
            wl_host::setHostViewportDestination(hostViewport, logical.width(), logical.height());
        }
        flushHostDisplay();
    }

    void sendToplevelConfigureNow() {
#ifdef LUMA_HAS_WL_XDG_SHELL
        if (!activeXdgSurface || !activeXdgSurface->xdgSurfaceRes || !activeXdgSurface->toplevelRes) {
            return;
        }
        const QSize logical = computeLogicalSize();
        wl_array states;
        wl_array_init(&states);
        // Include all four tiled states (xdg_toplevel v2+) so stock mpv strictly constrains
        // its swapchain and wp_viewport destination to the exact Qt video-hole logical rect
        // instead of expanding to the raw 4K/8K video frame size.
        static constexpr uint32_t kEmbeddedStates[] = {
            XDG_TOPLEVEL_STATE_MAXIMIZED,
            XDG_TOPLEVEL_STATE_ACTIVATED,
            XDG_TOPLEVEL_STATE_TILED_LEFT,
            XDG_TOPLEVEL_STATE_TILED_RIGHT,
            XDG_TOPLEVEL_STATE_TILED_TOP,
            XDG_TOPLEVEL_STATE_TILED_BOTTOM,
        };
        for (uint32_t st : kEmbeddedStates) {
            if (auto *slot = static_cast<uint32_t *>(wl_array_add(&states, sizeof(uint32_t)))) {
                *slot = st;
            }
        }
        xdg_toplevel_send_configure(activeXdgSurface->toplevelRes, logical.width(), logical.height(), &states);
        wl_array_release(&states);

        const uint32_t serial = nextConfigureSerial++;
        lastSentConfigureSerial = serial;
        resizeConfigurePending = false;
        xdg_surface_send_configure(activeXdgSurface->xdgSurfaceRes, serial);
        flushServerClients();
#endif
    }

    void enterSyncResize() {
        resizeConfigurePending = true;
        if (!syncResizeActive) {
            syncResizeActive = true;
            if (hostSubsurface) {
                wl_host::setSubsurfaceSync(hostSubsurface);
                flushHostDisplay();
            }
        }
        applyViewportDestination();
        if (resizeDebounceTimer) {
            resizeDebounceTimer->start(std::max(0, resizeDebounceMs));
        }
        if (syncFallbackTimer) {
            syncFallbackTimer->start(kSyncResizeFallbackMs);
        }
    }

    void completeSyncResize() {
        if (!syncResizeActive) return;
        syncResizeActive = false;
        resizeConfigurePending = false;
        ++completedSyncResizeCount;
        if (syncFallbackTimer) syncFallbackTimer->stop();
        if (hostSubsurface) {
            wl_host::setSubsurfaceDesync(hostSubsurface);
            if (adapter && adapter->parentSurface()) {
                wl_host::commitHostSurface(adapter->parentSurface());
            }
            flushHostDisplay();
        }
    }

    void attachSubsurfaceForXdgToplevel(XdgSurfaceState *xdg) {
        if (!xdg) return;
        activeXdgSurface = xdg;
        updateStatsSnapshot();

        if (xdg->hostSurface && adapter && adapter->subcompositor() && adapter->parentSurface()) {
            detachActiveSubsurface();
            activeMpvHostSurface = xdg->hostSurface;
            hostSubsurface = wl_host::createHostSubsurface(
                adapter->subcompositor(), xdg->hostSurface, adapter->parentSurface());
            if (hostSubsurface) {
                wl_host::placeSubsurfaceBelow(hostSubsurface, adapter->parentSurface());
                placedBelowParent = true;
                if (adapter->compositor()) {
                    wl_host::setEmptyInputRegion(adapter->compositor(), xdg->hostSurface);
                    emptyInputRegion = true;
                }
                auto vit = clientOwnedViewports.find(xdg->hostSurface);
                if (vit != clientOwnedViewports.end() && vit->second) {
                    hostViewport = vit->second;
                    hostViewportOwned = false;
                } else if (adapter->viewporter()) {
                    hostViewport = wl_host::createHostViewport(adapter->viewporter(), xdg->hostSurface);
                    hostViewportOwned = (hostViewport != nullptr);
                }
                applyViewportDestination();
                wl_host::setSubsurfaceDesync(hostSubsurface);
                wl_host::commitHostSurface(adapter->parentSurface());
                flushHostDisplay();
                subsurfaceAttached = true;
            }
        } else if (xdg->clientSurfaceRes) {
            // Standalone / offscreen test mode without a host compositor
            subsurfaceAttached = true;
        }

        sendToplevelConfigureNow();
        setReadyState(subsurfaceAttached);
    }

    // --- Generic ProxyObject dispatchers ---

    static void onProxyResourceDestroy(wl_resource *res) {
        auto *obj = static_cast<ProxyObject *>(wl_resource_get_user_data(res));
        if (!obj) return;
        Impl *impl = obj->impl;
        if (impl) {
            impl->resourceToProxy.erase(res);
        }
        obj->clientRes = nullptr;

        if (obj->hostProxy) {
            if (impl) {
                if (reinterpret_cast<wl_surface *>(obj->hostProxy) == impl->activeMpvHostSurface) {
                    impl->detachActiveSubsurface();
                }
                if (obj->interface && obj->interface->name && std::strcmp(obj->interface->name, "wl_surface") == 0) {
                    impl->clientOwnedViewports.erase(reinterpret_cast<wl_surface *>(obj->hostProxy));
                }
                if (obj->interface && obj->interface->name && std::strcmp(obj->interface->name, "wp_viewport") == 0) {
                    for (auto it = impl->clientOwnedViewports.begin(); it != impl->clientOwnedViewports.end();) {
                        if (it->second == reinterpret_cast<wp_viewport *>(obj->hostProxy)) {
                            it = impl->clientOwnedViewports.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                if (reinterpret_cast<wp_viewport *>(obj->hostProxy) == impl->hostViewport && !impl->hostViewportOwned) {
                    impl->hostViewport = nullptr;
                }
                impl->hostToProxy.erase(obj->hostProxy);
            }
            if (obj->hostOwned) {
                wl_proxy_destroy(obj->hostProxy);
            }
            obj->hostProxy = nullptr;
            if (impl) {
                impl->flushHostDisplay();
                impl->updateHostQueuePumpTimer();
            }
        }
        delete obj;
    }

    static int onHostEvent(const void *, void *target, uint32_t opcode,
                           const wl_message *msg, wl_argument *args) {
        auto *hostProxy = static_cast<wl_proxy *>(target);
        auto *obj = static_cast<ProxyObject *>(wl_proxy_get_user_data(hostProxy));
        if (!obj || !obj->impl || !obj->clientRes || obj->impl->tearingDown) {
            closeAllMessageFds(msg, args);
            return 0;
        }
        Impl *impl = obj->impl;

        char tokens[kMaxWaylandArgs];
        bool nullable[kMaxWaylandArgs];
        const int n = parseSignatureTokens(msg->signature, tokens, nullable, kMaxWaylandArgs);
        wl_argument outArgs[kMaxWaylandArgs];
        int fdsToClose[kMaxWaylandArgs];
        int fdCount = 0;

        wl_client *targetClient = wl_resource_get_client(obj->clientRes);
        for (int i = 0; i < n; ++i) {
            outArgs[i] = args[i];
            switch (tokens[i]) {
            case 'h':
                if (args[i].h >= 0) {
                    fdsToClose[fdCount++] = args[i].h;
                }
                break;
            case 'o': {
                auto *argProxy = reinterpret_cast<wl_proxy *>(args[i].o);
                if (!argProxy) {
                    if (nullable[i]) {
                        outArgs[i].o = nullptr;
                    } else {
                        for (int k = 0; k < fdCount; ++k) {
#ifdef Q_OS_UNIX
                            ::close(fdsToClose[k]);
#endif
                        }
                        return 0;
                    }
                } else {
                    auto it = impl->hostToProxy.find(argProxy);
                    if (it != impl->hostToProxy.end() && it->second && it->second->clientRes
                        && wl_resource_get_client(it->second->clientRes) == targetClient) {
                        outArgs[i].o = reinterpret_cast<wl_object *>(it->second->clientRes);
                    } else if (nullable[i]) {
                        outArgs[i].o = nullptr;
                    } else {
                        // Unmapped non-nullable object (e.g. host wl_output owned by Qt): skip safely.
                        for (int k = 0; k < fdCount; ++k) {
#ifdef Q_OS_UNIX
                            ::close(fdsToClose[k]);
#endif
                        }
                        return 0;
                    }
                }
                break;
            }
            case 'n': {
                auto *childProxy = reinterpret_cast<wl_proxy *>(args[i].o);
                const wl_interface *childIface = msg->types ? msg->types[i] : nullptr;
                if (!childProxy || !childIface || !targetClient) {
                    for (int k = 0; k < fdCount; ++k) {
#ifdef Q_OS_UNIX
                        ::close(fdsToClose[k]);
#endif
                    }
                    return 0;
                }
                const uint32_t ver = wl_proxy_get_version(childProxy);
                wl_resource *childRes = wl_resource_create(targetClient, childIface, static_cast<int>(ver), 0);
                if (!childRes) {
                    wl_proxy_destroy(childProxy);
                    for (int k = 0; k < fdCount; ++k) {
#ifdef Q_OS_UNIX
                        ::close(fdsToClose[k]);
#endif
                    }
                    return 0;
                }
                impl->registerProxyPair(childRes, childProxy, childIface);
                outArgs[i].o = reinterpret_cast<wl_object *>(childRes);
                break;
            }
            default:
                break;
            }
        }

        wl_resource_post_event_array(obj->clientRes, opcode, outArgs);
        for (int k = 0; k < fdCount; ++k) {
#ifdef Q_OS_UNIX
            ::close(fdsToClose[k]);
#endif
        }
        impl->flushServerClients();

        if (isSelfDestroyingEvent(obj->interface, msg->name)) {
            wl_resource *res = obj->clientRes;
            if (res) {
                wl_resource_destroy(res);
            }
        }
        return 0;
    }

    static int onClientRequest(const void *, void *target, uint32_t opcode,
                               const wl_message *msg, wl_argument *args) {
        auto *clientRes = static_cast<wl_resource *>(target);
        auto *obj = static_cast<ProxyObject *>(wl_resource_get_user_data(clientRes));
        if (!obj || !obj->impl || !obj->hostProxy || obj->impl->tearingDown) {
            closeAllMessageFds(msg, args);
            return 0;
        }
        Impl *impl = obj->impl;
        const char *ifaceName = obj->interface ? obj->interface->name : "";

        // Guardrail: Keep empty input mask on mpv's subsurface so Qt Quick overlay receives all input.
        if (std::strcmp(ifaceName, "wl_surface") == 0
            && std::strcmp(msg->name, "set_input_region") == 0
            && reinterpret_cast<wl_surface *>(obj->hostProxy) == impl->activeMpvHostSurface) {
            if (impl->adapter && impl->adapter->compositor()) {
                wl_host::setEmptyInputRegion(impl->adapter->compositor(), impl->activeMpvHostSurface);
                impl->flushHostDisplay();
            }
            return 0;
        }

        // Guardrail: NEVER call wp_color_manager_v1.get_surface on Qt's parent wl_surface.
        if (std::strcmp(ifaceName, "wp_color_manager_v1") == 0
            && std::strcmp(msg->name, "get_surface") == 0) {
            auto *surfRes = reinterpret_cast<wl_resource *>(args[1].o);
            auto it = impl->resourceToProxy.find(surfRes);
            wl_surface *targetSurf = (it != impl->resourceToProxy.end() && it->second)
                                         ? reinterpret_cast<wl_surface *>(it->second->hostProxy)
                                         : nullptr;
            if (!targetSurf || (impl->adapter && targetSurf == impl->adapter->parentSurface())) {
                qWarning() << "[WaylandSubsurfaceMpvHost] Blocked wp_color_manager_v1.get_surface on non-child surface";
                return 0;
            }
        }

        // Avoid wp_viewporter::viewport_exists if mpv creates its own wp_viewport before or after get_toplevel.
        wl_surface *mpvViewportTargetSurf = nullptr;
        if (std::strcmp(ifaceName, "wp_viewporter") == 0
            && std::strcmp(msg->name, "get_viewport") == 0) {
            auto *surfRes = reinterpret_cast<wl_resource *>(args[1].o);
            auto it = impl->resourceToProxy.find(surfRes);
            wl_surface *targetSurf = (it != impl->resourceToProxy.end() && it->second)
                                         ? reinterpret_cast<wl_surface *>(it->second->hostProxy)
                                         : nullptr;
            mpvViewportTargetSurf = targetSurf;
            if (targetSurf && targetSurf == impl->activeMpvHostSurface && impl->hostViewport && impl->hostViewportOwned) {
                wl_host::destroyHostViewport(impl->hostViewport);
                impl->hostViewport = nullptr;
                impl->hostViewportOwned = false;
            }
        }

        char tokens[kMaxWaylandArgs];
        const int n = parseSignatureTokens(msg->signature, tokens, nullptr, kMaxWaylandArgs);
        wl_argument hostArgs[kMaxWaylandArgs];
        int fdsToClose[kMaxWaylandArgs];
        int fdCount = 0;

        int newIdIndex = -1;
        uint32_t newIdValue = 0;
        const wl_interface *newIdIface = nullptr;

        for (int i = 0; i < n; ++i) {
            hostArgs[i] = args[i];
            switch (tokens[i]) {
            case 'h':
                if (args[i].h >= 0) {
                    fdsToClose[fdCount++] = args[i].h;
                }
                break;
            case 'o': {
                auto *argRes = reinterpret_cast<wl_resource *>(args[i].o);
                if (!argRes) {
                    hostArgs[i].o = nullptr;
                } else {
                    auto it = impl->resourceToProxy.find(argRes);
                    hostArgs[i].o = (it != impl->resourceToProxy.end() && it->second)
                                        ? reinterpret_cast<wl_object *>(it->second->hostProxy)
                                        : nullptr;
                }
                break;
            }
            case 'n':
                newIdIndex = i;
                newIdValue = args[i].n;
                newIdIface = msg->types ? msg->types[i] : nullptr;
                hostArgs[i].o = nullptr;
                break;
            default:
                break;
            }
        }

        // Clamp mpv's wp_viewport.set_destination on the active subsurface to the Qt video-hole
        // logical geometry so a 4K/8K stream can never overflow the parent Qt window.
        if (std::strcmp(ifaceName, "wp_viewport") == 0
            && std::strcmp(msg->name, "set_destination") == 0
            && reinterpret_cast<wp_viewport *>(obj->hostProxy) == impl->hostViewport
            && n >= 2 && tokens[0] == 'i' && tokens[1] == 'i') {
            const QSize logical = impl->computeLogicalSize();
            hostArgs[0].i = logical.width();
            hostArgs[1].i = logical.height();
        }

        const bool isDestructor = isDestructorRequest(obj->interface, msg->name);
        const uint32_t flags = isDestructor ? WL_MARSHAL_FLAG_DESTROY : 0u;
        const uint32_t parentVer = wl_proxy_get_version(obj->hostProxy);

        wl_proxy *childHostProxy = wl_proxy_marshal_array_flags(
            obj->hostProxy,
            opcode,
            newIdIface,
            newIdIface ? std::min<uint32_t>(parentVer, static_cast<uint32_t>(newIdIface->version)) : parentVer,
            flags,
            hostArgs);

        // Strict FD hygiene: close every received FD immediately after marshaling to libwayland-client.
        for (int k = 0; k < fdCount; ++k) {
#ifdef Q_OS_UNIX
            ::close(fdsToClose[k]);
#endif
        }

        if (newIdIndex >= 0 && newIdIface && childHostProxy) {
            const uint32_t childVer = wl_proxy_get_version(childHostProxy);
            wl_resource *childRes = wl_resource_create(
                wl_resource_get_client(clientRes), newIdIface, static_cast<int>(childVer), newIdValue);
            if (childRes) {
                impl->registerProxyPair(childRes, childHostProxy, newIdIface);
                if (mpvViewportTargetSurf) {
                    impl->clientOwnedViewports[mpvViewportTargetSurf] = reinterpret_cast<wp_viewport *>(childHostProxy);
                    if (mpvViewportTargetSurf == impl->activeMpvHostSurface) {
                        impl->hostViewport = reinterpret_cast<wp_viewport *>(childHostProxy);
                        impl->hostViewportOwned = false;
                    }
                }
            } else {
                wl_proxy_destroy(childHostProxy);
                wl_resource_post_no_memory(clientRes);
            }
        }

        // Track presented frames & synchronized resize completion on wl_surface.commit.
        if (std::strcmp(ifaceName, "wl_surface") == 0 && std::strcmp(msg->name, "commit") == 0) {
            if (reinterpret_cast<wl_surface *>(obj->hostProxy) == impl->activeMpvHostSurface) {
                ++impl->stats.presentedFrames;
                if (impl->syncResizeActive && !impl->resizeConfigurePending
                    && impl->lastAckedConfigureSerial >= impl->lastSentConfigureSerial
                    && impl->lastSentConfigureSerial > 0) {
                    impl->completeSyncResize();
                }
                if (impl->owner) emit impl->owner->statsChanged();
            }
        }

        if (isDestructor) {
            // hostProxy was already destroyed by WL_MARSHAL_FLAG_DESTROY.
            if (reinterpret_cast<wl_surface *>(obj->hostProxy) == impl->activeMpvHostSurface) {
                impl->detachActiveSubsurface();
            }
            impl->hostToProxy.erase(obj->hostProxy);
            obj->hostProxy = nullptr;
            obj->hostOwned = false;
            wl_resource_destroy(clientRes);
        }

        impl->flushHostDisplay();

        // Enqueue an asynchronous wl_display_sync barrier on hostQueue so any subsequent client
        // wl_display.sync is deferred until the host compositor finishes its reply burst
        // (critical for NVIDIA Vulkan WSI zwp_linux_dmabuf_v1.get_surface_feedback and
        // wp_color_manager_v1 / wp_image_description_v1 queries).
        if ((std::strcmp(ifaceName, "zwp_linux_dmabuf_v1") == 0
             && (std::strcmp(msg->name, "get_default_feedback") == 0
                 || std::strcmp(msg->name, "get_surface_feedback") == 0))
            || (std::strcmp(ifaceName, "wp_color_manager_v1") == 0
                && std::strcmp(msg->name, "get_surface_feedback") == 0)
            || (std::strcmp(ifaceName, "wp_color_management_surface_feedback_v1") == 0
                && std::strcmp(msg->name, "get_preferred") == 0)
            || (std::strcmp(ifaceName, "wp_image_description_v1") == 0
                && std::strcmp(msg->name, "get_information") == 0)) {
            impl->enqueueHostSyncBarrier();
        }
        return 0;
    }

    ProxyObject *registerProxyPair(wl_resource *clientRes, wl_proxy *hostProxy, const wl_interface *iface) {
        auto *obj = new ProxyObject();
        obj->impl = this;
        obj->interface = iface;
        obj->clientRes = clientRes;
        obj->hostProxy = hostProxy;
        obj->hostOwned = true;

        resourceToProxy[clientRes] = obj;
        hostToProxy[hostProxy] = obj;

        if (hostQueue && hostProxy) {
            wl_proxy_set_queue(hostProxy, hostQueue);
        }
        wl_resource_set_dispatcher(clientRes, &Impl::onClientRequest, nullptr, obj, &Impl::onProxyResourceDestroy);
        wl_proxy_add_dispatcher(hostProxy, &Impl::onHostEvent, nullptr, obj);
        updateHostQueuePumpTimer();
        return obj;
    }

    static void onForwardedGlobalBind(wl_client *wlClient, void *data, uint32_t version, uint32_t id) {
        auto *fg = static_cast<ForwardedGlobal *>(data);
        if (!fg || !fg->impl || !fg->interface || !fg->impl->hostRegistry) return;
        Impl *impl = fg->impl;
        const uint32_t bindVer = std::min<uint32_t>(version, fg->version);
        wl_resource *res = wl_resource_create(wlClient, fg->interface, static_cast<int>(bindVer), id);
        if (!res) {
            wl_client_post_no_memory(wlClient);
            return;
        }
        wl_proxy *hostProxy = wl_host::bindHostGlobal(impl->hostRegistry, fg->hostName, fg->interface, bindVer);
        if (!hostProxy) {
            wl_resource_destroy(res);
            return;
        }
        impl->registerProxyPair(res, hostProxy, fg->interface);
        impl->flushHostDisplay();
        const char *iname = fg->interface->name ? fg->interface->name : "";
        if (std::strcmp(iname, "zwp_linux_dmabuf_v1") == 0
            || std::strcmp(iname, "wl_shm") == 0
            || std::strcmp(iname, "wl_output") == 0
            || std::strcmp(iname, "wp_presentation") == 0
            || std::strcmp(iname, "wp_color_manager_v1") == 0
            || std::strcmp(iname, "wp_color_representation_manager_v1") == 0) {
            impl->enqueueHostSyncBarrier();
        }
    }

    // --- Local fallback wl_compositor (used only in standalone/offscreen test mode without host wl_display) ---

    static void onLocalSurfaceDestroy(wl_resource *res) {
        auto *ls = static_cast<LocalSurface *>(wl_resource_get_user_data(res));
        if (!ls) return;
        if (ls->impl) {
            ls->impl->localSurfaces.erase(res);
        }
        delete ls;
    }

    static void localSurfaceDestroyReq(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
    static void localSurfaceAttach(wl_client *, wl_resource *, wl_resource *, int32_t, int32_t) {}
    static void localSurfaceDamage(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
    static void localSurfaceFrame(wl_client *c, wl_resource *, uint32_t cbId) {
        wl_resource *cb = wl_resource_create(c, &wl_callback_interface, 1, cbId);
        if (cb) {
            wl_callback_send_done(cb, 0);
            wl_resource_destroy(cb);
        }
    }
    static void localSurfaceSetOpaqueRegion(wl_client *, wl_resource *, wl_resource *) {}
    static void localSurfaceSetInputRegion(wl_client *, wl_resource *, wl_resource *) {}
    static void localSurfaceCommit(wl_client *, wl_resource *res) {
        auto *ls = static_cast<LocalSurface *>(wl_resource_get_user_data(res));
        if (!ls || !ls->impl) return;
        Impl *impl = ls->impl;
        ++impl->stats.presentedFrames;
        if (impl->syncResizeActive && !impl->resizeConfigurePending
            && impl->lastAckedConfigureSerial >= impl->lastSentConfigureSerial
            && impl->lastSentConfigureSerial > 0) {
            impl->completeSyncResize();
        }
        if (impl->owner) emit impl->owner->statsChanged();
    }
    static void localSurfaceSetBufferTransform(wl_client *, wl_resource *, int32_t) {}
    static void localSurfaceSetBufferScale(wl_client *, wl_resource *, int32_t) {}
    static void localSurfaceDamageBuffer(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
    static void localSurfaceOffset(wl_client *, wl_resource *, int32_t, int32_t) {}

    static void localRegionDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
    static void localRegionAdd(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
    static void localRegionSubtract(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}

    static void localCompositorCreateSurface(wl_client *c, wl_resource *res, uint32_t id) {
        auto *impl = static_cast<Impl *>(wl_resource_get_user_data(res));
        wl_resource *surf = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(res), id);
        if (!surf) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct wl_surface_interface kSurfaceImpl = {
            &Impl::localSurfaceDestroyReq,
            &Impl::localSurfaceAttach,
            &Impl::localSurfaceDamage,
            &Impl::localSurfaceFrame,
            &Impl::localSurfaceSetOpaqueRegion,
            &Impl::localSurfaceSetInputRegion,
            &Impl::localSurfaceCommit,
            &Impl::localSurfaceSetBufferTransform,
            &Impl::localSurfaceSetBufferScale,
            &Impl::localSurfaceDamageBuffer,
#ifdef WL_SURFACE_OFFSET_SINCE_VERSION
            &Impl::localSurfaceOffset,
#endif
        };
        auto *ls = new LocalSurface();
        ls->impl = impl;
        ls->surfaceRes = surf;
        if (impl) impl->localSurfaces[surf] = ls;
        wl_resource_set_implementation(surf, &kSurfaceImpl, ls, &Impl::onLocalSurfaceDestroy);
    }

    static void localCompositorCreateRegion(wl_client *c, wl_resource *, uint32_t id) {
        wl_resource *reg = wl_resource_create(c, &wl_region_interface, 1, id);
        if (!reg) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct wl_region_interface kRegionImpl = {
            &Impl::localRegionDestroy,
            &Impl::localRegionAdd,
            &Impl::localRegionSubtract,
        };
        wl_resource_set_implementation(reg, &kRegionImpl, nullptr, nullptr);
    }

    static void onLocalCompositorBind(wl_client *c, void *data, uint32_t version, uint32_t id) {
        const uint32_t bindVer = std::min<uint32_t>(version, 4);
        wl_resource *res = wl_resource_create(c, &wl_compositor_interface, static_cast<int>(bindVer), id);
        if (!res) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct wl_compositor_interface kCompImpl = {
            &Impl::localCompositorCreateSurface,
            &Impl::localCompositorCreateRegion,
        };
        wl_resource_set_implementation(res, &kCompImpl, data, nullptr);
    }

    // --- Local xdg_wm_base / xdg_surface / xdg_toplevel interception ---

#ifdef LUMA_HAS_WL_XDG_SHELL
    static void onXdgToplevelDestroy(wl_resource *res) {
        auto *xdg = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
        if (!xdg) return;
        if (xdg->toplevelRes == res) {
            xdg->toplevelRes = nullptr;
        }
        if (xdg->impl && xdg->impl->activeXdgSurface == xdg) {
            xdg->impl->detachActiveSubsurface();
            xdg->impl->activeXdgSurface = nullptr;
            xdg->impl->setReadyState(false);
        }
    }

    static void onXdgSurfaceDestroy(wl_resource *res) {
        auto *xdg = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
        if (!xdg) return;
        if (xdg->toplevelRes) {
            wl_resource_set_user_data(xdg->toplevelRes, nullptr);
            xdg->toplevelRes = nullptr;
        }
        if (xdg->impl) {
            if (xdg->impl->activeXdgSurface == xdg) {
                xdg->impl->detachActiveSubsurface();
                xdg->impl->activeXdgSurface = nullptr;
                xdg->impl->setReadyState(false);
            }
            xdg->impl->xdgSurfaces.erase(xdg);
        }
        delete xdg;
    }

    static void xdgToplevelDestroyReq(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
    static void xdgToplevelSetParent(wl_client *, wl_resource *, wl_resource *) {}
    static void xdgToplevelSetTitle(wl_client *, wl_resource *, const char *) {}
    static void xdgToplevelSetAppId(wl_client *, wl_resource *, const char *) {}
    static void xdgToplevelShowWindowMenu(wl_client *, wl_resource *, wl_resource *, uint32_t, int32_t, int32_t) {}
    static void xdgToplevelMove(wl_client *, wl_resource *, wl_resource *, uint32_t) {}
    static void xdgToplevelResize(wl_client *, wl_resource *, wl_resource *, uint32_t, uint32_t) {}
    static void xdgToplevelSetMaxSize(wl_client *, wl_resource *, int32_t, int32_t) {}
    static void xdgToplevelSetMinSize(wl_client *, wl_resource *, int32_t, int32_t) {}
    static void xdgToplevelSetMaximized(wl_client *, wl_resource *res) {
        auto *xdg = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
        if (xdg && xdg->impl && xdg->impl->activeXdgSurface == xdg) {
            xdg->impl->sendToplevelConfigureNow();
        }
    }
    static void xdgToplevelUnsetMaximized(wl_client *, wl_resource *res) {
        auto *xdg = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
        if (xdg && xdg->impl && xdg->impl->activeXdgSurface == xdg) {
            xdg->impl->sendToplevelConfigureNow();
        }
    }
    static void xdgToplevelSetFullscreen(wl_client *, wl_resource *res, wl_resource *) {
        auto *xdg = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
        if (xdg && xdg->impl && xdg->impl->activeXdgSurface == xdg) {
            xdg->impl->sendToplevelConfigureNow();
        }
    }
    static void xdgToplevelUnsetFullscreen(wl_client *, wl_resource *res) {
        auto *xdg = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
        if (xdg && xdg->impl && xdg->impl->activeXdgSurface == xdg) {
            xdg->impl->sendToplevelConfigureNow();
        }
    }
    static void xdgToplevelSetMinimized(wl_client *, wl_resource *) {}

    static void xdgSurfaceDestroyReq(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

    static void xdgSurfaceGetToplevel(wl_client *c, wl_resource *res, uint32_t id) {
        auto *xdg = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
        if (!xdg || !xdg->impl) return;
        wl_resource *toplevel = wl_resource_create(c, &xdg_toplevel_interface, wl_resource_get_version(res), id);
        if (!toplevel) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct xdg_toplevel_interface kToplevelImpl = {
            &Impl::xdgToplevelDestroyReq,
            &Impl::xdgToplevelSetParent,
            &Impl::xdgToplevelSetTitle,
            &Impl::xdgToplevelSetAppId,
            &Impl::xdgToplevelShowWindowMenu,
            &Impl::xdgToplevelMove,
            &Impl::xdgToplevelResize,
            &Impl::xdgToplevelSetMaxSize,
            &Impl::xdgToplevelSetMinSize,
            &Impl::xdgToplevelSetMaximized,
            &Impl::xdgToplevelUnsetMaximized,
            &Impl::xdgToplevelSetFullscreen,
            &Impl::xdgToplevelUnsetFullscreen,
            &Impl::xdgToplevelSetMinimized,
        };
        xdg->toplevelRes = toplevel;
        wl_resource_set_implementation(toplevel, &kToplevelImpl, xdg, &Impl::onXdgToplevelDestroy);
        xdg->impl->attachSubsurfaceForXdgToplevel(xdg);
    }

    static void xdgSurfaceGetPopup(wl_client *c, wl_resource *res, uint32_t id, wl_resource *, wl_resource *) {
        wl_resource *popup = wl_resource_create(c, &xdg_popup_interface, wl_resource_get_version(res), id);
        if (popup) {
            wl_resource_destroy(popup);
        }
    }

    static void xdgSurfaceSetWindowGeometry(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}

    static void xdgSurfaceAckConfigure(wl_client *, wl_resource *res, uint32_t serial) {
        auto *xdg = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
        if (xdg && xdg->impl) {
            xdg->impl->lastAckedConfigureSerial = serial;
        }
    }

    static void xdgWmBaseDestroyReq(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

    static void xdgWmBaseCreatePositioner(wl_client *c, wl_resource *res, uint32_t id) {
        wl_resource *pos = wl_resource_create(c, &xdg_positioner_interface, wl_resource_get_version(res), id);
        if (pos) {
            wl_resource_destroy(pos);
        }
    }

    static void xdgWmBaseGetXdgSurface(wl_client *c, wl_resource *res, uint32_t id, wl_resource *surfaceRes) {
        auto *impl = static_cast<Impl *>(wl_resource_get_user_data(res));
        if (!impl) return;
        wl_resource *xdgRes = wl_resource_create(c, &xdg_surface_interface, wl_resource_get_version(res), id);
        if (!xdgRes) {
            wl_client_post_no_memory(c);
            return;
        }
        auto *xdg = new XdgSurfaceState();
        xdg->impl = impl;
        xdg->xdgSurfaceRes = xdgRes;
        xdg->clientSurfaceRes = surfaceRes;
        auto it = impl->resourceToProxy.find(surfaceRes);
        if (it != impl->resourceToProxy.end() && it->second && it->second->hostProxy) {
            xdg->hostSurface = reinterpret_cast<wl_surface *>(it->second->hostProxy);
        }
        impl->xdgSurfaces.insert(xdg);

        static const struct xdg_surface_interface kXdgSurfaceImpl = {
            &Impl::xdgSurfaceDestroyReq,
            &Impl::xdgSurfaceGetToplevel,
            &Impl::xdgSurfaceGetPopup,
            &Impl::xdgSurfaceSetWindowGeometry,
            &Impl::xdgSurfaceAckConfigure,
        };
        wl_resource_set_implementation(xdgRes, &kXdgSurfaceImpl, xdg, &Impl::onXdgSurfaceDestroy);
    }

    static void xdgWmBasePong(wl_client *, wl_resource *, uint32_t) {}

    static void onXdgWmBaseBind(wl_client *c, void *data, uint32_t version, uint32_t id) {
        const uint32_t bindVer = std::min<uint32_t>(version, 3);
        wl_resource *res = wl_resource_create(c, &xdg_wm_base_interface, static_cast<int>(bindVer), id);
        if (!res) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct xdg_wm_base_interface kXdgWmBaseImpl = {
            &Impl::xdgWmBaseDestroyReq,
            &Impl::xdgWmBaseCreatePositioner,
            &Impl::xdgWmBaseGetXdgSurface,
            &Impl::xdgWmBasePong,
        };
        wl_resource_set_implementation(res, &kXdgWmBaseImpl, data, nullptr);
    }
#endif // LUMA_HAS_WL_XDG_SHELL

    static void onClientDestroyed(wl_listener *listener, void *) {
        Impl *impl = wl_container_of(listener, impl, clientDestroyListener);
        if (!impl) return;
        impl->client = nullptr;
        impl->clientDestroyListenerRegistered = false;
        if (!impl->tearingDown) {
            impl->detachActiveSubsurface();
            impl->setReadyState(false);
            if (impl->owner) {
                emit impl->owner->clientDisconnected();
                emit impl->owner->surfaceLost(QStringLiteral("Wayland proxy client disconnected (EOF)"));
            }
        }
    }

    void setupHostGlobalForwarding() {
        wl_display *dpy = hostDisplay();
        if (!dpy) {
            // Standalone / offscreen mode: expose a minimal local wl_compositor for tests.
            registerServerGlobal(&wl_compositor_interface, 4, this, &Impl::onLocalCompositorBind);
            hostGlobalsReady = true;
            return;
        }

        hostGlobalsReady = false;
        initialGlobalsSyncSeq = ++nextHostSyncSeq;

        wl_host::RegistryCallbacks cbs;
        cbs.onGlobal = [this](uint32_t name, const char *interface, uint32_t version) {
            if (tearingDown) return;
            uint32_t maxVer = 1;
            const wl_interface *iface = resolveForwardedInterface(interface, &maxVer);
            if (!iface || !serverDisplay) return;
            const uint32_t advVer = std::min<uint32_t>(version, maxVer);
            auto fg = std::make_unique<ForwardedGlobal>();
            fg->impl = this;
            fg->hostName = name;
            fg->version = advVer;
            fg->interface = iface;
            fg->serverName = registerServerGlobal(iface, advVer, fg.get(), &Impl::onForwardedGlobalBind);
            if (fg->serverName != 0) {
                forwardedGlobals.push_back(std::move(fg));
            }
        };
        cbs.onGlobalRemove = [this](uint32_t name) {
            if (tearingDown) return;
            for (auto it = forwardedGlobals.begin(); it != forwardedGlobals.end(); ++it) {
                if ((*it)->hostName == name) {
                    unregisterServerGlobal((*it)->serverName);
                    forwardedGlobals.erase(it);
                    break;
                }
            }
        };
        const uint64_t initSeq = initialGlobalsSyncSeq;
        cbs.onInitialGlobalsDone = [this, initSeq]() {
            if (tearingDown) return;
            hostGlobalsReady = true;
            if (initSeq > completedHostSyncSeq) {
                completedHostSyncSeq = initSeq;
            }
            resolveDeferredClientSyncs();
            updateHostQueuePumpTimer();
        };
        hostRegistry = wl_host::createHostRegistry(dpy, hostQueue, std::move(cbs));
        if (!hostRegistry || hostRegistry->initialSyncDone) {
            hostGlobalsReady = true;
            if (initSeq > completedHostSyncSeq) {
                completedHostSyncSeq = initSeq;
            }
        }
        updateHostQueuePumpTimer();
    }
#endif // LUMA_HAS_WAYLAND_NATIVE && LUMA_HAS_WAYLAND_SERVER

    void disconnectWindowHooks() {
        QObject::disconnect(winWidthConn);
        QObject::disconnect(winHeightConn);
        QObject::disconnect(winVisibleConn);
        QObject::disconnect(winScreenConn);
        QObject::disconnect(winDestroyedConn);
        observedWindow = nullptr;
    }

    void attachWindowHooks(QQuickWindow *win) {
        disconnectWindowHooks();
        observedWindow = win;
        if (!win || !owner) return;

        logicalRect = QRectF(0.0, 0.0, std::max(1, win->width()), std::max(1, win->height()));
        devicePixelRatio = win->devicePixelRatio();

        auto onResized = [this, win]() {
            if (!win || !serverRunning) return;
            owner->setViewportGeometry(
                QRectF(logicalRect.x(), logicalRect.y(), std::max(1, win->width()), std::max(1, win->height())),
                win->devicePixelRatio());
        };
        winWidthConn = QObject::connect(win, &QWindow::widthChanged, owner, onResized);
        winHeightConn = QObject::connect(win, &QWindow::heightChanged, owner, onResized);
        winScreenConn = QObject::connect(win, &QWindow::screenChanged, owner, onResized);
        winVisibleConn = QObject::connect(win, &QWindow::visibleChanged, owner, [this](bool visible) {
            if (!visible && serverRunning) {
                owner->handleParentWindowHidden();
            }
        });
        winDestroyedConn = QObject::connect(win, &QObject::destroyed, owner, [this]() {
            observedWindow = nullptr;
            if (serverRunning) {
                owner->teardown();
                emit owner->surfaceLost(QStringLiteral("Parent window destroyed"));
            }
        });
    }
};

WaylandSubsurfaceMpvHost::WaylandSubsurfaceMpvHost(WaylandDisplayAdapter *adapter, QObject *parent)
    : QObject(parent), m_impl(std::make_unique<Impl>()) {
    m_impl->owner = this;
    m_impl->adapter = adapter;

    m_impl->resizeDebounceTimer = new QTimer(this);
    m_impl->resizeDebounceTimer->setSingleShot(true);
    connect(m_impl->resizeDebounceTimer, &QTimer::timeout, this, [this]() {
#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
        if (m_impl && m_impl->serverRunning) {
            m_impl->sendToplevelConfigureNow();
        }
#endif
    });

    m_impl->syncFallbackTimer = new QTimer(this);
    m_impl->syncFallbackTimer->setSingleShot(true);
    connect(m_impl->syncFallbackTimer, &QTimer::timeout, this, [this]() {
#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
        if (m_impl && m_impl->serverRunning) {
            m_impl->completeSyncResize();
        }
#endif
    });

    m_impl->stats.hostKind = SurfaceHostKind::WaylandSubsurface;
    m_impl->stats.syncMode = InteropSyncMode::SharedVulkanQueue;
    m_impl->stats.rendererName = QStringLiteral("mpv-waylandvk-subsurface");
    m_impl->stats.zeroGlFinishStall = true;

    if (adapter && adapter->attachedWindow()) {
        m_impl->attachWindowHooks(adapter->attachedWindow());
    }
}

WaylandSubsurfaceMpvHost::~WaylandSubsurfaceMpvHost() {
    teardown();
}

bool WaylandSubsurfaceMpvHost::isReady() const {
    return m_impl && m_impl->ready;
}

void WaylandSubsurfaceMpvHost::requestFrameUpdate() {
#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
    if (m_impl && m_impl->serverRunning) {
        m_impl->flushServerClients();
        m_impl->flushHostDisplay();
    }
#endif
}

void WaylandSubsurfaceMpvHost::setPostParams(const VideoPostParams &params) {
    if (!m_impl) return;
    m_impl->postParams = params;
    emit statsChanged();
}

SurfaceHostStats WaylandSubsurfaceMpvHost::stats() const {
    if (!m_impl) return {};
    SurfaceHostStats s = m_impl->stats;
    s.hostKind = SurfaceHostKind::WaylandSubsurface;
    const double scale = (std::isfinite(m_impl->devicePixelRatio) && m_impl->devicePixelRatio > 0.0)
                             ? m_impl->devicePixelRatio
                             : 1.0;
    s.surfacePixelSize = QSize(
        std::max(1, static_cast<int>(std::lround(std::max(1.0, m_impl->logicalRect.width()) * scale))),
        std::max(1, static_cast<int>(std::lround(std::max(1.0, m_impl->logicalRect.height()) * scale))));
    return s;
}

void WaylandSubsurfaceMpvHost::setDisplayAdapter(WaylandDisplayAdapter *adapter) {
    if (!m_impl) return;
    m_impl->adapter = adapter;
    if (adapter && adapter->attachedWindow()) {
        m_impl->attachWindowHooks(adapter->attachedWindow());
    } else {
        m_impl->disconnectWindowHooks();
    }
}

void WaylandSubsurfaceMpvHost::setResizeDebounceMs(int ms) {
    if (m_impl) {
        m_impl->resizeDebounceMs = std::clamp(ms, 0, 500);
    }
}

int WaylandSubsurfaceMpvHost::resizeDebounceMs() const {
    return m_impl ? m_impl->resizeDebounceMs : kDefaultResizeDebounceMs;
}

bool WaylandSubsurfaceMpvHost::start() {
    if (!m_impl) return false;
    teardown();

#if defined(Q_OS_UNIX) && defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
    int fds[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) {
        qWarning() << "[WaylandSubsurfaceMpvHost] socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC) failed:" << errno;
        return false;
    }

    m_impl->serverDisplay = wl_display_create();
    if (!m_impl->serverDisplay) {
        ::close(fds[0]);
        ::close(fds[1]);
        return false;
    }

    m_impl->clientCreatedListener.notify = &Impl::onClientCreated;
    wl_display_add_client_created_listener(m_impl->serverDisplay, &m_impl->clientCreatedListener);
    m_impl->clientCreatedListenerRegistered = true;

    if (wl_display *dpy = m_impl->hostDisplay()) {
        m_impl->hostQueue = wl_display_create_queue(dpy);
        if (auto *disp = QCoreApplication::eventDispatcher()) {
            m_impl->hostQueueAwakeConn = QObject::connect(disp, &QAbstractEventDispatcher::awake, this, [this]() {
                if (m_impl) m_impl->pumpHostQueue();
            });
            m_impl->hostQueueBlockConn = QObject::connect(disp, &QAbstractEventDispatcher::aboutToBlock, this, [this]() {
                if (m_impl) m_impl->pumpHostQueue();
            });
        }
        m_impl->hostSyncPumpTimer = new QTimer(this);
        m_impl->hostSyncPumpTimer->setInterval(2);
        connect(m_impl->hostSyncPumpTimer, &QTimer::timeout, this, [this]() {
            if (m_impl) m_impl->pumpHostQueue();
        });
    }

    m_impl->setupHostGlobalForwarding();
#ifdef LUMA_HAS_WL_XDG_SHELL
    m_impl->registerServerGlobal(&xdg_wm_base_interface, 3, m_impl.get(), &Impl::onXdgWmBaseBind);
#endif

    // Bind a private 0600 Unix listening socket in $XDG_RUNTIME_DIR so multi-connection
    // clients (mpv + Vulkan WSI / libplacebo probing wl_display_connect multiple times)
    // connect cleanly without hitting libwayland-client's one-shot WAYLAND_SOCKET unsetenv.
    const QByteArray xdgRuntime = qgetenv("XDG_RUNTIME_DIR");
    if (!xdgRuntime.isEmpty()) {
        static std::atomic<uint64_t> s_socketSeq{0};
        const QString sockName = QStringLiteral("lumacinema-wl-%1-%2")
                                     .arg(static_cast<qulonglong>(::getpid()))
                                     .arg(static_cast<qulonglong>(++s_socketSeq));
        const QByteArray sockNameUtf8 = sockName.toUtf8();
        if (wl_display_add_socket(m_impl->serverDisplay, sockNameUtf8.constData()) == 0) {
            const QByteArray fullPath = xdgRuntime + "/" + sockNameUtf8;
            ::chmod(fullPath.constData(), 0600);
            m_impl->listeningSocketName = sockName;
        }
    }

    // wl_client_create takes ownership of fds[0] on success.
    m_impl->client = wl_client_create(m_impl->serverDisplay, fds[0]);
    if (!m_impl->client) {
        ::close(fds[0]);
        ::close(fds[1]);
        teardown();
        return false;
    }

    m_impl->clientDestroyListener.notify = &Impl::onClientDestroyed;
    wl_client_add_destroy_listener(m_impl->client, &m_impl->clientDestroyListener);
    m_impl->clientDestroyListenerRegistered = true;

    m_impl->clientSocketFd = fds[1];

    wl_event_loop *loop = wl_display_get_event_loop(m_impl->serverDisplay);
    const int loopFd = loop ? wl_event_loop_get_fd(loop) : -1;
    if (loopFd < 0) {
        teardown();
        return false;
    }

    m_impl->socketNotifier = new QSocketNotifier(loopFd, QSocketNotifier::Read, this);
    connect(m_impl->socketNotifier, &QSocketNotifier::activated, this, [this]() {
        if (!m_impl || !m_impl->serverDisplay || m_impl->tearingDown) return;
        wl_event_loop *evLoop = wl_display_get_event_loop(m_impl->serverDisplay);
        if (evLoop) {
            wl_event_loop_dispatch(evLoop, 0);
        }
        if (m_impl && m_impl->serverDisplay && !m_impl->tearingDown) {
            wl_display_flush_clients(m_impl->serverDisplay);
            m_impl->flushHostDisplay();
        }
    });

    if (m_impl->adapter && m_impl->adapter->attachedWindow()) {
        m_impl->attachWindowHooks(m_impl->adapter->attachedWindow());
    }

    m_impl->serverRunning = true;
    m_impl->updateStatsSnapshot();
    emit statsChanged();
    return true;
#else
    return false;
#endif
}

int WaylandSubsurfaceMpvHost::takeClientSocketFd() {
    if (!m_impl || m_impl->clientSocketFd < 0) return -1;
    const int fd = m_impl->clientSocketFd;
    m_impl->clientSocketFd = -1;
    return fd;
}

QString WaylandSubsurfaceMpvHost::waylandSocketName() const {
    return m_impl ? m_impl->listeningSocketName : QString();
}

void WaylandSubsurfaceMpvHost::teardown() {
    if (!m_impl || m_impl->tearingDown) return;
    m_impl->tearingDown = true;

    if (m_impl->resizeDebounceTimer) m_impl->resizeDebounceTimer->stop();
    if (m_impl->syncFallbackTimer) m_impl->syncFallbackTimer->stop();

#ifdef Q_OS_UNIX
    if (m_impl->clientSocketFd >= 0) {
        ::close(m_impl->clientSocketFd);
        m_impl->clientSocketFd = -1;
    }
#endif

#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
    if (m_impl->socketNotifier) {
        m_impl->socketNotifier->setEnabled(false);
        delete m_impl->socketNotifier;
        m_impl->socketNotifier = nullptr;
    }
    if (m_impl->hostSyncPumpTimer) {
        m_impl->hostSyncPumpTimer->stop();
        delete m_impl->hostSyncPumpTimer;
        m_impl->hostSyncPumpTimer = nullptr;
    }
    QObject::disconnect(m_impl->hostQueueAwakeConn);
    QObject::disconnect(m_impl->hostQueueBlockConn);

    // Cancel all in-flight host wl_display_sync barriers and deferred client syncs before
    // destroying serverDisplay, hostRegistry, or hostQueue.
    m_impl->cancelPendingSyncsForTeardown();
    m_impl->detachActiveSubsurface();

    if (m_impl->client && m_impl->clientDestroyListenerRegistered) {
        wl_list_remove(&m_impl->clientDestroyListener.link);
        m_impl->clientDestroyListenerRegistered = false;
    }
    m_impl->client = nullptr;

    if (m_impl->clientCreatedListenerRegistered) {
        wl_list_remove(&m_impl->clientCreatedListener.link);
        m_impl->clientCreatedListenerRegistered = false;
    }

    if (m_impl->serverDisplay) {
        // Destroys all clients and resources (triggering onProxyResourceDestroy / onXdgSurfaceDestroy).
        wl_display_destroy_clients(m_impl->serverDisplay);
        m_impl->clientRegistries.clear();
        m_impl->serverGlobals.clear();
        m_impl->forwardedGlobals.clear();
        wl_display_destroy(m_impl->serverDisplay);
        m_impl->serverDisplay = nullptr;
    }

    if (m_impl->hostRegistry) {
        wl_host::destroyHostRegistry(m_impl->hostRegistry);
        m_impl->hostRegistry = nullptr;
    }
    if (m_impl->hostQueue) {
        wl_event_queue_destroy(m_impl->hostQueue);
        m_impl->hostQueue = nullptr;
    }

    m_impl->nextServerGlobalName = 1;
    m_impl->nextHostSyncSeq = 0;
    m_impl->completedHostSyncSeq = 0;
    m_impl->initialGlobalsSyncSeq = 0;
    m_impl->hostGlobalsReady = false;

    m_impl->resourceToProxy.clear();
    m_impl->hostToProxy.clear();
    m_impl->localSurfaces.clear();
    m_impl->xdgSurfaces.clear();
    m_impl->clientOwnedViewports.clear();
    m_impl->activeXdgSurface = nullptr;
    m_impl->flushHostDisplay();
#endif

    m_impl->serverRunning = false;
    m_impl->subsurfaceAttached = false;
    m_impl->placedBelowParent = false;
    m_impl->emptyInputRegion = false;
    m_impl->syncResizeActive = false;
    m_impl->resizeConfigurePending = false;
    m_impl->completedSyncResizeCount = 0;
    m_impl->lastSentConfigureSerial = 0;
    m_impl->lastAckedConfigureSerial = 0;
    m_impl->listeningSocketName.clear();
    m_impl->tearingDown = false;

    if (m_impl->ready) {
        m_impl->ready = false;
        emit readyChanged(false);
    }
}

void WaylandSubsurfaceMpvHost::setViewportGeometry(const QRectF &logicalRect, double devicePixelRatio) {
    if (!m_impl) return;
    m_impl->logicalRect = QRectF(
        logicalRect.x(),
        logicalRect.y(),
        std::max(1.0, logicalRect.width()),
        std::max(1.0, logicalRect.height()));
    if (std::isfinite(devicePixelRatio) && devicePixelRatio > 0.0) {
        m_impl->devicePixelRatio = devicePixelRatio;
    }

#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
    m_impl->updateStatsSnapshot();
    if (m_impl->serverRunning && m_impl->subsurfaceAttached) {
        m_impl->enterSyncResize();
    }
#endif
    emit statsChanged();
}

void WaylandSubsurfaceMpvHost::handleParentWindowHidden() {
    if (!m_impl || !m_impl->serverRunning) return;
    teardown();
    emit surfaceLost(QStringLiteral("Parent window hidden"));
}

bool WaylandSubsurfaceMpvHost::isServerRunning() const {
    return m_impl && m_impl->serverRunning;
}

bool WaylandSubsurfaceMpvHost::isHostGlobalsReady() const {
#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
    return m_impl && m_impl->hostGlobalsReady;
#else
    return false;
#endif
}

bool WaylandSubsurfaceMpvHost::isSubsurfaceAttached() const {
    return m_impl && m_impl->subsurfaceAttached;
}

bool WaylandSubsurfaceMpvHost::isPlacedBelowParent() const {
    return m_impl && m_impl->placedBelowParent;
}

bool WaylandSubsurfaceMpvHost::hasEmptyInputRegion() const {
    return m_impl && m_impl->emptyInputRegion;
}

bool WaylandSubsurfaceMpvHost::isColorManagementForwarded() const {
#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
    if (!m_impl) return false;
    for (const auto &fg : m_impl->forwardedGlobals) {
        if (fg && fg->interface && fg->interface->name
            && std::strcmp(fg->interface->name, "wp_color_manager_v1") == 0) {
            return true;
        }
    }
#endif
    return false;
}

bool WaylandSubsurfaceMpvHost::isSyncResizeActive() const {
    return m_impl && m_impl->syncResizeActive;
}

int WaylandSubsurfaceMpvHost::completedSyncResizeCount() const {
    return m_impl ? m_impl->completedSyncResizeCount : 0;
}

QSize WaylandSubsurfaceMpvHost::currentLogicalSize() const {
    if (!m_impl) return {};
    return QSize(
        std::max(1, static_cast<int>(std::lround(std::max(1.0, m_impl->logicalRect.width())))),
        std::max(1, static_cast<int>(std::lround(std::max(1.0, m_impl->logicalRect.height())))));
}

uint32_t WaylandSubsurfaceMpvHost::lastSentConfigureSerial() const {
    return m_impl ? m_impl->lastSentConfigureSerial : 0;
}

uint32_t WaylandSubsurfaceMpvHost::lastAckedConfigureSerial() const {
    return m_impl ? m_impl->lastAckedConfigureSerial : 0;
}

QStringList WaylandSubsurfaceMpvHost::forwardedGlobalNames() const {
    QStringList names;
#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
    if (m_impl) {
        for (const auto &fg : m_impl->forwardedGlobals) {
            if (fg && fg->interface && fg->interface->name) {
                names << QString::fromLatin1(fg->interface->name);
            }
        }
    }
#endif
    return names;
}

QStringList WaylandSubsurfaceMpvHost::supportedForwardedGlobals() {
    return {
        QStringLiteral("wl_compositor"),
        QStringLiteral("wl_shm"),
        QStringLiteral("zwp_linux_dmabuf_v1"),
        QStringLiteral("wp_linux_drm_syncobj_manager_v1"),
        QStringLiteral("wp_color_manager_v1"),
        QStringLiteral("wp_color_representation_manager_v1"),
        QStringLiteral("wp_viewporter"),
        QStringLiteral("wp_presentation"),
        QStringLiteral("wp_fractional_scale_manager_v1"),
    };
}

} // namespace luma
