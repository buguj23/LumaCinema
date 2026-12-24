#pragma once

#include "core/SafeDispatch.hpp"

#include <QObject>
#include <QString>
#include <QVariantList>
#include <memory>

class QTimer;

namespace luma {

// Persistent PipeWire 1.6 audio controller:
// - Maintains a lightweight background pw_thread_loop with registry global / global_remove
//   hot-plug listeners so plugging/unplugging headphones or HDMI sinks updates live!
// - Automatically reconnects if the PipeWire daemon restarts.
class PipeWireController : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool available READ available NOTIFY stateChanged)
    Q_PROPERTY(QString runtimeVersion READ runtimeVersion NOTIFY stateChanged)
    Q_PROPERTY(QVariantList audioSinks READ audioSinks NOTIFY stateChanged)
    Q_PROPERTY(bool passthroughEnabled READ passthroughEnabled WRITE setPassthroughEnabled NOTIFY stateChanged)
    Q_PROPERTY(bool nightModeEnabled READ nightModeEnabled WRITE setNightModeEnabled NOTIFY stateChanged)
    Q_PROPERTY(double dialogueBoostDb READ dialogueBoostDb WRITE setDialogueBoostDb NOTIFY stateChanged)
    Q_PROPERTY(QString spatialProfile READ spatialProfile WRITE setSpatialProfile NOTIFY stateChanged)

public:
    explicit PipeWireController(QObject *parent = nullptr);
    ~PipeWireController() override;

    bool available() const { return m_available; }
    QString runtimeVersion() const { return m_runtimeVersion; }
    QVariantList audioSinks() const { return m_audioSinks; }
    bool passthroughEnabled() const { return m_passthroughEnabled; }
    bool nightModeEnabled() const { return m_nightModeEnabled; }
    double dialogueBoostDb() const { return m_dialogueBoostDb; }
    QString spatialProfile() const { return m_spatialProfile; }

    void setPassthroughEnabled(bool enabled);
    void setNightModeEnabled(bool enabled);
    void setDialogueBoostDb(double db);
    void setSpatialProfile(const QString &profile);

    Q_INVOKABLE void refreshSinks();

    QString buildMpvAudioFilter() const;
    QString buildMpvSpdifOption() const;

signals:
    void stateChanged();
    void audioConfigChanged();

private:
    struct HotplugImpl;
    void startHotplugLoop();
    void stopHotplugLoop();
    void scheduleReconnect();

    std::unique_ptr<HotplugImpl> m_hotplug;
    QTimer *m_reconnectTimer = nullptr;

    bool m_available = false;
    QString m_runtimeVersion;
    QVariantList m_audioSinks;
    bool m_passthroughEnabled = false;
    bool m_nightModeEnabled = false;
    double m_dialogueBoostDb = 0.0;
    QString m_spatialProfile = QStringLiteral("stereo");

    std::shared_ptr<SafeEmitter<PipeWireController>> m_emitter;
};

} // namespace luma
