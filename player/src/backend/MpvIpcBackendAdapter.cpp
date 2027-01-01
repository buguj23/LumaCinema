#include "backend/MpvIpcBackendAdapter.hpp"

namespace luma {

MpvIpcBackendAdapter::MpvIpcBackendAdapter(DirectHdrLauncher *launcher)
    : m_launcher(launcher) {}

bool MpvIpcBackendAdapter::isAvailable() const {
    return m_launcher != nullptr && m_launcher->isActive();
}

QString MpvIpcBackendAdapter::backendLabel() const {
    if (!m_launcher) {
        return QStringLiteral("JSON-IPC (inactive)");
    }
    switch (m_launcher->activeEmbedMode()) {
    case DirectEmbedMode::WaylandSubsurface:
        return QStringLiteral("Wayland Subsurface Vulkan IPC (gpu-next)");
    case DirectEmbedMode::X11Wid:
        return QStringLiteral("X11 Native --wid Vulkan IPC (gpu-next)");
    case DirectEmbedMode::ExternalWindow:
    default:
        return QStringLiteral("Cinema Direct HDR (gpu-next Vulkan)");
    }
}

void MpvIpcBackendAdapter::setPropertyString(const QString &name, const QString &value) {
    if (!isAvailable()) return;
    m_launcher->setPropertyAsync(name, value);
}

void MpvIpcBackendAdapter::setPropertyDouble(const QString &name, double value) {
    if (!isAvailable()) return;
    m_launcher->setPropertyAsync(name, value);
}

void MpvIpcBackendAdapter::setPropertyBool(const QString &name, bool value) {
    if (!isAvailable()) return;
    m_launcher->setPropertyAsync(name, value);
}

void MpvIpcBackendAdapter::setPropertyInt64(const QString &name, int64_t value) {
    if (!isAvailable()) return;
    m_launcher->setPropertyAsync(name, static_cast<qint64>(value));
}

void MpvIpcBackendAdapter::setOptionString(const QString &name, const QString &value) {
    if (!isAvailable()) return;
    m_launcher->setPropertyAsync(name, value);
}

void MpvIpcBackendAdapter::command(const QStringList &args) {
    if (!isAvailable() || args.isEmpty()) return;
    QJsonArray arr;
    for (const QString &arg : args) {
        arr.append(arg);
    }
    m_launcher->sendCommandAsync(arr);
}

void MpvIpcBackendAdapter::commandJson(const QJsonArray &args, ReplyCallback onReply) {
    if (!isAvailable() || args.isEmpty()) {
        if (onReply) onReply(QJsonValue(), QStringLiteral("inactive"));
        return;
    }
    m_launcher->sendCommandAsync(args, std::move(onReply));
}

void MpvIpcBackendAdapter::getPropertyAsync(const QString &name, ReplyCallback onReply) {
    if (!isAvailable()) {
        if (onReply) onReply(QJsonValue(), QStringLiteral("inactive"));
        return;
    }
    m_launcher->getPropertyAsync(name, std::move(onReply));
}

} // namespace luma
