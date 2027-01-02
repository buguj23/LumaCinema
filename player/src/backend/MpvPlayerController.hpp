#pragma once

#include "core/QmlSingletonSupport.hpp"

#include "audio/PipeWireController.hpp"
#include "backend/DirectHdrLauncher.hpp"
#include "backend/IMpvTransport.hpp"
#include "backend/MpvIpcBackendAdapter.hpp"
#include "backend/MpvOpenGlFallbackAdapter.hpp"
#include "backend/PlaybackRoutingPolicy.hpp"
#include "backend/PlaybackSession.hpp"
#include "core/DisplayColorProbe.hpp"
#include "core/HwDecRouter.hpp"
#include "core/PipelineDiagnostics.hpp"
#include "core/QueueTraversalPolicy.hpp"
#include "core/SafeDispatch.hpp"
#include "core/WaylandNativeBridge.hpp"
#include "display/VideoViewportItem.hpp"
#include "display/X11VideoChildWindow.hpp"
#include "gpu/VulkanTelemetry.hpp"
#include "sync/AvSyncArbiter.hpp"
#include "sync/CacheBudgetPolicy.hpp"
#include "video/ColorPipelineController.hpp"
#include "video/DecodePolicyEngine.hpp"
#include "video/FramePacer.hpp"
#include "video/ShaderChainManager.hpp"

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QRectF>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

struct mpv_handle;
struct mpv_event;
class QTimer;

namespace luma {

class HubClient;
struct NativePlaybackState;
class NativeVulkanContext;

// Lock-guarded render-thread frame-interval ring buffer shared with MpvRhiRenderer.
// Records CPU clocks near the end of render(), keeps the last 300 intervals, and ignores
// intervals outside 0.2..500 ms; it is not GPU execution or display-present timing.
class FrameTimingBuffer {
public:
    static constexpr size_t kWindow = 300;

    void record() {
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_hasLast) {
            const double ms = std::chrono::duration<double, std::milli>(now - m_last).count();
            if (ms > 0.2 && ms < 500.0) {
                m_intervals[m_head] = ms;
                m_head = (m_head + 1) % kWindow;
                if (m_count < kWindow) ++m_count;
            }
        }
        m_last = now;
        m_hasLast = true;
    }

    void reset() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_head = 0;
        m_count = 0;
        m_hasLast = false;
    }

    std::vector<double> snapshot() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::vector<double> out;
        out.reserve(m_count);
        for (size_t i = 0; i < m_count; ++i) {
            out.push_back(m_intervals[i]);
        }
        return out;
    }

private:
    mutable std::mutex m_mutex;
    std::array<double, kWindow> m_intervals{};
    size_t m_head = 0;
    size_t m_count = 0;
    std::chrono::steady_clock::time_point m_last{};
    bool m_hasLast = false;
};

class MpvPlayerController : public QObject, public IVideoEngine {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(Player)
    Q_PROPERTY(bool engineActive READ engineActive NOTIFY engineStateChanged)
    Q_PROPERTY(bool hasMedia READ hasMedia NOTIFY mediaStateChanged)
    Q_PROPERTY(bool paused READ paused NOTIFY playbackStateChanged)
    Q_PROPERTY(bool eofReached READ eofReached NOTIFY playbackStateChanged)
    Q_PROPERTY(bool isAudioOnly READ isAudioOnly NOTIFY mediaInfoChanged)
    Q_PROPERTY(bool isLiveStream READ isLiveStream NOTIFY mediaStateChanged)
    Q_PROPERTY(bool hasVideoFrame READ hasVideoFrame NOTIFY videoFrameChanged)
    Q_PROPERTY(QString hdrFormatTag READ hdrFormatTag NOTIFY mediaInfoChanged)
    Q_PROPERTY(double resumedFromSec READ resumedFromSec NOTIFY resumeHintChanged)
    Q_PROPERTY(double position READ position NOTIFY positionChanged)
    Q_PROPERTY(int positionSeconds READ positionSeconds NOTIFY positionSecondsChanged)
    Q_PROPERTY(double duration READ duration NOTIFY mediaStateChanged)
    Q_PROPERTY(double volume READ volume WRITE setVolume NOTIFY audioStateChanged)
    Q_PROPERTY(bool muted READ muted WRITE setMuted NOTIFY audioStateChanged)
    Q_PROPERTY(QString replayGainMode READ replayGainMode WRITE setReplayGainMode NOTIFY audioStateChanged)
    Q_PROPERTY(double speed READ speed WRITE setSpeed NOTIFY playbackStateChanged)
    Q_PROPERTY(QString currentPath READ currentPath NOTIFY mediaStateChanged)
    Q_PROPERTY(int currentSourceId READ currentSourceId NOTIFY mediaStateChanged)
    Q_PROPERTY(QString mediaTitle READ mediaTitle NOTIFY mediaStateChanged)
    Q_PROPERTY(QString backendMode READ backendMode NOTIFY backendChanged)
    Q_PROPERTY(bool directHdrActive READ directHdrActive NOTIFY backendChanged)
    Q_PROPERTY(bool videoHoleActive READ videoHoleActive NOTIFY backendChanged)
    Q_PROPERTY(bool externalDirectWindowActive READ externalDirectWindowActive NOTIFY backendChanged)
    Q_PROPERTY(bool nativeVideoEngineEnabled READ nativeVideoEngineEnabled WRITE setNativeVideoEngineEnabled NOTIFY nativeVideoEngineChanged)
    Q_PROPERTY(bool nativeVideoEngineAvailable READ nativeVideoEngineAvailable NOTIFY nativeVideoEngineChanged)
    Q_PROPERTY(bool nativeVideoEngineActive READ nativeVideoEngineActive NOTIFY nativeVideoEngineChanged)
    Q_PROPERTY(QString nativeVideoEngineReason READ nativeVideoEngineReason NOTIFY nativeVideoEngineChanged)
    Q_PROPERTY(QVariantMap nativeVideoEngineDiagnostics READ nativeVideoEngineDiagnostics NOTIFY nativeVideoEngineChanged)
    Q_PROPERTY(bool hwdecEnabled READ hwdecEnabled WRITE setHwdecEnabled NOTIFY mediaInfoChanged)
    Q_PROPERTY(QString endAction READ endAction WRITE setEndAction NOTIFY playbackStateChanged)
    Q_PROPERTY(QString screenshotMode READ screenshotMode WRITE setScreenshotMode NOTIFY playbackStateChanged)
    Q_PROPERTY(QString screenshotFormat READ screenshotFormat WRITE setScreenshotFormat NOTIFY playbackStateChanged)
    Q_PROPERTY(QString screenshotDir READ screenshotDir WRITE setScreenshotDir NOTIFY playbackStateChanged)
    Q_PROPERTY(bool deinterlace READ deinterlace WRITE setDeinterlace NOTIFY pictureChanged)
    Q_PROPERTY(int brightness READ brightness WRITE setBrightness NOTIFY pictureChanged)
    Q_PROPERTY(int contrast READ contrast WRITE setContrast NOTIFY pictureChanged)
    Q_PROPERTY(int saturation READ saturation WRITE setSaturation NOTIFY pictureChanged)
    Q_PROPERTY(int hue READ hue WRITE setHue NOTIFY pictureChanged)
    Q_PROPERTY(int gammaAdjust READ gammaAdjust WRITE setGammaAdjust NOTIFY pictureChanged)
    Q_PROPERTY(QString subCodepage READ subCodepage WRITE setSubCodepage NOTIFY timingOffsetChanged)
    Q_PROPERTY(QString preferredAudioLang READ preferredAudioLang WRITE setPreferredAudioLang NOTIFY audioStateChanged)
    Q_PROPERTY(QString preferredSubLang READ preferredSubLang WRITE setPreferredSubLang NOTIFY timingOffsetChanged)
    Q_PROPERTY(int localCacheMB READ localCacheMB WRITE setLocalCacheMB NOTIFY playbackStateChanged)
    Q_PROPERTY(int remoteCacheMB READ remoteCacheMB WRITE setRemoteCacheMB NOTIFY playbackStateChanged)
    Q_PROPERTY(QString queueLoopMode READ queueLoopMode WRITE setQueueLoopMode NOTIFY queueChanged)
    Q_PROPERTY(bool rifeEmbeddedSupported READ rifeEmbeddedSupported CONSTANT)

