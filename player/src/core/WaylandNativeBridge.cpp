#include "core/WaylandNativeBridge.hpp"

#include <QGuiApplication>
#include <QPointer>
#include <QQuickWindow>
#include <QVariantMap>
#include <cstring>

#ifdef LUMA_HAS_WAYLAND_NATIVE
#include <wayland-client.h>
#include <qpa/qplatformnativeinterface.h>
#ifdef LUMA_HAS_WL_BG_EFFECT
#include "wayland-ext-background-effect-v1-client-protocol.h"
#endif
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
#include "wayland-idle-inhibit-unstable-v1-client-protocol.h"
#endif
#ifdef LUMA_HAS_WL_CONTENT_TYPE
#include "wayland-content-type-v1-client-protocol.h"
#endif
#ifdef LUMA_HAS_WL_KWIN_BLUR
#include "wayland-kwin-blur-client-protocol.h"
#endif
#endif

namespace luma {

struct WaylandNativeBridge::Impl {
    WaylandNativeBridge *owner = nullptr;
    QPointer<QQuickWindow> window;
#ifdef LUMA_HAS_WAYLAND_NATIVE
    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *compositor = nullptr;
    uint32_t compositorName = 0;
#ifdef LUMA_HAS_WL_BG_EFFECT
    ext_background_effect_manager_v1 *bgEffectMgr = nullptr;
    ext_background_effect_surface_v1 *bgEffectSurf = nullptr;
    uint32_t bgEffectName = 0;
    bool bgEffectSupportsBlur = false;
#endif
#ifdef LUMA_HAS_WL_KWIN_BLUR
    org_kde_kwin_blur_manager *kwinBlurMgr = nullptr;
    org_kde_kwin_blur *kwinBlur = nullptr;
    uint32_t kwinBlurName = 0;
#endif
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
    zwp_idle_inhibit_manager_v1 *idleInhibitMgr = nullptr;
    zwp_idle_inhibitor_v1 *idleInhibitor = nullptr;
    uint32_t idleInhibitName = 0;
#endif
#ifdef LUMA_HAS_WL_CONTENT_TYPE
    wp_content_type_manager_v1 *contentTypeMgr = nullptr;
    wp_content_type_v1 *contentTypeSurf = nullptr;
    uint32_t contentTypeName = 0;
#endif
    wl_surface *boundSurface = nullptr;

    wl_surface *currentSurface() const {
        if (!window) return nullptr;
        auto *pni = QGuiApplication::platformNativeInterface();
        if (!pni) return nullptr;
        return static_cast<wl_surface *>(pni->nativeResourceForWindow(QByteArrayLiteral("surface"), window));
    }

    void releaseSurfaceObjects() {
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
        if (idleInhibitor) {
            zwp_idle_inhibitor_v1_destroy(idleInhibitor);
            idleInhibitor = nullptr;
        }
#endif
#ifdef LUMA_HAS_WL_CONTENT_TYPE
        if (contentTypeSurf) {
            wp_content_type_v1_destroy(contentTypeSurf);
            contentTypeSurf = nullptr;
        }
#endif
#ifdef LUMA_HAS_WL_BG_EFFECT
        if (bgEffectSurf) {
            ext_background_effect_surface_v1_destroy(bgEffectSurf);
            bgEffectSurf = nullptr;
        }
#endif
#ifdef LUMA_HAS_WL_KWIN_BLUR
        if (kwinBlur) {
            org_kde_kwin_blur_release(kwinBlur);
            kwinBlur = nullptr;
        }
#endif
        boundSurface = nullptr;
    }

#ifdef LUMA_HAS_WL_BG_EFFECT
    static void onBgCapabilities(void *data, ext_background_effect_manager_v1 *, uint32_t caps) {
        auto *impl = static_cast<Impl *>(data);
        if (!impl) return;
        impl->bgEffectSupportsBlur = (caps & EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR) != 0;
        if (impl->owner && impl->owner->m_active) {
            impl->owner->recomputeCapabilities(true);
        }
    }
#endif

