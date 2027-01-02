#include "audio/dsp/CamillaPipeWireRoute.hpp"
#include "audio/PipeWireInit.hpp"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUuid>
#include <pipewire/pipewire.h>
#include <pipewire/impl-module.h>
#include <pipewire/extensions/metadata.h>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace luma {

struct CamillaPipeWireRoute::Impl {
    struct Node {
        uint32_t id;
        QString name;
        QString mediaClass;
        int priority;
    };
    struct Port {
        uint32_t id;
        uint32_t nodeId;
        uint32_t index;
        bool output;
    };
    struct Link {
        uint32_t output;
        uint32_t input;
        pw_link *proxy = nullptr;
        spa_hook listener{};
        pw_link_state state = PW_LINK_STATE_INIT;
        Impl *owner = nullptr;
    };
    pw_thread_loop *loop = nullptr;
    pw_context *context = nullptr;
    pw_core *core = nullptr;
    pw_registry *registry = nullptr;
    pw_impl_module *module = nullptr;
    pw_metadata *metadata = nullptr;
    spa_hook coreListener{};
    spa_hook registryListener{};
    spa_hook metadataListener{};
    spa_hook moduleListener{};
    std::map<uint32_t, Node> nodes;
    std::map<uint32_t, Port> ports;
    std::map<uint32_t, std::unique_ptr<Link>> links;
    std::vector<pw_proxy *> ownedLinks;
    std::vector<std::pair<uint32_t, uint32_t>> expectedLinks;
    QString captureName;
    QString playbackName;
    QString requestedTarget;
    QString defaultSink;
    CamillaRouteState state;
    uint32_t channels = 2;
    bool linked = false;
    bool everReady = false;
    bool stopping = false;
    bool changeNotified = false;
    std::function<void()> onChanged;

    void notifyChanged() {
        if (stopping || !onChanged || changeNotified) return;
        if (!everReady && state.error.isEmpty()) return;
        changeNotified = true;
        onChanged();
    }

