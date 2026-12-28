#include "ui/RhineArchiveItem.hpp"

#include <QElapsedTimer>
#include <QImage>
#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGVertexColorMaterial>
#include <QTimerEvent>
#include <algorithm>
#include <array>
#include <cmath>

namespace luma {
namespace {

constexpr double kColSpacing = 5.2;
constexpr double kRowSpacing = 0.62;
constexpr double kHalfW = 2.5;
constexpr double kSlabH = 3.7;
constexpr double kHalfT = 0.155;
constexpr double kRestLift = 0.0;
constexpr double kPreviewLift = 0.40;
constexpr double kInspectionLift = 2.85; // Extraction lift ONLY when clicked to inspect/open poker cards
constexpr double kSelectedRestLift = 0.0; // Flush with normal RhineLab cassettes — distinguished cleanly by extracted color!
constexpr double kSavedTicketProudLift = 0.0; // Flush height with matrix; rides waves & loops cyclically with RhineLab!
constexpr int kTicketSlotStride = 5;     // Spacious unique cyclic slot spacing per saved ticket
constexpr double kLaneStaggerSec = 0.130; // Unmistakable 130ms sequential cascade per lane outward from pointer's lane
constexpr double kLaneWaveDurSec = 1.35; // Full ~1.0s sustained multi-segment wave + 0.35s silky settle
constexpr double kHoverTarget = 0.28;
constexpr double kDegToRad = 3.14159265358979323846 / 180.0;

// Decryption timeline constants (src/decryption.ts, accelerated smoothly for crisp interactive UX)
constexpr double kDecryptStart = 34.12;
constexpr double kDecryptEnd = 39.56;
constexpr double kDecryptRate = 9.5; // ~0.57s full diagonal scan + frost clear

struct Rgb {
    double r, g, b;
};

inline Rgb lerpRgb(const Rgb &a, const Rgb &b, double t) {
    const double c = std::clamp(t, 0.0, 1.0);
    return {a.r + (b.r - a.r) * c, a.g + (b.g - a.g) * c, a.b + (b.b - a.b) * c};
}

inline unsigned char toU8(double v) {
    return static_cast<unsigned char>(std::clamp(std::lround(v), 0L, 255L));
}

inline unsigned char alphaU8(double a) {
    return static_cast<unsigned char>(std::clamp(std::lround(a * 255.0), 0L, 255L));
}

inline void pushTri(std::vector<QSGGeometry::ColoredPoint2D> &verts,
                    double x0, double y0, const Rgb &c0, double a0,
                    double x1, double y1, const Rgb &c1, double a1,
                    double x2, double y2, const Rgb &c2, double a2) {
    // QSGVertexColorMaterial expects premultiplied RGBA
    verts.push_back({static_cast<float>(x0), static_cast<float>(y0),
                     toU8(c0.r * a0), toU8(c0.g * a0), toU8(c0.b * a0), alphaU8(a0)});
    verts.push_back({static_cast<float>(x1), static_cast<float>(y1),
                     toU8(c1.r * a1), toU8(c1.g * a1), toU8(c1.b * a1), alphaU8(a1)});
    verts.push_back({static_cast<float>(x2), static_cast<float>(y2),
                     toU8(c2.r * a2), toU8(c2.g * a2), toU8(c2.b * a2), alphaU8(a2)});
}

inline void pushQuad(std::vector<QSGGeometry::ColoredPoint2D> &verts,
                     double x0, double y0, const Rgb &c0, double a0,
                     double x1, double y1, const Rgb &c1, double a1,
                     double x2, double y2, const Rgb &c2, double a2,
                     double x3, double y3, const Rgb &c3, double a3) {
    pushTri(verts, x0, y0, c0, a0, x1, y1, c1, a1, x2, y2, c2, a2);
    pushTri(verts, x0, y0, c0, a0, x2, y2, c2, a2, x3, y3, c3, a3);
}

inline void pushLineQuad(std::vector<QSGGeometry::ColoredPoint2D> &verts,
                         double x0, double y0, double x1, double y1,
                         double halfThick, const Rgb &col, double alpha) {
    const double dx = x1 - x0;
    const double dy = y1 - y0;
    const double len = std::hypot(dx, dy);
    if (len < 1e-4 || alpha <= 0.004) return;
    const double nx = (-dy / len) * halfThick;
    const double ny = (dx / len) * halfThick;
    pushQuad(verts,
             x0 + nx, y0 + ny, col, alpha,
             x1 + nx, y1 + ny, col, alpha,
             x1 - nx, y1 - ny, col, alpha,
             x0 - nx, y0 - ny, col, alpha);
}

inline qint64 cellHash(int row, int lane) {
    return (static_cast<qint64>(lane + 1024) << 32) | static_cast<quint32>(row + 1024);
}

inline bool pointInPoly(double px, double py, const std::array<QPointF, 6> &pts) {
    bool inside = false;
    for (int i = 0, j = 5; i < 6; j = i++) {
        const double xi = pts[i].x(), yi = pts[i].y();
        const double xj = pts[j].x(), yj = pts[j].y();
        const double denom = (yj - yi);
        if ((yi > py) != (yj > py) && px < (xj - xi) * (py - yi) / (std::abs(denom) > 1e-6 ? denom : 1e-6) + xi) {
            inside = !inside;
        }
    }
    return inside;
}

// Monotone cubic Hermite knot sampler (exact port of src/decryption.ts sampleCurve)
double sampleKnots(const std::vector<std::pair<double, double>> &knots, double t) {
    if (t <= knots.front().first) return knots.front().second;
    if (t >= knots.back().first) return knots.back().second;
    auto sec = [&](size_t i) {
        return (knots[i + 1].second - knots[i].second) / (knots[i + 1].first - knots[i].first);
    };
    auto slope = [&](size_t i) {
        if (i == 0 || i == knots.size() - 1) return 0.0;
        const double a = sec(i - 1), b = sec(i);
        if (a * b <= 0.0) return 0.0;
        const double left = knots[i].first - knots[i - 1].first;
        const double right = knots[i + 1].first - knots[i].first;
        const double w1 = 2.0 * right + left;
        const double w2 = right + 2.0 * left;
        return (w1 + w2) / (w1 / a + w2 / b);
    };
    size_t i = 0;
    while (i + 1 < knots.size() && t > knots[i + 1].first) ++i;
    const double span = knots[i + 1].first - knots[i].first;
    const double u = (t - knots[i].first) / span;
    const double u2 = u * u, u3 = u2 * u;
    return (2 * u3 - 3 * u2 + 1) * knots[i].second +
           (u3 - 2 * u2 + u) * span * slope(i) +
           (-2 * u3 + 3 * u2) * knots[i + 1].second +
           (u3 - u2) * span * slope(i + 1);
}

qint64 monoNowNs() {
    static QElapsedTimer timer;
    if (!timer.isValid()) timer.start();
    return timer.nsecsElapsed();
}

} // namespace

double RhineArchiveItem::smooth5(double t) {
    const double x = std::clamp(t, 0.0, 1.0);
    return x * x * x * (10.0 + x * (-15.0 + 6.0 * x));
}

double RhineArchiveItem::smooth3(double t) {
    const double x = std::clamp(t, 0.0, 1.0);
    return x * x * (3.0 - 2.0 * x);
}

double RhineArchiveItem::bell(double x, double width) {
    const double z = x / width;
    return std::exp(-0.5 * z * z);
}

// Exact port of src/motion.ts archiveWave()
double RhineArchiveItem::archiveWave(double row, double lane, double scanT) {
    const double t = scanT - 22.0;
    if (t <= 0.0 || t >= 4.35) return 0.0;
    const double phase = row + lane * 0.65;
    const double enter = smooth5(t / 0.32);
    const double first = 3.0 + t * 19.0;
    const double returning = 32.0 - (t - 2.3) * 24.0;
    auto packet = [](double d) {
        return 2.05 * bell(d, 3.8) - 0.50 * bell(d - 6.0, 3.5);
    };
    return enter * (packet(phase - first) * (1.0 - smooth5((t - 2.15) / 0.65)) +
                    packet(phase - returning) * smooth5((t - 2.17) / 0.32) * (1.0 - smooth5((t - 3.5) / 0.85)));
}

// Exact port of src/motion.ts baselineSelectionWave()
double RhineArchiveItem::baselineSelectionWave(double distance, double age) {
    if (age < 0.0 || age > 3.2) return 0.0;
    return 0.78 * smooth5(age / 0.2) * std::exp(-age * 1.15) *
           std::cos((distance - age * 8.0) * 0.58) * bell(distance - age * 8.0, 3.4);
}

// Exact port of src/motion.ts idleWave()
double RhineArchiveItem::idleWave(double row, double lane, double t) {
    constexpr double kTwoPi = 6.28318530717958647692;
    return 0.075 * std::sin((t * kTwoPi) / 8.0 + row * 0.3 - lane * 0.45) +
           0.027 * std::sin((t * kTwoPi) / 13.0 - row * 0.17 + lane * 0.3);
}

void RhineArchiveItem::damp(Spring &s, double target, double rate, double dt) {
    const double delta = s.value - target;
    const double impulse = s.velocity + rate * delta;
    const double decay = std::exp(-rate * dt);
    s.value = target + (delta + impulse * dt) * decay;
    s.velocity = (s.velocity - rate * impulse * dt) * decay;
}

void RhineArchiveItem::AxisMomentum::step(double dt, bool coasting) {
    constexpr double kFriction = 2.4;
    if (coasting) {
        const double decay = std::exp(-kFriction * dt);
        value += (velocity * (1.0 - decay)) / kFriction;
        velocity *= decay;
        if (std::abs(velocity) < 0.6) {
            target = std::round(value + velocity / kFriction);
            phase = 2;
        }
    } else if (phase == 2) {
        constexpr double kRate = 10.0;
        const double delta = value - target;
        const double impulse = velocity + kRate * delta;
        const double decay = std::exp(-kRate * dt);
        value = target + (delta + impulse * dt) * decay;
        velocity = (velocity - kRate * impulse * dt) * decay;
        if (std::abs(value - target) < 0.0005 && std::abs(velocity) < 0.005) {
            value = target;
            velocity = 0.0;
            phase = 0;
        }
    }
}

QMatrix4x4 RhineArchiveItem::computeHomography(const QPointF &tl, const QPointF &tr,
                                               const QPointF &br, const QPointF &bl,
                                               double srcW, double srcH) {
    const double x0 = tl.x(), y0 = tl.y();
    const double x1 = tr.x(), y1 = tr.y();
    const double x2 = br.x(), y2 = br.y();
    const double x3 = bl.x(), y3 = bl.y();
    const double dx1 = x1 - x2, dy1 = y1 - y2;
    const double dx2 = x3 - x2, dy2 = y3 - y2;
    const double sx = x0 - x1 + x2 - x3;
    const double sy = y0 - y1 + y2 - y3;
    const double det = dx1 * dy2 - dx2 * dy1;
    if (std::abs(det) < 1e-6 || srcW < 1.0 || srcH < 1.0) {
        return QMatrix4x4();
    }
    const double g = (sx * dy2 - sy * dx2) / det;
    const double h = (dx1 * sy - dy1 * sx) / det;
    const double a = x1 - x0 + g * x1;
    const double b = x3 - x0 + h * x3;
    const double c = x0;
    const double d = y1 - y0 + g * y1;
    const double e = y3 - y0 + h * y3;
    const double f = y0;

    QMatrix4x4 m;
    m.setRow(0, QVector4D(static_cast<float>(a / srcW), static_cast<float>(b / srcH), 0.0f, static_cast<float>(c)));
    m.setRow(1, QVector4D(static_cast<float>(d / srcW), static_cast<float>(e / srcH), 0.0f, static_cast<float>(f)));
    m.setRow(2, QVector4D(0.0f, 0.0f, 1.0f, 0.0f));
    m.setRow(3, QVector4D(static_cast<float>(g / srcW), static_cast<float>(h / srcH), 0.0f, 1.0f));
    return m;
}

RhineArchiveItem::ProjPt RhineArchiveItem::CameraBasis::project(double wx, double wy, double wz) const {
    const double dx = wx - pos.x;
    const double dy = wy - pos.y;
    const double dz = wz - pos.z;
    const double depth = dx * fwd.x + dy * fwd.y + dz * fwd.z;
    const double sx = dx * right.x + dy * right.y + dz * right.z;
    const double sy = dx * up.x + dy * up.y + dz * up.z;
    const double inv = focalY / std::max(5.0, depth);
    return {cx + sx * inv, cy - sy * inv, depth};
}

RhineArchiveItem::CameraBasis RhineArchiveItem::buildCamera(double width, double height) const {
    // Exact RhineLabUI telephoto camera (src/scene.ts:329-331 + 1772-1773 pointer parallax)
    CameraBasis cam;
    cam.pos = {-62.26 + m_pointerX.value * 0.24, 35.98 - m_pointerY.value * 0.24, 43.28};
    const Vec3 tgt = {1.55, 1.40, 0.75};
    double fx = tgt.x - cam.pos.x, fy = tgt.y - cam.pos.y, fz = tgt.z - cam.pos.z;
    const double flen = std::sqrt(fx * fx + fy * fy + fz * fz);
    cam.fwd = {fx / flen, fy / flen, fz / flen};
    double rx = -cam.fwd.z, rz = cam.fwd.x;
    const double rlen = std::sqrt(rx * rx + rz * rz);
    cam.right = {rx / rlen, 0.0, rz / rlen};
    cam.up = {
        cam.right.y * cam.fwd.z - cam.right.z * cam.fwd.y,
        cam.right.z * cam.fwd.x - cam.right.x * cam.fwd.z,
        cam.right.x * cam.fwd.y - cam.right.y * cam.fwd.x
    };
    if (m_previewLift > 0.0) {
        // Cinema home framing: centered museum-grade telephoto over the undulating rack.
        cam.pos = {-62.26 + m_pointerX.value * 0.24, 36.8 - m_pointerY.value * 0.24, 43.28};
        const Vec3 t2 = {0.8, 1.8, 0.2};
        fx = t2.x - cam.pos.x; fy = t2.y - cam.pos.y; fz = t2.z - cam.pos.z;
        const double fl2 = std::sqrt(fx * fx + fy * fy + fz * fz);
        cam.fwd = {fx / fl2, fy / fl2, fz / fl2};
        double rx2 = -cam.fwd.z, rz2 = cam.fwd.x;
        const double rl2 = std::sqrt(rx2 * rx2 + rz2 * rz2);
        cam.right = {rx2 / rl2, 0.0, rz2 / rl2};
        cam.up = {
            cam.right.y * cam.fwd.z - cam.right.z * cam.fwd.y,
            cam.right.z * cam.fwd.x - cam.right.x * cam.fwd.z,
            cam.right.x * cam.fwd.y - cam.right.y * cam.fwd.x
        };
        const double fov2 = 6.2 * kDegToRad;
        cam.focalY = (height * 0.5) / std::tan(fov2 * 0.5);
        cam.cx = width * 0.50;
        cam.cy = height * 0.545;
        return cam;
    }
    const double fovRad = 7.4 * kDegToRad;
    cam.focalY = (height * 0.5) / std::tan(fovRad * 0.5);
    cam.cx = width * 0.44;
    cam.cy = height * 0.53;
    return cam;
}

RhineArchiveItem::RhineArchiveItem(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents, true);
    m_lift.value = kSelectedRestLift;
    snapAllLaneRails(0.0);
    m_laneWaveStart.fill(-10.0);
    m_laneWaveAmp.fill(0.0);
    m_laneWavePhase.fill(0.0);
    m_laneWaveDir.fill(1.0);
    m_laneHoverGain.fill(0.0);
    m_lastTickNs = monoNowNs();
}

