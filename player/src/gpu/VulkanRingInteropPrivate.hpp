#pragma once

#include "gpu/VulkanRingInterop.hpp"

#include <GL/gl.h>
#include <GL/glext.h>
#include <QDebug>

namespace luma {

struct VulkanRingInterop::GlFns {
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC eglImageTargetTexture2D = nullptr;
    PFNGLGENSEMAPHORESEXTPROC genSemaphores = nullptr;
    PFNGLDELETESEMAPHORESEXTPROC deleteSemaphores = nullptr;
    PFNGLIMPORTSEMAPHOREFDEXTPROC importSemaphoreFd = nullptr;
    PFNGLSIGNALSEMAPHOREEXTPROC signalSemaphore = nullptr;
    PFNGLGETUNSIGNEDBYTEI_VEXTPROC getUnsignedBytei_v = nullptr;
    bool hasExtSemaphoreFd = false;
};


namespace detail {

inline void setErr(QString *error, const QString &msg) {
    if (error) *error = msg;
    qWarning().noquote() << "[LumaCinema] VulkanRingInterop:" << msg;
}


} // namespace detail

} // namespace luma
