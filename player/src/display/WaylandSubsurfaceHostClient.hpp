#pragma once

#include <cstdint>
#include <functional>

struct wl_callback;
struct wl_compositor;
struct wl_display;
struct wl_event_queue;
struct wl_interface;
struct wl_proxy;
struct wl_registry;
struct wl_subcompositor;
struct wl_subsurface;
struct wl_surface;
struct wp_viewport;
struct wp_viewporter;

namespace luma::wl_host {

struct RegistryCallbacks {
    std::function<void(uint32_t name, const char *interface, uint32_t version)> onGlobal;
    std::function<void(uint32_t name)> onGlobalRemove;
    std::function<void()> onInitialGlobalsDone;
};

struct HostRegistry {
    wl_display *display = nullptr;
    wl_display *wrappedDisplay = nullptr;
    wl_event_queue *queue = nullptr;
    bool ownsQueue = false;
    wl_registry *registry = nullptr;
    wl_callback *initialSyncCallback = nullptr;
    bool initialSyncDone = false;
    RegistryCallbacks callbacks;
};

// Creates a wl_registry on an isolated wl_event_queue (using queue if non-null, otherwise
// creating a dedicated queue) and issues an asynchronous wl_display_sync barrier that invokes
// callbacks.onInitialGlobalsDone once initial globals have been enumerated.
HostRegistry *createHostRegistry(wl_display *display, wl_event_queue *queue, RegistryCallbacks callbacks);
void destroyHostRegistry(HostRegistry *hr);

struct HostSyncBarrier {
    wl_callback *callback = nullptr;
    std::function<void()> onDone;
};

// Issues an asynchronous wl_display_sync on hr's isolated wl_event_queue and invokes onDone when
// all preceding host compositor replies have been delivered on that queue.
HostSyncBarrier *createHostSyncBarrier(HostRegistry *hr, std::function<void()> onDone);
void destroyHostSyncBarrier(HostSyncBarrier *barrier);

// Binds a global on the host registry.
wl_proxy *bindHostGlobal(HostRegistry *hr, uint32_t name, const wl_interface *interface, uint32_t version);

// Subsurface helpers on the host compositor connection.
wl_subsurface *createHostSubsurface(wl_subcompositor *subcompositor,
                                    wl_surface *surface,
                                    wl_surface *parent);
void placeSubsurfaceBelow(wl_subsurface *subsurface, wl_surface *sibling);
void setSubsurfacePosition(wl_subsurface *subsurface, int32_t x, int32_t y);
void setSubsurfaceSync(wl_subsurface *subsurface);
void setSubsurfaceDesync(wl_subsurface *subsurface);
void destroyHostSubsurface(wl_subsurface *subsurface);

// Assigns an empty wl_region input mask to a child wl_surface so input passes through to Qt.
void setEmptyInputRegion(wl_compositor *compositor, wl_surface *surface);
void commitHostSurface(wl_surface *surface);

// wp_viewporter destination sizing helpers for the child subsurface ONLY (never Qt's parent surface).
wp_viewport *createHostViewport(wp_viewporter *viewporter, wl_surface *surface);
void setHostViewportDestination(wp_viewport *viewport, int32_t width, int32_t height);
void destroyHostViewport(wp_viewport *viewport);

} // namespace luma::wl_host
