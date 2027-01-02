#pragma once

#include "display/WaylandDisplayAdapter.hpp"
#include "display/WaylandSubsurfaceHostClient.hpp"
#include "display/WaylandSubsurfaceMpvHost.hpp"

#include <QMetaObject>
#include <QPointer>
#include <QQuickWindow>
#include <QRectF>
#include <QSize>
#include <QSocketNotifier>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
#include <wayland-client-core.h>
#include <wayland-server.h>
#endif

namespace luma {

struct WaylandSubsurfaceMpvHost::Impl {
    WaylandSubsurfaceMpvHost *owner = nullptr;
    QPointer<WaylandDisplayAdapter> adapter;
    QPointer<QQuickWindow> observedWindow;
    QMetaObject::Connection winVisibleConn;
    QMetaObject::Connection winDestroyedConn;

    QTimer *resizeDebounceTimer = nullptr;
    QTimer *syncFallbackTimer = nullptr;
    int resizeDebounceMs = 16;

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
    bool serverClientsDirty = false;
    uint64_t serverClientFlushCount = 0;
    bool fallbackSocketTaken = false;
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
        wl_client *client = nullptr;
        wl_resource *xdgSurfaceRes = nullptr;
        wl_resource *toplevelRes = nullptr;
        wl_resource *clientSurfaceRes = nullptr;
        wl_surface *hostSurface = nullptr;
    };

    struct TrackedClient {
        Impl *impl = nullptr;
        wl_client *client = nullptr;
        wl_listener destroyListener{};
    };

    wl_display *serverDisplay = nullptr;
    wl_listener clientCreatedListener{};
    bool clientCreatedListenerRegistered = false;
    std::unordered_map<wl_client *, std::unique_ptr<TrackedClient>> trackedClients;
    wl_client *activeXdgClient = nullptr;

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

    wl_display *hostDisplay() const;
    void flushHostDisplay() const;
    void markServerClientsDirty();
    void flushServerClients();
    void flushServerClientsIfDirty();
    void pumpHostQueue();

    uint32_t registerServerGlobal(const wl_interface *iface, uint32_t version,
                                  void *bindData, wl_global_bind_func_t bindFn);
    void unregisterServerGlobal(uint32_t sname);
    void resolveDeferredClientSyncs();
    void updateHostQueuePumpTimer();
    void completeHostSyncBarrier(uint64_t seq);
    void enqueueHostSyncBarrier();
    void cancelPendingSyncsForTeardown();

    static void onDeferredClientSyncDestroyed(wl_listener *listener, void *);
    static void onClientRegistryDestroy(wl_resource *res);
    static void clientRegistryBind(wl_client *wlClient, wl_resource *regRes, uint32_t name,
                                   const char *interfaceName, uint32_t version, uint32_t id);
    static void clientDisplaySync(wl_client *wlClient, wl_resource *displayRes, uint32_t callbackId);
    static void clientDisplayGetRegistry(wl_client *wlClient, wl_resource *displayRes, uint32_t registryId);

    QSize computePhysicalPixelSize() const;
    QSize computeLogicalSize() const;
    void updateStatsSnapshot();
    void setReadyState(bool r);

    void detachActiveSubsurface();
    void applyViewportDestination();
    void sendToplevelConfigureNow();
    void enterSyncResize();
    void completeSyncResize();
    void attachSubsurfaceForXdgToplevel(XdgSurfaceState *xdg);

    // Unified proxy cleanup shared by onClientRequest (destructor requests) and onProxyResourceDestroy.
    void cleanupHostProxyState(ProxyObject *obj);

    // Generic ProxyObject dispatchers
    static void onProxyResourceDestroy(wl_resource *res);
    static int onHostEvent(const void *, void *target, uint32_t opcode,
                           const wl_message *msg, wl_argument *args);
    static int onClientRequest(const void *, void *target, uint32_t opcode,
                               const wl_message *msg, wl_argument *args);
    ProxyObject *registerProxyPair(wl_resource *clientRes, wl_proxy *hostProxy, const wl_interface *iface);
    static void onForwardedGlobalBind(wl_client *wlClient, void *data, uint32_t version, uint32_t id);

