#pragma once

#include "core/SafeDispatch.hpp"

#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <memory>

class QTimer;

namespace luma {

struct DirectHdrLaunchParams {
    QString mediaPath;
    QString mediaTitle;
    QStringList httpHeaders;
    QString codec;
    bool isNvidia = false;
    bool supportsVulkanVideo = false;
    bool hwdecEnabled = true;
    QString toneMapping;
    QString toneMode;
    QString gamutMode;
    double volume = 100.0;
    bool muted = false;
    double speed = 1.0;
    double subDelay = 0.0;
    double audioDelay = 0.0;
    bool hdrSubtitleDim = true;
    double startPosition = 0.0;
    int activeAudioTrack = 0;
    int activeSubtitleTrack = 0;
    QString audioDevice;
    QString spdifOption;
    QString audioFilter;
    QString shaderFile;
    QString shaderOpts;
};

// Dedicated subprocess & IPC manager for Cinema Direct HDR (mpv --vo=gpu-next).
// Extracted from MpvPlayerController to uphold single responsibility:
// - Probes healthy system mpv binary (avoids broken ~/.local/bin/mpv linked against missing libs)
// - Passes HTTP auth headers strictly via a 0600 temp include file (ZERO secrets in /proc/pid/cmdline!)
// - Captures stderr & non-zero exit codes to surface clear error messages
// - Polls time-pos asynchronously off the GUI thread so closing the external window directly syncs progress
class DirectHdrLauncher : public QObject {
    Q_OBJECT

public:
    explicit DirectHdrLauncher(QObject *parent = nullptr);
    ~DirectHdrLauncher() override;

    bool isActive() const { return m_active; }
    QString lastHwdecReason() const { return m_hwdecReason; }

    bool launch(const DirectHdrLaunchParams &params, QString *errorOut = nullptr);
    void stop();
    void pushShaderOptsAsync(const QString &shaderOpts);

signals:
    void activeChanged(bool active);
    void positionSynced(double positionSec, bool finalSync);
    void processError(const QString &message);

private:
    static QString findWorkingMpvBinary(QString *diagOut = nullptr);
    void pollPositionAsync();
    void cleanupTempFiles();

    QProcess *m_proc = nullptr;
    QTimer *m_pollTimer = nullptr;
    QString m_ipcPath;
    QString m_headerCfgPath;
    QString m_hwdecReason;
    double m_lastSyncedPos = -1.0;
    bool m_active = false;
    std::shared_ptr<SafeEmitter<DirectHdrLauncher>> m_emitter;
};

} // namespace luma
