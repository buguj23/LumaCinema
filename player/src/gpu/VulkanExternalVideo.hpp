#pragma once

#include <QSize>
#include <QtGlobal>
#include <QString>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <vulkan/vulkan.h>

#include <memory>

namespace luma {

// Zero-copy GL->Vulkan video surface for embedded libmpv:
//  1. Allocates a DRM-format-modifier (block-linear) RGBA16F VkImage on Qt's own
//     QRhi VkDevice and exports its dedicated allocation as a dma-buf fd
//     (VK_EXT_external_memory_dma_buf + VK_EXT_image_drm_format_modifier).
//  2. Creates a dedicated EGL/OpenGL 4.5 context on the same physical GPU and imports
//     the dma-buf as an EGLImage (EGL_EXT_image_dma_buf_import + modifiers); the
//     shared tiled layout is described by the DRM format modifier so GL and Vulkan
//     agree on every texel for all resolutions.
//  3. libmpv's OpenGL render API renders directly into the FBO backing that texture;
//     Qt Quick's Vulkan scene graph samples the same VkImage via QRhiTexture::createFrom().
// There is no CPU pixel readback/copy anywhere in the path.
class VulkanExternalVideo {
public:
    VulkanExternalVideo();
    ~VulkanExternalVideo();

    VulkanExternalVideo(const VulkanExternalVideo &) = delete;
    VulkanExternalVideo &operator=(const VulkanExternalVideo &) = delete;

    bool initialize(VkInstance instance,
                    VkPhysicalDevice physDev,
                    VkDevice device,
                    quint32 queueFamilyIndex,
                    quint32 queueIndex,
                    const QSize &size,
                    QString *error = nullptr);
    bool resize(const QSize &size, QString *error = nullptr);
    void shutdown();

    bool isValid() const { return m_image != VK_NULL_HANDLE && m_tex != 0 && m_fbo != 0; }
    VkImage vkImage() const { return m_image; }
    QSize size() const { return m_size; }
    unsigned int glFramebuffer() const { return m_fbo; }
    unsigned int glTexture() const { return m_tex; }
    const QString &rendererName() const { return m_glRenderer; }
    const QString &modifierInfo() const { return m_modifierInfo; }

    bool makeCurrent();
    void doneCurrent();

    // Records a Vulkan memory/layout barrier on an already-recording command buffer so
    // the image written by external OpenGL is visible to and sampleable by QRhi.
    void recordSamplingBarrier(VkCommandBuffer cmdBuf, bool imageStillInGeneral);

    // Resolves GL entry points for libmpv's mpv_opengl_init_params.get_proc_address.
    static void *glProcAddress(const char *name);

private:
    struct GlFns;

    bool createEglContext(VkPhysicalDevice physDev, QString *error);
    bool createResources(const QSize &size, QString *error);
    bool tryCreateWithModifier(quint64 modifier, const QSize &size, QString *error);
    bool transitionImageToGeneral(QString *error);
    void destroyResources();
    void destroyEglContext();

    VkInstance m_instance = VK_NULL_HANDLE;
    VkPhysicalDevice m_physDev = VK_NULL_HANDLE;
    VkDevice m_device = VK_NULL_HANDLE;
    quint32 m_queueFamily = 0;
    quint32 m_queueIndex = 0;
    VkQueue m_queue = VK_NULL_HANDLE;

    VkImage m_image = VK_NULL_HANDLE;
    VkDeviceMemory m_memory = VK_NULL_HANDLE;
    VkDeviceSize m_memorySize = 0;
    QSize m_size;
    QString m_modifierInfo;

    EGLDisplay m_display = EGL_NO_DISPLAY;
    EGLContext m_context = EGL_NO_CONTEXT;
    EGLSurface m_surface = EGL_NO_SURFACE;
    EGLConfig m_config = nullptr;
    QString m_glRenderer;

    PFNEGLCREATEIMAGEKHRPROC m_eglCreateImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC m_eglDestroyImage = nullptr;
    EGLImageKHR m_eglImage = EGL_NO_IMAGE_KHR;

    unsigned int m_tex = 0;
    unsigned int m_fbo = 0;

    std::unique_ptr<GlFns> m_gl;
};

} // namespace luma
