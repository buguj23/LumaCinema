#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>

#include "gpu/VulkanRingInteropPrivate.hpp"
#include "gpu/GpuDeviceIdentity.hpp"

#include <QDebug>

#include <cstring>
#include <string_view>
#include <vector>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#endif

namespace luma {

using detail::setErr;

namespace {

bool eglHasDeviceExtension(const char *extensions, std::string_view name) {
    std::string_view list = extensions ? extensions : "";
    while (!list.empty()) {
        const auto space = list.find(' ');
        if (list.substr(0, space) == name) return true;
        if (space == std::string_view::npos) break;
        list.remove_prefix(space + 1);
    }
    return false;
}

bool glHasExtension(const char *extName) {
    if (!extName) return false;
    GLint num = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &num);
    for (GLint i = 0; i < num; ++i) {
        const auto *e = reinterpret_cast<const char *>(glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
        if (e && std::strcmp(e, extName) == 0) return true;
    }
    return false;
}

DrmDeviceNumber drmDeviceNumber(const char *path) {
#ifdef Q_OS_UNIX
    if (!path) return {};
    struct stat st{};
    if (::stat(path, &st) != 0 || !S_ISCHR(st.st_mode)) return {};
    return {static_cast<int64_t>(major(st.st_rdev)), static_cast<int64_t>(minor(st.st_rdev))};
#else
    Q_UNUSED(path);
    return {};
#endif
}


} // namespace

bool VulkanRingInterop::createEglContext(VkPhysicalDevice physDev, QString *error) {
    // Query authoritative Vulkan device identity: DRM major/minor + 16-byte deviceUUID!
    uint32_t extCount = 0;
    vkEnumerateDeviceExtensionProperties(physDev, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> vkExts(extCount);
    if (extCount > 0) {
        vkEnumerateDeviceExtensionProperties(physDev, nullptr, &extCount, vkExts.data());
    }
    bool hasDrmProps = false;
    for (const auto &e : vkExts) {
        if (std::strcmp(e.extensionName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME) == 0) {
            hasDrmProps = true;
            break;
        }
    }

    VkPhysicalDeviceDrmPropertiesEXT drmProps{};
    drmProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
    VkPhysicalDeviceIDProperties idProps{};
    idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    idProps.pNext = hasDrmProps ? static_cast<void *>(&drmProps) : nullptr;
    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &idProps;
    vkGetPhysicalDeviceProperties2(physDev, &props2);

    const auto &vkProps = props2.properties;
    const QString vkName = QString::fromLatin1(vkProps.deviceName);
    GpuDeviceIdentity vkIdentity;
    std::copy_n(idProps.deviceUUID, vkIdentity.uuid.size(), vkIdentity.uuid.begin());
    if (hasDrmProps && drmProps.hasRender) vkIdentity.renderNode = {drmProps.renderMajor, drmProps.renderMinor};
    if (hasDrmProps && drmProps.hasPrimary) vkIdentity.primaryNode = {drmProps.primaryMajor, drmProps.primaryMinor};

    auto queryDevices = reinterpret_cast<PFNEGLQUERYDEVICESEXTPROC>(eglGetProcAddress("eglQueryDevicesEXT"));
    auto queryDeviceString = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(eglGetProcAddress("eglQueryDeviceStringEXT"));
    auto getPlatformDisplay = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (!queryDevices || !queryDeviceString || !getPlatformDisplay) {
        setErr(error, QStringLiteral("EGL_EXT_platform_device unavailable"));
        return false;
    }

    EGLDeviceEXT eglDevices[16] = {};
    EGLint deviceCount = 0;
    if (!queryDevices(16, eglDevices, &deviceCount) || deviceCount <= 0) {
        setErr(error, QStringLiteral("eglQueryDevicesEXT returned 0 devices"));
        return false;
    }
    if (!eglBindAPI(EGL_OPENGL_API)) {
        setErr(error, QStringLiteral("eglBindAPI(EGL_OPENGL_API) failed"));
        return false;
    }

    const EGLint cfgAttrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    const EGLint ctxAttrs[] = {
        EGL_CONTEXT_MAJOR_VERSION, 4,
        EGL_CONTEXT_MINOR_VERSION, 5,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        EGL_NONE
    };

    EGLDisplay bestDisplay = EGL_NO_DISPLAY;
    EGLContext bestContext = EGL_NO_CONTEXT;
    EGLSurface bestSurface = EGL_NO_SURFACE;
    EGLConfig bestConfig = nullptr;
    QString bestRenderer;
    int bestScore = -1;

    for (int i = 0; i < deviceCount; ++i) {
        const char *devExts = queryDeviceString(eglDevices[i], EGL_EXTENSIONS);
        if (eglHasDeviceExtension(devExts, "EGL_MESA_device_software")) {
            continue;
        }
        GpuDeviceIdentity eglIdentity;
        bool hasExplicitRenderNode = false;
#ifdef EGL_DRM_RENDER_NODE_FILE_EXT
        hasExplicitRenderNode = eglHasDeviceExtension(devExts, "EGL_EXT_device_drm_render_node");
        if (hasExplicitRenderNode) {
            eglIdentity.renderNode = drmDeviceNumber(
                queryDeviceString(eglDevices[i], EGL_DRM_RENDER_NODE_FILE_EXT));
        }
#endif
        if (eglHasDeviceExtension(devExts, "EGL_EXT_device_drm")) {
            const auto node = drmDeviceNumber(queryDeviceString(eglDevices[i], EGL_DRM_DEVICE_FILE_EXT));
            // Older EGL_EXT_device_drm may return a render node when there is no
            // primary node. Compare that legacy endpoint against both known IDs.
            if (!hasExplicitRenderNode && node.known() && node == vkIdentity.renderNode) {
                eglIdentity.renderNode = node;
            } else {
                eglIdentity.primaryNode = node;
            }
        }

        EGLDisplay display = getPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, eglDevices[i], nullptr);
        if (display == EGL_NO_DISPLAY) continue;
        EGLint maj = 0, min = 0;
        if (!eglInitialize(display, &maj, &min)) continue;

        EGLConfig config = nullptr;
        EGLint configCount = 0;
        if (!eglChooseConfig(display, cfgAttrs, &config, 1, &configCount) || configCount <= 0) {
            eglTerminate(display);
            continue;
        }
        EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctxAttrs);
        if (context == EGL_NO_CONTEXT) {
            eglTerminate(display);
            continue;
        }
        EGLint pbufAttrs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        EGLSurface surface = eglCreatePbufferSurface(display, config, pbufAttrs);
        bool current = (surface != EGL_NO_SURFACE)
                           ? eglMakeCurrent(display, surface, surface, context)
                           : false;
        if (!current) {
            if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
            surface = EGL_NO_SURFACE;
            current = eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
        }
        if (!current) {
            eglDestroyContext(display, context);
            eglTerminate(display);
            continue;
        }

        // Query the actual GL device(s), not its renderer string. Preserve a
        // nonmatching UUID as contradictory evidence if none of the devices match.
        if (glHasExtension("GL_EXT_memory_object")) {
            auto fnGetUBytei = reinterpret_cast<PFNGLGETUNSIGNEDBYTEI_VEXTPROC>(
                glProcAddress("glGetUnsignedBytei_vEXT"));
            if (fnGetUBytei) {
                GLint numUuids = 0;
                glGetIntegerv(GL_NUM_DEVICE_UUIDS_EXT, &numUuids);
                for (GLint u = 0; u < numUuids && u < 8; ++u) {
                    GpuDeviceIdentity glIdentity;
                    fnGetUBytei(GL_DEVICE_UUID_EXT, static_cast<GLuint>(u), glIdentity.uuid.data());
                    if (!glIdentity.hasUuid()) continue;
                    eglIdentity.uuid = glIdentity.uuid;
                    if (vkIdentity.hasUuid() && glIdentity.uuid == vkIdentity.uuid) {
                        break;
                    }
                }
            }
        }

        const char *rendererRaw = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
        const QString renderer = rendererRaw ? QString::fromLatin1(rendererRaw) : QString();
        const auto identityMatch = matchGpuDeviceIdentity(vkIdentity, eglIdentity);
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (identityMatch == GpuIdentityMatch::Unverified || identityMatch == GpuIdentityMatch::Conflicting) {
            eglDestroyContext(display, context);
            if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
            eglTerminate(display);
            continue;
        }
        const int score = identityMatch == GpuIdentityMatch::Uuid ? 3
                          : (identityMatch == GpuIdentityMatch::RenderNode ? 2 : 1);

        if (score > bestScore) {
            if (bestContext != EGL_NO_CONTEXT) {
                eglDestroyContext(bestDisplay, bestContext);
                if (bestSurface != EGL_NO_SURFACE) eglDestroySurface(bestDisplay, bestSurface);
                eglTerminate(bestDisplay);
            }
            bestDisplay = display;
            bestContext = context;
            bestSurface = surface;
            bestConfig = config;
            bestRenderer = renderer;
            bestScore = score;
        } else {
            eglDestroyContext(display, context);
            if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
            eglTerminate(display);
        }
    }

