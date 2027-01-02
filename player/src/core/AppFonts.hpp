#pragma once

#include "core/QmlSingletonSupport.hpp"

#include <QFont>
#include <QGuiApplication>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>

namespace luma {

// QML singleton wrapper exposing the resolved UI font families to QML.
// Replaces the legacy root-context "appFonts" property so qmllint can statically
// resolve every font reference and the QML module has zero context properties.
class AppFonts : public QObject {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(AppFonts)
    Q_PROPERTY(QString sans READ sans CONSTANT)
    Q_PROPERTY(QString mono READ mono CONSTANT)

public:
    LUMA_QML_SINGLETON_INSTANCE(AppFonts)
    explicit AppFonts(const QVariantMap &fonts, QObject *parent = nullptr)
        : QObject(parent)
        , m_sans(fonts.value(QStringLiteral("sans")).toString())
        , m_mono(fonts.value(QStringLiteral("mono")).toString()) {}

    static QStringList defaultSansFamilies() {
        return {
            QStringLiteral("Noto Sans CJK SC"),
            QStringLiteral("Source Han Sans SC"),
            QStringLiteral("MiSans"),
            QStringLiteral("HarmonyOS Sans SC"),
            QStringLiteral("WenQuanYi Micro Hei"),
            QStringLiteral("Inter"),
            QStringLiteral("DejaVu Sans"),
            QStringLiteral("sans-serif"),
        };
    }

    static QStringList defaultMonoFamilies() {
        return {
            QStringLiteral("JetBrains Mono"),
            QStringLiteral("JetBrainsMono Nerd Font Mono"),
            QStringLiteral("JetBrainsMono Nerd Font"),
            QStringLiteral("Fira Code"),
            QStringLiteral("Cascadia Mono"),
            QStringLiteral("CaskaydiaCove Nerd Font Mono"),
            QStringLiteral("Adwaita Mono"),
            QStringLiteral("Noto Sans Mono"),
            QStringLiteral("DejaVu Sans Mono"),
            QStringLiteral("Liberation Mono"),
            QStringLiteral("Hack"),
            QStringLiteral("Ubuntu Mono"),
            QStringLiteral("Bitstream Vera Sans Mono"),
            QStringLiteral("Consolas"),
            QStringLiteral("monospace"),
        };
    }

    // Configures ordered CJK, sans, and monospace fallback lists lazily via QFont::setFamilies()
    // and QFont::insertSubstitutions() without triggering a synchronous QFontDatabase::families() scan.
    static QVariantMap configure(QGuiApplication &app) {
        const QStringList sansFamilies = defaultSansFamilies();
        const QStringList monoFamilies = defaultMonoFamilies();

        QFont::removeSubstitutions(sansFamilies.first());
        QFont::insertSubstitutions(sansFamilies.first(), sansFamilies.mid(1));
        QFont::removeSubstitutions(monoFamilies.first());
        QFont::insertSubstitutions(monoFamilies.first(), monoFamilies.mid(1));

        QFont appFont;
        appFont.setFamilies(sansFamilies);
        appFont.setStyleHint(QFont::SansSerif);
        appFont.setPixelSize(14);
        app.setFont(appFont);

        QFont monoFont;
        monoFont.setFamilies(monoFamilies);
        monoFont.setStyleHint(QFont::Monospace);

        QVariantMap appFonts;
        appFonts[QStringLiteral("sans")] = appFont.family();
        appFonts[QStringLiteral("mono")] = monoFont.family();
        return appFonts;
    }

    QString sans() const { return m_sans; }
    QString mono() const { return m_mono; }

private:
    QString m_sans;
    QString m_mono;
};

} // namespace luma
