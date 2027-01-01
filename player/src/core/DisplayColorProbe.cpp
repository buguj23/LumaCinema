#include "core/DisplayColorProbe.hpp"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusVariant>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QPointF>
#include <QScreen>
#include <QThreadPool>
#include <QTimer>
#include <QWindow>
#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace luma {

namespace {

constexpr ChromaticityTriangle kRec709{0.6400, 0.3300, 0.3000, 0.6000, 0.1500, 0.0600, 0.3127, 0.3290, true};
constexpr ChromaticityTriangle kDisplayP3{0.6800, 0.3200, 0.2650, 0.6900, 0.1500, 0.0600, 0.3127, 0.3290, true};
constexpr ChromaticityTriangle kAdobeRgb{0.6400, 0.3300, 0.2100, 0.7100, 0.1500, 0.0600, 0.3127, 0.3290, true};
constexpr ChromaticityTriangle kBt2020{0.7080, 0.2920, 0.1700, 0.7970, 0.1310, 0.0460, 0.3127, 0.3290, true};

void bradfordD50ToD65(double x, double y, double z, double &ox, double &oy, double &oz) {
    ox =  0.9555766 * x - 0.0230393 * y + 0.0631636 * z;
    oy = -0.0282895 * x + 1.0099416 * y + 0.0210077 * z;
    oz =  0.0122982 * x - 0.0204830 * y + 1.3299098 * z;
}

bool readIccXyzTag(const QByteArray &data, quint32 offset, quint32 size, double &X, double &Y, double &Z) {
    if (size < 20 || static_cast<qsizetype>(offset + 20) > data.size()) return false;
    const auto *raw = reinterpret_cast<const uchar *>(data.constData() + offset);
    if (raw[0] != 'X' || raw[1] != 'Y' || raw[2] != 'Z' || raw[3] != ' ') return false;
    const qint32 rx = qFromBigEndian<qint32>(raw + 8);
    const qint32 ry = qFromBigEndian<qint32>(raw + 12);
    const qint32 rz = qFromBigEndian<qint32>(raw + 16);
    X = static_cast<double>(rx) / 65536.0;
    Y = static_cast<double>(ry) / 65536.0;
    Z = static_cast<double>(rz) / 65536.0;
    return std::isfinite(X) && std::isfinite(Y) && std::isfinite(Z) && (X + Y + Z) > 1e-5;
}

QString readIccDescTag(const QByteArray &data, quint32 offset, quint32 size) {
    if (size < 12 || static_cast<qsizetype>(offset + size) > data.size()) return {};
    const auto *raw = reinterpret_cast<const uchar *>(data.constData() + offset);
    if (raw[0] == 'd' && raw[1] == 'e' && raw[2] == 's' && raw[3] == 'c' && size >= 12) {
        const quint32 asciiLen = qFromBigEndian<quint32>(raw + 8);
        if (asciiLen > 1 && 12u + asciiLen <= size) {
            QByteArray bytes(reinterpret_cast<const char *>(raw + 12), static_cast<qsizetype>(asciiLen - 1));
            return QString::fromLatin1(bytes).trimmed();
        }
    }
    if (raw[0] == 'm' && raw[1] == 'l' && raw[2] == 'u' && raw[3] == 'c' && size >= 28) {
        const quint32 count = qFromBigEndian<quint32>(raw + 8);
        if (count >= 1) {
            const quint32 strLen = qFromBigEndian<quint32>(raw + 20);
            const quint32 strOff = qFromBigEndian<quint32>(raw + 24);
            if (strLen >= 2 && strOff + strLen <= size) {
                QString out;
                const quint32 chars = strLen / 2;
                out.reserve(static_cast<qsizetype>(chars));
                for (quint32 i = 0; i < chars; ++i) {
                    const quint16 ch = qFromBigEndian<quint16>(raw + strOff + i * 2);
                    if (ch != 0) out.append(QChar(ch));
                }
                return out.trimmed();
            }
        }
    }
    return {};
}

double cross2d(const QPointF &a, const QPointF &b, const QPointF &p) {
    return (b.x() - a.x()) * (p.y() - a.y()) - (b.y() - a.y()) * (p.x() - a.x());
}

double polygonArea(const std::vector<QPointF> &poly) {
    if (poly.size() < 3) return 0.0;
    double acc = 0.0;
    for (size_t i = 0; i < poly.size(); ++i) {
        const QPointF &a = poly[i];
        const QPointF &b = poly[(i + 1) % poly.size()];
        acc += a.x() * b.y() - b.x() * a.y();
    }
    return std::abs(acc) * 0.5;
}

std::vector<QPointF> ensureCcw(std::vector<QPointF> poly) {
    if (poly.size() >= 3 && cross2d(poly[0], poly[1], poly[2]) < 0.0) {
        std::reverse(poly.begin(), poly.end());
    }
    return poly;
}

std::vector<QPointF> clipPolygonByConvex(std::vector<QPointF> subject,
                                         const std::vector<QPointF> &clip) {
    for (size_t i = 0; i < clip.size() && !subject.empty(); ++i) {
        const QPointF edgeA = clip[i];
        const QPointF edgeB = clip[(i + 1) % clip.size()];
        std::vector<QPointF> out;
        out.reserve(subject.size() + 2);
        QPointF prev = subject.back();
        double prevSide = cross2d(edgeA, edgeB, prev);
        for (const QPointF &curr : subject) {
            const double currSide = cross2d(edgeA, edgeB, curr);
            const bool currIn = currSide >= -1e-12;
            const bool prevIn = prevSide >= -1e-12;
            auto intersect = [&]() -> QPointF {
                const double denom = prevSide - currSide;
                if (std::abs(denom) < 1e-15) return curr;
                const double t = prevSide / denom;
                return QPointF(prev.x() + t * (curr.x() - prev.x()),
                               prev.y() + t * (curr.y() - prev.y()));
            };
            if (currIn) {
                if (!prevIn) out.push_back(intersect());
                out.push_back(curr);
            } else if (prevIn) {
                out.push_back(intersect());
            }
            prev = curr;
            prevSide = currSide;
        }
        subject = std::move(out);
    }
    return subject;
}

bool saneTriangle(const ChromaticityTriangle &t) {
    if (!t.valid) return false;
    const auto ok = [](double x, double y) {
        return std::isfinite(x) && std::isfinite(y) && x > 0.01 && x < 0.85 && y > 0.01 && y < 0.90;
    };
    if (!ok(t.rx, t.ry) || !ok(t.gx, t.gy) || !ok(t.bx, t.by)) return false;
    const double area = polygonArea({QPointF(t.rx, t.ry), QPointF(t.gx, t.gy), QPointF(t.bx, t.by)});
    return area > 0.02 && area < 0.40;
}

ChromaticityTriangle triangleForNamedPrimaries(const QString &primariesName) {
    const QString p = primariesName.trimmed().toLower();
    if (p == QLatin1String("display-p3") || p == QLatin1String("dci-p3")) return kDisplayP3;
    if (p == QLatin1String("bt.2020")) return kBt2020;
    if (p == QLatin1String("adobe")) return kAdobeRgb;
    if (p == QLatin1String("bt.709") || p == QLatin1String("srgb")) return kRec709;
    return {};
}

QDBusPendingCall asyncDbusGetProp(QDBusConnection &bus,
                                  const QString &service,
                                  const QString &path,
                                  const QString &iface,
                                  const QString &prop,
                                  int timeoutMs) {
    QDBusMessage call = QDBusMessage::createMethodCall(
        service, path, QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
    call << iface << prop;
    return bus.asyncCall(call, timeoutMs);
}

QVariant unwrapDbusPropReply(const QDBusMessage &reply) {
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) return {};
    const QVariant v = reply.arguments().first();
    if (v.canConvert<QDBusVariant>()) return v.value<QDBusVariant>().variant();
    return v;
}

QStringList extractObjectPathList(const QVariant &v) {
    QStringList out;
    if (v.canConvert<QList<QDBusObjectPath>>()) {
        for (const auto &p : v.value<QList<QDBusObjectPath>>()) {
            out << p.path();
        }
        return out;
    }
    if (v.canConvert<QDBusArgument>()) {
        const QDBusArgument arg = v.value<QDBusArgument>();
        if (arg.currentType() == QDBusArgument::ArrayType) {
            arg.beginArray();
            while (!arg.atEnd()) {
                QDBusObjectPath p;
                arg >> p;
                if (!p.path().isEmpty()) out << p.path();
            }
            arg.endArray();
        }
    }
    return out;
}

} // namespace

