#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>

#include "gpu/VulkanRingInterop.hpp"
#include "gpu/GpuDeviceIdentity.hpp"

#include <libdrm/drm_fourcc.h>

#include <QDebug>

#include <algorithm>
#include <cstring>
#include <string_view>
#include <vector>

#ifdef Q_OS_UNIX
#include <dlfcn.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/dma-buf.h>
#endif
#endif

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

namespace {

void setErr(QString *error, const QString &msg) {
    if (error) *error = msg;
    qWarning().noquote() << "[LumaCinema] VulkanRingInterop:" << msg;
}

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

VulkanRingInterop::VulkanRingInterop() = default;

VulkanRingInterop::~VulkanRingInterop() {
    shutdown();
}

void *VulkanRingInterop::glProcAddress(const char *name) {
    if (!name) return nullptr;
    void *p = reinterpret_cast<void *>(eglGetProcAddress(name));
#ifdef Q_OS_UNIX
    if (!p) p = ::dlsym(RTLD_DEFAULT, name);
#endif
    return p;
}

QString VulkanRingInterop::surfaceFormatName() const {
    switch (m_surfaceFormat) {
    case SurfaceFormat::RGBA16F: return QStringLiteral("RGBA16F");
    case SurfaceFormat::RGB10A2: return QStringLiteral("RGB10A2");
    case SurfaceFormat::RGBA8: return QStringLiteral("RGBA8");
    }
    return QStringLiteral("unknown");
}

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
    if (m_display == EGL_NO_DISPLAY || m_context == EGL_NO_CONTEXT) return false;
    if (eglGetCurrentContext() == m_context && eglGetCurrentDisplay() == m_display) return true;
    if (m_surface != EGL_NO_SURFACE) {
        return eglMakeCurrent(m_display, m_surface, m_surface, m_context);
    }
    return eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, m_context);
}

void VulkanRingInterop::doneCurrent() {
    if (m_display != EGL_NO_DISPLAY && eglGetCurrentDisplay() == m_display) {
        eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
}

bool VulkanRingInterop::initialize(VkInstance instance,
                                   VkPhysicalDevice physDev,
                                   VkDevice device,
                                   quint32 queueFamilyIndex,
                                   quint32 queueIndex,
                                   const QSize &size,
                                   const QVector<WaylandDmabufFormat> &preferredScanoutFormats,
                                   QString *error) {
    if (m_initialized) shutdown();
    if (instance == VK_NULL_HANDLE || physDev == VK_NULL_HANDLE || device == VK_NULL_HANDLE) {
        setErr(error, QStringLiteral("Invalid Vulkan handles"));
        return false;
    }

    m_instance = instance;
    m_physDev = physDev;
    m_device = device;
    m_queueFamily = queueFamilyIndex;
    m_queueIndex = queueIndex;
    m_preferredScanoutFormats = preferredScanoutFormats;
    vkGetDeviceQueue(m_device, m_queueFamily, m_queueIndex, &m_queue);

    m_vkGetMemoryFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
        vkGetDeviceProcAddr(m_device, "vkGetMemoryFdKHR"));
    m_vkGetModProps = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
        vkGetDeviceProcAddr(m_device, "vkGetImageDrmFormatModifierPropertiesEXT"));
    m_vkGetSemaphoreFd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
        vkGetDeviceProcAddr(m_device, "vkGetSemaphoreFdKHR"));
    m_vkImportSemaphoreFd = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(
        vkGetDeviceProcAddr(m_device, "vkImportSemaphoreFdKHR"));

    if (!m_vkGetMemoryFd || !m_vkGetModProps) {
        setErr(error, QStringLiteral("Vulkan DMA-BUF / DRM-modifier extensions unavailable on VkDevice"));
        shutdown();
        return false;
    }
    if (!createEglContext(physDev, error)) {
        shutdown();
        return false;
    }
    if (!createRingResources(size, error)) {
        shutdown();
        return false;
    }
    m_initialized = true;
    return true;
}

bool VulkanRingInterop::resize(const QSize &size, QString *error) {
    if (!m_device) {
        setErr(error, QStringLiteral("resize() called before initialize()"));
        return false;
    }
    const QSize clamped(std::max(128, size.width()), std::max(128, size.height()));
    if (m_slotsReady && m_size == clamped) return true;
    destroyRingResources();
    return createRingResources(clamped, error);
}

