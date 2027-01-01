#include "audio/dsp/CamillaDspManager.hpp"

#include <QCoreApplication>
#include <QFile>
#include <QJsonDocument>
#include <QSocketNotifier>
#include <QTextStream>
#include <QTimer>
#include <cstdio>

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    luma::CamillaDspManager manager;
    if (!manager.applyBinaryProbeResult(luma::CamillaDspManager::probeBinarySnapshot())) {
        QTextStream(stderr) << manager.status().lastError << Qt::endl;
        return 2;
    }
    luma::DspConfigSnapshot dsp;
    dsp.preampDb = -12;
    dsp.truePeakLimiter = false;
    luma::CamillaBackendConfig backend;
    backend.playbackTarget = app.arguments().value(1, QStringLiteral("auto"));
    manager.setEnabled(true);
    QObject::connect(&manager, &luma::CamillaDspManager::statusChanged, &app,
        [&manager](const luma::CamillaDspStatus &status) {
            auto json = status.toJson();
            json.insert(QStringLiteral("active"), manager.isActive());
            json.insert(QStringLiteral("restoredDeviceUri"), manager.restoredDeviceUri());
            QTextStream(stdout) << QJsonDocument(json).toJson(QJsonDocument::Compact) << Qt::endl;
        });
    QFile input;
    input.open(stdin, QIODevice::ReadOnly);
    QSocketNotifier notifier(fileno(stdin), QSocketNotifier::Read);
    QObject::connect(&notifier, &QSocketNotifier::activated, &app, [&] {
        const auto command = QString::fromUtf8(input.readLine().trimmed());
        if (command == QLatin1String("bypass")) {
            manager.setBypassSuspended(true);
        } else if (command == QLatin1String("disable")) {
            manager.setEnabled(false);
        } else if (command == QLatin1String("stop")) {
            manager.stop(true);
        } else if (command == QLatin1String("enable")) {
            manager.setEnabled(true);
        } else if (command.startsWith(QLatin1String("preamp "))) {
            dsp.preampDb = command.mid(7).toDouble();
            manager.applyAndStart(dsp, backend);
        } else if (command.startsWith(QLatin1String("peq "))) {
            const QStringList parts = command.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (parts.size() >= 3) {
                dsp.peqEnabled = true;
                dsp.peqBands.clear();
                luma::PeqBand band;
                band.enabled = true;
                band.type = luma::PeqFilterType::Peak;
                band.freqHz = parts.at(1).toDouble();
                band.gainDb = parts.at(2).toDouble();
                band.q = 1.41;
                dsp.peqBands.append(band);
                manager.applyAndStart(dsp, backend);
            }
        } else if (command.startsWith(QLatin1String("volume "))) {
            manager.setLiveVolume(command.mid(7).toDouble());
        } else if (command.startsWith(QLatin1String("dither "))) {
            dsp.dither.enabled = (command.mid(7).trimmed() == QLatin1String("on"));
            dsp.dither.bits = 24;
            dsp.dither.type = luma::DitherType::Lipshitz;
            manager.applyAndStart(dsp, backend);
        } else if (command.startsWith(QLatin1String("channels "))) {
            backend.channels = command.mid(9).toUInt();
            manager.applyAndStart(dsp, backend);
        } else if (command.startsWith(QLatin1String("target "))) {
            backend.playbackTarget = command.mid(7).trimmed();
            manager.applyAndStart(dsp, backend);
        } else if (command == QLatin1String("quit") || input.atEnd()) {
            app.quit();
        }
    });
    QTimer::singleShot(30000, &app, [] { QCoreApplication::exit(3); });
    if (!manager.applyAndStart(dsp, backend)) return 2;
    return app.exec();
}
