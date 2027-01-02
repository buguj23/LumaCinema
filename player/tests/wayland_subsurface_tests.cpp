#include "display/WaylandDisplayAdapter.hpp"
#include "display/WaylandSubsurfaceMpvHost.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QGuiApplication>
#include <QQuickWindow>
#include <QRectF>
#include <QSize>
#include <QStringList>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#if defined(Q_OS_UNIX) && defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)
#include <wayland-client.h>
#include <wayland-server.h>
#ifdef LUMA_HAS_WL_XDG_SHELL
#include "wayland-xdg-shell-client-protocol.h"
#endif
#ifdef LUMA_HAS_WL_VIEWPORTER
#include "wayland-viewporter-server-protocol.h"
#endif
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
#include "wayland-color-management-v1-client-protocol.h"
#include "wayland-color-management-v1-server-protocol.h"
#endif
#endif

using namespace luma;

namespace {

int g_passed = 0;
int g_failed = 0;

void expect(bool cond, const char *msg) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::cerr << "[FAIL] " << msg << std::endl;
    }
}

#if defined(Q_OS_UNIX) && defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER)

int countOpenFds() {
    return static_cast<int>(
        QDir(QStringLiteral("/proc/self/fd"))
            .entryList(QDir::NoDotAndDotDot | QDir::AllEntries)
            .size());
}

bool pumpQtUntil(const std::function<bool()> &pred, int timeoutMs = 2500) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!pred() && std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

// ============================================================================
// In-process Mock Wayland Compositor (wayland-server on a dedicated thread)
// Implements wl_compositor, wl_surface, wl_region, wl_subcompositor,
// wl_subsurface, wl_shm, wp_viewporter, and wp_color_manager_v1.
// ============================================================================
class MockWaylandCompositor {
public:
    struct RegionState {
        wl_resource *res = nullptr;
        int addedRects = 0;
        int subtractedRects = 0;
        bool isEmpty() const { return addedRects == 0; }
    };

    struct SurfaceState {
        wl_resource *res = nullptr;
        uint32_t id = 0;
        int commitCount = 0;
        int setInputRegionCount = 0;
        bool hasInputRegionSet = false;
        bool lastInputRegionEmpty = false;
    };

    struct SubsurfaceState {
        wl_resource *res = nullptr;
        wl_resource *surfaceRes = nullptr;
        wl_resource *parentRes = nullptr;
        wl_resource *placeBelowSibling = nullptr;
        int placeBelowCount = 0;
        int32_t posX = 0;
        int32_t posY = 0;
        int setPositionCount = 0;
        bool isSync = true; // Wayland spec default for newly created wl_subsurface
        int syncCalls = 0;
        int desyncCalls = 0;
        bool destroyed = false;
    };

    struct ViewportState {
        wl_resource *res = nullptr;
        wl_resource *surfaceRes = nullptr;
        int32_t dstWidth = -1;
        int32_t dstHeight = -1;
        int setDestinationCount = 0;
    };

    struct Snapshot {
        int surfaceCount = 0;
        int subsurfaceCount = 0;
        bool anySubsurfaceAttached = false;
        bool anySubsurfacePlacedBelowParent = false;
        bool childHasEmptyInputRegion = false;
        int childSetInputRegionCount = 0;
        int childCommitCount = 0;
        int32_t lastSubsurfaceX = 0;
        int32_t lastSubsurfaceY = 0;
        int32_t lastViewportW = -1;
        int32_t lastViewportH = -1;
        int syncCalls = 0;
        int desyncCalls = 0;
        bool currentSubsurfaceSync = true;
        int shmPoolsCreated = 0;
        bool allReceivedShmFdsCloexec = true;
        int colorMgrGetSurfaceCalls = 0;
        bool colorMgrCalledOnChildSurface = false;
        bool colorMgrCalledOnParentSurface = false;
    };

    explicit MockWaylandCompositor(bool advertiseColorManagement = true)
        : m_advertiseColorManagement(advertiseColorManagement) {}

    ~MockWaylandCompositor() { stop(); }

    // Starts the mock compositor thread and returns a SOCK_CLOEXEC client FD for the host connection.
    int start() {
        int fds[2] = {-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) {
            return -1;
        }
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
            m_display, &wl_compositor_interface, 4, this, &MockWaylandCompositor::onCompositorBind);
        m_subcompositorGlobal = wl_global_create(
            m_display, &wl_subcompositor_interface, 1, this, &MockWaylandCompositor::onSubcompositorBind);
        m_shmGlobal = wl_global_create(
            m_display, &wl_shm_interface, 1, this, &MockWaylandCompositor::onShmBind);
#ifdef LUMA_HAS_WL_VIEWPORTER
        m_viewporterGlobal = wl_global_create(
            m_display, &wp_viewporter_interface, 1, this, &MockWaylandCompositor::onViewporterBind);
#endif
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
        if (m_advertiseColorManagement) {
            m_colorMgrGlobal = wl_global_create(
                m_display, &wp_color_manager_v1_interface, 1, this, &MockWaylandCompositor::onColorMgrBind);
        }
#endif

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
        if (m_thread.joinable()) {
            m_thread.join();
        }
        if (m_display) {
            wl_display_destroy_clients(m_display);
            if (m_compositorGlobal) {
                wl_global_destroy(m_compositorGlobal);
                m_compositorGlobal = nullptr;
            }
            if (m_subcompositorGlobal) {
                wl_global_destroy(m_subcompositorGlobal);
                m_subcompositorGlobal = nullptr;
            }
            if (m_shmGlobal) {
                wl_global_destroy(m_shmGlobal);
                m_shmGlobal = nullptr;
            }
#ifdef LUMA_HAS_WL_VIEWPORTER
            if (m_viewporterGlobal) {
                wl_global_destroy(m_viewporterGlobal);
                m_viewporterGlobal = nullptr;
            }
#endif
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
            if (m_colorMgrGlobal) {
                wl_global_destroy(m_colorMgrGlobal);
                m_colorMgrGlobal = nullptr;
            }
#endif
            wl_display_destroy(m_display);
            m_display = nullptr;
            m_client = nullptr;
        }
        closeWakePipe();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_surfaces.clear();
        m_regions.clear();
        m_subsurfaces.clear();
        m_viewports.clear();
    }

    Snapshot snapshot() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        Snapshot s;
        s.surfaceCount = static_cast<int>(m_surfaces.size());
        s.subsurfaceCount = static_cast<int>(m_subsurfaces.size());
        s.shmPoolsCreated = m_shmPoolsCreated;
        s.allReceivedShmFdsCloexec = m_allReceivedShmFdsCloexec;
        s.colorMgrGetSurfaceCalls = m_colorMgrGetSurfaceCalls;

        wl_resource *activeChildSurf = nullptr;
        wl_resource *activeParentSurf = nullptr;
        for (const auto &sub : m_subsurfaces) {
            if (!sub->destroyed) {
                s.anySubsurfaceAttached = true;
                activeChildSurf = sub->surfaceRes;
                activeParentSurf = sub->parentRes;
                if (sub->placeBelowCount > 0 && sub->placeBelowSibling == sub->parentRes) {
                    s.anySubsurfacePlacedBelowParent = true;
                }
                s.lastSubsurfaceX = sub->posX;
                s.lastSubsurfaceY = sub->posY;
                s.syncCalls += sub->syncCalls;
                s.desyncCalls += sub->desyncCalls;
                s.currentSubsurfaceSync = sub->isSync;
            }
        }
        if (activeChildSurf) {
            auto it = m_surfaceByRes.find(activeChildSurf);
            if (it != m_surfaceByRes.end() && it->second) {
                s.childHasEmptyInputRegion = it->second->hasInputRegionSet && it->second->lastInputRegionEmpty;
                s.childSetInputRegionCount = it->second->setInputRegionCount;
                s.childCommitCount = it->second->commitCount;
            }
        }
        for (const auto &vp : m_viewports) {
            if (vp->surfaceRes == activeChildSurf && vp->setDestinationCount > 0) {
                s.lastViewportW = vp->dstWidth;
                s.lastViewportH = vp->dstHeight;
            }
        }
        for (wl_resource *cmSurf : m_colorMgrTargetSurfaces) {
            if (activeChildSurf && cmSurf == activeChildSurf) {
                s.colorMgrCalledOnChildSurface = true;
            }
            if (activeParentSurf && cmSurf == activeParentSurf) {
                s.colorMgrCalledOnParentSurface = true;
            }
        }
        return s;
    }

