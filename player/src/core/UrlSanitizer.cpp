#include "core/UrlSanitizer.hpp"

#include <QDir>
#include <QFile>
#include <QSet>
#include <QStandardPaths>
#include <QUrl>
#include <QUrlQuery>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace luma {

QString UrlSanitizer::redact(const QString &raw) {
    static const QStringList kSchemes = {
        QStringLiteral("http://"), QStringLiteral("https://"),
        QStringLiteral("dav://"),  QStringLiteral("davs://"),
        QStringLiteral("rtsp://"), QStringLiteral("rtsps://"),
        QStringLiteral("rtmp://"), QStringLiteral("rtmps://"),
        QStringLiteral("smb://"),  QStringLiteral("ftp://"),
        QStringLiteral("ftps://"),
    };
    bool hasScheme = false;
    for (const QString &s : kSchemes) {
        if (raw.startsWith(s, Qt::CaseInsensitive)) {
            hasScheme = true;
            break;
        }
    }
    if (!hasScheme) {
        return raw;
    }

    QUrl url(raw);
    if (!url.isValid()) {
        return raw;
    }
    url.setUserName(QString());
    url.setPassword(QString());

    if (url.hasQuery()) {
        static const QSet<QString> kSecretParams = {
            QStringLiteral("api_key"),
            QStringLiteral("apikey"),
            QStringLiteral("token"),
            QStringLiteral("access_token"),
            QStringLiteral("password"),
            QStringLiteral("passwd"),
            QStringLiteral("pwd"),
            QStringLiteral("secret"),
            QStringLiteral("auth"),
            QStringLiteral("sig"),
            QStringLiteral("signature"),
            QStringLiteral("jwt"),
            QStringLiteral("x-emby-token"),
            QStringLiteral("x-plex-token"),
            QStringLiteral("x-amz-security-token"),
            QStringLiteral("x-amz-signature"),
        };
        QUrlQuery q(url);
        const auto items = q.queryItems(QUrl::FullyDecoded);
        QUrlQuery clean;
        for (const auto &kv : items) {
            if (kSecretParams.contains(kv.first.toLower())) {
                continue;
            }
            clean.addQueryItem(kv.first, kv.second);
        }
        url.setQuery(clean);
    }

    return url.toString(QUrl::FullyEncoded);
}

QString UrlSanitizer::privateRuntimeDir() {
    QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR").trimmed();
    if (!runtimeDir.isEmpty() && QDir(runtimeDir).exists()) {
        return runtimeDir;
    }
#ifdef Q_OS_UNIX
    const uid_t myUid = ::getuid();
    const QString fallback = QDir::tempPath() + QStringLiteral("/lumacinema-uid-%1").arg(static_cast<qulonglong>(myUid));
    const QByteArray fbUtf8 = fallback.toUtf8();
    struct stat st{};
    bool safe = false;
    if (::lstat(fbUtf8.constData(), &st) == 0) {
        safe = S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode) && st.st_uid == myUid;
    } else if (::mkdir(fbUtf8.constData(), 0700) == 0 && ::lstat(fbUtf8.constData(), &st) == 0) {
        safe = S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode) && st.st_uid == myUid;
    }
    if (safe) {
        ::chmod(fbUtf8.constData(), 0700);
        return fallback;
    }
    const QString dataRun = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
                            + QStringLiteral("/lumacinema/run");
    QDir().mkpath(dataRun);
    ::chmod(dataRun.toUtf8().constData(), 0700);
    return dataRun;
#else
    return QDir::tempPath();
#endif
}

QString UrlSanitizer::sanitizeFileBaseName(const QString &baseName) {
    QString safe;
    safe.reserve(baseName.size());
    for (const QChar ch : baseName) {
        if (ch.unicode() < 32 || ch == QLatin1Char('/') || ch == QLatin1Char('\\') ||
            ch == QLatin1Char(':') || ch == QLatin1Char('*') || ch == QLatin1Char('?') ||
            ch == QLatin1Char('"') || ch == QLatin1Char('<') || ch == QLatin1Char('>') ||
            ch == QLatin1Char('|') || ch.isSpace()) {
            safe.append(QLatin1Char('_'));
        } else {
            safe.append(ch);
        }
    }
    while (safe.contains(QStringLiteral(".."))) {
        safe.replace(QStringLiteral(".."), QStringLiteral("_"));
    }
    while (safe.startsWith(QLatin1Char('.')) || safe.startsWith(QLatin1Char('_'))) {
        safe.remove(0, 1);
    }
    if (safe.size() > 80) safe.truncate(80);
    return safe.isEmpty() ? QStringLiteral("ticket") : safe;
}

} // namespace luma