    static uint32_t integer(const spa_dict *props, const char *key) {
        const char *value = spa_dict_lookup(props, key);
        return value ? static_cast<uint32_t>(strtoul(value, nullptr, 10)) : SPA_ID_INVALID;
    }
    static QString string(const spa_dict *props, const char *key) {
        return QString::fromUtf8(spa_dict_lookup(props, key));
    }
    static void global(void *data, uint32_t id, uint32_t, const char *type,
                       uint32_t version, const spa_dict *props) {
        auto *self = static_cast<Impl *>(data);
        if (!props || !self->state.error.isEmpty()) return;
        if (self->nodes.size() + self->ports.size() + self->links.size() >= 8192) {
            self->state.error = QStringLiteral("PipeWire topology exceeds route budget");
            self->notifyChanged();
            return;
        }
        if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
            const auto priority = integer(props, PW_KEY_PRIORITY_SESSION);
            self->nodes.emplace(id, Node{id, string(props, PW_KEY_NODE_NAME),
                                        string(props, PW_KEY_MEDIA_CLASS),
                                        priority == SPA_ID_INVALID ? 0 : static_cast<int>(priority)});
            self->notifyChanged();
        } else if (strcmp(type, PW_TYPE_INTERFACE_Port) == 0) {
            self->ports.emplace(id, Port{id, integer(props, PW_KEY_NODE_ID), integer(props, PW_KEY_PORT_ID),
                                         string(props, PW_KEY_PORT_DIRECTION) == QStringLiteral("out")});
        } else if (strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
            auto link = std::make_unique<Link>();
            link->output = integer(props, PW_KEY_LINK_OUTPUT_PORT);
            link->input = integer(props, PW_KEY_LINK_INPUT_PORT);
            link->owner = self;
            link->proxy = static_cast<pw_link *>(pw_registry_bind(self->registry, id, type,
                                               std::min(version, uint32_t(PW_VERSION_LINK)), 0));
            if (!link->proxy) return;
            static const pw_link_events events = [] {
                pw_link_events result{};
                result.version = PW_VERSION_LINK_EVENTS;
                result.info = [](void *opaque, const pw_link_info *info) {
                    auto *l = static_cast<Link *>(opaque);
                    if (l->state != info->state) {
                        l->state = info->state;
                        if (l->owner) l->owner->notifyChanged();
                    }
                };
                return result;
            }();
            pw_link_add_listener(link->proxy, &link->listener, &events, link.get());
            self->links.emplace(id, std::move(link));
            self->notifyChanged();
        } else if (strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0 && !self->metadata
                   && string(props, PW_KEY_METADATA_NAME) == QStringLiteral("default")) {
            self->metadata = static_cast<pw_metadata *>(pw_registry_bind(self->registry, id, type,
                                           std::min(version, uint32_t(PW_VERSION_METADATA)), 0));
            if (!self->metadata) return;
            static const pw_metadata_events events = [] {
                pw_metadata_events result{};
                result.version = PW_VERSION_METADATA_EVENTS;
                result.property = [](void *opaque, uint32_t subject, const char *key,
                                     const char *, const char *value) -> int {
                    if (subject == PW_ID_CORE && key && strcmp(key, "default.audio.sink") == 0) {
                        auto *impl = static_cast<Impl *>(opaque);
                        const QString nextSink = value
                            ? QJsonDocument::fromJson(value).object().value(QStringLiteral("name")).toString()
                            : QString();
                        if (impl->defaultSink != nextSink) {
                            impl->defaultSink = nextSink;
                            impl->notifyChanged();
                        }
                    }
                    return 0;
                };
                return result;
            }();
            pw_metadata_add_listener(self->metadata, &self->metadataListener, &events, self);
        }
    }
    static void removed(void *data, uint32_t id) {
        auto *self = static_cast<Impl *>(data);
        bool changed = self->nodes.erase(id) > 0;
        changed = (self->ports.erase(id) > 0) || changed;
        auto link = self->links.find(id);
        if (link != self->links.end()) {
            spa_hook_remove(&link->second->listener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy *>(link->second->proxy));
            self->links.erase(link);
            changed = true;
        }
        if (changed) {
            self->notifyChanged();
        }
    }
    const Node *findNode(const QString &name) const {
        for (const auto &[id, node] : nodes) {
            if (node.name == name) return &node;
        }
        return nullptr;
    }
    std::vector<Port> nodePorts(uint32_t nodeId, bool output) const {
        std::vector<Port> result;
        for (const auto &[id, port] : ports) {
            if (port.nodeId == nodeId && port.output == output) result.push_back(port);
        }
        std::sort(result.begin(), result.end(), [](const Port &left, const Port &right) {
            return left.index < right.index;
        });
        return result;
    }
    void update() {
        state.ready = false;
        if (!state.error.isEmpty()) return;
        const Node *sink = findNode(state.sinkName);
        const Node *source = findNode(state.sourceName);
        if (state.targetName.isEmpty()) {
            const Node *target = findNode(requestedTarget.isEmpty() ? defaultSink : requestedTarget);
            if (requestedTarget.isEmpty() && !target) {
                for (const auto &[id, node] : nodes) {
                    if (node.mediaClass == QStringLiteral("Audio/Sink")
                        && !node.name.startsWith(QStringLiteral("luma-dsp-"))
                        && (!target || node.priority > target->priority)) target = &node;
                }
            }
            if (target && target->mediaClass == QStringLiteral("Audio/Sink")
                && !target->name.startsWith(QStringLiteral("luma-dsp-"))) state.targetName = target->name;
        }
        const Node *target = findNode(state.targetName);
        state.targetAvailable = target != nullptr;
        const Node *capture = findNode(captureName);
        const Node *playback = findNode(playbackName);
        if (!sink || !source || !target || !capture || !playback) {
            if (everReady) state.error = QStringLiteral("CamillaDSP route device or stream disappeared");
            return;
        }
        if (!linked) {
            const auto sourcePorts = nodePorts(source->id, true);
            const auto capturePorts = nodePorts(capture->id, false);
            const auto playbackPorts = nodePorts(playback->id, true);
            const auto targetPorts = nodePorts(target->id, false);
            if (sourcePorts.size() < channels || capturePorts.size() < channels
                || playbackPorts.size() < channels || targetPorts.size() < channels) return;
            for (uint32_t channel = 0; channel < channels; ++channel) {
                expectedLinks.emplace_back(sourcePorts[channel].id, capturePorts[channel].id);
                expectedLinks.emplace_back(playbackPorts[channel].id, targetPorts[channel].id);
            }
            for (const auto &[output, input] : expectedLinks) {
                auto *props = pw_properties_new(nullptr, nullptr);
                pw_properties_setf(props, PW_KEY_LINK_OUTPUT_PORT, "%u", output);
                pw_properties_setf(props, PW_KEY_LINK_INPUT_PORT, "%u", input);
                pw_properties_set(props, PW_KEY_OBJECT_LINGER, "false");
                auto *proxy = static_cast<pw_proxy *>(pw_core_create_object(core, "link-factory",
                                 PW_TYPE_INTERFACE_Link, PW_VERSION_LINK, &props->dict, 0));
                pw_properties_free(props);
                if (!proxy) {
                    state.error = QStringLiteral("Unable to create owned PipeWire DSP links");
                    return;
                }
                ownedLinks.push_back(proxy);
            }
            linked = true;
        }
        for (const auto &[output, input] : expectedLinks) {
            bool confirmed = false;
            const auto inputPort = ports.find(input);
            const bool captureInput = inputPort != ports.end() && inputPort->second.nodeId == capture->id;
            for (const auto &[id, link] : links) {
                if (captureInput && link->input == input && link->output != output) {
                    state.error = QStringLiteral("Unexpected PipeWire link into managed DSP route");
                    return;
                }
                if (link->input == input && link->output == output) {
                    if (link->state == PW_LINK_STATE_ERROR) {
                        state.error = QStringLiteral("PipeWire rejected managed DSP link");
                        return;
                    }
                    confirmed = link->state == PW_LINK_STATE_PAUSED || link->state == PW_LINK_STATE_ACTIVE;
                }
            }
            if (!confirmed) {
                if (everReady) state.error = QStringLiteral("Managed DSP PipeWire connection was lost");
                return;
            }
        }
        state.ready = true;
        everReady = true;
    }
};

