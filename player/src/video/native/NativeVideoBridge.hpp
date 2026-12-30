#pragma once

#include "NativeMediaDecoder.hpp"

#include <functional>
#include <mutex>

namespace luma {

class NativeVulkanContext;

struct NativeRenderSettings {
    QString toneMapping = QStringLiteral("spline");
    QString gamutMapping = QStringLiteral("perceptual");
    QStringList shaderPaths;
    QByteArray iccProfile;
    bool linearDownscaling = true;
    uint64_t revision = 0;
};

struct NativeRenderSnapshot {
    std::shared_ptr<const NativeVideoFrame> frame;
    NativeRenderSettings settings;
    std::shared_ptr<NativeVulkanContext> vulkan;
    uint64_t generation = 0;
    bool active = false;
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
        m_renderedSerial = 0;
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
        std::lock_guard lock(m_mutex);
        m_snapshot.vulkan = std::move(context);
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
            callback = m_failure;
        }
        if (callback) callback(generation, reason);
    }

    void reportInvalidated(uint64_t generation) {
        std::lock_guard lock(m_mutex);
        if (generation != m_snapshot.generation) return;
        m_renderReady = false;
        m_renderedSerial = 0;
    }

    bool reportRendered(uint64_t generation, uint64_t serial, VideoEngineKind kind) {
        std::function<void(uint64_t, uint64_t)> callback;
        bool becameReady;
        {
            std::lock_guard lock(m_mutex);
            if (generation != m_snapshot.generation || !m_snapshot.active) return false;
            becameReady = !m_renderReady;
            if (becameReady || serial != m_renderedSerial) callback = m_presented;
            m_engineKind = kind;
            m_renderReady = true;
            m_renderedSerial = serial;
        }
        if (callback) callback(generation, serial);
        return becameReady;
    }

    void setPresentationCallback(std::function<void(uint64_t, uint64_t)> callback) {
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

    uint64_t renderedSerial() const {
        std::lock_guard lock(m_mutex);
        return m_renderedSerial;
    }

private:
    mutable std::mutex m_mutex;
    NativeRenderSnapshot m_snapshot;
    std::function<void(uint64_t, const QString &)> m_failure;
    std::function<void(uint64_t, uint64_t)> m_presented;
    VideoEngineKind m_engineKind = VideoEngineKind::PlaceboVulkanNative;
    bool m_renderReady = false;
    uint64_t m_renderedSerial = 0;
};

} // namespace luma
