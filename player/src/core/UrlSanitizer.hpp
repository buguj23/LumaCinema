#pragma once

#include <QString>

namespace luma {

class UrlSanitizer {
public:
    // Strips user:password@ and sensitive query params (api_key/token/access_token/password)
    // so secrets NEVER leak into history DB, tickets, D-Bus MPRIS, error banners, or UI labels.
    static QString redact(const QString &raw);

    // Returns $XDG_RUNTIME_DIR if set, otherwise creates a private 0700 per-UID runtime directory.
    static QString privateRuntimeDir();

    // Sanitizes a user-supplied filename stem against path traversal (/ \ .. control chars).
    static QString sanitizeFileBaseName(const QString &baseName);
};

} // namespace luma
