#define GL_GLEXT_PROTOTYPES 1
#include "backend/MpvVideoItem.hpp"
#include "backend/MpvPlayerController.hpp"
#include "gpu/VulkanExternalVideo.hpp"

#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>

#include <QDebug>
#include <QFile>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFramebufferObjectFormat>
#include <QQuickOpenGLUtils>
#include <QQuickWindow>
#include <QVulkanInstance>
#include <GL/gl.h>

#include <rhi/qrhi.h>
#include <rhi/qrhi_platform.h>

#include <cstring>

namespace luma {

namespace {
struct CallbackContext {
    std::weak_ptr<MpvRenderBridge> bridge;
};

void *getQtGlProcAddress(void * /*ctx*/, const char *name) {
    QOpenGLContext *glctx = QOpenGLContext::currentContext();
    if (!glctx) {
        return nullptr;
    }
    return reinterpret_cast<void *>(glctx->getProcAddress(QByteArray(name)));
}

void *getEglGlProcAddress(void * /*ctx*/, const char *name) {
    return VulkanExternalVideo::glProcAddress(name);
}

// Called from mpv's internal thread: ZERO QPointer access — posts strictly via SafeEmitter!
void onMpvRenderUpdate(void *ctx) {
    auto *cb = static_cast<CallbackContext *>(ctx);
    if (!cb) return;
    if (auto br = cb->bridge.lock()) {
        if (!br->alive.load(std::memory_order_acquire)) {
            return;
        }
        br->hasNewFrame.store(true, std::memory_order_release);
        if (br->emitter) {
            br->emitter->post([](MpvVideoItem *item) { item->onMpvUpdateRequested(); });
        }
    }
}

QShader loadQsb(const QString &resourcePath) {
    QFile f(resourcePath);
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning() << "[LumaCinema] Failed to open baked shader" << resourcePath;
        return {};
    }
    const QByteArray data = f.readAll();
    QShader shader = QShader::fromSerialized(data);
    if (!shader.isValid()) {
        qWarning() << "[LumaCinema] Invalid baked shader" << resourcePath;
    }
    return shader;
}

bool deleteRhiTexturesSafely(QRhiTexture *&tex) {
    if (!tex) return true;
    delete tex;
    tex = nullptr;
    return true;
}

class MpvRhiRenderer : public QQuickRhiItemRenderer {
public:
    explicit MpvRhiRenderer(std::shared_ptr<MpvRenderBridge> bridge)
        : m_bridge(std::move(bridge)) {}

    ~MpvRhiRenderer() override {
        if (m_swapConn) {
            QObject::disconnect(m_swapConn);
            m_swapConn = {};
        }
        if (m_renderCtx) {
            mpv_render_context_set_update_callback(m_renderCtx, nullptr, nullptr);
            if (m_isVulkan && m_vkVideo) {
                m_vkVideo->makeCurrent();
            }
            mpv_render_context_free(m_renderCtx);
            m_renderCtx = nullptr;
        }
        if (m_isVulkan && m_vkVideo) {
            m_vkVideo->doneCurrent();
            m_vkVideo.reset();
        }
        delete m_pipeline;
        m_pipeline = nullptr;
        if (m_srb) {
            delete m_srb;
            m_srb = nullptr;
        }
        deleteRhiTexturesSafely(m_tex);
        if (m_vbuf) {
            delete m_vbuf;
            m_vbuf = nullptr;
        }
        if (m_sampler) {
            delete m_sampler;
            m_sampler = nullptr;
        }
        if (!m_isVulkan && m_glFbo) {
            if (QOpenGLContext::currentContext()) {
                delete m_glFbo;
            }
            m_glFbo = nullptr;
        }
        delete m_cbCtx;
        m_cbCtx = nullptr;
    }

protected:
    void initialize(QRhiCommandBuffer *cb) override {
        Q_UNUSED(cb);
        QRhi *currentRhi = rhi();
        if (!currentRhi) {
            qWarning() << "[LumaCinema] MpvVideoItem: QRhi is null in initialize()";
            return;
        }
        if (m_rhi && m_rhi != currentRhi) {
            m_vkFailed = false;
            m_vkVideo.reset();
            invalidateNativeTexture();
        }
        m_rhi = currentRhi;
        m_isVulkan = (m_rhi->backend() == QRhi::Vulkan);
        const int backendKind = m_isVulkan ? 1 : ((m_rhi->backend() == QRhi::OpenGLES2) ? 2 : 3);
        if (!m_shadersLoaded) {
            m_vertShader = loadQsb(QStringLiteral(":/luma/mpv_present.vert.qsb"));
            m_fragShader = loadQsb(QStringLiteral(":/luma/mpv_present.frag.qsb"));
            m_shadersLoaded = m_vertShader.isValid() && m_fragShader.isValid();
        }
        // LNX-18: QQuickRhiItemRenderer::initialize() is invoked on every scene-graph sync (video fps)!
        // Deduplicate both the cross-thread post AND the startup banner so it fires ONCE per backend,
        // eliminating the 24–60 lines/sec (216k lines/hr) log & GUI event-queue storm!
        if (m_lastNotifiedBackendKind != backendKind) {
            m_lastNotifiedBackendKind = backendKind;
            if (m_bridge && m_bridge->emitter) {
                m_bridge->emitter->post([backendKind](MpvVideoItem *item) {
                    item->notifyRenderBackendKind(backendKind);
                });
            }
            qInfo().noquote() << "[LumaCinema] MpvVideoItem RHI backend:"
                              << QString::fromLatin1(m_rhi->backendName())
                              << "(QQuickRhiItem RGBA16F present pipeline)";
        }
    }