void RhineArchiveItem::setDarkTheme(bool dark) {
    if (!m_themeInitialized) {
        m_themeInitialized = true;
        m_darkTarget = dark;
        m_themeBgFrom = dark ? 1.0 : 0.0;
        m_themeBlend = dark ? 1.0 : 0.0;
        m_themeStart = m_clock - 10.0;
        emit darkThemeChanged();
        emit themeBlendChanged();
        update();
        return;
    }
    if (m_darkTarget == dark) return;
    m_themeBgFrom = m_themeBlend;
    m_themeFrom = m_themeLatest;
    m_darkTarget = dark;
    m_themeOriginRow = m_selectedIndex;
    m_themeOriginLane = m_columnGroup;
    if (m_reducedMotion) {
        m_themeBgFrom = dark ? 1.0 : 0.0;
        m_themeBlend = m_themeBgFrom;
        m_themeStart = m_clock - 10.0;
        m_themeFrom.clear();
        emit themeBlendChanged();
    } else {
        m_themeStart = m_clock;
        startLoopIfNeeded();
    }
    emit darkThemeChanged();
    rebuildSceneGeometry();
    update();
}

void RhineArchiveItem::setTicketCount(int count) {
    count = std::max(0, count);
    if (m_ticketCount == count) return;
    const int prev = m_ticketCount;
    m_ticketCount = count;
    if (m_selectedIndex >= count && count > 0) m_selectedIndex = count - 1;
    if (prev == 0 && count > 0) {
        m_lift.value = kRestLift;
        m_lift.velocity = 0.0;
        const double slotR = static_cast<double>(nearestSlotRowForTicket(m_selectedIndex, m_ticketCount, m_laneRails[3].value));
        m_rail = {slotR, 0.0};
        m_shoulder = {slotR, 0.0};
        m_laneRails[3] = {slotR, 0.0};
        m_laneRailTarget[3] = slotR;
        m_laneRailPendingTarget[3] = slotR;
    }
    emit ticketCountChanged();
    startLoopIfNeeded();
    rebuildSceneGeometry();
    update();
}

int RhineArchiveItem::ticketLoopPeriod(int ticketCount) {
    // Generated lane span is rowRel in [-16, +22] (38 rows max separation).
    // Period >= 40 mathematically guarantees AT MOST ONE copy of any ticket is ever
    // on screen simultaneously, while seamlessly re-entering the far edge as it glides off!
    if (ticketCount <= 0) return 40;
    return std::max(40, ticketCount * kTicketSlotStride);
}

int RhineArchiveItem::ticketSlotRow(int ticketIdx) {
    return -ticketIdx * kTicketSlotStride;
}

int RhineArchiveItem::rowToTicketIdx(int absRow, int ticketCount) {
    if (ticketCount <= 0) return -1;
    const int period = ticketLoopPeriod(ticketCount);
    const int neg = ((-absRow) % period + period) % period;
    if (neg % kTicketSlotStride != 0) return -1;
    const int idx = neg / kTicketSlotStride;
    return (idx >= 0 && idx < ticketCount) ? idx : -1;
}

int RhineArchiveItem::nearestSlotRowForTicket(int ticketIdx, int ticketCount, double refRow) {
    if (ticketCount <= 0) return 0;
    ticketIdx = std::clamp(ticketIdx, 0, ticketCount - 1);
    const int period = ticketLoopPeriod(ticketCount);
    const int base = -ticketIdx * kTicketSlotStride;
    const int k = static_cast<int>(std::llround((refRow - static_cast<double>(base)) / static_cast<double>(period)));
    return base + k * period;
}

void RhineArchiveItem::scheduleStaggeredLaneRails(double targetRow, int originLane) {
    originLane = std::clamp(originLane, -3, 4);
    for (int li = 0; li < 8; ++li) {
        const int laneRel = li - 3;
        const double delay = std::abs(laneRel - originLane) * kLaneStaggerSec;
        m_laneRailPendingTarget[static_cast<size_t>(li)] = targetRow;
        m_laneRailActivateAt[static_cast<size_t>(li)] = m_clock + delay;
        if (delay <= 0.001) {
            m_laneRailTarget[static_cast<size_t>(li)] = targetRow;
        }
    }
}

void RhineArchiveItem::snapAllLaneRails(double row) {
    for (int li = 0; li < 8; ++li) {
        m_laneRails[static_cast<size_t>(li)] = {row, 0.0};
        m_laneRailTarget[static_cast<size_t>(li)] = row;
        m_laneRailPendingTarget[static_cast<size_t>(li)] = row;
        m_laneRailActivateAt[static_cast<size_t>(li)] = m_clock - 1.0;
    }
}

void RhineArchiveItem::setSelectedIndex(int idx) {
    idx = (m_ticketCount > 0) ? std::clamp(idx, 0, m_ticketCount - 1) : 0;
    if (m_selectedIndex == idx) return;
    m_selectedIndex = idx;
    m_lastInteraction = m_clock;
    const double targetRow = static_cast<double>(nearestSlotRowForTicket(idx, m_ticketCount, m_laneRails[3].value));
    if (m_reducedMotion) {
        m_shoulder.value = targetRow; m_shoulder.velocity = 0.0;
        m_rail.value = targetRow; m_rail.velocity = 0.0;
        snapAllLaneRails(targetRow);
        m_lift.value = kRestLift;
        m_lift.velocity = 0.0;
    } else {
        // Glide lane 0 smoothly to the nearest cyclic copy of this ticket while staying flush with the matrix
        const int originLane = m_hasHoverSlab ? std::clamp(m_hoverLane, -3, 4) : 0;
        const double delay0 = std::abs(0 - originLane) * kLaneStaggerSec;
        m_laneRailPendingTarget[3] = targetRow;
        m_laneRailActivateAt[3] = m_clock + delay0;
        if (delay0 <= 0.001) m_laneRailTarget[3] = targetRow;
        const double curAge0 = m_clock - m_laneWaveStart[3];
        if (curAge0 <= 0.0 || curAge0 >= kLaneWaveDurSec) {
            m_laneWaveStart[3] = m_clock + delay0;
        } else if (curAge0 >= 0.16) {
            m_laneWaveStart[3] = m_clock - 0.16;
        }
        m_laneWaveAmp[3] = std::max(m_laneWaveAmp[3], 0.92);
        startLoopIfNeeded();
    }
    emit selectedIndexChanged();
    rebuildSceneGeometry();
    update();
}

void RhineArchiveItem::setColumnGroup(int col) {
    col = std::max(0, col);
    if (m_columnGroup == col) return;
    m_columnGroup = col;
    m_lastInteraction = m_clock;
    if (m_reducedMotion) {
        m_laneFocus.value = col; m_laneFocus.velocity = 0.0;
        m_columnTrack.value = col; m_columnTrack.velocity = 0.0;
    } else {
        startLoopIfNeeded();
    }
    emit columnGroupChanged();
    rebuildSceneGeometry();
    update();
}

void RhineArchiveItem::setActiveBarcode(const QVariantList &bc) {
    if (m_activeBarcode == bc) return;
    m_activeBarcode = bc;
    m_barcodeColors.clear();
    m_barcodeColors.reserve(static_cast<size_t>(std::min(24, static_cast<int>(bc.size()))));
    const int total = static_cast<int>(bc.size());
    const int slices = std::min(24, total);
    for (int i = 0; i < slices; ++i) {
        const QColor c(bc.at((i * total) / std::max(1, slices)).toString());
        if (c.isValid()) m_barcodeColors.push_back(c);
    }
    emit activeBarcodeChanged();
    rebuildSceneGeometry();
    update();
}

void RhineArchiveItem::setTicketColors(const QVariantList &cols) {
    if (m_ticketColors == cols) return;
    m_ticketColors = cols;
    m_ticketPalette.clear();
    m_ticketPalette.reserve(static_cast<size_t>(cols.size()));
    for (const QVariant &v : cols) {
        const QColor c(v.toString());
        m_ticketPalette.push_back(c);
    }
    emit ticketColorsChanged();
    rebuildSceneGeometry();
    update();
}

void RhineArchiveItem::setReducedMotion(bool rm) {
    if (m_reducedMotion == rm) return;
    m_reducedMotion = rm;
    if (rm) {
        m_waves.clear();
        m_scanTime = 100.0;
        m_scanBlend = 0.0;
        m_idleGain = 0.0;
        m_pointerX = {0.0, 0.0};
        m_pointerY = {0.0, 0.0};
        const double slotR = static_cast<double>(ticketSlotRow(m_selectedIndex));
        m_shoulder = {slotR, 0.0};
        m_rail = {slotR, 0.0};
        snapAllLaneRails(slotR);
        m_laneFocus = {static_cast<double>(m_columnGroup), 0.0};
        m_columnTrack = {static_cast<double>(m_columnGroup), 0.0};
        m_lift = {m_ticketCount > 0 ? kSelectedRestLift : 0.0, 0.0};
        m_laneScrollWaves.clear();
        m_laneWaveStart.fill(-10.0);
        m_laneWaveAmp.fill(0.0);
        m_laneHoverGain.fill(0.0);
        m_themeBlend = m_darkTarget ? 1.0 : 0.0;
        m_themeStart = m_clock - 10.0;
        emit themeBlendChanged();
        stopLoop();
        rebuildSceneGeometry();
        update();
    } else {
        startLoopIfNeeded();
    }
    emit reducedMotionChanged();
}

void RhineArchiveItem::setAnimEnabled(bool en) {
    if (m_animEnabled == en) return;
    m_animEnabled = en;
    if (en) {
        m_lastTickNs = monoNowNs();
        rebuildSceneGeometry();
        startLoopIfNeeded();
        update();
    } else {
        stopLoop();
    }
    emit animEnabledChanged();
}

void RhineArchiveItem::setPreviewLift(qreal v) {
    v = std::clamp(v, 0.0, 4.0);
    if (std::abs(m_previewLift - v) < 1e-6) return;
    m_previewLift = v;
    if (v > 0.0 && !m_extracting && m_ticketCount > 0) {
        m_lift.value = std::max(m_lift.value, v);
        m_lift.velocity = 0.0;
    }
    rebuildSceneGeometry();
    startLoopIfNeeded();
    update();
    emit previewLiftChanged();
}