    if (bestContext == EGL_NO_CONTEXT) {
        setErr(error, QStringLiteral("No EGL/OpenGL 4.5 device with verified UUID/DRM identity for Vulkan GPU %1").arg(vkName));
        return false;
    }

    m_display = bestDisplay;
    m_context = bestContext;
    m_surface = bestSurface;
    m_config = bestConfig;
    m_glRenderer = bestRenderer;
    m_eglCreateImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(glProcAddress("eglCreateImageKHR"));
    m_eglDestroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(glProcAddress("eglDestroyImageKHR"));
    m_eglQueryDmaBufModifiers = reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(
        glProcAddress("eglQueryDmaBufModifiersEXT"));

    m_gl = std::make_unique<GlFns>();
    m_gl->eglImageTargetTexture2D = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
        glProcAddress("glEGLImageTargetTexture2DOES"));
    if (!m_eglCreateImage || !m_eglDestroyImage || !m_gl->eglImageTargetTexture2D) {
        setErr(error, QStringLiteral("Missing EGLImage GL entry points on %1").arg(bestRenderer));
        destroyEglContext();
        return false;
    }

    if (makeCurrent()) {
        if (glHasExtension("GL_EXT_semaphore") && glHasExtension("GL_EXT_semaphore_fd")) {
            m_gl->genSemaphores = reinterpret_cast<PFNGLGENSEMAPHORESEXTPROC>(glProcAddress("glGenSemaphoresEXT"));
            m_gl->deleteSemaphores = reinterpret_cast<PFNGLDELETESEMAPHORESEXTPROC>(glProcAddress("glDeleteSemaphoresEXT"));
            m_gl->importSemaphoreFd = reinterpret_cast<PFNGLIMPORTSEMAPHOREFDEXTPROC>(glProcAddress("glImportSemaphoreFdEXT"));
            m_gl->signalSemaphore = reinterpret_cast<PFNGLSIGNALSEMAPHOREEXTPROC>(glProcAddress("glSignalSemaphoreEXT"));
            m_gl->hasExtSemaphoreFd = (m_gl->genSemaphores && m_gl->deleteSemaphores
                                       && m_gl->importSemaphoreFd && m_gl->signalSemaphore);
        }
        doneCurrent();
    }
    return true;
}