    static void onRegistryGlobal(void *data, wl_registry *reg, uint32_t name,
                                 const char *interface, uint32_t version) {
        auto *impl = static_cast<Impl *>(data);
        if (!impl || !interface) return;
        bool changed = false;
        if (std::strcmp(interface, wl_compositor_interface.name) == 0 && !impl->compositor) {
            impl->compositor = static_cast<wl_compositor *>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min<uint32_t>(version, 4)));
            impl->compositorName = name;
            changed = true;
        }
#ifdef LUMA_HAS_WL_BG_EFFECT
        else if (std::strcmp(interface, ext_background_effect_manager_v1_interface.name) == 0 && !impl->bgEffectMgr) {
            impl->bgEffectMgr = static_cast<ext_background_effect_manager_v1 *>(
                wl_registry_bind(reg, name, &ext_background_effect_manager_v1_interface, 1));
            impl->bgEffectName = name;
            static const ext_background_effect_manager_v1_listener kBgListener = {
                &Impl::onBgCapabilities,
            };
            ext_background_effect_manager_v1_add_listener(impl->bgEffectMgr, &kBgListener, impl);
            changed = true;
        }
#endif
#ifdef LUMA_HAS_WL_KWIN_BLUR
        else if (std::strcmp(interface, org_kde_kwin_blur_manager_interface.name) == 0 && !impl->kwinBlurMgr) {
            impl->kwinBlurMgr = static_cast<org_kde_kwin_blur_manager *>(
                wl_registry_bind(reg, name, &org_kde_kwin_blur_manager_interface, 1));
            impl->kwinBlurName = name;
            changed = true;
        }
#endif
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
        else if (std::strcmp(interface, zwp_idle_inhibit_manager_v1_interface.name) == 0 && !impl->idleInhibitMgr) {
            impl->idleInhibitMgr = static_cast<zwp_idle_inhibit_manager_v1 *>(
                wl_registry_bind(reg, name, &zwp_idle_inhibit_manager_v1_interface, 1));
            impl->idleInhibitName = name;
            changed = true;
        }
#endif
#ifdef LUMA_HAS_WL_CONTENT_TYPE
        else if (std::strcmp(interface, wp_content_type_manager_v1_interface.name) == 0 && !impl->contentTypeMgr) {
            impl->contentTypeMgr = static_cast<wp_content_type_manager_v1 *>(
                wl_registry_bind(reg, name, &wp_content_type_manager_v1_interface, 1));
            impl->contentTypeName = name;
            changed = true;
        }
#endif
        if (changed && impl->owner && impl->owner->m_active) {
            impl->owner->recomputeCapabilities(true);
        }
    }

    // LNX-19: Properly handle wl_registry.global_remove so compositor hot-reloads or removed
    // protocols never leave dangling Wayland proxy pointers that trigger protocol errors.
    static void onRegistryGlobalRemove(void *data, wl_registry *, uint32_t name) {
        auto *impl = static_cast<Impl *>(data);
        if (!impl || name == 0) return;
        bool changed = false;

        if (impl->compositor && impl->compositorName == name) {
            impl->releaseSurfaceObjects();
            wl_compositor_destroy(impl->compositor);
            impl->compositor = nullptr;
            impl->compositorName = 0;
            changed = true;
        }
#ifdef LUMA_HAS_WL_BG_EFFECT
        if (impl->bgEffectMgr && impl->bgEffectName == name) {
            if (impl->bgEffectSurf) {
                ext_background_effect_surface_v1_destroy(impl->bgEffectSurf);
                impl->bgEffectSurf = nullptr;
            }
            ext_background_effect_manager_v1_destroy(impl->bgEffectMgr);
            impl->bgEffectMgr = nullptr;
            impl->bgEffectName = 0;
            impl->bgEffectSupportsBlur = false;
            changed = true;
        }
#endif
#ifdef LUMA_HAS_WL_KWIN_BLUR
        if (impl->kwinBlurMgr && impl->kwinBlurName == name) {
            if (impl->kwinBlur) {
                org_kde_kwin_blur_release(impl->kwinBlur);
                impl->kwinBlur = nullptr;
            }
            org_kde_kwin_blur_manager_destroy(impl->kwinBlurMgr);
            impl->kwinBlurMgr = nullptr;
            impl->kwinBlurName = 0;
            changed = true;
        }
#endif
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
        if (impl->idleInhibitMgr && impl->idleInhibitName == name) {
            if (impl->idleInhibitor) {
                zwp_idle_inhibitor_v1_destroy(impl->idleInhibitor);
                impl->idleInhibitor = nullptr;
            }
            zwp_idle_inhibit_manager_v1_destroy(impl->idleInhibitMgr);
            impl->idleInhibitMgr = nullptr;
            impl->idleInhibitName = 0;
            changed = true;
        }
#endif
#ifdef LUMA_HAS_WL_CONTENT_TYPE
        if (impl->contentTypeMgr && impl->contentTypeName == name) {
            if (impl->contentTypeSurf) {
                wp_content_type_v1_destroy(impl->contentTypeSurf);
                impl->contentTypeSurf = nullptr;
            }
            wp_content_type_manager_v1_destroy(impl->contentTypeMgr);
            impl->contentTypeMgr = nullptr;
            impl->contentTypeName = 0;
            changed = true;
        }
#endif
        if (changed && impl->owner) {
            impl->owner->recomputeCapabilities(true);
        }
    }

    ~Impl() {
        releaseSurfaceObjects();
#ifdef LUMA_HAS_WL_BG_EFFECT
        if (bgEffectMgr) ext_background_effect_manager_v1_destroy(bgEffectMgr);
#endif
#ifdef LUMA_HAS_WL_KWIN_BLUR
        if (kwinBlurMgr) org_kde_kwin_blur_manager_destroy(kwinBlurMgr);
#endif
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
        if (idleInhibitMgr) zwp_idle_inhibit_manager_v1_destroy(idleInhibitMgr);
#endif
#ifdef LUMA_HAS_WL_CONTENT_TYPE
        if (contentTypeMgr) wp_content_type_manager_v1_destroy(contentTypeMgr);
#endif
        if (compositor) wl_compositor_destroy(compositor);
        if (registry) wl_registry_destroy(registry);
    }