CamillaPipeWireRoute::CamillaPipeWireRoute() = default;
CamillaPipeWireRoute::~CamillaPipeWireRoute() { stop(); }

void CamillaPipeWireRoute::setChangeCallback(std::function<void()> callback) {
    m_changeCallback = std::move(callback);
    if (m_impl && m_impl->loop) {
        pw_thread_loop_lock(m_impl->loop);
        m_impl->onChanged = m_changeCallback;
        pw_thread_loop_unlock(m_impl->loop);
    }
}

bool CamillaPipeWireRoute::start(uint32_t channels, uint32_t sampleRate, const QString &target,
                                const QString &captureName, const QString &playbackName) {
    stop();
    m_impl = std::make_unique<Impl>();
    auto &self = *m_impl;
    self.onChanged = m_changeCallback;
    self.channels = std::clamp(channels, 1u, 8u);
    self.captureName = captureName;
    self.playbackName = playbackName;
    self.requestedTarget = target;
    if (self.requestedTarget.startsWith(QStringLiteral("pipewire/"))) self.requestedTarget.remove(0, 9);
    if (self.requestedTarget == QStringLiteral("auto")) self.requestedTarget.clear();
    const QString prefix = QStringLiteral("luma-dsp-%1-%2").arg(QCoreApplication::applicationPid())
        .arg(QUuid::createUuid().toString(QUuid::Id128));
    self.state.sinkName = prefix + QStringLiteral("-sink");
    self.state.sourceName = prefix + QStringLiteral("-source");
    ensurePipeWireInitialized();
    self.loop = pw_thread_loop_new("luma-dsp-route", nullptr);
    if (!self.loop) return false;
    self.context = pw_context_new(pw_thread_loop_get_loop(self.loop), nullptr, 0);
    if (!self.context) return false;
    self.core = pw_context_connect(self.context, nullptr, 0);
    if (!self.core) return false;
    static const pw_core_events coreEvents = [] {
        pw_core_events events{};
        events.version = PW_VERSION_CORE_EVENTS;
        events.error = [](void *data, uint32_t id, int, int result, const char *) {
            if (id == PW_ID_CORE && result < 0) {
                auto *impl = static_cast<Impl *>(data);
                impl->state.error = QStringLiteral("PipeWire DSP connection failed (%1)").arg(result);
                impl->notifyChanged();
            }
        };
        return events;
    }();
    pw_core_add_listener(self.core, &self.coreListener, &coreEvents, &self);
    self.registry = pw_core_get_registry(self.core, PW_VERSION_REGISTRY, 0);
    if (!self.registry) return false;
    static const pw_registry_events registryEvents{PW_VERSION_REGISTRY_EVENTS, Impl::global, Impl::removed};
    pw_registry_add_listener(self.registry, &self.registryListener, &registryEvents, &self);
    const QStringList positions{QStringLiteral("FL"), QStringLiteral("FR"), QStringLiteral("FC"),
        QStringLiteral("LFE"), QStringLiteral("RL"), QStringLiteral("RR"), QStringLiteral("SL"), QStringLiteral("SR")};
    QJsonObject common{{QStringLiteral("audio.channels"), int(self.channels)},
        {QStringLiteral("audio.position"), positions.mid(0, self.channels).join(QLatin1Char(' '))},
        {QStringLiteral("node.group"), prefix}, {QStringLiteral("node.virtual"), true},
        {QStringLiteral("node.autoconnect"), false}, {QStringLiteral("priority.session"), 0}};
    auto captureProps = common;
    captureProps.insert(QStringLiteral("media.class"), QStringLiteral("Audio/Sink"));
    captureProps.insert(QStringLiteral("node.name"), self.state.sinkName);
    captureProps.insert(QStringLiteral("node.description"), QStringLiteral("LumaCinema DSP Input"));
    auto playbackProps = common;
    playbackProps.insert(QStringLiteral("media.class"), QStringLiteral("Audio/Source"));
    playbackProps.insert(QStringLiteral("node.name"), self.state.sourceName);
    playbackProps.insert(QStringLiteral("node.description"), QStringLiteral("LumaCinema DSP Source"));
    const auto args = QJsonDocument(QJsonObject{{QStringLiteral("audio.rate"), int(sampleRate)},
        {QStringLiteral("audio.channels"), int(self.channels)},
        {QStringLiteral("audio.position"), positions.mid(0, self.channels).join(QLatin1Char(' '))},
        {QStringLiteral("capture.props"), captureProps}, {QStringLiteral("playback.props"), playbackProps}}).toJson(QJsonDocument::Compact);
    self.module = pw_context_load_module(self.context, "libpipewire-module-loopback", args.constData(), nullptr);
    if (!self.module) return false;
    static const pw_impl_module_events moduleEvents = [] {
        pw_impl_module_events events{};
        events.version = PW_VERSION_IMPL_MODULE_EVENTS;
        events.destroy = [](void *data) {
            auto *self = static_cast<Impl *>(data);
            self->module = nullptr;
            self->state.error = QStringLiteral("PipeWire DSP virtual devices were removed");
            self->notifyChanged();
        };
        return events;
    }();
    pw_impl_module_add_listener(self.module, &self.moduleListener, &moduleEvents, &self);
    return pw_thread_loop_start(self.loop) == 0;
}