    // Local fallback wl_compositor (standalone/offscreen test mode without host wl_display)
    static void onLocalSurfaceDestroy(wl_resource *res);
    static void localSurfaceDestroyReq(wl_client *, wl_resource *res);
    static void localSurfaceAttach(wl_client *, wl_resource *, wl_resource *, int32_t, int32_t);
    static void localSurfaceDamage(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t);
    static void localSurfaceFrame(wl_client *c, wl_resource *, uint32_t cbId);
    static void localSurfaceSetOpaqueRegion(wl_client *, wl_resource *, wl_resource *);
    static void localSurfaceSetInputRegion(wl_client *, wl_resource *, wl_resource *);
    static void localSurfaceCommit(wl_client *, wl_resource *res);
    static void localSurfaceSetBufferTransform(wl_client *, wl_resource *, int32_t);
    static void localSurfaceSetBufferScale(wl_client *, wl_resource *, int32_t);
    static void localSurfaceDamageBuffer(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t);
    static void localSurfaceOffset(wl_client *, wl_resource *, int32_t, int32_t);
    static void localRegionDestroy(wl_client *, wl_resource *res);
    static void localRegionAdd(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t);
    static void localRegionSubtract(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t);
    static void localCompositorCreateSurface(wl_client *c, wl_resource *res, uint32_t id);
    static void localCompositorCreateRegion(wl_client *c, wl_resource *, uint32_t id);
    static void onLocalCompositorBind(wl_client *c, void *data, uint32_t version, uint32_t id);

    // Local xdg_wm_base / xdg_surface / xdg_toplevel interception
#ifdef LUMA_HAS_WL_XDG_SHELL
    static void onXdgToplevelDestroy(wl_resource *res);
    static void onXdgSurfaceDestroy(wl_resource *res);
    static void xdgToplevelDestroyReq(wl_client *, wl_resource *res);
    static void xdgToplevelSetParent(wl_client *, wl_resource *, wl_resource *);
    static void xdgToplevelSetTitle(wl_client *, wl_resource *, const char *);
    static void xdgToplevelSetAppId(wl_client *, wl_resource *, const char *);
    static void xdgToplevelShowWindowMenu(wl_client *, wl_resource *, wl_resource *, uint32_t, int32_t, int32_t);
    static void xdgToplevelMove(wl_client *, wl_resource *, wl_resource *, uint32_t);
    static void xdgToplevelResize(wl_client *, wl_resource *, wl_resource *, uint32_t, uint32_t);
    static void xdgToplevelSetMaxSize(wl_client *, wl_resource *, int32_t, int32_t);
    static void xdgToplevelSetMinSize(wl_client *, wl_resource *, int32_t, int32_t);
    static void xdgToplevelSetMaximized(wl_client *, wl_resource *res);
    static void xdgToplevelUnsetMaximized(wl_client *, wl_resource *res);
    static void xdgToplevelSetFullscreen(wl_client *, wl_resource *res, wl_resource *);
    static void xdgToplevelUnsetFullscreen(wl_client *, wl_resource *res);
    static void xdgToplevelSetMinimized(wl_client *, wl_resource *);
    static void xdgSurfaceDestroyReq(wl_client *, wl_resource *res);
    static void xdgSurfaceGetToplevel(wl_client *c, wl_resource *res, uint32_t id);
    static void xdgSurfaceGetPopup(wl_client *c, wl_resource *res, uint32_t id, wl_resource *, wl_resource *);
    static void xdgSurfaceSetWindowGeometry(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t);
    static void xdgSurfaceAckConfigure(wl_client *, wl_resource *res, uint32_t serial);
    static void xdgWmBaseDestroyReq(wl_client *, wl_resource *res);
    static void xdgWmBaseCreatePositioner(wl_client *c, wl_resource *res, uint32_t id);
    static void xdgWmBaseGetXdgSurface(wl_client *c, wl_resource *res, uint32_t id, wl_resource *surfaceRes);
    static void xdgWmBasePong(wl_client *, wl_resource *, uint32_t);
    static void onXdgWmBaseBind(wl_client *c, void *data, uint32_t version, uint32_t id);
#endif

    // Display-wide client lifecycle tracking
    static void onClientCreated(wl_listener *listener, void *data);
    static void onClientDestroyed(wl_listener *listener, void *data);
    void setupHostGlobalForwarding();
#endif // LUMA_HAS_WAYLAND_NATIVE && LUMA_HAS_WAYLAND_SERVER

    void disconnectWindowHooks();
    void attachWindowHooks(QQuickWindow *win);
};

} // namespace luma