    void synchronize(QQuickRhiItem *item) override {
        auto *typed = static_cast<MpvVideoItem *>(item);
        if (!typed) {
            return;
        }
        m_bridge = typed->bridge();
        m_itemSize = typed->effectiveColorBufferSize();
        QQuickWindow *win = typed->window();
        if (win != m_attachedWindow) {
            if (m_swapConn) {
                QObject::disconnect(m_swapConn);
                m_swapConn = {};
            }
            m_attachedWindow = win;
            if (win) {
                m_swapConn = QObject::connect(win, &QQuickWindow::frameSwapped, win, [this]() {
                    if (m_renderCtx && m_pendingSwapReport.exchange(false, std::memory_order_acq_rel)) {
                        mpv_render_context_report_swap(m_renderCtx);
                    }
                }, Qt::DirectConnection);
            }
        }
    }

    void render(QRhiCommandBuffer *cb) override {
        if (!m_rhi) {
            m_rhi = rhi();
            if (m_rhi) {
                m_isVulkan = (m_rhi->backend() == QRhi::Vulkan);
            }
        }
        if (!m_rhi || !cb || !renderTarget() || m_rhi->isDeviceLost()
            || (m_bridge && m_bridge->sceneGraphFailed.load(std::memory_order_acquire))) {
            return;
        }

        const QSize rtSize = renderTarget()->pixelSize();
        if (rtSize.isEmpty()) {
            return;
        }

        // 1. Ensure the GPU-shared video surface exists at the current device-pixel size.
        const bool surfaceOk = m_isVulkan ? ensureVulkanSurface(rtSize) : ensureGlSurface(rtSize);

        // 2. Render libmpv into the shared FBO/texture (GL 4.5 context, full RGBA16F).
        bool hasFrame = false;
        if (surfaceOk) {
            hasFrame = renderMpvFrame(rtSize);
        }

        // 3. Wrap the native texture once per surface generation and (re)build the QRhi pipeline.
        if (surfaceOk) {
            ensureRenderTexture(rtSize);
        }
        if (!m_tex || !m_sampler || !m_shadersLoaded) {
            cb->beginPass(renderTarget(), QColor(0, 0, 0, 255), {1.0f, 0}, nullptr);
            cb->endPass();
            return;
        }
        if (!ensureVertexBuffer(cb) || !ensurePipeline()) {
            cb->beginPass(renderTarget(), QColor(0, 0, 0, 255), {1.0f, 0}, nullptr);
            cb->endPass();
            return;
        }

        // 3b. Make libmpv's external OpenGL writes visible to Vulkan sampling without
        //     moving pixels: a GPU-side acquire barrier on QRhi's active command buffer.
        if (m_isVulkan && m_vkVideo && m_tex) {
            if (auto *vkcb = static_cast<const QRhiVulkanCommandBufferNativeHandles *>(cb->nativeHandles())) {
                if (vkcb->commandBuffer) {
                    m_vkVideo->recordSamplingBarrier(vkcb->commandBuffer, m_vkLayoutGeneral);
                    m_tex->setNativeLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    m_vkLayoutGeneral = false;
                }
            }
        }

        // 4. Fullscreen triangle: external RGBA16F texture -> QQuickRhiItem RGBA16F color buffer.
        cb->beginPass(renderTarget(), QColor(0, 0, 0, 255), {1.0f, 0}, nullptr);
        cb->setGraphicsPipeline(m_pipeline);
        cb->setViewport(QRhiViewport(0, 0, float(rtSize.width()), float(rtSize.height())));
        cb->setScissor(QRhiScissor(0, 0, rtSize.width(), rtSize.height()));
        cb->setShaderResources(m_srb);
        const QRhiCommandBuffer::VertexInput vins(m_vbuf, 0);
        cb->setVertexInput(0, 1, &vins);
        cb->draw(3);
        cb->endPass();

        Q_UNUSED(hasFrame);
    }

private:
    bool ensureVulkanSurface(const QSize &size) {
        if (m_vkFailed) {
            return false;
        }
        if (!m_vkVideo) {
            auto *nh = const_cast<QRhiVulkanNativeHandles *>(
                static_cast<const QRhiVulkanNativeHandles *>(m_rhi->nativeHandles()));
            if (!nh || nh->dev == VK_NULL_HANDLE || nh->physDev == VK_NULL_HANDLE || !nh->inst) {
                qWarning() << "[LumaCinema] Vulkan RHI native handles unavailable for zero-copy interop";
                m_vkFailed = true;
                return false;
            }
            const VkInstance vkInstance = nh->inst->vkInstance();
            m_vkVideo = std::make_unique<VulkanExternalVideo>();
            QString err;
            if (!m_vkVideo->initialize(vkInstance, nh->physDev, nh->dev,
                                                         nh->gfxQueueFamilyIdx, nh->gfxQueueIdx, size, &err)) {
                qWarning().noquote() << "[LumaCinema] VulkanExternalVideo init failed:" << err
                                     << "— run with LUMA_RHI_BACKEND=opengl to use the GL fallback";
                m_vkFailed = true;
                m_vkVideo.reset();
                return false;
            }
            m_externalSerial = 1;
            return true;
        }
        if (m_vkVideo->size() != size) {
            invalidateNativeTexture();
            QString err;
            if (!m_vkVideo->resize(size, &err)) {
                qWarning().noquote() << "[LumaCinema] VulkanExternalVideo resize failed:" << err;
                m_vkFailed = true;
                return false;
            }
            m_externalSerial = 1;
        }
        return true;
    }

