#pragma once

#include <QJsonObject>
#include <QLocalServer>
#include <QObject>
#include <QPointer>
#include <QQuickWindow>
#include <QString>
#include <qqmlregistration.h>

#include "core/QmlSingletonSupport.hpp"

#include <functional>

namespace luma {

class MpvPlayerController;

// Opt-in Agent Self-Verification Harness (DISABLED by default in normal user launches!).
// Enable ONLY with --enable-verify or LUMA_ENABLE_VERIFY=1.
// Strictly sandboxes frame captures to a single allowed output directory.
class VerificationServer : public QObject {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(VerifyServer)

public:
    LUMA_QML_SINGLETON_INSTANCE(VerificationServer)
    explicit VerificationServer(MpvPlayerController *player,
                                bool enabled,
                                const QString &socketPath = QString(),
                                QObject *parent = nullptr);
    ~VerificationServer() override;

    void setWindow(QQuickWindow *window);
    void setPipelineReportProvider(std::function<QJsonObject()> provider) {
        m_pipelineProvider = std::move(provider);
    }
    void startListening();
    bool isEnabled() const { return m_enabled; }
    QString socketPath() const { return m_socketPath; }

signals:
    void uiRouteRequested(const QString &route);
    void uiOverlayRequested(const QString &overlay, bool visible);
    void uiThemeRequested(const QString &themeMode);

private slots:
    void onNewConnection();

private:
    QJsonObject handleRequest(const QString &method, const QJsonObject &params);
    QJsonObject captureCompositedFrame(const QJsonObject &params);

    MpvPlayerController *m_player = nullptr;
    QPointer<QQuickWindow> m_window;
    std::function<QJsonObject()> m_pipelineProvider;
    QLocalServer m_server;
    QString m_socketPath;
    QString m_sandboxDir;
    bool m_enabled = false;
};

} // namespace luma
