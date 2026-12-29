#include "core/WaylandNativeBridge.hpp"

#include <QQuickWindow>

namespace luma {

WaylandNativeBridge::WaylandNativeBridge(QObject *parent)
    : QObject(parent), m_adapter(std::make_unique<WaylandDisplayAdapter>(this)) {
    connect(m_adapter.get(), &IDisplayAdapter::capabilitiesChanged,
            this, &WaylandNativeBridge::capabilitiesChanged);
    connect(m_adapter.get(), &IDisplayAdapter::outputMetricsChanged,
            this, &WaylandNativeBridge::outputMetricsChanged);
    connect(m_adapter.get(), &IDisplayAdapter::presentationFeedback,
            this, &WaylandNativeBridge::presentationFeedback);
}

WaylandNativeBridge::~WaylandNativeBridge() = default;

void WaylandNativeBridge::attachWindow(QQuickWindow *window) {
    if (m_adapter) {
        m_adapter->attachWindow(window);
    }
}

bool WaylandNativeBridge::active() const {
    return m_adapter && m_adapter->isConnected();
}

bool WaylandNativeBridge::nativeBlurAvailable() const {
    return m_adapter && m_adapter->nativeBlurAvailable();
}

bool WaylandNativeBridge::nativeBlurActive() const {
    return m_adapter && m_adapter->nativeBlurActive();
}

bool WaylandNativeBridge::idleInhibitAvailable() const {
    return m_adapter && m_adapter->idleInhibitAvailable();
}

bool WaylandNativeBridge::contentTypeAvailable() const {
    return m_adapter && m_adapter->contentTypeAvailable();
}

bool WaylandNativeBridge::colorManagementAvailable() const {
    return m_adapter && m_adapter->waylandCapabilities().hasColorManagement;
}

bool WaylandNativeBridge::presentationTimeAvailable() const {
    return m_adapter && m_adapter->waylandCapabilities().hasPresentationTime;
}

WaylandCapabilities WaylandNativeBridge::waylandCapabilities() const {
    return m_adapter ? m_adapter->waylandCapabilities() : WaylandCapabilities{};
}

DisplayOutputMetrics WaylandNativeBridge::outputMetrics() const {
    return m_adapter ? m_adapter->outputMetrics() : DisplayOutputMetrics{};
}

bool WaylandNativeBridge::setIdleInhibit(bool active) {
    return m_adapter ? m_adapter->setIdleInhibit(active) : false;
}

void WaylandNativeBridge::requestPresentationFeedback() {
    if (m_adapter) {
        m_adapter->requestPresentationFeedback();
    }
}

void WaylandNativeBridge::setVideoPlaybackActive(bool playing) {
    m_videoPlaying = playing;
    if (!m_adapter) return;
    m_adapter->setVideoContentType(playing);
    // When IdleInhibitCoordinator owns sleep inhibition (ADR-001 noDoubleInhibit),
    // do not touch idle-inhibit directly from setVideoPlaybackActive!
    if (!m_externalIdleCoordinator) {
        m_adapter->setIdleInhibit(playing);
    }
}

void WaylandNativeBridge::setBlurRegions(const QVariantList &rects) {
    if (m_adapter) {
        m_adapter->setBlurRegions(rects);
    }
}

void WaylandNativeBridge::clearBlurRegions() {
    setBlurRegions({});
}

} // namespace luma