    // Cinema HDR Tone-Mapping, Look & Real Post-Processing Properties
    Q_PROPERTY(QString toneMode READ toneMode WRITE setToneMode NOTIFY enhanceChanged)
    Q_PROPERTY(QString toneMapping READ toneMapping WRITE setToneMapping NOTIFY enhanceChanged)
    Q_PROPERTY(QString gamutMode READ gamutMode WRITE setGamutMode NOTIFY enhanceChanged)
    // Distribution-grade Dual-Layer Color Management (Display Profile + Film Display Gamut)
    Q_PROPERTY(QString displayColorMode READ displayColorMode WRITE setDisplayColorMode NOTIFY colorManagementChanged)
    Q_PROPERTY(QString displayPrimaries READ displayPrimaries WRITE setDisplayPrimaries NOTIFY colorManagementChanged)
    Q_PROPERTY(QString displayTrc READ displayTrc WRITE setDisplayTrc NOTIFY colorManagementChanged)
    Q_PROPERTY(QString customIccPath READ customIccPath WRITE setCustomIccPath NOTIFY colorManagementChanged)
    Q_PROPERTY(QString filmGamutMode READ filmGamutMode WRITE setFilmGamutMode NOTIFY colorManagementChanged)
    Q_PROPERTY(QString sourcePrimariesOverride READ sourcePrimariesOverride WRITE setSourcePrimariesOverride NOTIFY colorManagementChanged)
    Q_PROPERTY(int shaderOutPrimaries READ shaderOutPrimaries NOTIFY colorManagementChanged)
    Q_PROPERTY(QString colorPipelineSummary READ colorPipelineSummary NOTIFY colorManagementChanged)
    Q_PROPERTY(QString effectiveTargetPrimaries READ effectiveTargetPrimaries NOTIFY colorManagementChanged)
    Q_PROPERTY(QString shaderPreset READ shaderPreset WRITE setShaderPreset NOTIFY enhanceChanged)
    Q_PROPERTY(QString interpolationMode READ interpolationMode WRITE setInterpolationMode NOTIFY enhanceChanged)
    Q_PROPERTY(bool mvtoolsAvailable READ mvtoolsAvailable NOTIFY enhanceChanged)
    Q_PROPERTY(bool rifeAvailable READ rifeAvailable NOTIFY enhanceChanged)
    Q_PROPERTY(bool nvofAvailable READ nvofAvailable NOTIFY enhanceChanged)
    Q_PROPERTY(double toneLiftFactor READ toneLiftFactor NOTIFY enhanceChanged)
    Q_PROPERTY(int hdrAnalysisMode READ hdrAnalysisMode WRITE setHdrAnalysisMode NOTIFY enhanceChanged)
    Q_PROPERTY(bool abSplitEnabled READ abSplitEnabled WRITE setAbSplitEnabled NOTIFY enhanceChanged)
    Q_PROPERTY(double abSplitPos READ abSplitPos WRITE setAbSplitPos NOTIFY enhanceChanged)
    Q_PROPERTY(bool enhanceEnabled READ enhanceEnabled WRITE setEnhanceEnabled NOTIFY enhanceChanged)
    Q_PROPERTY(double enhanceStrength READ enhanceStrength WRITE setEnhanceStrength NOTIFY enhanceChanged)
    Q_PROPERTY(double effectiveEnhanceStrength READ effectiveEnhanceStrength NOTIFY enhanceChanged)
    Q_PROPERTY(bool sdrToHdrEnabled READ sdrToHdrEnabled WRITE setSdrToHdrEnabled NOTIFY enhanceChanged)
    Q_PROPERTY(int sdrToHdrPeak READ sdrToHdrPeak WRITE setSdrToHdrPeak NOTIFY enhanceChanged)
    Q_PROPERTY(int hdrSaturation READ hdrSaturation WRITE setHdrSaturation NOTIFY enhanceChanged)
    Q_PROPERTY(bool hasActiveEnhancement READ hasActiveEnhancement NOTIFY enhanceChanged)
    Q_PROPERTY(bool postShaderNeeded READ postShaderNeeded NOTIFY enhanceChanged)
    Q_PROPERTY(bool hdrSubtitleDim READ hdrSubtitleDim WRITE setHdrSubtitleDim NOTIFY enhanceChanged)
    Q_PROPERTY(bool sdrEscapeOverride READ sdrEscapeOverride WRITE setSdrEscapeOverride NOTIFY colorManagementChanged)
    Q_PROPERTY(bool zeroCopyScanout READ zeroCopyScanout NOTIFY bitrateChanged)
    Q_PROPERTY(QString interopSyncMode READ interopSyncMode NOTIFY backendChanged)
    Q_PROPERTY(int fboCopiesPerFrame READ fboCopiesPerFrame NOTIFY backendChanged)
    Q_PROPERTY(int activeDecodeTier READ activeDecodeTier NOTIFY mediaInfoChanged)
    Q_PROPERTY(double presentationRefreshHz READ presentationRefreshHz NOTIFY bitrateChanged)

    // Picture geometry, full subtitle style panel, delays & queue
    Q_PROPERTY(QRectF videoRect READ videoRect NOTIFY videoRectChanged)
    Q_PROPERTY(QString aspectMode READ aspectMode WRITE setAspectMode NOTIFY pictureChanged)
    Q_PROPERTY(double videoZoom READ videoZoom WRITE setVideoZoom NOTIFY pictureChanged)
    Q_PROPERTY(int videoRotate READ videoRotate WRITE setVideoRotate NOTIFY pictureChanged)
    Q_PROPERTY(double subDelay READ subDelay WRITE setSubDelay NOTIFY timingOffsetChanged)
    Q_PROPERTY(double audioDelay READ audioDelay WRITE setAudioDelay NOTIFY timingOffsetChanged)
    Q_PROPERTY(double subScale READ subScale WRITE setSubScale NOTIFY timingOffsetChanged)
    Q_PROPERTY(int subPos READ subPos WRITE setSubPos NOTIFY timingOffsetChanged)
    Q_PROPERTY(QString subFont READ subFont WRITE setSubFont NOTIFY timingOffsetChanged)
    Q_PROPERTY(QString subColor READ subColor WRITE setSubColor NOTIFY timingOffsetChanged)
    Q_PROPERTY(double subBorderSize READ subBorderSize WRITE setSubBorderSize NOTIFY timingOffsetChanged)
    Q_PROPERTY(double subBgOpacity READ subBgOpacity WRITE setSubBgOpacity NOTIFY timingOffsetChanged)
    Q_PROPERTY(bool subAssPreserve READ subAssPreserve WRITE setSubAssPreserve NOTIFY timingOffsetChanged)
    Q_PROPERTY(QString secondarySubPos READ secondarySubPos WRITE setSecondarySubPos NOTIFY timingOffsetChanged)
    Q_PROPERTY(int seekStepSec READ seekStepSec WRITE setSeekStepSec NOTIFY timingOffsetChanged)
    Q_PROPERTY(int chapterIndex READ chapterIndex NOTIFY tracksChanged)
    Q_PROPERTY(QString chapterTitle READ chapterTitle NOTIFY tracksChanged)
    Q_PROPERTY(QString activeAudioDevice READ activeAudioDevice NOTIFY audioStateChanged)
    Q_PROPERTY(QString osdText READ osdText NOTIFY osdChanged)
    Q_PROPERTY(bool autoPlayNext READ autoPlayNext WRITE setAutoPlayNext NOTIFY queueChanged)
    Q_PROPERTY(int queueCount READ queueCount NOTIFY queueChanged)
    Q_PROPERTY(int queueIndex READ queueIndex NOTIFY queueChanged)
    Q_PROPERTY(QStringList queueTitles READ queueTitles NOTIFY queueChanged)
    Q_PROPERTY(bool hasNextInQueue READ hasNextInQueue NOTIFY queueChanged)
    Q_PROPERTY(QString nextQueueTitle READ nextQueueTitle NOTIFY queueChanged)

