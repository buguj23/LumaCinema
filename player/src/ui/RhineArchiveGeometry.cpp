#include "ui/RhineArchiveItem.hpp"
#include "ui/RhineArchivePrivate.hpp"

#include <QSGGeometry>
#include <algorithm>
#include <array>
#include <cmath>

namespace luma {

using namespace detail;

namespace {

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


} // namespace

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
    const double fovRad = 7.4 * kDegToRad;
    cam.focalY = (height * 0.5) / std::tan(fovRad * 0.5);
    cam.cx = width * 0.44;
    cam.cy = height * 0.53;
    return cam;
}


void RhineArchiveItem::rebuildSceneGeometry() {
    const double W = width();
    const double H = height();
    if (W <= 10.0 || H <= 10.0) return;

    m_themeLatest.clear();
    const CameraBasis cam = buildCamera(W, H);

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
    const Rgb aoL{118, 100, 82}, aoD{8, 12, 15};
    const Rgb rimL{255, 253, 249}, rimD{126, 138, 144};
    const Rgb inlaySelL{176, 134, 78}, inlaySelD{208, 172, 112};
    const Rgb pinL{142, 136, 128}, pinD{166, 176, 178};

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
            double lift = baseLift + (m_extracting && isSel ? (waveLift * 0.25) : waveLift);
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
        const double aoBaseAlpha = (1.0 - fogAmt) * (0.50 + (0.60 - 0.50) * dk);
        pushQuad(verts,
                 pTopFL.x, pTopFL.y, aoCol, 0.0,
                 pTopFR.x, pTopFR.y, aoCol, 0.0,
                 pAoR.x,   pAoR.y,   aoCol, aoBaseAlpha,
                 pAoL.x,   pAoL.y,   aoCol, aoBaseAlpha);

        // 2. Front broad frosted polymer face (+Z) — physical studio key-light illumination catching every rising wave crest!
        // Stored ticket slabs (sl.ticketIdx >= 0) wear their ticket's extracted film signature color!
        const bool hasTicketPigment = (sl.ticketIdx >= 0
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
        const Rgb baseFT = lerpRgb(frontTopL, frontTopD, dk);
        const Rgb baseFM = lerpRgb(frontMidL, frontMidD, dk);
        const Rgb baseFB = lerpRgb(frontBotL, frontBotD, dk);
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
        if (sl.isSel && (m_extracting || m_lift.value > 0.35) && sl.wy > 0.45) {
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
        const Rgb baseLT = lerpRgb(leftCapTL, leftCapTD, dk);
        const Rgb selLCol = hasTicketPigment ? lerpRgb(lerpRgb(pigLeftL, pigLeftD, dk), studioHi, elevLight * 0.20)
                                             : lerpRgb(leftSelL, leftSelD, dk);
        const Rgb lTop = lerpRgb(hasTicketPigment ? selLCol : lerpRgb(baseLT, selLCol, elevLight * 0.85), fogRgb, fogAmt);
        const Rgb lBot = lerpRgb(hasTicketPigment ? lerpRgb(selFB, lerpRgb(leftCapBL, leftCapBD, dk), 0.35)
                                                  : lerpRgb(leftCapBL, leftCapBD, dk),
                                 fogRgb, fogAmt * 0.90);
        pushQuad(verts,
                 pTopBL.x, pTopBL.y, lTop, 1.0,
                 pTopFL.x, pTopFL.y, lTop, 1.0,
                 pBotFL.x, pBotFL.y, lBot, 1.0,
                 pBotBL.x, pBotBL.y, lBot, 1.0);

        // 4. Luminous frosted top chamfer face (+Y) catching studio key-light & ticket pigment
        const Rgb baseTop = lerpRgb(topLightL, topLightD, dk);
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
                                            : lerpRgb(topGrooveL, topGrooveD, dk);
        const Rgb grCol = lerpRgb(grBase, fogRgb, std::min(1.0, fogAmt * 0.85 + (hasTicketPigment ? 0.08 : 0.25)));
        pushQuad(verts,
                 g0.x, g0.y, grCol, 1.0,
                 g1.x, g1.y, grCol, 1.0,
                 g2.x, g2.y, grCol, 1.0,
                 g3.x, g3.y, grCol, 1.0);

        // 5. Specular top lip rim + sub-pixel anti-aliased silhouette feathering (eliminates diagonal stair-stepping!)
        const Rgb rimCol = lerpRgb(hasTicketPigment ? lerpRgb(pigRimL, pigRimD, dk) : lerpRgb(rimL, rimD, dk),
                                   fogRgb, fogAmt * 0.86);
        const double rimHalf = sl.isSel ? 0.85 : (hasTicketPigment ? 0.68 : 0.56);
        pushLineQuad(verts, pTopBL.x, pTopBL.y, pTopBR.x, pTopBR.y, rimHalf * 0.82, tCol, 0.52);
        pushLineQuad(verts, pTopBR.x, pTopBR.y, pTopFR.x, pTopFR.y, rimHalf * 0.82, tCol, 0.52);
        pushLineQuad(verts, pTopBL.x, pTopBL.y, pTopFL.x, pTopFL.y, rimHalf, rimCol, 0.92);
        pushLineQuad(verts, pTopFL.x, pTopFL.y, pTopFR.x, pTopFR.y, rimHalf, rimCol, 0.95);
        pushLineQuad(verts, pTopFL.x, pTopFL.y, pBotFL.x, pBotFL.y, rimHalf * 0.72, rimCol, 0.44);
        pushLineQuad(verts, pTopBL.x, pTopBL.y, pBotBL.x, pBotBL.y, rimHalf * 0.65, lTop, 0.42);

        // 6. Flush RhineLab Index_Inlay notch: glows in the ticket's extracted signature pigment!
        const ProjPt in0 = cam.project(x1 - 0.22, y1, z0 + 0.05);
        const ProjPt in1 = cam.project(x1 - 0.05, y1, z0 + 0.05);
        const ProjPt in2 = cam.project(x1 - 0.05, y1, z1 - 0.03);
        const ProjPt in3 = cam.project(x1 - 0.22, y1, z1 - 0.03);
        const bool isSavedGold = (sl.ticketIdx >= 0);
        const Rgb emptyInlayL{226, 220, 211}, emptyInlayD{66, 75, 80};
        // Gold tickets get a soft metallic warm glint (spatial + motion-driven, static under reducedMotion)
        const double glintPhase = m_reducedMotion ? 0.5 : (0.5 + 0.5 * std::sin(m_clock * 1.4 - x0 * 0.55));
        const Rgb goldBase = lerpRgb(Rgb{226, 182, 104}, Rgb{238, 198, 122}, static_cast<float>(glintPhase * (1.0 - dk)));
        const Rgb goldTinted = lerpRgb(pigInlayL, pigInlayD, dk);
        const Rgb goldInCol = lerpRgb(goldTinted, goldBase, 0.42);
        const Rgb inCol = lerpRgb(isSavedGold ? goldInCol
                                              : lerpRgb(emptyInlayL, emptyInlayD, dk),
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
            const double emergeFade = (m_extracting || m_lift.value > 0.35) ? smooth3((sl.wy - 0.45) / 0.65) : 0.0;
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


} // namespace luma