void RhineArchiveItem::triggerEntranceWave() {
    if (m_reducedMotion || !m_animEnabled) return;
    m_scanTime = 22.0;
    m_scanBlend = 1.0;
    m_lastInteraction = m_clock;
    m_idleGain = 0.0;
    m_lift.value = 0.0;
    m_lift.velocity = 0.0;
    startLoopIfNeeded();
}

void RhineArchiveItem::receiveIncomingTicket() {
    m_lastInteraction = m_clock;
    m_selectedIndex = 0;
    const double slotR = static_cast<double>(nearestSlotRowForTicket(0, std::max(1, m_ticketCount), m_laneRails[3].value));
    if (m_reducedMotion) {
        forceSnap(0, m_columnGroup);
        return;
    }
    m_waves.push_back({slotR, 0.0, m_clock, 1.38, 0.0});
    if (m_waves.size() > 6) m_waves.erase(m_waves.begin());
    m_lift.value = 0.0;
    m_lift.velocity = 0.0;
    m_shoulder.value = slotR;
    m_rail.value = slotR;
    scheduleStaggeredLaneRails(slotR, 0);
    emit selectedIndexChanged();
    startLoopIfNeeded();
    rebuildSceneGeometry();
    update();
}

void RhineArchiveItem::impulseScrollWave(qreal deltaRows, int directionHint) {
    m_lastInteraction = m_clock;
    if (m_reducedMotion) return;
    const double dir = (directionHint != 0) ? (directionHint > 0 ? 1.0 : -1.0)
                                            : (deltaRows >= 0.0 ? 1.0 : -1.0);
    // Pointer's lane glides FIRST (~1.0s smooth 5-row travel + pointer undulation),
    // then sibling lanes cascade sequentially (115ms stagger) in ALTERNATING DIRECTIONS with full-lane multi-segment waves!
    const int originLane = m_hasHoverSlab ? std::clamp(m_hoverLane, -3, 4) : 0;
    const double originRow = m_hasHoverSlab
                                 ? static_cast<double>(m_hoverAbsRow)
                                 : static_cast<double>(nearestSlotRowForTicket(m_selectedIndex, std::max(1, m_ticketCount), m_laneRails[3].value));
    if (m_laneScrollWaves.size() >= 8) m_laneScrollWaves.erase(m_laneScrollWaves.begin());
    LaneScrollWave sw;
    sw.originLane = originLane;
    sw.originRow = originRow;
    sw.startTime = m_clock;
    sw.dir = dir;
    sw.strength = std::clamp(0.88 + std::abs(deltaRows) * 0.24, 0.88, 1.25);
    sw.glideRows = std::clamp(4.8 + std::abs(deltaRows) * 1.4, 4.8, 7.5);
    m_laneScrollWaves.push_back(sw);
    startLoopIfNeeded();
}

QVariantMap RhineArchiveItem::activeSlotScreenPos() const {
    const double cx = m_activeSlotCenter.x() > 1.0 ? m_activeSlotCenter.x() : (width() * 0.36);
    const double cy = m_activeSlotCenter.y() > 1.0 ? m_activeSlotCenter.y() : (height() * 0.40);
    return {
        {QStringLiteral("x"), cx},
        {QStringLiteral("y"), cy},
        {QStringLiteral("w"), m_activeSlotW},
        {QStringLiteral("h"), m_activeSlotH}
    };
}

void RhineArchiveItem::emitSelectionRipple(int targetRow, int targetLane) {
    m_lastInteraction = m_clock;
    if (m_reducedMotion) {
        forceSnap(targetRow, targetLane);
        return;
    }
    if (m_waves.size() >= 6) {
        m_waves.erase(m_waves.begin());
    }
    const double rippleRow = static_cast<double>(nearestSlotRowForTicket(targetRow, std::max(1, m_ticketCount), m_laneRails[3].value));
    m_waves.push_back({rippleRow, static_cast<double>(targetLane), m_clock, 1.05, 0.0});
    m_lift.value = std::min(m_lift.value, kSavedTicketProudLift);
    startLoopIfNeeded();
}

void RhineArchiveItem::forceSnap(int idx, int col) {
    m_selectedIndex = (m_ticketCount > 0) ? std::clamp(idx, 0, m_ticketCount - 1) : 0;
    m_columnGroup = std::max(0, col);
    const double slotR = static_cast<double>(ticketSlotRow(m_selectedIndex));
    m_shoulder = {slotR, 0.0};
    m_rail = {slotR, 0.0};
    snapAllLaneRails(slotR);
    m_laneFocus = {static_cast<double>(m_columnGroup), 0.0};
    m_columnTrack = {static_cast<double>(m_columnGroup), 0.0};
    m_lift = {m_ticketCount > 0 ? kSelectedRestLift : 0.0, 0.0};
    m_momentumActive = false;
    m_waves.clear();
    m_laneScrollWaves.clear();
    rebuildSceneGeometry();
    update();
}

void RhineArchiveItem::setPointerNormalized(qreal nx, qreal ny) {
    if (m_reducedMotion) return;
    // Special exit signal: (-99, -99) means cursor left the view cleanly
    if (nx < -10.0 || ny < -10.0) {
        m_pointerInside = false;
        m_hasHoverSlab = false;
        m_targetPointerX = 0.0;
        m_targetPointerY = 0.0;
        if (m_hoveredIndex != -1) {
            m_hoveredIndex = -1;
            emit hoveredIndexChanged();
        }
        startLoopIfNeeded();
        return;
    }

    const double cx = std::clamp(static_cast<double>(nx), -0.5, 0.5);
    const double cy = std::clamp(static_cast<double>(ny), -0.5, 0.5);
    m_pointerInside = true;
    m_targetPointerX = cx;
    m_targetPointerY = cy;
    m_lastPointerScreenX = (cx + 0.5) * width();
    m_lastPointerScreenY = (cy + 0.5) * height();

    m_lastInteraction = m_clock;
    if (!m_dragging && !m_momentumActive && !m_extracting) {
        syncHoverFromPointer();
    }
    startLoopIfNeeded();
}

void RhineArchiveItem::syncHoverFromPointer() {
    if (m_lastPointerScreenX < 0 || m_lastPointerScreenY < 0) return;
    // Exact front-to-back projected polygon pick across ALL 8x39 slabs — ZERO ray-plane seam error!
    int foundTicket = -1;
    bool foundAny = false;
    int foundLane = 0;
    int foundRow = 0;
    for (int i = static_cast<int>(m_hitPolys.size()) - 1; i >= 0; --i) {
        const auto &hp = m_hitPolys[i];
        if (pointInPoly(m_lastPointerScreenX, m_lastPointerScreenY, hp.pts)) {
            foundAny = true;
            foundLane = hp.laneRel;
            foundRow = hp.absRow;
            foundTicket = hp.ticketIdx;
            break;
        }
    }

    if (foundAny) {
        const int clampedLane = std::clamp(foundLane, -3, 4);
        const size_t li = static_cast<size_t>(clampedLane + 3);
        if (m_laneHoverGain[li] < 0.04) {
            // Freshly entering a flat lane -> anchor its row spring directly under the cursor so it blooms straight up!
            m_laneHoverRow[li] = {static_cast<double>(foundRow), 0.0};
        }
        m_hasHoverSlab = true;
        m_hoverLane = clampedLane;
        m_hoverAbsRow = foundRow;
    } else {
        m_hasHoverSlab = false;
    }

    if (foundTicket != m_hoveredIndex) {
        m_hoveredIndex = foundTicket;
        if (foundTicket >= 0 && !m_hoverLifts.contains(foundTicket)) m_hoverLifts.insert(foundTicket, 0.0);
        emit hoveredIndexChanged();
        startLoopIfNeeded();
    }
}

int RhineArchiveItem::hitTestTicket(qreal x, qreal y) const {
    for (int i = static_cast<int>(m_hitPolys.size()) - 1; i >= 0; --i) {
        if (m_hitPolys[i].ticketIdx >= 0 && pointInPoly(x, y, m_hitPolys[i].pts)) {
            return m_hitPolys[i].ticketIdx;
        }
    }
    return -1;
}

void RhineArchiveItem::beginPlaneDrag(qreal x, qreal y, qreal timeMs) {
    m_dragging = true;
    m_dragMoved = false;
    m_momentumActive = false;
    m_dragStartX = m_dragPrevX = x;
    m_dragStartY = m_dragPrevY = y;
    m_dragStartLaneCells = m_columnTrack.value;
    m_dragStartRowCells = m_rail.value;
    m_dragOriginLane = m_hasHoverSlab ? std::clamp(m_hoverLane, -3, 4) : 0;
    m_lastDragRowIdx = m_selectedIndex;
    m_lastDragColIdx = m_columnGroup;
    m_columnTrack.velocity = 0.0;
    m_rail.velocity = 0.0;
    m_dragSamples.clear();
    m_dragSamples.push_back({0.0, 0.0, timeMs});
    m_dragLastMotionMs = -1e9;
    m_dragDirX = m_dragDirY = 0.0;
    m_lastInteraction = m_clock;
    if (m_hoveredIndex != -1) {
        m_hoveredIndex = -1;
        emit hoveredIndexChanged();
    }

    // Exact 2x2 inverse projection matrix (src/archive-drag.ts)
    const CameraBasis cam = buildCamera(std::max(1.0, width()), std::max(1.0, height()));
    const ProjPt o = cam.project(0.0, 0.0, 0.0);
    const ProjPt pLane = cam.project(kColSpacing, 0.0, 0.0);
    const ProjPt pRow = cam.project(0.0, 0.0, kRowSpacing);
    const double lx = pLane.x - o.x, ly = pLane.y - o.y;
    const double rx = pRow.x - o.x, ry = pRow.y - o.y;
    const double det = lx * ry - rx * ly;
    const double area = std::hypot(lx, ly) * std::hypot(rx, ry);
    m_dragInvValid = (std::isfinite(area) && area > 0.0 && std::abs(det) > area * 0.001);
    if (m_dragInvValid) {
        m_dragInvLX = ry / det;  m_dragInvLY = -rx / det;
        m_dragInvRX = -ly / det; m_dragInvRY = lx / det;
    }
    emit draggingChanged();
}

void RhineArchiveItem::updateDragSelection(double laneCells, double rowCells) {
    if (m_ticketCount <= 0) return;
    const int period = ticketLoopPeriod(m_ticketCount);
    const int nearestRow = static_cast<int>(std::llround(rowCells));
    int bestTicket = m_selectedIndex;
    int bestDist = 1000000;
    for (int t = 0; t < m_ticketCount; ++t) {
        const int sr = nearestSlotRowForTicket(t, m_ticketCount, rowCells);
        const int d = std::abs(sr - nearestRow);
        if (d < bestDist) {
            bestDist = d;
            bestTicket = t;
        }
    }
    Q_UNUSED(period);
    const int nextCol = std::clamp(static_cast<int>(std::llround(laneCells)), 0, 3);
    if (bestTicket != m_lastDragRowIdx || nextCol != m_lastDragColIdx) {
        m_lastDragRowIdx = bestTicket;
        m_lastDragColIdx = nextCol;
        emit draggedSelectionStep(bestTicket, nextCol);
    }
}

QVariantMap RhineArchiveItem::updatePlaneDrag(qreal x, qreal y, qreal timeMs) {
    QVariantMap out;
    if (!m_dragging || !m_dragInvValid) return out;
    const double dx = x - m_dragStartX;
    const double dy = y - m_dragStartY;
    if (std::hypot(dx, dy) > 7.0) m_dragMoved = true;

    const double laneVal = dx * m_dragInvLX + dy * m_dragInvLY;
    const double rowVal = dx * m_dragInvRX + dy * m_dragInvRY;

    const double mdx = x - m_dragPrevX, mdy = y - m_dragPrevY;
    if (std::hypot(mdx, mdy) > 1e-6) {
        m_dragLastMotionMs = timeMs;
        if (mdx * m_dragDirX + mdy * m_dragDirY < 0.0 && !m_dragSamples.empty()) {
            const DragSample keep = m_dragSamples.back();
            m_dragSamples.clear();
            m_dragSamples.push_back(keep);
        }
        m_dragDirX = mdx; m_dragDirY = mdy;
    }
    m_dragPrevX = x; m_dragPrevY = y;

    if (!m_dragSamples.empty() && std::abs(m_dragSamples.back().timeMs - timeMs) < 0.5) {
        m_dragSamples.back() = {laneVal, rowVal, timeMs};
    } else {
        m_dragSamples.push_back({laneVal, rowVal, timeMs});
    }
    while (m_dragSamples.size() > 32 || (!m_dragSamples.empty() && (timeMs - m_dragSamples.front().timeMs) > 120.0)) {
        m_dragSamples.erase(m_dragSamples.begin());
    }

    // Free infinite cyclic scrolling along the archive plane (ZERO hard end-stop clamp!)
    const double rawRow = m_dragStartRowCells - rowVal;
    double rawLane = m_dragStartLaneCells - laneVal;
    rawLane = std::clamp(rawLane, -0.4, 3.4);

    m_rail.value = rawRow;
    m_shoulder.value = rawRow;
    // Lead lane tracks pointer 1:1 immediately; sibling lanes follow with staggered 55ms architectural phase lag!
    const size_t leadIdx = static_cast<size_t>(std::clamp(m_dragOriginLane, -3, 4) + 3);
    m_laneRails[leadIdx] = {rawRow, 0.0};
    m_laneRailTarget[leadIdx] = rawRow;
    m_laneRailPendingTarget[leadIdx] = rawRow;
    m_laneRailActivateAt[leadIdx] = m_clock;
    for (int li = 0; li < 8; ++li) {
        if (static_cast<size_t>(li) == leadIdx) continue;
        const int laneRel = li - 3;
        const double delay = std::abs(laneRel - m_dragOriginLane) * kLaneStaggerSec;
        m_laneRailPendingTarget[static_cast<size_t>(li)] = rawRow;
        if (m_laneRailActivateAt[static_cast<size_t>(li)] < m_clock - 0.12) {
            m_laneRailActivateAt[static_cast<size_t>(li)] = m_clock + delay;
        }
    }
    m_columnTrack.value = rawLane;
    m_laneFocus.value = rawLane;
    m_lastInteraction = m_clock;
    startLoopIfNeeded();

    updateDragSelection(rawLane, rawRow);
    rebuildSceneGeometry();
    update();
    out.insert(QStringLiteral("moved"), m_dragMoved);
    out.insert(QStringLiteral("row"), rawRow);
    out.insert(QStringLiteral("lane"), rawLane);
    return out;
}