    // Custom GLSL Shader Chain (~/.local/share/lumacinema/shaders/) & A-B Loop
    Q_PROPERTY(QString customShadersDir READ customShadersDir CONSTANT)
    Q_PROPERTY(QStringList availableCustomShaders READ availableCustomShaders NOTIFY customShadersChanged)
    Q_PROPERTY(QStringList activeCustomShaders READ activeCustomShaders NOTIFY customShadersChanged)
    Q_PROPERTY(double abLoopA READ abLoopA NOTIFY abLoopChanged)
    Q_PROPERTY(double abLoopB READ abLoopB NOTIFY abLoopChanged)
    Q_PROPERTY(bool abLoopActive READ abLoopActive NOTIFY abLoopChanged)

    // Synced .lrc / embedded lyrics for Audio Stage
    Q_PROPERTY(QVariantList lyricsLines READ lyricsLines NOTIFY lyricsChanged)
    Q_PROPERTY(int currentLyricIndex READ currentLyricIndex NOTIFY currentLyricIndexChanged)
    Q_PROPERTY(bool hasLyrics READ hasLyrics NOTIFY lyricsChanged)

    // MediaInfo, Live Stats & Tracks
    Q_PROPERTY(QVariantMap mediaInfo READ mediaInfo NOTIFY mediaInfoChanged)
    Q_PROPERTY(double videoBitrateKbps READ videoBitrateKbps NOTIFY bitrateChanged)
    Q_PROPERTY(QVariantList bitrateHistory READ bitrateHistory NOTIFY bitrateChanged)
    Q_PROPERTY(QVariantMap liveStats READ liveStats NOTIFY bitrateChanged)
    Q_PROPERTY(QVariantList audioTracks READ audioTracks NOTIFY tracksChanged)
    Q_PROPERTY(QVariantList subtitleTracks READ subtitleTracks NOTIFY tracksChanged)
    Q_PROPERTY(QVariantList chapters READ chapters NOTIFY tracksChanged)
    Q_PROPERTY(int activeAudioTrack READ activeAudioTrack NOTIFY tracksChanged)
    Q_PROPERTY(int activeSubtitleTrack READ activeSubtitleTrack NOTIFY tracksChanged)
    Q_PROPERTY(int secondarySubtitleTrack READ secondarySubtitleTrack NOTIFY tracksChanged)
    Q_PROPERTY(QString hwdecActive READ hwdecActive NOTIFY mediaInfoChanged)
    Q_PROPERTY(QString hwdecDisplayLabel READ hwdecDisplayLabel NOTIFY mediaInfoChanged)
    Q_PROPERTY(bool hwdecUsingHardware READ hwdecUsingHardware NOTIFY mediaInfoChanged)
    Q_PROPERTY(QString hwdecReason READ hwdecReason NOTIFY mediaInfoChanged)
    Q_PROPERTY(bool seekPending READ seekPending NOTIFY seekPendingChanged)
    Q_PROPERTY(double seekTarget READ seekTarget NOTIFY seekPendingChanged)
    Q_PROPERTY(bool isRemoteMedia READ isRemoteMedia NOTIFY mediaStateChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY errorOccurred)
    Q_PROPERTY(QString lowVramWarning READ lowVramWarning NOTIFY lowVramWarningChanged)

public:
    LUMA_QML_SINGLETON_INSTANCE(MpvPlayerController)
    explicit MpvPlayerController(VulkanTelemetry *vulkan,
                                 PipeWireController *pipewire,
                                 DisplayColorProbe *displayColor = nullptr,
                                 QObject *parent = nullptr);
    ~MpvPlayerController() override;

    mpv_handle *rawHandle() const { return m_mpv; }
    std::shared_ptr<FrameTimingBuffer> timingBuffer() const { return m_timingBuf; }
    void ensureInitialized();

    bool engineActive() const { return m_engineActive; }
    bool hasMedia() const { return !m_currentPath.isEmpty(); }
    bool paused() const { return m_directHdrActive ? m_directLauncher->isPaused() : m_paused; }
    bool eofReached() const { return m_eofReached; }
    bool isAudioOnly() const { return m_isAudioOnly; }
    bool isLiveStream() const { return m_isLiveStream; }
    bool hasVideoFrame() const { return m_hasVideoFrame; }
    QString hdrFormatTag() const { return m_hdrFormatTag; }
    double resumedFromSec() const { return m_session.resumedFromSec(); }
    double position() const { return m_position; }
    int positionSeconds() const { return m_positionSeconds; }
    double duration() const { return m_duration; }
    double volume() const { return m_volume; }
    bool muted() const { return m_muted; }
    QString replayGainMode() const { return m_replayGainMode; }
    double speed() const { return m_speed; }
    QString currentPath() const { return m_currentPath; }
    int currentSourceId() const { return m_currentSourceId; }
    QString mediaTitle() const { return m_mediaTitle; }
    QString backendMode() const {
        if (nativePlaybackSelected()) return engineName();
        if (m_directHdrActive) {
            if (m_directLauncher) {
                switch (m_directLauncher->activeEmbedMode()) {
                case DirectEmbedMode::WaylandSubsurface:
                    return QStringLiteral("wayland-subsurface-vulkan-ipc");
                case DirectEmbedMode::X11Wid:
                    return QStringLiteral("x11-wid-vulkan-ipc");
                case DirectEmbedMode::ExternalWindow:
                default:
                    break;
                }
            }
            return QStringLiteral("cinema-direct-waylandvk");
        }
        switch (m_embeddedBackendKind.load(std::memory_order_acquire)) {
        case 1:
            return QStringLiteral("embedded-qquickrhi-vulkan-dmabuf16f");
        case 2:
            return QStringLiteral("embedded-qquickrhi-opengl-fbo16f");
        case 3:
            return QStringLiteral("embedded-qquickrhi-other");
        default: {
            const QByteArray qsg = qgetenv("QSG_RHI_BACKEND").trimmed().toLower();
            return (qsg == "opengl" || qsg == "gl")
                       ? QStringLiteral("embedded-qquickrhi-opengl-fbo16f (pending)")
                       : QStringLiteral("embedded-qquickrhi-vulkan-dmabuf16f (pending)");
        }
        }
    }
    void setEmbeddedBackendKind(int kind) { m_embeddedBackendKind.store(kind, std::memory_order_release); }
    bool directHdrActive() const { return m_directHdrActive; }
    bool videoHoleActive() const {
        return m_directHdrActive && m_directLauncher && m_directLauncher->isEmbeddedInWindow();
    }
    bool externalDirectWindowActive() const {
        return m_directHdrActive && m_directLauncher && !m_directLauncher->isEmbeddedInWindow();
    }
    IMpvTransport *activeTransport() const {
        if (m_ipcAdapter && m_ipcAdapter->isAvailable()) return m_ipcAdapter.get();
        if (m_openGlFallback && m_openGlFallback->isAvailable()) return m_openGlFallback.get();
        return nullptr;
    }
    DirectHdrLauncher *directLauncherForTest() const { return m_directLauncher; }
    X11VideoChildWindow *x11ChildWindowForTest() const { return m_x11ChildWindow; }
    void setDefaultPlaybackRouteOverrideForTest(std::optional<DefaultPlaybackRoute> route) {
        m_defaultRouteOverrideForTest = route;
    }
    QString lowVramWarning() const { return m_lowVramWarning; }
    bool hwdecEnabled() const { return m_hwdecEnabled; }
    QString endAction() const { return m_endAction; }
    QString screenshotMode() const { return m_screenshotMode; }
    QString screenshotFormat() const { return m_screenshotFormat; }
    QString screenshotDir() const { return m_screenshotDir; }
    bool deinterlace() const { return m_deinterlace; }
    int brightness() const { return m_brightness; }
    int contrast() const { return m_contrast; }
    int saturation() const { return m_saturation; }
    int hue() const { return m_hue; }
    int gammaAdjust() const { return m_gammaAdjust; }
    QString subCodepage() const { return m_subCodepage; }
    QString preferredAudioLang() const { return m_preferredAudioLang; }
    QString preferredSubLang() const { return m_preferredSubLang; }
    int localCacheMB() const { return m_localCacheMB; }
    int remoteCacheMB() const { return m_remoteCacheMB; }
    QString queueLoopMode() const { return m_queueLoopMode; }
    bool rifeEmbeddedSupported() const;