private:
    void closeWakePipe() {
        for (int i = 0; i < 2; ++i) {
            if (m_wakePipe[i] >= 0) {
                ::close(m_wakePipe[i]);
                m_wakePipe[i] = -1;
            }
        }
    }

    void runLoop() {
        wl_event_loop *loop = wl_display_get_event_loop(m_display);
        const int loopFd = wl_event_loop_get_fd(loop);
        while (m_running.load(std::memory_order_acquire)) {
            wl_display_flush_clients(m_display);
            struct pollfd pfds[2];
            pfds[0].fd = loopFd;
            pfds[0].events = POLLIN;
            pfds[0].revents = 0;
            pfds[1].fd = m_wakePipe[0];
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;

            const int rc = ::poll(pfds, 2, 20);
            if (rc > 0 && (pfds[0].revents & POLLIN)) {
                wl_event_loop_dispatch(loop, 0);
                wl_display_flush_clients(m_display);
            }
        }
    }

    // --- wl_region ---
    static void regionDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
    static void regionAdd(wl_client *, wl_resource *res, int32_t, int32_t, int32_t, int32_t) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->m_mutex);
        auto it = self->m_regionByRes.find(res);
        if (it != self->m_regionByRes.end() && it->second) {
            ++it->second->addedRects;
        }
    }
    static void regionSubtract(wl_client *, wl_resource *res, int32_t, int32_t, int32_t, int32_t) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->m_mutex);
        auto it = self->m_regionByRes.find(res);
        if (it != self->m_regionByRes.end() && it->second) {
            ++it->second->subtractedRects;
        }
    }
    static void onRegionResourceDestroy(wl_resource *res) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->m_mutex);
        self->m_regionByRes.erase(res);
    }

    // --- wl_surface ---
    static void surfaceDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
    static void surfaceAttach(wl_client *, wl_resource *, wl_resource *, int32_t, int32_t) {}
    static void surfaceDamage(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
    static void surfaceFrame(wl_client *c, wl_resource *, uint32_t cbId) {
        wl_resource *cb = wl_resource_create(c, &wl_callback_interface, 1, cbId);
        if (cb) {
            wl_callback_send_done(cb, 0);
            wl_resource_destroy(cb);
        }
    }
    static void surfaceSetOpaqueRegion(wl_client *, wl_resource *, wl_resource *) {}
    static void surfaceSetInputRegion(wl_client *, wl_resource *res, wl_resource *regionRes) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->m_mutex);
        auto sit = self->m_surfaceByRes.find(res);
        if (sit == self->m_surfaceByRes.end() || !sit->second) return;
        ++sit->second->setInputRegionCount;
        sit->second->hasInputRegionSet = true;
        if (!regionRes) {
            // Wayland spec: NULL region means infinite input region (NOT empty!)
            sit->second->lastInputRegionEmpty = false;
            return;
        }
        auto rit = self->m_regionByRes.find(regionRes);
        sit->second->lastInputRegionEmpty =
            (rit != self->m_regionByRes.end() && rit->second && rit->second->isEmpty());
    }
    static void surfaceCommit(wl_client *, wl_resource *res) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->m_mutex);
        auto sit = self->m_surfaceByRes.find(res);
        if (sit != self->m_surfaceByRes.end() && sit->second) {
            ++sit->second->commitCount;
        }
    }
    static void surfaceSetBufferTransform(wl_client *, wl_resource *, int32_t) {}
    static void surfaceSetBufferScale(wl_client *, wl_resource *, int32_t) {}
    static void surfaceDamageBuffer(wl_client *, wl_resource *, int32_t, int32_t, int32_t, int32_t) {}
    static void surfaceOffset(wl_client *, wl_resource *, int32_t, int32_t) {}

    // --- wl_compositor ---
    static void compositorCreateSurface(wl_client *c, wl_resource *res, uint32_t id) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        wl_resource *surf = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(res), id);
        if (!surf) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct wl_surface_interface kSurfImpl = {
            &MockWaylandCompositor::surfaceDestroy,
            &MockWaylandCompositor::surfaceAttach,
            &MockWaylandCompositor::surfaceDamage,
            &MockWaylandCompositor::surfaceFrame,
            &MockWaylandCompositor::surfaceSetOpaqueRegion,
            &MockWaylandCompositor::surfaceSetInputRegion,
            &MockWaylandCompositor::surfaceCommit,
            &MockWaylandCompositor::surfaceSetBufferTransform,
            &MockWaylandCompositor::surfaceSetBufferScale,
            &MockWaylandCompositor::surfaceDamageBuffer,
#ifdef WL_SURFACE_OFFSET_SINCE_VERSION
            &MockWaylandCompositor::surfaceOffset,
#endif
        };
        {
            std::lock_guard<std::mutex> lock(self->m_mutex);
            auto st = std::make_unique<SurfaceState>();
            st->res = surf;
            st->id = id;
            self->m_surfaceByRes[surf] = st.get();
            self->m_surfaces.push_back(std::move(st));
        }
        wl_resource_set_implementation(surf, &kSurfImpl, self, nullptr);
    }

    static void compositorCreateRegion(wl_client *c, wl_resource *res, uint32_t id) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        wl_resource *reg = wl_resource_create(c, &wl_region_interface, 1, id);
        if (!reg) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct wl_region_interface kRegImpl = {
            &MockWaylandCompositor::regionDestroy,
            &MockWaylandCompositor::regionAdd,
            &MockWaylandCompositor::regionSubtract,
        };
        {
            std::lock_guard<std::mutex> lock(self->m_mutex);
            auto st = std::make_unique<RegionState>();
            st->res = reg;
            self->m_regionByRes[reg] = st.get();
            self->m_regions.push_back(std::move(st));
        }
        wl_resource_set_implementation(reg, &kRegImpl, self, &MockWaylandCompositor::onRegionResourceDestroy);
    }

    static void onCompositorBind(wl_client *c, void *data, uint32_t version, uint32_t id) {
        wl_resource *res = wl_resource_create(c, &wl_compositor_interface, static_cast<int>(std::min<uint32_t>(version, 4)), id);
        if (!res) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct wl_compositor_interface kCompImpl = {
            &MockWaylandCompositor::compositorCreateSurface,
            &MockWaylandCompositor::compositorCreateRegion,
        };
        wl_resource_set_implementation(res, &kCompImpl, data, nullptr);
    }

    // --- wl_subsurface & wl_subcompositor ---
    static void subsurfaceDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
    static void subsurfaceSetPosition(wl_client *, wl_resource *res, int32_t x, int32_t y) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->m_mutex);
        auto it = self->m_subsurfaceByRes.find(res);
        if (it != self->m_subsurfaceByRes.end() && it->second) {
            it->second->posX = x;
            it->second->posY = y;
            ++it->second->setPositionCount;
        }
    }
    static void subsurfacePlaceAbove(wl_client *, wl_resource *, wl_resource *) {}
    static void subsurfacePlaceBelow(wl_client *, wl_resource *res, wl_resource *sibling) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->m_mutex);
        auto it = self->m_subsurfaceByRes.find(res);
        if (it != self->m_subsurfaceByRes.end() && it->second) {
            it->second->placeBelowSibling = sibling;
            ++it->second->placeBelowCount;
        }
    }
    static void subsurfaceSetSync(wl_client *, wl_resource *res) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->m_mutex);
        auto it = self->m_subsurfaceByRes.find(res);
        if (it != self->m_subsurfaceByRes.end() && it->second) {
            it->second->isSync = true;
            ++it->second->syncCalls;
        }
    }
    static void subsurfaceSetDesync(wl_client *, wl_resource *res) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->m_mutex);
        auto it = self->m_subsurfaceByRes.find(res);
        if (it != self->m_subsurfaceByRes.end() && it->second) {
            it->second->isSync = false;
            ++it->second->desyncCalls;
        }
    }
    static void onSubsurfaceResourceDestroy(wl_resource *res) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->m_mutex);
        auto it = self->m_subsurfaceByRes.find(res);
        if (it != self->m_subsurfaceByRes.end() && it->second) {
            it->second->destroyed = true;
        }
        self->m_subsurfaceByRes.erase(res);
    }

    static void subcompositorDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
    static void subcompositorGetSubsurface(wl_client *c, wl_resource *res, uint32_t id,
                                           wl_resource *surfaceRes, wl_resource *parentRes) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        wl_resource *sub = wl_resource_create(c, &wl_subsurface_interface, 1, id);
        if (!sub) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct wl_subsurface_interface kSubImpl = {
            &MockWaylandCompositor::subsurfaceDestroy,
            &MockWaylandCompositor::subsurfaceSetPosition,
            &MockWaylandCompositor::subsurfacePlaceAbove,
            &MockWaylandCompositor::subsurfacePlaceBelow,
            &MockWaylandCompositor::subsurfaceSetSync,
            &MockWaylandCompositor::subsurfaceSetDesync,
        };
        {
            std::lock_guard<std::mutex> lock(self->m_mutex);
            auto st = std::make_unique<SubsurfaceState>();
            st->res = sub;
            st->surfaceRes = surfaceRes;
            st->parentRes = parentRes;
            self->m_subsurfaceByRes[sub] = st.get();
            self->m_subsurfaces.push_back(std::move(st));
        }
        wl_resource_set_implementation(sub, &kSubImpl, self, &MockWaylandCompositor::onSubsurfaceResourceDestroy);
    }

    static void onSubcompositorBind(wl_client *c, void *data, uint32_t, uint32_t id) {
        wl_resource *res = wl_resource_create(c, &wl_subcompositor_interface, 1, id);
        if (!res) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct wl_subcompositor_interface kSubcompImpl = {
            &MockWaylandCompositor::subcompositorDestroy,
            &MockWaylandCompositor::subcompositorGetSubsurface,
        };
        wl_resource_set_implementation(res, &kSubcompImpl, data, nullptr);
    }

    // --- wl_shm (verifies SCM_RIGHTS + MSG_CMSG_CLOEXEC FD forwarding) ---
    static void shmPoolCreateBuffer(wl_client *c, wl_resource *, uint32_t id,
                                    int32_t, int32_t, int32_t, int32_t, uint32_t) {
        wl_resource *buf = wl_resource_create(c, &wl_buffer_interface, 1, id);
        if (buf) {
            static const struct wl_buffer_interface kBufImpl = {
                [](wl_client *, wl_resource *r) { wl_resource_destroy(r); },
            };
            wl_resource_set_implementation(buf, &kBufImpl, nullptr, nullptr);
        }
    }
    static void shmPoolDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
    static void shmPoolResize(wl_client *, wl_resource *, int32_t) {}

    static void shmCreatePool(wl_client *c, wl_resource *res, uint32_t id, int32_t fd, int32_t) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (fd >= 0) {
            const int flags = ::fcntl(fd, F_GETFD);
            const bool cloexec = (flags >= 0 && (flags & FD_CLOEXEC) != 0);
            ::close(fd);
            if (self) {
                std::lock_guard<std::mutex> lock(self->m_mutex);
                ++self->m_shmPoolsCreated;
                if (!cloexec) {
                    self->m_allReceivedShmFdsCloexec = false;
                }
            }
        }
        wl_resource *pool = wl_resource_create(c, &wl_shm_pool_interface, 1, id);
        if (!pool) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct wl_shm_pool_interface kPoolImpl = {
            &MockWaylandCompositor::shmPoolCreateBuffer,
            &MockWaylandCompositor::shmPoolDestroy,
            &MockWaylandCompositor::shmPoolResize,
        };
        wl_resource_set_implementation(pool, &kPoolImpl, nullptr, nullptr);
    }

    static void onShmBind(wl_client *c, void *data, uint32_t, uint32_t id) {
        wl_resource *res = wl_resource_create(c, &wl_shm_interface, 1, id);
        if (!res) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct wl_shm_interface kShmImpl = []() {
            struct wl_shm_interface impl{};
            impl.create_pool = &MockWaylandCompositor::shmCreatePool;
            return impl;
        }();
        wl_resource_set_implementation(res, &kShmImpl, data, nullptr);
        wl_shm_send_format(res, WL_SHM_FORMAT_ARGB8888);
        wl_shm_send_format(res, WL_SHM_FORMAT_XRGB8888);
    }

    // --- wp_viewporter ---
