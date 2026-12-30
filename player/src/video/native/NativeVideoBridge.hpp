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

    void reportFailure(uint64_t generation, const QString &reason) const {
        std::function<void(uint64_t, const QString &)> callback;
        { std::lock_guard lock(m_mutex); callback = m_failure; }
        if (callback) callback(generation, reason);
    }

private:
    mutable std::mutex m_mutex;
    NativeRenderSnapshot m_snapshot;
    std::function<void(uint64_t, const QString &)> m_failure;
};

} // namespace luma
