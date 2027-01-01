#pragma once

#include "NativeMediaDecoder.hpp"

#include <functional>
#include <limits>
#include <mutex>

namespace luma {

class NativeVulkanContext;

enum class NativeTargetColorSpace {
    SdrBt709,
    SdrDisplayP3,
    Hdr10Pq,
    HdrHlg,
};

struct NativeRenderSettings {
    QString toneMapping = QStringLiteral("spline");
    QString gamutMapping = QStringLiteral("perceptual");
    QStringList shaderPaths;
    QByteArray iccProfile;
    QByteArray lutCubeData;
    QString lutCubePath;
    bool linearDownscaling = true;
    bool deband = false;
    QString ditherMethod = QStringLiteral("fruit");
    int ditherDepth = 8;
    float contrastRecovery = 0.0f;
    bool peakDetection = true;
    bool mapDovi = true;
    NativeTargetColorSpace targetColorSpace = NativeTargetColorSpace::SdrBt709;
    float targetMaxLuma = 100.0f;
    bool hdrScanoutActive = false;
    uint64_t revision = 0;
};

struct NativeRenderSnapshot {
    std::shared_ptr<const NativeVideoFrame> frame;
    NativeRenderSettings settings;
    std::shared_ptr<NativeVulkanContext> vulkan;
    uint64_t generation = 0;
    bool active = false;
    uint64_t probeRevision = 0;
    bool probeEnabled = false;
};

struct NativeSurfaceCapability {
    uint64_t revision = 0;
    bool enabled = false;
    bool probed = false;
    bool available = false;
    VideoEngineKind kind = VideoEngineKind::PlaceboOpenGlNative;
    QString reason = QStringLiteral("Experimental native engine is disabled");
    QVariantMap details;

    QVariantMap diagnostics() const {
        return {{QStringLiteral("revision"), static_cast<qulonglong>(revision)},
            {QStringLiteral("enabled"), enabled}, {QStringLiteral("probed"), probed},
            {QStringLiteral("available"), available}, {QStringLiteral("reason"), reason},
            {QStringLiteral("backend"), available ? videoEngineKindToString(kind) : QStringLiteral("none")},
            {QStringLiteral("details"), details}};
    }
};

class NativeVideoBridge {
public:
    NativeRenderSnapshot snapshot() const {
        std::lock_guard lock(m_mutex);
        return m_snapshot;
    }

    void reset(uint64_t generation, bool active) {
        std::lock_guard lock(m_mutex);
        m_snapshot.frame.reset();
        m_snapshot.generation = generation;
        m_snapshot.active = active;
        m_renderReady = false;
        m_renderedZeroCopyImport = false;
        m_renderedSerial = 0;
        m_lastPresentedSerial = std::numeric_limits<uint64_t>::max();
    }

    void setFrame(std::shared_ptr<const NativeVideoFrame> frame) {
        std::lock_guard lock(m_mutex);
        if (m_snapshot.active && frame && frame->generation == m_snapshot.generation) m_snapshot.frame = std::move(frame);
    }

    void setSettings(NativeRenderSettings settings) {
        std::lock_guard lock(m_mutex);
        settings.revision = m_snapshot.settings.revision + 1;
        m_snapshot.settings = std::move(settings);
    }

    void setVulkanContext(std::shared_ptr<NativeVulkanContext> context) {
        std::function<void(const NativeSurfaceCapability &)> callback;
        NativeSurfaceCapability capability;
        {
            std::lock_guard lock(m_mutex);
            if (m_snapshot.vulkan == context) return;
            m_snapshot.vulkan = std::move(context);
            if (!m_snapshot.probeEnabled) return;
            ++m_snapshot.probeRevision;
            resetSurfaceCapability(QStringLiteral("Native Vulkan context changed; surface probe required"));
            capability = m_surfaceCapability;
            callback = m_probeChanged;
        }
        if (callback) callback(capability);
    }