struct DisplayColorProbe::ColordQueryContext {
    uint64_t gen = 0;
    QString connector;
    DisplayColorReport baseReport;
    bool hasWaylandCm = false;
    ChromaticityTriangle wlCmTri;
    ParsedIccProfile adapterIcc;
    int timeoutMs = 120;
    QList<QPointer<QDBusPendingCallWatcher>> watchers;
    QPointer<QTimer> stageTimer;
    QStringList devPaths;
    QStringList devIds;
    QList<QStringList> devProfilePaths;
    QStringList devFilenames;
    int pendingCount = 0;

    void clearWatchersAndTimer(QObject *receiver) {
        if (stageTimer) {
            stageTimer->stop();
            stageTimer->disconnect(receiver);
            stageTimer->deleteLater();
            stageTimer = nullptr;
        }
        for (const auto &w : watchers) {
            if (w) {
                w->disconnect(receiver);
                w->deleteLater();
            }
        }
        watchers.clear();
        pendingCount = 0;
    }
};

DisplayColorProbe::DisplayColorProbe(QObject *parent) : QObject(parent) {
    refresh();
}

DisplayColorProbe::~DisplayColorProbe() {
    ++m_refreshGen;
    m_refreshInFlight = false;
    cancelPendingColordQuery();
}

QDBusConnection DisplayColorProbe::dbusConnection() const {
    return m_testBus.has_value() ? *m_testBus : QDBusConnection::systemBus();
}

void DisplayColorProbe::setDbusConnectionForTest(const QDBusConnection &connection) {
    m_testBus = connection;
}

void DisplayColorProbe::clearDbusConnectionForTest() {
    m_testBus.reset();
}

void DisplayColorProbe::setFileProbeOverrideForTest(FileProbeOverrideFn fn) {
    m_fileProbeOverride = std::move(fn);
}

void DisplayColorProbe::setColordTimeoutMsForTest(int ms) {
    m_colordTimeoutMs = std::clamp(ms, 20, 5000);
}

void DisplayColorProbe::cancelPendingColordQuery() {
    if (m_colordQuery) {
        m_colordQuery->clearWatchersAndTimer(this);
        m_colordQuery.reset();
    }
}

ParsedIccProfile DisplayColorProbe::parseIccFile(const QString &filePath) {
    if (filePath.trimmed().isEmpty()) return {};
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) return {};
    if (f.size() < 132 || f.size() > 32 * 1024 * 1024) return {};
    return parseIccBytes(f.readAll());
}