void RhineArchiveItem::endPlaneDrag(qreal timeMs, bool withMomentum) {
    if (!m_dragging) return;
    m_dragging = false;
    emit draggingChanged();

    double velLane = 0.0, velRow = 0.0;
    if (withMomentum && !m_reducedMotion && m_dragSamples.size() >= 2 && (timeMs - m_dragLastMotionMs) <= 95.0) {
        const auto &first = m_dragSamples.front();
        const auto &last = m_dragSamples.back();
        const double spanMs = last.timeMs - first.timeMs;
        if (spanMs >= 8.0) {
            const double scale = 1000.0 / spanMs;
            velLane = std::clamp(-(last.lane - first.lane) * scale, -8.0, 8.0);
            velRow = std::clamp(-(last.row - first.row) * scale, -28.0, 28.0);
        }
    }

    const double snapRow = std::round(m_rail.value);
    m_momLane = {m_columnTrack.value, velLane, std::clamp(std::round(m_columnTrack.value), 0.0, 3.0),
                 std::abs(velLane) >= 0.75 ? 1 : 2};
    m_momRow = {m_rail.value, velRow, snapRow,
                std::abs(velRow) >= 0.75 ? 1 : 2};
    m_momentumActive = (m_momLane.phase != 0 || m_momRow.phase != 0);
    if (m_reducedMotion) {
        m_momentumActive = false;
        updateDragSelection(std::clamp(std::round(m_columnTrack.value), 0.0, 3.0), snapRow);
        forceSnap(m_lastDragRowIdx, m_lastDragColIdx);
        return;
    }
    startLoopIfNeeded();
}

void RhineArchiveItem::cancelMomentum() {
    m_momentumActive = false;
}

void RhineArchiveItem::startExtraction(int ticketIdx) {
    if (m_ticketCount <= 0) return;
    ticketIdx = std::clamp(ticketIdx, 0, m_ticketCount - 1);
    const int targetAbsRow = nearestSlotRowForTicket(ticketIdx, m_ticketCount, m_laneRails[3].value);
    m_extractAbsRow = targetAbsRow;
    if (ticketIdx != m_selectedIndex) {
        m_selectedIndex = ticketIdx;
        emit selectedIndexChanged();
    }
    // Smoothly center the exact clicked cyclic copy of this ticket while extracting it!
    m_laneRailPendingTarget[3] = static_cast<double>(targetAbsRow);
    m_laneRailTarget[3] = static_cast<double>(targetAbsRow);
    m_laneRailActivateAt[3] = m_clock;
    m_extractTicketIdx = ticketIdx;
    m_extractFired = false;
    m_lastInteraction = m_clock;
    if (m_reducedMotion) {
        m_extracting = true;
        m_extractElapsed = (kDecryptEnd - kDecryptStart) / kDecryptRate;
        m_decClarity = 1.0;
        m_decMarkers = 0.0;
        m_decPoint = 0.0;
        m_decA0 = m_decA1 = m_decB0 = m_decB1 = 0.0;
        m_decPhase = QStringLiteral("clear");
        m_lift = {kInspectionLift, 0.0};
        emit extractingChanged();
        emit decryptStateChanged();
        m_extractFired = true;
        emit extractionCompleted(ticketIdx);
        return;
    }
    if (!m_extracting) {
        m_extracting = true;
        m_extractElapsed = 0.0;
        emit extractingChanged();
    } else {
        m_extractElapsed = std::min(m_extractElapsed, 0.05);
    }
    startLoopIfNeeded();
}

void RhineArchiveItem::cancelExtraction() {
    if (!m_extracting && m_decClarity < 0.001) return;
    m_extracting = false;
    m_extractFired = false;
    m_decMarkers = 0.0;
    m_decPoint = 0.0;
    m_decA0 = m_decA1 = m_decB0 = m_decB1 = 0.0;
    m_decPhase = QStringLiteral("waiting");
    m_lastInteraction = m_clock;
    emit extractingChanged();
    emit decryptStateChanged();
    startLoopIfNeeded();
}

void RhineArchiveItem::wakeAnimation() {
    if (m_animEnabled && !m_reducedMotion) startLoopIfNeeded();
}

double RhineArchiveItem::sampleThemeWave(int absRow, int laneRel, double now) {
    const double target = m_darkTarget ? 1.0 : 0.0;
    if (now - m_themeStart >= 1.18) return target;
    const double delay = std::min(0.60, std::abs(absRow - m_themeOriginRow) * 0.034 +
                                        std::abs((m_columnGroup + laneRel) - m_themeOriginLane) * 0.11);
    const qint64 k = cellHash(absRow, laneRel);
    const double from = m_themeFrom.contains(k) ? m_themeFrom.value(k) : m_themeBgFrom;
    const double val = from + (target - from) * smooth3((now - m_themeStart - delay) / 0.58);
    m_themeLatest.insert(k, val);
    return val;
}

void RhineArchiveItem::updateThemeBackground(double now) {
    const double target = m_darkTarget ? 1.0 : 0.0;
    const double next = m_themeBgFrom + (target - m_themeBgFrom) * smooth3((now - m_themeStart) / 0.85);
    if (std::abs(next - m_themeBlend) > 0.001) {
        m_themeBlend = next;
        emit themeBlendChanged();
    }
}

void RhineArchiveItem::updateDecryption(double dt) {
    if (!m_extracting) {
        if (m_decClarity > 0.0) {
            m_decClarity = m_reducedMotion ? 0.0 : m_decClarity * std::exp(-dt * 9.0);
            if (m_decClarity < 0.002) m_decClarity = 0.0;
            emit decryptStateChanged();
        }
        return;
    }

    static const std::vector<std::pair<double, double>> kGrow = {
        {34.24, 0.0}, {34.40, 0.19}, {34.64, 0.57}, {34.96, 0.79}, {35.28, 0.92}, {35.60, 0.973}, {36.04, 1.0}
    };
    static const std::vector<std::pair<double, double>> kRetract = {
        {37.72, 1.0}, {37.88, 0.72}, {38.00, 0.38}, {38.12, 0.22}, {38.24, 0.14}, {38.40, 0.075}, {38.64, 0.024}, {38.84, 0.0}
    };
    static const std::vector<std::pair<double, double>> kReveal = {
        {38.84, 0.0}, {38.92, 0.28}, {39.00, 0.51}, {39.16, 0.74}, {39.32, 0.94}, {39.56, 1.0}
    };

    const double maxElapsed = (kDecryptEnd - kDecryptStart) / kDecryptRate;
    m_extractElapsed = std::min(maxElapsed, m_extractElapsed + dt);
    const double t = kDecryptStart + m_extractElapsed * kDecryptRate;
    const double grow = sampleKnots(kGrow, t);
    const double rem = sampleKnots(kRetract, t);

    m_decA0 = m_decA1 = m_decB0 = m_decB1 = 0.0;
    if (t >= 34.24 && t < 36.04 && grow > 0.0) {
        m_decA0 = 0.0; m_decA1 = grow * 0.5;
        m_decB0 = 1.0 - grow * 0.5; m_decB1 = 1.0;
    } else if (t >= 36.04 && t < 38.84) {
        m_decA0 = 0.5 - rem * 0.5; m_decA1 = 0.5 + rem * 0.5;
    }
    m_decMarkers = smooth5((t - 34.20) / 0.12) * (1.0 - smooth5((t - 37.76) / 0.56));
    m_decPoint = smooth5((t - 38.58) / 0.20) * (1.0 - smooth5((t - 39.08) / 0.22));
    m_decClarity = std::max(m_decClarity, sampleKnots(kReveal, t));

    if (t < 34.24) m_decPhase = QStringLiteral("waiting");
    else if (t < 36.04) m_decPhase = QStringLiteral("joining");
    else if (t < 37.72) m_decPhase = QStringLiteral("connected");
    else if (t < 38.84) m_decPhase = QStringLiteral("retracting");
    else if (t < kDecryptEnd) m_decPhase = QStringLiteral("revealing");
    else m_decPhase = QStringLiteral("clear");

    emit decryptStateChanged();

    if (!m_extractFired && m_extractElapsed >= maxElapsed - 0.02) {
        m_extractFired = true;
        emit extractionCompleted(m_extractTicketIdx);
    }
}

bool RhineArchiveItem::hasPendingMotion() const {
    if (m_reducedMotion) return false;
    if (!m_waves.empty() || !m_laneScrollWaves.empty()) return true;
    if (m_momentumActive || m_dragging) return true;
    if (m_scanTime < 26.40) return true;
    if (m_clock - m_themeStart < 1.25) return true;
    if (m_extracting) return true;
    if (m_decClarity > 0.002) return true;
    if (std::abs(m_laneFocus.value - m_columnGroup) > 0.002 || std::abs(m_laneFocus.velocity) > 0.005) return true;
    for (int li = 0; li < 8; ++li) {
        if (m_clock < m_laneRailActivateAt[static_cast<size_t>(li)] + 0.05) return true;
        if (std::abs(m_laneRails[static_cast<size_t>(li)].value - m_laneRailPendingTarget[static_cast<size_t>(li)]) > 0.002 ||
            std::abs(m_laneRails[static_cast<size_t>(li)].velocity) > 0.005) return true;
    }
    if (std::abs(m_columnTrack.value - m_columnGroup) > 0.002 || std::abs(m_columnTrack.velocity) > 0.005) return true;
    const double restLiftT = (m_previewLift > 0.0 && m_ticketCount > 0) ? m_previewLift : kRestLift;
    if (std::abs(m_lift.value - restLiftT) > 0.003 || std::abs(m_lift.velocity) > 0.005) return true;
    if (std::abs(m_pointerX.value - m_targetPointerX) > 0.002 || std::abs(m_pointerY.value - m_targetPointerY) > 0.002) return true;
    const bool allowHover = m_hasHoverSlab && m_pointerInside && !m_extracting && !m_dragging;
    const int activeHoverLi = std::clamp(m_hoverLane, -3, 4) + 3;
    for (int li = 0; li < 8; ++li) {
        const size_t idx = static_cast<size_t>(li);
        const bool isTargetLane = allowHover && (li == activeHoverLi);
        const double gTarget = isTargetLane ? 1.0 : 0.0;
        if (std::abs(m_laneHoverGain[idx] - gTarget) > 0.006) return true;
        if (isTargetLane && (std::abs(m_laneHoverRow[idx].value - m_hoverAbsRow) > 0.006 ||
                             std::abs(m_laneHoverRow[idx].velocity) > 0.01)) return true;
        if (m_laneWaveAmp[idx] > 0.006 && (m_clock - m_laneWaveStart[idx]) < kLaneWaveDurSec + 0.1) return true;
    }
    for (auto it = m_hoverLifts.constBegin(); it != m_hoverLifts.constEnd(); ++it) {
        const double tgt = (it.key() == m_hoveredIndex && !m_extracting) ? kHoverTarget : 0.0;
        if (std::abs(it.value() - tgt) > 0.004) return true;
    }
    return false;
}

void RhineArchiveItem::startLoopIfNeeded() {
    if (!m_animEnabled || m_reducedMotion) return;
    if (!hasPendingMotion()) {
        // True 0.0% idle CPU/GPU when stationary! Any pointer/wheel/drag/click/theme event wakes 60Hz immediately.
        stopLoop();
        return;
    }
    constexpr int desiredMs = 16; // 60Hz silky interactive physics
    if (m_timerId != 0 && m_activeIntervalMs == desiredMs) return;
    if (m_timerId != 0) killTimer(m_timerId);
    m_activeIntervalMs = desiredMs;
    m_lastTickNs = monoNowNs();
    m_timerId = startTimer(desiredMs, Qt::PreciseTimer);
}

