#include "display/WaylandSubsurfaceMpvHostPrivate.hpp"

#include <QAbstractEventDispatcher>
#include <QCoreApplication>
#include <QDebug>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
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

#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)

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

#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)

wl_display *WaylandSubsurfaceMpvHost::Impl::hostDisplay() const {
    return adapter ? adapter->nativeDisplay() : nullptr;
}

void WaylandSubsurfaceMpvHost::Impl::flushHostDisplay() const {
    if (wl_display *dpy = hostDisplay()) {
        wl_display_flush(dpy);
    }
}

void WaylandSubsurfaceMpvHost::Impl::markServerClientsDirty() {
    serverClientsDirty = true;
}

void WaylandSubsurfaceMpvHost::Impl::flushServerClients() {
    if (serverDisplay) {
        wl_display_flush_clients(serverDisplay);
        ++serverClientFlushCount;
        serverClientsDirty = false;
    }
}

void WaylandSubsurfaceMpvHost::Impl::flushServerClientsIfDirty() {
    if (serverClientsDirty) {
        flushServerClients();
    }
}

void WaylandSubsurfaceMpvHost::Impl::pumpHostQueue() {
    if (tearingDown || !hostQueue) return;
    wl_display *dpy = hostDisplay();
    if (!dpy) return;
    const int dispatched = wl_display_dispatch_queue_pending(dpy, hostQueue);
    if (dispatched > 0) {
        markServerClientsDirty();
    }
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
                const int moreDispatched = wl_display_dispatch_queue_pending(dpy, hostQueue);
                if (moreDispatched > 0) {
                    markServerClientsDirty();
                }
            }
        }
    }
#endif
    if (!tearingDown) {
        flushServerClientsIfDirty();
    }
}

uint32_t WaylandSubsurfaceMpvHost::Impl::registerServerGlobal(const wl_interface *iface, uint32_t version,
                                                              void *bindData, wl_global_bind_func_t bindFn) {
    if (!iface || !bindFn) return 0;
    const uint32_t sname = nextServerGlobalName++;
    serverGlobals.push_back(ServerGlobalEntry{sname, iface, version, bindData, bindFn});
    bool sentAny = false;
    for (wl_resource *regRes : clientRegistries) {
        if (regRes) {
            wl_registry_send_global(regRes, sname, iface->name, version);
            sentAny = true;
        }
    }
    if (sentAny) {
        markServerClientsDirty();
        flushServerClientsIfDirty();
    }
    return sname;
}

void WaylandSubsurfaceMpvHost::Impl::unregisterServerGlobal(uint32_t sname) {
    if (sname == 0) return;
    serverGlobals.erase(
        std::remove_if(serverGlobals.begin(), serverGlobals.end(),
                       [sname](const ServerGlobalEntry &e) { return e.serverName == sname; }),
        serverGlobals.end());
    bool sentAny = false;
    for (wl_resource *regRes : clientRegistries) {
        if (regRes) {
            wl_registry_send_global_remove(regRes, sname);
            sentAny = true;
        }
    }
    if (sentAny) {
        markServerClientsDirty();
        flushServerClientsIfDirty();
    }
}

void WaylandSubsurfaceMpvHost::Impl::resolveDeferredClientSyncs() {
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
        markServerClientsDirty();
        flushServerClientsIfDirty();
    }
}

