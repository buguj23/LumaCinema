#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#include "gpu/VulkanExternalVideo.hpp"

#include <EGL/eglext.h>
#include <GL/glext.h>
#include <libdrm/drm_fourcc.h>

#include <QDebug>
#include <QFile>

#include <algorithm>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>
#include <vector>

namespace luma {

struct VulkanExternalVideo::GlFns {
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC eglImageTargetTexture2D = nullptr;
};

namespace {

void setError(QString *error, const QString &msg) {
    if (error) *error = msg;
    qWarning().noquote() << "[LumaCinema] VulkanExternalVideo:" << msg;
}

QString normalizedName(QString s) {
    s = s.toLower();
    s.replace(QStringLiteral("(r)"), QString());
    s.replace(QStringLiteral("(tm)"), QString());
    s.replace(QStringLiteral("mesa"), QString());
    s.replace(QStringLiteral("/pcie/sse2"), QString());
    s.remove(QLatin1Char(' '));
    s.remove(QLatin1Char('-'));
    s.remove(QLatin1Char('_'));
    return s;
}

} // namespace

VulkanExternalVideo::VulkanExternalVideo() = default;

VulkanExternalVideo::~VulkanExternalVideo() {
    shutdown();
}

void *VulkanExternalVideo::glProcAddress(const char *name) {
    if (!name) return nullptr;
    void *p = reinterpret_cast<void *>(eglGetProcAddress(name));
    if (!p) p = ::dlsym(RTLD_DEFAULT, name);
    return p;
}

bool VulkanExternalVideo::createEglContext(VkPhysicalDevice physDev, QString *error) {
    VkPhysicalDeviceProperties vkProps{};
    vkGetPhysicalDeviceProperties(physDev, &vkProps);
    const QString vkName = QString::fromLatin1(vkProps.deviceName);
    const QString vkNorm = normalizedName(vkName);

    auto queryDevices = reinterpret_cast<PFNEGLQUERYDEVICESEXTPROC>(eglGetProcAddress("eglQueryDevicesEXT"));
    auto queryDeviceString = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(eglGetProcAddress("eglQueryDeviceStringEXT"));
    auto getPlatformDisplay = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (!queryDevices || !queryDeviceString || !getPlatformDisplay) {
        setError(error, QStringLiteral("EGL_EXT_platform_device is unavailable"));
        return false;
    }

    EGLDeviceEXT eglDevices[16] = {};
    EGLint deviceCount = 0;
    if (!queryDevices(16, eglDevices, &deviceCount) || deviceCount <= 0) {
        setError(error, QStringLiteral("eglQueryDevicesEXT returned no devices"));
        return false;
    }
    if (!eglBindAPI(EGL_OPENGL_API)) {
        setError(error, QStringLiteral("eglBindAPI(EGL_OPENGL_API) failed"));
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
        const char *exts = queryDeviceString(eglDevices[i], EGL_EXTENSIONS);
        if (exts && std::strstr(exts, "EGL_MESA_device_software")) {
            continue; // never pair a hardware Vulkan device with llvmpipe/swrast
        }
        EGLDisplay display = getPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, eglDevices[i], nullptr);
        if (display == EGL_NO_DISPLAY) continue;
        EGLint major = 0, minor = 0;
        if (!eglInitialize(display, &major, &minor)) {
            continue;
        }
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
        bool current = surface != EGL_NO_SURFACE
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
        const char *rendererRaw = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
        const QString renderer = rendererRaw ? QString::fromLatin1(rendererRaw) : QString();
        const QString normRenderer = normalizedName(renderer);
        int score = 0;
        if (!vkNorm.isEmpty() && normRenderer.contains(vkNorm)) {
            score = 10000;
        } else {
            const QString vkShort = normalizedName(vkName.section(QLatin1Char('('), 0, 0));
            if (!vkShort.isEmpty() && normRenderer.contains(vkShort)) score += 500;
            if (vkProps.vendorID == 0x10de && normRenderer.contains(QStringLiteral("nvidia"))) score += 800;
            if (vkProps.vendorID == 0x8086 && normRenderer.contains(QStringLiteral("intel"))) score += 800;
            if ((vkProps.vendorID == 0x1002 || vkProps.vendorID == 0x1022)
                && (normRenderer.contains(QStringLiteral("amd")) || normRenderer.contains(QStringLiteral("radeon")))) {
                score += 800;
            }
        }
        if (exts && std::strstr(exts, "EGL_NV_device_cuda")) {
            score += 100; // preferred CUDA-capable display path on NVIDIA
        }
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

        if (score > bestScore) {
            if (bestContext != EGL_NO_CONTEXT) {
                eglMakeCurrent(bestDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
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
        setError(error, QStringLiteral("Unable to create an EGL/OpenGL 4.5 context on the Vulkan GPU"));
        return false;
    }
    m_display = bestDisplay;
    m_context = bestContext;
    m_surface = bestSurface;
    m_config = bestConfig;
    m_glRenderer = bestRenderer;
    m_eglCreateImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(glProcAddress("eglCreateImageKHR"));
    m_eglDestroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(glProcAddress("eglDestroyImageKHR"));
    m_gl = std::make_unique<GlFns>();
    m_gl->eglImageTargetTexture2D = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
        glProcAddress("glEGLImageTargetTexture2DOES"));
    if (!m_eglCreateImage || !m_eglDestroyImage || !m_gl->eglImageTargetTexture2D) {
        setError(error, QStringLiteral("EGL/GL EGLImage entry points are missing on %1").arg(bestRenderer));
        destroyEglContext();
        return false;
    }
    return true;
}

bool VulkanExternalVideo::makeCurrent() {
    if (m_display == EGL_NO_DISPLAY || m_context == EGL_NO_CONTEXT) return false;
    if (eglGetCurrentContext() == m_context && eglGetCurrentDisplay() == m_display) return true;
    if (m_surface != EGL_NO_SURFACE) {
        return eglMakeCurrent(m_display, m_surface, m_surface, m_context);
    }
    return eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, m_context);
}

void VulkanExternalVideo::doneCurrent() {
    if (m_display != EGL_NO_DISPLAY && eglGetCurrentDisplay() == m_display) {
        eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
}

bool VulkanExternalVideo::initialize(VkInstance instance,
                                     VkPhysicalDevice physDev,
                                     VkDevice device,
                                     quint32 queueFamilyIndex,
                                     quint32 queueIndex,
                                     const QSize &size,
                                     QString *error) {
    if (m_device) shutdown();
    if (instance == VK_NULL_HANDLE || physDev == VK_NULL_HANDLE || device == VK_NULL_HANDLE) {
        setError(error, QStringLiteral("Invalid Vulkan handles"));
        return false;
    }
    m_instance = instance;
    m_physDev = physDev;
    m_device = device;
    m_queueFamily = queueFamilyIndex;
    m_queueIndex = queueIndex;
    vkGetDeviceQueue(m_device, m_queueFamily, m_queueIndex, &m_queue);

    auto fnGetFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(m_device, "vkGetMemoryFdKHR"));
    auto fnGetModProps = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
        vkGetDeviceProcAddr(m_device, "vkGetImageDrmFormatModifierPropertiesEXT"));
    if (!fnGetFd || !fnGetModProps) {
        setError(error, QStringLiteral("Vulkan external-memory DMA-BUF / DRM-format-modifier extensions are not enabled on Qt's VkDevice"));
        shutdown();
        return false;
    }
    if (!createEglContext(physDev, error)) {
        shutdown();
        return false;
    }
    if (!createResources(size, error)) {
        shutdown();
        return false;
    }
    return true;
}

