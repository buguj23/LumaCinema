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
    if (!manager.probeBinary()) {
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
        const auto command = input.readLine().trimmed();
        if (command == "bypass") manager.setBypassSuspended(true);
        else if (command == "disable") manager.setEnabled(false);
        else if (command == "stop") manager.stop(true);
        else if (command == "enable") manager.setEnabled(true);
        else if (command == "quit" || input.atEnd()) app.quit();
    });
    QTimer::singleShot(30000, &app, [] { QCoreApplication::exit(3); });
    if (!manager.applyAndStart(dsp, backend)) return 2;
    return app.exec();
}