bool VulkanRingInterop::transitionImageToGeneral(VkImage image) {
    if (!m_device || !m_queue || image == VK_NULL_HANDLE) return false;
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = m_queueFamily;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (vkCreateCommandPool(m_device, &poolInfo, nullptr, &pool) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo cbInfo{};
    cbInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbInfo.commandPool = pool;
    cbInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbInfo.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(m_device, &cbInfo, &cb) != VK_SUCCESS) {
        vkDestroyCommandPool(m_device, pool, nullptr);
        return false;
    }

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    bool ok = (vkBeginCommandBuffer(cb, &beginInfo) == VK_SUCCESS);
    if (ok) {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
        vkCmdPipelineBarrier(cb,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
        ok = (vkEndCommandBuffer(cb) == VK_SUCCESS);
    }
    if (ok) {
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cb;
        ok = (vkQueueSubmit(m_queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
        if (ok) {
            vkQueueWaitIdle(m_queue);
        }
    }
    vkDestroyCommandPool(m_device, pool, nullptr);
    return ok;
}

bool VulkanRingInterop::initSlotSyncPrimitives(RingSlot &slot) {
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(m_device, &fenceInfo, nullptr, &slot.vkWaitFence) != VK_SUCCESS) {
        slot.vkWaitFence = VK_NULL_HANDLE;
    }

    // Path 1: VK_KHR_external_semaphore_fd + GL_EXT_semaphore_fd (pure GPU-to-GPU semaphore!)
    if (m_gl && m_gl->hasExtSemaphoreFd && m_vkGetSemaphoreFd) {
        VkExportSemaphoreCreateInfo exportSem{};
        exportSem.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
        exportSem.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;

        VkSemaphoreCreateInfo semInfo{};
        semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        semInfo.pNext = &exportSem;

        VkSemaphore vkSem = VK_NULL_HANDLE;
        if (vkCreateSemaphore(m_device, &semInfo, nullptr, &vkSem) == VK_SUCCESS) {
            VkSemaphoreGetFdInfoKHR getFd{};
            getFd.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
            getFd.semaphore = vkSem;
            getFd.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
            int semFd = -1;
            if (m_vkGetSemaphoreFd(m_device, &getFd, &semFd) == VK_SUCCESS && semFd >= 0) {
                if (makeCurrent()) {
                    GLuint glSem = 0;
                    m_gl->genSemaphores(1, &glSem);
                    while (glGetError() != GL_NO_ERROR) {}
                    m_gl->importSemaphoreFd(glSem, GL_HANDLE_TYPE_OPAQUE_FD_EXT, semFd);
                    if (glGetError() == GL_NO_ERROR && glSem != 0) {
                        slot.vkExtSem = vkSem;
                        slot.glExtSem = glSem;
                        return true;
                    }
                    if (glSem != 0) m_gl->deleteSemaphores(1, &glSem);
                }
#ifdef Q_OS_UNIX
                ::close(semFd);
#endif
            }
            vkDestroySemaphore(m_device, vkSem, nullptr);
        }
    }

    // Path 2: Linux 5.20+ DMA_BUF_IOCTL_EXPORT_SYNC_FILE + vkImportSemaphoreFdKHR(SYNC_FD)
#if defined(Q_OS_UNIX) && defined(__linux__) && defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
    if (m_vkImportSemaphoreFd && slot.dmabufFd >= 0) {
        dma_buf_export_sync_file probeArg{};
        probeArg.flags = DMA_BUF_SYNC_READ;
        probeArg.fd = -1;
        if (::ioctl(slot.dmabufFd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &probeArg) == 0 && probeArg.fd >= 0) {
            ::close(probeArg.fd);
            VkSemaphoreCreateInfo semInfo{};
            semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            if (vkCreateSemaphore(m_device, &semInfo, nullptr, &slot.vkSyncFileSem) == VK_SUCCESS) {
                return true;
            }
        }
    }
#endif

    // Path 3: Ring-rotated GLsync fence (still 0 glFinish()!)
    return true;
}

bool VulkanRingInterop::createSlotWithModifier(RingSlot &slot,
                                               VkFormat vkFmt,
                                               uint32_t drmFourcc,
                                               uint64_t modifier,
                                               const QSize &size,
                                               QString *modDescOut,
                                               QString *error) {
    VkImageDrmFormatModifierListCreateInfoEXT modList{};
    modList.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
    modList.drmFormatModifierCount = 1;
    modList.pDrmFormatModifiers = &modifier;

    VkExternalMemoryImageCreateInfo extInfo{};
    extInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    extInfo.pNext = &modList;
    extInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkImageCreateInfo imgInfo{};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.pNext = &extInfo;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = vkFmt;
    imgInfo.extent = {static_cast<uint32_t>(size.width()), static_cast<uint32_t>(size.height()), 1};
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    imgInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                    | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage image = VK_NULL_HANDLE;
    VkResult r = vkCreateImage(m_device, &imgInfo, nullptr, &image);
    if (r != VK_SUCCESS) {
        if (error) *error = QStringLiteral("vkCreateImage(mod 0x%1) failed: %2").arg(modifier, 0, 16).arg(int(r));
        return false;
    }

    VkImageDrmFormatModifierPropertiesEXT actualMod{};
    actualMod.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT;
    r = m_vkGetModProps(m_device, image, &actualMod);
    if (r != VK_SUCCESS) {
        vkDestroyImage(m_device, image, nullptr);
        return false;
    }

    VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout{};
    vkGetImageSubresourceLayout(m_device, image, &sub, &layout);

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(m_device, image, &req);
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(m_physDev, &memProps);
    uint32_t memType = ~0u;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((req.memoryTypeBits & (1u << i))
            && (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            memType = i;
            break;
        }
    }
    if (memType == ~0u) {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if (req.memoryTypeBits & (1u << i)) {
                memType = i;
                break;
            }
        }
    }
    if (memType == ~0u) {
        vkDestroyImage(m_device, image, nullptr);
        return false;
    }

    VkMemoryDedicatedAllocateInfo dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.image = image;
    VkExportMemoryAllocateInfo exportInfo{};
    exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    exportInfo.pNext = &dedicated;
    exportInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.pNext = &exportInfo;
    allocInfo.allocationSize = req.size;
    allocInfo.memoryTypeIndex = memType;

    VkDeviceMemory memory = VK_NULL_HANDLE;
    r = vkAllocateMemory(m_device, &allocInfo, nullptr, &memory);
    if (r != VK_SUCCESS) {
        vkDestroyImage(m_device, image, nullptr);
        return false;
    }
    if (vkBindImageMemory(m_device, image, memory, 0) != VK_SUCCESS || !transitionImageToGeneral(image)) {
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        return false;
    }

    VkMemoryGetFdInfoKHR fdInfo{};
    fdInfo.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    fdInfo.memory = memory;
    fdInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int dmabufFd = -1;
    if (m_vkGetMemoryFd(m_device, &fdInfo, &dmabufFd) != VK_SUCCESS || dmabufFd < 0) {
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        return false;
    }

    if (!makeCurrent()) {
#ifdef Q_OS_UNIX
        ::close(dmabufFd);
#endif
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        return false;
    }

    while (glGetError() != GL_NO_ERROR) {}
    const EGLint attrs[] = {
        EGL_WIDTH, size.width(),
        EGL_HEIGHT, size.height(),
        EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(drmFourcc),
        EGL_DMA_BUF_PLANE0_FD_EXT, dmabufFd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, static_cast<EGLint>(layout.offset),
        EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<EGLint>(layout.rowPitch),
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, static_cast<EGLint>(actualMod.drmFormatModifier & 0xffffffffu),
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, static_cast<EGLint>(actualMod.drmFormatModifier >> 32),
        EGL_NONE
    };
    EGLImageKHR eglImage = m_eglCreateImage(m_display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
    if (eglImage == EGL_NO_IMAGE_KHR) {
        doneCurrent();
#ifdef Q_OS_UNIX
        ::close(dmabufFd);
#endif
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        return false;
    }

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    m_gl->eglImageTargetTexture2D(GL_TEXTURE_2D, reinterpret_cast<GLeglImageOES>(eglImage));
    if (glGetError() != GL_NO_ERROR) {
        glDeleteTextures(1, &tex);
        m_eglDestroyImage(m_display, eglImage);
        doneCurrent();
#ifdef Q_OS_UNIX
        ::close(dmabufFd);
#endif
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        return false;
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        m_eglDestroyImage(m_display, eglImage);
        doneCurrent();
#ifdef Q_OS_UNIX
        ::close(dmabufFd);
#endif
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        return false;
    }
    glViewport(0, 0, size.width(), size.height());
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glFlush();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    slot.image = image;
    slot.memory = memory;
    slot.memorySize = req.size;
    slot.dmabufFd = dmabufFd; // Kept open for DMA_BUF_IOCTL_EXPORT_SYNC_FILE!
    slot.eglImage = eglImage;
    slot.glTex = tex;
    slot.glFbo = fbo;
    slot.imageInGeneral = true;
    slot.hasContent = false;
    initSlotSyncPrimitives(slot);

    if (modDescOut) {
        *modDescOut = QStringLiteral("drm-mod 0x%1 pitch=%2")
                          .arg(actualMod.drmFormatModifier, 0, 16)
                          .arg(layout.rowPitch);
    }
    return true;
}

bool VulkanRingInterop::tryCreateRingForFormat(SurfaceFormat fmt,
                                               VkFormat vkFmt,
                                               uint32_t drmFourcc,
                                               int glInternalFmt,
                                               int depthBits,
                                               const QSize &size,
                                               QString *error) {
    VkFormatProperties2 fmtProps{};
    fmtProps.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    VkDrmFormatModifierPropertiesListEXT modList{};
    modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
    fmtProps.pNext = &modList;
    vkGetPhysicalDeviceFormatProperties2(m_physDev, vkFmt, &fmtProps);
    if (modList.drmFormatModifierCount == 0) return false;

    std::vector<VkDrmFormatModifierPropertiesEXT> vkMods(modList.drmFormatModifierCount);
    modList.pDrmFormatModifierProperties = vkMods.data();
    vkGetPhysicalDeviceFormatProperties2(m_physDev, vkFmt, &fmtProps);

    // Optional EGL modifier intersection
    std::vector<EGLuint64KHR> eglMods;
    if (m_eglQueryDmaBufModifiers && m_display != EGL_NO_DISPLAY) {
        EGLint count = 0;
        if (m_eglQueryDmaBufModifiers(m_display, static_cast<EGLint>(drmFourcc), 0, nullptr, nullptr, &count)
            && count > 0) {
            eglMods.resize(static_cast<size_t>(count));
            std::vector<EGLBoolean> externalOnly(static_cast<size_t>(count));
            if (m_eglQueryDmaBufModifiers(m_display, static_cast<EGLint>(drmFourcc), count,
                                          eglMods.data(), externalOnly.data(), &count)) {
                std::vector<EGLuint64KHR> renderable;
                for (EGLint i = 0; i < count; ++i) {
                    if (!externalOnly[static_cast<size_t>(i)]) {
                        renderable.push_back(eglMods[static_cast<size_t>(i)]);
                    }
                }
                eglMods = std::move(renderable);
            } else {
                eglMods.clear();
            }
        }
    }

    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
                                      | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
                                      | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;

    struct ScoredMod {
        uint64_t mod = 0;
        int score = 0;
    };
    std::vector<ScoredMod> candidates;
    for (const auto &m : vkMods) {
        if ((m.drmFormatModifierTilingFeatures & need) != need) continue;
        if (m.drmFormatModifierPlaneCount != 1) continue;
        if (!eglMods.empty()
            && std::find(eglMods.begin(), eglMods.end(), m.drmFormatModifier) == eglMods.end()) {
            continue;
        }
        int score = (m.drmFormatModifier == DRM_FORMAT_MOD_LINEAR) ? 10 : 100;
        for (const auto &wl : m_preferredScanoutFormats) {
            if (wl.fourcc == drmFourcc && wl.modifier == m.drmFormatModifier) {
                score += wl.scanout ? 500 : 100;
                break;
            }
        }
        candidates.push_back({m.drmFormatModifier, score});
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const ScoredMod &a, const ScoredMod &b) { return a.score > b.score; });

    for (const auto &c : candidates) {
        bool allOk = true;
        QString modDesc;
        for (int i = 0; i < kSlotCount; ++i) {
            if (!createSlotWithModifier(m_slots[i], vkFmt, drmFourcc, c.mod, size, &modDesc, error)) {
                allOk = false;
                break;
            }
        }
        if (allOk) {
            m_size = size;
            m_surfaceFormat = fmt;
            m_glInternalFormat = glInternalFmt;
            m_colorBitDepth = depthBits;
            m_modifierInfo = modDesc;
            m_nextWriteIndex = 0;
            m_latestReadIndex = -1;
            m_slotsReady = true;
            ++m_generation;

            bool allExtSem = true;
            bool allSyncFile = true;
            for (const auto &s : m_slots) {
                if (s.vkExtSem == VK_NULL_HANDLE || s.glExtSem == 0) allExtSem = false;
                if (s.vkSyncFileSem == VK_NULL_HANDLE) allSyncFile = false;
            }
            if (allExtSem) {
                m_syncMode = InteropSyncMode::ExternalSemaphoreFd;
            } else if (allSyncFile) {
                m_syncMode = InteropSyncMode::DmabufSyncFile;
            } else {
                m_syncMode = InteropSyncMode::GlFenceRing;
            }

            doneCurrent();
            qInfo().noquote() << "[LumaCinema] VulkanRingInterop ready:" << kSlotCount << "slots"
                              << size << surfaceFormatName() << m_modifierInfo
                              << "sync=" << interopSyncModeToString(m_syncMode)
                              << "gl=" << m_glRenderer;
            return true;
        }
        destroyRingResources();
    }
    return false;
}

bool VulkanRingInterop::createRingResources(const QSize &requestedSize, QString *error) {
    const QSize sz(std::max(128, requestedSize.width()), std::max(128, requestedSize.height()));

    // Automatic format fallback chain: RGBA16F -> RGB10A2 -> RGBA8
    if (tryCreateRingForFormat(SurfaceFormat::RGBA16F, VK_FORMAT_R16G16B16A16_SFLOAT,
                               DRM_FORMAT_ABGR16161616F, GL_RGBA16F, 16, sz, error)) {
        return true;
    }
    if (tryCreateRingForFormat(SurfaceFormat::RGB10A2, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                               DRM_FORMAT_ABGR2101010, GL_RGB10_A2, 10, sz, error)) {
        return true;
    }
    if (tryCreateRingForFormat(SurfaceFormat::RGBA8, VK_FORMAT_R8G8B8A8_UNORM,
                               DRM_FORMAT_ABGR8888, GL_RGBA8, 8, sz, error)) {
        return true;
    }

    setErr(error, QStringLiteral("No DMA-BUF format/modifier (RGBA16F/RGB10A2/RGBA8) succeeded for Vulkan<->EGL ring"));
    return false;
}

VulkanRingInterop::SlotInfo VulkanRingInterop::acquireWriteSlot() {
    if (!m_slotsReady) return {};
    const int idx = m_nextWriteIndex;
    m_nextWriteIndex = (m_nextWriteIndex + 1) % kSlotCount;
    RingSlot &slot = m_slots[static_cast<size_t>(idx)];

    // Wait ONLY on prior reuse fence for this specific slot (2 frames later) so Vulkan
    // semaphore / image reads finish before GL overwrites the slot or re-imports semaphore!
    if (slot.vkFenceInFlight && slot.vkWaitFence != VK_NULL_HANDLE && m_device != VK_NULL_HANDLE) {
        vkWaitForFences(m_device, 1, &slot.vkWaitFence, VK_TRUE, 50ULL * 1000000ULL);
        vkResetFences(m_device, 1, &slot.vkWaitFence);
        slot.vkFenceInFlight = false;
    }

    // If this slot had an outstanding GLsync fence from 2 frames ago, wait only when reusing it.
    if (slot.glFence && makeCurrent()) {
        auto sync = static_cast<GLsync>(slot.glFence);
        glClientWaitSync(sync, GL_SYNC_FLUSH_COMMANDS_BIT, 50ULL * 1000000ULL);
        glDeleteSync(sync);
        slot.glFence = nullptr;
    }

    return SlotInfo{
        idx,
        slot.image,
        slot.glTex,
        slot.glFbo,
        m_glInternalFormat,
        m_colorBitDepth,
        slot.imageInGeneral,
    };
}

void VulkanRingInterop::commitWriteSlot(int slotIndex) {
    if (!m_slotsReady || slotIndex < 0 || slotIndex >= kSlotCount) return;
    RingSlot &slot = m_slots[static_cast<size_t>(slotIndex)];

    // STRICTLY ZERO glFinish()! Pure GPU sync handoff per active InteropSyncMode:
    if (m_syncMode == InteropSyncMode::ExternalSemaphoreFd && slot.glExtSem != 0 && m_gl && m_gl->signalSemaphore) {
        const GLenum dstLayout = GL_LAYOUT_GENERAL_EXT;
        m_gl->signalSemaphore(slot.glExtSem, 0, nullptr, 1, &slot.glTex, &dstLayout);
        glFlush();
        slot.imageInGeneral = true;
        slot.pendingExtSemWait = true;
    } else if (m_syncMode == InteropSyncMode::DmabufSyncFile) {
        glFlush();
#if defined(Q_OS_UNIX) && defined(__linux__) && defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
        if (slot.pendingSyncFd >= 0) {
            ::close(slot.pendingSyncFd);
            slot.pendingSyncFd = -1;
        }
        if (slot.dmabufFd >= 0) {
            dma_buf_export_sync_file arg{};
            arg.flags = DMA_BUF_SYNC_READ;
            arg.fd = -1;
            if (::ioctl(slot.dmabufFd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &arg) == 0 && arg.fd >= 0) {
                slot.pendingSyncFd = arg.fd;
            }
        }
#endif
    } else {
        if (slot.glFence) {
            glDeleteSync(static_cast<GLsync>(slot.glFence));
            slot.glFence = nullptr;
        }
        slot.glFence = static_cast<void *>(glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0));
        glFlush();
    }

    slot.hasContent = true;
    m_latestReadIndex = slotIndex;
}