bool VulkanExternalVideo::resize(const QSize &size, QString *error) {
    if (!m_device) {
        setError(error, QStringLiteral("resize() before initialize()"));
        return false;
    }
    const QSize clamped(std::max(128, size.width()), std::max(128, size.height()));
    if (m_image != VK_NULL_HANDLE && m_size == clamped) return true;
    destroyResources();
    return createResources(clamped, error);
}

bool VulkanExternalVideo::transitionImageToGeneral(QString *error) {
    Q_UNUSED(error);
    if (!m_device || !m_queue || m_image == VK_NULL_HANDLE) return false;
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = m_queueFamily;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (vkCreateCommandPool(m_device, &poolInfo, nullptr, &pool) != VK_SUCCESS) {
        return false;
    }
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
    bool ok = vkBeginCommandBuffer(cb, &beginInfo) == VK_SUCCESS;
    if (ok) {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = m_image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
        vkCmdPipelineBarrier(cb,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
        ok = vkEndCommandBuffer(cb) == VK_SUCCESS;
    }
    if (ok) {
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cb;
        ok = vkQueueSubmit(m_queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS;
        if (ok) {
            vkQueueWaitIdle(m_queue);
        }
    }
    vkDestroyCommandPool(m_device, pool, nullptr);
    return ok;
}

bool VulkanExternalVideo::tryCreateWithModifier(quint64 modifier, const QSize &sz, QString *error) {
    auto fnGetFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(m_device, "vkGetMemoryFdKHR"));
    auto fnGetModProps = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
        vkGetDeviceProcAddr(m_device, "vkGetImageDrmFormatModifierPropertiesEXT"));
    if (!fnGetFd || !fnGetModProps) {
        setError(error, QStringLiteral("Missing Vulkan external-memory function pointers"));
        return false;
    }

    VkImageDrmFormatModifierListCreateInfoEXT modList{};
    modList.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
    modList.drmFormatModifierCount = 1;
    const uint64_t modValue = static_cast<uint64_t>(modifier);
    modList.pDrmFormatModifiers = &modValue;

    VkExternalMemoryImageCreateInfo extInfo{};
    extInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    extInfo.pNext = &modList;
    extInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkImageCreateInfo imgInfo{};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.pNext = &extInfo;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    imgInfo.extent = {static_cast<uint32_t>(sz.width()), static_cast<uint32_t>(sz.height()), 1};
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
        setError(error, QStringLiteral("vkCreateImage(DRM modifier 0x%1) failed: %2")
                            .arg(modifier, 0, 16).arg(int(r)));
        return false;
    }

    VkImageDrmFormatModifierPropertiesEXT actualMod{};
    actualMod.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT;
    r = fnGetModProps(m_device, image, &actualMod);
    if (r != VK_SUCCESS) {
        vkDestroyImage(m_device, image, nullptr);
        setError(error, QStringLiteral("vkGetImageDrmFormatModifierPropertiesEXT failed: %1").arg(int(r)));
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
        setError(error, QStringLiteral("No suitable Vulkan memory type for external image"));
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
        setError(error, QStringLiteral("vkAllocateMemory(exportable dma-buf) failed: %1").arg(int(r)));
        return false;
    }
    r = vkBindImageMemory(m_device, image, memory, 0);
    if (r != VK_SUCCESS) {
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        setError(error, QStringLiteral("vkBindImageMemory failed: %1").arg(int(r)));
        return false;
    }

    // Establish GENERAL as the image's external-shared layout before GL writes to it.
    m_image = image;
    const bool transitioned = transitionImageToGeneral(error);
    m_image = VK_NULL_HANDLE;
    if (!transitioned) {
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        setError(error, QStringLiteral("Failed to transition external image to GENERAL"));
        return false;
    }

    VkMemoryGetFdInfoKHR fdInfo{};
    fdInfo.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    fdInfo.memory = memory;
    fdInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int fd = -1;
    r = fnGetFd(m_device, &fdInfo, &fd);
    if (r != VK_SUCCESS || fd < 0) {
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        setError(error, QStringLiteral("vkGetMemoryFdKHR(DMA_BUF) failed: %1").arg(int(r)));
        return false;
    }

    if (!makeCurrent()) {
        ::close(fd);
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        setError(error, QStringLiteral("Unable to make mpv EGL context current"));
        return false;
    }
    while (glGetError() != GL_NO_ERROR) {}

    const EGLint attrs[] = {
        EGL_WIDTH, sz.width(),
        EGL_HEIGHT, sz.height(),
        EGL_LINUX_DRM_FOURCC_EXT, DRM_FORMAT_ABGR16161616F,
        EGL_DMA_BUF_PLANE0_FD_EXT, fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, static_cast<EGLint>(layout.offset),
        EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<EGLint>(layout.rowPitch),
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, static_cast<EGLint>(actualMod.drmFormatModifier & 0xffffffffu),
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, static_cast<EGLint>(actualMod.drmFormatModifier >> 32),
        EGL_NONE
    };
    EGLImageKHR eglImage = m_eglCreateImage(m_display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                                            nullptr, attrs);
    const EGLint eglErr = eglGetError();
    ::close(fd);
    if (eglImage == EGL_NO_IMAGE_KHR) {
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        setError(error, QStringLiteral("eglCreateImageKHR(dma-buf modifier 0x%1, %2x%3) failed: 0x%4")
                            .arg(actualMod.drmFormatModifier, 0, 16)
                            .arg(sz.width()).arg(sz.height()).arg(eglErr, 0, 16));
        return false;
    }

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    m_gl->eglImageTargetTexture2D(GL_TEXTURE_2D, reinterpret_cast<GLeglImageOES>(eglImage));
    GLenum glErr = glGetError();
    if (glErr != GL_NO_ERROR) {
        glDeleteTextures(1, &tex);
        m_eglDestroyImage(m_display, eglImage);
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        setError(error, QStringLiteral("glEGLImageTargetTexture2DOES failed: 0x%1").arg(glErr, 0, 16));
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
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        m_eglDestroyImage(m_display, eglImage);
        vkFreeMemory(m_device, memory, nullptr);
        vkDestroyImage(m_device, image, nullptr);
        setError(error, QStringLiteral("External GL FBO incomplete: 0x%1").arg(status, 0, 16));
        return false;
    }
    glViewport(0, 0, sz.width(), sz.height());
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    m_image = image;
    m_memory = memory;
    m_memorySize = req.size;
    m_size = sz;
    m_eglImage = eglImage;
    m_tex = tex;
    m_fbo = fbo;
    m_modifierInfo = QStringLiteral("drm-mod 0x%1 pitch=%2 offset=%3")
                         .arg(actualMod.drmFormatModifier, 0, 16)
                         .arg(layout.rowPitch).arg(layout.offset);
    qInfo().noquote() << "[LumaCinema] Vulkan<->GL dma-buf zero-copy RGBA16F surface ready:"
                      << sz << "on" << m_glRenderer << m_modifierInfo;
    return true;
}

