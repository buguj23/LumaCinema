#pragma once

#include "core/QmlSingletonSupport.hpp"

#include <QObject>
#include <QString>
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

    QString sans() const { return m_sans; }
    QString mono() const { return m_mono; }

private:
    QString m_sans;
    QString m_mono;
};

} // namespace luma
