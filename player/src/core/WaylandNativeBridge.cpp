#include "core/WaylandNativeBridge.hpp"

#include <QGuiApplication>
#include <QPointer>
#include <QQuickWindow>
#include <QVariantMap>
#include <cstring>

#ifdef LUMA_HAS_WAYLAND_NATIVE
#include <wayland-client.h>
#include <qpa/qplatformnativeinterface.h>
#include "wayland-ext-background-effect-v1-client-protocol.h"
#include "wayland-idle-inhibit-unstable-v1-client-protocol.h"
#include "wayland-content-type-v1-client-protocol.h"
#include "wayland-kwin-blur-client-protocol.h"
#endif

namespace luma {

struct WaylandNativeBridge::Impl {
    QPointer<QQuickWindow> window;
#ifdef LUMA_HAS_WAYLAND_NATIVE
    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *compositor = nullptr;
    ext_background_effect_manager_v1 *bgEffectMgr = nullptr;
    ext_background_effect_surface_v1 *bgEffectSurf = nullptr;
    org_kde_kwin_blur_manager *kwinBlurMgr = nullptr;
    org_kde_kwin_blur *kwinBlur = nullptr;
    zwp_idle_inhibit_manager_v1 *idleInhibitMgr = nullptr;
    zwp_idle_inhibitor_v1 *idleInhibitor = nullptr;
    wp_content_type_manager_v1 *contentTypeMgr = nullptr;
    wp_content_type_v1 *contentTypeSurf = nullptr;
    wl_surface *boundSurface = nullptr;
    bool bgEffectSupportsBlur = false;

    wl_surface *currentSurface() const {
        if (!window) return nullptr;
        auto *pni = QGuiApplication::platformNativeInterface();
        if (!pni) return nullptr;
        return static_cast<wl_surface *>(pni->nativeResourceForWindow(QByteArrayLiteral("surface"), window));
    }

    void releaseSurfaceObjects() {
        if (idleInhibitor) {
            zwp_idle_inhibitor_v1_destroy(idleInhibitor);
            idleInhibitor = nullptr;
        }
        if (contentTypeSurf) {
            wp_content_type_v1_destroy(contentTypeSurf);
            contentTypeSurf = nullptr;
        }
        if (bgEffectSurf) {
            ext_background_effect_surface_v1_destroy(bgEffectSurf);
            bgEffectSurf = nullptr;
        }
        if (kwinBlur) {
            org_kde_kwin_blur_release(kwinBlur);
            kwinBlur = nullptr;
        }
        boundSurface = nullptr;
    }

    static void onBgCapabilities(void *data, ext_background_effect_manager_v1 *, uint32_t caps) {
        auto *impl = static_cast<Impl *>(data);
        if (!impl) return;
        impl->bgEffectSupportsBlur = (caps & EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR) != 0;
    }

    static void onRegistryGlobal(void *data, wl_registry *reg, uint32_t name,
                                 const char *interface, uint32_t version) {
        auto *impl = static_cast<Impl *>(data);
        if (!impl || !interface) return;
        if (std::strcmp(interface, wl_compositor_interface.name) == 0 && !impl->compositor) {
            impl->compositor = static_cast<wl_compositor *>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min<uint32_t>(version, 4)));
        } else if (std::strcmp(interface, ext_background_effect_manager_v1_interface.name) == 0 && !impl->bgEffectMgr) {
            impl->bgEffectMgr = static_cast<ext_background_effect_manager_v1 *>(
                wl_registry_bind(reg, name, &ext_background_effect_manager_v1_interface, 1));
            static const ext_background_effect_manager_v1_listener kBgListener = {
                &Impl::onBgCapabilities,
            };
            ext_background_effect_manager_v1_add_listener(impl->bgEffectMgr, &kBgListener, impl);
        } else if (std::strcmp(interface, org_kde_kwin_blur_manager_interface.name) == 0 && !impl->kwinBlurMgr) {
            impl->kwinBlurMgr = static_cast<org_kde_kwin_blur_manager *>(
                wl_registry_bind(reg, name, &org_kde_kwin_blur_manager_interface, 1));
        } else if (std::strcmp(interface, zwp_idle_inhibit_manager_v1_interface.name) == 0 && !impl->idleInhibitMgr) {
            impl->idleInhibitMgr = static_cast<zwp_idle_inhibit_manager_v1 *>(
                wl_registry_bind(reg, name, &zwp_idle_inhibit_manager_v1_interface, 1));
        } else if (std::strcmp(interface, wp_content_type_manager_v1_interface.name) == 0 && !impl->contentTypeMgr) {
            impl->contentTypeMgr = static_cast<wp_content_type_manager_v1 *>(
                wl_registry_bind(reg, name, &wp_content_type_manager_v1_interface, 1));
        }
    }

    static void onRegistryGlobalRemove(void *, wl_registry *, uint32_t) {}

    ~Impl() {
        releaseSurfaceObjects();
        if (bgEffectMgr) ext_background_effect_manager_v1_destroy(bgEffectMgr);
        if (kwinBlurMgr) org_kde_kwin_blur_manager_destroy(kwinBlurMgr);
        if (idleInhibitMgr) zwp_idle_inhibit_manager_v1_destroy(idleInhibitMgr);
        if (contentTypeMgr) wp_content_type_manager_v1_destroy(contentTypeMgr);
        if (compositor) wl_compositor_destroy(compositor);
        if (registry) wl_registry_destroy(registry);
    }
#endif
};