bool VulkanExternalVideo::createResources(const QSize &requestedSize, QString *error) {
    const QSize sz(std::max(128, requestedSize.width()), std::max(128, requestedSize.height()));

    VkFormatProperties2 fmtProps{};
    fmtProps.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    VkDrmFormatModifierPropertiesListEXT modList{};
    modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
    fmtProps.pNext = &modList;
    vkGetPhysicalDeviceFormatProperties2(m_physDev, VK_FORMAT_R16G16B16A16_SFLOAT, &fmtProps);
    if (modList.drmFormatModifierCount == 0) {
        setError(error, QStringLiteral("Driver reports no DRM format modifiers for RGBA16F"));
        return false;
    }
    std::vector<VkDrmFormatModifierPropertiesEXT> props(modList.drmFormatModifierCount);
    modList.pDrmFormatModifierProperties = props.data();
    vkGetPhysicalDeviceFormatProperties2(m_physDev, VK_FORMAT_R16G16B16A16_SFLOAT, &fmtProps);

    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
                                      | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
                                      | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
    QString lastError;
    for (const auto &m : props) {
        if ((m.drmFormatModifierTilingFeatures & need) != need) {
            continue;
        }
        if (m.drmFormatModifierPlaneCount != 1) {
            continue;
        }
        QString err;
        if (tryCreateWithModifier(m.drmFormatModifier, sz, &err)) {
            return true;
        }
        lastError = err;
    }
    setError(error, lastError.isEmpty()
                        ? QStringLiteral("No DRM format modifier supports RGBA16F color-attachment+sampled")
                        : lastError);
    return false;
}