ParsedIccProfile DisplayColorProbe::parseIccBytes(const QByteArray &data) {
    ParsedIccProfile out;
    if (data.size() < 132) return out;
    if (data.mid(36, 4) != QByteArray("acsp")) return out;

    const quint32 tagCount = qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(data.constData() + 128));
    if (tagCount == 0 || tagCount > 512) return out;
    if (132 + static_cast<qsizetype>(tagCount) * 12 > data.size()) return out;

    double rX = 0, rY = 0, rZ = 0;
    double gX = 0, gY = 0, gZ = 0;
    double bX = 0, bY = 0, bZ = 0;
    double wX = 0.95047, wY = 1.0, wZ = 1.08883;
    bool hasR = false, hasG = false, hasB = false, hasW = false;

    for (quint32 i = 0; i < tagCount; ++i) {
        const qsizetype off = 132 + static_cast<qsizetype>(i) * 12;
        const QByteArray sig = data.mid(off, 4);
        const quint32 tOff = qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(data.constData() + off + 4));
        const quint32 tSize = qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(data.constData() + off + 8));
        if (sig == "rXYZ") hasR = readIccXyzTag(data, tOff, tSize, rX, rY, rZ);
        else if (sig == "gXYZ") hasG = readIccXyzTag(data, tOff, tSize, gX, gY, gZ);
        else if (sig == "bXYZ") hasB = readIccXyzTag(data, tOff, tSize, bX, bY, bZ);
        else if (sig == "wtpt") hasW = readIccXyzTag(data, tOff, tSize, wX, wY, wZ);
        else if (sig == "desc" && out.description.isEmpty()) out.description = readIccDescTag(data, tOff, tSize);
    }

    if (!hasR || !hasG || !hasB) return out;

    const double wSum = wX + wY + wZ;
    const double wx = (hasW && wSum > 1e-5) ? (wX / wSum) : 0.3127;
    const double wy = (hasW && wSum > 1e-5) ? (wY / wSum) : 0.3290;
    const bool adaptToD65 = !hasW || (std::abs(wx - 0.3127) < 0.035 && std::abs(wy - 0.3290) < 0.035);

    auto xyzToXy = [&](double X, double Y, double Z, double &xOut, double &yOut) {
        double ax = X, ay = Y, az = Z;
        if (adaptToD65) {
            bradfordD50ToD65(X, Y, Z, ax, ay, az);
        }
        const double s = ax + ay + az;
        if (s > 1e-6) {
            xOut = ax / s;
            yOut = ay / s;
        }
    };

    ChromaticityTriangle tri;
    xyzToXy(rX, rY, rZ, tri.rx, tri.ry);
    xyzToXy(gX, gY, gZ, tri.gx, tri.gy);
    xyzToXy(bX, bY, bZ, tri.bx, tri.by);
    tri.wx = wx;
    tri.wy = wy;
    tri.valid = true;

    if (!saneTriangle(tri)) return out;
    out.primaries = tri;
    out.valid = true;
    return out;
}

