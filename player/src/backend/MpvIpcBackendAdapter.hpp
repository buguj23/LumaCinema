#pragma once

#include "backend/DirectHdrLauncher.hpp"
#include "backend/IMpvTransport.hpp"

namespace luma {

// IMpvTransport adapter backed by stock mpv JSON-IPC (Tier 0 Wayland subsurface,
// Tier 1 X11 --wid Vulkan, or External Direct HDR window).
class MpvIpcBackendAdapter final : public IMpvTransport {
public:
    explicit MpvIpcBackendAdapter(DirectHdrLauncher *launcher = nullptr);

    void setLauncher(DirectHdrLauncher *launcher) { m_launcher = launcher; }
    DirectHdrLauncher *launcher() const { return m_launcher; }

    bool isAvailable() const override;
    bool isIpcTransport() const override { return true; }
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
    DirectHdrLauncher *m_launcher = nullptr;
};

} // namespace luma
