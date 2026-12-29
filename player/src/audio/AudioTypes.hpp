#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <cstdint>

namespace luma {

enum class AudioBackendKind {
    PipeWire,
    AlsaExclusive,
    PulseFallback,
    Null,
};

inline QString audioBackendKindToString(AudioBackendKind kind) {
    switch (kind) {
    case AudioBackendKind::PipeWire: return QStringLiteral("pipewire");
    case AudioBackendKind::AlsaExclusive: return QStringLiteral("alsa-exclusive");
    case AudioBackendKind::PulseFallback: return QStringLiteral("pulse");
    case AudioBackendKind::Null: return QStringLiteral("null");
    }
    return QStringLiteral("null");
}

enum class AudioSessionMode {
    StandardPcm,
    BitPerfectPcm,
    BitstreamPassthrough,
    DsdDoP,
    DsdNative,
};

inline QString audioSessionModeToString(AudioSessionMode mode) {
    switch (mode) {
    case AudioSessionMode::StandardPcm: return QStringLiteral("standard-pcm");
    case AudioSessionMode::BitPerfectPcm: return QStringLiteral("bit-perfect-pcm");
    case AudioSessionMode::BitstreamPassthrough: return QStringLiteral("bitstream-passthrough");
    case AudioSessionMode::DsdDoP: return QStringLiteral("dsd-dop");
    case AudioSessionMode::DsdNative: return QStringLiteral("dsd-native");
    }
    return QStringLiteral("standard-pcm");
}

inline bool audioSessionModeRequiresBypass(AudioSessionMode mode) {
    return mode != AudioSessionMode::StandardPcm;
}

enum class ReserveDeviceState {
    Inactive,
    Acquiring,
    Acquired,
    PausedGrace,
    ReleasedOnPause,
    BlockedSandbox,
    Unavailable,
    Error,
};

inline QString reserveDeviceStateToString(ReserveDeviceState st) {
    switch (st) {
    case ReserveDeviceState::Inactive: return QStringLiteral("inactive");
    case ReserveDeviceState::Acquiring: return QStringLiteral("acquiring");
    case ReserveDeviceState::Acquired: return QStringLiteral("acquired");
    case ReserveDeviceState::PausedGrace: return QStringLiteral("paused-grace");
    case ReserveDeviceState::ReleasedOnPause: return QStringLiteral("released-on-pause");
    case ReserveDeviceState::BlockedSandbox: return QStringLiteral("blocked-sandbox");
    case ReserveDeviceState::Unavailable: return QStringLiteral("unavailable");
    case ReserveDeviceState::Error: return QStringLiteral("error");
    }
    return QStringLiteral("inactive");
}

struct AudioDeviceDescriptor {
    QString uri;                    // Canonical: "pipewire/<node>", "alsa/hw:CARD=...,DEV=0", "alsa/hdmi:...", "pulse/<sink>"
    AudioBackendKind backend = AudioBackendKind::PipeWire;
    uint32_t nodeId = 0;            // PipeWire registry node id (0 for non-PW)
    QString nodeName;               // Raw backend node or ALSA PCM name
    QString displayName;
    QString alsaCardName;
    int alsaCardIndex = -1;         // Used for org.freedesktop.ReserveDevice1.Audio<N>
    int alsaDeviceIndex = -1;
    bool isProAudio = false;
    bool isHdmi = false;
    bool supportsExclusive = false;
    bool isDefault = false;
    uint32_t maxChannels = 2;
    QList<uint32_t> supportedRates;
    QStringList supportedCodecs;    // "pcm", "ac3", "eac3", "dts", "dts-hd", "truehd", "dsd_dop", "dsd_native"
    bool hbr2chRiskDetected = false;

    QJsonObject toJson() const {
        QJsonArray ratesArr;
        for (uint32_t r : supportedRates) {
            ratesArr.append(static_cast<qint64>(r));
        }
        QJsonArray codecsArr;
        for (const QString &c : supportedCodecs) {
            codecsArr.append(c);
        }
        return QJsonObject{
            {QStringLiteral("uri"), uri},
            {QStringLiteral("backend"), audioBackendKindToString(backend)},
            {QStringLiteral("nodeId"), static_cast<qint64>(nodeId)},
            {QStringLiteral("nodeName"), nodeName},
            {QStringLiteral("displayName"), displayName},
            {QStringLiteral("alsaCardIndex"), alsaCardIndex},
            {QStringLiteral("alsaDeviceIndex"), alsaDeviceIndex},
            {QStringLiteral("isProAudio"), isProAudio},
            {QStringLiteral("isHdmi"), isHdmi},
            {QStringLiteral("supportsExclusive"), supportsExclusive},
            {QStringLiteral("isDefault"), isDefault},
            {QStringLiteral("maxChannels"), static_cast<qint64>(maxChannels)},
            {QStringLiteral("supportedRates"), ratesArr},
            {QStringLiteral("supportedCodecs"), codecsArr},
            {QStringLiteral("hbr2chRiskDetected"), hbr2chRiskDetected},
        };
    }
};

struct StreamAudioSpec {
    QString codec;                  // e.g. "flac", "truehd", "dts-hd", "eac3", "ac3", "dts", "dsd_lsbf", "aac"
    uint32_t sampleRateHz = 48000;
    int bitDepth = 16;
    uint32_t channels = 2;
    bool isAudioOnly = false;
    bool isLiveStream = false;
    bool isLossless = false;
    bool isDsd = false;
    bool isHbrBitstream = false;    // TrueHD / DTS-HD MA (requires 8ch 192kHz HBR IEC 61937)
    qint64 fileSizeBytes = 0;