ChromaticityTriangle DisplayColorProbe::parseEdidBytes(const QByteArray &edid) {
    ChromaticityTriangle tri;
    if (edid.size() < 128) return tri;
    static const unsigned char kHeader[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    if (std::memcmp(edid.constData(), kHeader, 8) != 0) return tri;

    const auto *b = reinterpret_cast<const unsigned char *>(edid.constData());
    const unsigned b25 = b[25];
    const unsigned b26 = b[26];
    tri.rx = ((static_cast<unsigned>(b[27]) << 2) | ((b25 >> 6) & 3u)) / 1024.0;
    tri.ry = ((static_cast<unsigned>(b[28]) << 2) | ((b25 >> 4) & 3u)) / 1024.0;
    tri.gx = ((static_cast<unsigned>(b[29]) << 2) | ((b25 >> 2) & 3u)) / 1024.0;
    tri.gy = ((static_cast<unsigned>(b[30]) << 2) | (b25 & 3u)) / 1024.0;
    tri.bx = ((static_cast<unsigned>(b[31]) << 2) | ((b26 >> 6) & 3u)) / 1024.0;
    tri.by = ((static_cast<unsigned>(b[32]) << 2) | ((b26 >> 4) & 3u)) / 1024.0;
    tri.wx = ((static_cast<unsigned>(b[33]) << 2) | ((b26 >> 2) & 3u)) / 1024.0;
    tri.wy = ((static_cast<unsigned>(b[34]) << 2) | (b26 & 3u)) / 1024.0;
    tri.valid = true;
    if (!saneTriangle(tri)) tri.valid = false;
    return tri;
}

double DisplayColorProbe::computeGamutCoveragePct(const ChromaticityTriangle &panel,
                                                  const ChromaticityTriangle &reference) {
    if (!saneTriangle(panel) || !saneTriangle(reference)) return 0.0;
    const auto pPoly = ensureCcw({QPointF(panel.rx, panel.ry), QPointF(panel.gx, panel.gy), QPointF(panel.bx, panel.by)});
    const auto rPoly = ensureCcw({QPointF(reference.rx, reference.ry), QPointF(reference.gx, reference.gy), QPointF(reference.bx, reference.by)});
    const double refArea = polygonArea(rPoly);
    if (refArea <= 1e-9) return 0.0;
    const auto inter = clipPolygonByConvex(pPoly, rPoly);
    return std::clamp((polygonArea(inter) / refArea) * 100.0, 0.0, 100.0);
}

QString DisplayColorProbe::classifyGamut(const ChromaticityTriangle &panel,
                                         double *srgbPctOut,
                                         double *p3PctOut,
                                         double *adobePctOut,
                                         double *bt2020PctOut) {
    const double srgbPct = computeGamutCoveragePct(panel, kRec709);
    const double p3Pct = computeGamutCoveragePct(panel, kDisplayP3);
    const double adobePct = computeGamutCoveragePct(panel, kAdobeRgb);
    const double bt2020Pct = computeGamutCoveragePct(panel, kBt2020);
    if (srgbPctOut) *srgbPctOut = srgbPct;
    if (p3PctOut) *p3PctOut = p3Pct;
    if (adobePctOut) *adobePctOut = adobePct;
    if (bt2020PctOut) *bt2020PctOut = bt2020Pct;

    if (!saneTriangle(panel)) return QStringLiteral("bt.709");
    if (bt2020Pct >= 86.0) return QStringLiteral("bt.2020");
    if (p3Pct >= 86.0 && (p3Pct >= adobePct - 1.5 || panel.rx >= 0.660)) return QStringLiteral("display-p3");
    if (adobePct >= 88.0 && panel.gx <= 0.245) return QStringLiteral("adobe");
    if (p3Pct >= 84.0) return QStringLiteral("display-p3");
    return QStringLiteral("bt.709");
}

QString DisplayColorProbe::gamutDisplayLabel(const QString &gamutId) {
    const QString g = gamutId.trimmed().toLower();
    if (g == QLatin1String("display-p3")) return QStringLiteral("Display P3");
    if (g == QLatin1String("dci-p3")) return QStringLiteral("DCI-P3");
    if (g == QLatin1String("bt.2020")) return QStringLiteral("BT.2020");
    if (g == QLatin1String("adobe")) return QStringLiteral("Adobe RGB");
    if (g == QLatin1String("bt.709") || g == QLatin1String("srgb")) return QStringLiteral("sRGB / Rec.709");
    return QStringLiteral("自动");
}

int DisplayColorProbe::gamutToShaderIndex(const QString &gamutId) {
    return ColorPipelineController::primariesToShaderIndex(gamutId);
}

ChromaticityTriangle DisplayColorProbe::readDrmEdidForConnector(const QString &connectorName) {
    QDir drmDir(QStringLiteral("/sys/class/drm"));
    if (!drmDir.exists()) return {};

    const QStringList entries = drmDir.entryList(QStringList{QStringLiteral("card*-*")}, QDir::Dirs | QDir::NoDotAndDotDot);
    auto tryEntry = [&](const QString &entry) -> ChromaticityTriangle {
        QFile f(drmDir.filePath(entry + QStringLiteral("/edid")));
        if (!f.open(QIODevice::ReadOnly)) return {};
        return parseEdidBytes(f.read(512));
    };

    if (!connectorName.isEmpty()) {
        const QString suffix = QLatin1Char('-') + connectorName;
        for (const QString &entry : entries) {
            if (entry.endsWith(suffix, Qt::CaseInsensitive)) {
                auto tri = tryEntry(entry);
                if (tri.valid) return tri;
            }
        }
    }

    QStringList connectedEntries;
    for (const QString &entry : entries) {
        QFile st(drmDir.filePath(entry + QStringLiteral("/status")));
        if (st.open(QIODevice::ReadOnly) && st.readAll().trimmed() == "connected") {
            connectedEntries.append(entry);
        }
    }
    if (connectedEntries.size() == 1) {
        auto tri = tryEntry(connectedEntries.first());
        if (tri.valid) return tri;
    } else if (connectorName.isEmpty()) {
        for (const QString &entry : connectedEntries) {
            auto tri = tryEntry(entry);
            if (tri.valid) return tri;
        }
    }
    return {};
}

DisplayColorProbe::SessionColorGate DisplayColorProbe::evaluateSessionColorGate(
    const QString &platformName,
    const QString &xdgCurrentDesktop) {
    SessionColorGate gate;
    gate.waylandSession = platformName.contains(QStringLiteral("wayland"), Qt::CaseInsensitive);
    const QString de = xdgCurrentDesktop.toUpper();
    gate.useKwinConfig = gate.waylandSession && de.contains(QStringLiteral("KDE"));
    return gate;
}

void DisplayColorProbe::startAsyncColordQuery(uint64_t gen,
                                              const QString &connector,
                                              const DisplayColorReport &baseReport,
                                              bool hasWaylandCm,
                                              const ChromaticityTriangle &wlCmTri,
                                              const ParsedIccProfile &adapterIcc) {
    cancelPendingColordQuery();

    QDBusConnection sysBus = dbusConnection();
    if (!sysBus.isConnected()) {
        dispatchWorkerFileProbe(gen, connector, false, {}, baseReport, hasWaylandCm, wlCmTri, adapterIcc);
        return;
    }

    auto ctx = std::make_unique<ColordQueryContext>();
    ctx->gen = gen;
    ctx->connector = connector;
    ctx->baseReport = baseReport;
    ctx->hasWaylandCm = hasWaylandCm;
    ctx->wlCmTri = wlCmTri;
    ctx->adapterIcc = adapterIcc;
    ctx->timeoutMs = m_colordTimeoutMs;
    m_colordQuery = std::move(ctx);

    auto finishColord = [this, gen](const QStringList &candidates) {
        if (!m_colordQuery || m_colordQuery->gen != gen || gen != m_refreshGen) {
            return;
        }
        auto doneCtx = std::move(m_colordQuery);
        doneCtx->clearWatchersAndTimer(this);
        dispatchWorkerFileProbe(gen,
                                doneCtx->connector,
                                false,
                                candidates,
                                doneCtx->baseReport,
                                doneCtx->hasWaylandCm,
                                doneCtx->wlCmTri,
                                doneCtx->adapterIcc);
    };

    auto armStageTimer = [this](int timeoutMs, std::function<void()> onTimeout) {
        if (!m_colordQuery) return;
        if (m_colordQuery->stageTimer) {
            m_colordQuery->stageTimer->stop();
            m_colordQuery->stageTimer->disconnect(this);
            m_colordQuery->stageTimer->deleteLater();
        }
        auto *timer = new QTimer(this);
        timer->setSingleShot(true);
        timer->setInterval(timeoutMs);
        m_colordQuery->stageTimer = timer;
        connect(timer, &QTimer::timeout, this, [onTimeout = std::move(onTimeout)]() {
            onTimeout();
        });
        timer->start();
    };

    auto startFilenameStage = [this, gen, finishColord, armStageTimer]() {
        if (!m_colordQuery || m_colordQuery->gen != gen || gen != m_refreshGen) return;
        auto *q = m_colordQuery.get();
        q->clearWatchersAndTimer(this);

        QList<int> activeIndices;
        for (int i = 0; i < q->devPaths.size(); ++i) {
            if (!q->devProfilePaths[i].isEmpty()) {
                activeIndices.append(i);
            }
        }
        if (activeIndices.isEmpty()) {
            finishColord({});
            return;
        }

        q->devFilenames = QStringList(q->devPaths.size());
        q->pendingCount = activeIndices.size();

        auto collectAndFinish = [this, gen, finishColord]() {
            if (!m_colordQuery || m_colordQuery->gen != gen || gen != m_refreshGen) return;
            const auto *qCur = m_colordQuery.get();
            QStringList candidates;
            for (int i = 0; i < qCur->devPaths.size(); ++i) {
                const QString &fn = qCur->devFilenames[i];
                if (fn.isEmpty()) continue;
                if (!qCur->connector.isEmpty()
                    && qCur->devIds[i].contains(qCur->connector, Qt::CaseInsensitive)) {
                    candidates.append(fn);
                }
            }
            if (qCur->devPaths.size() == 1 && !qCur->devFilenames[0].isEmpty()
                && !candidates.contains(qCur->devFilenames[0])) {
                candidates.append(qCur->devFilenames[0]);
            }
            finishColord(candidates);
        };

        armStageTimer(q->timeoutMs, collectAndFinish);

        QDBusConnection bus = dbusConnection();
        const QString svc = QStringLiteral("org.freedesktop.ColorManager");
        for (int idx : activeIndices) {
            auto *w = new QDBusPendingCallWatcher(
                asyncDbusGetProp(bus, svc, q->devProfilePaths[idx].first(),
                                 QStringLiteral("org.freedesktop.ColorManager.Profile"),
                                 QStringLiteral("Filename"), q->timeoutMs),
                this);
            q->watchers.append(w);
            connect(w, &QDBusPendingCallWatcher::finished, this, [this, gen, idx, collectAndFinish](QDBusPendingCallWatcher *watcher) {
                if (watcher) watcher->deleteLater();
                if (!m_colordQuery || m_colordQuery->gen != gen || gen != m_refreshGen) return;
                if (watcher && idx < m_colordQuery->devFilenames.size()) {
                    m_colordQuery->devFilenames[idx] = unwrapDbusPropReply(watcher->reply()).toString();
                }
                if (--m_colordQuery->pendingCount <= 0) {
                    collectAndFinish();
                }
            });
        }
    };

    auto startDevicePropsStage = [this, gen, finishColord, armStageTimer, startFilenameStage]() {
        if (!m_colordQuery || m_colordQuery->gen != gen || gen != m_refreshGen) return;
        auto *q = m_colordQuery.get();
        q->clearWatchersAndTimer(this);

        const int n = q->devPaths.size();
        if (n == 0) {
            finishColord({});
            return;
        }
        q->devIds = QStringList(n);
        q->devProfilePaths = QList<QStringList>(n);
        q->pendingCount = n * 2;

        armStageTimer(q->timeoutMs, startFilenameStage);

        QDBusConnection bus = dbusConnection();
        const QString svc = QStringLiteral("org.freedesktop.ColorManager");
        // Pipeline DeviceId and Profiles property lookups across all display devices in parallel
        for (int i = 0; i < n; ++i) {
            auto *idWatcher = new QDBusPendingCallWatcher(
                asyncDbusGetProp(bus, svc, q->devPaths[i],
                                 QStringLiteral("org.freedesktop.ColorManager.Device"),
                                 QStringLiteral("DeviceId"), q->timeoutMs),
                this);
            q->watchers.append(idWatcher);
            connect(idWatcher, &QDBusPendingCallWatcher::finished, this, [this, gen, i, startFilenameStage](QDBusPendingCallWatcher *watcher) {
                if (watcher) watcher->deleteLater();
                if (!m_colordQuery || m_colordQuery->gen != gen || gen != m_refreshGen) return;
                if (watcher && i < m_colordQuery->devIds.size()) {
                    m_colordQuery->devIds[i] = unwrapDbusPropReply(watcher->reply()).toString();
                }
                if (--m_colordQuery->pendingCount <= 0) {
                    startFilenameStage();
                }
            });

            auto *profWatcher = new QDBusPendingCallWatcher(
                asyncDbusGetProp(bus, svc, q->devPaths[i],
                                 QStringLiteral("org.freedesktop.ColorManager.Device"),
                                 QStringLiteral("Profiles"), q->timeoutMs),
                this);
            q->watchers.append(profWatcher);
            connect(profWatcher, &QDBusPendingCallWatcher::finished, this, [this, gen, i, startFilenameStage](QDBusPendingCallWatcher *watcher) {
                if (watcher) watcher->deleteLater();
                if (!m_colordQuery || m_colordQuery->gen != gen || gen != m_refreshGen) return;
                if (watcher && i < m_colordQuery->devProfilePaths.size()) {
                    m_colordQuery->devProfilePaths[i] = extractObjectPathList(unwrapDbusPropReply(watcher->reply()));
                }
                if (--m_colordQuery->pendingCount <= 0) {
                    startFilenameStage();
                }
            });
        }
    };

    // Stage 1: Async NameHasOwner("org.freedesktop.ColorManager")
    const QString svc = QStringLiteral("org.freedesktop.ColorManager");
    QDBusMessage hasOwner = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("/org/freedesktop/DBus"),
        QStringLiteral("org.freedesktop.DBus"),
        QStringLiteral("NameHasOwner"));
    hasOwner << svc;

    armStageTimer(m_colordQuery->timeoutMs, [finishColord]() { finishColord({}); });

    auto *ownerWatcher = new QDBusPendingCallWatcher(sysBus.asyncCall(hasOwner, m_colordQuery->timeoutMs), this);
    m_colordQuery->watchers.append(ownerWatcher);
    connect(ownerWatcher, &QDBusPendingCallWatcher::finished, this,
            [this, gen, svc, finishColord, armStageTimer, startDevicePropsStage](QDBusPendingCallWatcher *watcher) {
                if (watcher) watcher->deleteLater();
                if (!m_colordQuery || m_colordQuery->gen != gen || gen != m_refreshGen) return;
                const QDBusMessage rep = watcher ? watcher->reply() : QDBusMessage();
                const bool owned = (rep.type() == QDBusMessage::ReplyMessage
                                    && !rep.arguments().isEmpty()
                                    && rep.arguments().first().toBool());
                if (!owned) {
                    finishColord({});
                    return;
                }

                // Stage 2: Async GetDevicesByKind("display")
                m_colordQuery->clearWatchersAndTimer(this);
                armStageTimer(m_colordQuery->timeoutMs, [finishColord]() { finishColord({}); });

                QDBusConnection bus = dbusConnection();
                QDBusMessage getDevs = QDBusMessage::createMethodCall(
                    svc, QStringLiteral("/org/freedesktop/ColorManager"), svc, QStringLiteral("GetDevicesByKind"));
                getDevs << QStringLiteral("display");

                auto *devsWatcher = new QDBusPendingCallWatcher(bus.asyncCall(getDevs, m_colordQuery->timeoutMs), this);
                m_colordQuery->watchers.append(devsWatcher);
                connect(devsWatcher, &QDBusPendingCallWatcher::finished, this,
                        [this, gen, finishColord, startDevicePropsStage](QDBusPendingCallWatcher *dw) {
                            if (dw) dw->deleteLater();
                            if (!m_colordQuery || m_colordQuery->gen != gen || gen != m_refreshGen) return;
                            const QDBusMessage devsRep = dw ? dw->reply() : QDBusMessage();
                            if (devsRep.type() != QDBusMessage::ReplyMessage || devsRep.arguments().isEmpty()) {
                                finishColord({});
                                return;
                            }
                            m_colordQuery->devPaths = extractObjectPathList(devsRep.arguments().first());
                            startDevicePropsStage();
                        });
            });
}