    bool ensureGlSurface(const QSize &size) {
        if (m_glFbo && m_glFbo->size() == size) {
            return true;
        }
        // Drop QRhi wrapper before the native GL texture is retired.
        invalidateNativeTexture();
        if (m_glFbo) {
            delete m_glFbo;
            m_glFbo = nullptr;
        }
        if (!QOpenGLContext::currentContext()) {
            qWarning() << "[LumaCinema] MpvVideoItem GL fallback: no current QOpenGLContext";
            return false;
        }
        QOpenGLFramebufferObjectFormat fmt;
        fmt.setAttachment(QOpenGLFramebufferObject::NoAttachment);
        fmt.setInternalTextureFormat(GL_RGBA16F);
        m_glFbo = new QOpenGLFramebufferObject(size, fmt);
        if (m_glFbo->isValid()) {
            m_glInternalFormat = GL_RGBA16F;
        } else {
            delete m_glFbo;
            fmt.setInternalTextureFormat(GL_RGBA8);
            m_glFbo = new QOpenGLFramebufferObject(size, fmt);
            m_glInternalFormat = GL_RGBA8;
            if (!m_glFbo || !m_glFbo->isValid()) {
                qWarning() << "[LumaCinema] MpvVideoItem GL fallback: FBO allocation failed" << size;
                delete m_glFbo;
                m_glFbo = nullptr;
                return false;
            }
        }
        m_externalSerial = 1;
        return true;
    }

