#include "audio/PipeWireController.hpp"

#include <pipewire/pipewire.h>
#include <spa/utils/dict.h>

#include <QMap>
#include <QTimer>
#include <QVariantMap>
#include <algorithm>
#include <cstring>

namespace luma {

struct PipeWireController::HotplugImpl {
    pw_thread_loop *loop = nullptr;
    pw_context *context = nullptr;
    pw_core *core = nullptr;
    pw_registry *registry = nullptr;
    spa_hook registryListener{};
    spa_hook coreListener{};
    QMap<uint32_t, QVariantMap> sinksById;
    std::shared_ptr<SafeEmitter<PipeWireController>> emitter;
    bool connected = false;

    void publish() const {
        if (!emitter) return;
        QVariantList list;
        list.reserve(sinksById.size());
        for (auto it = sinksById.cbegin(); it != sinksById.cend(); ++it) {
            list.append(it.value());
        }
        const bool ok = connected;
        emitter->post([ok, list = std::move(list)](PipeWireController *self) {
            self->m_available = ok;
            self->m_audioSinks = list;
            emit self->stateChanged();
        });
    }

    static void onRegistryGlobal(void *data, uint32_t id, uint32_t /*permissions*/,
                                 const char *type, uint32_t /*version*/, const spa_dict *props) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp || !type || std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0 || !props) {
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
        hp->sinksById.insert(id, entry);
        hp->publish();
    }

    static void onRegistryGlobalRemove(void *data, uint32_t id) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp) return;
        if (hp->sinksById.remove(id) > 0) {
            hp->publish();
        }
    }

    static void onCoreError(void *data, uint32_t /*id*/, int /*seq*/, int /*res*/, const char * /*message*/) {
        auto *hp = static_cast<HotplugImpl *>(data);
        if (!hp) return;
        hp->connected = false;
        hp->sinksById.clear();
        hp->publish();
        if (hp->emitter) {
            hp->emitter->post([](PipeWireController *self) {
                self->scheduleReconnect();
            });
        }
    }
};

PipeWireController::PipeWireController(QObject *parent)
    : QObject(parent),
      m_hotplug(std::make_unique<HotplugImpl>()),
      m_emitter(std::make_shared<SafeEmitter<PipeWireController>>(this)) {
    pw_init(nullptr, nullptr);
    const char *ver = pw_get_library_version();
    if (ver) {
        m_runtimeVersion = QString::fromUtf8(ver);
        m_available = true;
    }

    m_reconnectTimer = new QTimer(this);
    m_reconnectTimer->setSingleShot(true);
    m_reconnectTimer->setInterval(2000);
    connect(m_reconnectTimer, &QTimer::timeout, this, [this]() {
        stopHotplugLoop();
        startHotplugLoop();
        if (!m_hotplug || !m_hotplug->connected) {
            scheduleReconnect();
        }
    });

    startHotplugLoop();
}

PipeWireController::~PipeWireController() {
    m_emitter->invalidate();
    if (m_reconnectTimer) {
        m_reconnectTimer->stop();
    }
    stopHotplugLoop();
    m_hotplug.reset();
    // Do NOT call pw_deinit() here: libmpv or other in-process PipeWire clients may still hold global state!
}

