#pragma once

#include "backend/IMpvTransport.hpp"

#include <mpv/client.h>

namespace luma {

// Isolated Tier 2 fallback adapter wrapping in-process libmpv (MPV_RENDER_API_TYPE_OPENGL).
// Encapsulates all OpenGL / vo_gpu compatibility downgrades so headless Xvfb, llvmpipe,
// and Wayland CI remain intact without leaking OpenGL compat into the Vulkan IPC path.
class MpvOpenGlFallbackAdapter final : public IMpvTransport {
public:
    explicit MpvOpenGlFallbackAdapter(mpv_handle *mpv = nullptr);

    void attachHandle(mpv_handle *mpv) { m_mpv = mpv; }
    mpv_handle *handle() const { return m_mpv; }

    void setSoftwareRenderer(bool software) { m_softwareRenderer = software; }
    bool isSoftwareRenderer() const { return m_softwareRenderer; }

    // Apply OpenGL-only render API options (vo=libmpv, gpu-api=opengl, software compat)
    // strictly inside this isolated fallback adapter.
    static void configureFallbackOptions(mpv_handle *mpv, bool softwareRenderer);

    bool isAvailable() const override { return m_mpv != nullptr; }
    bool isIpcTransport() const override { return false; }
    QString backendLabel() const override;

    void setPropertyString(const QString &name, const QString &value) override;
    void setPropertyDouble(const QString &name, double value) override;
    void setPropertyBool(const QString &name, bool value) override;
    void setPropertyInt64(const QString &name, int64_t value) override;
    void setOptionString(const QString &name, const QString &value) override;

    void command(const QStringList &args) override;
    void commandJson(const QJsonArray &args, ReplyCallback onReply = {}) override;
    void getPropertyAsync(const QString &name, ReplyCallback onReply) override;

private:
    mpv_handle *m_mpv = nullptr;
    bool m_softwareRenderer = false;
};

} // namespace luma