    bool ensureMpvContext() {
        if (m_renderCtx) {
            return true;
        }
        if (m_mpvFailed || !m_bridge) {
            return false;
        }
        mpv_handle *mpv = m_bridge->mpv.load(std::memory_order_acquire);
        if (!mpv) {
            return false;
        }
        if (m_isVulkan) {
            if (!m_vkVideo || !m_vkVideo->makeCurrent()) {
                m_mpvFailed = true;
                qWarning() << "[LumaCinema] mpv: unable to make EGL video context current";
                return false;
            }
        } else if (!QOpenGLContext::currentContext()) {
            return false;
        }

        mpv_opengl_init_params glParams{
            m_isVulkan ? getEglGlProcAddress : getQtGlProcAddress,
            nullptr,
        };
        // IMPORTANT: Keep ADVANCED_CONTROL disabled (0) per libmpv render.h contract!
        // Enabling ADVANCED_CONTROL=1 forbids synchronous mpv_get_property()/mpv_set_property()
        // on the main thread that schedules mpv_render_context_update(), causing a 3-thread
        // deadlock during codec probing / video reconfig (100% reproducible on MJPEG AVI).
        int advanced = 0;
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, const_cast<char *>(MPV_RENDER_API_TYPE_OPENGL)},
            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glParams},
            {MPV_RENDER_PARAM_ADVANCED_CONTROL, &advanced},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };

        const int rc = mpv_render_context_create(&m_renderCtx, mpv, params);
        if (m_isVulkan && m_vkVideo) {
            m_vkVideo->doneCurrent();
        }
        if (rc >= 0) {
            m_cbCtx = new CallbackContext{m_bridge};
            mpv_render_context_set_update_callback(m_renderCtx, onMpvRenderUpdate, m_cbCtx);
            if (m_bridge->emitter) {
                m_bridge->emitter->post([](MpvVideoItem *item) { item->notifyRenderReady(); });
            }
            qInfo().noquote() << "[LumaCinema] mpv_render_context_create OK ("
                              << (m_isVulkan ? "Vulkan external-memory RGBA16F zero-copy via EGL/GL interop"
                                             : "OpenGL RHI native texture RGBA16F FBO")
                              << ", deadlock-free mode)";
            return true;
        }
        m_mpvFailed = true;
        qWarning() << "[LumaCinema] mpv_render_context_create FAILED:" << rc << mpv_error_string(rc);
        return false;
    }

    bool renderMpvFrame(const QSize &size) {
        if (!ensureMpvContext()) {
            return false;
        }
        if (!m_renderCtx || !m_bridge || !m_bridge->alive.load(std::memory_order_acquire)) {
            return false;
        }

        unsigned int glFbo = 0;
        int glInternalFormat = m_glInternalFormat;
        if (m_isVulkan) {
            if (!m_vkVideo || !m_vkVideo->makeCurrent()) {
                return false;
            }
            glFbo = m_vkVideo->glFramebuffer();
            glInternalFormat = GL_RGBA16F;
        } else {
            if (!m_glFbo) {
                return false;
            }
            glFbo = m_glFbo->handle();
        }

        const bool hadCallback = m_bridge->hasNewFrame.exchange(false, std::memory_order_acq_rel);
        const uint64_t flags = mpv_render_context_update(m_renderCtx);
        const bool isFreshVideoFrame = hadCallback || ((flags & MPV_RENDER_UPDATE_FRAME) != 0);

        mpv_opengl_fbo mpvFbo{
            .fbo = static_cast<int>(glFbo),
            .w = size.width(),
            .h = size.height(),
            .internal_format = glInternalFormat,
        };
        int flipY = 0;
        int depth = (glInternalFormat == GL_RGBA16F) ? 16 : 8;
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &mpvFbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flipY},
            {MPV_RENDER_PARAM_DEPTH, &depth},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };

        mpv_render_context_render(m_renderCtx, params);
        // libmpv issues raw GL commands into our FBO; complete them before the Vulkan/GL
        // QRhi pass samples the shared image later in this same frame.
        glFinish();

        if (m_isVulkan) {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            m_vkVideo->doneCurrent();
        }

        // Report swap AFTER actual QQuickWindow::frameSwapped (not before eglSwapBuffers!)
        // for accurate libmpv 60p/240Hz frame pacing; fall back to immediate report if detached.
        if (m_swapConn) {
            m_pendingSwapReport.store(true, std::memory_order_release);
        } else {
            mpv_render_context_report_swap(m_renderCtx);
        }

        if (!m_isVulkan) {
            // Let QRhi's GL backend invalidate its cached GL state after libmpv's raw GL calls.
            QQuickOpenGLUtils::resetOpenGLState();
        }

        // Measure REAL GPU swap cadence directly on the render thread (mutex-guarded shared_ptr, ZERO UB!)
        if (isFreshVideoFrame && !m_bridge->paused.load(std::memory_order_relaxed)) {
            if (auto buf = m_bridge->timingBuffer()) {
                buf->record();
            }
        }
        return true;
    }

    void invalidateNativeTexture() {
        delete m_tex;
        m_tex = nullptr;
        delete m_srb;
        m_srb = nullptr;
        delete m_pipeline;
        m_pipeline = nullptr;
        m_srbForSerial = 0;
    }

    void ensureRenderTexture(const QSize &size) {
        if (m_tex && m_texSize == size && m_texSerial == m_externalSerial) {
            return;
        }
        invalidateNativeTexture();
        m_tex = m_rhi->newTexture(QRhiTexture::RGBA16F, size, 1, {});
        m_tex->setPixelSize(size);
        bool created = false;
        if (m_isVulkan && m_vkVideo) {
            created = m_tex->createFrom({
                quint64(m_vkVideo->vkImage()),
                int(VK_IMAGE_LAYOUT_GENERAL),
            });
            m_vkLayoutGeneral = true;
        } else if (!m_isVulkan && m_glFbo) {
            created = m_tex->createFrom({
                quint64(m_glFbo->texture()),
                0,
            });
        }
        if (!created) {
            qWarning() << "[LumaCinema] QRhiTexture::createFrom failed for external video texture"
                       << size;
            delete m_tex;
            m_tex = nullptr;
            return;
        }
        m_texSize = size;
        m_texSerial = m_externalSerial;

        if (!m_sampler) {
            m_sampler = m_rhi->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None,
                                          QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge);
            const bool samplerOk = m_sampler->create();
            if (!samplerOk) {
                delete m_sampler;
                m_sampler = nullptr;
                return;
            }
        }
    }

    bool ensureVertexBuffer(QRhiCommandBuffer *cb) {
        if (!m_vbuf) {
            // Fullscreen triangle covering the viewport. The third vertex sits at
            // NDC y = +3 (twice the viewport height), so its texcoord must be
            // extrapolated past the top edge so the fragment shader's y-flip
            // (1 - v) still samples the full texture: Vulkan at NDC y=+3 maps to
            // v=-1, GL maps to v=+2 (both yield 1-v = 0/1 at the far edge). Without
            // extrapolation linear interpolation spans only part of the texture
            // and stretches/crops the video vertically.
            const float vBottom = m_isVulkan ? 1.0f : 0.0f; // NDC y = -1
            const float vFarTop = m_isVulkan ? -1.0f : 2.0f; // NDC y = +3 (y=+1 -> 0.0 / 1.0)
            const float verts[12] = {
                -1.0f, -1.0f, 0.0f, vBottom,
                 3.0f, -1.0f, 2.0f, vBottom,
                -1.0f,  3.0f, 0.0f, vFarTop,
            };
            std::memcpy(m_vertexData, verts, sizeof(verts));
            m_vbuf = m_rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer,
                                      static_cast<quint32>(sizeof(verts)));
            if (!m_vbuf->create()) {
                qWarning() << "[LumaCinema] QRhiBuffer(vertex)::create failed";
                delete m_vbuf;
                m_vbuf = nullptr;
                return false;
            }
            m_vbufUploaded = false;
        }
        if (!m_vbufUploaded) {
            QRhiResourceUpdateBatch *u = m_rhi->nextResourceUpdateBatch();
            u->uploadStaticBuffer(m_vbuf, static_cast<quint32>(0), static_cast<quint32>(sizeof(m_vertexData)), m_vertexData);
            cb->resourceUpdate(u);
            m_vbufUploaded = true;
        }
        return true;
    }

    bool ensurePipeline() {
        if (!m_tex || !m_sampler || !m_vbuf) {
            return false;
        }
        QRhiRenderPassDescriptor *rpDesc = renderTarget()->renderPassDescriptor();
        if (!rpDesc) {
            return false;
        }

        // (Re)build SRB if it is absent or bound texture changed.
        if (!m_srb) {
            m_srb = m_rhi->newShaderResourceBindings();
            m_srb->setBindings({
                QRhiShaderResourceBinding::sampledTexture(
                    0, QRhiShaderResourceBinding::FragmentStage, m_tex, m_sampler),
            });
            if (!m_srb->create()) {
                qWarning() << "[LumaCinema] QRhiShaderResourceBindings::create failed";
                delete m_srb;
                m_srb = nullptr;
                return false;
            }
            m_srbForSerial = m_externalSerial;
        }

        if (m_pipeline && m_pipelineRpDesc == rpDesc && m_pipelineSrb == m_srb
            && m_pipelineSampleCount == renderTarget()->sampleCount()) {
            return true;
        }

        delete m_pipeline;
        m_pipeline = m_rhi->newGraphicsPipeline();
        m_pipeline->setShaderStages({
            QRhiShaderStage(QRhiShaderStage::Vertex, m_vertShader),
            QRhiShaderStage(QRhiShaderStage::Fragment, m_fragShader),
        });
        QRhiVertexInputLayout inputLayout;
        inputLayout.setBindings({ QRhiVertexInputBinding(4 * sizeof(float)) });
        inputLayout.setAttributes({
            QRhiVertexInputAttribute(0, 0, QRhiVertexInputAttribute::Float2, 0),
            QRhiVertexInputAttribute(0, 1, QRhiVertexInputAttribute::Float2, 2 * sizeof(float)),
        });
        m_pipeline->setVertexInputLayout(inputLayout);
        m_pipeline->setShaderResourceBindings(m_srb);
        m_pipeline->setRenderPassDescriptor(rpDesc);
        m_pipeline->setSampleCount(renderTarget()->sampleCount());
        m_pipeline->setTopology(QRhiGraphicsPipeline::Triangles);
        m_pipeline->setCullMode(QRhiGraphicsPipeline::None);
        m_pipeline->setDepthTest(false);
        m_pipeline->setDepthWrite(false);
        if (!m_pipeline->create()) {
            qWarning() << "[LumaCinema] QRhiGraphicsPipeline::create failed";
            delete m_pipeline;
            m_pipeline = nullptr;
            return false;
        }
        m_pipelineRpDesc = rpDesc;
        m_pipelineSrb = m_srb;
        m_pipelineSampleCount = renderTarget()->sampleCount();
        return true;
    }

    std::shared_ptr<MpvRenderBridge> m_bridge;
    QRhi *m_rhi = nullptr;
    bool m_isVulkan = false;
    int m_lastNotifiedBackendKind = -1;
    bool m_shadersLoaded = false;
    QShader m_vertShader;
    QShader m_fragShader;
    QSize m_itemSize;

    std::unique_ptr<VulkanExternalVideo> m_vkVideo;
    bool m_vkFailed = false;
    QOpenGLFramebufferObject *m_glFbo = nullptr;
    GLenum m_glInternalFormat = GL_RGBA16F;

    QRhiBuffer *m_vbuf = nullptr;
    bool m_vbufUploaded = false;
    float m_vertexData[12] = {};
    QRhiTexture *m_tex = nullptr;
    QSize m_texSize;
    quint64 m_externalSerial = 0;
    quint64 m_texSerial = 0;
    bool m_vkLayoutGeneral = false;
    QRhiSampler *m_sampler = nullptr;
    QRhiShaderResourceBindings *m_srb = nullptr;
    quint64 m_srbForSerial = 0;
    QRhiGraphicsPipeline *m_pipeline = nullptr;
    QRhiRenderPassDescriptor *m_pipelineRpDesc = nullptr;
    QRhiShaderResourceBindings *m_pipelineSrb = nullptr;
    int m_pipelineSampleCount = 1;

    mpv_render_context *m_renderCtx = nullptr;
    bool m_mpvFailed = false;
    CallbackContext *m_cbCtx = nullptr;
    QQuickWindow *m_attachedWindow = nullptr;
    QMetaObject::Connection m_swapConn;
    std::atomic<bool> m_pendingSwapReport{false};
};

} // namespace

