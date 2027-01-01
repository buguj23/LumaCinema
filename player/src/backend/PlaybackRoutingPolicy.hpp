#pragma once

#include <QString>

namespace luma {

enum class DefaultPlaybackRoute {
    WaylandSubsurface = 0, // Tier 0: single-window Wayland subsurface + stock Vulkan mpv + JSON-IPC
    X11Standard = 1,       // Tier 1: X11 platform (standard playback / isolated X11 --wid path)
    EmbeddedFallback = 2,  // Tier 2: in-process libmpv / MpvOpenGlFallbackAdapter
};

struct DefaultPlaybackRoutingInput {
    QString platformName;              // QGuiApplication::platformName() (never XDG_CURRENT_DESKTOP)
    bool waylandSubsurfaceCapable = false; // DirectHdrLauncher::canUseWaylandSubsurface()
    bool x11WidCapable = false;        // X11VideoChildWindow::isSupportedOnCurrentPlatform()
    bool audioOnly = false;
    bool boundedClip = false;
    bool nativeEngineEnabled = false;
    bool forceEmbeddedFallback = false;
    QString embedModeOverride;         // qgetenv("LUMA_DIRECT_EMBED_MODE")
};

// Pure, deterministic routing decision for normal/default playback (`loadMedia`):
// - Strictly inspects Qt platform + advertised Wayland globals / X11 capability (never XDG_CURRENT_DESKTOP).
// - Wayland + subsurface capable video -> Tier 0 single-window WaylandSubsurface.
// - X11 -> Tier 1 isolated X11Standard path.
// - Headless/offscreen/minimal, missing wl_subcompositor, audio-only, bounded CUE clips,
//   native-engine opt-in, or explicit/recovered fallback -> Tier 2 EmbeddedFallback.
inline DefaultPlaybackRoute decideDefaultPlaybackRoute(const DefaultPlaybackRoutingInput &in) {
    if (in.forceEmbeddedFallback || in.audioOnly || in.boundedClip || in.nativeEngineEnabled) {
        return DefaultPlaybackRoute::EmbeddedFallback;
    }

    const QString ov = in.embedModeOverride.trimmed().toLower();
    if (ov == QLatin1String("embedded") || ov == QLatin1String("fallback")
        || ov == QLatin1String("opengl") || ov == QLatin1String("tier2")
        || ov == QLatin1String("external")) {
        return DefaultPlaybackRoute::EmbeddedFallback;
    }

    const bool isWaylandPlatform = in.platformName.contains(QStringLiteral("wayland"), Qt::CaseInsensitive);
    const bool isX11Platform = (in.platformName.compare(QStringLiteral("xcb"), Qt::CaseInsensitive) == 0)
                               || in.platformName.contains(QStringLiteral("x11"), Qt::CaseInsensitive);

    if (ov == QLatin1String("wayland-subsurface")) {
        return (isWaylandPlatform && in.waylandSubsurfaceCapable)
                   ? DefaultPlaybackRoute::WaylandSubsurface
                   : DefaultPlaybackRoute::EmbeddedFallback;
    }
    if (ov == QLatin1String("x11-wid")) {
        return (isX11Platform && in.x11WidCapable)
                   ? DefaultPlaybackRoute::X11Standard
                   : DefaultPlaybackRoute::EmbeddedFallback;
    }

    if (isWaylandPlatform) {
        return in.waylandSubsurfaceCapable
                   ? DefaultPlaybackRoute::WaylandSubsurface
                   : DefaultPlaybackRoute::EmbeddedFallback;
    }
    if (isX11Platform) {
        return DefaultPlaybackRoute::X11Standard;
    }
    return DefaultPlaybackRoute::EmbeddedFallback;
}

} // namespace luma