    QString toneMode() const { return m_toneMode; }
    QString toneMapping() const { return m_toneMapping; }
    QString gamutMode() const { return m_gamutMode; }
    QString displayColorMode() const { return m_displayColorMode; }
    QString displayPrimaries() const { return m_displayPrimaries; }
    QString displayTrc() const { return m_displayTrc; }
    QString customIccPath() const { return m_customIccPath; }
    QString filmGamutMode() const { return m_filmGamutMode; }
    QString sourcePrimariesOverride() const { return m_sourcePrimariesOverride; }
    int shaderOutPrimaries() const;
    QString colorPipelineSummary() const;
    QString effectiveTargetPrimaries() const;
    QString shaderPreset() const { return m_shaderPreset; }
    QString interpolationMode() const { return m_interpolationMode; }
    bool mvtoolsAvailable() const { return m_mvtoolsAvailable; }
    bool rifeAvailable() const { return m_rifeAvailable; }
    bool nvofAvailable() const { return m_nvofAvailable; }
    double toneLiftFactor() const;
    int hdrAnalysisMode() const { return m_hdrAnalysisMode; }
    bool abSplitEnabled() const { return m_abSplitEnabled; }
    double abSplitPos() const { return m_abSplitPos; }
    bool enhanceEnabled() const { return m_enhanceEnabled; }
    double enhanceStrength() const { return m_enhanceStrength; }
    double effectiveEnhanceStrength() const;
    bool sdrToHdrEnabled() const { return m_sdrToHdrEnabled; }
    int sdrToHdrPeak() const { return m_sdrToHdrPeak; }
    int hdrSaturation() const { return m_hdrSaturation; }
    bool hasActiveEnhancement() const;
    bool postShaderNeeded() const;
    bool hdrSubtitleDim() const { return m_hdrSubtitleDim; }
    bool sdrEscapeOverride() const { return m_sdrEscapeOverride; }
    bool zeroCopyScanout() const { return m_framePacer.stats().zeroCopyScanout; }
    QString interopSyncMode() const;
    int fboCopiesPerFrame() const;
    int activeDecodeTier() const { return static_cast<int>(m_decodePolicy.lastPlan().activeTier); }
    double presentationRefreshHz() const { return m_framePacer.stats().presentationRefreshHz; }

    QRectF videoRect() const { return m_videoRect; }
    QString aspectMode() const { return m_aspectMode; }
    double videoZoom() const { return m_videoZoom; }
    int videoRotate() const { return m_videoRotate; }
    double subDelay() const { return m_subDelay; }
    double audioDelay() const { return m_audioDelay; }
    double subScale() const { return m_subScale; }
    int subPos() const { return m_subPos; }
    QString subFont() const { return m_subFont; }
    QString subColor() const { return m_subColor; }
    double subBorderSize() const { return m_subBorderSize; }
    double subBgOpacity() const { return m_subBgOpacity; }
    bool subAssPreserve() const { return m_subAssPreserve; }
    QString secondarySubPos() const { return m_secondarySubPos; }
    int seekStepSec() const { return m_seekStepSec; }
    int chapterIndex() const { return m_chapterIndex; }
    QString chapterTitle() const { return m_chapterTitle; }
    QString activeAudioDevice() const { return m_activeAudioDevice; }
    QString osdText() const { return m_osdText; }
    bool autoPlayNext() const { return m_autoPlayNext; }
    int queueCount() const { return static_cast<int>(m_queuePaths.size()); }
    int queueIndex() const { return m_queueIndex; }
    QStringList queueTitles() const { return m_queueTitles; }
    bool hasNextInQueue() const { return m_queuePolicy.hasNext(m_queueIndex); }
    QString nextQueueTitle() const;
    void setQueueShuffleRng(QueueTraversalPolicy::BoundedRng rng);
    QString customShadersDir() const;
    QStringList availableCustomShaders() const { return m_availableCustomShaders; }
    QStringList activeCustomShaders() const { return m_activeCustomShaders; }
    double abLoopA() const { return m_abLoopA; }
    double abLoopB() const { return m_abLoopB; }
    bool abLoopActive() const { return m_abLoopA >= 0.0 && m_abLoopB > m_abLoopA; }

