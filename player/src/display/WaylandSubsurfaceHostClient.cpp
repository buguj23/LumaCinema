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

} // namespace

HostRegistry *createHostRegistry(wl_display *display, RegistryCallbacks callbacks) {
    if (!display) return nullptr;
    wl_registry *reg = wl_display_get_registry(display);
    if (!reg) return nullptr;

    auto *hr = new HostRegistry();
    hr->registry = reg;
    hr->callbacks = std::move(callbacks);

    static const wl_registry_listener kListener = {
        &onHostGlobal,
        &onHostGlobalRemove,
    };
    wl_registry_add_listener(reg, &kListener, hr);
    wl_display_roundtrip(display);
    return hr;
}

void destroyHostRegistry(HostRegistry *hr) {
    if (!hr) return;
    if (hr->registry) {
        wl_registry_destroy(hr->registry);
        hr->registry = nullptr;
    }
    delete hr;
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

HostRegistry *createHostRegistry(wl_display *, RegistryCallbacks) { return nullptr; }
void destroyHostRegistry(HostRegistry *) {}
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
