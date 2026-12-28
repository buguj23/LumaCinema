#pragma once

#include "core/QmlSingletonSupport.hpp"

#include <QObject>
#include <QString>
#include <QVariantMap>
#include <array>

class QScreen;
class QWindow;

namespace luma {

struct ChromaticityTriangle {
    double rx = 0.6400, ry = 0.3300;
    double gx = 0.3000, gy = 0.6000;
    double bx = 0.1500, by = 0.0600;
    double wx = 0.3127, wy = 0.3290;
    bool valid = false;
};

struct ParsedIccProfile {
    bool valid = false;
    QString description;
    ChromaticityTriangle primaries;
};

struct DisplayColorReport {
    QString connectorName;       // e.g. "eDP-1", "DP-1"
    QString sourceKind;          // "icc" | "edid" | "fallback"
    QString iccPath;             // active compositor or detected ICC file path
    QString iccDescription;      // human-readable ICC description or filename
    QString detectedGamut;       // "bt.709" | "display-p3" | "adobe" | "bt.2020"
    QString detectedGamutLabel;  // e.g. "Display P3"
    double srgbCoveragePct = 100.0;
    double p3CoveragePct = 72.0;
    double adobeCoveragePct = 70.0;
    double bt2020CoveragePct = 36.0;
    bool waylandSession = false;
    bool compositorManagesColor = false; // e.g. KDE Plasma 6 Wayland ICC/WCG color management active
    bool hdrEnabled = false;
    bool wcgEnabled = false;
    ChromaticityTriangle primaries;
};

// Pure C++ zero-external-dependency Linux Display Color Gamut & ICC/EDID Probe.
// Works across KDE Plasma 6 (kwinoutputconfig.json), Wayland/X11, and raw DRM hardware EDID
// (/sys/class/drm/*/edid) so distributed builds automatically recognize sRGB, Display P3,
// Adobe RGB, and BT.2020 panels on any Linux desktop without external CLI or LCMS dependencies.
class DisplayColorProbe : public QObject {
    Q_OBJECT
    QML_SINGLETON
    QML_NAMED_ELEMENT(DisplayColor)
    Q_PROPERTY(QString connectorName READ connectorName NOTIFY profileChanged)
    Q_PROPERTY(QString sourceKind READ sourceKind NOTIFY profileChanged)
    Q_PROPERTY(QString iccPath READ iccPath NOTIFY profileChanged)
    Q_PROPERTY(QString iccDescription READ iccDescription NOTIFY profileChanged)
    Q_PROPERTY(QString detectedGamut READ detectedGamut NOTIFY profileChanged)
    Q_PROPERTY(QString detectedGamutLabel READ detectedGamutLabel NOTIFY profileChanged)
    Q_PROPERTY(double srgbCoveragePct READ srgbCoveragePct NOTIFY profileChanged)
    Q_PROPERTY(double p3CoveragePct READ p3CoveragePct NOTIFY profileChanged)
    Q_PROPERTY(double adobeCoveragePct READ adobeCoveragePct NOTIFY profileChanged)
    Q_PROPERTY(double bt2020CoveragePct READ bt2020CoveragePct NOTIFY profileChanged)
    Q_PROPERTY(bool waylandSession READ waylandSession NOTIFY profileChanged)
    Q_PROPERTY(bool compositorManagesColor READ compositorManagesColor NOTIFY profileChanged)
    Q_PROPERTY(bool hdrEnabled READ hdrEnabled NOTIFY profileChanged)
    Q_PROPERTY(bool wcgEnabled READ wcgEnabled NOTIFY profileChanged)
    Q_PROPERTY(QString summaryTag READ summaryTag NOTIFY profileChanged)
    Q_PROPERTY(QString detailLine READ detailLine NOTIFY profileChanged)
    Q_PROPERTY(QVariantMap telemetry READ telemetry NOTIFY profileChanged)

public:
    LUMA_QML_SINGLETON_INSTANCE(DisplayColorProbe)
    explicit DisplayColorProbe(QObject *parent);

    // Pure testable static parsers & gamut geometry math
    static ParsedIccProfile parseIccFile(const QString &filePath);
    static ParsedIccProfile parseIccBytes(const QByteArray &data);
    static ChromaticityTriangle parseEdidBytes(const QByteArray &edid);
    static double computeGamutCoveragePct(const ChromaticityTriangle &panel,
                                          const ChromaticityTriangle &reference);
    static QString classifyGamut(const ChromaticityTriangle &panel,
                                 double *srgbPctOut = nullptr,
                                 double *p3PctOut = nullptr,
                                 double *adobePctOut = nullptr,
                                 double *bt2020PctOut = nullptr);
    static QString gamutDisplayLabel(const QString &gamutId);
    static int gamutToShaderIndex(const QString &gamutId);

    // LNX-13: Pure testable session & compositor color management gate:
    // - waylandSession checks ONLY actual Qt QPA platform (NEVER stray WAYLAND_DISPLAY on X11/xcb!)
    // - KWin config is consulted ONLY on KDE Wayland (NEVER leaks stale kwinoutputconfig.json into GNOME/Hyprland/Niri!)
    struct SessionColorGate {
        bool waylandSession = false;
        bool useKwinConfig = false;
    };
    static SessionColorGate evaluateSessionColorGate(const QString &platformName,
                                                     const QString &xdgCurrentDesktop);

    void attachWindow(QWindow *window);
    Q_INVOKABLE void refreshForScreenName(const QString &connectorName);
    Q_INVOKABLE void refresh();

    QString connectorName() const { return m_report.connectorName; }
    QString sourceKind() const { return m_report.sourceKind; }
    QString iccPath() const { return m_report.iccPath; }
    QString iccDescription() const { return m_report.iccDescription; }
    QString detectedGamut() const { return m_report.detectedGamut; }
    QString detectedGamutLabel() const { return m_report.detectedGamutLabel; }
    double srgbCoveragePct() const { return m_report.srgbCoveragePct; }
    double p3CoveragePct() const { return m_report.p3CoveragePct; }
    double adobeCoveragePct() const { return m_report.adobeCoveragePct; }
    double bt2020CoveragePct() const { return m_report.bt2020CoveragePct; }
    bool waylandSession() const { return m_report.waylandSession; }
    bool compositorManagesColor() const { return m_report.compositorManagesColor; }
    bool hdrEnabled() const { return m_report.hdrEnabled; }
    bool wcgEnabled() const { return m_report.wcgEnabled; }
    QString summaryTag() const;
    QString detailLine() const;
    QVariantMap telemetry() const;
    const DisplayColorReport &report() const { return m_report; }

signals:
    void profileChanged();

private:
    static ChromaticityTriangle readDrmEdidForConnector(const QString &connectorName);
    static QString readColordIccForConnector(const QString &connectorName);
    static void readKwinOutputConfig(const QString &connectorName,
                                     QString *iccPathOut,
                                     QString *colorProfileSourceOut,
                                     bool *hdrOut,
                                     bool *wcgOut);

    DisplayColorReport m_report;
    QString m_activeConnector;
};

} // namespace luma