MpvVideoItem::MpvVideoItem(QQuickItem *parent)
    : QQuickRhiItem(parent), m_bridge(std::make_shared<MpvRenderBridge>()) {
    m_bridge->emitter = std::make_shared<SafeEmitter<MpvVideoItem>>(this);
    setFlag(QQuickItem::ItemHasContents, true);
    setColorBufferFormat(QQuickRhiItem::TextureFormat::RGBA16F);
    setAlphaBlending(false);
    setMirrorVertically(false);
    setSampleCount(1);
    connect(this, &QQuickItem::windowChanged, this, [this](QQuickWindow *win) {
        if (m_windowSgErrorConn) {
            QObject::disconnect(m_windowSgErrorConn);
            m_windowSgErrorConn = {};
        }
        if (win) {
            m_bridge->sceneGraphFailed.store(false, std::memory_order_release);
            m_windowSgErrorConn = connect(
                win, &QQuickWindow::sceneGraphError, this,
                [this](QQuickWindow::SceneGraphError /*error*/, const QString & /*message*/) {
                    m_bridge->sceneGraphFailed.store(true, std::memory_order_release);
                });
        }
    });
}

MpvVideoItem::~MpvVideoItem() {
    if (m_windowSgErrorConn) {
        QObject::disconnect(m_windowSgErrorConn);
        m_windowSgErrorConn = {};
    }
    m_bridge->alive.store(false, std::memory_order_release);
    if (m_bridge->emitter) {
        m_bridge->emitter->invalidate();
    }
    if (m_controller) {
        m_controller->setRenderContextReady(false);
    }
}