#ifdef LUMA_HAS_WL_VIEWPORTER
    static void viewportDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
    static void viewportSetSource(wl_client *, wl_resource *, wl_fixed_t, wl_fixed_t, wl_fixed_t, wl_fixed_t) {}
    static void viewportSetDestination(wl_client *, wl_resource *res, int32_t width, int32_t height) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->m_mutex);
        auto it = self->m_viewportByRes.find(res);
        if (it != self->m_viewportByRes.end() && it->second) {
            it->second->dstWidth = width;
            it->second->dstHeight = height;
            ++it->second->setDestinationCount;
        }
    }
    static void onViewportResourceDestroy(wl_resource *res) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->m_mutex);
        self->m_viewportByRes.erase(res);
    }
    static void viewporterDestroy(wl_client *, wl_resource *res) { wl_resource_destroy(res); }
    static void viewporterGetViewport(wl_client *c, wl_resource *res, uint32_t id, wl_resource *surfaceRes) {
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        wl_resource *vp = wl_resource_create(c, &wp_viewport_interface, 1, id);
        if (!vp) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct wp_viewport_interface kVpImpl = {
            &MockWaylandCompositor::viewportDestroy,
            &MockWaylandCompositor::viewportSetSource,
            &MockWaylandCompositor::viewportSetDestination,
        };
        {
            std::lock_guard<std::mutex> lock(self->m_mutex);
            auto st = std::make_unique<ViewportState>();
            st->res = vp;
            st->surfaceRes = surfaceRes;
            self->m_viewportByRes[vp] = st.get();
            self->m_viewports.push_back(std::move(st));
        }
        wl_resource_set_implementation(vp, &kVpImpl, self, &MockWaylandCompositor::onViewportResourceDestroy);
    }
    static void onViewporterBind(wl_client *c, void *data, uint32_t, uint32_t id) {
        wl_resource *res = wl_resource_create(c, &wp_viewporter_interface, 1, id);
        if (!res) {
            wl_client_post_no_memory(c);
            return;
        }
        static const struct wp_viewporter_interface kVprImpl = {
            &MockWaylandCompositor::viewporterDestroy,
            &MockWaylandCompositor::viewporterGetViewport,
        };
        wl_resource_set_implementation(res, &kVprImpl, data, nullptr);
    }
