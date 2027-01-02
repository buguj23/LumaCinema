#include "audio/AudioCapabilityProbe.hpp"
#include "audio/PipeWireInit.hpp"

#include <pipewire/pipewire.h>
#include <spa/utils/dict.h>

#ifdef LUMA_HAS_ALSA
#include <alsa/asoundlib.h>
#endif

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QRegularExpression>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <condition_variable>

#ifdef Q_OS_UNIX
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace luma {

namespace {

void appendUniqueCodec(QStringList &list, const QString &codec) {
    if (!codec.isEmpty() && !list.contains(codec)) {
        list.append(codec);
    }
}

void appendUniqueRate(QList<uint32_t> &rates, uint32_t rate) {
    if (rate >= 8000u && rate <= 768000u && !rates.contains(rate)) {
        rates.append(rate);
    }
}

bool isHdmiHint(const QString &name, const QString &desc, const QString &profile) {
    const QString combined = (name + QLatin1Char(' ') + desc + QLatin1Char(' ') + profile).toLower();
    return combined.contains(QStringLiteral("hdmi"))
        || combined.contains(QStringLiteral("displayport"))
        || combined.contains(QStringLiteral("eld"))
        || combined.contains(QStringLiteral("iec958-hdmi"));
}

bool isProAudioHint(const QString &name, const QString &profile) {
    const QString combined = (name + QLatin1Char(' ') + profile).toLower();
    return combined.contains(QStringLiteral("pro-audio"))
        || combined.contains(QStringLiteral("pro-output"))
        || combined.contains(QStringLiteral("pro audio"));
}

struct PwProbeState {
    pw_main_loop *loop = nullptr;
    pw_context *context = nullptr;
    pw_core *core = nullptr;
    pw_registry *registry = nullptr;
    spa_hook coreListener{};
    spa_hook registryListener{};
    int syncSeq = 0;
    bool done = false;
    QMap<uint32_t, AudioDeviceDescriptor> sinks;
    QList<uint32_t> globalRates;

    static void onCoreDone(void *data, uint32_t id, int seq) {
        auto *st = static_cast<PwProbeState *>(data);
        if (!st) return;
        if (id == PW_ID_CORE && seq == st->syncSeq) {
            st->done = true;
            if (st->loop) pw_main_loop_quit(st->loop);
        }
    }

    static void onCoreError(void *data, uint32_t /*id*/, int /*seq*/, int /*res*/, const char * /*message*/) {
        auto *st = static_cast<PwProbeState *>(data);
        if (!st) return;
        st->done = true;
        if (st->loop) pw_main_loop_quit(st->loop);
    }

    static void onCoreInfo(void *data, const pw_core_info *info) {
        auto *st = static_cast<PwProbeState *>(data);
        if (!st || !info || !info->props) return;
        if (const char *rates = spa_dict_lookup(info->props, "default.clock.allowed-rates")) {
            for (uint32_t r : AudioCapabilityProbe::parseRateList(QString::fromUtf8(rates))) {
                appendUniqueRate(st->globalRates, r);
            }
        }
        if (const char *defRate = spa_dict_lookup(info->props, "default.clock.rate")) {
            appendUniqueRate(st->globalRates, static_cast<uint32_t>(std::strtoul(defRate, nullptr, 10)));
        }
    }

    static void onRegistryGlobal(void *data, uint32_t id, uint32_t /*permissions*/,
                                 const char *type, uint32_t /*version*/, const spa_dict *props) {
        auto *st = static_cast<PwProbeState *>(data);
        if (!st || !type || !props || std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0) {
            return;
        }
        const char *mediaClass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (!mediaClass || std::strcmp(mediaClass, "Audio/Sink") != 0) {
            return;
        }

        const char *nameRaw = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        const char *descRaw = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
        const char *nickRaw = spa_dict_lookup(props, PW_KEY_NODE_NICK);
        const char *profileName = spa_dict_lookup(props, "device.profile.name");
        const char *profileDesc = spa_dict_lookup(props, "device.profile.description");
        const char *alsaCard = spa_dict_lookup(props, "api.alsa.card");
        const char *alsaDev = spa_dict_lookup(props, "api.alsa.pcm.device");
        const char *alsaCardName = spa_dict_lookup(props, "api.alsa.card.name");
        const char *chStr = spa_dict_lookup(props, "audio.channels");
        const char *ratesStr = spa_dict_lookup(props, "audio.allowed-rates");
        const char *rateStr = spa_dict_lookup(props, "audio.rate");
        const char *iecStr = spa_dict_lookup(props, "iec958.codecs");

        AudioDeviceDescriptor dev;
        dev.backend = AudioBackendKind::PipeWire;
        dev.nodeId = id;
        dev.nodeName = nameRaw ? QString::fromUtf8(nameRaw) : QString::number(id);
        dev.uri = QStringLiteral("pipewire/") + dev.nodeName;
        dev.displayName = descRaw ? QString::fromUtf8(descRaw)
                                  : (nickRaw ? QString::fromUtf8(nickRaw) : dev.nodeName);
        if (alsaCardName) {
            dev.alsaCardName = QString::fromUtf8(alsaCardName);
        }
        if (alsaCard && *alsaCard) {
            bool ok = false;
            const int cardIdx = QString::fromUtf8(alsaCard).toInt(&ok);
            if (ok && cardIdx >= 0) dev.alsaCardIndex = cardIdx;
        }
        if (alsaDev && *alsaDev) {
            bool ok = false;
            const int devIdx = QString::fromUtf8(alsaDev).toInt(&ok);
            if (ok && devIdx >= 0) dev.alsaDeviceIndex = devIdx;
        }
        const QString profStr = profileName ? QString::fromUtf8(profileName)
                                            : (profileDesc ? QString::fromUtf8(profileDesc) : QString());
        dev.isProAudio = isProAudioHint(dev.nodeName, profStr);
        dev.isHdmi = isHdmiHint(dev.nodeName, dev.displayName, profStr);
        dev.supportsExclusive = (dev.alsaCardIndex >= 0);

        if (chStr && *chStr) {
            const unsigned long ch = std::strtoul(chStr, nullptr, 10);
            if (ch >= 1 && ch <= 32) {
                dev.maxChannels = static_cast<uint32_t>(ch);
            }
        } else if (profStr.contains(QStringLiteral("71")) || profStr.contains(QStringLiteral("7.1"))) {
            dev.maxChannels = 8;
        } else if (profStr.contains(QStringLiteral("51")) || profStr.contains(QStringLiteral("5.1"))) {
            dev.maxChannels = 6;
        }

        if (ratesStr && *ratesStr) {
            dev.supportedRates = AudioCapabilityProbe::parseRateList(QString::fromUtf8(ratesStr));
        }
        if (rateStr && *rateStr) {
            appendUniqueRate(dev.supportedRates, static_cast<uint32_t>(std::strtoul(rateStr, nullptr, 10)));
        }
        std::sort(dev.supportedRates.begin(), dev.supportedRates.end());

        dev.supportedCodecs.append(QStringLiteral("pcm"));
        if (iecStr && *iecStr) {
            for (const QString &c : AudioCapabilityProbe::parseIec958Codecs(QString::fromUtf8(iecStr))) {
                appendUniqueCodec(dev.supportedCodecs, c);
            }
        }
        dev.hbr2chRiskDetected = AudioCapabilityProbe::evaluateHbr2chRisk(
            dev.isHdmi, dev.maxChannels, dev.isProAudio, dev.supportedCodecs);

        st->sinks.insert(id, dev);
    }
};

} // namespace

QList<uint32_t> AudioCapabilityProbe::parseRateList(const QString &raw) {
    QList<uint32_t> rates;
    static const QRegularExpression kDigits(QStringLiteral(R"(\b(\d{4,6})\b)"));
    auto it = kDigits.globalMatch(raw);
    while (it.hasNext()) {
        const auto m = it.next();
        bool ok = false;
        const uint32_t v = m.captured(1).toUInt(&ok);
        if (ok) {
            appendUniqueRate(rates, v);
        }
    }
    std::sort(rates.begin(), rates.end());
    return rates;
}

QStringList AudioCapabilityProbe::parseIec958Codecs(const QString &raw) {
    QStringList out;
    const QString low = raw.toLower();
    if (low.contains(QStringLiteral("pcm"))) appendUniqueCodec(out, QStringLiteral("pcm"));
    if (low.contains(QStringLiteral("eac3")) || low.contains(QStringLiteral("e-ac3"))) {
        appendUniqueCodec(out, QStringLiteral("eac3"));
    }
    // Check standalone ac3 (not solely as substring of eac3)
    static const QRegularExpression kAc3(QStringLiteral(R"((?:^|[^e])ac-?3\b)"));
    if (kAc3.match(low).hasMatch()) appendUniqueCodec(out, QStringLiteral("ac3"));
    if (low.contains(QStringLiteral("dtshd")) || low.contains(QStringLiteral("dts-hd"))) {
        appendUniqueCodec(out, QStringLiteral("dts-hd"));
    }
    static const QRegularExpression kDts(QStringLiteral(R"(\bdts\b)"));
    if (kDts.match(low).hasMatch()) appendUniqueCodec(out, QStringLiteral("dts"));
    if (low.contains(QStringLiteral("truehd"))) appendUniqueCodec(out, QStringLiteral("truehd"));
    return out;
}

bool AudioCapabilityProbe::evaluateHbr2chRisk(bool isHdmi,
                                              uint32_t maxChannels,
                                              bool isProAudio,
                                              const QStringList &supportedCodecs) {
    if (!isHdmi) {
        return false;
    }
    const bool advertisesHbr = supportedCodecs.contains(QStringLiteral("truehd"))
                            || supportedCodecs.contains(QStringLiteral("dts-hd"));
    // PipeWire HBR (TrueHD/DTS-HD MA) requires an 8ch 192kHz IEC958 transport; if an HDMI
    // sink is locked to a 2ch stereo profile (and not Pro Audio) or lacks HBR IEC958 codecs,
    // PipeWire negotiation can collapse to 2ch IEC958 (~4x speed bug / silence).
    if (!isProAudio && maxChannels <= 2u) {
        return true;
    }
    return !advertisesHbr && !isProAudio;
}

QList<AudioDeviceDescriptor> AudioCapabilityProbe::parseProcAsoundPcm(const QString &procPcmText) {
    QList<AudioDeviceDescriptor> out;
    // Example line: "00-03: HDMI 0 : HDMI 0 : playback 1"
    static const QRegularExpression kLineRe(
        QStringLiteral(R"(^\s*(\d+)-(\d+)\s*:\s*([^:]+?)\s*:\s*([^:]*?)\s*:\s*(.*)$)"));
    for (const QString &rawLine : procPcmText.split(QLatin1Char('\n'))) {
        const auto m = kLineRe.match(rawLine);
        if (!m.hasMatch()) continue;
        const QString tail = m.captured(5).toLower();
        if (!tail.contains(QStringLiteral("playback"))) continue;

        const int card = m.captured(1).toInt();
        const int devNum = m.captured(2).toInt();
        const QString idName = m.captured(3).trimmed();
        const QString pcmName = m.captured(4).trimmed();

        AudioDeviceDescriptor dev;
        dev.backend = AudioBackendKind::AlsaExclusive;
        dev.alsaCardIndex = card;
        dev.alsaDeviceIndex = devNum;
        dev.isHdmi = isHdmiHint(idName, pcmName, QString());
        dev.supportsExclusive = true;
        dev.maxChannels = dev.isHdmi ? 8u : 2u;
        dev.nodeName = dev.isHdmi
                           ? QStringLiteral("hdmi:CARD=%1,DEV=%2").arg(card).arg(devNum)
                           : QStringLiteral("hw:CARD=%1,DEV=%2").arg(card).arg(devNum);
        dev.uri = QStringLiteral("alsa/") + dev.nodeName;
        dev.displayName = QStringLiteral("ALSA %1 (card %2, dev %3)")
                              .arg(pcmName.isEmpty() ? idName : pcmName)
                              .arg(card)
                              .arg(devNum);
        dev.supportedCodecs << QStringLiteral("pcm");
        if (dev.isHdmi) {
            dev.supportedCodecs << QStringLiteral("ac3") << QStringLiteral("eac3")
                                << QStringLiteral("dts") << QStringLiteral("dts-hd")
                                << QStringLiteral("truehd");
        }
        out.append(dev);
    }
    return out;
}

QList<AudioDeviceDescriptor> AudioCapabilityProbe::probePipeWireSinks(QString *runtimeVersionOut,
                                                                      bool *availableOut,
                                                                      QList<uint32_t> *globalRatesOut,
                                                                      int timeoutMs) {
    if (availableOut) *availableOut = false;
    ensurePipeWireInitialized();
    if (const char *ver = pw_get_library_version(); ver && runtimeVersionOut) {
        *runtimeVersionOut = QString::fromUtf8(ver);
    }

    PwProbeState st;
    st.loop = pw_main_loop_new(nullptr);
    if (!st.loop) return {};

    auto cleanup = [&]() {
        if (st.registry) {
            spa_hook_remove(&st.registryListener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy *>(st.registry));
            st.registry = nullptr;
        }
        if (st.core) {
            spa_hook_remove(&st.coreListener);
            pw_core_disconnect(st.core);
            st.core = nullptr;
        }
        if (st.context) {
            pw_context_destroy(st.context);
            st.context = nullptr;
        }
        if (st.loop) {
            pw_main_loop_destroy(st.loop);
            st.loop = nullptr;
        }
    };

    st.context = pw_context_new(pw_main_loop_get_loop(st.loop), nullptr, 0);
    if (!st.context) {
        cleanup();
        return {};
    }
    st.core = pw_context_connect(st.context, nullptr, 0);
    if (!st.core) {
        cleanup();
        return {};
    }

    if (availableOut) *availableOut = true;

    static const pw_core_events kCoreEvents = []() {
        pw_core_events ev{};
        ev.version = PW_VERSION_CORE_EVENTS;
        ev.info = &PwProbeState::onCoreInfo;
        ev.done = &PwProbeState::onCoreDone;
        ev.error = &PwProbeState::onCoreError;
        return ev;
    }();
    pw_core_add_listener(st.core, &st.coreListener, &kCoreEvents, &st);

    st.registry = pw_core_get_registry(st.core, PW_VERSION_REGISTRY, 0);
    static const pw_registry_events kRegEvents = []() {
        pw_registry_events ev{};
        ev.version = PW_VERSION_REGISTRY_EVENTS;
        ev.global = &PwProbeState::onRegistryGlobal;
        return ev;
    }();
    pw_registry_add_listener(st.registry, &st.registryListener, &kRegEvents, &st);

    st.syncSeq = pw_core_sync(st.core, PW_ID_CORE, 0);

    pw_loop *rawLoop = pw_main_loop_get_loop(st.loop);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::clamp(timeoutMs, 50, 2000));
    while (!st.done) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        const int remMs = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        pw_loop_iterate(rawLoop, std::clamp(remMs, 5, 50));
    }

    if (globalRatesOut) {
        *globalRatesOut = st.globalRates;
    }

    QList<AudioDeviceDescriptor> out;
    out.reserve(st.sinks.size());
    for (auto it = st.sinks.cbegin(); it != st.sinks.cend(); ++it) {
        AudioDeviceDescriptor dev = it.value();
        if (dev.supportedRates.isEmpty() && !st.globalRates.isEmpty()) {
            dev.supportedRates = st.globalRates;
        }
        out.append(dev);
    }
    cleanup();
    return out;
}

