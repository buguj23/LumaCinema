#pragma once

#include <QString>
#include <QStringList>
#include <cstdint>

namespace luma {

enum class VideoEngineKind {
    MpvGlInterop,       // Stage 1 embedded: libmpv vo=libmpv -> VulkanRingInterop / OpenGL ring
    MpvExternalGpuNext, // Isolated external mpv --vo=gpu-next (DirectHdrLauncher fallback)
    MpvExternalLegacyGpu,
    PlaceboVulkanNative,
    PlaceboOpenGlNative
};

inline QString videoEngineKindToString(VideoEngineKind kind) {
    switch (kind) {
    case VideoEngineKind::MpvGlInterop: return QStringLiteral("libmpv_gl_interop");
    case VideoEngineKind::MpvExternalGpuNext: return QStringLiteral("mpv_external_gpu_next");
    case VideoEngineKind::MpvExternalLegacyGpu: return QStringLiteral("mpv_external");
    case VideoEngineKind::PlaceboVulkanNative: return QStringLiteral("libplacebo_native");
    case VideoEngineKind::PlaceboOpenGlNative: return QStringLiteral("libplacebo_native_opengl");
    }
    return QStringLiteral("unknown");
}

struct VideoStreamSpec {
    QString codec;
    QString profile;
    int width = 0;
    int height = 0;
    int bitDepth = 8;
    QString chroma = QStringLiteral("420");
    QString pixelFormat;
    double fps = 0.0;
    QString primaries = QStringLiteral("bt.709");
    QString gamma = QStringLiteral("bt.1886");
    QString hdrFormat; // "", "HDR10", "HDR10+", "HLG", "Dolby Vision P5", "Dolby Vision P7", "Dolby Vision P8"
    bool isHdr = false;
    bool hasDolbyVision = false;
    int dolbyVisionProfile = 0;
    double sigPeak = 1.0;
    double maxCll = 0.0;
    double maxFall = 0.0;
};

struct MediaOpenRequest {
    QString targetUri;
    QString displayTitle;
    QStringList httpHeaders;
    double startPositionSec = 0.0;
    bool liveStream = false;
    bool muted = false;
    bool confinedProxy = false;
};

// Clean engine seam decoupling session/UI/policy layers from concrete playback engines.
// Supports both MpvVideoEngine (Phase A-C) and PlaceboCinemaEngine (Phase D) identically.
class IVideoEngine {
public:
    virtual ~IVideoEngine() = default;

    virtual VideoEngineKind engineKind() const = 0;
    virtual QString engineName() const { return videoEngineKindToString(engineKind()); }
    virtual bool supportsLibplacebo() const = 0;
    virtual bool supportsDolbyVisionP7() const = 0;
    virtual bool supportsVulkanDirectSurface() const = 0;

    virtual bool openMedia(const MediaOpenRequest &request) = 0;
    virtual void stop() = 0;
    virtual void setPaused(bool paused) = 0;
    virtual void seekAbsolute(double seconds) = 0;
    virtual void applyHwdecOption(const QString &hwdecOption) = 0;
    virtual void applyShaderChain(const QStringList &shaderPaths, bool linearDownscaling) = 0;

    virtual VideoStreamSpec currentStreamSpec() const = 0;
};

} // namespace luma
