#include "core/AppFonts.hpp"
#include "core/DesktopBridge.hpp"
#include "core/RoundedImageProvider.hpp"

#include <QFileInfo>
#include <QJSEngine>
#include <QQmlEngine>
#include <QUrl>
#include <QVariantMap>
#include <QtQuickTest/quicktest.h>

// QtQuickTest harness for LumaCinema's pure-QML components. Registers the real
// Theme/GlassIsland/VectorIcon source components under the LumaCinema URI so the
// tests exercise production QML without needing the full player executable.
class LumaQmlTestSetup : public QObject {
    Q_OBJECT
public slots:
    void qmlEngineAvailable(QQmlEngine *engine) {
        QVariantMap fonts;
        fonts.insert(QStringLiteral("sans"), QStringLiteral("Noto Sans CJK SC"));
        fonts.insert(QStringLiteral("mono"), QStringLiteral("DejaVu Sans Mono"));
        auto *fontSingleton = new luma::AppFonts(fonts, engine);
        qmlRegisterSingletonInstance("LumaCinema", 1, 0, "AppFonts", fontSingleton);

        auto *desktopSingleton = new luma::DesktopBridge(engine);
        qmlRegisterSingletonInstance("LumaCinema", 1, 0, "Desktop", desktopSingleton);
        engine->addImageProvider(QStringLiteral("rounded"), new luma::RoundedImageProvider());

        const QString root = QStringLiteral(LUMA_QML_SRC_DIR);
        qmlRegisterSingletonType(QUrl::fromLocalFile(root + QStringLiteral("/theme/Theme.qml")),
                                 "LumaCinema", 1, 0, "Theme");
        qmlRegisterType(QUrl::fromLocalFile(root + QStringLiteral("/components/BentoMotion.qml")),
                        "LumaCinema", 1, 0, "BentoMotion");
        qmlRegisterType(QUrl::fromLocalFile(root + QStringLiteral("/components/BentoTile.qml")),
                        "LumaCinema", 1, 0, "BentoTile");
        qmlRegisterType(QUrl::fromLocalFile(root + QStringLiteral("/components/BentoDrawerFrame.qml")),
                        "LumaCinema", 1, 0, "BentoDrawerFrame");
        qmlRegisterType(QUrl::fromLocalFile(root + QStringLiteral("/components/GlassIsland.qml")),
                        "LumaCinema", 1, 0, "GlassIsland");
        qmlRegisterType(QUrl::fromLocalFile(root + QStringLiteral("/components/IconButton.qml")),
                        "LumaCinema", 1, 0, "IconButton");
        qmlRegisterType(QUrl::fromLocalFile(root + QStringLiteral("/components/ToggleSwitch.qml")),
                        "LumaCinema", 1, 0, "ToggleSwitch");
        qmlRegisterType(QUrl::fromLocalFile(root + QStringLiteral("/components/SegmentedControl.qml")),
                        "LumaCinema", 1, 0, "SegmentedControl");
        qmlRegisterType(QUrl::fromLocalFile(root + QStringLiteral("/components/RoundedImage.qml")),
                        "LumaCinema", 1, 0, "RoundedImage");
        qmlRegisterType(QUrl::fromLocalFile(root + QStringLiteral("/views/home/ArtImage.qml")),
                        "LumaCinema", 1, 0, "ArtImage");
        qmlRegisterType(QUrl::fromLocalFile(root + QStringLiteral("/views/home/HomeScrollController.qml")),
                        "LumaCinema", 1, 0, "HomeScrollController");
        QString vectorIconPath = root + QStringLiteral("/components/VectorIcon.qml");
#ifdef LUMA_GENERATED_QML_DIR
        const QString generatedIconPath = QStringLiteral(LUMA_GENERATED_QML_DIR) + QStringLiteral("/components/VectorIcon.qml");
        if (QFileInfo::exists(generatedIconPath)) {
            vectorIconPath = generatedIconPath;
        }
#endif
        qmlRegisterType(QUrl::fromLocalFile(vectorIconPath),
                        "LumaCinema", 1, 0, "VectorIcon");
    }
};

QUICK_TEST_MAIN_WITH_SETUP(tst_luma_qml, LumaQmlTestSetup)
#include "qml_test_main.moc"