#endif

    // --- wp_color_manager_v1 (version-agnostic dispatcher) ---
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
    static int onColorChildRequest(const void *, void *target, uint32_t,
                                   const wl_message *msg, wl_argument *) {
        auto *res = static_cast<wl_resource *>(target);
        if (msg && msg->name && std::strcmp(msg->name, "destroy") == 0) {
            wl_resource_destroy(res);
        }
        return 0;
    }

    static int onColorMgrRequest(const void *, void *target, uint32_t,
                                 const wl_message *msg, wl_argument *args) {
        auto *res = static_cast<wl_resource *>(target);
        auto *self = static_cast<MockWaylandCompositor *>(wl_resource_get_user_data(res));
        if (!msg || !msg->name) return 0;

        if (std::strcmp(msg->name, "destroy") == 0) {
            wl_resource_destroy(res);
            return 0;
        }
        if (std::strcmp(msg->name, "get_surface") == 0) {
            const uint32_t newId = args[0].n;
            auto *surfaceRes = reinterpret_cast<wl_resource *>(args[1].o);
            if (self) {
                std::lock_guard<std::mutex> lock(self->m_mutex);
                ++self->m_colorMgrGetSurfaceCalls;
                self->m_colorMgrTargetSurfaces.push_back(surfaceRes);
            }
            wl_resource *cmSurf = wl_resource_create(
                wl_resource_get_client(res), &wp_color_management_surface_v1_interface, 1, newId);
            if (cmSurf) {
                wl_resource_set_dispatcher(cmSurf, &MockWaylandCompositor::onColorChildRequest, nullptr, self, nullptr);
            }
            return 0;
        }
        if (std::strcmp(msg->name, "get_output") == 0) {
            const uint32_t newId = args[0].n;
            wl_resource *cmOut = wl_resource_create(
                wl_resource_get_client(res), &wp_color_management_output_v1_interface, 1, newId);
            if (cmOut) {
                wl_resource_set_dispatcher(cmOut, &MockWaylandCompositor::onColorChildRequest, nullptr, self, nullptr);
            }
            return 0;
        }
        return 0;
    }

    static void onColorMgrBind(wl_client *c, void *data, uint32_t, uint32_t id) {
        wl_resource *res = wl_resource_create(c, &wp_color_manager_v1_interface, 1, id);
        if (!res) {
            wl_client_post_no_memory(c);
            return;
        }
        wl_resource_set_dispatcher(res, &MockWaylandCompositor::onColorMgrRequest, nullptr, data, nullptr);
        wp_color_manager_v1_send_supported_intent(res, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
        wp_color_manager_v1_send_supported_feature(res, WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC);
        wp_color_manager_v1_send_supported_tf_named(res, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
        wp_color_manager_v1_send_supported_primaries_named(res, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
        wp_color_manager_v1_send_done(res);
    }
#endif

    bool m_advertiseColorManagement = true;
    wl_display *m_display = nullptr;
    wl_client *m_client = nullptr;
    wl_global *m_compositorGlobal = nullptr;
    wl_global *m_subcompositorGlobal = nullptr;
    wl_global *m_shmGlobal = nullptr;
#ifdef LUMA_HAS_WL_VIEWPORTER
    wl_global *m_viewporterGlobal = nullptr;
#endif
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
    wl_global *m_colorMgrGlobal = nullptr;
#endif
    int m_wakePipe[2] = {-1, -1};
    std::atomic<bool> m_running{false};
    std::thread m_thread;

    mutable std::mutex m_mutex;
    std::vector<std::unique_ptr<SurfaceState>> m_surfaces;
    std::unordered_map<wl_resource *, SurfaceState *> m_surfaceByRes;
    std::vector<std::unique_ptr<RegionState>> m_regions;
    std::unordered_map<wl_resource *, RegionState *> m_regionByRes;
    std::vector<std::unique_ptr<SubsurfaceState>> m_subsurfaces;
    std::unordered_map<wl_resource *, SubsurfaceState *> m_subsurfaceByRes;
    std::vector<std::unique_ptr<ViewportState>> m_viewports;
    std::unordered_map<wl_resource *, ViewportState *> m_viewportByRes;
    int m_shmPoolsCreated = 0;
    bool m_allReceivedShmFdsCloexec = true;
    int m_colorMgrGetSurfaceCalls = 0;
    std::vector<wl_resource *> m_colorMgrTargetSurfaces;
};

#ifdef LUMA_HAS_WL_XDG_SHELL
// ============================================================================
// Mock mpv Wayland client connecting over WAYLAND_SOCKET to WaylandSubsurfaceMpvHost
// ============================================================================
struct MockMpvClient {
    wl_display *dpy = nullptr;
    wl_compositor *compositor = nullptr;
    wl_shm *shm = nullptr;
    xdg_wm_base *wmBase = nullptr;
    wl_surface *surface = nullptr;
    xdg_surface *xdgSurf = nullptr;
    xdg_toplevel *toplevel = nullptr;
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
    wp_color_manager_v1 *colorMgr = nullptr;
    wp_color_management_surface_v1 *colorSurf = nullptr;
#endif

    std::atomic<bool> ready{false};
    std::atomic<bool> shouldDisconnect{false};
    std::atomic<bool> autoAckConfigure{true};
    std::atomic<bool> sawColorManager{false};
    std::atomic<bool> testNonEmptyInputOverride{false};
    std::atomic<bool> testShmFdForwarding{false};
    std::atomic<bool> testColorSurfaceRequest{false};
    std::atomic<bool> requestFrameCallback{false};
    std::atomic<int> frameCallbackDoneCount{0};
    std::atomic<int> configureCount{0};
    std::atomic<int32_t> lastWidth{0};
    std::atomic<int32_t> lastHeight{0};
    std::atomic<uint32_t> lastSerial{0};
    std::thread thread;

    void start(int clientFd) {
        thread = std::thread([this, clientFd]() {
            dpy = wl_display_connect_to_fd(clientFd);
            if (!dpy) {
                ::close(clientFd);
                return;
            }
            wl_registry *reg = wl_display_get_registry(dpy);
            static const wl_registry_listener kRegListener = {
                [](void *data, wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
                    auto *self = static_cast<MockMpvClient *>(data);
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0 && !self->compositor) {
                        self->compositor = static_cast<wl_compositor *>(
                            wl_registry_bind(r, name, &wl_compositor_interface, std::min<uint32_t>(ver, 4)));
                    } else if (std::strcmp(iface, wl_shm_interface.name) == 0 && !self->shm) {
                        self->shm = static_cast<wl_shm *>(
                            wl_registry_bind(r, name, &wl_shm_interface, 1));
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0 && !self->wmBase) {
                        self->wmBase = static_cast<xdg_wm_base *>(
                            wl_registry_bind(r, name, &xdg_wm_base_interface, std::min<uint32_t>(ver, 3)));
                    }
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
                    else if (std::strcmp(iface, wp_color_manager_v1_interface.name) == 0 && !self->colorMgr) {
                        self->sawColorManager.store(true);
                        self->colorMgr = static_cast<wp_color_manager_v1 *>(
                            wl_registry_bind(r, name, &wp_color_manager_v1_interface, 1));
                    }
#endif
                },
                [](void *, wl_registry *, uint32_t) {},
            };
            wl_registry_add_listener(reg, &kRegListener, this);
            wl_display_roundtrip(dpy);

            if (compositor && wmBase) {
                static const xdg_wm_base_listener kWmListener = {
                    [](void *, xdg_wm_base *wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); },
                };
                xdg_wm_base_add_listener(wmBase, &kWmListener, this);

                surface = wl_compositor_create_surface(compositor);
                xdgSurf = xdg_wm_base_get_xdg_surface(wmBase, surface);
                static const xdg_surface_listener kXdgSurfListener = {
                    [](void *data, xdg_surface *xs, uint32_t serial) {
                        auto *self = static_cast<MockMpvClient *>(data);
                        self->lastSerial.store(serial);
                        self->configureCount.fetch_add(1);
                        if (self->autoAckConfigure.load()) {
                            xdg_surface_ack_configure(xs, serial);
                            wl_surface_commit(self->surface);
                            if (self->dpy) wl_display_flush(self->dpy);
                        }
                    },
                };
                xdg_surface_add_listener(xdgSurf, &kXdgSurfListener, this);

                toplevel = xdg_surface_get_toplevel(xdgSurf);
                static const xdg_toplevel_listener kToplevelListener = {
                    [](void *data, xdg_toplevel *, int32_t w, int32_t h, wl_array *) {
                        auto *self = static_cast<MockMpvClient *>(data);
                        self->lastWidth.store(w);
                        self->lastHeight.store(h);
                    },
                    [](void *, xdg_toplevel *) {},
#ifdef XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION
                    [](void *, xdg_toplevel *, int32_t, int32_t) {},
#endif
#ifdef XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION
                    [](void *, xdg_toplevel *, wl_array *) {},
#endif
                };
                xdg_toplevel_add_listener(toplevel, &kToplevelListener, this);
                wl_display_roundtrip(dpy);

                if (testNonEmptyInputOverride.load()) {
                    // Attempt to set a non-empty input region on mpv's subsurface;
                    // WaylandSubsurfaceMpvHost MUST override this with an empty wl_region!
                    wl_region *nonEmpty = wl_compositor_create_region(compositor);
                    wl_region_add(nonEmpty, 0, 0, 1280, 720);
                    wl_surface_set_input_region(surface, nonEmpty);
                    wl_region_destroy(nonEmpty);
                    wl_surface_commit(surface);
                    wl_display_roundtrip(dpy);
                }

                if (testShmFdForwarding.load() && shm) {
                    int pipeFds[2] = {-1, -1};
                    if (::pipe2(pipeFds, O_CLOEXEC) == 0) {
                        wl_shm_pool *pool = wl_shm_create_pool(shm, pipeFds[0], 4096);
                        ::close(pipeFds[0]);
                        ::close(pipeFds[1]);
                        if (pool) {
                            wl_display_roundtrip(dpy);
                            wl_shm_pool_destroy(pool);
                        }
                    }
                }

#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
                if (testColorSurfaceRequest.load() && colorMgr && surface) {
                    colorSurf = wp_color_manager_v1_get_surface(colorMgr, surface);
                    wl_display_roundtrip(dpy);
                }
#endif

                ready.store(true);

                while (!shouldDisconnect.load()) {
                    if (requestFrameCallback.exchange(false) && surface) {
                        wl_callback *cb = wl_surface_frame(surface);
                        static const wl_callback_listener kCbListener = {
                            [](void *data, wl_callback *c, uint32_t) {
                                auto *self = static_cast<MockMpvClient *>(data);
                                self->frameCallbackDoneCount.fetch_add(1);
                                wl_callback_destroy(c);
                            },
                        };
                        if (cb) {
                            wl_callback_add_listener(cb, &kCbListener, this);
                            wl_surface_commit(surface);
                            wl_display_flush(dpy);
                        }
                    }
                    wl_display_flush(dpy);
                    wl_display_dispatch_pending(dpy);
                    if (wl_display_prepare_read(dpy) == 0) {
                        struct pollfd pfd{};
                        pfd.fd = wl_display_get_fd(dpy);
                        pfd.events = POLLIN;
                        if (::poll(&pfd, 1, 5) > 0) {
                            wl_display_read_events(dpy);
                            wl_display_dispatch_pending(dpy);
                        } else {
                            wl_display_cancel_read(dpy);
                        }
                    }
                }
            }

#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
            if (colorSurf) wp_color_management_surface_v1_destroy(colorSurf);
            if (colorMgr) wp_color_manager_v1_destroy(colorMgr);
#endif
            if (toplevel) xdg_toplevel_destroy(toplevel);
            if (xdgSurf) xdg_surface_destroy(xdgSurf);
            if (surface) wl_surface_destroy(surface);
            if (wmBase) xdg_wm_base_destroy(wmBase);
            if (shm) wl_shm_destroy(shm);
            if (compositor) wl_compositor_destroy(compositor);
            wl_registry_destroy(reg);
            wl_display_flush(dpy);
            wl_display_disconnect(dpy);
            dpy = nullptr;
        });
    }

    void stop() {
        shouldDisconnect.store(true);
        if (thread.joinable()) {
            thread.join();
        }
    }
};

