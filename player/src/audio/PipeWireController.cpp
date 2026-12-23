#include "audio/PipeWireController.hpp"

#include <pipewire/pipewire.h>
#include <spa/utils/dict.h>

#include <QVariantMap>
#include <algorithm>
#include <cstring>

namespace luma {

namespace {

struct SinkScanCtx {
    QVariantList sinks;
    pw_main_loop *loop = nullptr;
    int syncSeq = 0;
};

void onRegistryGlobal(void *data, uint32_t id, uint32_t /*permissions*/,
                      const char *type, uint32_t /*version*/, const spa_dict *props) {
    auto *ctx = static_cast<SinkScanCtx *>(data);
    if (!type || std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0 || !props) {
        return;
    }
    const char *mediaClass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    if (!mediaClass || std::strcmp(mediaClass, "Audio/Sink") != 0) {
        return;
    }
    const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
    const char *desc = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
    const char *nick = spa_dict_lookup(props, PW_KEY_NODE_NICK);

    QVariantMap entry;
    entry[QStringLiteral("id")] = static_cast<int>(id);
    entry[QStringLiteral("name")] = name ? QString::fromUtf8(name) : QString::number(id);
    entry[QStringLiteral("description")] = desc ? QString::fromUtf8(desc)
                                                : (nick ? QString::fromUtf8(nick) : entry[QStringLiteral("name")]);
    ctx->sinks.append(entry);
}

void onCoreDone(void *data, uint32_t /*id*/, int seq) {
    auto *ctx = static_cast<SinkScanCtx *>(data);
    if (seq == ctx->syncSeq && ctx->loop) {
        pw_main_loop_quit(ctx->loop);
    }
}

void onCoreError(void *data, uint32_t /*id*/, int /*seq*/, int /*res*/, const char * /*message*/) {
    auto *ctx = static_cast<SinkScanCtx *>(data);
    if (ctx && ctx->loop) {
        pw_main_loop_quit(ctx->loop);
    }
}

void onTimeout(void *data, uint64_t /*expirations*/) {
    auto *ctx = static_cast<SinkScanCtx *>(data);
    if (ctx && ctx->loop) {
        pw_main_loop_quit(ctx->loop);
    }
}

} // namespace

PipeWireController::PipeWireController(QObject *parent)
    : QObject(parent),
      m_scanState(std::make_shared<ScanState>()),
      m_emitter(std::make_shared<SafeEmitter<PipeWireController>>(this)) {
    m_scanPool.setMaxThreadCount(1);
    pw_init(nullptr, nullptr);
    const char *ver = pw_get_library_version();
    if (ver) {
        m_runtimeVersion = QString::fromUtf8(ver);
        m_available = true;
    }
    refreshSinks();
}

PipeWireController::~PipeWireController() {
    // 1. Stop dispatching GUI callbacks & signal active scan loop to quit cleanly
    m_emitter->invalidate();
    m_scanState->shuttingDown.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_scanState->loopMutex);
        if (m_scanState->activeLoop) {
            pw_main_loop_quit(m_scanState->activeLoop);
        }
    }
    // 2. Drain dedicated scan pool BEFORE calling pw_deinit() — only deinit if worker truly finished!
    if (m_scanPool.waitForDone(2000)) {
        pw_deinit();
    }
}

