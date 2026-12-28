#pragma once

#include "core/SafeDispatch.hpp"

#include <QByteArray>
#include <QJsonArray>
#include <QList>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <memory>

class QLocalSocket;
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
    QString targetColorspaceHint; // "auto" | "yes" | "no"
    QString targetPrim;           // ""/"auto" | "bt.709" | "display-p3" | "dci-p3" | "adobe" | "bt.2020"
    QString targetTrc;            // ""/"auto" | "bt.1886" | "srgb" | "gamma2.2" | "gamma2.4" | "pq" | "hlg"
    QString iccProfilePath;       // explicit ICC path when libplacebo 3D LUT profiling is active
    QString sourcePrimariesOverride; // ""/"auto" | "bt.709" | "display-p3" | "dci-p3" | "bt.2020"
    QString shaderPreset;
    QString interpolationMode;
    QString interpScriptFile;
    QString interpColorUserData;
    QStringList presetShaderFiles;
    double volume = 100.0;
    bool muted = false;
    QString replayGainMode;
    double speed = 1.0;
    double subDelay = 0.0;
    double audioDelay = 0.0;
    double subScale = 1.0;
    int subPos = 96;
    QString subFont;
    QString subColor;
    double subBorderSize = 2.2;
    double subBgOpacity = 0.0;
    bool subAssPreserve = true;
    int secondarySubtitleTrack = 0;
    QString secondarySubPos;
    bool hdrSubtitleDim = true;
    bool isHdr = false;
    bool sdrToHdrEnabled = false;
    int sdrToHdrPeak = 500;
    QString aspectMode;
    double videoZoom = 0.0;
    int videoRotate = 0;
    double startPosition = 0.0;
    int activeAudioTrack = 0;
    int activeSubtitleTrack = 0;
    bool subtitleExplicitlyDisabled = false;
    QString audioDevice;
    QString spdifOption;
    QString audioFilter;
    QString shaderFile;
    QStringList customShaderFiles;
    QString shaderOpts;
};

// Dedicated subprocess & IPC manager for Cinema Direct HDR (mpv --vo=gpu-next):
// - Probes & caches healthy system mpv binary ASYNCHRONOUSLY off the GUI thread (ZERO main-thread stall!)
// - Non-blocking launch() with unique per-generation IPC sockets (ZERO stop(true) freeze!)
// - Passes HTTP auth headers strictly via atomic 0600 temp include file (ZERO TOCTOU, ZERO config injection!)
// - Full mpv v0.42+ Wayland wp_color_management_v1 dynamic HDR (target-colorspace-hint-mode=source-dynamic),
//   native linear HDR subtitle dimming (sub-hdr-peak=sdr), neural GLSL & RIFE/MVTools VapourSynth support
class DirectHdrLauncher : public QObject {
    Q_OBJECT

public:
    explicit DirectHdrLauncher(QObject *parent = nullptr);
    ~DirectHdrLauncher() override;

    bool isActive() const { return m_active; }
    bool isPaused() const { return m_paused; }
    QString lastHwdecReason() const { return m_hwdecReason; }

    // VapourSynth interpolation filters operate on the whole filter graph and, on
    // precise seeks, mpv has to run them over every frame from the preceding GOP
    // keyframe before the seek target reaches the screen. With RIFE/MVTools/NVOF
    // that stalls the external window for tens of seconds on mid-range GPUs and
    // breaks Direct HDR's zero-copy scanout path. Default to mpv's lightweight
    // oversample interpolation in Direct HDR; opt in to VapourSynth via
    // LUMA_DIRECT_HDR_VS_INTERP=1.
    static QString effectiveInterpolationMode(const QString &requestedMode, bool rifeAvailable,
                                              bool nvofAvailable, bool mvtoolsAvailable,
                                              bool allowVsInterp) {
        if (requestedMode == QStringLiteral("rife") || requestedMode == QStringLiteral("nvof")
            || requestedMode == QStringLiteral("mvtools")) {
            if (allowVsInterp) {
                if (requestedMode == QStringLiteral("rife") && rifeAvailable) {
                    return requestedMode;
                }
                if (requestedMode == QStringLiteral("nvof") && nvofAvailable) {
                    return requestedMode;
                }
                if (requestedMode == QStringLiteral("mvtools") && mvtoolsAvailable) {
                    return requestedMode;
                }
            }
            return QStringLiteral("oversample");
        }
        if (requestedMode == QStringLiteral("oversample") || requestedMode == QStringLiteral("off")) {
            return requestedMode;
        }
        return QStringLiteral("off");
    }

    bool launch(const DirectHdrLaunchParams &params, QString *errorOut = nullptr);
    void stop(bool waitSynchronously = false);
    void pushShaderOptsAsync(const QString &shaderOpts);
    void sendCommandAsync(const QJsonArray &command);
    void setPausedAsync(bool pause);
    void seekAbsoluteAsync(double seconds);
    void seekRelativeAsync(double deltaSeconds);
    void setVolumeAsync(double vol);
    void setMutedAsync(bool mute);
    void setSpeedAsync(double spd);

signals:
    void activeChanged(bool active);
    void pausedChanged(bool paused);
    void positionSynced(double positionSec, bool finalSync);
    void telemetrySynced(const QVariantMap &telemetry);
    void processError(const QString &message);

private:
    static void prewarmMpvBinaryAsync();
    static QString findWorkingMpvBinary(QString *diagOut = nullptr);
    static QString sanitizeHeaderValue(const QString &raw);
    static bool writePrivateFile0600(const QString &path, const QByteArray &data);
    void ensureIpcConnected();
    void resetIpcSocket();
    void flushIpcQueue();
    void onIpcReadyRead();
    void pollStateAsync();
    void cleanupTempFiles();

    QProcess *m_proc = nullptr;
    QLocalSocket *m_ipcSock = nullptr;
    QByteArray m_ipcReadBuf;
    QList<QByteArray> m_ipcQueue;
    QTimer *m_pollTimer = nullptr;
    QTimer *m_ipcConnectTimer = nullptr;
    QString m_ipcPath;
    QString m_headerCfgPath;
    QString m_hwdecReason;
    double m_lastSyncedPos = -1.0;
    uint64_t m_launchGen = 0;
    bool m_active = false;
    bool m_paused = false;
    std::shared_ptr<SafeEmitter<DirectHdrLauncher>> m_emitter;
};

} // namespace luma