struct HostHarness {
    MockWaylandCompositor compositor;
    wl_display *hostDisplay = nullptr;
    std::unique_ptr<WaylandDisplayAdapter> tmpAdapter;
    wl_surface *qtParentSurface = nullptr;
    std::unique_ptr<WaylandDisplayAdapter> hostAdapter;

    explicit HostHarness(bool advertiseColorManagement)
        : compositor(advertiseColorManagement) {}

    bool init() {
        const int hostFd = compositor.start();
        if (hostFd < 0) {
            return false;
        }
        hostDisplay = wl_display_connect_to_fd(hostFd);
        if (!hostDisplay) {
            ::close(hostFd);
            return false;
        }
        tmpAdapter = std::make_unique<WaylandDisplayAdapter>();
        if (!tmpAdapter->connectExternalDisplay(hostDisplay, nullptr)
            || !pumpQtUntil([this]() { return tmpAdapter->isInitialSyncComplete(); })
            || !tmpAdapter->compositor()
            || !tmpAdapter->subcompositor()) {
            return false;
        }
        qtParentSurface = wl_compositor_create_surface(tmpAdapter->compositor());
        wl_display_roundtrip(hostDisplay);
        if (!qtParentSurface) {
            return false;
        }
        hostAdapter = std::make_unique<WaylandDisplayAdapter>();
        if (!hostAdapter->connectExternalDisplay(hostDisplay, qtParentSurface)
            || !pumpQtUntil([this]() { return hostAdapter->isInitialSyncComplete(); })) {
            return false;
        }
        return true;
    }

    ~HostHarness() {
        hostAdapter.reset();
        if (qtParentSurface) {
            wl_surface_destroy(qtParentSurface);
            qtParentSurface = nullptr;
        }
        tmpAdapter.reset();
        if (hostDisplay) {
            wl_display_flush(hostDisplay);
            wl_display_disconnect(hostDisplay);
            hostDisplay = nullptr;
        }
        compositor.stop();
    }
};

// ============================================================================
// Test 1: Subsurface creation, place_below(parent), and empty wl_region pass-through
// ============================================================================
void testSubsurfaceAttachmentPlaceBelowAndEmptyInputRegion() {
    HostHarness harness(/*advertiseColorManagement=*/true);
    expect(harness.init(),
           "MockWaylandCompositor starts in-process and WaylandDisplayAdapter binds wl_compositor/wl_subcompositor with Qt parent wl_surface");
    if (!harness.hostAdapter) return;
    expect(harness.hostAdapter->parentSurface() == harness.qtParentSurface,
           "WaylandDisplayAdapter exposes Qt parent wl_surface");

    WaylandSubsurfaceMpvHost host(harness.hostAdapter.get());
    host.setResizeDebounceMs(10);
    expect(host.start() && host.isServerRunning(),
           "WaylandSubsurfaceMpvHost starts private wl_display server against mock compositor");

    const int clientFd = host.takeClientSocketFd();
    expect(clientFd >= 0, "WaylandSubsurfaceMpvHost provides valid WAYLAND_SOCKET client FD");

    MockMpvClient mpvClient;
    mpvClient.testNonEmptyInputOverride.store(true);
    mpvClient.start(clientFd);

    expect(pumpQtUntil([&]() { return mpvClient.ready.load() && host.isSubsurfaceAttached(); }),
           "Mock mpv client connects, binds xdg_wm_base, and attaches child subsurface");
    wl_display_roundtrip(harness.hostDisplay);

    const auto snap = harness.compositor.snapshot();
    expect(snap.surfaceCount >= 2,
           "Mock compositor observed both Qt parent wl_surface and mpv child wl_surface");
    expect(snap.anySubsurfaceAttached,
           "Mock compositor received wl_subcompositor.get_subsurface for child surface");
    expect(snap.anySubsurfacePlacedBelowParent && host.isPlacedBelowParent(),
           "WaylandSubsurfaceMpvHost calls wl_subsurface.place_below relative to Qt parent surface");
    expect(snap.childHasEmptyInputRegion && host.hasEmptyInputRegion(),
           "Child subsurface keeps an empty wl_region input mask for Qt Quick pass-through even after client set_input_region");
    expect(snap.childSetInputRegionCount >= 2,
           "Host enforced empty input region both on attach and when client attempted non-empty input region");

    mpvClient.stop();
    host.teardown();
}