WaylandNativeBridge::WaylandNativeBridge(QObject *parent)
    : QObject(parent), m_impl(std::make_unique<Impl>()) {
#ifdef LUMA_HAS_WAYLAND_NATIVE
    if (!QGuiApplication::platformName().contains(QStringLiteral("wayland"), Qt::CaseInsensitive)) {
        return;
    }
    auto *pni = QGuiApplication::platformNativeInterface();
    if (!pni) return;
    m_impl->display = static_cast<wl_display *>(pni->nativeResourceForIntegration(QByteArrayLiteral("wl_display")));
    if (!m_impl->display) return;

    m_impl->registry = wl_display_get_registry(m_impl->display);
    if (!m_impl->registry) return;

    static const wl_registry_listener kRegListener = {
        &Impl::onRegistryGlobal,
        &Impl::onRegistryGlobalRemove,
    };
    wl_registry_add_listener(m_impl->registry, &kRegListener, m_impl.get());
    wl_display_roundtrip(m_impl->display);
    // Second roundtrip to receive ext_background_effect_manager_v1.capabilities event
    if (m_impl->bgEffectMgr) {
        wl_display_roundtrip(m_impl->display);
    }

    m_active = true;
    m_nativeBlurAvailable = (m_impl->compositor != nullptr)
                            && ((m_impl->bgEffectMgr != nullptr && m_impl->bgEffectSupportsBlur)
                                || (m_impl->kwinBlurMgr != nullptr));
    m_idleInhibitAvailable = (m_impl->idleInhibitMgr != nullptr);
    m_contentTypeAvailable = (m_impl->contentTypeMgr != nullptr);
#endif
}

WaylandNativeBridge::~WaylandNativeBridge() = default;

void WaylandNativeBridge::attachWindow(QQuickWindow *window) {
    m_impl->window = window;
#ifdef LUMA_HAS_WAYLAND_NATIVE
    if (m_active && window) {
        connect(window, &QObject::destroyed, this, [this]() {
            m_impl->releaseSurfaceObjects();
        });
        emit capabilitiesChanged();
    }
#endif
}

void WaylandNativeBridge::setVideoPlaybackActive(bool playing) {
    m_videoPlaying = playing;
#ifdef LUMA_HAS_WAYLAND_NATIVE
    if (!m_active || !m_impl->display) return;
    wl_surface *surf = m_impl->currentSurface();
    if (!surf) return;

    if (surf != m_impl->boundSurface) {
        m_impl->releaseSurfaceObjects();
        m_impl->boundSurface = surf;
    }

    // 1. zwp_idle_inhibit_manager_v1: 100% reliable Wayland compositor idle inhibition during active video playback
    if (m_impl->idleInhibitMgr) {
        if (playing && !m_impl->idleInhibitor) {
            m_impl->idleInhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(m_impl->idleInhibitMgr, surf);
        } else if (!playing && m_impl->idleInhibitor) {
            zwp_idle_inhibitor_v1_destroy(m_impl->idleInhibitor);
            m_impl->idleInhibitor = nullptr;
        }
    }

    // 2. wp_content_type_manager_v1: signal VIDEO content type for HDR/OLED compositor optimizations
    if (m_impl->contentTypeMgr) {
        if (!m_impl->contentTypeSurf) {
            m_impl->contentTypeSurf = wp_content_type_manager_v1_get_surface_content_type(m_impl->contentTypeMgr, surf);
        }
        if (m_impl->contentTypeSurf) {
            wp_content_type_v1_set_content_type(
                m_impl->contentTypeSurf,
                playing ? WP_CONTENT_TYPE_V1_TYPE_VIDEO : WP_CONTENT_TYPE_V1_TYPE_NONE);
        }
    }
    wl_display_flush(m_impl->display);
#else
    Q_UNUSED(playing);
#endif
}

void WaylandNativeBridge::setBlurRegions(const QVariantList &rects) {
#ifdef LUMA_HAS_WAYLAND_NATIVE
    if (!m_active || !m_nativeBlurAvailable || !m_impl->compositor || !m_impl->display) return;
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

    if (m_impl->bgEffectMgr && m_impl->bgEffectSupportsBlur) {
        if (!m_impl->bgEffectSurf && region) {
            m_impl->bgEffectSurf = ext_background_effect_manager_v1_get_background_effect(m_impl->bgEffectMgr, surf);
        }
        if (m_impl->bgEffectSurf) {
            ext_background_effect_surface_v1_set_blur_region(m_impl->bgEffectSurf, region);
        }
    } else if (m_impl->kwinBlurMgr) {
        if (region) {
            if (!m_impl->kwinBlur) {
                m_impl->kwinBlur = org_kde_kwin_blur_manager_create(m_impl->kwinBlurMgr, surf);
            }
            if (m_impl->kwinBlur) {
                org_kde_kwin_blur_set_region(m_impl->kwinBlur, region);
                org_kde_kwin_blur_commit(m_impl->kwinBlur);
            }
        } else if (m_impl->kwinBlur) {
            org_kde_kwin_blur_release(m_impl->kwinBlur);
            m_impl->kwinBlur = nullptr;
            org_kde_kwin_blur_manager_unset(m_impl->kwinBlurMgr, surf);
        }
    }

    if (region) {
        wl_region_destroy(region);
    }
    wl_display_flush(m_impl->display);
#else
    Q_UNUSED(rects);
#endif
}

void WaylandNativeBridge::clearBlurRegions() {
    setBlurRegions({});
}

} // namespace luma