    void setProbeEnabled(bool enabled) {
        std::function<void(const NativeSurfaceCapability &)> callback;
        NativeSurfaceCapability capability;
        {
            std::lock_guard lock(m_mutex);
            if (m_snapshot.probeEnabled == enabled) return;
            m_snapshot.probeEnabled = enabled;
            ++m_snapshot.probeRevision;
            resetSurfaceCapability(enabled ? QStringLiteral("Waiting for actual Qt surface capability probe")
                : QStringLiteral("Experimental native engine is disabled"));
            capability = m_surfaceCapability;
            callback = m_probeChanged;
        }
        if (callback) callback(capability);
    }

    void invalidateSurfaceCapability() {
        std::function<void(const NativeSurfaceCapability &)> callback;
        NativeSurfaceCapability capability;
        {
            std::lock_guard lock(m_mutex);
            if (!m_snapshot.probeEnabled) return;
            ++m_snapshot.probeRevision;
            resetSurfaceCapability(QStringLiteral("Qt surface invalidated; capability probe required"));
            capability = m_surfaceCapability;
            callback = m_probeChanged;
        }
        if (callback) callback(capability);
    }

    bool reportSurfaceCapability(uint64_t revision, bool available, VideoEngineKind kind,
                                 const QString &reason, QVariantMap details = {}) {
        std::function<void(const NativeSurfaceCapability &)> callback;
        NativeSurfaceCapability capability;
        {
            std::lock_guard lock(m_mutex);
            if (!m_snapshot.probeEnabled || revision != m_snapshot.probeRevision) return false;
            m_surfaceCapability.probed = true;
            m_surfaceCapability.available = available;
            m_surfaceCapability.kind = kind;
            m_surfaceCapability.reason = reason.left(512);
            m_surfaceCapability.details = std::move(details);
            capability = m_surfaceCapability;
            callback = m_probeChanged;
        }
        if (callback) callback(capability);
        return true;
    }

    NativeSurfaceCapability surfaceCapability() const {
        std::lock_guard lock(m_mutex);
        return m_surfaceCapability;
    }

    void setSurfaceCapabilityCallback(std::function<void(const NativeSurfaceCapability &)> callback) {
        std::lock_guard lock(m_mutex);
        m_probeChanged = std::move(callback);
    }

    void setFailureCallback(std::function<void(uint64_t, const QString &)> callback) {
        std::lock_guard lock(m_mutex);
        m_failure = std::move(callback);
    }

    void reportFailure(uint64_t generation, const QString &reason) {
        std::function<void(uint64_t, const QString &)> callback;
        {
            std::lock_guard lock(m_mutex);
            if (generation != m_snapshot.generation || !m_snapshot.active) return;
            m_renderReady = false;
            m_renderedZeroCopyImport = false;
            callback = m_failure;
        }
        if (callback) callback(generation, reason);
    }

    void reportInvalidated(uint64_t generation) {
        std::lock_guard lock(m_mutex);
        if (generation != m_snapshot.generation) return;
        m_renderReady = false;
        m_renderedZeroCopyImport = false;
        m_renderedSerial = 0;
    }

    bool reportRendered(uint64_t generation, uint64_t serial, uint64_t settingsRevision, VideoEngineKind kind,
                        NativeFrameColor frameColor,
                        const std::function<void(bool)> &publishImportStats = {},
                        bool zeroCopyImport = false) {
        std::function<void(uint64_t, uint64_t, bool)> callback;
        bool becameReady;
        bool freshFrame;
        {
            std::lock_guard lock(m_mutex);
            if (generation != m_snapshot.generation || !m_snapshot.active) return false;
            becameReady = !m_renderReady;
            freshFrame = serial != m_lastPresentedSerial;
            m_engineKind = kind;
            m_renderReady = true;
            m_renderedZeroCopyImport = zeroCopyImport;
            m_renderedSerial = serial;
            m_renderedSettingsRevision = settingsRevision;
            m_renderedFrameColor = frameColor;
            m_lastPresentedSerial = serial;
            if (publishImportStats) publishImportStats(freshFrame);
            if (becameReady || freshFrame) callback = m_presented;
        }
        if (callback) callback(generation, serial, freshFrame);
        return becameReady;
    }