// ============================================================================
// Test 2: WAYLAND_SOCKET / SCM_RIGHTS FD hygiene, SOCK_CLOEXEC, MSG_CMSG_CLOEXEC
// ============================================================================
void testSocketCloexecScmRightsAndFdHygiene() {
    // 2a. Direct SCM_RIGHTS + SOCK_CLOEXEC + MSG_CMSG_CLOEXEC verification
    {
        const int beforeDirectFds = countOpenFds();
        int sp[2] = {-1, -1};
        expect(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) == 0,
               "Direct socketpair(SOCK_CLOEXEC) succeeds");
        expect((::fcntl(sp[0], F_GETFD) & FD_CLOEXEC) != 0 && (::fcntl(sp[1], F_GETFD) & FD_CLOEXEC) != 0,
               "Both ends of SOCK_CLOEXEC socketpair have FD_CLOEXEC set");

        int payloadPipe[2] = {-1, -1};
        expect(::pipe2(payloadPipe, O_CLOEXEC) == 0, "Pipe for SCM_RIGHTS payload created with O_CLOEXEC");

        char sendByte = 'X';
        struct iovec iov{&sendByte, 1};
        union {
            char buf[CMSG_SPACE(sizeof(int))];
            struct cmsghdr align;
        } cmsgBuf{};
        struct msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cmsgBuf.buf;
        msg.msg_controllen = sizeof(cmsgBuf.buf);
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), &payloadPipe[0], sizeof(int));

        expect(::sendmsg(sp[0], &msg, MSG_NOSIGNAL) == 1, "SCM_RIGHTS sendmsg succeeds");
        ::close(payloadPipe[0]);
        ::close(payloadPipe[1]);

        char recvByte = 0;
        struct iovec riov{&recvByte, 1};
        union {
            char buf[CMSG_SPACE(sizeof(int))];
            struct cmsghdr align;
        } rcmsgBuf{};
        struct msghdr rmsg{};
        rmsg.msg_iov = &riov;
        rmsg.msg_iovlen = 1;
        rmsg.msg_control = rcmsgBuf.buf;
        rmsg.msg_controllen = sizeof(rcmsgBuf.buf);

        expect(::recvmsg(sp[1], &rmsg, MSG_CMSG_CLOEXEC) == 1,
               "SCM_RIGHTS recvmsg(MSG_CMSG_CLOEXEC) succeeds");
        int receivedFd = -1;
        for (struct cmsghdr *rc = CMSG_FIRSTHDR(&rmsg); rc; rc = CMSG_NXTHDR(&rmsg, rc)) {
            if (rc->cmsg_level == SOL_SOCKET && rc->cmsg_type == SCM_RIGHTS) {
                std::memcpy(&receivedFd, CMSG_DATA(rc), sizeof(int));
            }
        }
        expect(receivedFd >= 0 && (::fcntl(receivedFd, F_GETFD) & FD_CLOEXEC) != 0,
               "Received SCM_RIGHTS FD has FD_CLOEXEC set via MSG_CMSG_CLOEXEC");
        if (receivedFd >= 0) ::close(receivedFd);
        ::close(sp[0]);
        ::close(sp[1]);

        expect(countOpenFds() == beforeDirectFds,
               "Direct SCM_RIGHTS send/receive leaves /proc/self/fd count unchanged");
    }

    // 2b. Repeated WAYLAND_SOCKET + SCM_RIGHTS (wl_shm.create_pool) forwarding cycles through WaylandSubsurfaceMpvHost
    HostHarness harness(/*advertiseColorManagement=*/true);
    expect(harness.init(), "MockWaylandCompositor starts for FD hygiene cycles");
    if (!harness.hostAdapter) return;

    WaylandSubsurfaceMpvHost host(harness.hostAdapter.get());

    // Warm up one cycle so lazy allocator/Qt FDs are established before measuring invariance
    {
        host.start();
        const int fd = host.takeClientSocketFd();
        if (fd >= 0) ::close(fd);
        host.teardown();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    const int baselineFds = countOpenFds();

    constexpr int kCycles = 6;
    bool allClientFdsCloexec = true;
    for (int i = 0; i < kCycles; ++i) {
        expect(host.start(), "WaylandSubsurfaceMpvHost starts cleanly in FD hygiene cycle");
        const int clientFd = host.takeClientSocketFd();
        if (clientFd < 0 || (::fcntl(clientFd, F_GETFD) & FD_CLOEXEC) == 0) {
            allClientFdsCloexec = false;
        }
        MockMpvClient mpvClient;
        mpvClient.testShmFdForwarding.store(true);
        mpvClient.start(clientFd);
        pumpQtUntil([&]() { return mpvClient.ready.load(); }, 2000);
        wl_display_roundtrip(harness.hostDisplay);
        mpvClient.stop();
        pumpQtUntil([&]() { return !host.isReady(); }, 1000);
        host.teardown();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }

    const auto snap = harness.compositor.snapshot();
    expect(allClientFdsCloexec,
           "Every WAYLAND_SOCKET client FD across repeated cycles has FD_CLOEXEC (SOCK_CLOEXEC) set");
    expect(snap.shmPoolsCreated >= kCycles,
           "Mock compositor received forwarded wl_shm.create_pool SCM_RIGHTS FDs across all cycles");
    expect(snap.allReceivedShmFdsCloexec,
           "Every forwarded SCM_RIGHTS FD received by mock compositor had FD_CLOEXEC (MSG_CMSG_CLOEXEC) set");

    const int afterFds = countOpenFds();
    expect(afterFds == baselineFds,
           "Repeated WAYLAND_SOCKET + SCM_RIGHTS forwarding cycles leave /proc/self/fd count unchanged");
    if (afterFds != baselineFds) {
        std::cerr << "  FD delta: baseline=" << baselineFds << " after=" << afterFds << std::endl;
    }
}

