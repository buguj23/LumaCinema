#include "core/AppFonts.hpp"
#include "core/DesktopBridge.hpp"
#include "core/HomeLibraryFilterModel.hpp"
#include "core/MediaLibraryModel.hpp"
#include "core/RoundedImageProvider.hpp"

#include <QFileInfo>
#include <QJSEngine>
#include <QQmlEngine>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
#include <QtQuickTest/quicktest.h>

class LibraryTestModel : public luma::MediaLibraryModel {
    Q_OBJECT
    Q_PROPERTY(int displayItemsCallCount READ displayItemsCallCount NOTIFY displayItemsCallCountChanged)
public:
    explicit LibraryTestModel(QObject *parent = nullptr) : luma::MediaLibraryModel(parent) {}

    int displayItemsCallCount() const { return m_displayItemsCallCount; }

    Q_INVOKABLE void resetDisplayItemsCallCount() {
        if (m_displayItemsCallCount == 0) return;
        m_displayItemsCallCount = 0;
        emit displayItemsCallCountChanged();
    }

    Q_INVOKABLE QVariantList trackedDisplayItems(int offset = 0, int limit = -1) {
        ++m_displayItemsCallCount;
        emit displayItemsCallCountChanged();
        return displayItems(offset, limit);
    }

    Q_INVOKABLE void loadFixture(int count) {
        QVariantList raw;
        raw.reserve(count);
        for (int i = 0; i < count; ++i) {
            QVariantList badges;
            if (i % 4 == 0) {
                badges << QStringLiteral("4K") << QStringLiteral("HDR10");
            } else {
                badges << QStringLiteral("1080p");
            }
            raw << QVariantMap{
                {QStringLiteral("path"), QStringLiteral("/movies/film_%1.mkv").arg(i, 4, 10, QLatin1Char('0'))},
                {QStringLiteral("title"), QStringLiteral("Film %1").arg(i)},
                {QStringLiteral("container"), QStringLiteral("mkv")},
                {QStringLiteral("isExtra"), false},
                {QStringLiteral("isWatched"), (i % 7) == 0},
                {QStringLiteral("isFavorite"), (i % 5) == 0},
                {QStringLiteral("resumeSec"), (i % 11) == 0 ? 180.0 : 0.0},
                {QStringLiteral("durationSec"), 7200.0},
                {QStringLiteral("progress"), (i % 11) == 0 ? (180.0 / 7200.0) : 0.0},
                {QStringLiteral("badges"), badges},
                {QStringLiteral("year"), 2000 + (i % 26)},
                {QStringLiteral("addedAt"), QStringLiteral("2026-01-01 00:00:00")},
            };
        }
        setGroupSeries(false);
        setRawItems(raw);
    }

    Q_INVOKABLE void patchFavoritePath(const QString &path, bool favorite) {
        patchFavorite({path}, favorite, false);
    }

    Q_INVOKABLE void patchWatchedPath(const QString &path, bool watched) {
        patchWatched({path}, watched, false);
    }

    Q_INVOKABLE void patchProgressPath(const QString &path, double resumeSec, double durationSec, bool completed) {
        patchProgress(path, resumeSec, durationSec, false, completed);
    }

signals:
    void displayItemsCallCountChanged();

private:
    int m_displayItemsCallCount = 0;
};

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

        qmlRegisterType<luma::HomeLibraryFilterModel>("LumaCinema", 1, 0, "HomeLibraryFilterModel");
        qmlRegisterType<LibraryTestModel>("LumaCinema", 1, 0, "LibraryTestModel");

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
        qmlRegisterType(QUrl::fromLocalFile(root + QStringLiteral("/components/PosterCard.qml")),
                        "LumaCinema", 1, 0, "PosterCard");
        qmlRegisterType(QUrl::fromLocalFile(root + QStringLiteral("/views/home/ArtImage.qml")),
                        "LumaCinema", 1, 0, "ArtImage");
        qmlRegisterType(QUrl::fromLocalFile(root + QStringLiteral("/views/home/ArchiveUncover.qml")),
                        "LumaCinema", 1, 0, "ArchiveUncover");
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
