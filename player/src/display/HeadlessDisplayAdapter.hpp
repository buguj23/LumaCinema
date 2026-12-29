#pragma once

#include "display/IDisplayAdapter.hpp"

namespace luma {

// Deterministic display adapter for offscreen / headless CI / --self-test runs.
class HeadlessDisplayAdapter final : public IDisplayAdapter {
    Q_OBJECT

public:
    explicit HeadlessDisplayAdapter(double nominalRefreshHz = 60.0, QObject *parent = nullptr);
    ~HeadlessDisplayAdapter() override = default;

    DisplayServerKind kind() const override { return DisplayServerKind::Offscreen; }
    bool isConnected() const override { return true; }
    void attachWindow(QQuickWindow *window) override;

    bool setIdleInhibit(bool active) override;
    void setVideoContentType(bool isVideo) override;
    void setBlurRegions(const QVariantList &rects) override;
    void requestPresentationFeedback() override;

    DisplayOutputMetrics outputMetrics() const override;

    void setNominalRefreshHz(double hz);
    bool idleInhibited() const { return m_idleInhibited; }
    bool videoContentTypeActive() const { return m_videoContentType; }

private:
    double m_refreshHz = 60.0;
    uint64_t m_seq = 0;
    bool m_idleInhibited = false;
    bool m_videoContentType = false;
};

} // namespace luma
