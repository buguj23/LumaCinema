#include "display/WaylandSubsurfaceMpvHostPrivate.hpp"

#include <QDebug>

#include <algorithm>
#include <cstring>

#ifdef Q_OS_UNIX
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

#if defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)

namespace {

constexpr int kMaxWaylandArgs = 20;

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

} // namespace

// --- Unified host proxy state cleanup ---

void WaylandSubsurfaceMpvHost::Impl::cleanupHostProxyState(ProxyObject *obj) {
    if (!obj || !obj->hostProxy) return;

    const char *ifaceName = (obj->interface && obj->interface->name) ? obj->interface->name : "";
    if (reinterpret_cast<wl_surface *>(obj->hostProxy) == activeMpvHostSurface) {
        detachActiveSubsurface();
    }
    if (std::strcmp(ifaceName, "wl_surface") == 0) {
        auto *surf = reinterpret_cast<wl_surface *>(obj->hostProxy);
        clientOwnedViewports.erase(surf);
        for (XdgSurfaceState *xdg : xdgSurfaces) {
            if (xdg && xdg->hostSurface == surf) {
                xdg->hostSurface = nullptr;
            }
        }
    }
    if (std::strcmp(ifaceName, "wp_viewport") == 0) {
        auto *vp = reinterpret_cast<wp_viewport *>(obj->hostProxy);
        for (auto it = clientOwnedViewports.begin(); it != clientOwnedViewports.end();) {
            if (it->second == vp) {
                it = clientOwnedViewports.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (reinterpret_cast<wp_viewport *>(obj->hostProxy) == hostViewport && !hostViewportOwned) {
        hostViewport = nullptr;
    }
    hostToProxy.erase(obj->hostProxy);
}

// --- Generic ProxyObject dispatchers ---

void WaylandSubsurfaceMpvHost::Impl::onProxyResourceDestroy(wl_resource *res) {
    auto *obj = static_cast<ProxyObject *>(wl_resource_get_user_data(res));
    if (!obj) return;
    Impl *impl = obj->impl;
    if (impl) {
        impl->resourceToProxy.erase(res);
    }
    obj->clientRes = nullptr;

    if (obj->hostProxy) {
        if (impl) {
            impl->cleanupHostProxyState(obj);
        }
        if (obj->hostOwned) {
            wl_proxy_destroy(obj->hostProxy);
        }
        obj->hostProxy = nullptr;
        obj->hostOwned = false;
        if (impl) {
            impl->flushHostDisplay();
            impl->updateHostQueuePumpTimer();
        }
    }
    delete obj;
}

int WaylandSubsurfaceMpvHost::Impl::onHostEvent(const void *, void *target, uint32_t opcode,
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
    impl->markServerClientsDirty();
    if (!impl->hostQueue) {
        impl->flushServerClientsIfDirty();
    }

    if (isSelfDestroyingEvent(obj->interface, msg->name)) {
        wl_resource *res = obj->clientRes;
        if (res) {
            wl_resource_destroy(res);
        }
    }
    return 0;
}

int WaylandSubsurfaceMpvHost::Impl::onClientRequest(const void *, void *target, uint32_t opcode,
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
        // hostProxy was already freed by WL_MARSHAL_FLAG_DESTROY; clean up all host proxy
        // state before clearing hostProxy so onProxyResourceDestroy skips wl_proxy_destroy.
        impl->cleanupHostProxyState(obj);
        obj->hostProxy = nullptr;
        obj->hostOwned = false;
        wl_resource_destroy(clientRes);
        impl->updateHostQueuePumpTimer();
    }

    impl->flushHostDisplay();

    // Schedule a non-blocking host wl_display_sync barrier so any subsequent client
    // wl_display.sync waits until host reply bursts have been forwarded (critical for
    // NVIDIA Vulkan WSI zwp_linux_dmabuf_v1.get_surface_feedback and wp_color_manager_v1 queries).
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

WaylandSubsurfaceMpvHost::Impl::ProxyObject *
WaylandSubsurfaceMpvHost::Impl::registerProxyPair(wl_resource *clientRes,
                                                  wl_proxy *hostProxy,
                                                  const wl_interface *iface) {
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

void WaylandSubsurfaceMpvHost::Impl::onForwardedGlobalBind(wl_client *wlClient, void *data,
                                                           uint32_t version, uint32_t id) {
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

void WaylandSubsurfaceMpvHost::Impl::onLocalSurfaceDestroy(wl_resource *res) {
    auto *ls = static_cast<LocalSurface *>(wl_resource_get_user_data(res));
    if (!ls) return;
    if (ls->impl) {
        ls->impl->localSurfaces.erase(res);
    }
    delete ls;
}

void WaylandSubsurfaceMpvHost::Impl::localSurfaceDestroyReq(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
void WaylandSubsurfaceMpvHost::Impl::localSurfaceAttach(wl_client *, wl_resource *, wl_resource *, int32_t, int32_t) {}
void WaylandSubsurfaceMpvHost::Impl::localSurfaceDamage(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
void WaylandSubsurfaceMpvHost::Impl::localSurfaceFrame(wl_client *c, wl_resource *, uint32_t cbId) {
    wl_resource *cb = wl_resource_create(c, &wl_callback_interface, 1, cbId);
    if (cb) {
        wl_callback_send_done(cb, 0);
        wl_resource_destroy(cb);
    }
}
void WaylandSubsurfaceMpvHost::Impl::localSurfaceSetOpaqueRegion(wl_client *, wl_resource *, wl_resource *) {}
void WaylandSubsurfaceMpvHost::Impl::localSurfaceSetInputRegion(wl_client *, wl_resource *, wl_resource *) {}
void WaylandSubsurfaceMpvHost::Impl::localSurfaceCommit(wl_client *, wl_resource *res) {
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
void WaylandSubsurfaceMpvHost::Impl::localSurfaceSetBufferTransform(wl_client *, wl_resource *, int32_t) {}
void WaylandSubsurfaceMpvHost::Impl::localSurfaceSetBufferScale(wl_client *, wl_resource *, int32_t) {}
void WaylandSubsurfaceMpvHost::Impl::localSurfaceDamageBuffer(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
void WaylandSubsurfaceMpvHost::Impl::localSurfaceOffset(wl_client *, wl_resource *, int32_t, int32_t) {}

void WaylandSubsurfaceMpvHost::Impl::localRegionDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
void WaylandSubsurfaceMpvHost::Impl::localRegionAdd(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
void WaylandSubsurfaceMpvHost::Impl::localRegionSubtract(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}

void WaylandSubsurfaceMpvHost::Impl::localCompositorCreateSurface(wl_client *c, wl_resource *res, uint32_t id) {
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

void WaylandSubsurfaceMpvHost::Impl::localCompositorCreateRegion(wl_client *c, wl_resource *, uint32_t id) {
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

void WaylandSubsurfaceMpvHost::Impl::onLocalCompositorBind(wl_client *c, void *data, uint32_t version, uint32_t id) {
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
void WaylandSubsurfaceMpvHost::Impl::onXdgToplevelDestroy(wl_resource *res) {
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

void WaylandSubsurfaceMpvHost::Impl::onXdgSurfaceDestroy(wl_resource *res) {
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

void WaylandSubsurfaceMpvHost::Impl::xdgToplevelDestroyReq(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
void WaylandSubsurfaceMpvHost::Impl::xdgToplevelSetParent(wl_client *, wl_resource *, wl_resource *) {}
void WaylandSubsurfaceMpvHost::Impl::xdgToplevelSetTitle(wl_client *, wl_resource *, const char *) {}
void WaylandSubsurfaceMpvHost::Impl::xdgToplevelSetAppId(wl_client *, wl_resource *, const char *) {}
void WaylandSubsurfaceMpvHost::Impl::xdgToplevelShowWindowMenu(wl_client *, wl_resource *, wl_resource *, uint32_t, int32_t, int32_t) {}
void WaylandSubsurfaceMpvHost::Impl::xdgToplevelMove(wl_client *, wl_resource *, wl_resource *, uint32_t) {}
void WaylandSubsurfaceMpvHost::Impl::xdgToplevelResize(wl_client *, wl_resource *, wl_resource *, uint32_t, uint32_t) {}
void WaylandSubsurfaceMpvHost::Impl::xdgToplevelSetMaxSize(wl_client *, wl_resource *, int32_t, int32_t) {}
void WaylandSubsurfaceMpvHost::Impl::xdgToplevelSetMinSize(wl_client *, wl_resource *, int32_t, int32_t) {}
void WaylandSubsurfaceMpvHost::Impl::xdgToplevelSetMaximized(wl_client *, wl_resource *res) {
    auto *xdg = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    if (xdg && xdg->impl && xdg->impl->activeXdgSurface == xdg) {
        xdg->impl->sendToplevelConfigureNow();
    }
}
void WaylandSubsurfaceMpvHost::Impl::xdgToplevelUnsetMaximized(wl_client *, wl_resource *res) {
    auto *xdg = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    if (xdg && xdg->impl && xdg->impl->activeXdgSurface == xdg) {
        xdg->impl->sendToplevelConfigureNow();
    }
}
void WaylandSubsurfaceMpvHost::Impl::xdgToplevelSetFullscreen(wl_client *, wl_resource *res, wl_resource *) {
    auto *xdg = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    if (xdg && xdg->impl && xdg->impl->activeXdgSurface == xdg) {
        xdg->impl->sendToplevelConfigureNow();
    }
}
void WaylandSubsurfaceMpvHost::Impl::xdgToplevelUnsetFullscreen(wl_client *, wl_resource *res) {
    auto *xdg = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    if (xdg && xdg->impl && xdg->impl->activeXdgSurface == xdg) {
        xdg->impl->sendToplevelConfigureNow();
    }
}
void WaylandSubsurfaceMpvHost::Impl::xdgToplevelSetMinimized(wl_client *, wl_resource *) {}

void WaylandSubsurfaceMpvHost::Impl::xdgSurfaceDestroyReq(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

void WaylandSubsurfaceMpvHost::Impl::xdgSurfaceGetToplevel(wl_client *c, wl_resource *res, uint32_t id) {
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

void WaylandSubsurfaceMpvHost::Impl::xdgSurfaceGetPopup(wl_client *c, wl_resource *res, uint32_t id,
                                                        wl_resource *, wl_resource *) {
    wl_resource *popup = wl_resource_create(c, &xdg_popup_interface, wl_resource_get_version(res), id);
    if (popup) {
        wl_resource_destroy(popup);
    }
}

void WaylandSubsurfaceMpvHost::Impl::xdgSurfaceSetWindowGeometry(wl_client *, wl_resource *,
                                                                 int32_t, int32_t, int32_t, int32_t) {}

void WaylandSubsurfaceMpvHost::Impl::xdgSurfaceAckConfigure(wl_client *, wl_resource *res, uint32_t serial) {
    auto *xdg = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    if (xdg && xdg->impl) {
        xdg->impl->lastAckedConfigureSerial = serial;
    }
}

void WaylandSubsurfaceMpvHost::Impl::xdgWmBaseDestroyReq(wl_client *, wl_resource *res) { wl_resource_destroy(res); }

void WaylandSubsurfaceMpvHost::Impl::xdgWmBaseCreatePositioner(wl_client *c, wl_resource *res, uint32_t id) {
    wl_resource *pos = wl_resource_create(c, &xdg_positioner_interface, wl_resource_get_version(res), id);
    if (pos) {
        wl_resource_destroy(pos);
    }
}

void WaylandSubsurfaceMpvHost::Impl::xdgWmBaseGetXdgSurface(wl_client *c, wl_resource *res,
                                                            uint32_t id, wl_resource *surfaceRes) {
    auto *impl = static_cast<Impl *>(wl_resource_get_user_data(res));
    if (!impl) return;
    wl_resource *xdgRes = wl_resource_create(c, &xdg_surface_interface, wl_resource_get_version(res), id);
    if (!xdgRes) {
        wl_client_post_no_memory(c);
        return;
    }
    auto *xdg = new XdgSurfaceState();
    xdg->impl = impl;
    xdg->client = c;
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

void WaylandSubsurfaceMpvHost::Impl::xdgWmBasePong(wl_client *, wl_resource *, uint32_t) {}

void WaylandSubsurfaceMpvHost::Impl::onXdgWmBaseBind(wl_client *c, void *data, uint32_t version, uint32_t id) {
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

#endif // LUMA_HAS_WAYLAND_NATIVE && LUMA_HAS_WAYLAND_SERVER

} // namespace luma