// ============================================================================
// Test 3: Rapid paused resize bursts (sync/desync, final geometry, fallback)
// ============================================================================
void testRapidPausedResizeBursts() {
    HostHarness harness(/*advertiseColorManagement=*/true);
    expect(harness.init(), "MockWaylandCompositor starts for rapid paused resize test");
    if (!harness.hostAdapter) return;

    WaylandSubsurfaceMpvHost host(harness.hostAdapter.get());
    host.setResizeDebounceMs(12);
    expect(host.start(), "WaylandSubsurfaceMpvHost starts for rapid paused resize test");

    const int clientFd = host.takeClientSocketFd();
    MockMpvClient mpvClient;
    mpvClient.start(clientFd);
    expect(pumpQtUntil([&]() { return mpvClient.ready.load() && host.isSubsurfaceAttached(); }),
           "Subsurface attached before rapid paused resize burst");

    const int beforeConfigures = mpvClient.configureCount.load();
    const int beforeSyncCount = host.completedSyncResizeCount();

    // Burst 24 rapid paused resize updates with varying positions and fractional DPRs
    for (int i = 0; i < 24; ++i) {
        const double x = static_cast<double>((i % 4) * 10);
        const double y = static_cast<double>((i % 3) * 8);
        const double w = 800.0 + static_cast<double>(i * 32);
        const double h = 450.0 + static_cast<double>(i * 18);
        const double dpr = (i % 2 == 0) ? 1.25 : 1.5;
        host.setViewportGeometry(QRectF(x, y, w, h), dpr);
    }
    // Final target geometry
    host.setViewportGeometry(QRectF(24.0, 16.0, 1600.0, 900.0), 1.5);
    expect(host.isSyncResizeActive(),
           "Rapid paused resize burst enters synchronized subsurface resize mode");
    expect(host.stats().surfacePixelSize == QSize(2400, 1350),
           "Physical-pixel surface size immediately reflects final burst geometry (1600x900 @ 1.5x)");

    expect(pumpQtUntil([&]() {
               return mpvClient.configureCount.load() > beforeConfigures
                      && mpvClient.lastWidth.load() == 1600
                      && mpvClient.lastHeight.load() == 900
                      && !host.isSyncResizeActive();
           }, 2500),
           "Rapid paused resize burst settles to final 1600x900 configure and exits sync mode without deadlock");
    wl_display_roundtrip(harness.hostDisplay);

    const auto snap = harness.compositor.snapshot();
    expect(snap.syncCalls >= 1 && snap.desyncCalls >= 2 && !snap.currentSubsurfaceSync,
           "Mock compositor observed wl_subsurface.set_sync followed by wl_subsurface.set_desync");
    expect(snap.lastSubsurfaceX == 24 && snap.lastSubsurfaceY == 16,
           "Mock compositor observed final wl_subsurface.set_position(24, 16) with no stale offset");
#ifdef LUMA_HAS_WL_VIEWPORTER
    expect(snap.lastViewportW == 1600 && snap.lastViewportH == 900,
           "Mock compositor observed final wp_viewport.set_destination(1600, 900) with no stale dimensions");
#endif
    expect(host.completedSyncResizeCount() > beforeSyncCount,
           "WaylandSubsurfaceMpvHost increments completedSyncResizeCount after burst settles");
    expect(host.currentLogicalSize() == QSize(1600, 900),
           "WaylandSubsurfaceMpvHost reports exact final logical viewport size");

    // Stalled paused client test: disable ack_configure and verify sync fallback timer prevents deadlock
    mpvClient.autoAckConfigure.store(false);
    host.setViewportGeometry(QRectF(0.0, 0.0, 1280.0, 720.0), 1.0);
    expect(host.isSyncResizeActive(),
           "Stalled-client resize enters sync resize mode");
    expect(pumpQtUntil([&]() { return !host.isSyncResizeActive(); }, 1000),
           "Sync resize fallback timer exits sync mode cleanly even if paused client does not ack");

    mpvClient.stop();
    host.teardown();
}

// ============================================================================
// Test 4: wp_color_management_v1 protocol forwarding (advertised vs absent)
// ============================================================================
void testColorManagementForwarding() {
#ifdef LUMA_HAS_WL_COLOR_MANAGEMENT
    // 4a. Advertised by mock compositor -> forwarded to child client, child surface only
    {
        HostHarness harness(/*advertiseColorManagement=*/true);
        expect(harness.init(), "MockWaylandCompositor (CM advertised) starts");
        if (!harness.hostAdapter) return;

        expect(harness.hostAdapter->waylandCapabilities().hasColorManagement,
               "WaylandDisplayAdapter detects advertised wp_color_manager_v1 global");

        WaylandSubsurfaceMpvHost host(harness.hostAdapter.get());
        expect(host.start(), "WaylandSubsurfaceMpvHost starts with CM-capable mock compositor");
        expect(pumpQtUntil([&]() { return host.isHostGlobalsReady(); }),
               "WaylandSubsurfaceMpvHost finishes async host global enumeration");
        expect(host.isColorManagementForwarded()
                   && host.forwardedGlobalNames().contains(QStringLiteral("wp_color_manager_v1")),
               "WaylandSubsurfaceMpvHost forwards wp_color_manager_v1 when advertised by compositor");

        const int clientFd = host.takeClientSocketFd();
        MockMpvClient mpvClient;
        mpvClient.testColorSurfaceRequest.store(true);
        mpvClient.start(clientFd);

        expect(pumpQtUntil([&]() { return mpvClient.ready.load() && mpvClient.sawColorManager.load(); }),
               "Mock mpv client discovers and binds forwarded wp_color_manager_v1 global");
        wl_display_roundtrip(harness.hostDisplay);

        const auto snap = harness.compositor.snapshot();
        expect(snap.colorMgrGetSurfaceCalls >= 1 && snap.colorMgrCalledOnChildSurface,
               "wp_color_manager_v1.get_surface forwarded to mock compositor for mpv child wl_surface");
        expect(!snap.colorMgrCalledOnParentSurface,
               "wp_color_manager_v1.get_surface NEVER called on Qt parent wl_surface");

        mpvClient.stop();
        host.teardown();
    }

    // 4b. NOT advertised by mock compositor -> NOT forwarded (global-driven, zero XDG_CURRENT_DESKTOP branching)
    {
        HostHarness harness(/*advertiseColorManagement=*/false);
        expect(harness.init(), "MockWaylandCompositor (no CM) starts");
        if (!harness.hostAdapter) return;

        expect(!harness.hostAdapter->waylandCapabilities().hasColorManagement,
               "WaylandDisplayAdapter reports hasColorManagement=false when wp_color_manager_v1 is absent");

        WaylandSubsurfaceMpvHost host(harness.hostAdapter.get());
        expect(host.start(), "WaylandSubsurfaceMpvHost starts without wp_color_manager_v1");
        expect(pumpQtUntil([&]() { return host.isHostGlobalsReady(); }),
               "WaylandSubsurfaceMpvHost finishes async host global enumeration without CM");
        expect(!host.isColorManagementForwarded()
                   && !host.forwardedGlobalNames().contains(QStringLiteral("wp_color_manager_v1")),
               "WaylandSubsurfaceMpvHost does not forward wp_color_manager_v1 when compositor omits it");

        const int clientFd = host.takeClientSocketFd();
        MockMpvClient mpvClient;
        mpvClient.start(clientFd);
        expect(pumpQtUntil([&]() { return mpvClient.ready.load(); }),
               "Mock mpv client connects cleanly when wp_color_manager_v1 is not advertised");
        expect(!mpvClient.sawColorManager.load(),
               "Mock mpv client does not see wp_color_manager_v1 when omitted by host compositor");

        mpvClient.stop();
        host.teardown();
    }
#else
    std::cout << "[INFO] Built without color-management-v1.xml; skipping wp_color_management_v1 forwarding assertions"
              << std::endl;
#endif
}