void PipeWireController::refreshSinks() {
    if (m_scanState->shuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    auto state = m_scanState;
    auto emitter = m_emitter;

    m_scanPool.start([state, emitter]() {
        if (state->shuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        SinkScanCtx scan;
        bool ok = false;

        pw_main_loop *loop = pw_main_loop_new(nullptr);
        if (loop) {
            {
                std::lock_guard<std::mutex> lock(state->loopMutex);
                if (state->shuttingDown.load(std::memory_order_acquire)) {
                    pw_main_loop_destroy(loop);
                    return;
                }
                state->activeLoop = loop;
            }
            scan.loop = loop;
            pw_loop *pwLoop = pw_main_loop_get_loop(loop);
            pw_context *context = pw_context_new(pwLoop, nullptr, 0);
            pw_core *core = context ? pw_context_connect(context, nullptr, 0) : nullptr;

            if (core) {
                pw_registry *registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
                spa_hook registryListener{};
                static const pw_registry_events regEvents = {
                    .version = PW_VERSION_REGISTRY_EVENTS,
                    .global = onRegistryGlobal,
                    .global_remove = nullptr,
                };
                pw_registry_add_listener(registry, &registryListener, &regEvents, &scan);

                spa_hook coreListener{};
                static const pw_core_events coreEvents = {
                    .version = PW_VERSION_CORE_EVENTS,
                    .info = nullptr,
                    .done = onCoreDone,
                    .ping = nullptr,
                    .error = onCoreError,
                    .remove_id = nullptr,
                    .bound_id = nullptr,
                    .add_mem = nullptr,
                    .remove_mem = nullptr,
                    .bound_props = nullptr,
                };
                pw_core_add_listener(core, &coreListener, &coreEvents, &scan);

                spa_source *timerSrc = pw_loop_add_timer(pwLoop, onTimeout, &scan);
                if (timerSrc) {
                    timespec timeout{};
                    timeout.tv_sec = 1;
                    timeout.tv_nsec = 500000000L;
                    timespec zero{};
                    pw_loop_update_timer(pwLoop, timerSrc, &timeout, &zero, false);
                }

                scan.syncSeq = pw_core_sync(core, PW_ID_CORE, 0);
                if (!state->shuttingDown.load(std::memory_order_acquire)) {
                    pw_main_loop_run(loop);
                }

                if (timerSrc) {
                    pw_loop_destroy_source(pwLoop, timerSrc);
                }
                spa_hook_remove(&coreListener);
                spa_hook_remove(&registryListener);
                pw_proxy_destroy(reinterpret_cast<pw_proxy *>(registry));
                pw_core_disconnect(core);
                ok = true;
            }
            if (context) {
                pw_context_destroy(context);
            }
            {
                std::lock_guard<std::mutex> lock(state->loopMutex);
                state->activeLoop = nullptr;
            }
            pw_main_loop_destroy(loop);
        }

        emitter->post([ok, sinks = std::move(scan.sinks)](PipeWireController *self) {
            self->m_available = ok;
            self->m_audioSinks = sinks;
            emit self->stateChanged();
        });
    });
}

void PipeWireController::setPassthroughEnabled(bool enabled) {
    if (m_passthroughEnabled == enabled) return;
    m_passthroughEnabled = enabled;
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setNightModeEnabled(bool enabled) {
    if (m_nightModeEnabled == enabled) return;
    m_nightModeEnabled = enabled;
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setDialogueBoostDb(double db) {
    db = std::clamp(db, 0.0, 12.0);
    if (qFuzzyCompare(m_dialogueBoostDb + 1.0, db + 1.0)) return;
    m_dialogueBoostDb = db;
    emit stateChanged();
    emit audioConfigChanged();
}

void PipeWireController::setSpatialProfile(const QString &profile) {
    if (m_spatialProfile == profile) return;
    m_spatialProfile = profile;
    emit stateChanged();
    emit audioConfigChanged();
}

QString PipeWireController::buildMpvAudioFilter() const {
    if (m_passthroughEnabled) {
        return {};
    }

    QStringList chain;
    if (m_nightModeEnabled) {
        chain << QStringLiteral("lavfi=[acompressor=threshold=-20dB:ratio=4:attack=12:release=180:makeup=3]");
    }
    if (m_dialogueBoostDb > 0.1) {
        chain << QStringLiteral("lavfi=[equalizer=f=2200:width_type=o:width=1.6:g=%1]")
                     .arg(m_dialogueBoostDb, 0, 'f', 1);
    }
    if (m_spatialProfile == QStringLiteral("headphones-hrtf")) {
        chain << QStringLiteral("lavfi=[aformat=channel_layouts=stereo,bs2b=profile=cmoy]");
    }
    return chain.join(QLatin1Char(','));
}

QString PipeWireController::buildMpvSpdifOption() const {
    if (!m_passthroughEnabled) {
        return QString();
    }
    return QStringLiteral("ac3,eac3,dts,dts-hd,truehd,dsd");
}

} // namespace luma
