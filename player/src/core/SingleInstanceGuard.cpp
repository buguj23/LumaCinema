#include "core/SingleInstanceGuard.hpp"
#include "core/UrlSanitizer.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QTimer>
#include <QUrl>
#include <memory>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace luma {

namespace {
constexpr qint64 kMaxActivationBytes = 16384;
}

SingleInstanceGuard::SingleInstanceGuard(const QString &socketPath, QObject *parent)
    : QObject(parent)
    , m_socketPath(socketPath.isEmpty()
                       ? QDir(UrlSanitizer::privateRuntimeDir()).filePath(QStringLiteral("lumacinema-instance.sock"))
                       : socketPath) {
    m_lockPath = m_socketPath + QStringLiteral(".lock");
    connect(&m_server, &QLocalServer::newConnection, this, &SingleInstanceGuard::handleIncomingConnection);
}

SingleInstanceGuard::~SingleInstanceGuard() {
    releasePrimary();
}

void SingleInstanceGuard::releasePrimary() {
    if (m_isPrimary) {
        m_server.close();
        if (!m_socketPath.isEmpty()) {
            QFile::remove(m_socketPath);
        }
        m_isPrimary = false;
    }
#ifdef Q_OS_UNIX
    if (m_lockFd >= 0) {
        ::flock(m_lockFd, LOCK_UN);
        ::close(m_lockFd);
        m_lockFd = -1;
    }
#endif
}

QString SingleInstanceGuard::normalizeMediaArg(const QString &rawArg) {
    const QString trimmed = rawArg.trimmed();
    if (trimmed.isEmpty()) {
        return {};
    }
    const QUrl url(trimmed);
    if (url.isLocalFile()) {
        return QFileInfo(url.toLocalFile()).absoluteFilePath();
    }
    // Keep explicit remote/stream schemes untouched (http, https, rtsp, smb, etc.)
    if (trimmed.contains(QStringLiteral("://"))) {
        return trimmed;
    }
    const QFileInfo fi(trimmed);
    if (fi.exists()) {
        return fi.absoluteFilePath();
    }
    return trimmed;
}

bool SingleInstanceGuard::tryForwardToPrimary(const QString &mediaArg, bool directHdr, int timeoutMs) {
    if (m_socketPath.isEmpty()) {
        return false;
    }

    QLocalSocket sock;
    sock.connectToServer(m_socketPath, QIODevice::ReadWrite);
    if (!sock.waitForConnected(timeoutMs)) {
        return false;
    }

    QJsonObject payload;
    payload[QStringLiteral("media")] = normalizeMediaArg(mediaArg);
    payload[QStringLiteral("directHdr")] = directHdr;

    QByteArray line = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    line.append('\n');

    if (sock.write(line) != line.size() || !sock.waitForBytesWritten(timeoutMs)) {
        sock.abort();
        return false;
    }

    // Wait briefly for primary ACK so we know the handoff was received.
    // If ACK times out, primary is hung/dead -> return false instead of silently dropping the file!
    if (sock.waitForReadyRead(timeoutMs)) {
        const QByteArray reply = sock.readLine(256);
        sock.disconnectFromServer();
        return reply.contains("\"ok\":true");
    }

    sock.abort();
    return false;
}

bool SingleInstanceGuard::startPrimary() {
    if (m_socketPath.isEmpty()) {
        return false;
    }

    const QFileInfo fi(m_socketPath);
    QDir().mkpath(fi.absolutePath());

#ifdef Q_OS_UNIX
    // Acquire non-blocking exclusive flock BEFORE removing any stale socket (eliminates TOCTOU race!)
    if (m_lockFd < 0) {
        const QByteArray lockUtf8 = m_lockPath.toUtf8();
        const int fd = ::open(lockUtf8.constData(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (fd < 0) {
            return false;
        }
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            ::close(fd);
            return false;
        }
        m_lockFd = fd;
    }
#endif

    // Safe to remove stale socket file now that we hold the exclusive lock
    if (QFile::exists(m_socketPath)) {
        QLocalServer::removeServer(m_socketPath);
        QFile::remove(m_socketPath);
    }

    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    if (!m_server.listen(m_socketPath)) {
        return false;
    }

    QFile::setPermissions(m_socketPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    m_isPrimary = true;
    return true;
}

void SingleInstanceGuard::handleIncomingConnection() {
    while (QLocalSocket *client = m_server.nextPendingConnection()) {
        auto buf = std::make_shared<QByteArray>();
        auto handled = std::make_shared<bool>(false);
        // Prevent slowloris/hung local clients from leaking socket descriptors
        QTimer::singleShot(1500, client, [client, handled]() {
            if (!*handled) {
                *handled = true;
                client->abort();
            }
        });
        connect(client, &QLocalSocket::readyRead, this, [this, client, buf, handled]() {
            if (*handled) {
                return;
            }
            buf->append(client->read(kMaxActivationBytes - buf->size()));
            const int nl = buf->indexOf('\n');
            if (nl < 0 && buf->size() < kMaxActivationBytes) {
                return;
            }
            *handled = true;
            const QByteArray line = (nl >= 0) ? buf->left(nl) : *buf;
            buf->clear();
            QJsonParseError err{};
            const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
            if (err.error == QJsonParseError::NoError && doc.isObject()) {
                const QJsonObject obj = doc.object();
                const QString media = obj.value(QStringLiteral("media")).toString();
                const bool directHdr = obj.value(QStringLiteral("directHdr")).toBool(false);
                client->write("{\"ok\":true}\n");
                client->flush();
                client->disconnectFromServer();
                emit activationRequested(media, directHdr);
            } else {
                client->write("{\"ok\":false}\n");
                client->flush();
                client->disconnectFromServer();
            }
        });
        connect(client, &QLocalSocket::disconnected, client, &QObject::deleteLater);
    }
}

} // namespace luma