void WaylandSubsurfaceMpvHost::Impl::updateHostQueuePumpTimer() {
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

void WaylandSubsurfaceMpvHost::Impl::completeHostSyncBarrier(uint64_t seq) {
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

void WaylandSubsurfaceMpvHost::Impl::enqueueHostSyncBarrier() {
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

void WaylandSubsurfaceMpvHost::Impl::cancelPendingSyncsForTeardown() {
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

void WaylandSubsurfaceMpvHost::Impl::onDeferredClientSyncDestroyed(wl_listener *listener, void *) {
    DeferredClientSync *ds = wl_container_of(listener, ds, destroyListener);
    if (!ds) return;
    wl_list_remove(&ds->destroyListener.link);
    if (ds->impl) {
        auto &vec = ds->impl->deferredClientSyncs;
        vec.erase(std::remove(vec.begin(), vec.end(), ds), vec.end());
    }
    delete ds;
}

void WaylandSubsurfaceMpvHost::Impl::onClientRegistryDestroy(wl_resource *res) {
    auto *impl = static_cast<Impl *>(wl_resource_get_user_data(res));
    if (impl) {
        impl->clientRegistries.erase(res);
    }
}

void WaylandSubsurfaceMpvHost::Impl::clientRegistryBind(wl_client *wlClient, wl_resource *regRes, uint32_t name,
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

void WaylandSubsurfaceMpvHost::Impl::clientDisplaySync(wl_client *wlClient, wl_resource *displayRes, uint32_t callbackId) {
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

void WaylandSubsurfaceMpvHost::Impl::clientDisplayGetRegistry(wl_client *wlClient, wl_resource *displayRes, uint32_t registryId) {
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

QSize WaylandSubsurfaceMpvHost::Impl::computePhysicalPixelSize() const {
    const double scale = (std::isfinite(devicePixelRatio) && devicePixelRatio > 0.0) ? devicePixelRatio : 1.0;
    const int pw = std::max(1, static_cast<int>(std::lround(std::max(1.0, logicalRect.width()) * scale)));
    const int ph = std::max(1, static_cast<int>(std::lround(std::max(1.0, logicalRect.height()) * scale)));
    return QSize(pw, ph);
}

QSize WaylandSubsurfaceMpvHost::Impl::computeLogicalSize() const {
    const int lw = std::max(1, static_cast<int>(std::lround(std::max(1.0, logicalRect.width()))));
    const int lh = std::max(1, static_cast<int>(std::lround(std::max(1.0, logicalRect.height()))));
    return QSize(lw, lh);
}

void WaylandSubsurfaceMpvHost::Impl::updateStatsSnapshot() {
    stats.hostKind = SurfaceHostKind::WaylandSubsurface;
    stats.syncMode = InteropSyncMode::SharedVulkanQueue;
    stats.fboCopiesPerFrame = 0;
    stats.ringSlotCount = 0;
    stats.surfacePixelSize = computePhysicalPixelSize();
    stats.rendererName = QStringLiteral("mpv-waylandvk-subsurface");
    stats.zeroGlFinishStall = true;
}

void WaylandSubsurfaceMpvHost::Impl::setReadyState(bool r) {
    if (ready != r) {
        ready = r;
        if (owner) emit owner->readyChanged(ready);
    }
}

void WaylandSubsurfaceMpvHost::Impl::detachActiveSubsurface() {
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

void WaylandSubsurfaceMpvHost::Impl::applyViewportDestination() {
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

void WaylandSubsurfaceMpvHost::Impl::sendToplevelConfigureNow() {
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
    markServerClientsDirty();
    flushServerClientsIfDirty();
#endif
}

void WaylandSubsurfaceMpvHost::Impl::enterSyncResize() {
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

void WaylandSubsurfaceMpvHost::Impl::completeSyncResize() {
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

void WaylandSubsurfaceMpvHost::Impl::attachSubsurfaceForXdgToplevel(XdgSurfaceState *xdg) {
    if (!xdg) return;
    activeXdgSurface = xdg;
    activeXdgClient = xdg->client;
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

void WaylandSubsurfaceMpvHost::Impl::onClientCreated(wl_listener *listener, void *data) {
    Impl *impl = wl_container_of(listener, impl, clientCreatedListener);
    auto *client = static_cast<wl_client *>(data);
    if (!impl || !client || impl->tearingDown) return;

    wl_resource *displayRes = wl_client_get_object(client, 1);
    if (displayRes) {
        static const struct wl_display_interface kDispImpl = {
            &Impl::clientDisplaySync,
            &Impl::clientDisplayGetRegistry,
        };
        wl_resource_set_implementation(displayRes, &kDispImpl, impl, nullptr);
    }

    if (impl->trackedClients.find(client) != impl->trackedClients.end()) return;

    auto tracked = std::make_unique<TrackedClient>();
    tracked->impl = impl;
    tracked->client = client;
    tracked->destroyListener.notify = &Impl::onClientDestroyed;
    wl_client_add_destroy_listener(client, &tracked->destroyListener);
    impl->trackedClients.emplace(client, std::move(tracked));
}

void WaylandSubsurfaceMpvHost::Impl::onClientDestroyed(wl_listener *listener, void *data) {
    TrackedClient *tracked = wl_container_of(listener, tracked, destroyListener);
    if (!tracked || !tracked->impl) return;
    Impl *impl = tracked->impl;
    wl_client *disconnectingClient = tracked->client ? tracked->client : static_cast<wl_client *>(data);

    const bool ownedActiveSurface =
        (impl->activeXdgSurface && impl->activeXdgSurface->client == disconnectingClient)
        || (impl->activeXdgClient && impl->activeXdgClient == disconnectingClient);

    wl_list_remove(&tracked->destroyListener.link);
    if (impl->activeXdgClient == disconnectingClient) {
        impl->activeXdgClient = nullptr;
    }
    impl->trackedClients.erase(disconnectingClient);
    // `tracked` is destroyed above; do not dereference it below.

    const bool wasLastClient = impl->trackedClients.empty();
    if (!impl->tearingDown && (ownedActiveSurface || wasLastClient)) {
        impl->detachActiveSubsurface();
        impl->setReadyState(false);
        QPointer<WaylandSubsurfaceMpvHost> ownerGuard(impl->owner);
        if (ownerGuard) {
            emit ownerGuard->clientDisconnected();
        }
        if (ownerGuard) {
            emit ownerGuard->surfaceLost(QStringLiteral("Wayland proxy client disconnected (EOF)"));
        }
    }
}

void WaylandSubsurfaceMpvHost::Impl::setupHostGlobalForwarding() {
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

void WaylandSubsurfaceMpvHost::Impl::disconnectWindowHooks() {
    QObject::disconnect(winVisibleConn);
    QObject::disconnect(winDestroyedConn);
    observedWindow = nullptr;
}

void WaylandSubsurfaceMpvHost::Impl::attachWindowHooks(QQuickWindow *win) {
    disconnectWindowHooks();
    observedWindow = win;
    if (!win || !owner) return;

    // Viewport geometry is owned exclusively by the viewport controller (VideoViewportItem ->
    // MpvPlayerController -> DirectHdrLauncher -> setViewportGeometry). Only observe parent
    // window visibility and destruction here so hidden or closed windows trigger clean teardown.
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
        m_impl->flushServerClientsIfDirty();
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
    m_impl->serverDisplay = wl_display_create();
    if (!m_impl->serverDisplay) {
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
            m_impl->flushServerClients();
            m_impl->flushHostDisplay();
        }
    });

    if (m_impl->adapter && m_impl->adapter->attachedWindow()) {
        m_impl->attachWindowHooks(m_impl->adapter->attachedWindow());
    }

    m_impl->serverRunning = true;
    m_impl->fallbackSocketTaken = false;
    m_impl->updateStatsSnapshot();
    emit statsChanged();
    return true;
#else
    return false;
#endif
}

int WaylandSubsurfaceMpvHost::takeClientSocketFd() {
#if defined(Q_OS_UNIX) && defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
    if (!m_impl || !m_impl->serverRunning || !m_impl->serverDisplay || m_impl->tearingDown
        || m_impl->fallbackSocketTaken) {
        return -1;
    }
    int fds[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) {
        qWarning() << "[WaylandSubsurfaceMpvHost] socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC) failed:" << errno;
        return -1;
    }
    // wl_client_create takes ownership of fds[0] on success and triggers clientCreatedListener.
    wl_client *fallbackClient = wl_client_create(m_impl->serverDisplay, fds[0]);
    if (!fallbackClient) {
        ::close(fds[0]);
        ::close(fds[1]);
        return -1;
    }
    m_impl->fallbackSocketTaken = true;
    return fds[1];
#else
    return -1;
#endif
}

QString WaylandSubsurfaceMpvHost::waylandSocketName() const {
    return m_impl ? m_impl->listeningSocketName : QString();
}

void WaylandSubsurfaceMpvHost::teardown() {
    if (!m_impl || m_impl->tearingDown) return;
    m_impl->tearingDown = true;

    if (m_impl->resizeDebounceTimer) m_impl->resizeDebounceTimer->stop();
    if (m_impl->syncFallbackTimer) m_impl->syncFallbackTimer->stop();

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

    if (m_impl->clientCreatedListenerRegistered) {
        wl_list_remove(&m_impl->clientCreatedListener.link);
        m_impl->clientCreatedListenerRegistered = false;
    }
    for (auto &entry : m_impl->trackedClients) {
        if (entry.second) {
            wl_list_remove(&entry.second->destroyListener.link);
        }
    }
    m_impl->trackedClients.clear();
    m_impl->activeXdgClient = nullptr;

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
    m_impl->serverClientsDirty = false;
    m_impl->serverClientFlushCount = 0;
    m_impl->fallbackSocketTaken = false;
    m_impl->listeningSocketName.clear();
    m_impl->tearingDown = false;

    if (m_impl->ready) {
        m_impl->ready = false;
        emit readyChanged(false);
    }
}

void WaylandSubsurfaceMpvHost::setViewportGeometry(const QRectF &logicalRect, double devicePixelRatio) {
    if (!m_impl) return;
    const QRectF clampedRect(
        logicalRect.x(),
        logicalRect.y(),
        std::max(1.0, logicalRect.width()),
        std::max(1.0, logicalRect.height()));
    const double effectiveDpr =
        (std::isfinite(devicePixelRatio) && devicePixelRatio > 0.0)
            ? devicePixelRatio
            : m_impl->devicePixelRatio;
    if (clampedRect == m_impl->logicalRect && effectiveDpr == m_impl->devicePixelRatio) {
        return;
    }

    m_impl->logicalRect = clampedRect;
    m_impl->devicePixelRatio = effectiveDpr;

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

uint64_t WaylandSubsurfaceMpvHost::serverClientFlushCount() const {
    return m_impl ? m_impl->serverClientFlushCount : 0;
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
