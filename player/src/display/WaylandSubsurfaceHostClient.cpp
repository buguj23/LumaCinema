#include "display/WaylandSubsurfaceHostClient.hpp"

#ifdef LUMA_HAS_WAYLAND_NATIVE
#include <wayland-client.h>
#ifdef LUMA_HAS_WL_VIEWPORTER
#include "wayland-viewporter-client-protocol.h"
#endif
#endif

namespace luma::wl_host {

#ifdef LUMA_HAS_WAYLAND_NATIVE

namespace {

void onHostGlobal(void *data, wl_registry *, uint32_t name, const char *interface, uint32_t version) {
    auto *hr = static_cast<HostRegistry *>(data);
    if (hr && hr->callbacks.onGlobal && interface) {
        hr->callbacks.onGlobal(name, interface, version);
    }
}

void onHostGlobalRemove(void *data, wl_registry *, uint32_t name) {
    auto *hr = static_cast<HostRegistry *>(data);
    if (hr && hr->callbacks.onGlobalRemove) {
        hr->callbacks.onGlobalRemove(name);
    }
}

void onHostInitialSyncDone(void *data, wl_callback *cb, uint32_t) {
    auto *hr = static_cast<HostRegistry *>(data);
    wl_callback_destroy(cb);
    if (!hr) return;
    if (hr->initialSyncCallback == cb) {
        hr->initialSyncCallback = nullptr;
    }
    hr->initialSyncDone = true;
    auto doneCb = hr->callbacks.onInitialGlobalsDone;
    if (doneCb) {
        doneCb();
    }
}

void onHostSyncBarrierDone(void *data, wl_callback *cb, uint32_t) {
    auto *barrier = static_cast<HostSyncBarrier *>(data);
    wl_callback_destroy(cb);
    if (!barrier) return;
    if (barrier->callback == cb) {
        barrier->callback = nullptr;
    }
    auto doneCb = std::move(barrier->onDone);
    if (doneCb) {
        doneCb();
    }
}

} // namespace

HostRegistry *createHostRegistry(wl_display *display, wl_event_queue *queue, RegistryCallbacks callbacks) {
    if (!display) return nullptr;

    bool ownsQueue = false;
    wl_event_queue *targetQueue = queue;
    if (!targetQueue) {
        targetQueue = wl_display_create_queue(display);
        if (!targetQueue) return nullptr;
        ownsQueue = true;
    }

    auto *wrapped = static_cast<wl_display *>(wl_proxy_create_wrapper(display));
    if (!wrapped) {
        if (ownsQueue) {
            wl_event_queue_destroy(targetQueue);
        }
        return nullptr;
    }
    wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapped), targetQueue);

    wl_registry *reg = wl_display_get_registry(wrapped);
    if (!reg) {
        wl_proxy_wrapper_destroy(wrapped);
        if (ownsQueue) {
            wl_event_queue_destroy(targetQueue);
        }
        return nullptr;
    }

    auto *hr = new HostRegistry();
    hr->display = display;
    hr->wrappedDisplay = wrapped;
    hr->queue = targetQueue;
    hr->ownsQueue = ownsQueue;
    hr->registry = reg;
    hr->callbacks = std::move(callbacks);

    static const wl_registry_listener kListener = {
        &onHostGlobal,
        &onHostGlobalRemove,
    };
    wl_registry_add_listener(reg, &kListener, hr);

    wl_callback *syncCb = wl_display_sync(wrapped);
    if (syncCb) {
        hr->initialSyncCallback = syncCb;
        static const wl_callback_listener kSyncListener = {
            &onHostInitialSyncDone,
        };
        wl_callback_add_listener(syncCb, &kSyncListener, hr);
    } else {
        hr->initialSyncDone = true;
    }

    wl_display_flush(display);
    return hr;
}

void destroyHostRegistry(HostRegistry *hr) {
    if (!hr) return;
    if (hr->initialSyncCallback) {
        wl_callback_destroy(hr->initialSyncCallback);
        hr->initialSyncCallback = nullptr;
    }
    if (hr->registry) {
        wl_registry_destroy(hr->registry);
        hr->registry = nullptr;
    }
    if (hr->wrappedDisplay) {
        wl_proxy_wrapper_destroy(hr->wrappedDisplay);
        hr->wrappedDisplay = nullptr;
    }
    if (hr->ownsQueue && hr->queue) {
        wl_event_queue_destroy(hr->queue);
        hr->queue = nullptr;
    }
    hr->display = nullptr;
    delete hr;
}