CamillaRouteState CamillaPipeWireRoute::poll() {
    if (!m_impl || !m_impl->loop) return {};
    pw_thread_loop_lock(m_impl->loop);
    m_impl->changeNotified = false;
    m_impl->update();
    const auto result = m_impl->state;
    pw_thread_loop_unlock(m_impl->loop);
    return result;
}

void CamillaPipeWireRoute::stop() {
    if (!m_impl) return;
    auto &self = *m_impl;
    if (self.loop) {
        pw_thread_loop_lock(self.loop);
        self.stopping = true;
        pw_thread_loop_unlock(self.loop);
        pw_thread_loop_stop(self.loop);
    }
    for (auto *proxy : self.ownedLinks) pw_proxy_destroy(proxy);
    for (const auto &[id, link] : self.links) {
        spa_hook_remove(&link->listener);
        pw_proxy_destroy(reinterpret_cast<pw_proxy *>(link->proxy));
    }
    if (self.metadata) {
        spa_hook_remove(&self.metadataListener);
        pw_proxy_destroy(reinterpret_cast<pw_proxy *>(self.metadata));
    }
    if (self.module) {
        spa_hook_remove(&self.moduleListener);
        pw_impl_module_destroy(self.module);
    }
    if (self.registry) {
        spa_hook_remove(&self.registryListener);
        pw_proxy_destroy(reinterpret_cast<pw_proxy *>(self.registry));
    }
    if (self.core) {
        spa_hook_remove(&self.coreListener);
        pw_core_disconnect(self.core);
    }
    if (self.context) pw_context_destroy(self.context);
    if (self.loop) pw_thread_loop_destroy(self.loop);
    m_impl.reset();
}

}