void RhineArchiveItem::stopLoop() {
    if (m_timerId != 0) {
        killTimer(m_timerId);
        m_timerId = 0;
    }
}

void RhineArchiveItem::stepSimulation(double dt) {
    m_clock += dt;

    // 1. Entrance scan wave (src/motion.ts archiveWave — brisk ~2.0s sweep then 0.0% idle!)
    if (m_scanTime < 26.40) {
        m_scanTime += dt * 2.2;
        m_scanBlend = (m_scanTime < 26.35) ? 1.0 : 0.0;
    } else {
        m_scanBlend = 0.0;
    }

    // 2. Plane drag momentum coast + snap (free infinite cyclic scrolling!)
    if (m_momentumActive && !m_dragging) {
        const bool coasting = (m_momLane.phase == 1 || m_momRow.phase == 1);
        m_momLane.step(dt, coasting);
        m_momRow.step(dt, coasting);
        m_momLane.value = std::clamp(m_momLane.value, -0.35, 3.35);
        m_columnTrack.value = m_momLane.value;
        m_laneFocus.value = m_momLane.value;
        m_rail.value = m_momRow.value;
        m_shoulder.value = m_momRow.value;
        const size_t leadIdx = static_cast<size_t>(std::clamp(m_dragOriginLane, -3, 4) + 3);
        m_laneRails[leadIdx] = {m_momRow.value, m_momRow.velocity};
        m_laneRailTarget[leadIdx] = m_momRow.value;
        m_laneRailPendingTarget[leadIdx] = m_momRow.value;
        for (int li = 0; li < 8; ++li) {
            const size_t idx = static_cast<size_t>(li);
            if (idx == leadIdx) continue;
            m_laneRailPendingTarget[idx] = m_momRow.value;
            if (m_clock >= m_laneRailActivateAt[idx]) {
                m_laneRailTarget[idx] = m_laneRailPendingTarget[idx];
            }
            damp(m_laneRails[idx], m_laneRailTarget[idx], 5.0, dt);
        }
        updateDragSelection(m_momLane.value, m_momRow.value);
        m_lastInteraction = m_clock;
        if (m_momLane.phase == 0 && m_momRow.phase == 0) {
            m_momentumActive = false;
            m_columnTrack.value = std::clamp(std::round(m_momLane.target), 0.0, 3.0);
            const double snapped = std::round(m_momRow.target);
            m_rail.value = snapped;
            scheduleStaggeredLaneRails(snapped, m_dragOriginLane);
        }
    }

    // 3. Critically damped springs + staggered 1-second counter-flowing per-lane glides & multi-segment waves!
    // ALL 8 lanes — INCLUDING lane 0 with the colored stored tickets — glide and loop cyclically together!
    if (!m_dragging && !m_momentumActive) {
        damp(m_laneFocus, static_cast<double>(m_columnGroup), 4.2, dt);
        damp(m_columnTrack, static_cast<double>(m_columnGroup), 3.8, dt);

        // Cascade each scroll wave outward from pointer's lane (130ms stagger), alternating glide directions (+ / -)!
        for (auto &sw : m_laneScrollWaves) {
            for (int li = 0; li < 8; ++li) {
                if (sw.laneKicked[li]) continue;
                const int laneRel = li - 3;
                const int distLanes = std::abs(laneRel - sw.originLane);
                const double laneDelay = distLanes * kLaneStaggerSec;
                if (m_clock >= sw.startTime + laneDelay) {
                    sw.laneKicked[li] = true;
                    const size_t idx = static_cast<size_t>(li);
                    const double laneDir = (distLanes % 2 == 0) ? sw.dir : -sw.dir;
                    m_laneWaveDir[idx] = laneDir;
                    // Gentle distance falloff so ALL 8 lanes show bold, clearly sculpted alternating multi-segment waves!
                    const double laneAtten = std::max(0.68, std::exp(-distLanes * 0.085));
                    // Seamless plateau extension if wave is already in-flight (NEVER snap attack back to 0 on rapid wheel/touchpad!)
                    const double curAge = m_clock - m_laneWaveStart[idx];
                    if (curAge <= 0.0 || curAge >= kLaneWaveDurSec) {
                        m_laneWaveStart[idx] = m_clock;
                    } else if (curAge >= 0.16) {
                        m_laneWaveStart[idx] = m_clock - 0.16;
                    }
                    m_laneWaveAmp[idx] = std::clamp(std::max(m_laneWaveAmp[idx], sw.strength * laneAtten), 0.72, 1.30);

                    // ALL 8 lanes (including ticket lane 0!) glide smoothly ~5.5 rows in staggered alternating directions!
                    if (!m_extracting || laneRel != 0) {
                        const double deltaTarget = (-laneDir) * sw.glideRows * laneAtten;
                        m_laneRailPendingTarget[idx] += deltaTarget;
                        m_laneRailTarget[idx] = m_laneRailPendingTarget[idx];
                        m_laneRailActivateAt[idx] = m_clock;
                    }
                }
            }
        }

        // Advance per-lane continuous glide springs (~1.05s silky glide at rate = 3.0)
        for (int li = 0; li < 8; ++li) {
            const size_t idx = static_cast<size_t>(li);
            if (m_clock >= m_laneRailActivateAt[idx]) {
                m_laneRailTarget[idx] = m_laneRailPendingTarget[idx];
            }
            damp(m_laneRails[idx], m_laneRailTarget[idx], 3.0, dt);
        }
        m_rail.value = m_laneRails[3].value;
        m_shoulder.value = m_laneRails[3].value;

        // Keep selectedIndex synced cleanly to whichever cyclic ticket slot is nearest center of lane 0!
        if (!m_extracting && m_ticketCount > 1) {
            int nearestTicket = m_selectedIndex;
            double bestDist = 1e9;
            for (int t = 0; t < m_ticketCount; ++t) {
                const double sr = static_cast<double>(nearestSlotRowForTicket(t, m_ticketCount, m_laneRails[3].value));
                const double d = std::abs(sr - m_laneRails[3].value);
                if (d < bestDist) {
                    bestDist = d;
                    nearestTicket = t;
                }
            }
            if (nearestTicket != m_selectedIndex) {
                m_selectedIndex = nearestTicket;
                emit selectedIndexChanged();
                emit draggedSelectionStep(nearestTicket, m_columnGroup);
            }
        }
    } else if (m_dragging) {
        for (int li = 0; li < 8; ++li) {
            const size_t idx = static_cast<size_t>(li);
            if (static_cast<int>(li) == (std::clamp(m_dragOriginLane, -3, 4) + 3)) continue;
            if (m_clock >= m_laneRailActivateAt[idx]) {
                m_laneRailTarget[idx] = m_laneRailPendingTarget[idx];
            }
            damp(m_laneRails[idx], m_laneRailTarget[idx], 4.8, dt);
        }
    }

    // Advance per-lane multi-segment rolling wave continuous phase (smoothly driven for full ~1.35s envelope)
    for (int li = 0; li < 8; ++li) {
        const size_t idx = static_cast<size_t>(li);
        const double age = m_clock - m_laneWaveStart[idx];
        if (m_laneWaveAmp[idx] > 0.002 && age >= 0.0 && age < kLaneWaveDurSec) {
            m_laneWavePhase[idx] += m_laneWaveDir[idx] * dt * 6.8;
        } else if (age >= kLaneWaveDurSec) {
            m_laneWaveAmp[idx] = 0.0;
        }
    }

    // 4. Lift spring: strictly flush (0.0) at rest, smoothly extracts to kInspectionLift ONLY when clicked!
    // When previewLift > 0 (cinema home mode), the selected cassette rests proudly elevated above the rack.
    const double restLiftTarget = (m_previewLift > 0.0 && m_ticketCount > 0) ? m_previewLift : kRestLift;
    const double liftTarget = m_extracting ? kInspectionLift : restLiftTarget;
    damp(m_lift, liftTarget, m_extracting ? 5.2 : 6.2, dt);

    // 5. Damped pointer parallax + per-lane independent silky hover inhale/exhale springs!
    // Crossing from lane A -> lane B lets lane A exhale gracefully while lane B blooms up smoothly — ZERO hard switch!
    damp(m_pointerX, m_targetPointerX, 7.5, dt);
    damp(m_pointerY, m_targetPointerY, 7.5, dt);
    const bool allowHover = m_hasHoverSlab && m_pointerInside && !m_extracting && !m_dragging;
    const int activeHoverLi = std::clamp(m_hoverLane, -3, 4) + 3;
    for (int li = 0; li < 8; ++li) {
        const size_t idx = static_cast<size_t>(li);
        const bool isTargetLane = allowHover && (li == activeHoverLi);
        const double gTarget = isTargetLane ? 1.0 : 0.0;
        const double rate = isTargetLane ? 11.5 : 5.8;
        m_laneHoverGain[idx] += (gTarget - m_laneHoverGain[idx]) * (1.0 - std::exp(-dt * rate));
        if (!isTargetLane && m_laneHoverGain[idx] < 0.002) m_laneHoverGain[idx] = 0.0;
        if (isTargetLane) {
            damp(m_laneHoverRow[idx], static_cast<double>(m_hoverAbsRow), 11.5, dt);
        }
    }

    // 6. Per-slab hover lifts (src/scene.ts:1342-1346)
    QList<int> toRemove;
    for (auto it = m_hoverLifts.begin(); it != m_hoverLifts.end(); ++it) {
        const double tgt = (it.key() == m_hoveredIndex && !m_extracting) ? kHoverTarget : 0.0;
        const double next = it.value() + (tgt - it.value()) * (1.0 - std::exp(-dt * 14.0));
        if (tgt == 0.0 && next < 0.002) {
            toRemove.push_back(it.key());
        } else {
            it.value() = next;
        }
    }
    for (int k : toRemove) m_hoverLifts.remove(k);

    // 7. Traveling selection wave pulses & staggered per-lane scroll waves (expire cleanly)
    m_waves.erase(std::remove_if(m_waves.begin(), m_waves.end(), [&](const WavePulse &p) {
        return (m_clock - p.startTime) >= 3.2;
    }), m_waves.end());
    m_laneScrollWaves.erase(std::remove_if(m_laneScrollWaves.begin(), m_laneScrollWaves.end(), [&](const LaneScrollWave &p) {
        return (m_clock - p.startTime) >= 2.6;
    }), m_laneScrollWaves.end());

    // 8. Quiet sculptural idle breathing disabled at rest so stationary archive stays at 0.0% CPU/GPU!
    m_idleGain = 0.0;

    // 9. Pulse gain dims during extraction so card rises cleanly
    const double pTarget = m_extracting ? 0.0 : 1.0;
    m_pulseGain += (pTarget - m_pulseGain) * (1.0 - std::exp(-dt * 8.0));

    // 10. Theme background wave blend
    updateThemeBackground(m_clock);

    // 11. Decryption scan controller
    updateDecryption(dt);
}

void RhineArchiveItem::timerEvent(QTimerEvent *ev) {
    if (ev->timerId() != m_timerId) {
        QQuickItem::timerEvent(ev);
        return;
    }
    if (!m_animEnabled || m_reducedMotion || !isVisible()) {
        stopLoop();
        return;
    }
    const qint64 nowNs = monoNowNs();
    const double dt = std::clamp(static_cast<double>(nowNs - m_lastTickNs) * 1e-9, 0.004, 0.05);
    m_lastTickNs = nowNs;

    stepSimulation(dt);
    rebuildSceneGeometry();
    // Keep hover peak locked strictly under stationary cursor even while lanes glide beneath it!
    if (m_pointerInside && !m_dragging && !m_momentumActive && !m_extracting && hasPendingMotion()) {
        syncHoverFromPointer();
    }
    startLoopIfNeeded();
    update();
}

void RhineArchiveItem::geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) {
    QQuickItem::geometryChange(newGeometry, oldGeometry);
    if (newGeometry.size() != oldGeometry.size()) {
        rebuildSceneGeometry();
        update();
    }
}

void RhineArchiveItem::emitOverlayIfChanged(const QMatrix4x4 &m, double opacity, double clipH) {
    bool diff = std::abs(opacity - m_selectedOverlayOpacity) > 0.005
                || std::abs(clipH - m_selectedClipHeight) > 0.5;
    if (!diff) {
        const float *a = m.constData();
        const float *b = m_selectedTransform.constData();
        for (int i = 0; i < 16; ++i) {
            if (std::abs(a[i] - b[i]) > 0.002f) { diff = true; break; }
        }
    }
    if (diff) {
        m_selectedTransform = m;
        m_selectedOverlayOpacity = opacity;
        m_selectedClipHeight = clipH;
        emit selectedOverlayChanged();
    }
}

