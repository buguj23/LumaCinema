#include "backend/MpvVideoItem.hpp"
#include "backend/MpvPlayerController.hpp"

#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>

#include <QDebug>
#include <QMetaObject>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFramebufferObjectFormat>
#include <QPointer>
#include <QQuickWindow>

namespace luma {

namespace {

struct CallbackContext {
    std::weak_ptr<MpvRenderBridge> bridge;
    QPointer<MpvVideoItem> item;
};

void *getGlProcAddress(void * /*ctx*/, const char *name) {
    QOpenGLContext *glctx = QOpenGLContext::currentContext();
    if (!glctx) {
        return nullptr;
    }
    return reinterpret_cast<void *>(glctx->getProcAddress(QByteArray(name)));
}

void onMpvRenderUpdate(void *ctx) {
    auto *cb = static_cast<CallbackContext *>(ctx);
    if (!cb) return;
    if (auto br = cb->bridge.lock()) {
        if (!br->alive.load(std::memory_order_acquire)) {
            return;
        }
        br->hasNewFrame.store(true, std::memory_order_release);
        QPointer<MpvVideoItem> target = cb->item;
        if (target) {
            QMetaObject::invokeMethod(target, &MpvVideoItem::onMpvUpdateRequested, Qt::QueuedConnection);
        }
    }
}

class MpvFboRenderer : public QQuickFramebufferObject::Renderer {
public:
    explicit MpvFboRenderer(MpvVideoItem *item)
        : m_item(item), m_bridge(item ? item->bridge() : nullptr) {}

    ~MpvFboRenderer() override {
        if (m_renderCtx) {
            mpv_render_context_set_update_callback(m_renderCtx, nullptr, nullptr);
            mpv_render_context_free(m_renderCtx);
            m_renderCtx = nullptr;
        }
        delete m_cbCtx;
        m_cbCtx = nullptr;
    }

    QOpenGLFramebufferObject *createFramebufferObject(const QSize &size) override {
        // High-precision 16-bit float FBO eliminates 8-bit shadow banding in HDR/10-bit content
        QOpenGLFramebufferObjectFormat fmt;
        fmt.setAttachment(QOpenGLFramebufferObject::NoAttachment);
        fmt.setInternalTextureFormat(GL_RGBA16F);
        auto *fbo = new QOpenGLFramebufferObject(size, fmt);
        if (!fbo->isValid()) {
            delete fbo;
            fmt.setInternalTextureFormat(GL_RGBA8);
            fbo = new QOpenGLFramebufferObject(size, fmt);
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
        int advanced = 1;
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, const_cast<char *>(MPV_RENDER_API_TYPE_OPENGL)},
            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glParams},
            {MPV_RENDER_PARAM_ADVANCED_CONTROL, &advanced},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };

        const int rc = mpv_render_context_create(&m_renderCtx, mpv, params);
        if (rc >= 0) {
            m_cbCtx = new CallbackContext{m_bridge, m_item};
            mpv_render_context_set_update_callback(m_renderCtx, onMpvRenderUpdate, m_cbCtx);
            if (m_item) {
                QMetaObject::invokeMethod(m_item, &MpvVideoItem::notifyRenderReady, Qt::QueuedConnection);
            }
            qInfo() << "[LumaCinema] mpv_render_context_create OK (GL_RGBA16F + ADVANCED_CONTROL)";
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

        const uint64_t flags = mpv_render_context_update(m_renderCtx);
        const bool isFreshVideoFrame = (flags & MPV_RENDER_UPDATE_FRAME) != 0;

        mpv_opengl_fbo mpvFbo{
            .fbo = static_cast<int>(fbo->handle()),
            .w = fbo->width(),
            .h = fbo->height(),
            .internal_format = 0,
        };
        int flipY = 0;
        int depth = 16;
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &mpvFbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flipY},
            {MPV_RENDER_PARAM_DEPTH, &depth},
            {MPV_RENDER_PARAM_INVALID, nullptr},
        };

        mpv_render_context_render(m_renderCtx, params);
        mpv_render_context_report_swap(m_renderCtx);

        // Only record genuine presented video frames while actively playing (never UI mouse hover redraws!)
        if (isFreshVideoFrame && !m_bridge->paused.load(std::memory_order_relaxed) && m_item) {
            QMetaObject::invokeMethod(m_item, &MpvVideoItem::recordFrameRendered, Qt::QueuedConnection);
        }
    }

    void synchronize(QQuickFramebufferObject *item) override {
        auto *typed = static_cast<MpvVideoItem *>(item);
        m_item = typed;
        if (typed) {
            m_bridge = typed->bridge();
        }
    }

private:
    QPointer<MpvVideoItem> m_item;
    std::shared_ptr<MpvRenderBridge> m_bridge;
    mpv_render_context *m_renderCtx = nullptr;
    CallbackContext *m_cbCtx = nullptr;
};

} // namespace

MpvVideoItem::MpvVideoItem(QQuickItem *parent)
    : QQuickFramebufferObject(parent), m_bridge(std::make_shared<MpvRenderBridge>()) {
    setMirrorVertically(false);
    setTextureFollowsItemSize(true);
}

MpvVideoItem::~MpvVideoItem() {
    m_bridge->alive.store(false, std::memory_order_release);
}

QQuickFramebufferObject::Renderer *MpvVideoItem::createRenderer() const {
    return new MpvFboRenderer(const_cast<MpvVideoItem *>(this));
}

QObject *MpvVideoItem::controller() const {
    return m_controller;
}

void MpvVideoItem::setController(QObject *ctrl) {
    auto *typed = qobject_cast<MpvPlayerController *>(ctrl);
    if (m_controller == typed) {
        return;
    }
    m_controller = typed;
    m_bridge->mpv.store(m_controller ? m_controller->rawHandle() : nullptr, std::memory_order_release);
    if (m_controller) {
        m_bridge->paused.store(m_controller->paused(), std::memory_order_relaxed);
        connect(m_controller, &MpvPlayerController::playbackStateChanged, this, [this]() {
            if (m_controller) {
                m_bridge->paused.store(m_controller->paused(), std::memory_order_relaxed);
            }
        });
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

void MpvVideoItem::recordFrameRendered() {
    if (m_controller) {
        m_controller->recordPresentedFrame();
    }
}

void MpvVideoItem::onMpvUpdateRequested() {
    if (isVisible()) {
        update();
    }
    emit mpvFrameReady();
}

} // namespace luma
