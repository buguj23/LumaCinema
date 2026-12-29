#include "display/X11DisplayAdapter.hpp"

#include <QGuiApplication>
#include <QQuickWindow>
#include <QScreen>
#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef LUMA_HAS_X11
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
// X11 macros collide with Qt enums/tokens; undefine immediately after inclusion
#ifdef None
#undef None
#endif
#ifdef Status
#undef Status
#endif
#ifdef Bool
#undef Bool
#endif
#ifdef CursorShape
#undef CursorShape
#endif
#ifdef Expose
#undef Expose
#endif
#ifdef FocusIn
#undef FocusIn
#endif
#ifdef FocusOut
#undef FocusOut
#endif
#ifdef FontChange
#undef FontChange
#endif
#ifdef KeyPress
#undef KeyPress
#endif
#ifdef KeyRelease
#undef KeyRelease
#endif
#endif

namespace luma {

struct X11DisplayAdapter::Impl {
#ifdef LUMA_HAS_X11
    Display *dpy = nullptr;
    bool hasRandr = false;

    ~Impl() {
        if (dpy) {
            XCloseDisplay(dpy);
            dpy = nullptr;
        }
    }
#endif
};

X11DisplayAdapter::X11DisplayAdapter(QObject *parent)
    : IDisplayAdapter(parent), m_impl(std::make_unique<Impl>()) {
#ifdef LUMA_HAS_X11
    const QString platform = QGuiApplication::platformName().toLower();
    if (platform == QStringLiteral("xcb") || platform.contains(QStringLiteral("x11"))
        || !qEnvironmentVariable("DISPLAY").isEmpty()) {
        m_impl->dpy = XOpenDisplay(nullptr);
        if (m_impl->dpy) {
            m_connected = true;
            int evBase = 0, errBase = 0;
            m_impl->hasRandr = (XRRQueryExtension(m_impl->dpy, &evBase, &errBase) != 0);
        }
    }
#endif
    refreshOutputMetrics();
}

X11DisplayAdapter::~X11DisplayAdapter() {
    if (m_inhibited) {
        setIdleInhibit(false);
    }
}

void X11DisplayAdapter::attachWindow(QQuickWindow *window) {
    m_window = window;
    if (window) {
        connect(window, &QWindow::screenChanged, this, [this](QScreen *) {
            refreshOutputMetrics();
        });
    }
    refreshOutputMetrics();
}

bool X11DisplayAdapter::setIdleInhibit(bool active) {
    m_inhibited = active;
#ifdef LUMA_HAS_X11
    if (m_impl && m_impl->dpy && active) {
        // Poke X11 core screensaver once; continuous inhibition is owned by IdleInhibitCoordinator
        // via D-Bus ScreenSaver / xdg-screensaver so we never double-inhibit.
        XResetScreenSaver(m_impl->dpy);
        XFlush(m_impl->dpy);
    }
#endif
    return false;
}

void X11DisplayAdapter::setVideoContentType(bool isVideo) {
    Q_UNUSED(isVideo);
}

void X11DisplayAdapter::setBlurRegions(const QVariantList &rects) {
    Q_UNUSED(rects);
}

void X11DisplayAdapter::requestPresentationFeedback() {
    // X11 presentation cadence is tracked via QQuickWindow::frameSwapped + XRandR refreshHz.
}

void X11DisplayAdapter::refreshOutputMetrics() {
    DisplayOutputMetrics next;
    QScreen *scr = m_window ? m_window->screen() : QGuiApplication::primaryScreen();
    if (scr) {
        next.connectorName = scr->name();
        const double qHz = scr->refreshRate();
        if (qHz >= 23.0 && qHz <= 360.0) {
            next.refreshHz = qHz;
            next.refreshNs = static_cast<uint64_t>(std::llround(1e9 / qHz));
        }
    }

#ifdef LUMA_HAS_X11
    if (m_impl && m_impl->dpy) {
        const Window root = DefaultRootWindow(m_impl->dpy);

        // 1. Read X11 _ICC_PROFILE root window property (ICCCM/ICC-in-X spec)
        const Atom iccAtom = XInternAtom(m_impl->dpy, "_ICC_PROFILE", 1);
        if (iccAtom != 0) {
            Atom actualType = 0;
            int actualFormat = 0;
            unsigned long nItems = 0;
            unsigned long bytesAfter = 0;
            unsigned char *propData = nullptr;
            constexpr long kMaxIccLongs = 8 * 1024 * 1024 / 4; // 8 MiB safety cap
            if (XGetWindowProperty(m_impl->dpy, root, iccAtom, 0, kMaxIccLongs, 0, XA_CARDINAL,
                                   &actualType, &actualFormat, &nItems, &bytesAfter, &propData) == 0
                && propData && actualFormat == 8 && nItems >= 132) {
                next.iccProfileBytes = QByteArray(reinterpret_cast<const char *>(propData),
                                                  static_cast<qsizetype>(nItems));
            }
            if (propData) {
                XFree(propData);
            }
        }

        // 2. Query exact XRandR refresh rate for matching output (or primary output)
        if (m_impl->hasRandr) {
            if (XRRScreenResources *res = XRRGetScreenResourcesCurrent(m_impl->dpy, root)) {
                const RROutput primaryOut = XRRGetOutputPrimary(m_impl->dpy, root);
                double matchedHz = 0.0;
                double fallbackHz = 0.0;
                QString matchedName;

                for (int i = 0; i < res->noutput; ++i) {
                    XRROutputInfo *oi = XRRGetOutputInfo(m_impl->dpy, res, res->outputs[i]);
                    if (!oi) continue;
                    if (oi->connection == RR_Connected && oi->crtc != 0) {
                        const QString outName = QString::fromLatin1(oi->name, oi->nameLen);
                        if (XRRCrtcInfo *ci = XRRGetCrtcInfo(m_impl->dpy, res, oi->crtc)) {
                            for (int m = 0; m < res->nmode; ++m) {
                                if (res->modes[m].id == ci->mode) {
                                    const auto &mode = res->modes[m];
                                    const double denom = static_cast<double>(mode.hTotal) * static_cast<double>(mode.vTotal);
                                    if (denom > 0.0 && mode.dotClock > 0) {
                                        double hz = static_cast<double>(mode.dotClock) / denom;
                                        if (mode.modeFlags & RR_DoubleScan) hz *= 0.5;
                                        if (mode.modeFlags & RR_Interlace) hz *= 2.0;
                                        if (hz >= 23.0 && hz <= 360.0) {
                                            if (fallbackHz <= 0.0 || res->outputs[i] == primaryOut) {
                                                fallbackHz = hz;
                                            }
                                            if (!next.connectorName.isEmpty()
                                                && outName.compare(next.connectorName, Qt::CaseInsensitive) == 0) {
                                                matchedHz = hz;
                                                matchedName = outName;
                                            }
                                        }
                                    }
                                    break;
                                }
                            }
                            XRRFreeCrtcInfo(ci);
                        }
                    }
                    XRRFreeOutputInfo(oi);
                }
                XRRFreeScreenResources(res);

                const double bestHz = matchedHz > 0.0 ? matchedHz : fallbackHz;
                if (bestHz > 0.0) {
                    next.refreshHz = bestHz;
                    next.refreshNs = static_cast<uint64_t>(std::llround(1e9 / bestHz));
                }
                if (!matchedName.isEmpty()) {
                    next.connectorName = matchedName;
                }
            }
        }
    }
#endif

    m_metrics = next;
    emit outputMetricsChanged();
}

} // namespace luma