// ============================================================================
// Test 5: Single viewport geometry owner (no full-window resize overwrite) +
//         parent window visibility & destruction teardown hooks
// ============================================================================
void testSingleViewportOwnerAndWindowLifecycleHooks() {
    HostHarness harness(/*advertiseColorManagement=*/true);
    expect(harness.init(), "MockWaylandCompositor starts for single geometry owner test");
    if (!harness.hostAdapter) return;

    QQuickWindow parentWindow;
    parentWindow.resize(1600, 900);
    parentWindow.show();
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    harness.hostAdapter->attachWindow(&parentWindow);

    WaylandSubsurfaceMpvHost host(harness.hostAdapter.get());
    host.setResizeDebounceMs(10);
    expect(host.start() && host.isServerRunning(),
           "WaylandSubsurfaceMpvHost starts with attached QQuickWindow");

    const int clientFd = host.takeClientSocketFd();
    MockMpvClient mpvClient;
    mpvClient.start(clientFd);
    expect(pumpQtUntil([&]() { return mpvClient.ready.load() && host.isSubsurfaceAttached(); }),
           "Mock mpv client attaches subsurface with attached QQuickWindow");

    // Apply inset viewport hole rect (smaller than 1600x900 full window)
    host.setViewportGeometry(QRectF(240.0, 60.0, 1120.0, 630.0), 1.25);
    expect(pumpQtUntil([&]() {
               return mpvClient.lastWidth.load() == 1120
                      && mpvClient.lastHeight.load() == 630
                      && !host.isSyncResizeActive();
           }),
           "Inset viewport hole rect (1120x630) configures and settles cleanly");

    int statsSignalsOnWindowResize = 0;
    const QMetaObject::Connection statsConn = QObject::connect(
        &host, &WaylandSubsurfaceMpvHost::statsChanged, &host, [&]() { ++statsSignalsOnWindowResize; });
    const int configuresBeforeWindowResize = mpvClient.configureCount.load();

    // Resizing the parent QQuickWindow must NOT overwrite subsurface geometry with full-window dimensions
    parentWindow.resize(1920, 1080);
    for (int i = 0; i < 10; ++i) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    expect(host.currentLogicalSize() == QSize(1120, 630),
           "Parent QQuickWindow resize does not overwrite subsurface geometry with full-window size");
    expect(!host.isSyncResizeActive(),
           "Parent QQuickWindow resize alone does not enter synchronized resize mode");
    expect(statsSignalsOnWindowResize == 0,
           "Parent QQuickWindow resize alone emits zero extra statsChanged signals");
    expect(mpvClient.configureCount.load() == configuresBeforeWindowResize,
           "Parent QQuickWindow resize alone sends zero competing xdg_toplevel configures");
    QObject::disconnect(statsConn);

    // Viewport controller subsequently pushes the updated inset hole rect
    host.setViewportGeometry(QRectF(240.0, 60.0, 1440.0, 810.0), 1.25);
    expect(pumpQtUntil([&]() {
               return mpvClient.lastWidth.load() == 1440
                      && mpvClient.lastHeight.load() == 810
                      && !host.isSyncResizeActive();
           }),
           "Subsequent viewport hole rect update (1440x810) applies cleanly");

    // Parent window visibility hook must still trigger clean subsurface teardown
    bool hideSurfaceLost = false;
    QObject::connect(&host, &WaylandSubsurfaceMpvHost::surfaceLost, &host,
                     [&](const QString &) { hideSurfaceLost = true; });
    parentWindow.hide();
    expect(pumpQtUntil([&]() { return hideSurfaceLost && !host.isServerRunning() && !host.isReady(); }),
           "Hiding parent QQuickWindow still triggers clean subsurface teardown and surfaceLost");
    host.disconnect();
    mpvClient.stop();

    // Parent window destruction hook must still trigger clean subsurface teardown
    {
        auto *ephemeralWin = new QQuickWindow();
        ephemeralWin->resize(1280, 720);
        ephemeralWin->show();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        harness.hostAdapter->attachWindow(ephemeralWin);
        host.setDisplayAdapter(harness.hostAdapter.get());

        bool destroySurfaceLost = false;
        QObject::connect(&host, &WaylandSubsurfaceMpvHost::surfaceLost, &host,
                         [&](const QString &) { destroySurfaceLost = true; });
        expect(host.start() && host.isServerRunning(),
               "WaylandSubsurfaceMpvHost restarts with ephemeral QQuickWindow");
        delete ephemeralWin;
        expect(pumpQtUntil([&]() { return destroySurfaceLost && !host.isServerRunning() && !host.isReady(); }),
               "Destroying parent QQuickWindow triggers clean subsurface teardown and surfaceLost");
        host.disconnect();
    }
    host.teardown();
}

// ============================================================================
// Test 6: Dirty-flagged server client flushing (zero flushes on idle Qt ticks)
// ============================================================================
void testDirtyFlaggedServerClientFlushes() {
    HostHarness harness(/*advertiseColorManagement=*/true);
    expect(harness.init(), "MockWaylandCompositor starts for dirty-flagged flush test");
    if (!harness.hostAdapter) return;

    WaylandSubsurfaceMpvHost host(harness.hostAdapter.get());
    host.setResizeDebounceMs(10);
    expect(host.start() && host.isServerRunning(),
           "WaylandSubsurfaceMpvHost starts for dirty-flagged flush test");

    const int clientFd = host.takeClientSocketFd();
    MockMpvClient mpvClient;
    mpvClient.start(clientFd);
    expect(pumpQtUntil([&]() { return mpvClient.ready.load() && host.isSubsurfaceAttached(); }),
           "Mock mpv client attaches subsurface for dirty-flagged flush test");

    // Let initial handshake and configure settle completely
    wl_display_roundtrip(harness.hostDisplay);
    for (int i = 0; i < 8; ++i) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }

    const uint64_t flushesBeforeIdle = host.serverClientFlushCount();
    int idleTimerTicks = 0;
    QTimer idleTicker;
    idleTicker.setInterval(2);
    QObject::connect(&idleTicker, &QTimer::timeout, &host, [&]() { ++idleTimerTicks; });
    idleTicker.start();

    expect(pumpQtUntil([&]() { return idleTimerTicks >= 12; }, 1500),
           "Idle Qt event-loop ticks execute repeatedly while Wayland host queue is empty");
    idleTicker.stop();
    QCoreApplication::processEvents(QEventLoop::AllEvents, 5);

    expect(host.serverClientFlushCount() == flushesBeforeIdle,
           "Idle Qt event-loop cycles with zero pending host Wayland events invoke zero wl_display_flush_clients calls");

    // Queued outbound xdg_toplevel configure must mark dirty and flush promptly
    host.setViewportGeometry(QRectF(12.0, 8.0, 1366.0, 768.0), 1.0);
    expect(pumpQtUntil([&]() {
               return mpvClient.lastWidth.load() == 1366
                      && mpvClient.lastHeight.load() == 768
                      && !host.isSyncResizeActive();
           }, 2000),
           "Queued xdg_toplevel configure flushes promptly and reaches mock client");
    const uint64_t flushesAfterConfigure = host.serverClientFlushCount();
    expect(flushesAfterConfigure > flushesBeforeIdle,
           "Outbound xdg_toplevel configure increments serverClientFlushCount");

    // Subsequent idle cycles after flush must again invoke zero client flushes
    for (int i = 0; i < 10; ++i) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    expect(host.serverClientFlushCount() == flushesAfterConfigure,
           "Post-configure idle Qt cycles invoke zero additional wl_display_flush_clients calls");

    // Queued host-to-client Wayland event (wl_surface.frame -> wl_callback.done on hostQueue)
    // must mark server clients dirty and flush promptly to the mock client
    const uint64_t flushesBeforeHostEvent = host.serverClientFlushCount();
    mpvClient.requestFrameCallback.store(true);
    expect(pumpQtUntil([&]() {
               wl_display_roundtrip(harness.hostDisplay);
               return mpvClient.frameCallbackDoneCount.load() >= 1;
           }, 2000),
           "Host-to-client wl_callback.done event dispatches through hostQueue and flushes promptly");
    expect(host.serverClientFlushCount() > flushesBeforeHostEvent,
           "Dispatched host-to-client Wayland event increments serverClientFlushCount");

    mpvClient.stop();
    host.teardown();
}
#endif // LUMA_HAS_WL_XDG_SHELL

#endif // Q_OS_UNIX && LUMA_HAS_WAYLAND_NATIVE && LUMA_HAS_WAYLAND_SERVER

} // namespace

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);

#if defined(Q_OS_UNIX) && defined(LUMA_HAS_WAYLAND_NATIVE) && defined(LUMA_HAS_WAYLAND_SERVER) && defined(LUMA_HAS_WL_XDG_SHELL)
    testSubsurfaceAttachmentPlaceBelowAndEmptyInputRegion();
    testSocketCloexecScmRightsAndFdHygiene();
    testRapidPausedResizeBursts();
    testColorManagementForwarding();
    testSingleViewportOwnerAndWindowLifecycleHooks();
    testDirtyFlaggedServerClientFlushes();
#else
    expect(false, "wayland_subsurface_tests requires Wayland client/server + xdg-shell protocol headers");
#endif

    std::cout << "[wayland_subsurface_tests] passed=" << g_passed
              << " failed=" << g_failed << std::endl;
    return (g_failed == 0) ? 0 : 1;
}
