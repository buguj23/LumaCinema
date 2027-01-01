#include "display/X11VideoChildWindow.hpp"

#include <QGuiApplication>
#include <QQuickWindow>
#include <algorithm>
#include <cmath>

#ifdef LUMA_HAS_X11
#include <X11/Xlib.h>
#endif

namespace luma {

X11VideoChildWindow::X11VideoChildWindow(QObject *parent)
    : QObject(parent) {}

X11VideoChildWindow::~X11VideoChildWindow() {
    destroy();
}

bool X11VideoChildWindow::isSupportedOnCurrentPlatform() {
#ifdef LUMA_HAS_X11
    if (!QGuiApplication::instance()) return false;
    return QGuiApplication::platformName().contains(QStringLiteral("xcb"), Qt::CaseInsensitive);
#else
    return false;
#endif
}

QRect X11VideoChildWindow::computePixelRect(const QRectF &logicalRect, qreal devicePixelRatio) {
    const qreal dpr = (devicePixelRatio > 0.0) ? devicePixelRatio : 1.0;
    const int x = static_cast<int>(std::lround(logicalRect.x() * dpr));
    const int y = static_cast<int>(std::lround(logicalRect.y() * dpr));
    const int w = std::max(1, static_cast<int>(std::lround(logicalRect.width() * dpr)));
    const int h = std::max(1, static_cast<int>(std::lround(logicalRect.height() * dpr)));
    return QRect(x, y, w, h);
}

bool X11VideoChildWindow::ensureCreated(QQuickWindow *parentWindow) {
#ifdef LUMA_HAS_X11
    if (!isSupportedOnCurrentPlatform() || !parentWindow) {
        return false;
    }
    const quint64 parentId = static_cast<quint64>(parentWindow->winId());
    if (parentId == 0) {
        return false;
    }
    if (m_childXid != 0 && m_parentXid == parentId && m_display != nullptr) {
        return true;
    }
    destroy();

    Display *dpy = XOpenDisplay(nullptr);
    if (!dpy) {
        return false;
    }
    const int screen = DefaultScreen(dpy);
    const unsigned long black = BlackPixel(dpy, screen);
    const Window child = XCreateSimpleWindow(
        dpy,
        static_cast<Window>(parentId),
        0, 0, 1, 1,
        0,
        black,
        black);
    if (child == 0) {
        XCloseDisplay(dpy);
        return false;
    }
    XFlush(dpy);
    m_display = dpy;
    m_parentXid = parentId;
    m_childXid = static_cast<quint64>(child);
    m_visible = false;
    m_lastPixelRect = QRect(0, 0, 1, 1);
    emit windowIdChanged(m_childXid);
    return true;
#else
    Q_UNUSED(parentWindow);
    return false;
#endif
}

void X11VideoChildWindow::syncGeometry(const QRectF &logicalRect, qreal devicePixelRatio, bool visible) {
    const QRect px = computePixelRect(logicalRect, devicePixelRatio);
    m_lastPixelRect = px;
    m_visible = visible;

#ifdef LUMA_HAS_X11
    if (!m_display || m_childXid == 0) {
        return;
    }
    Display *dpy = static_cast<Display *>(m_display);
    const Window child = static_cast<Window>(m_childXid);
    XMoveResizeWindow(dpy, child, px.x(), px.y(),
                      static_cast<unsigned int>(px.width()),
                      static_cast<unsigned int>(px.height()));
    if (visible && logicalRect.width() > 0.0 && logicalRect.height() > 0.0) {
        XMapWindow(dpy, child);
    } else {
        XUnmapWindow(dpy, child);
    }
    XFlush(dpy);
#endif
}

void X11VideoChildWindow::destroy() {
#ifdef LUMA_HAS_X11
    if (m_display) {
        Display *dpy = static_cast<Display *>(m_display);
        if (m_childXid != 0) {
            XDestroyWindow(dpy, static_cast<Window>(m_childXid));
            XFlush(dpy);
        }
        XCloseDisplay(dpy);
        m_display = nullptr;
    }
#endif
    const bool hadId = (m_childXid != 0);
    m_childXid = 0;
    m_parentXid = 0;
    m_visible = false;
    m_lastPixelRect = QRect();
    if (hadId) {
        emit windowIdChanged(0);
    }
}

} // namespace luma