    void setPresentationCallback(std::function<void(uint64_t, uint64_t, bool)> callback) {
        std::lock_guard lock(m_mutex);
        m_presented = std::move(callback);
    }

    VideoEngineKind engineKind() const {
        std::lock_guard lock(m_mutex);
        return m_engineKind;
    }

    bool renderReady() const {
        std::lock_guard lock(m_mutex);
        return m_renderReady;
    }

    bool zeroCopyImportActive() const {
        std::lock_guard lock(m_mutex);
        return m_renderReady && m_renderedZeroCopyImport;
    }

    uint64_t renderedSerial() const {
        std::lock_guard lock(m_mutex);
        return m_renderedSerial;
    }

    QVariantMap renderSettingsDiagnostics() const {
        std::lock_guard lock(m_mutex);
        QVariantMap result{
            {QStringLiteral("requestedRevision"), static_cast<qulonglong>(m_snapshot.settings.revision)},
            {QStringLiteral("requestedToneMapping"), m_snapshot.settings.toneMapping},
            {QStringLiteral("requestedGamutMapping"), m_snapshot.settings.gamutMapping},
            {QStringLiteral("requestedContrastRecovery"), static_cast<double>(m_snapshot.settings.contrastRecovery)},
            {QStringLiteral("requestedPeakDetection"), m_snapshot.settings.peakDetection},
            {QStringLiteral("requestedMapDovi"), m_snapshot.settings.mapDovi},
            {QStringLiteral("requestedDeband"), m_snapshot.settings.deband},
            {QStringLiteral("requestedDitherMethod"), m_snapshot.settings.ditherMethod},
            {QStringLiteral("requestedDitherDepth"), m_snapshot.settings.ditherDepth},
            {QStringLiteral("requestedIccActive"), !m_snapshot.settings.iccProfile.isEmpty()},
            {QStringLiteral("requestedLutActive"),
                !m_snapshot.settings.lutCubeData.isEmpty() || !m_snapshot.settings.lutCubePath.isEmpty()},
            {QStringLiteral("requestedLutPath"), m_snapshot.settings.lutCubePath},
        };
        if (m_renderReady) {
            result.insert(QStringLiteral("sceneGraphRevision"), static_cast<qulonglong>(m_renderedSettingsRevision));
            result.insert(QStringLiteral("sceneGraphEngine"), videoEngineKindToString(m_engineKind));
            result.insert(QStringLiteral("sceneGraphZeroCopyImport"), m_renderedZeroCopyImport);
#if defined(LUMA_HAS_NATIVE_PLACEBO) && LUMA_HAS_NATIVE_PLACEBO
            result.insert(QStringLiteral("sceneGraphFrameColor"), m_renderedFrameColor.diagnostics());
#endif
        }
        return result;
    }

private:
    void resetSurfaceCapability(const QString &reason) {
        m_surfaceCapability = {};
        m_surfaceCapability.revision = m_snapshot.probeRevision;
        m_surfaceCapability.enabled = m_snapshot.probeEnabled;
        m_surfaceCapability.reason = reason;
    }

    mutable std::mutex m_mutex;
    NativeRenderSnapshot m_snapshot;
    NativeSurfaceCapability m_surfaceCapability;
    std::function<void(const NativeSurfaceCapability &)> m_probeChanged;
    std::function<void(uint64_t, const QString &)> m_failure;
    std::function<void(uint64_t, uint64_t, bool)> m_presented;
    VideoEngineKind m_engineKind = VideoEngineKind::PlaceboVulkanNative;
    bool m_renderReady = false;
    bool m_renderedZeroCopyImport = false;
    uint64_t m_renderedSerial = 0;
    uint64_t m_renderedSettingsRevision = 0;
    NativeFrameColor m_renderedFrameColor{};
    uint64_t m_lastPresentedSerial = std::numeric_limits<uint64_t>::max();
};

} // namespace luma
