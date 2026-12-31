#pragma once

#include <QLocalServer>
#include <QObject>
#include <QString>

namespace luma {

// Single-instance desktop guard over a user-private Unix domain socket:
// - Secondary launches forward any positional media file/URL (plus --direct-hdr)
//   to the primary instance, wait for ACK, and exit cleanly.
// - Automatically recovers from stale sockets left behind after a crash.
// - Disabled cleanly in --enable-verify or --new-instance modes.
class SingleInstanceGuard : public QObject {
    Q_OBJECT

public:
    explicit SingleInstanceGuard(const QString &socketPath = QString(), QObject *parent = nullptr);
    ~SingleInstanceGuard() override;

    QString socketPath() const { return m_socketPath; }
    bool isPrimary() const { return m_isPrimary; }

    // Attempts to hand off activation to an already-running primary instance.
    // Returns true if a live primary accepted the handoff (caller should exit 0).
    // Returns false if no live primary exists (caller should call startPrimary()).
    bool tryForwardToPrimary(const QString &mediaArg, bool directHdr, int timeoutMs = 450);

    // Starts listening as the primary instance, removing any stale socket first.
    bool startPrimary();

    // Releases the primary socket and lock so a fallback relaunch can take over cleanly.
    void releasePrimary();

    // Normalizes a CLI file/URI argument against the caller's working directory
    // so the primary instance resolves relative paths accurately.
    static QString normalizeMediaArg(const QString &rawArg);

signals:
    void activationRequested(const QString &mediaArg, bool directHdr);

private:
    void handleIncomingConnection();

    QString m_socketPath;
    QString m_lockPath;
    int m_lockFd = -1;
    QLocalServer m_server;
    bool m_isPrimary = false;
};

} // namespace luma
