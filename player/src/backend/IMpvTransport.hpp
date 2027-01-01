#pragma once

#include <QJsonArray>
#include <QJsonValue>
#include <QString>
#include <QStringList>
#include <cstdint>
#include <functional>

namespace luma {

// Clean backend transport abstraction shared across all MpvPlayerController
// modules so playback, track, subtitle, audio, shader, and telemetry calls
// route uniformly without scattering m_directHdrActive conditionals.
class IMpvTransport {
public:
    using ReplyCallback = std::function<void(const QJsonValue &data, const QString &error)>;

    virtual ~IMpvTransport() = default;

    virtual bool isAvailable() const = 0;
    virtual bool isIpcTransport() const = 0;
    virtual QString backendLabel() const = 0;

    virtual void setPropertyString(const QString &name, const QString &value) = 0;
    virtual void setPropertyDouble(const QString &name, double value) = 0;
    virtual void setPropertyBool(const QString &name, bool value) = 0;
    virtual void setPropertyInt64(const QString &name, int64_t value) = 0;
    virtual void setOptionString(const QString &name, const QString &value) = 0;

    virtual void command(const QStringList &args) = 0;
    virtual void commandJson(const QJsonArray &args, ReplyCallback onReply = {}) = 0;
    virtual void getPropertyAsync(const QString &name, ReplyCallback onReply) = 0;
};

} // namespace luma