    QVariantMap mediaInfo() const { return m_mediaInfo; }
    QVariantList lyricsLines() const { return m_lyricsLines; }
    int currentLyricIndex() const { return m_currentLyricIndex; }
    bool hasLyrics() const { return !m_lyricsLines.isEmpty(); }
    double videoBitrateKbps() const { return m_videoBitrateKbps; }
    QVariantList bitrateHistory() const { return m_bitrateHistory; }
    QVariantMap liveStats() const { return m_liveStats; }
    QVariantList audioTracks() const { return m_audioTracks; }
    QVariantList subtitleTracks() const { return m_subtitleTracks; }
    QVariantList chapters() const { return m_chapters; }
    int activeAudioTrack() const { return m_activeAudioTrack; }
    int activeSubtitleTrack() const { return m_activeSubtitleTrack; }
    int secondarySubtitleTrack() const { return m_secondarySubtitleTrack; }
    QString hwdecActive() const { return m_hwdecActive; }
    QString hwdecDisplayLabel() const;
    bool hwdecUsingHardware() const;
    QString hwdecReason() const { return m_hwdecReason; }
    bool seekPending() const { return m_seekPending; }
    double seekTarget() const { return m_seekTarget; }
    bool isRemoteMedia() const {
        return m_currentPath.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive)
            || m_currentPath.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive)
            || m_currentPath.startsWith(QStringLiteral("dav://"), Qt::CaseInsensitive)
            || m_currentPath.startsWith(QStringLiteral("davs://"), Qt::CaseInsensitive)
            || m_currentPath.startsWith(QStringLiteral("rtsp://"), Qt::CaseInsensitive);
    }
    QString lastError() const { return m_lastError; }

    // Silent settings restore bracket (prevents OSD popups & redundant mpv writes on startup)
    Q_INVOKABLE void beginSettingsRestore() { m_suppressOsd = true; }
    Q_INVOKABLE void endSettingsRestore() {
        m_suppressOsd = false;
        m_settingsRestored = true;
    }
    bool settingsRestored() const { return m_settingsRestored; }

    // Playback commands (httpHeaders passed strictly in-memory via mpv http-header-fields!)
    Q_INVOKABLE void loadMedia(const QString &pathOrUrl,
                               double resumeSec = 0.0,
                               const QString &displayTitle = QString(),
                               const QStringList &httpHeaders = QStringList(),
                               int sourceId = 0,
                               bool liveStream = false,
                               double clipStartSec = 0.0,
                               double clipEndSec = 0.0,
                               const QString &logicalPath = QString());
    Q_INVOKABLE void loadMediaDirectHdr(const QString &pathOrUrl,
                                        double resumeSec = 0.0,
                                        const QString &displayTitle = QString(),
                                        const QStringList &httpHeaders = QStringList(),
                                        int sourceId = 0,
                                        bool liveStream = false,
                                        double clipStartSec = 0.0,
                                        double clipEndSec = 0.0,
                                        const QString &logicalPath = QString());
    Q_INVOKABLE void loadLiveChannel(const QString &url,
                                     const QString &channelName,
                                     const QString &userAgent = QString(),
                                     const QString &referrer = QString());
    Q_INVOKABLE void setQueue(const QStringList &paths,
                              const QStringList &titles,
                              int startIndex,
                              const QVariantList &sourceIds = QVariantList(),
                              const QVariantList &headersList = QVariantList(),
                              const QVariantList &clipStarts = QVariantList(),
                              const QVariantList &clipEnds = QVariantList(),
                              const QStringList &logicalPaths = QStringList());
    Q_INVOKABLE bool playNextInQueue();
    Q_INVOKABLE bool playPrevInQueue();
    Q_INVOKABLE bool playQueueIndex(int index);
    Q_INVOKABLE void togglePause();
    Q_INVOKABLE void setPaused(bool pause) override;
    Q_INVOKABLE void replayFromStart();
    Q_INVOKABLE void stop() override;
    Q_INVOKABLE void seekAbsolute(double seconds) override;
    VideoEngineKind engineKind() const override;
    bool supportsLibplacebo() const override {
        return nativePlaybackSelected() || (m_directHdrActive && m_directLauncher->activeVideoOutput() == QLatin1String("gpu-next"));
    }
    bool supportsDolbyVisionP7() const override { return false; }
    bool supportsVulkanDirectSurface() const override;
    bool nativeVideoEngineEnabled() const;
    bool nativeVideoEngineAvailable() const;
    bool nativeVideoEngineActive() const;
    QString nativeVideoEngineReason() const;
    QVariantMap nativeVideoEngineDiagnostics() const;
    Q_INVOKABLE void setNativeVideoEngineEnabled(bool enabled);
    void setNativeVideoEngineCliOverride(bool enabled);
    Q_INVOKABLE void restoreNativeVideoEnginePreference(bool enabled);
    PipeWireController *pipewireController() const { return m_pipewire; }
    bool nativePlaybackSelected() const;
    bool nativeTransitionPending() const;
    void setNativeVideoVulkanContext(std::shared_ptr<NativeVulkanContext> context);
    void setNativeVideoWindow(QQuickWindow *window);
    bool openMedia(const MediaOpenRequest &request) override;
    void applyHwdecOption(const QString &hwdecOption) override;
    void applyShaderChain(const QStringList &shaderPaths, bool linearDownscaling) override;
    VideoStreamSpec currentStreamSpec() const override { return buildCurrentVideoStreamSpec(); }
    Q_INVOKABLE void seekRelative(double deltaSeconds);
    Q_INVOKABLE void seekFraction(double frac);
    Q_INVOKABLE void frameStep();
    Q_INVOKABLE void frameBackStep();
    Q_INVOKABLE void setVolume(double vol);
    Q_INVOKABLE void setMuted(bool mute);
    Q_INVOKABLE void setReplayGainMode(const QString &mode);
    Q_INVOKABLE void setSpeed(double spd);
    Q_INVOKABLE void setHwdecEnabled(bool enabled);
    Q_INVOKABLE void setEndAction(const QString &action);
    Q_INVOKABLE void setScreenshotMode(const QString &mode);
    Q_INVOKABLE void setScreenshotFormat(const QString &fmt);
    Q_INVOKABLE void setScreenshotDir(const QString &dir);
    Q_INVOKABLE void setDeinterlace(bool enabled);
    Q_INVOKABLE void setBrightness(int v);
    Q_INVOKABLE void setContrast(int v);
    Q_INVOKABLE void setSaturation(int v);
    Q_INVOKABLE void setHue(int v);
    Q_INVOKABLE void setGammaAdjust(int v);
    Q_INVOKABLE void resetPictureAdjustments();
    Q_INVOKABLE void frameStepForward();
    Q_INVOKABLE void frameStepBackward();
    Q_INVOKABLE void setSubCodepage(const QString &cp);
    Q_INVOKABLE void setPreferredAudioLang(const QString &langs);
    Q_INVOKABLE void setPreferredSubLang(const QString &langs);
    Q_INVOKABLE void setLocalCacheMB(int mb);
    Q_INVOKABLE void setRemoteCacheMB(int mb);
    Q_INVOKABLE void setQueueLoopMode(const QString &mode);
    Q_INVOKABLE void removeQueueIndex(int index);
    Q_INVOKABLE void moveQueueItem(int fromIndex, int toIndex);
    Q_INVOKABLE void selectAudioTrack(int trackId);
    Q_INVOKABLE void selectSubtitleTrack(int trackId);
    Q_INVOKABLE void selectSecondarySubtitleTrack(int trackId);
    Q_INVOKABLE void addExternalSubtitle(const QString &path, bool asSecondary = false);
    Q_INVOKABLE void setSubDelay(double sec);
    Q_INVOKABLE void adjustSubDelay(double delta);
    Q_INVOKABLE void setAudioDelay(double sec);
    Q_INVOKABLE void adjustAudioDelay(double delta);
    Q_INVOKABLE void setSubScale(double scale);
    Q_INVOKABLE void setSubPos(int pos);
    Q_INVOKABLE void setSubFont(const QString &fontFamily);
    Q_INVOKABLE void setSubColor(const QString &hexColor);
    Q_INVOKABLE void setSubBorderSize(double px);
    Q_INVOKABLE void setSubBgOpacity(double opacity);
    Q_INVOKABLE void setSubAssPreserve(bool preserve);
    Q_INVOKABLE void setSecondarySubPos(const QString &posMode);
    Q_INVOKABLE void setSeekStepSec(int sec);
    Q_INVOKABLE void setAspectMode(const QString &mode);
    Q_INVOKABLE void setVideoZoom(double zoom);
    Q_INVOKABLE void setVideoRotate(int deg);
    Q_INVOKABLE void setAutoPlayNext(bool enabled);
    Q_INVOKABLE void suppressAutoPlayForCurrent();
    Q_INVOKABLE void prevChapter();
    Q_INVOKABLE void nextChapter();
    Q_INVOKABLE void selectChapter(int index);
    Q_INVOKABLE void selectAudioDevice(const QString &deviceName);
    Q_INVOKABLE void takeScreenshot(const QString &outputPath = QString());
    Q_INVOKABLE QString currentSubtitleText() const;
    Q_INVOKABLE void showOsd(const QString &text);
    Q_INVOKABLE void clearError();
    Q_INVOKABLE void flushProgress();
    Q_INVOKABLE void clearResumeHint();

    // Cinema Direct HDR native Wayland/Vulkan gpu-next handoff
    Q_INVOKABLE void launchCinemaDirectHdr();
    Q_INVOKABLE void stopCinemaDirectHdr();

    // Cinema HDR & Enhancement setters
    Q_INVOKABLE void setToneMode(const QString &mode);
    Q_INVOKABLE void setToneMapping(const QString &curve);
    Q_INVOKABLE void setGamutMode(const QString &mode);
    Q_INVOKABLE void setDisplayColorMode(const QString &mode);
    Q_INVOKABLE void setDisplayPrimaries(const QString &prim);
    Q_INVOKABLE void setDisplayTrc(const QString &trc);
    Q_INVOKABLE void setCustomIccPath(const QString &path);
    Q_INVOKABLE void setFilmGamutMode(const QString &mode);
    Q_INVOKABLE void setSourcePrimariesOverride(const QString &prim);
    Q_INVOKABLE void setShaderPreset(const QString &preset);
    Q_INVOKABLE void setInterpolationMode(const QString &mode);
    Q_INVOKABLE void ensureVapourSynthProbed();
    Q_INVOKABLE void setHdrAnalysisMode(int mode);
    Q_INVOKABLE void setAbSplitEnabled(bool enabled);
    Q_INVOKABLE void setAbSplitPos(double pos);
    Q_INVOKABLE void setEnhanceEnabled(bool enabled);
    Q_INVOKABLE void setEnhanceStrength(double strength);
    Q_INVOKABLE void setSdrToHdrEnabled(bool enabled);
    Q_INVOKABLE void setSdrToHdrPeak(int nits);
    Q_INVOKABLE void setHdrSaturation(int pct);
    Q_INVOKABLE void setHdrSubtitleDim(bool enabled);
    Q_INVOKABLE void setSdrEscapeOverride(bool enabled);
    Q_INVOKABLE void attachViewport(QObject *viewportObj);

    // Bottom-layer Wave 2B integration hooks
    void setHubClient(HubClient *hub) { m_hubClient = hub; }
    uint64_t activeProxyRevision() const { return m_activeProxyToken.isEmpty() ? 0 : m_proxyRevision; }
    void setWaylandBridge(WaylandNativeBridge *bridge);
    void setEnvironmentCapabilities(const EnvironmentCapabilities &env) { m_envCaps = env; }
    FramePacer *framePacer() { return &m_framePacer; }
    AvSyncArbiter *syncArbiter() { return &m_syncArbiter; }
    DecodePolicyEngine *decodePolicy() { return &m_decodePolicy; }
    uint64_t decodedFrameCount() const;
    bool captureDirectVideoFrame(const QString &outputPath, int timeoutMs = 3000);
    QRectF videoViewportGeometryInWindow() const;
    bool canUseWaylandSubsurface() const { return m_directLauncher && m_directLauncher->canUseWaylandSubsurface(); }
    WaylandSubsurfaceMpvHost *subsurfaceHost() const { return m_directLauncher ? m_directLauncher->subsurfaceHost() : nullptr; }
    void syncDirectSubsurfaceGeometry(const QRectF &logicalRect, double devicePixelRatio, bool visible) {
        if (m_directLauncher) {
            m_directLauncher->syncSubsurfaceGeometry(logicalRect, devicePixelRatio, visible);
        }
    }
    PipelineDiagnosticReport collectDiagnosticsReport(const QJsonObject &desktopSection = QJsonObject{},
                                                      int64_t startupMs = 0,
                                                      int64_t firstFrameMs = -1,
                                                      int qmlErrorCount = 0) const;

    // Custom GLSL Shader Manager & A-B Loop
    Q_INVOKABLE void refreshCustomShaders();
    Q_INVOKABLE void toggleCustomShader(const QString &name);
    Q_INVOKABLE void moveCustomShader(const QString &name, int delta);
    Q_INVOKABLE void setActiveCustomShaders(const QStringList &names);
    Q_INVOKABLE void clearCustomShaders();
    Q_INVOKABLE void openCustomShadersFolder();
    Q_INVOKABLE void cycleAbLoop();
    Q_INVOKABLE void clearAbLoop();

    // Static helpers (exposed for unit tests)
    static int scoreSubtitleLanguage(const QString &filename);
    static QStringList discoverExternalSubtitles(const QString &mediaPath);
    static bool isSafeShaderFilename(const QString &name);
    static QString resolveNvofPluginPathForTest() { return resolveNvofPluginPath(); }
    static int nvofResolveScanCountForTest();
    static void clearNvofPluginPathCacheForTest();
    static int vapourSynthFsScanCountForTest();
    static void resetVapourSynthFsScanCountForTest();
    static int customShaderScanCountForTest();
    static void resetCustomShaderScanCountForTest();
    int vapourSynthProbeStateForTest() const { return m_vsProbeState ? m_vsProbeState->load(std::memory_order_acquire) : 0; }
    void feedTimePosForTest(double rawPos);
    void flushPositionForTest(bool forceEmitSeconds = false) { flushPositionSignals(true, forceEmitSeconds); }

    // Instrumentation
    void setRenderContextReady(bool ready);
    Q_INVOKABLE void setStatsOverlayActive(bool active);
    QVariantMap dumpFrameTimings() const;
    QVariantMap inspectColorPipeline() const;
    QString shaderPath(const QString &filename) const;

