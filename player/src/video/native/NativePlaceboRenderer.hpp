#pragma once

#include "NativeVideoBridge.hpp"
#include "NativeVulkanContext.hpp"

#include <QImage>
#include <QSize>
#include <memory>

extern "C" {
#include <libplacebo/renderer.h>
}

namespace luma {

class NativePlaceboRenderer {
public:
    NativePlaceboRenderer();
    ~NativePlaceboRenderer();
    NativePlaceboRenderer(const NativePlaceboRenderer &) = delete;
    NativePlaceboRenderer &operator=(const NativePlaceboRenderer &) = delete;

    static QString resolveCachePath();

    bool initializeOpenGl();
    bool initializeVulkan(std::shared_ptr<NativeVulkanContext> context);
    bool initializeOffscreenVulkan(bool allowSoftware);
    bool ready() const;
    bool isVulkan() const;
    pl_gpu gpu() const;
    bool renderToTexture(const NativeRenderSnapshot &snapshot, pl_tex target);
    bool renderToGlFramebuffer(const NativeRenderSnapshot &snapshot, unsigned int framebuffer,
                               unsigned int texture, const QSize &size, int internalFormat);
    bool renderToImage(const NativeRenderSnapshot &snapshot, const QSize &size, QImage &image);
    QString error() const;
    bool lastFrameZeroCopyImport() const;
    QVariantMap diagnostics() const;
    void reset();
    void invalidateTargets();

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace luma