QQuickRhiItemRenderer *MpvVideoItem::createRenderer() {
    return new MpvRhiRenderer(m_bridge);
}

QObject *MpvVideoItem::controller() const {
    return m_controller;
}

void MpvVideoItem::setController(QObject *ctrl) {
    auto *typed = qobject_cast<MpvPlayerController *>(ctrl);
    if (m_controller == typed) {
        return;
    }
    if (m_controller) {
        disconnect(m_controller, nullptr, this, nullptr);
    }
    m_controller = typed;
    if (m_controller) {
        m_controller->ensureInitialized();
        m_bridge->mpv.store(m_controller->rawHandle(), std::memory_order_release);
        m_bridge->paused.store(m_controller->paused(), std::memory_order_relaxed);
        m_bridge->setTimingBuffer(m_controller->timingBuffer());
        connect(m_controller, &MpvPlayerController::playbackStateChanged, this, [this]() {
            if (m_controller) {
                m_bridge->paused.store(m_controller->paused(), std::memory_order_relaxed);
            }
        });
        connect(m_controller, &MpvPlayerController::engineStateChanged, this, [this]() {
            if (m_controller) {
                m_bridge->mpv.store(m_controller->rawHandle(), std::memory_order_release);
                update();
            }
        });
    } else {
        m_bridge->mpv.store(nullptr, std::memory_order_release);
        m_bridge->setTimingBuffer(nullptr);
    }
    emit controllerChanged();
    update();
}

void MpvVideoItem::notifyRenderBackendKind(int kind) {
    if (m_controller) {
        m_controller->setEmbeddedBackendKind(kind);
    }
}

void MpvVideoItem::notifyRenderReady() {
    if (!m_renderReady) {
        m_renderReady = true;
        emit renderReadyChanged();
    }
    if (m_controller) {
        m_controller->setRenderContextReady(true);
    }
}

void MpvVideoItem::onMpvUpdateRequested() {
    if (m_bridge && m_bridge->sceneGraphFailed.load(std::memory_order_acquire)) {
        return;
    }
    if (isVisible()) {
        update();
    }
    emit mpvFrameReady();
}

} // namespace luma
