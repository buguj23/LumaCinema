#include "display/HeadlessDisplayAdapter.hpp"

#include <QQuickWindow>
#include <algorithm>
#include <chrono>
#include <cmath>

namespace luma {

HeadlessDisplayAdapter::HeadlessDisplayAdapter(double nominalRefreshHz, QObject *parent)
    : IDisplayAdapter(parent),
      m_refreshHz(std::clamp(nominalRefreshHz, 23.976, 360.0)) {}

void HeadlessDisplayAdapter::attachWindow(QQuickWindow *window) {
    Q_UNUSED(window);
}

bool HeadlessDisplayAdapter::setIdleInhibit(bool active) {
    m_idleInhibited = active;
    return false; // Headless has no physical screen saver; allow coordinator to track fallback state cleanly
}

void HeadlessDisplayAdapter::setVideoContentType(bool isVideo) {
    m_videoContentType = isVideo;
}

void HeadlessDisplayAdapter::setBlurRegions(const QVariantList &rects) {
    Q_UNUSED(rects);
}

void HeadlessDisplayAdapter::requestPresentationFeedback() {
    const auto nowNs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    PresentationFeedbackEvent ev;
    ev.presentedNs = nowNs;
    ev.refreshNs = static_cast<uint64_t>(std::llround(1e9 / m_refreshHz));
    ev.sequence = ++m_seq;
    ev.zeroCopy = false;
    ev.vsync = false;
    ev.hwClock = false;
    ev.discarded = false;
    emit presentationFeedback(ev);
}

DisplayOutputMetrics HeadlessDisplayAdapter::outputMetrics() const {
    DisplayOutputMetrics m;
    m.connectorName = QStringLiteral("headless-0");
    m.refreshHz = m_refreshHz;
    m.refreshNs = static_cast<uint64_t>(std::llround(1e9 / m_refreshHz));
    m.compositorManagesColor = false;
    m.hdrEnabled = false;
    m.wideColorGamut = false;
    return m;
}

void HeadlessDisplayAdapter::setNominalRefreshHz(double hz) {
    const double clamped = std::clamp(hz, 23.976, 360.0);
    if (std::abs(clamped - m_refreshHz) > 0.001) {
        m_refreshHz = clamped;
        emit outputMetricsChanged();
    }
}

} // namespace luma
