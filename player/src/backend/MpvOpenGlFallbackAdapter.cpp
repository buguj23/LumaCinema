#include "backend/MpvOpenGlFallbackAdapter.hpp"
#include "backend/MpvAsyncHelpers.hpp"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <vector>

namespace luma {

MpvOpenGlFallbackAdapter::MpvOpenGlFallbackAdapter(mpv_handle *mpv)
    : m_mpv(mpv) {}

void MpvOpenGlFallbackAdapter::configureFallbackOptions(mpv_handle *mpv, bool softwareRenderer) {
    if (!mpv) return;
    mpv_set_option_string(mpv, "vo", "libmpv");
    mpv_set_option_string(mpv, "gpu-api", "opengl");
    if (softwareRenderer) {
        mpv_set_option_string(mpv, "hwdec", "no");
        mpv_set_option_string(mpv, "gpu-sw", "yes");
    }
}

QString MpvOpenGlFallbackAdapter::backendLabel() const {
    if (m_softwareRenderer) {
        return QStringLiteral("libmpv OpenGL Fallback (Software)");
    }
    return QStringLiteral("libmpv OpenGL Fallback (MPV_RENDER_API_TYPE_OPENGL)");
}

void MpvOpenGlFallbackAdapter::setPropertyString(const QString &name, const QString &value) {
    if (!m_mpv) return;
    const QByteArray nameUtf8 = name.toUtf8();
    const QByteArray valUtf8 = value.toUtf8();
    const char *raw = valUtf8.constData();
    mpv_set_property_async(m_mpv, 0, nameUtf8.constData(), MPV_FORMAT_STRING, &raw);
}

void MpvOpenGlFallbackAdapter::setPropertyDouble(const QString &name, double value) {
    if (!m_mpv) return;
    const QByteArray nameUtf8 = name.toUtf8();
    mpv_set_property_async(m_mpv, 0, nameUtf8.constData(), MPV_FORMAT_DOUBLE, &value);
}

void MpvOpenGlFallbackAdapter::setPropertyBool(const QString &name, bool value) {
    if (!m_mpv) return;
    const QByteArray nameUtf8 = name.toUtf8();
    int flag = value ? 1 : 0;
    mpv_set_property_async(m_mpv, 0, nameUtf8.constData(), MPV_FORMAT_FLAG, &flag);
}

void MpvOpenGlFallbackAdapter::setPropertyInt64(const QString &name, int64_t value) {
    if (!m_mpv) return;
    const QByteArray nameUtf8 = name.toUtf8();
    mpv_set_property_async(m_mpv, 0, nameUtf8.constData(), MPV_FORMAT_INT64, &value);
}

void MpvOpenGlFallbackAdapter::setOptionString(const QString &name, const QString &value) {
    if (!m_mpv) return;
    const QByteArray nameUtf8 = name.toUtf8();
    const QByteArray valUtf8 = value.toUtf8();
    mpv_set_option_string(m_mpv, nameUtf8.constData(), valUtf8.constData());
}

void MpvOpenGlFallbackAdapter::command(const QStringList &args) {
    if (!m_mpv || args.isEmpty()) return;
    std::vector<QByteArray> utf8;
    utf8.reserve(static_cast<size_t>(args.size()));
    std::vector<const char *> argv;
    argv.reserve(static_cast<size_t>(args.size()) + 1);
    for (const QString &arg : args) {
        utf8.push_back(arg.toUtf8());
        argv.push_back(utf8.back().constData());
    }
    argv.push_back(nullptr);
    mpv_command_async(m_mpv, 0, argv.data());
}

void MpvOpenGlFallbackAdapter::commandJson(const QJsonArray &args, ReplyCallback onReply) {
    if (!m_mpv || args.isEmpty()) {
        if (onReply) onReply(QJsonValue(), QStringLiteral("inactive"));
        return;
    }
    QStringList stringArgs;
    stringArgs.reserve(args.size());
    for (const QJsonValue &v : args) {
        if (v.isString()) {
            stringArgs << v.toString();
        } else if (v.isBool()) {
            stringArgs << (v.toBool() ? QStringLiteral("yes") : QStringLiteral("no"));
        } else if (v.isDouble()) {
            stringArgs << QString::number(v.toDouble());
        } else {
            stringArgs << QString();
        }
    }
    command(stringArgs);
    if (onReply) {
        onReply(QJsonValue(), QStringLiteral("success"));
    }
}

void MpvOpenGlFallbackAdapter::getPropertyAsync(const QString &name, ReplyCallback onReply) {
    if (!onReply) return;
    if (!m_mpv) {
        onReply(QJsonValue(), QStringLiteral("inactive"));
        return;
    }
    const QByteArray nameUtf8 = name.toUtf8();
    char *raw = mpv_get_property_string(m_mpv, nameUtf8.constData());
    if (!raw) {
        onReply(QJsonValue(), QStringLiteral("property unavailable"));
        return;
    }
    const QString value = QString::fromUtf8(raw);
    mpv_free(raw);
    onReply(QJsonValue(value), QStringLiteral("success"));
}

} // namespace luma