void VulkanExternalVideo::recordSamplingBarrier(VkCommandBuffer cmdBuf, bool imageStillInGeneral) {
    if (!cmdBuf || m_image == VK_NULL_HANDLE) return;
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = imageStillInGeneral ? VK_IMAGE_LAYOUT_GENERAL
                                            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = m_image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // OpenGL wrote through an external API; make those writes available to Vulkan shaders.
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmdBuf,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &barrier);
}

void VulkanExternalVideo::destroyResources() {
    if (m_device && m_image != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(m_device);
    }
    if (m_context != EGL_NO_CONTEXT && (m_tex || m_fbo || m_eglImage != EGL_NO_IMAGE_KHR)) {
        makeCurrent();
        if (m_fbo) {
            glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glDeleteFramebuffers(1, &m_fbo);
            m_fbo = 0;
        }
        if (m_tex) {
            glDeleteTextures(1, &m_tex);
            m_tex = 0;
        }
        if (m_eglImage != EGL_NO_IMAGE_KHR && m_eglDestroyImage) {
            m_eglDestroyImage(m_display, m_eglImage);
            m_eglImage = EGL_NO_IMAGE_KHR;
        }
        glFinish();
    }
    if (m_device && m_image != VK_NULL_HANDLE) {
        vkDestroyImage(m_device, m_image, nullptr);
        m_image = VK_NULL_HANDLE;
    }
    if (m_device && m_memory != VK_NULL_HANDLE) {
        vkFreeMemory(m_device, m_memory, nullptr);
        m_memory = VK_NULL_HANDLE;
    }
    m_memorySize = 0;
    m_size = QSize();
    m_modifierInfo.clear();
}

void VulkanExternalVideo::destroyEglContext() {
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
}

void VulkanExternalVideo::shutdown() {
    destroyResources();
    destroyEglContext();
    m_instance = VK_NULL_HANDLE;
    m_physDev = VK_NULL_HANDLE;
    m_device = VK_NULL_HANDLE;
    m_queue = VK_NULL_HANDLE;
}

} // namespace luma
