#include "video/native/NativeAudioOutput.hpp"
#include "video/native/NativePlaybackBuffers.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QJsonDocument>
#include <QSocketNotifier>
#include <QTimer>
#include <array>
#include <cmath>
#include <iostream>
#include <unistd.h>

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    if (argc != 2) return 2;
    const QString target = QString::fromLocal8Bit(argv[1]);
    std::unique_ptr<luma::NativeAudioOutput> output;
    QTimer producer;
    producer.setInterval(10);
    uint64_t writtenFrames = 0;
    QByteArray input;
    auto publish = [&](const QString &command = QString()) {
        QVariantMap status = output ? output->diagnostics() : QVariantMap{{QStringLiteral("closed"), true}};
        if (!command.isEmpty()) status.insert(QStringLiteral("command"), command);
        status.insert(QStringLiteral("fds"), QDir(QStringLiteral("/proc/self/fd")).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size());
        std::cout << QJsonDocument::fromVariant(status).toJson(QJsonDocument::Compact).constData() << '\n' << std::flush;
    };
    auto open = [&] {
        producer.stop();
        output.reset();
        writtenFrames = 0;
        output = std::make_unique<luma::NativeAudioOutput>();
        output->setStateChangedCallback([&] { QMetaObject::invokeMethod(&application, [&] { publish(); }, Qt::QueuedConnection); });
        output->open(target);
        publish();
    };
    QObject::connect(&producer, &QTimer::timeout, &application, [&] {
        if (!output || output->failed()) { producer.stop(); return; }
        std::array<int16_t, 1920> samples{};
        while (output->freeFrames() >= 960) {
            for (size_t frame = 0; frame < 960; ++frame) {
                const auto value = static_cast<int16_t>(std::lround(10000 * std::sin(2 * 3.14159265358979323846 * 1000
                    * static_cast<double>(writtenFrames + frame) / 48000)));
                samples[frame * 2] = samples[frame * 2 + 1] = value;
            }
            const auto written = output->writePcm(reinterpret_cast<const char *>(samples.data()), sizeof(samples),
                10.0 + static_cast<double>(writtenFrames) / 48000);
            if (written <= 0) { publish(); break; }
            writtenFrames += static_cast<uint64_t>(written / 4);
        }
    });
    QSocketNotifier commands(STDIN_FILENO, QSocketNotifier::Read, &application);
    QObject::connect(&commands, &QSocketNotifier::activated, &application, [&] {
        std::array<char, 4096> buffer{};
        const auto count = ::read(STDIN_FILENO, buffer.data(), buffer.size());
        if (count <= 0) { application.quit(); return; }
        input.append(buffer.data(), count);
        if (input.size() > 4096) { application.exit(2); return; }
        while (input.contains('\n')) {
            const auto end = input.indexOf('\n');
            const auto command = input.left(end).trimmed();
            input.remove(0, end + 1);
            if (command == "quit") application.quit();
            else if (command == "open") open();
            else if (command == "close") { producer.stop(); output.reset(); }
            else if (output) {
                if (command == "tone") producer.start();
                else if (command == "pause") output->setPaused(true);
                else if (command == "resume") output->setPaused(false);
                else if (command.startsWith("gain ")) output->setVolume(command.mid(5).toDouble());
                else if (command.startsWith("mute ")) output->setMuted(command.mid(5) == "1");
                else if (command == "end") { producer.stop(); output->markEndOfInput(); }
                else if (command == "discontinuity") {
                    const std::array<int16_t, 2> sample{};
                    output->writePcm(reinterpret_cast<const char *>(sample.data()), sizeof(sample), 1000.0);
                }
            }
            publish(QString::fromUtf8(command));
        }
    });
    open();
    QTimer::singleShot(90000, &application, [&] { application.exit(3); });
    const int result = application.exec();
    producer.stop();
    output.reset();
    return result;
}