bool VulkanRingInterop::makeCurrent() {
    if (m_lifecycle.isDeviceLost() || m_display == EGL_NO_DISPLAY || m_context == EGL_NO_CONTEXT) {
        return false;
    }
    if (eglGetCurrentContext() == m_context && eglGetCurrentDisplay() == m_display) return true;
    const EGLBoolean ok = (m_surface != EGL_NO_SURFACE)
                              ? eglMakeCurrent(m_display, m_surface, m_surface, m_context)
                              : eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, m_context);
    if (!ok) {
        if (eglGetError() == EGL_CONTEXT_LOST) {
            m_lifecycle.latchDeviceLost(QStringLiteral("EGL context lost in eglMakeCurrent (EGL_CONTEXT_LOST)"));
        }
        return false;
    }
    return true;
}

void VulkanRingInterop::doneCurrent() {
    if (m_display != EGL_NO_DISPLAY && eglGetCurrentDisplay() == m_display) {
        eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
}


void VulkanRingInterop::destroyEglContext() {
    if (m_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (m_context != EGL_NO_CONTEXT) {
            eglDestroyContext(m_display, m_context);
            m_context = EGL_NO_CONTEXT;
        }
        if (m_surface != EGL_NO_SURFACE) {
            eglDestroySurface(m_display, m_surface);
            m_surface = EGL_NO_SURFACE;
        }
        eglTerminate(m_display);
        m_display = EGL_NO_DISPLAY;
    }
    m_config = nullptr;
    m_gl.reset();
    m_glRenderer.clear();
    m_eglCreateImage = nullptr;
    m_eglDestroyImage = nullptr;
    m_eglQueryDmaBufModifiers = nullptr;
}


} // namespace luma