void RhineArchiveItem::rebuildSceneGeometry() {
    const double W = width();
    const double H = height();
    if (W <= 10.0 || H <= 10.0) return;

    m_themeLatest.clear();
    const CameraBasis cam = buildCamera(W, H);
    const bool previewMode = (m_previewLift > 0.0);

    // Calibrated Light (#e8e5e1) & Dark (#11181b) photographic frosted polymer palettes
    const Rgb fogL{232, 229, 225}, fogD{17, 24, 27};
    const Rgb topLightL{252, 249, 244}, topLightD{104, 114, 119};
    const Rgb topGrooveL{236, 228, 217}, topGrooveD{74, 83, 88};
    const Rgb topSelL{255, 254, 250}, topSelD{136, 148, 152};
    const Rgb frontTopL{246, 241, 233}, frontTopD{84, 93, 98};
    const Rgb frontMidL{226, 216, 203}, frontMidD{46, 55, 60};
    const Rgb frontBotL{189, 174, 156}, frontBotD{22, 30, 34};
    const Rgb frontSelTL{253, 251, 246}, frontSelTD{118, 129, 134};
    const Rgb frontSelBL{219, 209, 195}, frontSelBD{44, 56, 61};
    const Rgb leftCapTL{239, 232, 222}, leftCapTD{72, 81, 86};
    const Rgb leftCapBL{204, 191, 174}, leftCapBD{30, 38, 42};
    const Rgb leftSelL{248, 244, 237}, leftSelD{98, 109, 114};
    const Rgb aoL{162, 144, 122}, aoD{9, 14, 17};
    const Rgb rimL{255, 253, 249}, rimD{126, 138, 144};
    const Rgb inlaySelL{176, 134, 78}, inlaySelD{208, 172, 112};
    const Rgb pinL{142, 136, 128}, pinD{166, 176, 178};
    // Preview light-mode warm stoneware relief (clear tonal separation against #e8e5e1 paper)
    const Rgb pTopL{236, 231, 222}, pFrontTopL{216, 207, 193}, pFrontMidL{186, 175, 158}, pFrontBotL{146, 134, 117};
    const Rgb pGrooveL{196, 185, 169}, pLeftTL{208, 198, 182}, pLeftBL{160, 147, 130};

    struct SlabDraw {
        double wx, wy, baseWy, wz, depth;
        int absRow, laneRel, ticketIdx;
        bool isSel, isHov;
    };

    std::vector<SlabDraw> slabs;
    slabs.reserve(8 * 39);

    const int activeSlotAbsRow = m_extracting
        ? m_extractAbsRow
        : nearestSlotRowForTicket(m_selectedIndex, m_ticketCount, m_laneRails[3].value);

    for (int laneRel = -3; laneRel <= 4; ++laneRel) {
        const size_t li = static_cast<size_t>(laneRel + 3);
        const double laneShift = (m_columnTrack.value - m_columnGroup) * kColSpacing;

        // Per-lane staggered critically-damped rail (pointer's lane glides FIRST, neighbors follow at 130ms stagger!)
        const double laneRailF = m_laneRails[li].value;
        const int laneCenterRow = static_cast<int>(std::llround(laneRailF));

        for (int rowRel = -16; rowRel <= 22; ++rowRel) {
            const int absRow = laneCenterRow + rowRel;
            const double wx = laneRel * kColSpacing - laneShift;
            const double wz = (absRow - laneRailF) * kRowSpacing;

            const bool isActiveLane = (laneRel == 0);
            const int tIdx = isActiveLane ? rowToTicketIdx(absRow, m_ticketCount) : -1;
            const bool hasTicket = (tIdx >= 0);
            // Only the nearest cyclic copy of the selected/extracting ticket owns the extraction/overlay slot
            const bool isSel = isActiveLane && (m_ticketCount > 0) && hasTicket && (absRow == activeSlotAbsRow);
            const bool isHov = hasTicket && tIdx == m_hoveredIndex && !isSel;

            // FLUSH WITH NORMAL RHINELAB MATRIX (baseLift = 0.0 at rest!) — distinguished cleanly by extracted color!
            // Rises smoothly ONLY when clicked/extracted (m_extracting) or riding hover/scroll waves like every other slab!
            double baseLift = (isSel && m_lift.value > 0.002) ? m_lift.value : 0.0;
            double waveLift = 0.0;

            // Entrance sweeping wave
            if (m_scanBlend > 0.001) {
                waveLift += archiveWave(absRow, laneRel, m_scanTime) * m_scanBlend * 0.72;
            }

            // Quiet sculptural idle breathing (exact src/motion.ts idleWave)
            if (m_idleGain > 0.001) {
                waveLift += idleWave(absRow, laneRel, m_clock) * m_idleGain;
            }

            // INTERCONNECTED FLUID HOVER WAVE (identical physical response across empty AND colored ticket slabs!):
            const double lhg = m_laneHoverGain[li];
            if (lhg > 0.003) {
                const double rowDist = absRow - m_laneHoverRow[li].value;
                const double arch = std::exp(-(rowDist * rowDist) / 4.8);
                const double harmonic = 0.14 * std::cos(rowDist * 0.62) * std::exp(-(rowDist * rowDist) / 24.0);
                waveLift += 0.90 * lhg * (arch + harmonic);
            }
            // Gentle 24% coupled sympathy wave from immediate neighbor lanes (ALWAYS strictly lower than hovered lane!)
            if (li > 0 && m_laneHoverGain[li - 1] > 0.005) {
                const double nRel = (absRow - laneRailF) - (m_laneHoverRow[li - 1].value - m_laneRails[li - 1].value);
                waveLift += 0.24 * m_laneHoverGain[li - 1] * std::exp(-(nRel * nRel) / 7.5);
            }
            if (li < 7 && m_laneHoverGain[li + 1] > 0.005) {
                const double nRel = (absRow - laneRailF) - (m_laneHoverRow[li + 1].value - m_laneRails[li + 1].value);
                waveLift += 0.24 * m_laneHoverGain[li + 1] * std::exp(-(nRel * nRel) / 7.5);
            }

            // MULTI-SEGMENT FULL-LANE ROLLING SWELLS ("整行多段起伏") synced to ALL 8 lanes' alternating ~1.0s glides!
            const double wAge = m_clock - m_laneWaveStart[li];
            if (m_laneWaveAmp[li] > 0.004 && wAge > 0.0 && wAge < kLaneWaveDurSec && m_pulseGain > 0.001) {
                const double attack = smooth5(wAge / 0.16);
                const double release = 1.0 - smooth5((wAge - 0.82) / (kLaneWaveDurSec - 0.82));
                const double env = attack * release * m_laneWaveAmp[li];
                const double relZ = absRow - laneRailF;
                const double w1 = 0.5 + 0.5 * std::sin(relZ * 0.50 + m_laneWavePhase[li] + laneRel * 0.95);
                const double w2 = 0.5 + 0.5 * std::sin(relZ * 0.92 + m_laneWavePhase[li] * 1.32 - laneRel * 0.70);
                const double multiCrest = (w1 * 0.72 + w2 * 0.28);
                waveLift += env * (multiCrest * multiCrest * 1.18) * m_pulseGain;
            }

            // Concentric selection / incoming ticket landing ripples
            if (m_pulseGain > 0.001 && !m_waves.empty()) {
                double ripple = 0.0;
                for (const auto &wv : m_waves) {
                    const double age = m_clock - wv.startTime;
                    const double dist = std::hypot(absRow - wv.row, laneRel * 2.2);
                    ripple += baselineSelectionWave(dist, age) * wv.strength;
                }
                waveLift += std::clamp(ripple, -0.42, 0.95) * m_pulseGain;
            }

            // Soft-knee saturation so pointer+wave stays strictly highest among waves (~1.37) with sculpted proportions!
            if (waveLift > 0.0) {
                waveLift = 1.58 * std::tanh(waveLift / 1.58);
            }

            // All slabs (stored tickets & normal slabs alike!) move seamlessly with the connected wave matrix!
            double lift = baseLift + (previewMode ? (isSel ? waveLift * 0.2 : waveLift * 0.25)
                                                  : (m_extracting && isSel ? (waveLift * 0.25) : waveLift));
            if (previewMode && !isSel) {
                // Sculptural undulating relief across the matte monolith field (settled standing wave).
                lift += 0.40 * std::sin(absRow * 0.28 + laneRel * 0.85)
                      + 0.24 * std::cos(laneRel * 1.35 - absRow * 0.16);
            }
            if (!m_extracting && hasTicket && m_hoverLifts.contains(tIdx)) {
                lift += m_hoverLifts.value(tIdx) * 0.35;
            }

            const double depth = (wx - cam.pos.x) * cam.fwd.x + (lift - cam.pos.y) * cam.fwd.y + (wz - cam.pos.z) * cam.fwd.z;
            slabs.push_back({wx, lift, baseLift, wz, depth, absRow, laneRel, tIdx, isSel, isHov});
        }
    }

    std::sort(slabs.begin(), slabs.end(), [](const SlabDraw &a, const SlabDraw &b) {
        return a.depth > b.depth;
    });

    std::vector<QSGGeometry::ColoredPoint2D> &verts = m_scratchVerts;
    verts.clear();
    if (verts.capacity() < slabs.size() * 144) verts.reserve(slabs.size() * 144);
    m_hitPolys.clear();
    m_hitPolys.reserve(slabs.size());

    bool foundSelQuad = false;
    QMatrix4x4 selMatrix;
    double selOverlayOp = 0.0;
    double selTextX = 0.0, selTopAtTextX = 0.0, selBotAtTextX = 0.0;
    double blockingTopY = 1e9;

    for (const auto &sl : slabs) {
        const double x0 = sl.wx - kHalfW, x1 = sl.wx + kHalfW;
        const double y0 = sl.wy,          y1 = sl.wy + kSlabH;
        const double z0 = sl.wz - kHalfT, z1 = sl.wz + kHalfT;

        const ProjPt pTopFL = cam.project(x0, y1, z1);
        const ProjPt pTopFR = cam.project(x1, y1, z1);
        const ProjPt pTopBR = cam.project(x1, y1, z0);
        const ProjPt pTopBL = cam.project(x0, y1, z0);
        const ProjPt pBotFL = cam.project(x0, y0, z1);
        const ProjPt pBotFR = cam.project(x1, y0, z1);
        const ProjPt pBotBL = cam.project(x0, y0, z0);

        const double minX = std::min(pTopBL.x, pBotFL.x);
        const double maxX = std::max(pTopFR.x, pTopBR.x);
        const double minY = std::min(pTopBR.y, pTopBL.y);
        const double maxY = std::max(pBotFL.y, pBotFR.y);
        if (maxX < -40.0 || minX > W + 40.0 || maxY < -40.0 || minY > H + 40.0) continue;

        const double dk = sampleThemeWave(sl.absRow, sl.laneRel, m_clock);
        const Rgb fogRgb = lerpRgb(fogL, fogD, dk);
        const double fogNear = 77.5 + (73.0 - 77.5) * dk;
        const double fogFar  = 100.5 + (95.0 - 100.5) * dk;
        double fogAmt = std::clamp((sl.depth - fogNear) / (fogFar - fogNear), 0.0, 0.94);
        if (sl.isSel) fogAmt *= 0.16;

        // 1. Inter-slab AO cast shadow
        const ProjPt pAoL = cam.project(x0 - 0.04, y0, z1 + 0.17);
        const ProjPt pAoR = cam.project(x1 + 0.04, y0, z1 + 0.17);
        const Rgb aoCol = lerpRgb(aoL, aoD, dk);
        const double aoBaseAlpha = (1.0 - fogAmt) * (0.36 + (0.56 - 0.36) * dk);
        pushQuad(verts,
                 pTopFL.x, pTopFL.y, aoCol, 0.0,
                 pTopFR.x, pTopFR.y, aoCol, 0.0,
                 pAoR.x,   pAoR.y,   aoCol, aoBaseAlpha,
                 pAoL.x,   pAoL.y,   aoCol, aoBaseAlpha);

        // 2. Front broad frosted polymer face (+Z) — physical studio key-light illumination catching every rising wave crest!
        // Stored ticket slabs (sl.ticketIdx >= 0) wear their ticket's extracted film signature color!
        // In cinema preview mode (previewLift > 0), keep slab bodies pure matte frosted slate like RhineLabUI archive.
        const bool hasTicketPigment = (!previewMode) && (sl.ticketIdx >= 0
                                       && static_cast<size_t>(sl.ticketIdx) < m_ticketPalette.size()
                                       && m_ticketPalette[static_cast<size_t>(sl.ticketIdx)].isValid());
        Rgb pigFrontTL = frontSelTL, pigFrontBL = frontSelBL, pigFrontTD = frontSelTD, pigFrontBD = frontSelBD;
        Rgb pigTopL = topSelL, pigTopD = topSelD, pigLeftL = leftSelL, pigLeftD = leftSelD;
        Rgb pigGrooveL = topGrooveL, pigGrooveD = topGrooveD;
        Rgb pigInlayL = inlaySelL, pigInlayD = inlaySelD, pigRimL = rimL, pigRimD = rimD;
        if (hasTicketPigment) {
            const QColor &raw = m_ticketPalette[static_cast<size_t>(sl.ticketIdx)];
            const float h = raw.hslHueF() >= 0.0f ? raw.hslHueF() : 0.10f;
            const float s = std::clamp(raw.hslSaturationF(), 0.24f, 0.82f);
            auto hslRgb = [](float hh, float ss, float ll) -> Rgb {
                const QColor c = QColor::fromHslF(hh, std::clamp(ss, 0.0f, 1.0f), std::clamp(ll, 0.0f, 1.0f)).toRgb();
                return {c.redF() * 255.0, c.greenF() * 255.0, c.blueF() * 255.0};
            };
            // Dark canvas: deep architectural jewel-frosted polymer (high contrast for crisp ivory text!)
            pigFrontTD = hslRgb(h, std::clamp(s * 0.78f, 0.28f, 0.64f), sl.isSel ? 0.34f : 0.28f);
            pigFrontBD = hslRgb(h, std::clamp(s * 0.72f, 0.24f, 0.56f), sl.isSel ? 0.17f : 0.13f);
            pigTopD    = hslRgb(h, std::clamp(s * 0.80f, 0.30f, 0.68f), sl.isSel ? 0.48f : 0.41f);
            pigLeftD   = hslRgb(h, std::clamp(s * 0.76f, 0.26f, 0.62f), sl.isSel ? 0.30f : 0.24f);
            pigGrooveD = hslRgb(h, std::clamp(s * 0.65f, 0.20f, 0.52f), 0.18f);
            pigRimD    = hslRgb(h, std::clamp(s * 0.70f, 0.26f, 0.65f), 0.64f);
            pigInlayD  = hslRgb(h, std::clamp(s * 1.05f, 0.46f, 0.88f), 0.62f);

            // Light canvas: rich sculpted glazed-ceramic pigment clearly readable even when flush (wy = 0.0)!
            pigFrontTL = hslRgb(h, std::clamp(s * 0.74f, 0.34f, 0.64f), 0.70f);
            pigFrontBL = hslRgb(h, std::clamp(s * 0.70f, 0.30f, 0.58f), 0.52f);
            pigTopL    = hslRgb(h, std::clamp(s * 0.68f, 0.34f, 0.62f), 0.78f);
            pigLeftL   = hslRgb(h, std::clamp(s * 0.72f, 0.32f, 0.62f), 0.58f);
            pigGrooveL = hslRgb(h, std::clamp(s * 0.68f, 0.30f, 0.58f), 0.46f);
            pigRimL    = hslRgb(h, std::clamp(s * 0.45f, 0.18f, 0.42f), 0.94f);
            pigInlayL  = hslRgb(h, std::clamp(s * 1.08f, 0.48f, 0.88f), 0.44f);
        }

        const double elevLight = std::clamp(sl.wy * 0.38, 0.0, 0.85);
        const Rgb studioHi = lerpRgb(Rgb{255, 253, 248}, Rgb{195, 206, 212}, dk);
        const Rgb baseFT = lerpRgb(previewMode ? pFrontTopL : frontTopL, frontTopD, dk);
        const Rgb baseFM = lerpRgb(previewMode ? pFrontMidL : frontMidL, frontMidD, dk);
        const Rgb baseFB = lerpRgb(previewMode ? pFrontBotL : frontBotL, frontBotD, dk);
        const Rgb selFT  = hasTicketPigment ? lerpRgb(lerpRgb(pigFrontTL, pigFrontTD, dk), studioHi, elevLight * 0.24)
                                            : lerpRgb(frontSelTL, frontSelTD, dk);
        const Rgb selFB  = hasTicketPigment ? lerpRgb(lerpRgb(pigFrontBL, pigFrontBD, dk), studioHi, elevLight * 0.14)
                                            : lerpRgb(frontSelBL, frontSelBD, dk);
        const Rgb fTop = lerpRgb(hasTicketPigment ? selFT : lerpRgb(baseFT, selFT, elevLight), fogRgb, fogAmt);
        const Rgb fMid = lerpRgb(hasTicketPigment ? lerpRgb(selFT, selFB, 0.42) : lerpRgb(baseFM, selFT, elevLight * 0.72), fogRgb, fogAmt * 0.94);
        const Rgb fBot = lerpRgb(hasTicketPigment ? selFB : lerpRgb(baseFB, selFB, elevLight * 0.55), fogRgb, fogAmt * 0.88);
        const ProjPt pMidFL = cam.project(x0, y1 - kSlabH * 0.42, z1);
        const ProjPt pMidFR = cam.project(x1, y1 - kSlabH * 0.42, z1);
        pushQuad(verts,
                 pTopFL.x, pTopFL.y, fTop, 1.0,
                 pTopFR.x, pTopFR.y, fTop, 1.0,
                 pMidFR.x, pMidFR.y, fMid, 1.0,
                 pMidFL.x, pMidFL.y, fMid, 1.0);
        pushQuad(verts,
                 pMidFL.x, pMidFL.y, fMid, 1.0,
                 pMidFR.x, pMidFR.y, fMid, 1.0,
                 pBotFR.x, pBotFR.y, fBot, 1.0,
                 pBotFL.x, pBotFL.y, fBot, 1.0);

        // 2b. Subtle translucent inner optical cavity frame on visible slabs
        if (fogAmt < 0.72) {
            const ProjPt ic0 = cam.project(x0 + 0.14, y1 - 0.12, z1);
            const ProjPt ic1 = cam.project(x1 - 0.14, y1 - 0.12, z1);
            const ProjPt ic2 = cam.project(x1 - 0.14, y0 + 0.18, z1);
            const ProjPt ic3 = cam.project(x0 + 0.14, y0 + 0.18, z1);
            const Rgb cavCol = lerpRgb(Rgb{255, 253, 248}, Rgb{185, 198, 204}, dk);
            const double cavA = (1.0 - fogAmt) * (sl.isSel ? (0.58 - 0.36 * dk) : (0.30 - 0.20 * dk));
            const double cavW = sl.isSel ? 0.65 : 0.42;
            pushLineQuad(verts, ic0.x, ic0.y, ic1.x, ic1.y, cavW, cavCol, cavA);
            pushLineQuad(verts, ic1.x, ic1.y, ic2.x, ic2.y, cavW, cavCol, cavA);
            pushLineQuad(verts, ic2.x, ic2.y, ic3.x, ic3.y, cavW, cavCol, cavA);
            pushLineQuad(verts, ic3.x, ic3.y, ic0.x, ic0.y, cavW, cavCol, cavA);
        }

        // 2c. True 3D Z-occluded internal ticket details (rings, perforated seam, notches, chromatic barcode)
        // Revealed ONLY during click-extraction (m_extracting / m_lift) so flush/gliding colored cassettes stay sleek & pure!
        if (!previewMode && sl.isSel && (m_extracting || m_lift.value > 0.35) && sl.wy > 0.45) {
            const Rgb ringOuter = lerpRgb(Rgb{155, 142, 126}, Rgb{187, 195, 188}, dk);
            const Rgb ringInner = hasTicketPigment ? lerpRgb(pigInlayL, pigInlayD, dk)
                                                   : lerpRgb(Rgb{180, 144, 98},  Rgb{200, 165, 102}, dk);
            const double ringCx = sl.wx + 0.72, ringCy = y0 + 2.05;
            constexpr int kSegs = 28;
            constexpr double kTwoPi = 6.28318530717958647692;
            for (int s = 0; s < kSegs; ++s) {
                const double a0 = (s * kTwoPi) / kSegs;
                const double a1 = ((s + 1) * kTwoPi) / kSegs;
                const ProjPt o0 = cam.project(ringCx + std::cos(a0) * 0.90, ringCy + std::sin(a0) * 1.04, z1);
                const ProjPt o1 = cam.project(ringCx + std::cos(a1) * 0.90, ringCy + std::sin(a1) * 1.04, z1);
                pushLineQuad(verts, o0.x, o0.y, o1.x, o1.y, 1.4, ringOuter, 0.17);
                const ProjPt i0 = cam.project(ringCx + std::cos(a0) * 0.54, ringCy + std::sin(a0) * 0.62, z1);
                const ProjPt i1 = cam.project(ringCx + std::cos(a1) * 0.54, ringCy + std::sin(a1) * 0.62, z1);
                pushLineQuad(verts, i0.x, i0.y, i1.x, i1.y, 0.62, ringInner, 0.30);
            }

            // Perforated stub tear seam (dashes in model space)
            const Rgb perfCol = lerpRgb(Rgb{48, 46, 40}, Rgb{224, 227, 220}, dk);
            constexpr int kDashes = 22;
            for (int di = 0; di < kDashes; ++di) {
                const double t0 = static_cast<double>(di) / kDashes;
                const double t1 = t0 + 0.52 / kDashes;
                const ProjPt d0 = cam.project(x0 + 0.14 + (x1 - x0 - 0.28) * t0, y0 + 1.15, z1);
                const ProjPt d1 = cam.project(x0 + 0.14 + (x1 - x0 - 0.28) * t1, y0 + 1.15, z1);
                pushLineQuad(verts, d0.x, d0.y, d1.x, d1.y, 0.48, perfCol, 0.22);
            }

            // Twin inward boarding-pass notches (strictly inset inside [x0, x1] so zero pixel protrudes past right edge!)
            const ProjPt nLt = cam.project(x0, y0 + 1.24, z1);
            const ProjPt nLi = cam.project(x0 + 0.10, y0 + 1.15, z1);
            const ProjPt nLb = cam.project(x0, y0 + 1.06, z1);
            const ProjPt nRt = cam.project(x1, y0 + 1.24, z1);
            const ProjPt nRi = cam.project(x1 - 0.10, y0 + 1.15, z1);
            const ProjPt nRb = cam.project(x1, y0 + 1.06, z1);
            const Rgb notchCol = lerpRgb(aoCol, fogRgb, 0.35);
            pushTri(verts, nLt.x, nLt.y, notchCol, 0.72, nLi.x, nLi.y, notchCol, 0.72, nLb.x, nLb.y, notchCol, 0.72);
            pushTri(verts, nRt.x, nRt.y, notchCol, 0.72, nRi.x, nRi.y, notchCol, 0.72, nRb.x, nRb.y, notchCol, 0.72);

            // Chromatic Ticket Stub Barcode Band (opaque & lifted slightly so all 24 bars stay crisp above foreground!)
            if (!m_barcodeColors.empty()) {
                const int bc = static_cast<int>(m_barcodeColors.size());
                const double bcAlpha = 0.95;
                // Subtle dark archival mat frame behind barcode
                const ProjPt bm0 = cam.project(x0 + 0.31, y0 + 0.99, z1);
                const ProjPt bm1 = cam.project(x1 - 0.31, y0 + 0.99, z1);
                const ProjPt bm2 = cam.project(x1 - 0.31, y0 + 0.67, z1);
                const ProjPt bm3 = cam.project(x0 + 0.31, y0 + 0.67, z1);
                const Rgb matCol = lerpRgb(Rgb{24, 23, 21}, Rgb{12, 16, 19}, dk);
                pushQuad(verts, bm0.x, bm0.y, matCol, 0.68, bm1.x, bm1.y, matCol, 0.68,
                         bm2.x, bm2.y, matCol, 0.68, bm3.x, bm3.y, matCol, 0.68);
                for (int bi = 0; bi < bc; ++bi) {
                    const double t0 = static_cast<double>(bi) / bc;
                    const double t1 = static_cast<double>(bi + 1) / bc;
                    const double bx0 = x0 + 0.34 + (x1 - x0 - 0.68) * t0;
                    const double bx1 = x0 + 0.34 + (x1 - x0 - 0.68) * t1;
                    const ProjPt bp0 = cam.project(bx0, y0 + 0.96, z1);
                    const ProjPt bp1 = cam.project(bx1, y0 + 0.96, z1);
                    const ProjPt bp2 = cam.project(bx1, y0 + 0.70, z1);
                    const ProjPt bp3 = cam.project(bx0, y0 + 0.70, z1);
                    const QColor &qc = m_barcodeColors[static_cast<size_t>(bi)];
                    const Rgb bRgb{qc.redF() * 255.0, qc.greenF() * 255.0, qc.blueF() * 255.0};
                    pushQuad(verts, bp0.x, bp0.y, bRgb, bcAlpha, bp1.x, bp1.y, bRgb, bcAlpha,
                             bp2.x, bp2.y, bRgb, bcAlpha, bp3.x, bp3.y, bRgb, bcAlpha);
                }
            }
        }

        // 3. Left end-cap vertical spine (-X) with matching elevation studio light & ticket pigment
        const Rgb baseLT = lerpRgb(previewMode ? pLeftTL : leftCapTL, leftCapTD, dk);
        const Rgb baseLB = lerpRgb(previewMode ? pLeftBL : leftCapBL, leftCapBD, dk);
        const Rgb selLCol = hasTicketPigment ? lerpRgb(lerpRgb(pigLeftL, pigLeftD, dk), studioHi, elevLight * 0.20)
                                             : lerpRgb(leftSelL, leftSelD, dk);
        const Rgb lTop = lerpRgb(hasTicketPigment ? selLCol : lerpRgb(baseLT, selLCol, elevLight * 0.85), fogRgb, fogAmt);
        const Rgb lBot = lerpRgb(hasTicketPigment ? lerpRgb(selFB, leftCapBL, 0.35) : baseLB,
                                 fogRgb, fogAmt * 0.90);
        pushQuad(verts,
                 pTopBL.x, pTopBL.y, lTop, 1.0,
                 pTopFL.x, pTopFL.y, lTop, 1.0,
                 pBotFL.x, pBotFL.y, lBot, 1.0,
                 pBotBL.x, pBotBL.y, lBot, 1.0);

        // 4. Luminous frosted top chamfer face (+Y) catching studio key-light & ticket pigment
        const Rgb baseTop = lerpRgb(previewMode ? pTopL : topLightL, topLightD, dk);
        const Rgb selTop  = hasTicketPigment ? lerpRgb(lerpRgb(pigTopL, pigTopD, dk), studioHi, elevLight * 0.28)
                                             : lerpRgb(topSelL, topSelD, dk);
        const Rgb tCol = lerpRgb(hasTicketPigment ? selTop : lerpRgb(baseTop, selTop, elevLight), fogRgb, fogAmt);
        pushQuad(verts,
                 pTopBL.x, pTopBL.y, tCol, 1.0,
                 pTopBR.x, pTopBR.y, tCol, 1.0,
                 pTopFR.x, pTopFR.y, tCol, 1.0,
                 pTopFL.x, pTopFL.y, tCol, 1.0);

        // 4b. Recessed top groove (distinct recessed slot contrast on BOTH Light and Dark pigmented cassettes!)
        const ProjPt g0 = cam.project(x0 + 0.18, y1, z0 + 0.10);
        const ProjPt g1 = cam.project(x1 - 0.36, y1, z0 + 0.10);
        const ProjPt g2 = cam.project(x1 - 0.36, y1, z1 - 0.10);
        const ProjPt g3 = cam.project(x0 + 0.18, y1, z1 - 0.10);
        const Rgb grBase = hasTicketPigment ? lerpRgb(pigGrooveL, pigGrooveD, dk)
                                            : lerpRgb(previewMode ? pGrooveL : topGrooveL, topGrooveD, dk);
        const Rgb grCol = lerpRgb(grBase, fogRgb, std::min(1.0, fogAmt * 0.85 + (hasTicketPigment ? 0.08 : 0.25)));
        pushQuad(verts,
                 g0.x, g0.y, grCol, 1.0,
                 g1.x, g1.y, grCol, 1.0,
                 g2.x, g2.y, grCol, 1.0,
                 g3.x, g3.y, grCol, 1.0);

        // 5. Specular top lip rim + sub-pixel anti-aliased silhouette feathering (eliminates diagonal stair-stepping!)
        const Rgb rimBase = previewMode ? lerpRgb(Rgb{244, 240, 232}, Rgb{126, 138, 144}, dk)
                                        : (hasTicketPigment ? lerpRgb(pigRimL, pigRimD, dk) : lerpRgb(rimL, rimD, dk));
        const Rgb rimCol = lerpRgb(rimBase, fogRgb, fogAmt * 0.86);
        const double rimHalf = sl.isSel ? 0.85 : (hasTicketPigment ? 0.68 : 0.56);
        pushLineQuad(verts, pTopBL.x, pTopBL.y, pTopBR.x, pTopBR.y, rimHalf * 0.82, tCol, 0.52);
        pushLineQuad(verts, pTopBR.x, pTopBR.y, pTopFR.x, pTopFR.y, rimHalf * 0.82, tCol, 0.52);
        pushLineQuad(verts, pTopBL.x, pTopBL.y, pTopFL.x, pTopFL.y, rimHalf, rimCol, previewMode ? 0.60 : 0.92);
        pushLineQuad(verts, pTopFL.x, pTopFL.y, pTopFR.x, pTopFR.y, rimHalf, rimCol, previewMode ? 0.64 : 0.95);
        pushLineQuad(verts, pTopFL.x, pTopFL.y, pBotFL.x, pBotFL.y, rimHalf * 0.72, rimCol, 0.44);
        pushLineQuad(verts, pTopBL.x, pTopBL.y, pBotBL.x, pBotBL.y, rimHalf * 0.65, lTop, 0.42);

        // 6. Flush RhineLab Index_Inlay notch: glows in the ticket's extracted signature pigment!
        double inL = x1 - 0.22, inR = x1 - 0.05;
        if (previewMode) {
            // Scattered brass index inlays along each slab top (like RhineLabUI's physical cassette markers).
            const double frac = static_cast<double>(((cellHash(sl.absRow, sl.laneRel) % 100) + 100) % 100) / 100.0;
            inL = x0 + 0.50 + frac * (x1 - x0 - 1.30);
            inR = inL + 0.17;
        }
        const ProjPt in0 = cam.project(inL, y1, z0 + 0.05);
        const ProjPt in1 = cam.project(inR, y1, z0 + 0.05);
        const ProjPt in2 = cam.project(inR, y1, z1 - 0.03);
        const ProjPt in3 = cam.project(inL, y1, z1 - 0.03);
        const bool isSavedGold = (sl.ticketIdx >= 0);
        const Rgb amberInlayL{126, 94, 56}, amberInlayD{172, 138, 92};
        const Rgb emptyInlayL{226, 220, 211}, emptyInlayD{66, 75, 80};
        const Rgb inCol = lerpRgb(previewMode ? lerpRgb(amberInlayL, amberInlayD, dk)
                                              : (isSavedGold ? lerpRgb(pigInlayL, pigInlayD, dk)
                                                             : lerpRgb(emptyInlayL, emptyInlayD, dk)),
                                  fogRgb, fogAmt * 0.72);
        pushQuad(verts,
                 in0.x, in0.y, inCol, 1.0,
                 in1.x, in1.y, inCol, 1.0,
                 in2.x, in2.y, inCol, 1.0,
                 in3.x, in3.y, inCol, 1.0);

        // 7. Micro titanium fastener pin (diamond quad)
        const ProjPt pin = cam.project(x1 - 0.19, y1 - 0.22, z1);
        const Rgb pinCol = lerpRgb(lerpRgb(pinL, pinD, dk), fogRgb, fogAmt * 0.80);
        const double pr = sl.isSel ? 1.8 : 1.2;
        pushQuad(verts,
                 pin.x, pin.y - pr, pinCol, 0.9,
                 pin.x + pr, pin.y, pinCol, 0.9,
                 pin.x, pin.y + pr, pinCol, 0.9,
                 pin.x - pr, pin.y, pinCol, 0.9);

        // 8. Compute exact projective homography & exact left-column 3D foreground occlusion for the selected slab overlay
        if (sl.isSel) {
            foundSelQuad = true;
            // Evaluate vertical span along the text column (28% from left edge) so foreground slabs shifted right never false-clip text!
            selTextX      = pTopFL.x + (pTopFR.x - pTopFL.x) * 0.28;
            selTopAtTextX = pTopFL.y + (pTopFR.y - pTopFL.y) * 0.28;
            selBotAtTextX = pBotFL.y + (pBotFR.y - pBotFL.y) * 0.28;
            m_activeSlotCenter = QPointF((pTopFL.x + pTopFR.x + pBotFR.x + pBotFL.x) * 0.25,
                                         (pTopFL.y + pTopFR.y + pBotFR.y + pBotFL.y) * 0.25);
            m_activeSlotW = std::max(120.0, std::hypot(pTopFR.x - pTopFL.x, pTopFR.y - pTopFL.y));
            m_activeSlotH = std::max(90.0, std::hypot(pBotFL.x - pTopFL.x, pBotFL.y - pTopFL.y));
            selMatrix = computeHomography(QPointF(pTopFL.x, pTopFL.y),
                                          QPointF(pTopFR.x, pTopFR.y),
                                          QPointF(pBotFR.x, pBotFR.y),
                                          QPointF(pBotFL.x, pBotFL.y),
                                          overlayWidth(), overlayHeight());
            const double emergeFade = previewMode
                ? smooth3((sl.wy - 0.35) / 0.65)
                : ((m_extracting || m_lift.value > 0.35) ? smooth3((sl.wy - 0.45) / 0.65) : 0.0);
            selOverlayOp = std::clamp((1.0 - fogAmt * 0.8) * emergeFade, 0.0, 1.0);
        } else if (foundSelQuad && sl.laneRel == 0) {
            // Same-lane foreground slab drawn AFTER sl.isSel -> exact edge-ray intersection at selTextX!
            const double segDx = pTopFR.x - pTopFL.x;
            if (segDx > 2.0 && selTextX >= pTopFL.x && selTextX <= pTopFR.x) {
                const double t = (selTextX - pTopFL.x) / segDx;
                const double occY = pTopFL.y + (pTopFR.y - pTopFL.y) * t;
                if (occY < selBotAtTextX) {
                    blockingTopY = std::min(blockingTopY, occY);
                }
            }
        }

        // 9. Exact screen-space hit picking polygon for EVERY visible slab (base-to-top to prevent hover flicker!)
        const ProjPt pBaseFL = cam.project(x0, sl.baseWy, z1);
        const ProjPt pBaseFR = cam.project(x1, sl.baseWy, z1);
        const ProjPt pBaseBL = cam.project(x0, sl.baseWy, z0);
        m_hitPolys.push_back({sl.ticketIdx, sl.laneRel, sl.absRow, {
            QPointF(pTopBL.x, pTopBL.y),
            QPointF(pTopBR.x, pTopBR.y),
            QPointF(pTopFR.x, pTopFR.y),
            QPointF(pBaseFR.x, std::max(pBotFR.y, pBaseFR.y)),
            QPointF(pBaseFL.x, std::max(pBotFL.y, pBaseFL.y)),
            QPointF(pBaseBL.x, std::max(pBotBL.y, pBaseBL.y))
        }});
    }

    // Subtle photographic .archive-atmosphere studio mist veil (smooth radial brand falloff — ZERO box seams!)
    const Rgb mCol = lerpRgb(fogL, fogD, m_themeBlend);
    const double topMistA = 0.72 + (0.86 - 0.72) * m_themeBlend;
    pushQuad(verts, 0, 0, mCol, topMistA, W, 0, mCol, topMistA, W, H * 0.42, mCol, 0.0, 0, H * 0.42, mCol, 0.0);
    const double botMistA = 0.80 + (0.92 - 0.80) * m_themeBlend;
    pushQuad(verts, 0, H * 0.72, mCol, 0.0, W, H * 0.72, mCol, 0.0, W, H, mCol, botMistA, 0, H, mCol, botMistA);

    // Smooth radial top-left brand halo (no rectangular clip edge!)
    const double brandCx = W * 0.12, brandCy = H * 0.14;
    const double brandRx = W * 0.34, brandRy = H * 0.30;
    const double brandA = 0.66 + (0.74 - 0.66) * m_themeBlend;
    constexpr int kFan = 20;
    for (int i = 0; i < kFan; ++i) {
        const double a0 = (i * 6.283185307179586) / kFan;
        const double a1 = ((i + 1) * 6.283185307179586) / kFan;
        pushTri(verts,
                brandCx, brandCy, mCol, brandA,
                brandCx + std::cos(a0) * brandRx, brandCy + std::sin(a0) * brandRy, mCol, 0.0,
                brandCx + std::cos(a1) * brandRx, brandCy + std::sin(a1) * brandRy, mCol, 0.0);
    }

    {
        std::lock_guard<std::mutex> lock(m_meshMutex);
        m_pendingVerts.swap(verts);
        m_meshDirty = true;
    }

    if (foundSelQuad) {
        double clipH = overlayHeight();
        if (!m_extracting && blockingTopY < selBotAtTextX && (selBotAtTextX - selTopAtTextX) > 8.0) {
            const double frac = std::clamp((blockingTopY - selTopAtTextX) / (selBotAtTextX - selTopAtTextX), 0.0, 1.0);
            clipH = frac * overlayHeight();
        }
        emitOverlayIfChanged(selMatrix, selOverlayOp, clipH);
    } else {
        emitOverlayIfChanged(QMatrix4x4(), 0.0, 0.0);
    }
}

QSGNode *RhineArchiveItem::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) {
    auto *node = static_cast<QSGGeometryNode *>(oldNode);
    if (!node) {
        node = new QSGGeometryNode();
        auto *geom = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0);
        geom->setDrawingMode(QSGGeometry::DrawTriangles);
        node->setGeometry(geom);
        node->setFlag(QSGNode::OwnsGeometry);
        node->setMaterial(new QSGVertexColorMaterial());
        node->setFlag(QSGNode::OwnsMaterial);
    }

    std::lock_guard<std::mutex> lock(m_meshMutex);
    if (m_meshDirty) {
        auto *geom = node->geometry();
        const int n = static_cast<int>(m_pendingVerts.size());
        if (geom->vertexCount() != n) {
            geom->allocate(n);
        }
        if (n > 0) {
            std::copy(m_pendingVerts.begin(), m_pendingVerts.end(), geom->vertexDataAsColoredPoint2D());
        }
        m_meshDirty = false;
        node->markDirty(QSGNode::DirtyGeometry);
    }
    return node;
}

} // namespace luma