signals:
    void nativeVideoEngineChanged();
    void engineStateChanged();
    void mediaStateChanged();
    void resumeHintChanged();
    void videoFrameChanged();
    void playbackStateChanged();
    void positionChanged();
    void positionSecondsChanged();
    void seekPendingChanged();
    void audioStateChanged();
    void backendChanged();
    void enhanceChanged();
    void colorManagementChanged();
    void pictureChanged();
    void videoRectChanged();
    void mediaInfoChanged();
    void bitrateChanged();
    void tracksChanged();
    void timingOffsetChanged();
    void osdChanged();
    void queueChanged();
    void customShadersChanged();
    void abLoopChanged();
    void lyricsChanged();
    void currentLyricIndexChanged();
    void errorOccurred(const QString &msg);
    void lowVramWarningChanged();
    void hdrSplashTriggered(const QString &formatTag);
    void progressSnapshot(const QString &path, const QString &title, double position, double duration, int sourceId);
    void playbackFinished(const QString &path, double position, double duration, int sourceId);
    void queueRemoteItemRequested(const QString &path, const QString &title, int sourceId);
    void closePlayerRequested();
    void firstFrameRendered();

private slots:
    void drainMpvEvents();
    void applyPipeWireAudioConfig();
    void onAlsaDevicePauseReleased(int cardIndex);
    void onAlsaDevicePreempted(int cardIndex);