QList<AudioDeviceDescriptor> AudioCapabilityProbe::probeAlsaDevices(bool sandboxed) {
    if (sandboxed) {
        return {};
    }
    // Check `/dev/snd` accessibility before touching ALSA so containers/headless CI return fast
    const QDir sndDir(QStringLiteral("/dev/snd"));
    if (!sndDir.exists() || sndDir.entryList({QStringLiteral("pcmC*D*p")}, QDir::System).isEmpty()) {
        return {};
    }

#ifdef LUMA_HAS_ALSA
    QList<AudioDeviceDescriptor> out;
    int card = -1;
    while (snd_card_next(&card) >= 0 && card >= 0) {
        char ctlName[32];
        std::snprintf(ctlName, sizeof(ctlName), "hw:%d", card);
        snd_ctl_t *ctl = nullptr;
        if (snd_ctl_open(&ctl, ctlName, SND_CTL_NONBLOCK) < 0 || !ctl) {
            continue;
        }
        snd_ctl_card_info_t *cardInfo = nullptr;
        snd_ctl_card_info_alloca(&cardInfo);
        QString cardId = QString::number(card);
        QString cardLongName = QStringLiteral("Card %1").arg(card);
        if (snd_ctl_card_info(ctl, cardInfo) >= 0) {
            if (const char *id = snd_ctl_card_info_get_id(cardInfo); id && *id) {
                cardId = QString::fromUtf8(id);
            }
            if (const char *nm = snd_ctl_card_info_get_name(cardInfo); nm && *nm) {
                cardLongName = QString::fromUtf8(nm);
            }
        }

        int devIdx = -1;
        while (snd_ctl_pcm_next_device(ctl, &devIdx) >= 0 && devIdx >= 0) {
            snd_pcm_info_t *pcmInfo = nullptr;
            snd_pcm_info_alloca(&pcmInfo);
            snd_pcm_info_set_device(pcmInfo, static_cast<unsigned int>(devIdx));
            snd_pcm_info_set_subdevice(pcmInfo, 0);
            snd_pcm_info_set_stream(pcmInfo, SND_PCM_STREAM_PLAYBACK);
            if (snd_ctl_pcm_info(ctl, pcmInfo) < 0) {
                continue;
            }
            const char *pcmNameRaw = snd_pcm_info_get_name(pcmInfo);
            const char *pcmIdRaw = snd_pcm_info_get_id(pcmInfo);
            const QString pcmName = pcmNameRaw ? QString::fromUtf8(pcmNameRaw) : QString();
            const QString pcmId = pcmIdRaw ? QString::fromUtf8(pcmIdRaw) : QString();

            AudioDeviceDescriptor dev;
            dev.backend = AudioBackendKind::AlsaExclusive;
            dev.alsaCardIndex = card;
            dev.alsaDeviceIndex = devIdx;
            dev.alsaCardName = cardId;
            dev.isHdmi = isHdmiHint(pcmId, pcmName, cardLongName);
            dev.supportsExclusive = true;
            dev.maxChannels = dev.isHdmi ? 8u : 2u;
            dev.nodeName = dev.isHdmi
                               ? QStringLiteral("hdmi:CARD=%1,DEV=%2").arg(cardId).arg(devIdx)
                               : QStringLiteral("hw:CARD=%1,DEV=%2").arg(cardId).arg(devIdx);
            dev.uri = QStringLiteral("alsa/") + dev.nodeName;
            dev.displayName = QStringLiteral("%1 · %2 (ALSA Exclusive)")
                                  .arg(cardLongName, pcmName.isEmpty() ? pcmId : pcmName);
            dev.supportedCodecs << QStringLiteral("pcm");
            if (dev.isHdmi) {
                dev.supportedCodecs << QStringLiteral("ac3") << QStringLiteral("eac3")
                                    << QStringLiteral("dts") << QStringLiteral("dts-hd")
                                    << QStringLiteral("truehd");
            } else {
                // Non-HDMI USB/PCI DACs can carry DoP whenever 176.4/352.8 kHz PCM is supported
                dev.supportedCodecs << QStringLiteral("dsd_dop");
            }

            // Optional non-blocking hardware parameter probe when card is not held busy by WirePlumber
            snd_pcm_t *pcm = nullptr;
            const QByteArray hwStr = QStringLiteral("hw:%1,%2").arg(card).arg(devIdx).toUtf8();
            if (snd_pcm_open(&pcm, hwStr.constData(), SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) >= 0 && pcm) {
                snd_pcm_hw_params_t *hw = nullptr;
                snd_pcm_hw_params_alloca(&hw);
                if (snd_pcm_hw_params_any(pcm, hw) >= 0) {
                    static constexpr uint32_t kCommonRates[] = {
                        44100u, 48000u, 88200u, 96000u, 176400u, 192000u, 352800u, 384000u, 768000u
                    };
                    for (uint32_t r : kCommonRates) {
                        if (snd_pcm_hw_params_test_rate(pcm, hw, r, 0) == 0) {
                            appendUniqueRate(dev.supportedRates, r);
                        }
                    }
                    unsigned int maxCh = 0;
                    if (snd_pcm_hw_params_get_channels_max(hw, &maxCh) >= 0 && maxCh > 0 && maxCh <= 32) {
                        dev.maxChannels = maxCh;
                    }
#ifdef SND_PCM_FORMAT_DSD_U32_LE
                    if (snd_pcm_hw_params_test_format(pcm, hw, SND_PCM_FORMAT_DSD_U32_LE) == 0
                        || snd_pcm_hw_params_test_format(pcm, hw, SND_PCM_FORMAT_DSD_U32_BE) == 0) {
                        appendUniqueCodec(dev.supportedCodecs, QStringLiteral("dsd_native"));
                    }
#endif
                }
                snd_pcm_close(pcm);
            }
            out.append(dev);
        }
        snd_ctl_close(ctl);
    }
    return out;
#else
    QFile procPcm(QStringLiteral("/proc/asound/pcm"));
    if (!procPcm.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return {};
    }
    return parseProcAsoundPcm(QString::fromUtf8(procPcm.readAll()));
#endif
}

