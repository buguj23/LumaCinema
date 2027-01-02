#include "display/WaylandDisplayAdapter.hpp"
#include "display/WaylandSubsurfaceMpvHost.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QRectF>
#include <QSize>
#include <QStringList>
#include <QTemporaryDir>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(Q_OS_UNIX) && defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
#include <wayland-client.h>
#include <wayland-server.h>
#ifdef LUMA_HAS_WL_XDG_SHELL
#include "wayland-xdg-shell-client-protocol.h"
#endif
#ifdef LUMA_HAS_WL_VIEWPORTER
#include "wayland-viewporter-client-protocol.h"
#include "wayland-viewporter-server-protocol.h"
#endif
#endif

namespace {

using namespace luma;

#if defined(Q_OS_UNIX) && defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER) && defined(LUMA_HAS_WL_XDG_SHELL)

int countOpenFds() {
    return static_cast<int>(
        QDir(QStringLiteral("/proc/self/fd"))
            .entryList(QDir::NoDotAndDotDot | QDir::AllEntries)
            .size());
}

bool pumpUntil(const std::function<bool()> &pred, int timeoutMs = 2000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!pred() && std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

#ifdef LUMA_HAS_WL_VIEWPORTER
// Minimal in-process host compositor advertising wl_compositor, wl_subcompositor, and wp_viewporter
// to exercise WaylandSubsurfaceMpvHost's real ProxyObject / clientOwnedViewports / hostViewport lifecycle.
class MiniHostCompositor {
public:
    ~MiniHostCompositor() { stop(); }

    int start() {
        int fds[2] = {-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) return -1;
        if (::pipe2(m_wakePipe, O_CLOEXEC | O_NONBLOCK) != 0) {
            ::close(fds[0]);
            ::close(fds[1]);
            return -1;
        }
        m_display = wl_display_create();
        if (!m_display) {
            ::close(fds[0]);
            ::close(fds[1]);
            closeWakePipe();
            return -1;
        }
        m_compositorGlobal = wl_global_create(
            m_display, &wl_compositor_interface, 4, this, &MiniHostCompositor::onCompositorBind);
        m_subcompositorGlobal = wl_global_create(
            m_display, &wl_subcompositor_interface, 1, this, &MiniHostCompositor::onSubcompositorBind);
        m_viewporterGlobal = wl_global_create(
            m_display, &wp_viewporter_interface, 1, this, &MiniHostCompositor::onViewporterBind);

        m_client = wl_client_create(m_display, fds[0]);
        if (!m_client) {
            ::close(fds[0]);
            ::close(fds[1]);
            stop();
            return -1;
        }
        m_running.store(true, std::memory_order_release);
        m_thread = std::thread([this]() { runLoop(); });
        return fds[1];
    }

    void stop() {
        m_running.store(false, std::memory_order_release);
        if (m_wakePipe[1] >= 0) {
            const char b = 'q';
            const ssize_t n = ::write(m_wakePipe[1], &b, 1);
            (void)n;
        }
        if (m_thread.joinable()) m_thread.join();
        if (m_display) {
            wl_display_destroy_clients(m_display);
            if (m_compositorGlobal) { wl_global_destroy(m_compositorGlobal); m_compositorGlobal = nullptr; }
            if (m_subcompositorGlobal) { wl_global_destroy(m_subcompositorGlobal); m_subcompositorGlobal = nullptr; }
            if (m_viewporterGlobal) { wl_global_destroy(m_viewporterGlobal); m_viewporterGlobal = nullptr; }
            wl_display_destroy(m_display);
            m_display = nullptr;
            m_client = nullptr;
        }
        closeWakePipe();
    }

    int liveSurfaceCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<int>(m_liveSurfaces.size());
    }
    int liveViewportCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<int>(m_liveViewports.size());
    }
    int totalViewportsCreated() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_totalViewportsCreated;
    }
    int totalViewportsDestroyed() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_totalViewportsDestroyed;
    }
    bool hadDuplicateViewportError() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_duplicateViewportError;
    }

