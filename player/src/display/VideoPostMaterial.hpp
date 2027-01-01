#pragma once

#include "display/VideoViewportItem.hpp"

#include <QSGMaterial>
#include <QSGMaterialShader>
#include <QSGTexture>
#include <QSize>

#include <tuple>

namespace luma {

// Exact std140 layout matching player/shaders/luma_post.frag (128 bytes total)
struct alignas(16) LumaPostUniforms {
    float qt_Matrix[16];     // offset 0   (64 bytes)
    float qt_Opacity;        // offset 64  (4 bytes)
    float abActive;          // offset 68  (4 bytes)
    float abSplitX;          // offset 72  (4 bytes)
    float toneLift;          // offset 76  (4 bytes)
    float casStrength;       // offset 80  (4 bytes)
    float sdrBoost;          // offset 84  (4 bytes)
    float hdrSat;            // offset 88  (4 bytes)
    float hdrAnalysisMode;   // offset 92  (4 bytes)
    float outPrimaries;      // offset 96  (4 bytes)
    float _pad0;             // offset 100 (4 bytes, std140 vec2 align -> 104)
    float texSize[2];        // offset 104 (8 bytes)
    float vidRect[4];        // offset 112 (16 bytes)
};
static_assert(sizeof(LumaPostUniforms) == 128, "LumaPostUniforms must match std140 layout (128 bytes)");

class VideoPostMaterial;

class VideoPostMaterialShader final : public QSGMaterialShader {
public:
    VideoPostMaterialShader() {
        setShaderFileName(VertexStage, QStringLiteral(":/luma/luma_post.vert.qsb"));
        setShaderFileName(FragmentStage, QStringLiteral(":/luma/luma_post.frag.qsb"));
    }

    bool updateUniformData(RenderState &state, QSGMaterial *newMaterial, QSGMaterial *oldMaterial) override;
    void updateSampledImage(RenderState &state, int binding, QSGTexture **texture,
                            QSGMaterial *newMaterial, QSGMaterial *oldMaterial) override;
};

class VideoPostMaterial final : public QSGMaterial {
public:
    VideoPostMaterial() {
        setFlag(Blending, false);
    }

    QSGMaterialType *type() const override {
        static QSGMaterialType kType;
        return &kType;
    }

    QSGMaterialShader *createShader(QSGRendererInterface::RenderMode) const override {
        return new VideoPostMaterialShader();
    }

    int compare(const QSGMaterial *other) const override {
        const auto *o = static_cast<const VideoPostMaterial *>(other);
        const auto key = [](const VideoPostMaterial *m) {
            return std::make_tuple(
                m->texture,
                m->pixelSize.width(),
                m->pixelSize.height(),
                m->params.enabled,
                m->params.abSplitEnabled,
                m->params.abSplitPos,
                m->params.toneLift,
                m->params.casStrength,
                m->params.sdrBoost,
                m->params.hdrSat,
                m->params.hdrAnalysisMode,
                m->params.outPrimaries,
                m->params.videoRect.x(),
                m->params.videoRect.y(),
                m->params.videoRect.width(),
                m->params.videoRect.height());
        };
        const auto a = key(this);
        const auto b = key(o);
        if (a < b) return -1;
        if (b < a) return 1;
        return 0;
    }

    QSGTexture *texture = nullptr;
    QSize pixelSize{1, 1};
    VideoPostParams params;
};


} // namespace luma