void DisplayColorProbe::readLegacyKwinOutputConfig(const QString &connectorName,
                                                   QString *iccPathOut,
                                                   QString *colorProfileSourceOut,
                                                   bool *hdrOut,
                                                   bool *wcgOut) {
    const QString cfgPath = QDir::homePath() + QStringLiteral("/.config/kwinoutputconfig.json");
    QFile f(cfgPath);
    if (!f.open(QIODevice::ReadOnly)) return;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    if (!doc.isArray()) return;

    for (const QJsonValue &sectionVal : doc.array()) {
        const QJsonObject sec = sectionVal.toObject();
        if (sec.value(QStringLiteral("name")).toString() != QLatin1String("outputs")) continue;
        QJsonObject fallbackObj;
        for (const QJsonValue &ov : sec.value(QStringLiteral("data")).toArray()) {
            const QJsonObject obj = ov.toObject();
            const QString cname = obj.value(QStringLiteral("connectorName")).toString();
            if (cname.isEmpty()) continue;
            if (fallbackObj.isEmpty()) fallbackObj = obj;
            if (!connectorName.isEmpty() && cname.compare(connectorName, Qt::CaseInsensitive) == 0) {
                fallbackObj = obj;
                break;
            }
        }
        if (!fallbackObj.isEmpty()) {
            if (iccPathOut) *iccPathOut = fallbackObj.value(QStringLiteral("iccProfilePath")).toString();
            if (colorProfileSourceOut) *colorProfileSourceOut = fallbackObj.value(QStringLiteral("colorProfileSource")).toString();
            if (hdrOut) *hdrOut = fallbackObj.value(QStringLiteral("highDynamicRange")).toBool(false);
            if (wcgOut) *wcgOut = fallbackObj.value(QStringLiteral("wideColorGamut")).toBool(false);
        }
        break;
    }
}

