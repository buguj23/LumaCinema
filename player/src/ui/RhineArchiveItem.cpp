#include "ui/RhineArchiveItem.hpp"
#include "ui/RhineArchivePrivate.hpp"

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

using namespace detail;

namespace {

// Decryption timeline constants (src/decryption.ts, accelerated smoothly for crisp interactive UX)
constexpr double kDecryptStart = 34.12;
constexpr double kDecryptEnd = 39.56;
constexpr double kDecryptRate = 9.5; // ~0.57s full diagonal scan + frost clear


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
    if (std::abs(m_lift.value - kRestLift) > 0.003 || std::abs(m_lift.velocity) > 0.005) return true;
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
    const double liftTarget = m_extracting ? kInspectionLift : kRestLift;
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
