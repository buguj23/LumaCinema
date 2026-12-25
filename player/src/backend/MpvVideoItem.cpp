#include "backend/MpvVideoItem.hpp"
#include "backend/MpvPlayerController.hpp"

#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>

#include <QDebug>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFramebufferObjectFormat>
#include <QQuickOpenGLUtils>
#include <QQuickWindow>

namespace luma {

namespace {

struct CallbackContext {
    std::weak_ptr<MpvRenderBridge> bridge;
};

void *getGlProcAddress(void * /*ctx*/, const char *name) {
    QOpenGLContext *glctx = QOpenGLContext::currentContext();
    if (!glctx) {
        return nullptr;
    }
    return reinterpret_cast<void *>(glctx->getProcAddress(QByteArray(name)));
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

class MpvFboRenderer : public QQuickFramebufferObject::Renderer {
public:
    explicit MpvFboRenderer(std::shared_ptr<MpvRenderBridge> bridge)
        : m_bridge(std::move(bridge)) {}

    ~MpvFboRenderer() override {
        if (m_swapConn) {
            QObject::disconnect(m_swapConn);
            m_swapConn = {};
        }
        if (m_renderCtx) {
            mpv_render_context_set_update_callback(m_renderCtx, nullptr, nullptr);
            mpv_render_context_free(m_renderCtx);
            m_renderCtx = nullptr;
        }
        delete m_cbCtx;
        m_cbCtx = nullptr;
    }

    QOpenGLFramebufferObject *createFramebufferObject(const QSize &size) override {
        QOpenGLFramebufferObjectFormat fmt;
        fmt.setAttachment(QOpenGLFramebufferObject::NoAttachment);
        fmt.setInternalTextureFormat(GL_RGBA16F);
        auto *fbo = new QOpenGLFramebufferObject(size, fmt);
        if (fbo->isValid()) {
            m_fboInternalFormat = GL_RGBA16F;
        } else {
            delete fbo;
            fmt.setInternalTextureFormat(GL_RGBA8);
            fbo = new QOpenGLFramebufferObject(size, fmt);
            m_fboInternalFormat = GL_RGBA8;
        }
        return fbo;
    }

    void ensureContext() {
        if (m_renderCtx || !m_bridge) {
            return;
        }
        mpv_handle *mpv = m_bridge->mpv.load(std::memory_order_acquire);
        if (!mpv) {
            return;
        }

        mpv_opengl_init_params glParams{getGlProcAddress, nullptr};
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
        if (rc >= 0) {
            m_cbCtx = new CallbackContext{m_bridge};
            mpv_render_context_set_update_callback(m_renderCtx, onMpvRenderUpdate, m_cbCtx);
            if (m_bridge->emitter) {
                m_bridge->emitter->post([](MpvVideoItem *item) { item->notifyRenderReady(); });
            }
            qInfo() << "[LumaCinema] mpv_render_context_create OK (GL_RGBA16F, deadlock-free mode)";
        } else {
            qWarning() << "[LumaCinema] mpv_render_context_create FAILED:" << rc << mpv_error_string(rc);
        }
    }

    void render() override {
        ensureContext();
        if (!m_renderCtx || !m_bridge || !m_bridge->alive.load(std::memory_order_acquire)) {
            return;
        }

        QOpenGLFramebufferObject *fbo = framebufferObject();
        if (!fbo) {
            return;
        }

        const bool hadCallback = m_bridge->hasNewFrame.exchange(false, std::memory_order_acq_rel);
        const uint64_t flags = mpv_render_context_update(m_renderCtx);
        const bool isFreshVideoFrame = hadCallback || ((flags & MPV_RENDER_UPDATE_FRAME) != 0);

        mpv_opengl_fbo mpvFbo{
            .fbo = static_cast<int>(fbo->handle()),
            .w = fbo->width(),
            .h = fbo->height(),
            .internal_format = static_cast<int>(m_fboInternalFormat),
        };
        int flipY = 0;
        int depth = (m_fboInternalFormat == GL_RGBA16F) ? 16 : 8;
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &mpvFbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flipY},
            {MPV_RENDER_PARAM_DEPTH, &depth},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };

        mpv_render_context_render(m_renderCtx, params);
        // Report swap AFTER actual QQuickWindow::frameSwapped (not before eglSwapBuffers!)
        // for accurate libmpv 60p/240Hz frame pacing; fall back to immediate report if detached.
        if (m_swapConn) {
            m_pendingSwapReport.store(true, std::memory_order_release);
        } else {
            mpv_render_context_report_swap(m_renderCtx);
        }
        QQuickOpenGLUtils::resetOpenGLState();

        // Measure REAL GPU swap cadence directly on the render thread (mutex-guarded shared_ptr, ZERO UB!)
        if (isFreshVideoFrame && !m_bridge->paused.load(std::memory_order_relaxed)) {
            if (auto buf = m_bridge->timingBuffer()) {
                buf->record();
            }
        }
    }

    void synchronize(QQuickFramebufferObject *item) override {
        auto *typed = static_cast<MpvVideoItem *>(item);
        if (typed) {
            m_bridge = typed->bridge();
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
    }

private:
    std::shared_ptr<MpvRenderBridge> m_bridge;
    mpv_render_context *m_renderCtx = nullptr;
    CallbackContext *m_cbCtx = nullptr;
    GLenum m_fboInternalFormat = GL_RGBA16F;
    QQuickWindow *m_attachedWindow = nullptr;
    QMetaObject::Connection m_swapConn;
    std::atomic<bool> m_pendingSwapReport{false};
};

} // namespace

MpvVideoItem::MpvVideoItem(QQuickItem *parent)
    : QQuickFramebufferObject(parent), m_bridge(std::make_shared<MpvRenderBridge>()) {
    m_bridge->emitter = std::make_shared<SafeEmitter<MpvVideoItem>>(this);
    setMirrorVertically(false);
    setTextureFollowsItemSize(true);
}

MpvVideoItem::~MpvVideoItem() {
    m_bridge->alive.store(false, std::memory_order_release);
    if (m_bridge->emitter) {
        m_bridge->emitter->invalidate();
    }
    if (m_controller) {
        m_controller->setRenderContextReady(false);
    }
}

QQuickFramebufferObject::Renderer *MpvVideoItem::createRenderer() const {
    return new MpvFboRenderer(m_bridge);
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
    if (isVisible()) {
        update();
    }
    emit mpvFrameReady();
}

} // namespace luma