#endif
};

void WaylandNativeBridge::recomputeCapabilities(bool emitSignal) {
#ifdef LUMA_HAS_WAYLAND_NATIVE
    bool hasBlurProto = false;
#ifdef LUMA_HAS_WL_BG_EFFECT
    if (m_impl->bgEffectMgr != nullptr && m_impl->bgEffectSupportsBlur) hasBlurProto = true;
#endif
#ifdef LUMA_HAS_WL_KWIN_BLUR
    if (m_impl->kwinBlurMgr != nullptr) hasBlurProto = true;
#endif
    const bool newBlurAvail = (m_impl->compositor != nullptr) && hasBlurProto;
    const bool newBlurActive = newBlurAvail ? m_nativeBlurActive : false;
    bool newIdleAvail = false;
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
    newIdleAvail = (m_impl->idleInhibitMgr != nullptr);
#endif
    bool newContentAvail = false;
#ifdef LUMA_HAS_WL_CONTENT_TYPE
    newContentAvail = (m_impl->contentTypeMgr != nullptr);
#endif
    const bool changed = (m_nativeBlurAvailable != newBlurAvail)
                         || (m_nativeBlurActive != newBlurActive)
                         || (m_idleInhibitAvailable != newIdleAvail)
                         || (m_contentTypeAvailable != newContentAvail);
    m_nativeBlurAvailable = newBlurAvail;
    m_nativeBlurActive = newBlurActive;
    m_idleInhibitAvailable = newIdleAvail;
    m_contentTypeAvailable = newContentAvail;
    if (emitSignal && changed) {
        emit capabilitiesChanged();
    }
#else
    Q_UNUSED(emitSignal);
#endif
}

WaylandNativeBridge::WaylandNativeBridge(QObject *parent)
    : QObject(parent), m_impl(std::make_unique<Impl>()) {
    m_impl->owner = this;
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
#ifdef LUMA_HAS_WL_BG_EFFECT
    // Second roundtrip to receive ext_background_effect_manager_v1.capabilities event
    if (m_impl->bgEffectMgr) {
        wl_display_roundtrip(m_impl->display);
    }
#endif

    m_active = true;
    recomputeCapabilities(false);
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
#ifdef LUMA_HAS_WL_IDLE_INHIBIT
    if (m_impl->idleInhibitMgr) {
        if (playing && !m_impl->idleInhibitor) {
            m_impl->idleInhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(m_impl->idleInhibitMgr, surf);
        } else if (!playing && m_impl->idleInhibitor) {
            zwp_idle_inhibitor_v1_destroy(m_impl->idleInhibitor);
            m_impl->idleInhibitor = nullptr;
        }
    }
#endif

    // 2. wp_content_type_manager_v1: signal VIDEO content type for HDR/OLED compositor optimizations
#ifdef LUMA_HAS_WL_CONTENT_TYPE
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
#endif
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

    bool appliedBlur = false;
#ifdef LUMA_HAS_WL_BG_EFFECT
    if (m_impl->bgEffectMgr && m_impl->bgEffectSupportsBlur) {
        if (!m_impl->bgEffectSurf && region) {
            m_impl->bgEffectSurf = ext_background_effect_manager_v1_get_background_effect(m_impl->bgEffectMgr, surf);
        }
        if (m_impl->bgEffectSurf) {
            ext_background_effect_surface_v1_set_blur_region(m_impl->bgEffectSurf, region);
        }
        appliedBlur = true;
    }
#endif
#ifdef LUMA_HAS_WL_KWIN_BLUR
    if (!appliedBlur && m_impl->kwinBlurMgr) {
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
        appliedBlur = true;
    }
#endif
    Q_UNUSED(appliedBlur);

    if (region) {
        wl_region_destroy(region);
    }
    wl_display_flush(m_impl->display);
    const bool nowBlurActive = appliedBlur && !rects.isEmpty();
    if (m_nativeBlurActive != nowBlurActive) {
        m_nativeBlurActive = nowBlurActive;
        emit capabilitiesChanged();
    }
#else
    Q_UNUSED(rects);
#endif
}

void WaylandNativeBridge::clearBlurRegions() {
    setBlurRegions({});
}

} // namespace luma