VulkanRingInterop::SlotInfo VulkanRingInterop::latestReadSlot() const {
    if (!m_slotsReady || m_latestReadIndex < 0 || m_latestReadIndex >= kSlotCount) {
        return {};
    }
    const RingSlot &slot = m_slots[static_cast<size_t>(m_latestReadIndex)];
    return SlotInfo{
        m_latestReadIndex,
        slot.image,
        slot.glTex,
        slot.glFbo,
        m_glInternalFormat,
        m_colorBitDepth,
        slot.imageInGeneral,
    };
}

void VulkanRingInterop::submitGpuWaitForSlot(int slotIndex) {
    if (!m_slotsReady || !m_queue || slotIndex < 0 || slotIndex >= kSlotCount) return;
    RingSlot &slot = m_slots[static_cast<size_t>(slotIndex)];

    if (m_syncMode == InteropSyncMode::ExternalSemaphoreFd && slot.pendingExtSemWait
        && slot.vkExtSem != VK_NULL_HANDLE) {
        VkFence fence = slot.vkWaitFence;
        if (fence != VK_NULL_HANDLE) {
            if (slot.vkFenceInFlight) {
                vkWaitForFences(m_device, 1, &fence, VK_TRUE, 50ULL * 1000000ULL);
                slot.vkFenceInFlight = false;
            }
            vkResetFences(m_device, 1, &fence);
        }
        const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &slot.vkExtSem;
        submit.pWaitDstStageMask = &waitStage;
        if (vkQueueSubmit(m_queue, 1, &submit, fence) == VK_SUCCESS && fence != VK_NULL_HANDLE) {
            slot.vkFenceInFlight = true;
        }
        slot.pendingExtSemWait = false;
        return;
    }

    if (m_syncMode == InteropSyncMode::DmabufSyncFile && slot.pendingSyncFd >= 0
        && slot.vkSyncFileSem != VK_NULL_HANDLE && m_vkImportSemaphoreFd) {
        VkFence fence = slot.vkWaitFence;
        if (fence != VK_NULL_HANDLE && slot.vkFenceInFlight) {
            vkWaitForFences(m_device, 1, &fence, VK_TRUE, 50ULL * 1000000ULL);
            vkResetFences(m_device, 1, &fence);
            slot.vkFenceInFlight = false;
        }
        VkImportSemaphoreFdInfoKHR imp{};
        imp.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR;
        imp.semaphore = slot.vkSyncFileSem;
        imp.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
        imp.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        imp.fd = slot.pendingSyncFd;
        if (m_vkImportSemaphoreFd(m_device, &imp) == VK_SUCCESS) {
            slot.pendingSyncFd = -1; // Vulkan takes ownership of fd on VK_SUCCESS
            if (fence != VK_NULL_HANDLE) {
                vkResetFences(m_device, 1, &fence);
            }
            const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            VkSubmitInfo submit{};
            submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            submit.waitSemaphoreCount = 1;
            submit.pWaitSemaphores = &slot.vkSyncFileSem;
            submit.pWaitDstStageMask = &waitStage;
            if (vkQueueSubmit(m_queue, 1, &submit, fence) == VK_SUCCESS && fence != VK_NULL_HANDLE) {
                slot.vkFenceInFlight = true;
            }
        } else {
#ifdef Q_OS_UNIX
            ::close(slot.pendingSyncFd);
#endif
            slot.pendingSyncFd = -1;
        }
    }
}