    static bool isCodecHbr(const QString &codecName) {
        const QString c = codecName.trimmed().toLower();
        return c == QStringLiteral("truehd")
            || c == QStringLiteral("mlp")
            || c == QStringLiteral("dts-hd")
            || c == QStringLiteral("dtshd")
            || c == QStringLiteral("dts_hd_ma");
    }

    static bool isCodecDsd(const QString &codecName) {
        const QString c = codecName.trimmed().toLower();
        return c == QStringLiteral("dsd") || c.startsWith(QStringLiteral("dsd_"));
    }

    static bool isCodecBitstreamCapable(const QString &codecName) {
        const QString c = codecName.trimmed().toLower();
        return c == QStringLiteral("ac3")
            || c == QStringLiteral("eac3")
            || c == QStringLiteral("dts")
            || isCodecHbr(c)
            || isCodecDsd(c);
    }
};

struct AudioRoutePlan {
    AudioBackendKind backend = AudioBackendKind::PipeWire;
    AudioSessionMode requestedMode = AudioSessionMode::StandardPcm;
    AudioSessionMode effectiveMode = AudioSessionMode::StandardPcm;
    QString deviceUri = QStringLiteral("auto");
    QString mpvAo = QStringLiteral("pipewire,pulse,alsa");
    QString mpvAudioDevice = QStringLiteral("auto");
    QString mpvSpdif;
    QString mpvMediaRole = QStringLiteral("Movie");
    bool mpvAudioExclusive = false;

    // Atomic Bypass Invariants (true whenever effectiveMode != StandardPcm)
    bool bypassDsp = false;
    bool lockUnityVolume = false;
    bool lockSpeedUnity = false;
    bool suppressMeterTap = false;
    bool forbidDisplayResample = false;

    // ALSA ReserveDevice1 handoff requirements
    bool requiresAlsaReservation = false;
    int alsaCardIndex = -1;
    QString alsaReserveDeviceName;

    bool hbr2chRiskDetected = false;
    bool fallbackUsed = false;
    bool camillaDspUsed = false;
    QString camillaCaptureNode;
    QString diagnosticReason;
    uint32_t effectiveOutSampleRateHz = 48000;
    QStringList passthroughCodecs;
};

// Matches ADR-001 canonical `audio` JSON section for --self-test --dump-pipeline-json & Stats OSD.
struct AudioPipelineTelemetry {
    QString backend = QStringLiteral("pipewire");
    QString activeSink = QStringLiteral("auto");
    QList<AudioDeviceDescriptor> detectedSinks;
    AudioSessionMode sessionMode = AudioSessionMode::StandardPcm;
    bool bitPerfectActive = false;
    uint32_t sampleRateSrcHz = 0;
    uint32_t sampleRateOutHz = 0;
    int bitDepth = 0;
    QStringList passthroughCodecs;
    bool hbr2chRiskDetected = false;
    ReserveDeviceState reserveDeviceState = ReserveDeviceState::Inactive;
    bool dspBypassed = false;
    QStringList dspStagesActive;
    double dspLatencyMs = 0.0;
    bool camillaDspAvailable = false;
    bool camillaDspActive = false;
    double camillaDspLatencyMs = 0.0;
    QString camillaDspConfigPath;
    QString camillaDspVersion;
    QString camillaDspError;
    double momentaryLufs = -72.0;
    double peakDbfs = -72.0;

    QJsonObject toJson() const {
        QJsonArray sinksArr;
        for (const auto &s : detectedSinks) {
            sinksArr.append(s.toJson());
        }
        QJsonArray spdifArr;
        for (const QString &c : passthroughCodecs) {
            spdifArr.append(c);
        }
        QJsonArray stagesArr;
        for (const QString &st : dspStagesActive) {
            stagesArr.append(st);
        }
        return QJsonObject{
            {QStringLiteral("backend"), backend},
            {QStringLiteral("activeSink"), activeSink},
            {QStringLiteral("detectedSinks"), sinksArr},
            {QStringLiteral("sessionMode"), audioSessionModeToString(sessionMode)},
            {QStringLiteral("bitPerfectActive"), bitPerfectActive},
            {QStringLiteral("sampleRateSrcHz"), static_cast<qint64>(sampleRateSrcHz)},
            {QStringLiteral("sampleRateOutHz"), static_cast<qint64>(sampleRateOutHz)},
            {QStringLiteral("bitDepth"), bitDepth},
            {QStringLiteral("passthroughCodecs"), spdifArr},
            {QStringLiteral("hbr2chRiskDetected"), hbr2chRiskDetected},
            {QStringLiteral("reserveDeviceState"), reserveDeviceStateToString(reserveDeviceState)},
            {QStringLiteral("dspBypassed"), dspBypassed},
            {QStringLiteral("dspStagesActive"), stagesArr},
            {QStringLiteral("dspLatencyMs"), dspLatencyMs},
            {QStringLiteral("camillaDspAvailable"), camillaDspAvailable},
            {QStringLiteral("camillaDspActive"), camillaDspActive},
            {QStringLiteral("camillaDspLatencyMs"), camillaDspLatencyMs},
            {QStringLiteral("camillaDspConfigPath"), camillaDspConfigPath},
            {QStringLiteral("camillaDspVersion"), camillaDspVersion},
            {QStringLiteral("camillaDspError"), camillaDspError},
            {QStringLiteral("momentaryLufs"), momentaryLufs},
            {QStringLiteral("peakDbfs"), peakDbfs},
        };
    }
};

} // namespace luma