void DisplayColorProbe::setDisplayAdapter(IDisplayAdapter *adapter) {
    if (m_displayAdapter == adapter) return;
    if (m_displayAdapter) {
        disconnect(m_displayAdapter, nullptr, this, nullptr);
    }
    m_displayAdapter = adapter;
    if (m_displayAdapter) {
        connect(m_displayAdapter, &IDisplayAdapter::outputMetricsChanged,
                this, &DisplayColorProbe::refresh);
        connect(m_displayAdapter, &IDisplayAdapter::capabilitiesChanged,
                this, &DisplayColorProbe::refresh);
    }
    refresh();
}

void DisplayColorProbe::attachWindow(QWindow *window) {
    if (!window) return;
    auto updateFromWindow = [this, window]() {
        QScreen *scr = window->screen();
        if (!scr) scr = QGuiApplication::primaryScreen();
        refreshForScreenName(scr ? scr->name() : QString());
    };
    connect(window, &QWindow::screenChanged, this, [updateFromWindow](QScreen *) {
        updateFromWindow();
    });
    updateFromWindow();
}

void DisplayColorProbe::refreshForScreenName(const QString &connectorName) {
    m_activeConnector = connectorName.trimmed();
    refresh();
}

ColorDisplayInput DisplayColorProbe::toColorDisplayInput() const {
    ColorDisplayInput in;
    in.isWayland = m_report.waylandSession;
    in.compositorManagesColor = m_report.compositorManagesColor;
    in.displayHdrCapable = m_report.hdrEnabled;
    in.sourceKind = m_report.sourceKind;
    in.detectedGamut = m_report.detectedGamut;
    in.systemIccPath = m_report.iccPath;
    in.maxLuminanceNits = m_report.maxLuminanceNits;
    return in;
}

void DisplayColorProbe::finalizeReport(DisplayColorReport rep,
                                       bool hasWaylandCm,
                                       const ChromaticityTriangle &wlCmTri,
                                       const ParsedIccProfile &icc,
                                       const ChromaticityTriangle &edidTri) {
    if (hasWaylandCm && wlCmTri.valid) {
        rep.primaries = wlCmTri;
        rep.sourceKind = QStringLiteral("wayland_cm_v1");
    } else if (icc.valid) {
        rep.primaries = icc.primaries;
        rep.sourceKind = QStringLiteral("icc");
    } else if (edidTri.valid) {
        rep.primaries = edidTri;
        rep.sourceKind = QStringLiteral("edid");
    } else {
        rep.primaries = kRec709;
        rep.sourceKind = QStringLiteral("fallback");
    }

    rep.detectedGamut = classifyGamut(rep.primaries,
                                      &rep.srgbCoveragePct,
                                      &rep.p3CoveragePct,
                                      &rep.adobeCoveragePct,
                                      &rep.bt2020CoveragePct);
    rep.detectedGamutLabel = gamutDisplayLabel(rep.detectedGamut);

    m_report = std::move(rep);
    emit profileChanged();
}