void VulkanRingInterop::recordSamplingBarrier(VkCommandBuffer cmdBuf, int slotIndex) {
    if (!cmdBuf || !m_slotsReady || slotIndex < 0 || slotIndex >= kSlotCount) return;
    RingSlot &slot = m_slots[static_cast<size_t>(slotIndex)];
    if (slot.image == VK_NULL_HANDLE) return;

    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = slot.imageInGeneral ? VK_IMAGE_LAYOUT_GENERAL
                                            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = slot.image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmdBuf,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);
    slot.imageInGeneral = false;
}

void VulkanRingInterop::destroyRingResources() {
    if (m_device && m_slotsReady) {
        vkDeviceWaitIdle(m_device);
    }
    const bool hasGl = (m_context != EGL_NO_CONTEXT && makeCurrent());
    for (auto &slot : m_slots) {
        if (hasGl) {
            if (slot.glFence) {
                glDeleteSync(static_cast<GLsync>(slot.glFence));
                slot.glFence = nullptr;
            }
            if (slot.glExtSem && m_gl && m_gl->deleteSemaphores) {
                m_gl->deleteSemaphores(1, &slot.glExtSem);
                slot.glExtSem = 0;
            }
            if (slot.glFbo) {
                glBindFramebuffer(GL_FRAMEBUFFER, slot.glFbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                glDeleteFramebuffers(1, &slot.glFbo);
                slot.glFbo = 0;
            }
            if (slot.glTex) {
                glDeleteTextures(1, &slot.glTex);
                slot.glTex = 0;
            }
            if (slot.eglImage != EGL_NO_IMAGE_KHR && m_eglDestroyImage) {
                m_eglDestroyImage(m_display, slot.eglImage);
                slot.eglImage = EGL_NO_IMAGE_KHR;
            }
        }
#ifdef Q_OS_UNIX
        if (slot.pendingSyncFd >= 0) {
            ::close(slot.pendingSyncFd);
            slot.pendingSyncFd = -1;
        }
        if (slot.dmabufFd >= 0) {
            ::close(slot.dmabufFd);
            slot.dmabufFd = -1;
        }
#endif
        if (m_device) {
            if (slot.vkExtSem != VK_NULL_HANDLE) {
                vkDestroySemaphore(m_device, slot.vkExtSem, nullptr);
                slot.vkExtSem = VK_NULL_HANDLE;
            }
            if (slot.vkWaitFence != VK_NULL_HANDLE) {
                vkDestroyFence(m_device, slot.vkWaitFence, nullptr);
                slot.vkWaitFence = VK_NULL_HANDLE;
            }
            if (slot.vkSyncFileSem != VK_NULL_HANDLE) {
                vkDestroySemaphore(m_device, slot.vkSyncFileSem, nullptr);
                slot.vkSyncFileSem = VK_NULL_HANDLE;
            }
            if (slot.image != VK_NULL_HANDLE) {
                vkDestroyImage(m_device, slot.image, nullptr);
                slot.image = VK_NULL_HANDLE;
            }
            if (slot.memory != VK_NULL_HANDLE) {
                vkFreeMemory(m_device, slot.memory, nullptr);
                slot.memory = VK_NULL_HANDLE;
            }
        }
        slot.memorySize = 0;
        slot.vkFenceInFlight = false;
        slot.pendingExtSemWait = false;
        slot.imageInGeneral = true;
        slot.hasContent = false;
    }
    if (hasGl) {
        glFlush();
        doneCurrent();
    }
    m_slotsReady = false;
    m_size = QSize();
    m_modifierInfo.clear();
    m_nextWriteIndex = 0;
    m_latestReadIndex = -1;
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

void VulkanRingInterop::shutdown() {
    destroyRingResources();
    destroyEglContext();
    m_initialized = false;
    m_instance = VK_NULL_HANDLE;
    m_physDev = VK_NULL_HANDLE;
    m_device = VK_NULL_HANDLE;
    m_queue = VK_NULL_HANDLE;
    m_vkGetMemoryFd = nullptr;
    m_vkGetModProps = nullptr;
    m_vkGetSemaphoreFd = nullptr;
    m_vkImportSemaphoreFd = nullptr;
}

} // namespace luma