private:
    void closeWakePipe() {
        for (int i = 0; i < 2; ++i) {
            if (m_wakePipe[i] >= 0) { ::close(m_wakePipe[i]); m_wakePipe[i] = -1; }
        }
    }

    void runLoop() {
        wl_event_loop *loop = wl_display_get_event_loop(m_display);
        const int loopFd = wl_event_loop_get_fd(loop);
        while (m_running.load(std::memory_order_acquire)) {
            wl_display_flush_clients(m_display);
            struct pollfd pfds[2] = {{loopFd, POLLIN, 0}, {m_wakePipe[0], POLLIN, 0}};
            if (::poll(pfds, 2, 15) > 0 && (pfds[0].revents & POLLIN)) {
                wl_event_loop_dispatch(loop, 0);
                wl_display_flush_clients(m_display);
            }
        }
    }

    static void noopDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
    static void noopSurfaceAttach(wl_client *, wl_resource *, wl_resource *, int32_t, int32_t) {}
    static void noopSurfaceDamage(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
    static void noopSurfaceFrame(wl_client *c, wl_resource *, uint32_t cbId) {
        if (wl_resource *cb = wl_resource_create(c, &wl_callback_interface, 1, cbId)) {
            wl_callback_send_done(cb, 0);
            wl_resource_destroy(cb);
        }
    }
    static void noopSurfaceRegion(wl_client *, wl_resource *, wl_resource *) {}
    static void noopSurfaceCommit(wl_client *, wl_resource *) {}
    static void noopSurfaceInt(wl_client *, wl_resource *, int32_t) {}
    static void noopSurfaceOffset(wl_client *, wl_resource *, int32_t, int32_t) {}
    static void noopRegionRect(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
    static void noopSubPos(wl_client *, wl_resource *, int32_t, int32_t) {}
    static void noopSubSibling(wl_client *, wl_resource *, wl_resource *) {}
    static void noopSubMode(wl_client *, wl_resource *) {}
    static void noopVpSource(wl_client *, wl_resource *, wl_fixed_t, wl_fixed_t, wl_fixed_t, wl_fixed_t) {}
    static void noopVpDest(wl_client *, wl_resource *, int32_t, int32_t) {}

    static void onSurfaceResourceDestroy(wl_resource *res) {
        auto *self = static_cast<MiniHostCompositor *>(wl_resource_get_user_data(res));
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->m_mutex);
        self->m_liveSurfaces.erase(res);
        self->m_surfacesWithViewport.erase(res);
    }

    static void compositorCreateSurface(wl_client *c, wl_resource *res, uint32_t id) {
        auto *self = static_cast<MiniHostCompositor *>(wl_resource_get_user_data(res));
        wl_resource *surf = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(res), id);
        if (!surf) { wl_client_post_no_memory(c); return; }
        static const struct wl_surface_interface kSurfImpl = {
            &MiniHostCompositor::noopDestroy,
            &MiniHostCompositor::noopSurfaceAttach,
            &MiniHostCompositor::noopSurfaceDamage,
            &MiniHostCompositor::noopSurfaceFrame,
            &MiniHostCompositor::noopSurfaceRegion,
            &MiniHostCompositor::noopSurfaceRegion,
            &MiniHostCompositor::noopSurfaceCommit,
            &MiniHostCompositor::noopSurfaceInt,
            &MiniHostCompositor::noopSurfaceInt,
            &MiniHostCompositor::noopSurfaceDamage,
#ifdef WL_SURFACE_OFFSET_SINCE_VERSION
            &MiniHostCompositor::noopSurfaceOffset,
#endif
        };
        {
            std::lock_guard<std::mutex> lock(self->m_mutex);
            self->m_liveSurfaces.insert(surf);
        }
        wl_resource_set_implementation(surf, &kSurfImpl, self, &MiniHostCompositor::onSurfaceResourceDestroy);
    }

    static void compositorCreateRegion(wl_client *c, wl_resource *, uint32_t id) {
        wl_resource *reg = wl_resource_create(c, &wl_region_interface, 1, id);
        if (!reg) { wl_client_post_no_memory(c); return; }
        static const struct wl_region_interface kRegImpl = {
            &MiniHostCompositor::noopDestroy,
            &MiniHostCompositor::noopRegionRect,
            &MiniHostCompositor::noopRegionRect,
        };
        wl_resource_set_implementation(reg, &kRegImpl, nullptr, nullptr);
    }

    static void onCompositorBind(wl_client *c, void *data, uint32_t version, uint32_t id) {
        wl_resource *res = wl_resource_create(c, &wl_compositor_interface, static_cast<int>(std::min<uint32_t>(version, 4)), id);
        if (!res) { wl_client_post_no_memory(c); return; }
        static const struct wl_compositor_interface kCompImpl = {
            &MiniHostCompositor::compositorCreateSurface,
            &MiniHostCompositor::compositorCreateRegion,
        };
        wl_resource_set_implementation(res, &kCompImpl, data, nullptr);
    }

    static void subcompositorGetSubsurface(wl_client *c, wl_resource *, uint32_t id, wl_resource *, wl_resource *) {
        wl_resource *sub = wl_resource_create(c, &wl_subsurface_interface, 1, id);
        if (!sub) { wl_client_post_no_memory(c); return; }
        static const struct wl_subsurface_interface kSubImpl = {
            &MiniHostCompositor::noopDestroy,
            &MiniHostCompositor::noopSubPos,
            &MiniHostCompositor::noopSubSibling,
            &MiniHostCompositor::noopSubSibling,
            &MiniHostCompositor::noopSubMode,
            &MiniHostCompositor::noopSubMode,
        };
        wl_resource_set_implementation(sub, &kSubImpl, nullptr, nullptr);
    }

    static void onSubcompositorBind(wl_client *c, void *data, uint32_t, uint32_t id) {
        wl_resource *res = wl_resource_create(c, &wl_subcompositor_interface, 1, id);
        if (!res) { wl_client_post_no_memory(c); return; }
        static const struct wl_subcompositor_interface kSubcompImpl = {
            &MiniHostCompositor::noopDestroy,
            &MiniHostCompositor::subcompositorGetSubsurface,
        };
        wl_resource_set_implementation(res, &kSubcompImpl, data, nullptr);
    }

    struct VpTag {
        MiniHostCompositor *self = nullptr;
        wl_resource *surfaceRes = nullptr;
    };

    static void onViewportResourceDestroy(wl_resource *res) {
        auto *tag = static_cast<VpTag *>(wl_resource_get_user_data(res));
        if (!tag) return;
        if (tag->self) {
            std::lock_guard<std::mutex> lock(tag->self->m_mutex);
            tag->self->m_liveViewports.erase(res);
            tag->self->m_surfacesWithViewport.erase(tag->surfaceRes);
            ++tag->self->m_totalViewportsDestroyed;
        }
        delete tag;
    }

    static void viewporterGetViewport(wl_client *c, wl_resource *res, uint32_t id, wl_resource *surfaceRes) {
        auto *self = static_cast<MiniHostCompositor *>(wl_resource_get_user_data(res));
        wl_resource *vp = wl_resource_create(c, &wp_viewport_interface, 1, id);
        if (!vp) { wl_client_post_no_memory(c); return; }
        static const struct wp_viewport_interface kVpImpl = {
            &MiniHostCompositor::noopDestroy,
            &MiniHostCompositor::noopVpSource,
            &MiniHostCompositor::noopVpDest,
        };
        auto *tag = new VpTag{self, surfaceRes};
        {
            std::lock_guard<std::mutex> lock(self->m_mutex);
            if (!self->m_surfacesWithViewport.insert(surfaceRes).second) {
                self->m_duplicateViewportError = true;
            }
            self->m_liveViewports.insert(vp);
            ++self->m_totalViewportsCreated;
        }
        wl_resource_set_implementation(vp, &kVpImpl, tag, &MiniHostCompositor::onViewportResourceDestroy);
    }

    static void onViewporterBind(wl_client *c, void *data, uint32_t, uint32_t id) {
        wl_resource *res = wl_resource_create(c, &wp_viewporter_interface, 1, id);
        if (!res) { wl_client_post_no_memory(c); return; }
        static const struct wp_viewporter_interface kVprImpl = {
            &MiniHostCompositor::noopDestroy,
            &MiniHostCompositor::viewporterGetViewport,
        };
        wl_resource_set_implementation(res, &kVprImpl, data, nullptr);
    }

    wl_display *m_display = nullptr;
    wl_client *m_client = nullptr;
    wl_global *m_compositorGlobal = nullptr;
    wl_global *m_subcompositorGlobal = nullptr;
    wl_global *m_viewporterGlobal = nullptr;
    int m_wakePipe[2] = {-1, -1};
    std::atomic<bool> m_running{false};
    std::thread m_thread;

    mutable std::mutex m_mutex;
    std::unordered_set<wl_resource *> m_liveSurfaces;
    std::unordered_set<wl_resource *> m_liveViewports;
    std::unordered_set<wl_resource *> m_surfacesWithViewport;
    int m_totalViewportsCreated = 0;
    int m_totalViewportsDestroyed = 0;
    bool m_duplicateViewportError = false;
};
#endif // LUMA_HAS_WL_VIEWPORTER

