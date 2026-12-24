#include "core/UrlSanitizer.hpp"

#include <QDir>
#include <QFile>
#include <QUrl>
#include <QUrlQuery>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace luma {

QString UrlSanitizer::redact(const QString &raw) {
    if (!raw.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive) &&
        !raw.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive) &&
        !raw.startsWith(QStringLiteral("dav://"), Qt::CaseInsensitive) &&
        !raw.startsWith(QStringLiteral("davs://"), Qt::CaseInsensitive)) {
        return raw;
    }

    QUrl url(raw);
    if (!url.isValid()) {
        return raw;
    }
    url.setUserName(QString());
    url.setPassword(QString());

    if (url.hasQuery()) {
        QUrlQuery q(url);
        const auto items = q.queryItems(QUrl::FullyDecoded);
        QUrlQuery clean;
        for (const auto &kv : items) {
            const QString kl = kv.first.toLower();
            if (kl == QStringLiteral("api_key") || kl == QStringLiteral("token") ||
                kl == QStringLiteral("access_token") || kl == QStringLiteral("password")) {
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
    const QString fallback = QDir::tempPath() + QStringLiteral("/lumacinema-uid-%1").arg(static_cast<qulonglong>(::getuid()));
    QDir().mkpath(fallback);
    ::chmod(fallback.toUtf8().constData(), 0700);
    return fallback;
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
