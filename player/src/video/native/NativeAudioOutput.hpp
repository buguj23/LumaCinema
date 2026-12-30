#pragma once

#include <QByteArray>
#include <QString>
#include <QVariantMap>
#include <functional>
#include <memory>

namespace luma {

class NativeAudioOutput {
public:
    NativeAudioOutput();
    ~NativeAudioOutput();
    NativeAudioOutput(const NativeAudioOutput &) = delete;
    NativeAudioOutput &operator=(const NativeAudioOutput &) = delete;

    bool open(const QString &target = QStringLiteral("auto"));
    bool ready() const;
    bool failed() const;
    bool setPaused(bool paused);
    void setVolume(double volume);
    void setMuted(bool muted);
    void setStateChangedCallback(std::function<void()> callback);
    qsizetype writePcm(const char *samples, qsizetype bytes, double pts);
    size_t freeFrames() const;
    void markEndOfInput();
    bool clockPosition(double &seconds) const;
    double submittedEndPosition() const;
    QVariantMap diagnostics() const;
    QString error() const;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace luma
