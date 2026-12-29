#pragma once

#include "audio/AudioTypes.hpp"

#include <QList>
#include <QString>
#include <cstdint>

namespace luma {

struct AudioCapabilitySnapshot {
    bool pipewireAvailable = false;
    QString pipewireRuntimeVersion;
    QList<uint32_t> pipewireAllowedRates;
    bool alsaAvailable = false;
    bool pulseFallbackAvailable = false;
    uint32_t mpvClientApiVersion = 0; // Packed (major << 16) | minor
    QList<AudioDeviceDescriptor> pipewireSinks;
    QList<AudioDeviceDescriptor> alsaDevices;

    bool supportsMpvDsdDoP() const {
        // mpv 0.42+ (libmpv client API >= 2.6) supports audio-spdif=dsd
        return mpvClientApiVersion >= ((2u << 16) | 6u);
    }

    QList<AudioDeviceDescriptor> allDevices() const {
        QList<AudioDeviceDescriptor> out;
        out.reserve(pipewireSinks.size() + alsaDevices.size());
        out.append(pipewireSinks);
        out.append(alsaDevices);
        return out;
    }
};

// Runtime audio capability & device topology probe:
// - Probes PipeWire Audio/Sink nodes + SPA/property metadata (`audio.allowed-rates`,
//   `iec958.codecs`, `audio.channels`, Pro Audio profile, ALSA card/device mapping, HBR 2ch risk)
//   with a bounded non-blocking sync timeout.
// - Probes ALSA hardware PCMs (`hw:` / `hdmi:`) via libasound when compiled with LUMA_HAS_ALSA
//   (or read-only `/proc/asound/pcm` fallback when libasound headers are absent), strictly
//   bypassed when `sandboxed == true` (e.g. Flatpak without `/dev/snd`).
// - Pure static parsers exposed for deterministic unit testing.
class AudioCapabilityProbe {
public:
    static AudioCapabilitySnapshot probeAll(bool sandboxed = false, int pwTimeoutMs = 350);

    static QList<AudioDeviceDescriptor> probePipeWireSinks(QString *runtimeVersionOut = nullptr,
                                                           bool *availableOut = nullptr,
                                                           QList<uint32_t> *globalRatesOut = nullptr,
                                                           int timeoutMs = 350);
    static QList<AudioDeviceDescriptor> probeAlsaDevices(bool sandboxed = false);
    static uint32_t probeMpvClientApiVersion();

    // Pure helpers (unit-testable without real PipeWire/ALSA hardware)
    static QList<uint32_t> parseRateList(const QString &raw);
    static QStringList parseIec958Codecs(const QString &raw);
    static bool evaluateHbr2chRisk(bool isHdmi,
                                   uint32_t maxChannels,
                                   bool isProAudio,
                                   const QStringList &supportedCodecs);
    static QList<AudioDeviceDescriptor> parseProcAsoundPcm(const QString &procPcmText);
};

} // namespace luma