void DisplayColorProbe::dispatchWorkerFileProbe(uint64_t gen,
                                                const QString &connector,
                                                bool useKwinConfig,
                                                const QStringList &colordCandidates,
                                                const DisplayColorReport &baseReport,
                                                bool hasWaylandCm,
                                                const ChromaticityTriangle &wlCmTri,
                                                const ParsedIccProfile &adapterIcc) {
    if (gen != m_refreshGen) {
        return;
    }

    QPointer<DisplayColorProbe> self(this);
    const bool adapterIccValid = adapterIcc.valid;
    const FileProbeOverrideFn overrideFn = m_fileProbeOverride;

    QThreadPool::globalInstance()->start(
        [self, gen, connector, useKwinConfig, colordCandidates, baseReport,
         hasWaylandCm, wlCmTri, adapterIcc, adapterIccValid, overrideFn]() {
            FileProbeResult res;
            if (overrideFn) {
                res = overrideFn(connector, useKwinConfig, colordCandidates);
            } else {
                QString activeIccPath;
                if (useKwinConfig) {
                    readLegacyKwinOutputConfig(connector,
                                               &res.kwinIccPath,
                                               &res.kwinColorSource,
                                               &res.kwinHdr,
                                               &res.kwinWcg);
                    res.kwinIccExists = !res.kwinIccPath.isEmpty() && QFileInfo::exists(res.kwinIccPath);
                    if (res.kwinIccExists) {
                        activeIccPath = res.kwinIccPath;
                    }
                } else if (!adapterIccValid) {
                    for (const QString &cand : colordCandidates) {
                        if (!cand.isEmpty() && QFileInfo(cand).isFile()) {
                            activeIccPath = cand;
                            break;
                        }
                    }
                }

                if (!adapterIccValid && !activeIccPath.isEmpty() && QFileInfo::exists(activeIccPath)) {
                    res.iccPath = activeIccPath;
                    res.icc = parseIccFile(activeIccPath);
                }

                if (!adapterIccValid && !res.icc.valid) {
                    res.edid = readDrmEdidForConnector(connector);
                }
            }

            if (!self) {
                return;
            }
            QMetaObject::invokeMethod(
                self.data(),
                [self, gen, baseReport, hasWaylandCm, wlCmTri, adapterIcc, useKwinConfig, res = std::move(res)]() {
                    if (self) {
                        self->applyWorkerProbeResult(gen, baseReport, hasWaylandCm, wlCmTri, adapterIcc, useKwinConfig, res);
                    }
                },
                Qt::QueuedConnection);
        });
}

void DisplayColorProbe::applyWorkerProbeResult(uint64_t gen,
                                               const DisplayColorReport &baseReport,
                                               bool hasWaylandCm,
                                               const ChromaticityTriangle &wlCmTri,
                                               const ParsedIccProfile &adapterIcc,
                                               bool useKwinConfig,
                                               const FileProbeResult &workerRes) {
    if (gen != m_refreshGen) {
        return;
    }
    m_refreshInFlight = false;

    DisplayColorReport rep = baseReport;
    ParsedIccProfile icc = adapterIcc;

    if (!hasWaylandCm && useKwinConfig) {
        rep.hdrEnabled = workerRes.kwinHdr;
        rep.wcgEnabled = workerRes.kwinWcg;
        const bool kwinUsesIcc = (workerRes.kwinColorSource.compare(QStringLiteral("ICC"), Qt::CaseInsensitive) == 0)
                                 && workerRes.kwinIccExists;
        rep.compositorManagesColor = kwinUsesIcc || workerRes.kwinHdr || workerRes.kwinWcg;
    }

    if (!icc.valid && !workerRes.iccPath.isEmpty()) {
        icc = workerRes.icc;
        rep.iccPath = workerRes.iccPath;
        rep.iccDescription = !icc.description.isEmpty()
                                 ? icc.description
                                 : QFileInfo(workerRes.iccPath).completeBaseName();
    }

    finalizeReport(std::move(rep), hasWaylandCm, wlCmTri, icc, workerRes.edid);
}

void DisplayColorProbe::refresh() {
    const uint64_t gen = ++m_refreshGen;
    cancelPendingColordQuery();
    m_refreshInFlight = false;

    DisplayColorReport rep;
    const bool hasGuiApp = (qobject_cast<QGuiApplication *>(QCoreApplication::instance()) != nullptr);
    const QString platform = hasGuiApp ? QGuiApplication::platformName() : QString();
    const SessionColorGate gate = evaluateSessionColorGate(platform, qEnvironmentVariable("XDG_CURRENT_DESKTOP"));
    rep.waylandSession = gate.waylandSession;

    QString connector = m_activeConnector;
    if (connector.isEmpty() && hasGuiApp && QGuiApplication::primaryScreen()) {
        connector = QGuiApplication::primaryScreen()->name();
    }
    rep.connectorName = connector.isEmpty() ? QStringLiteral("Display") : connector;

    ParsedIccProfile icc;
    ChromaticityTriangle wlCmTri;
    bool hasWaylandCm = false;

    // 1. Primary truth (fast, in-memory): Attached IDisplayAdapter (Wayland wp_color_management_output_v1 OR X11 _ICC_PROFILE)
    if (m_displayAdapter) {
        const DisplayOutputMetrics m = m_displayAdapter->outputMetrics();
        if (!m.connectorName.isEmpty() && m_activeConnector.isEmpty()) {
            rep.connectorName = m.connectorName;
            connector = m.connectorName;
        }
        if (m.waylandColor.valid) {
            hasWaylandCm = true;
            rep.compositorManagesColor = true;
            rep.hdrEnabled = m.waylandColor.hdrCapable;
            rep.wcgEnabled = m.waylandColor.wideColorGamut;
            if (m.waylandColor.maxLuminanceNits > 10.0) {
                rep.maxLuminanceNits = m.waylandColor.maxLuminanceNits;
            }
            ChromaticityTriangle cand{
                m.waylandColor.rx, m.waylandColor.ry,
                m.waylandColor.gx, m.waylandColor.gy,
                m.waylandColor.bx, m.waylandColor.by,
                m.waylandColor.wx, m.waylandColor.wy,
                true
            };
            if (saneTriangle(cand)) {
                wlCmTri = cand;
            } else {
                wlCmTri = triangleForNamedPrimaries(m.waylandColor.primariesName);
            }
        }
        if (!m.iccProfileBytes.isEmpty()) {
            icc = parseIccBytes(m.iccProfileBytes);
            if (icc.valid) {
                rep.iccDescription = !icc.description.isEmpty()
                                         ? icc.description
                                         : (hasWaylandCm ? QStringLiteral("Wayland Compositor ICC")
                                                         : QStringLiteral("X11 _ICC_PROFILE"));
            }
        }
    }

    // If Wayland wp_color_management_output_v1 or X11 _ICC_PROFILE already resolved primaries,
    // finalize immediately on the GUI thread without touching D-Bus or filesystem I/O.
    if ((hasWaylandCm && wlCmTri.valid) || icc.valid) {
        finalizeReport(std::move(rep), hasWaylandCm, wlCmTri, icc, {});
        return;
    }

    // Publish immediate metadata (e.g. connectorName) so synchronous readers see current screen immediately
    // while async colord D-Bus / QThreadPool file reads resolve primaries in the background.
    DisplayColorReport provisional = rep;
    provisional.primaries = kRec709;
    provisional.sourceKind = QStringLiteral("fallback");
    provisional.detectedGamut = classifyGamut(provisional.primaries,
                                              &provisional.srgbCoveragePct,
                                              &provisional.p3CoveragePct,
                                              &provisional.adobeCoveragePct,
                                              &provisional.bt2020CoveragePct);
    provisional.detectedGamutLabel = gamutDisplayLabel(provisional.detectedGamut);
    m_report = std::move(provisional);

    m_refreshInFlight = true;
    if (!hasWaylandCm && gate.useKwinConfig) {
        dispatchWorkerFileProbe(gen, connector, true, {}, rep, hasWaylandCm, wlCmTri, icc);
    } else if (!hasWaylandCm) {
        startAsyncColordQuery(gen, connector, rep, hasWaylandCm, wlCmTri, icc);
    } else {
        dispatchWorkerFileProbe(gen, connector, false, {}, rep, hasWaylandCm, wlCmTri, icc);
    }
}