void PipeWireController::startHotplugLoop() {
    if (!m_hotplug) {
        m_hotplug = std::make_unique<HotplugImpl>();
    }
    m_hotplug->emitter = m_emitter;
    m_hotplug->sinksById.clear();
    m_hotplug->connected = false;
    m_hotplug->loop = pw_thread_loop_new("luma-pw-hotplug", nullptr);
    if (m_hotplug->loop) {
        pw_thread_loop_lock(m_hotplug->loop);
        pw_loop *pwLoop = pw_thread_loop_get_loop(m_hotplug->loop);
        m_hotplug->context = pw_context_new(pwLoop, nullptr, 0);
        m_hotplug->core = m_hotplug->context ? pw_context_connect(m_hotplug->context, nullptr, 0) : nullptr;
        if (m_hotplug->core) {
            m_hotplug->connected = true;
            m_hotplug->registry = pw_core_get_registry(m_hotplug->core, PW_VERSION_REGISTRY, 0);
            static const pw_registry_events kRegEvents = {
                .version = PW_VERSION_REGISTRY_EVENTS,
                .global = &HotplugImpl::onRegistryGlobal,
                .global_remove = &HotplugImpl::onRegistryGlobalRemove,
            };
            pw_registry_add_listener(m_hotplug->registry, &m_hotplug->registryListener, &kRegEvents, m_hotplug.get());

            static const pw_core_events kCoreEvents = {
                .version = PW_VERSION_CORE_EVENTS,
                .info = nullptr,
                .done = nullptr,
                .ping = nullptr,
                .error = &HotplugImpl::onCoreError,
                .remove_id = nullptr,
                .bound_id = nullptr,
                .add_mem = nullptr,
                .remove_mem = nullptr,
                .bound_props = nullptr,
            };
            pw_core_add_listener(m_hotplug->core, &m_hotplug->coreListener, &kCoreEvents, m_hotplug.get());
            pw_core_sync(m_hotplug->core, PW_ID_CORE, 0);
        }
        pw_thread_loop_unlock(m_hotplug->loop);
        if (m_hotplug->core) {
            pw_thread_loop_start(m_hotplug->loop);
        }
    }
}

void PipeWireController::stopHotplugLoop() {
    if (!m_hotplug) return;
    if (m_hotplug->loop) {
        pw_thread_loop_stop(m_hotplug->loop);
    }
    if (m_hotplug->registry) {
        spa_hook_remove(&m_hotplug->registryListener);
        pw_proxy_destroy(reinterpret_cast<pw_proxy *>(m_hotplug->registry));
        m_hotplug->registry = nullptr;
    }
    if (m_hotplug->core) {
        spa_hook_remove(&m_hotplug->coreListener);
        pw_core_disconnect(m_hotplug->core);
        m_hotplug->core = nullptr;
    }
    if (m_hotplug->context) {
        pw_context_destroy(m_hotplug->context);
        m_hotplug->context = nullptr;
    }
    if (m_hotplug->loop) {
        pw_thread_loop_destroy(m_hotplug->loop);
        m_hotplug->loop = nullptr;
    }
    m_hotplug->connected = false;
}

void PipeWireController::scheduleReconnect() {
    if (m_reconnectTimer && !m_reconnectTimer->isActive()) {
        m_reconnectTimer->start();
    }
}

void PipeWireController::refreshSinks() {
    if (!m_hotplug || !m_hotplug->loop || !m_hotplug->core) {
        return;
    }
    pw_thread_loop_lock(m_hotplug->loop);
    pw_core_sync(m_hotplug->core, PW_ID_CORE, 0);
    m_hotplug->publish();
    pw_thread_loop_unlock(m_hotplug->loop);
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
        // Fast-response 50ms dynamic audio normalizer (minimal transient latency, zero pumping)
        chain << QStringLiteral("lavfi=[dynaudnorm=f=50:g=7:p=0.92:m=6:s=8]");
    }
    if (m_dialogueBoostDb > 0.1) {
        // Presence-band dialogue EQ followed by transparent true-peak limiter to prevent digital clipping
        chain << QStringLiteral("lavfi=[equalizer=f=2200:width_type=o:width=1.6:g=%1,alimiter=limit=0.95]")
                     .arg(m_dialogueBoostDb, 0, 'f', 1);
    }
    if (m_spatialProfile == QStringLiteral("headphones-hrtf") || m_spatialProfile == QStringLiteral("headphones-crossfeed")) {
        // Jan Meier natural headphone crossfeed (preserves stereo imaging without artificial reverb)
        chain << QStringLiteral("lavfi=[aformat=channel_layouts=stereo,bs2b=profile=jmeier]");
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