private:
    void initializeNativePlayback();
    void ensureNativeProbeSurface();
    void cancelNativePlayback();
    QString nativeCompatibilityReason(const PlaybackSession::Request &request) const;
    bool tryNativePlayback(const PlaybackSession::Request &request, bool paused = false);
    void startNativePlayback(PlaybackSession::Request request);
    void continueNativeTransition();
    void requestNativeFallback(const QString &reason);
    bool deferNativeUnsupported(const QString &key, std::function<void()> action);
    bool filterNativeMpvEvent(const mpv_event &event);
    void nativeFallbackFileLoaded();
    int mpvTrackIdForNativeStream(const QVariantList &tracks, int streamIndex) const;
    void refreshNativeMetadata();
    void applyNativeRenderSettings();
    std::unique_ptr<NativePlaybackState> m_native;
    void initMpv();
    uint64_t nextAsyncPropertyReplyId();
    void mpvSetStringAsync(const char *prop,
                           const QByteArray &value,
                           std::function<void(int)> onReply = {});
    void mpvSetStringAsync(const char *prop,
                           const char *value,
                           std::function<void(int)> onReply = {});
    void mpvSetStringAsync(const char *prop,
                           const QString &value,
                           std::function<void(int)> onReply = {});
    void mpvSetStringListAsync(const char *prop,
                               const QStringList &values,
                               std::function<void(int)> onReply = {});
    void mpvGetAsync(const char *prop,
                     int format,
                     std::function<void(int, const QVariant &)> onReply);
    void requestLiveStatsSnapshotAsync(bool seedInitialHistory);
    void probeSidecarArtworkAsync(const QString &mediaPath, uint64_t generation);
    void applyOsdDimensionsMap(const QVariantMap &d);
    void rebuildTracksFromCache();
    void syncTimers();
    void applyCinemaToneCurve();
    void applyColorManagement();
    void applySubtitleStyle();
    void applyShaderPreset();
    void applyCustomShaders();
    void applyInterpolationMode();
    ResolvedShaderChain resolveUnifiedShaderChain(bool forIpc) const;
    void resolveInterpolationSpec(bool forIpc,
                                  QString *effectiveModeOut,
                                  QString *scriptOut,
                                  QString *vfSpecOut,
                                  QString *nvofPluginOut) const;
    DirectEmbedMode resolveDirectEmbedMode() const;
    DefaultPlaybackRoute evaluateDefaultPlaybackRoute(const PlaybackSession::Request &req,
                                                      bool forceEmbeddedFallback) const;
    void loadMediaInternal(const QString &pathOrUrl,
                           double resumeSec,
                           const QString &displayTitle,
                           const QStringList &httpHeaders,
                           int sourceId,
                           bool liveStream,
                           double clipStartSec,
                           double clipEndSec,
                           const QString &logicalPath,
                           bool forceEmbeddedFallback);
    void launchCinemaDirectHdrInternal(bool autoRoutedSubsurface);
    void syncViewportHoleState();
    QString buildH273ColorUserData() const;
    QStringList resolvePresetShaderPaths(bool vulkanDp4aCapable) const;
    static QString resolveNvofPluginPath();
    void probeVapourSynthCapabilitiesAsync();
    void refreshCustomShadersAsync();
    void applyDiscoveredCustomShaders(const QStringList &found);
    bool isVsInterpolationActive() const;
    void autoDiscoverExternalSubtitles();
    void loadSyncedLyrics(const QString &mediaPath);
    void updateCurrentLyricIndex();
    void applyPositionUpdate(double newPos, bool forceEmitPosition = false, bool forceEmitSeconds = false);
    void flushPositionSignals(bool forceEmitPosition = true, bool forceEmitSeconds = false);
    void resetPositionState(double pos, bool emitSignals);
    QStringList resolveActiveCustomShaderPaths() const;
    void resetAbLoopSilent();
    void refreshMediaInfo();
    void refreshTracksAndChapters();
    void refreshVideoRect();
    void applyHwDecRouting(const QString &codec);
    void reportLowVramWarning(const QString &msg);
    void loadMediaDirectToMpv(const PlaybackSession::Request &req, bool preciseResume = false, std::optional<bool> paused = {});
    bool resolveSessionStream(const PlaybackSession::Request &req, bool directHdr);
    void stopDirectPlayback(bool waitSynchronously = false);
    void detachAlsaAudioOutput();
    void reattachAudioAfterPauseRelease();
    int resolveNextPreQueueIndex() const;
    bool canPreQueueIndex(int index,
                          QString *targetOut,
                          QString *safePathOut,
                          QString *titleOut,
                          int *sourceIdOut,
                          QStringList *headersOut) const;
    void syncGaplessPreQueue();
    void clearPreQueuedEntries(bool clearMpvPlaylist);
    void commitPreQueuedTransition();
    StreamAudioSpec buildCurrentStreamAudioSpec() const;
    VideoStreamSpec buildCurrentVideoStreamSpec() const;
    ColorPipelineDecision computeColorDecision(bool surfaceSupportsHdr) const;
    QString buildDirectShaderOpts() const;
    static bool isAudioPath(const QString &path);
    static bool detectLiveUrl(const QString &path);

    PlaybackSession::Request makeSessionRequest(const QString &pathOrUrl,
                                                double resumeSec,
                                                const QString &displayTitle,
                                                const QStringList &httpHeaders,
                                                int sourceId,
                                                bool liveStream,
                                                double clipStartSec = 0.0,
                                                double clipEndSec = 0.0,
                                                const QString &logicalPath = QString()) const;
    double activeClipStartSec() const;
    double activeClipEndSec() const;
    bool isBoundedClipActive() const;
    void resetSessionMetadata(bool embedded);
    void resetQueueState();
    bool playQueueIndexInternal(int index, bool fromPolicy, const QString &osdPrefix = QString());
    void handleEndOfFileQueuePolicy();
    bool consumeQueueLoadMatch(const QString &pathOrUrl,
                               int sourceId,
                               double clipStartSec,
                               double clipEndSec,
                               const QString &logicalPath);
    PlaybackSession m_session;

    mpv_handle *m_mpv = nullptr;
    bool m_mpvInitialized = false;
    uint64_t m_nextAsyncReplyId = 100000;
    QHash<uint64_t, std::function<void(int, const QVariant &)>> m_pendingGetReplies;
    QHash<uint64_t, std::function<void(int)>> m_pendingSetReplies;
    bool m_statsBatchInFlight = false;
    uint64_t m_statsBatchGeneration = 0;
    uint64_t m_mediaInfoBatchSeq = 0;
    bool m_hdrSplashEmittedForSession = false;
    bool m_sidecarArtProbedForSession = false;
    QString m_cachedSidecarArtUrl;
    QVariantList m_rawTrackList;
    QString m_currentSubtitleText;
    QSet<QString> m_autoDiscoveredSubPaths;
    QString m_embeddedOutGamma;
    std::atomic<uint64_t> m_estimatedFrameNumber{0};
    qint64 m_cachedFrameDropCount = 0;
    double m_cachedEstimatedVfFps = 0.0;
    VulkanTelemetry *m_vulkan = nullptr;
    PipeWireController *m_pipewire = nullptr;
    DisplayColorProbe *m_displayColor = nullptr;
    HubClient *m_hubClient = nullptr;
    QPointer<WaylandNativeBridge> m_waylandBridge;
    QPointer<VideoViewportItem> m_viewportItem;
    DirectHdrLauncher *m_directLauncher = nullptr;
    std::unique_ptr<MpvIpcBackendAdapter> m_ipcAdapter;
    std::unique_ptr<MpvOpenGlFallbackAdapter> m_openGlFallback;
    X11VideoChildWindow *m_x11ChildWindow = nullptr;
    std::shared_ptr<SafeEmitter<MpvPlayerController>> m_emitter;
    std::shared_ptr<FrameTimingBuffer> m_timingBuf;
    DecodePolicyEngine m_decodePolicy;
    FramePacer m_framePacer;
    AvSyncArbiter m_syncArbiter;
    EnvironmentCapabilities m_envCaps;
    AudioRoutePlan m_lastAudioRoute;
    DspCompileResult m_lastDspCompile;
    SyncDecision m_lastSyncDecision;
    ColorPipelineDecision m_lastColorDecision;
    int m_lastCacheBudgetMB = 64;
    QString m_activeProxyToken;
    uint64_t m_proxyRevision = 0;
    std::atomic<uint64_t> m_presentedFrames{0};
    bool m_firstFrameEmittedForLoad = false;
    bool m_sdrEscapeOverride = false;
    std::atomic<int> m_embeddedBackendKind{0}; // 0 pending, 1 Vulkan dma-buf, 2 OpenGL FBO, 3 other

    bool m_engineActive = false;
    bool m_renderContextReady = false;
    bool m_suppressOsd = false;
    bool m_settingsRestored = false;
    QString m_currentPath;
    int m_currentSourceId = 0;
    struct PendingScreenshot {
        QString path;
        QString mode;
    };
    QHash<uint64_t, PendingScreenshot> m_pendingScreenshots;
    uint64_t m_nextScreenshotReplyId = 1001;
    QString m_mediaTitle;
    bool m_paused = true;
    bool m_eofReached = false;
    bool m_eofReported = false;
    bool m_isAudioOnly = false;
    bool m_isLiveStream = false;
    bool m_hasVideoFrame = false;
    QString m_hdrFormatTag;
    double m_position = 0.0;
    double m_lastEmittedPosition = -1.0;
    QElapsedTimer m_lastPositionEmitTimer;
    int m_positionSeconds = 0;
    bool m_forceNextPositionEmit = true;
    double m_duration = 0.0;
    double m_rawDuration = 0.0;
    double m_volume = 100.0;
    bool m_muted = false;
    QString m_replayGainMode = QStringLiteral("no");
    double m_speed = 1.0;
    bool m_directHdrActive = false;
    bool m_autoSubsurfaceLaunchPending = false;
    std::optional<DefaultPlaybackRoute> m_defaultRouteOverrideForTest;
    QString m_lowVramWarning;
    bool m_suppressDirectReturn = false;
    bool m_hwdecEnabled = true;
    QString m_endAction = QStringLiteral("pause");
    QString m_screenshotMode = QStringLiteral("save");
    QString m_screenshotFormat = QStringLiteral("png");
    QString m_screenshotDir;
    bool m_deinterlace = false;
    int m_brightness = 0;
    int m_contrast = 0;
    int m_saturation = 0;
    int m_hue = 0;
    int m_gammaAdjust = 0;
    QString m_subCodepage = QStringLiteral("auto");
    QString m_preferredAudioLang = QStringLiteral("ja,jpn,zh,chi,en,eng");
    QString m_preferredSubLang = QStringLiteral("zh,chi,chs,cht,zho,en,eng");
    int m_localCacheMB = 64;
    int m_remoteCacheMB = 192;
    QString m_queueLoopMode = QStringLiteral("off");

    // Cinema HDR Tone Look & Enhance state
    QString m_toneMode = QStringLiteral("standard");
    QString m_toneMapping = QStringLiteral("spline");
    QString m_gamutMode = QStringLiteral("perceptual");
    QString m_displayColorMode = QStringLiteral("auto"); // "auto" | "icc" | "manual"
    QString m_displayPrimaries = QStringLiteral("auto"); // "auto" | "bt.709" | "display-p3" | "dci-p3" | "adobe" | "bt.2020"
    QString m_displayTrc = QStringLiteral("auto");       // "auto" | "bt.1886" | "srgb" | "gamma2.2" | "gamma2.4" | "pq" | "hlg"
    QString m_customIccPath;
    QString m_filmGamutMode = QStringLiteral("reference"); // "reference" | "cinema_p3" | "native"
    QString m_sourcePrimariesOverride = QStringLiteral("auto"); // "auto" | "bt.709" | "display-p3" | "dci-p3" | "bt.2020"
    QString m_shaderPreset = QStringLiteral("none");
    QString m_interpolationMode = QStringLiteral("off");
    bool m_mvtoolsAvailable = false;
    bool m_rifeAvailable = false;
    bool m_nvofAvailable = false;
    bool m_vsNvofPluginReady = false;
    std::shared_ptr<std::atomic<int>> m_vsProbeState = std::make_shared<std::atomic<int>>(0); // 0=Idle, 1=InFlight, 2=Done
    std::shared_ptr<std::atomic<bool>> m_customShadersScanned = std::make_shared<std::atomic<bool>>(false);
    int m_hdrAnalysisMode = 0;
    bool m_abSplitEnabled = false;
    double m_abSplitPos = 0.5;
    bool m_enhanceEnabled = false;
    double m_enhanceStrength = 0.50;
    bool m_sdrToHdrEnabled = false;
    int m_sdrToHdrPeak = 500;
    int m_hdrSaturation = 0;
    bool m_hdrSubtitleDim = true;
    QString m_directOutGamma;
    QString m_directOutPrimaries;
    double m_directOutMaxLuma = 0.0;

    QRectF m_videoRect{0.0, 0.0, 1.0, 1.0};
    QString m_aspectMode = QStringLiteral("auto");
    double m_videoZoom = 0.0;
    int m_videoRotate = 0;

    QVariantMap m_mediaInfo;
    double m_videoBitrateKbps = 0.0;
    QVariantList m_bitrateHistory;
    QVariantMap m_liveStats;
    QVariantList m_audioTracks;
    QVariantList m_subtitleTracks;
    QVariantList m_chapters;
    int m_activeAudioTrack = 0;
    int m_activeSubtitleTrack = 0;
    int m_secondarySubtitleTrack = 0;
    QString m_hwdecActive = QStringLiteral("software");
    QString m_hwdecReason;
    QString m_lastError;
    bool m_seekPending = false;
    double m_seekTarget = -1.0;

    double m_subDelay = 0.0;
    double m_audioDelay = 0.0;
    double m_subScale = 1.0;
    int m_subPos = 96;
    QString m_subFont = QStringLiteral("Noto Sans CJK SC");
    QString m_subColor = QStringLiteral("#FFFFFF");
    double m_subBorderSize = 2.2;
    double m_subBgOpacity = 0.0;
    bool m_subAssPreserve = true;
    QString m_secondarySubPos = QStringLiteral("top");
    int m_seekStepSec = 10;
    int m_chapterIndex = -1;
    QString m_chapterTitle;
    QString m_activeAudioDevice = QStringLiteral("auto");
    QString m_appliedMpvAo = QStringLiteral("pipewire,pulse,alsa");
    bool m_alsaDetachedForPause = false;
    QString m_osdText;
    bool m_autoPlayNext = true;
    bool m_autoPlaySuppressedForCurrent = false;
    QStringList m_queuePaths;
    QStringList m_queueTitles;
    QList<int> m_queueSourceIds;
    QList<QStringList> m_queueHeaders;
    QList<double> m_queueClipStarts;
    QList<double> m_queueClipEnds;
    QStringList m_queueLogicalPaths;
    int m_queueIndex = -1;
    QueueTraversalPolicy m_queuePolicy;
    bool m_queueLoadPending = false;
    bool m_preservingQueue = false;
    int m_preQueuedQueueIndex = -1;
    QString m_preQueuedTarget;
    QString m_preQueuedSafePath;
    QString m_preQueuedTitle;
    int m_preQueuedSourceId = 0;
    QStringList m_preQueuedHeaders;
    bool m_preQueuedTransitionPending = false;
    QStringList m_availableCustomShaders;
    QStringList m_activeCustomShaders;
    double m_abLoopA = -1.0;
    double m_abLoopB = -1.0;
    QVariantList m_lyricsLines;
    int m_currentLyricIndex = -1;

    QTimer *m_osdTimer = nullptr;
    QTimer *m_progressTimer = nullptr;
    QTimer *m_bitrateTimer = nullptr;
    QTimer *m_renderReadyGuardTimer = nullptr;
    QTimer *m_seekPendingGuardTimer = nullptr;
    QTimer *m_idleTrimTimer = nullptr;
    bool m_statsOverlayActive = false;
    QString m_lastProgressSnapshotPath;
    double m_lastProgressSnapshotPos = -1.0;
    QElapsedTimer m_lastProgressSnapshotTimer;
};

} // namespace luma