QString DisplayColorProbe::summaryTag() const {
    const QString g = (m_report.detectedGamut == QLatin1String("display-p3"))
                          ? QStringLiteral("DP3")
                          : (m_report.detectedGamut == QLatin1String("bt.2020")
                                 ? QStringLiteral("BT.2020")
                                 : (m_report.detectedGamut == QLatin1String("adobe")
                                        ? QStringLiteral("AdobeRGB")
                                        : QStringLiteral("sRGB")));
    if (m_report.sourceKind == QLatin1String("wayland_cm_v1")) {
        return QStringLiteral("%1 · CMv1").arg(g);
    }
    if (!m_report.iccPath.isEmpty() || !m_report.iccDescription.isEmpty()) {
        return QStringLiteral("%1 · ICC").arg(g);
    }
    return g;
}

QString DisplayColorProbe::detailLine() const {
    QStringList parts;
    parts << m_report.connectorName;
    if (m_report.detectedGamut == QLatin1String("display-p3")) {
        parts << QStringLiteral("Display P3 (%1%)").arg(qRound(m_report.p3CoveragePct));
    } else if (m_report.detectedGamut == QLatin1String("bt.2020")) {
        parts << QStringLiteral("BT.2020 (%1%)").arg(qRound(m_report.bt2020CoveragePct));
    } else if (m_report.detectedGamut == QLatin1String("adobe")) {
        parts << QStringLiteral("Adobe RGB (%1%)").arg(qRound(m_report.adobeCoveragePct));
    } else {
        parts << QStringLiteral("sRGB (%1%)").arg(qRound(m_report.srgbCoveragePct));
    }
    if (m_report.sourceKind == QLatin1String("wayland_cm_v1")) {
        parts << QStringLiteral("Wayland color-management-v1");
    } else if (!m_report.iccDescription.isEmpty()) {
        parts << QStringLiteral("ICC: %1").arg(m_report.iccDescription);
    } else if (m_report.sourceKind == QLatin1String("edid")) {
        parts << QStringLiteral("硬件 EDID 原色");
    }
    if (m_report.compositorManagesColor) {
        parts << QStringLiteral("合成器色管已启用");
    }
    return parts.join(QStringLiteral(" · "));
}

QVariantMap DisplayColorProbe::telemetry() const {
    return QVariantMap{
        {QStringLiteral("connector"), m_report.connectorName},
        {QStringLiteral("sourceKind"), m_report.sourceKind},
        {QStringLiteral("iccPath"), m_report.iccPath},
        {QStringLiteral("iccDescription"), m_report.iccDescription},
        {QStringLiteral("detectedGamut"), m_report.detectedGamut},
        {QStringLiteral("detectedGamutLabel"), m_report.detectedGamutLabel},
        {QStringLiteral("srgbCoveragePct"), m_report.srgbCoveragePct},
        {QStringLiteral("p3CoveragePct"), m_report.p3CoveragePct},
        {QStringLiteral("adobeCoveragePct"), m_report.adobeCoveragePct},
        {QStringLiteral("bt2020CoveragePct"), m_report.bt2020CoveragePct},
        {QStringLiteral("maxLuminanceNits"), m_report.maxLuminanceNits},
        {QStringLiteral("waylandSession"), m_report.waylandSession},
        {QStringLiteral("compositorManagesColor"), m_report.compositorManagesColor},
        {QStringLiteral("hdrEnabled"), m_report.hdrEnabled},
        {QStringLiteral("wcgEnabled"), m_report.wcgEnabled},
        {QStringLiteral("rx"), m_report.primaries.rx},
        {QStringLiteral("ry"), m_report.primaries.ry},
        {QStringLiteral("gx"), m_report.primaries.gx},
        {QStringLiteral("gy"), m_report.primaries.gy},
        {QStringLiteral("bx"), m_report.primaries.bx},
        {QStringLiteral("by"), m_report.primaries.by},
        {QStringLiteral("wx"), m_report.primaries.wx},
        {QStringLiteral("wy"), m_report.primaries.wy},
    };
}

} // namespace luma
