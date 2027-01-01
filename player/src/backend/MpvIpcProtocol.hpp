#pragma once

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

namespace luma {

class MpvIpcProtocol {
public:
    static constexpr int kPropertyCount = 36;

    static constexpr const char *kProperties[kPropertyCount] = {
        "time-pos", "pause", "duration", "volume", "mute", "speed", "eof-reached",
        "video-out-params/gamma", "video-out-params/primaries", "video-out-params/max-luma",
        "osd-dimensions", "hwdec-current", "video-format", "video-params/w",
        "video-params/h", "video-params/gamma", "video-params/primaries",
        "video-params/hw-pixelformat", "video-params/pixelformat", "container-fps",
        "video-bitrate", "audio-codec-name", "current-vo",
        "estimated-frame-number", "frame-drop-count",
        "track-list", "chapter-list", "aid", "sid", "secondary-sid",
        "chapter", "sub-delay", "audio-delay", "sub-text", "media-title",
        "estimated-vf-fps"};

    static QByteArray observationBatch() {
        static const char *properties[] = {
            "time-pos", "pause", "duration", "volume", "mute", "speed", "eof-reached",
            "video-out-params/gamma", "video-out-params/primaries", "video-out-params/max-luma",
            "osd-dimensions", "hwdec-current", "video-format", "video-params/w",
            "video-params/h", "video-params/gamma", "video-params/primaries",
            "video-params/hw-pixelformat", "video-params/pixelformat", "container-fps",
            "video-bitrate", "audio-codec-name", "current-vo",
            "estimated-frame-number", "frame-drop-count",
            "track-list", "chapter-list", "aid", "sid", "secondary-sid",
            "chapter", "sub-delay", "audio-delay", "sub-text", "media-title",
            "estimated-vf-fps"};
        QByteArray batch;
        int identifier = 1;
        for (const char *property : properties) {
            const QJsonArray command{QStringLiteral("observe_property"), identifier++, QString::fromLatin1(property)};
            batch += QJsonDocument(QJsonObject{{QStringLiteral("command"), command}}).toJson(QJsonDocument::Compact);
            batch += '\n';
        }
        return batch;
    }

    static QString propertyName(int identifier) {
        if (identifier < 1 || identifier > kPropertyCount) return {};
        return QString::fromLatin1(kProperties[identifier - 1]);
    }

    static int propertyId(const QJsonObject &message) {
        if (message.value(QStringLiteral("event")).toString() != QLatin1String("property-change")) return 0;
        const int identifier = message.value(QStringLiteral("id")).toInt();
        return identifier >= 1 && identifier <= kPropertyCount ? identifier : 0;
    }
};

}