uint32_t AudioCapabilityProbe::probeMpvClientApiVersion() {
#ifdef Q_OS_UNIX
    using MpvApiVerFn = unsigned long (*)();
    if (void *sym = dlsym(RTLD_DEFAULT, "mpv_client_api_version")) {
        auto fn = reinterpret_cast<MpvApiVerFn>(sym);
        return static_cast<uint32_t>(fn());
    }
    for (const char *lib : {"libmpv.so.2", "libmpv.so"}) {
        if (void *h = dlopen(lib, RTLD_LAZY | RTLD_LOCAL)) {
            if (void *sym = dlsym(h, "mpv_client_api_version")) {
                auto fn = reinterpret_cast<MpvApiVerFn>(sym);
                const uint32_t v = static_cast<uint32_t>(fn());
                dlclose(h);
                return v;
            }
            dlclose(h);
        }
    }
#endif
    return 0;
}

AudioCapabilitySnapshot AudioCapabilityProbe::probeAll(bool sandboxed, int pwTimeoutMs) {
    AudioCapabilitySnapshot snap;
    snap.pipewireSinks = probePipeWireSinks(
        &snap.pipewireRuntimeVersion,
        &snap.pipewireAvailable,
        &snap.pipewireAllowedRates,
        pwTimeoutMs);
    snap.alsaDevices = probeAlsaDevices(sandboxed);
    snap.alsaAvailable = !snap.alsaDevices.isEmpty();
    snap.mpvClientApiVersion = probeMpvClientApiVersion();

    const QString xdgRuntime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (!xdgRuntime.isEmpty()) {
        snap.pulseFallbackAvailable = QFileInfo::exists(xdgRuntime + QStringLiteral("/pulse/native"));
    }
    return snap;
}

} // namespace luma