HostSyncBarrier *createHostSyncBarrier(HostRegistry *hr, std::function<void()> onDone) {
    if (!hr || !hr->wrappedDisplay || !hr->display) return nullptr;
    wl_callback *cb = wl_display_sync(hr->wrappedDisplay);
    if (!cb) return nullptr;

    auto *barrier = new HostSyncBarrier();
    barrier->callback = cb;
    barrier->onDone = std::move(onDone);

    static const wl_callback_listener kBarrierListener = {
        &onHostSyncBarrierDone,
    };
    wl_callback_add_listener(cb, &kBarrierListener, barrier);
    wl_display_flush(hr->display);
    return barrier;
}

void destroyHostSyncBarrier(HostSyncBarrier *barrier) {
    if (!barrier) return;
    barrier->onDone = nullptr;
    if (barrier->callback) {
        wl_callback_destroy(barrier->callback);
        barrier->callback = nullptr;
    }
    delete barrier;
}

wl_proxy *bindHostGlobal(HostRegistry *hr, uint32_t name, const wl_interface *interface, uint32_t version) {
    if (!hr || !hr->registry || !interface) return nullptr;
    return static_cast<wl_proxy *>(wl_registry_bind(hr->registry, name, interface, version));
}

wl_subsurface *createHostSubsurface(wl_subcompositor *subcompositor,
                                    wl_surface *surface,
                                    wl_surface *parent) {
    if (!subcompositor || !surface || !parent) return nullptr;
    return wl_subcompositor_get_subsurface(subcompositor, surface, parent);
}

void placeSubsurfaceBelow(wl_subsurface *subsurface, wl_surface *sibling) {
    if (subsurface && sibling) {
        wl_subsurface_place_below(subsurface, sibling);
    }
}

void setSubsurfacePosition(wl_subsurface *subsurface, int32_t x, int32_t y) {
    if (subsurface) {
        wl_subsurface_set_position(subsurface, x, y);
    }
}

void setSubsurfaceSync(wl_subsurface *subsurface) {
    if (subsurface) {
        wl_subsurface_set_sync(subsurface);
    }
}

void setSubsurfaceDesync(wl_subsurface *subsurface) {
    if (subsurface) {
        wl_subsurface_set_desync(subsurface);
    }
}

void destroyHostSubsurface(wl_subsurface *subsurface) {
    if (subsurface) {
        wl_subsurface_destroy(subsurface);
    }
}

void setEmptyInputRegion(wl_compositor *compositor, wl_surface *surface) {
    if (!compositor || !surface) return;
    wl_region *empty = wl_compositor_create_region(compositor);
    if (!empty) return;
    wl_surface_set_input_region(surface, empty);
    wl_region_destroy(empty);
}

void commitHostSurface(wl_surface *surface) {
    if (surface) {
        wl_surface_commit(surface);
    }
}

wp_viewport *createHostViewport(wp_viewporter *viewporter, wl_surface *surface) {
#ifdef LUMA_HAS_WL_VIEWPORTER
    if (!viewporter || !surface) return nullptr;
    return wp_viewporter_get_viewport(viewporter, surface);
#else
    (void)viewporter;
    (void)surface;
    return nullptr;
#endif
}

void setHostViewportDestination(wp_viewport *viewport, int32_t width, int32_t height) {
#ifdef LUMA_HAS_WL_VIEWPORTER
    if (viewport && width > 0 && height > 0) {
        wp_viewport_set_destination(viewport, width, height);
    }
#else
    (void)viewport;
    (void)width;
    (void)height;
#endif
}

void destroyHostViewport(wp_viewport *viewport) {
#ifdef LUMA_HAS_WL_VIEWPORTER
    if (viewport) {
        wp_viewport_destroy(viewport);
    }
#else
    (void)viewport;
#endif
}

#else

HostRegistry *createHostRegistry(wl_display *, wl_event_queue *, RegistryCallbacks) { return nullptr; }
void destroyHostRegistry(HostRegistry *) {}
HostSyncBarrier *createHostSyncBarrier(HostRegistry *, std::function<void()>) { return nullptr; }
void destroyHostSyncBarrier(HostSyncBarrier *) {}
wl_proxy *bindHostGlobal(HostRegistry *, uint32_t, const wl_interface *, uint32_t) { return nullptr; }
wl_subsurface *createHostSubsurface(wl_subcompositor *, wl_surface *, wl_surface *) { return nullptr; }
void placeSubsurfaceBelow(wl_subsurface *, wl_surface *) {}
void setSubsurfacePosition(wl_subsurface *, int32_t, int32_t) {}
void setSubsurfaceSync(wl_subsurface *) {}
void setSubsurfaceDesync(wl_subsurface *) {}
void destroyHostSubsurface(wl_subsurface *) {}
void setEmptyInputRegion(wl_compositor *, wl_surface *) {}
void commitHostSurface(wl_surface *) {}
wp_viewport *createHostViewport(wp_viewporter *, wl_surface *) { return nullptr; }
void setHostViewportDestination(wp_viewport *, int32_t, int32_t) {}
void destroyHostViewport(wp_viewport *) {}

#endif

} // namespace luma::wl_host
