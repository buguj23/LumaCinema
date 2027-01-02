#include "display/VideoPostMaterial.hpp"

#include <QMatrix4x4>

#include <algorithm>
#include <cstring>

namespace luma {

bool VideoPostMaterialShader::updateUniformData(RenderState &state,
                                                QSGMaterial *newMaterial,
                                                QSGMaterial * /*oldMaterial*/) {
    auto *mat = static_cast<VideoPostMaterial *>(newMaterial);
    QByteArray *buf = state.uniformData();
    if (!mat || !buf || buf->size() < static_cast<qsizetype>(sizeof(LumaPostUniforms))) {
        return false;
    }

    LumaPostUniforms u{};
    const QMatrix4x4 m = state.combinedMatrix();
    std::memcpy(u.qt_Matrix, m.constData(), sizeof(u.qt_Matrix));
    u.qt_Opacity = state.opacity();
    u.abActive = mat->params.abSplitEnabled ? 1.0f : 0.0f;
    u.abSplitX = mat->params.abSplitPos;
    u.toneLift = mat->params.toneLift;
    u.casStrength = mat->params.casStrength;
    u.sdrBoost = mat->params.sdrBoost;
    u.hdrSat = mat->params.hdrSat;
    u.hdrAnalysisMode = static_cast<float>(mat->params.hdrAnalysisMode);
    u.outPrimaries = static_cast<float>(mat->params.outPrimaries);
    u._pad0 = 0.0f;
    u.texSize[0] = static_cast<float>(std::max(1, mat->pixelSize.width()));
    u.texSize[1] = static_cast<float>(std::max(1, mat->pixelSize.height()));
    u.vidRect[0] = static_cast<float>(mat->params.videoRect.x());
    u.vidRect[1] = static_cast<float>(mat->params.videoRect.y());
    u.vidRect[2] = static_cast<float>(std::max(0.01, mat->params.videoRect.width()));
    u.vidRect[3] = static_cast<float>(std::max(0.01, mat->params.videoRect.height()));

    std::memcpy(buf->data(), &u, sizeof(u));
    return true;
}

void VideoPostMaterialShader::updateSampledImage(RenderState &state,
                                                 int binding,
                                                 QSGTexture **texture,
                                                 QSGMaterial *newMaterial,
                                                 QSGMaterial * /*oldMaterial*/) {
    if (binding != 1 || !texture) return;
    auto *mat = static_cast<VideoPostMaterial *>(newMaterial);
    QSGTexture *tex = mat ? mat->texture : nullptr;
    if (tex) {
        tex->commitTextureOperations(state.rhi(), state.resourceUpdateBatch());
    }
    *texture = tex;
}


} // namespace luma