#endif // Q_OS_UNIX && LUMA_HAS_WAYLAND_NATIVE && LUMA_HAS_WAYLAND_SERVER && LUMA_HAS_WL_XDG_SHELL

} // namespace

void runWaylandSubsurfaceMpvHostTests(int &g_passed, int &g_failed) {
    auto expect = [&](bool cond, const char *desc) {
        if (cond) {
            ++g_passed;
        } else {
            ++g_failed;
            std::cerr << "[FAIL] " << desc << std::endl;
        }
    };

    WaylandSubsurfaceMpvHost host;
    expect(host.hostKind() == SurfaceHostKind::WaylandSubsurface,
           "WaylandSubsurfaceMpvHost reports SurfaceHostKind::WaylandSubsurface");
    expect(surfaceHostKindToString(host.hostKind()) == QLatin1String("wl_subsurface"),
           "SurfaceHostKind::WaylandSubsurface maps to wl_subsurface string");

    const SurfaceHostStats initStats = host.stats();
    expect(initStats.hostKind == SurfaceHostKind::WaylandSubsurface
               && initStats.fboCopiesPerFrame == 0
               && initStats.zeroGlFinishStall
               && !initStats.rendererName.isEmpty(),
           "WaylandSubsurfaceMpvHost reports valid SurfaceHostStats");

    const QStringList globals = WaylandSubsurfaceMpvHost::supportedForwardedGlobals();
    expect(globals.contains(QStringLiteral("wl_compositor"))
               && globals.contains(QStringLiteral("wl_shm"))
               && globals.contains(QStringLiteral("zwp_linux_dmabuf_v1"))
               && globals.contains(QStringLiteral("wp_linux_drm_syncobj_manager_v1"))
               && globals.contains(QStringLiteral("wp_color_manager_v1"))
               && globals.contains(QStringLiteral("wp_color_representation_manager_v1"))
               && globals.contains(QStringLiteral("wp_viewporter"))
               && globals.contains(QStringLiteral("wp_presentation"))
               && globals.contains(QStringLiteral("wp_fractional_scale_manager_v1")),
           "WaylandSubsurfaceMpvHost advertises all 9 required zero-copy Wayland globals");

    VideoPostParams post;
    post.enabled = true;
    host.setPostParams(post);
    host.setResizeDebounceMs(15);
    expect(host.resizeDebounceMs() == 15, "WaylandSubsurfaceMpvHost updates resize debounce interval");

#if defined(Q_OS_UNIX) && defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER) && defined(LUMA_HAS_WL_XDG_SHELL)
    const int baselineFds = countOpenFds();

    // 1. Real in-process wayland-server + wayland-client handshake (lazy takeClientSocketFd),
    //    synchronized resize, and EOF teardown
    {
        bool disconnectedSignal = false;
        bool surfaceLostSignal = false;
        QObject::connect(&host, &WaylandSubsurfaceMpvHost::clientDisconnected, &host,
                         [&]() { disconnectedSignal = true; });
        QObject::connect(&host, &WaylandSubsurfaceMpvHost::surfaceLost, &host,
                         [&](const QString &) { surfaceLostSignal = true; });

        expect(host.takeClientSocketFd() == -1,
               "WaylandSubsurfaceMpvHost::takeClientSocketFd() returns -1 before start()");
        expect(host.start() && host.isServerRunning(),
               "WaylandSubsurfaceMpvHost::start() starts private wl_display server");

        const int clientFd = host.takeClientSocketFd();
        expect(clientFd >= 0, "WaylandSubsurfaceMpvHost::takeClientSocketFd() lazily creates valid client FD");
        const int fdFlags = ::fcntl(clientFd, F_GETFD);
        expect(fdFlags >= 0 && (fdFlags & FD_CLOEXEC) != 0,
               "WaylandSubsurfaceMpvHost client socket FD has FD_CLOEXEC set");
        expect(host.takeClientSocketFd() == -1,
               "WaylandSubsurfaceMpvHost::takeClientSocketFd() transfers ownership once per session");

        struct MockClientState {
            wl_display *dpy = nullptr;
            wl_compositor *compositor = nullptr;
            xdg_wm_base *wmBase = nullptr;
            wl_surface *surface = nullptr;
            xdg_surface *xdgSurf = nullptr;
            xdg_toplevel *toplevel = nullptr;
            std::atomic<int> configureCount{0};
            std::atomic<int32_t> lastWidth{0};
            std::atomic<int32_t> lastHeight{0};
            std::atomic<uint32_t> lastSerial{0};
            std::atomic<bool> sawXdgWmBase{false};
            std::atomic<bool> readyToResize{false};
            std::atomic<bool> shouldDisconnect{false};
        };
        MockClientState clientState;

        std::jthread clientThread([clientFd, &clientState]() {
            wl_display *dpy = wl_display_connect_to_fd(clientFd);
            if (!dpy) {
                ::close(clientFd);
                return;
            }
            clientState.dpy = dpy;
            wl_registry *reg = wl_display_get_registry(dpy);
            static const wl_registry_listener kRegListener = {
                [](void *data, wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
                    auto *st = static_cast<MockClientState *>(data);
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0 && !st->compositor) {
                        st->compositor = static_cast<wl_compositor *>(
                            wl_registry_bind(r, name, &wl_compositor_interface, std::min<uint32_t>(ver, 4)));
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0 && !st->wmBase) {
                        st->sawXdgWmBase.store(true);
                        st->wmBase = static_cast<xdg_wm_base *>(
                            wl_registry_bind(r, name, &xdg_wm_base_interface, std::min<uint32_t>(ver, 3)));
                    }
                },
                [](void *, wl_registry *, uint32_t) {},
            };
            wl_registry_add_listener(reg, &kRegListener, &clientState);
            wl_display_roundtrip(dpy);

            if (clientState.compositor && clientState.wmBase) {
                static const xdg_wm_base_listener kWmListener = {
                    [](void *, xdg_wm_base *wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); },
                };
                xdg_wm_base_add_listener(clientState.wmBase, &kWmListener, &clientState);

                clientState.surface = wl_compositor_create_surface(clientState.compositor);
                clientState.xdgSurf = xdg_wm_base_get_xdg_surface(clientState.wmBase, clientState.surface);
                static const xdg_surface_listener kXdgSurfListener = {
                    [](void *data, xdg_surface *xs, uint32_t serial) {
                        auto *st = static_cast<MockClientState *>(data);
                        st->lastSerial.store(serial);
                        st->configureCount.fetch_add(1);
                        xdg_surface_ack_configure(xs, serial);
                        wl_surface_commit(st->surface);
                        if (st->dpy) wl_display_flush(st->dpy);
                    },
                };
                xdg_surface_add_listener(clientState.xdgSurf, &kXdgSurfListener, &clientState);

                clientState.toplevel = xdg_surface_get_toplevel(clientState.xdgSurf);
                static const xdg_toplevel_listener kToplevelListener = {
                    [](void *data, xdg_toplevel *, int32_t w, int32_t h, wl_array *) {
                        auto *st = static_cast<MockClientState *>(data);
                        st->lastWidth.store(w);
                        st->lastHeight.store(h);
                    },
                    [](void *, xdg_toplevel *) {},
#ifdef XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION
                    [](void *, xdg_toplevel *, int32_t, int32_t) {},
#endif
#ifdef XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION
                    [](void *, xdg_toplevel *, wl_array *) {},
#endif
                };
                xdg_toplevel_add_listener(clientState.toplevel, &kToplevelListener, &clientState);
                wl_display_roundtrip(dpy);
                clientState.readyToResize.store(true);

                while (!clientState.shouldDisconnect.load()) {
                    wl_display_flush(dpy);
                    wl_display_dispatch_pending(dpy);
                    if (wl_display_prepare_read(dpy) == 0) {
                        struct timeval tv{0, 5000};
                        fd_set rfds;
                        FD_ZERO(&rfds);
                        const int dpyFd = wl_display_get_fd(dpy);
                        FD_SET(dpyFd, &rfds);
                        if (::select(dpyFd + 1, &rfds, nullptr, nullptr, &tv) > 0) {
                            wl_display_read_events(dpy);
                            wl_display_dispatch_pending(dpy);
                        } else {
                            wl_display_cancel_read(dpy);
                        }
                    }
                }
            }

            if (clientState.toplevel) xdg_toplevel_destroy(clientState.toplevel);
            if (clientState.xdgSurf) xdg_surface_destroy(clientState.xdgSurf);
            if (clientState.surface) wl_surface_destroy(clientState.surface);
            if (clientState.wmBase) xdg_wm_base_destroy(clientState.wmBase);
            if (clientState.compositor) wl_compositor_destroy(clientState.compositor);
            wl_registry_destroy(reg);
            wl_display_flush(dpy);
            wl_display_disconnect(dpy);
        });

        expect(pumpUntil([&]() { return clientState.readyToResize.load() && host.isReady(); }),
               "Mock wayland-client binds xdg_wm_base, attaches subsurface, and completes initial configure");
        expect(clientState.sawXdgWmBase.load() && host.isSubsurfaceAttached(),
               "WaylandSubsurfaceMpvHost advertises xdg_wm_base and attaches subsurface on get_toplevel");

        const int beforeConfigureCount = clientState.configureCount.load();
        host.setViewportGeometry(QRectF(0, 0, 1440, 810), 1.25);
        host.setViewportGeometry(QRectF(0, 0, 1920, 1080), 1.5);
        expect(host.isSyncResizeActive(),
               "WaylandSubsurfaceMpvHost enters synchronized resize mode on viewport resize");
        expect(host.stats().surfacePixelSize == QSize(2880, 1620),
               "WaylandSubsurfaceMpvHost computes exact physical-pixel viewport dimensions");

        expect(pumpUntil([&]() {
                   return clientState.configureCount.load() > beforeConfigureCount
                          && clientState.lastWidth.load() == 1920
                          && clientState.lastHeight.load() == 1080
                          && !host.isSyncResizeActive();
               }),
               "Debounced xdg_toplevel configure + ack_configure + commit exits sync resize cleanly");
        expect(host.lastAckedConfigureSerial() >= host.lastSentConfigureSerial() && host.lastSentConfigureSerial() >= 2,
               "WaylandSubsurfaceMpvHost tracks configure serial acknowledgements");
        expect(host.stats().presentedFrames >= 2,
               "WaylandSubsurfaceMpvHost tracks committed frames in SurfaceHostStats");

        // Duplicate geometry calls with identical clamped rect and effective DPR must be a no-op
        int dupStatsSignals = 0;
        const QMetaObject::Connection statsConn = QObject::connect(
            &host, &WaylandSubsurfaceMpvHost::statsChanged, &host, [&]() { ++dupStatsSignals; });
        const uint32_t serialBeforeDup = host.lastSentConfigureSerial();
        const int configuresBeforeDup = clientState.configureCount.load();
        host.setViewportGeometry(QRectF(0, 0, 1920, 1080), 1.5);
        host.setViewportGeometry(QRectF(0, 0, 1920, 1080), 1.5);
        host.setViewportGeometry(QRectF(0, 0, 1920, 1080), 0.0);
        host.setViewportGeometry(QRectF(0, 0, 1920, 1080), -2.0);
        expect(!host.isSyncResizeActive(),
               "Duplicate setViewportGeometry calls leave isSyncResizeActive false");
        expect(dupStatsSignals == 0,
               "Duplicate setViewportGeometry calls emit zero extra statsChanged signals");
        expect(host.lastSentConfigureSerial() == serialBeforeDup,
               "Duplicate setViewportGeometry calls do not send extra xdg_toplevel configures");
        // Verify clamped sub-1.0 dimensions also deduplicate
        host.setViewportGeometry(QRectF(5.0, 6.0, 0.0, 0.25), 1.5);
        expect(host.isSyncResizeActive() && dupStatsSignals == 1,
               "Changed geometry enters sync resize and emits statsChanged once");
        expect(pumpUntil([&]() { return !host.isSyncResizeActive(); }),
               "Clamped geometry resize settles cleanly");
        const int statsBeforeClampedDup = dupStatsSignals;
        host.setViewportGeometry(QRectF(5.0, 6.0, 0.5, 0.75), 1.5);
        expect(!host.isSyncResizeActive() && dupStatsSignals == statsBeforeClampedDup,
               "Identical clamped logical rect (sub-1.0) is treated as a no-op");
        expect(clientState.configureCount.load() >= configuresBeforeDup + 1,
               "Only changed geometry triggered an xdg_toplevel configure");
        QObject::disconnect(statsConn);

        clientState.shouldDisconnect.store(true);
        clientThread.join();

        expect(pumpUntil([&]() { return disconnectedSignal && surfaceLostSignal && !host.isReady(); }),
               "WaylandSubsurfaceMpvHost detects client socket EOF and emits clientDisconnected/surfaceLost");
        host.teardown();
        host.disconnect();
    }

    // 2. WAYLAND_DISPLAY (waylandSocketName) connect/disconnect + secondary probe client guard + zero FD leaks
    {
        QTemporaryDir runtimeDir;
        const bool hadPrevRuntimeDir = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        const QByteArray prevRuntimeDir = qgetenv("XDG_RUNTIME_DIR");
        ::chmod(runtimeDir.path().toUtf8().constData(), 0700);
        qputenv("XDG_RUNTIME_DIR", runtimeDir.path().toUtf8());

        struct RestoreEnv {
            bool hadPrev;
            QByteArray prev;
            ~RestoreEnv() {
                if (hadPrev) {
                    qputenv("XDG_RUNTIME_DIR", prev);
                } else {
                    qunsetenv("XDG_RUNTIME_DIR");
                }
            }
        } restoreEnv{hadPrevRuntimeDir, prevRuntimeDir};

        const int beforeDisplaySessionFds = countOpenFds();
        std::atomic<int> disconnectedCount{0};
        std::atomic<int> surfaceLostCount{0};
        QObject::connect(&host, &WaylandSubsurfaceMpvHost::clientDisconnected, &host,
                         [&]() { disconnectedCount.fetch_add(1); });
        QObject::connect(&host, &WaylandSubsurfaceMpvHost::surfaceLost, &host,
                         [&](const QString &) { surfaceLostCount.fetch_add(1); });

        expect(host.start() && host.isServerRunning(),
               "WaylandSubsurfaceMpvHost starts in WAYLAND_DISPLAY mode without allocating socketpair");
        const QString sockName = host.waylandSocketName();
        expect(!sockName.isEmpty(),
               "WaylandSubsurfaceMpvHost exposes non-empty waylandSocketName when XDG_RUNTIME_DIR is set");

        struct DisplayClientState {
            wl_compositor *compositor = nullptr;
            xdg_wm_base *wmBase = nullptr;
            wl_surface *surface = nullptr;
            xdg_surface *xdgSurf = nullptr;
            xdg_toplevel *toplevel = nullptr;
            std::atomic<bool> ready{false};
            std::atomic<bool> shouldDisconnect{false};
        };
        DisplayClientState primaryState;

        const QByteArray sockNameUtf8 = sockName.toUtf8();
        std::jthread primaryThread([sockNameUtf8, &primaryState]() {
            wl_display *dpy = wl_display_connect(sockNameUtf8.constData());
            if (!dpy) return;
            wl_registry *reg = wl_display_get_registry(dpy);
            static const wl_registry_listener kRegListener = {
                [](void *data, wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
                    auto *st = static_cast<DisplayClientState *>(data);
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0 && !st->compositor) {
                        st->compositor = static_cast<wl_compositor *>(
                            wl_registry_bind(r, name, &wl_compositor_interface, std::min<uint32_t>(ver, 4)));
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0 && !st->wmBase) {
                        st->wmBase = static_cast<xdg_wm_base *>(
                            wl_registry_bind(r, name, &xdg_wm_base_interface, std::min<uint32_t>(ver, 3)));
                    }
                },
                [](void *, wl_registry *, uint32_t) {},
            };
            wl_registry_add_listener(reg, &kRegListener, &primaryState);
            wl_display_roundtrip(dpy);

            if (primaryState.compositor && primaryState.wmBase) {
                static const xdg_wm_base_listener kWmListener = {
                    [](void *, xdg_wm_base *wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); },
                };
                xdg_wm_base_add_listener(primaryState.wmBase, &kWmListener, &primaryState);
                primaryState.surface = wl_compositor_create_surface(primaryState.compositor);
                primaryState.xdgSurf = xdg_wm_base_get_xdg_surface(primaryState.wmBase, primaryState.surface);
                static const xdg_surface_listener kXdgListener = {
                    [](void *data, xdg_surface *xs, uint32_t serial) {
                        auto *st = static_cast<DisplayClientState *>(data);
                        xdg_surface_ack_configure(xs, serial);
                        wl_surface_commit(st->surface);
                    },
                };
                xdg_surface_add_listener(primaryState.xdgSurf, &kXdgListener, &primaryState);
                primaryState.toplevel = xdg_surface_get_toplevel(primaryState.xdgSurf);
                wl_display_roundtrip(dpy);
                primaryState.ready.store(true);

                while (!primaryState.shouldDisconnect.load()) {
                    wl_display_flush(dpy);
                    wl_display_dispatch_pending(dpy);
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }

            if (primaryState.toplevel) xdg_toplevel_destroy(primaryState.toplevel);
            if (primaryState.xdgSurf) xdg_surface_destroy(primaryState.xdgSurf);
            if (primaryState.surface) wl_surface_destroy(primaryState.surface);
            if (primaryState.wmBase) xdg_wm_base_destroy(primaryState.wmBase);
            if (primaryState.compositor) wl_compositor_destroy(primaryState.compositor);
            wl_registry_destroy(reg);
            wl_display_flush(dpy);
            wl_display_disconnect(dpy);
        });

        expect(pumpUntil([&]() { return primaryState.ready.load() && host.isReady() && host.isSubsurfaceAttached(); }),
               "Primary WAYLAND_DISPLAY client attaches active xdg_surface");

        // Secondary probe connection (simulates Vulkan WSI / libplacebo probing WAYLAND_DISPLAY)
        std::atomic<bool> probeDone{false};
        std::jthread probeThread([sockNameUtf8, &probeDone]() {
            wl_display *dpy = wl_display_connect(sockNameUtf8.constData());
            if (dpy) {
                wl_registry *reg = wl_display_get_registry(dpy);
                wl_display_roundtrip(dpy);
                wl_registry_destroy(reg);
                wl_display_flush(dpy);
                wl_display_disconnect(dpy);
            }
            probeDone.store(true);
        });
        expect(pumpUntil([&]() { return probeDone.load(); }),
               "Secondary probe client connects and disconnects over WAYLAND_DISPLAY");
        probeThread.join();

        // Pump events to ensure probe EOF is processed by serverDisplay
        for (int i = 0; i < 10; ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        expect(disconnectedCount.load() == 0 && surfaceLostCount.load() == 0
                   && host.isReady() && host.isSubsurfaceAttached(),
               "Secondary probe disconnect does NOT detach active subsurface or fire premature surfaceLost");

        // Now disconnect primary client owning activeXdgSurface -> must fire clientDisconnected + surfaceLost
        primaryState.shouldDisconnect.store(true);
        primaryThread.join();
        expect(pumpUntil([&]() {
                   return disconnectedCount.load() == 1 && surfaceLostCount.load() == 1 && !host.isReady();
               }),
               "Primary WAYLAND_DISPLAY client disconnect emits clientDisconnected and surfaceLost");

        host.teardown();
        host.disconnect();

        // Repeated WAYLAND_DISPLAY start/teardown cycles without takeClientSocketFd must leak zero FDs
        for (int i = 0; i < 5; ++i) {
            expect(host.start() && !host.waylandSocketName().isEmpty(),
                   "Repeated WAYLAND_DISPLAY start() succeeds without allocating socketpair");
            host.teardown();
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        expect(countOpenFds() <= beforeDisplaySessionFds,
               "WAYLAND_DISPLAY sessions leak zero file descriptors when takeClientSocketFd is unused");
    }

    // 3. Viewport & wl_surface host proxy lifecycle regression test (real host proxy + wp_viewporter)
#ifdef LUMA_HAS_WL_VIEWPORTER
    {
        MiniHostCompositor miniComp;
        const int hostFd = miniComp.start();
        expect(hostFd >= 0, "MiniHostCompositor starts for wp_viewport lifecycle regression test");
        if (hostFd >= 0) {
            wl_display *hostDpy = wl_display_connect_to_fd(hostFd);
            expect(hostDpy != nullptr, "Host wl_display connects to MiniHostCompositor");
            if (hostDpy) {
                {
                    WaylandDisplayAdapter tmpAdapter;
                    const bool tmpConnected = tmpAdapter.connectExternalDisplay(hostDpy, nullptr);
                    const bool tmpSynced = tmpConnected && pumpUntil([&]() { return tmpAdapter.isInitialSyncComplete(); });
                    const bool tmpOk = tmpSynced
                                       && tmpAdapter.compositor() && tmpAdapter.subcompositor()
                                       && tmpAdapter.viewporter();
                    expect(tmpOk, "WaylandDisplayAdapter binds compositor, subcompositor, and wp_viewporter");
                    if (tmpOk) {
                        wl_surface *parentSurf = wl_compositor_create_surface(tmpAdapter.compositor());
                        wl_display_roundtrip(hostDpy);
                        {
                            WaylandDisplayAdapter hostAdapter;
                            const bool hostAdapterOk = hostAdapter.connectExternalDisplay(hostDpy, parentSurf)
                                                       && pumpUntil([&]() { return hostAdapter.isInitialSyncComplete(); });
                            expect(hostAdapterOk,
                                   "WaylandDisplayAdapter attaches Qt parent wl_surface");

                            WaylandSubsurfaceMpvHost proxyHost(&hostAdapter);
                            proxyHost.setResizeDebounceMs(10);
                            const bool proxyStarted = proxyHost.start() && proxyHost.isServerRunning()
                                                      && pumpUntil([&]() { return proxyHost.isHostGlobalsReady(); });
                            expect(proxyStarted,
                                   "WaylandSubsurfaceMpvHost starts against MiniHostCompositor");

                            const int clientFd = proxyHost.takeClientSocketFd();
                            expect(clientFd >= 0, "WaylandSubsurfaceMpvHost provides client FD for viewport test");

                            std::atomic<bool> phase1Ready{false};
                            std::atomic<bool> phase1DestroyVp{false};
                            std::atomic<bool> phase1VpDestroyed{false};
                            std::atomic<bool> phase2Start{false};
                            std::atomic<bool> clientDone{false};

                            std::jthread vpClient([&]() {
                                wl_display *dpy = wl_display_connect_to_fd(clientFd);
                                if (!dpy) { ::close(clientFd); clientDone.store(true); return; }

                                struct ClientGlobals {
                                    wl_compositor *comp = nullptr;
                                    xdg_wm_base *wm = nullptr;
                                    wp_viewporter *viewporter = nullptr;
                                } g;

                                wl_registry *reg = wl_display_get_registry(dpy);
                                static const wl_registry_listener kReg = {
                                    [](void *data, wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
                                        auto *cg = static_cast<ClientGlobals *>(data);
                                        if (std::strcmp(iface, wl_compositor_interface.name) == 0 && !cg->comp) {
                                            cg->comp = static_cast<wl_compositor *>(
                                                wl_registry_bind(r, name, &wl_compositor_interface, std::min<uint32_t>(ver, 4)));
                                        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0 && !cg->wm) {
                                            cg->wm = static_cast<xdg_wm_base *>(
                                                wl_registry_bind(r, name, &xdg_wm_base_interface, std::min<uint32_t>(ver, 3)));
                                        } else if (std::strcmp(iface, wp_viewporter_interface.name) == 0 && !cg->viewporter) {
                                            cg->viewporter = static_cast<wp_viewporter *>(
                                                wl_registry_bind(r, name, &wp_viewporter_interface, 1));
                                        }
                                    },
                                    [](void *, wl_registry *, uint32_t) {},
                                };
                                wl_registry_add_listener(reg, &kReg, &g);
                                wl_display_roundtrip(dpy);

                                if (g.comp && g.wm && g.viewporter) {
                                    // Phase 1: Create wl_surface + wp_viewport + xdg_toplevel, then destroy wp_viewport
                                    // while wl_surface stays active; host must null hostViewport cleanly.
                                    wl_surface *s1 = wl_compositor_create_surface(g.comp);
                                    wp_viewport *v1 = wp_viewporter_get_viewport(g.viewporter, s1);
                                    wp_viewport_set_destination(v1, 1920, 1080);
                                    xdg_surface *xs1 = xdg_wm_base_get_xdg_surface(g.wm, s1);
                                    xdg_toplevel *tl1 = xdg_surface_get_toplevel(xs1);
                                    wl_display_roundtrip(dpy);
                                    phase1Ready.store(true);

                                    while (!phase1DestroyVp.load()) {
                                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                                    }
                                    wp_viewport_destroy(v1);
                                    wl_surface_commit(s1);
                                    wl_display_roundtrip(dpy);
                                    phase1VpDestroyed.store(true);

                                    while (!phase2Start.load()) {
                                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                                    }

                                    // Re-create wp_viewport on the still-active wl_surface, then destroy everything.
                                    wp_viewport *v1b = wp_viewporter_get_viewport(g.viewporter, s1);
                                    wp_viewport_set_destination(v1b, 1280, 720);
                                    wl_surface_commit(s1);
                                    wl_display_roundtrip(dpy);
                                    wp_viewport_destroy(v1b);
                                    xdg_toplevel_destroy(tl1);
                                    xdg_surface_destroy(xs1);
                                    wl_surface_destroy(s1);
                                    wl_display_roundtrip(dpy);

                                    // Phase 2: Sequential create/destroy cycles of wl_surface + wp_viewport in both orders
                                    // (including destroying wl_surface before xdg_surface to test xdgSurfaces hostSurface clearing).
                                    for (int i = 0; i < 4; ++i) {
                                        wl_surface *s = wl_compositor_create_surface(g.comp);
                                        wp_viewport *v = wp_viewporter_get_viewport(g.viewporter, s);
                                        wp_viewport_set_destination(v, 1600, 900);
                                        xdg_surface *xs = xdg_wm_base_get_xdg_surface(g.wm, s);
                                        xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
                                        wl_surface_commit(s);
                                        wl_display_roundtrip(dpy);

                                        if (i % 2 == 0) {
                                            wp_viewport_destroy(v);
                                            wl_surface_destroy(s);
                                        } else {
                                            wl_surface_destroy(s);
                                            wp_viewport_destroy(v);
                                        }
                                        xdg_toplevel_destroy(tl);
                                        xdg_surface_destroy(xs);
                                        wl_display_roundtrip(dpy);
                                    }
                                }

                                if (g.viewporter) wp_viewporter_destroy(g.viewporter);
                                if (g.wm) xdg_wm_base_destroy(g.wm);
                                if (g.comp) wl_compositor_destroy(g.comp);
                                wl_registry_destroy(reg);
                                wl_display_flush(dpy);
                                wl_display_disconnect(dpy);
                                clientDone.store(true);
                            });

                            expect(pumpUntil([&]() { return phase1Ready.load() && proxyHost.isSubsurfaceAttached(); }),
                                   "Viewport regression client attaches subsurface with client-owned wp_viewport");

                            // Destroy wp_viewport while wl_surface stays active, then trigger applyViewportDestination via resize
                            phase1DestroyVp.store(true);
                            expect(pumpUntil([&]() { return phase1VpDestroyed.load(); }),
                                   "Client destroys wp_viewport while wl_surface remains active");
                            wl_display_roundtrip(hostDpy);
                            proxyHost.setViewportGeometry(QRectF(16, 16, 1280, 720), 1.0);
                            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                            wl_display_roundtrip(hostDpy);
                            expect(proxyHost.isSubsurfaceAttached(),
                                   "applyViewportDestination skips safely after client destroys wp_viewport");

                            // Run sequential surface/viewport create+destroy cycles
                            phase2Start.store(true);
                            expect(pumpUntil([&]() { return clientDone.load(); }, 4000),
                                   "Sequential wl_surface and wp_viewport create/destroy cycles complete cleanly");
                            vpClient.join();
                            wl_display_roundtrip(hostDpy);

                            expect(miniComp.totalViewportsCreated() >= 6
                                       && miniComp.totalViewportsDestroyed() == miniComp.totalViewportsCreated()
                                       && miniComp.liveViewportCount() == 0,
                                   "All client-owned wp_viewport proxies are cleaned up with zero leaks");
                            expect(!miniComp.hadDuplicateViewportError(),
                                   "Zero duplicate wp_viewport protocol errors across surface/viewport reuse");
                            expect(miniComp.liveSurfaceCount() == 1,
                                   "Only Qt parent wl_surface remains live on host compositor after client cleanup");

                            proxyHost.teardown();
                        }
                        wl_surface_destroy(parentSurf);
                    }
                }
                wl_display_flush(hostDpy);
                wl_display_disconnect(hostDpy);
            }
            miniComp.stop();
        }
    }
#endif // LUMA_HAS_WL_VIEWPORTER

    // 4. Parent window hide teardown + repeated start/teardown FD hygiene
    {
        bool hiddenLost = false;
        QObject::connect(&host, &WaylandSubsurfaceMpvHost::surfaceLost, &host,
                         [&](const QString &) { hiddenLost = true; });
        expect(host.start() && host.isServerRunning(),
               "WaylandSubsurfaceMpvHost restarts cleanly after teardown");
        host.handleParentWindowHidden();
        expect(hiddenLost && !host.isServerRunning() && !host.isReady(),
               "WaylandSubsurfaceMpvHost tears down cleanly on parent window hide");
        host.disconnect();
    }

    for (int i = 0; i < 5; ++i) {
        expect(host.start(), "WaylandSubsurfaceMpvHost repeated start() succeeds");
        const int fd = host.takeClientSocketFd();
        if (fd >= 0) ::close(fd);
        host.teardown();
    }
    const int afterFds = countOpenFds();
    expect(afterFds <= baselineFds,
           "WaylandSubsurfaceMpvHost leaks zero file descriptors across start/resize/teardown cycles");
#endif
}
