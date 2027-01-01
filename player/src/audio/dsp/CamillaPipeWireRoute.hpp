#pragma once

#include <QString>
#include <cstdint>
#include <functional>
#include <memory>

namespace luma {

struct CamillaRouteState {
    bool ready = false;
    bool targetAvailable = false;
    QString sinkName;
    QString sourceName;
    QString targetName;
    QString error;
};

class CamillaPipeWireRoute {
public:
    CamillaPipeWireRoute();
    ~CamillaPipeWireRoute();
    void setChangeCallback(std::function<void()> callback);
    bool start(uint32_t channels, uint32_t sampleRate, const QString &target,
               const QString &captureName, const QString &playbackName);
    CamillaRouteState poll();
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    std::function<void()> m_changeCallback;
};

}
