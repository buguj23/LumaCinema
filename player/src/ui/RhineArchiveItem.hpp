#pragma once

#include <QColor>
#include <QHash>
#include <QMatrix4x4>
#include <QPointF>
#include <QQuickItem>
#include <qqmlregistration.h>
#include <QSGGeometry>
#include <QVariantMap>
#include <QVector>

#include <array>
#include <mutex>
#include <vector>

namespace luma {

// GPU-batched 3D frosted polymer architectural archive matrix (1:1 port of LBEILC/RhineLabUI).
// Renders ~320 perspective-projected cassettes in a single QSGGeometryNode draw call
// with zero software Canvas rasterization and full 60fps physical springs & waves.
class RhineArchiveItem : public QQuickItem {
    Q_OBJECT
    QML_NAMED_ELEMENT(RhineArchiveItem)
    Q_PROPERTY(bool darkTheme READ darkTheme WRITE setDarkTheme NOTIFY darkThemeChanged)
    Q_PROPERTY(int ticketCount READ ticketCount WRITE setTicketCount NOTIFY ticketCountChanged)
    Q_PROPERTY(int selectedIndex READ selectedIndex WRITE setSelectedIndex NOTIFY selectedIndexChanged)
    Q_PROPERTY(int columnGroup READ columnGroup WRITE setColumnGroup NOTIFY columnGroupChanged)
    Q_PROPERTY(QVariantList activeBarcode READ activeBarcode WRITE setActiveBarcode NOTIFY activeBarcodeChanged)
    Q_PROPERTY(QVariantList ticketColors READ ticketColors WRITE setTicketColors NOTIFY ticketColorsChanged)
    Q_PROPERTY(int hoveredIndex READ hoveredIndex NOTIFY hoveredIndexChanged)
    Q_PROPERTY(bool reducedMotion READ reducedMotion WRITE setReducedMotion NOTIFY reducedMotionChanged)
    Q_PROPERTY(bool animEnabled READ animEnabled WRITE setAnimEnabled NOTIFY animEnabledChanged)
    Q_PROPERTY(qreal previewLift READ previewLift WRITE setPreviewLift NOTIFY previewLiftChanged)
    Q_PROPERTY(bool extracting READ extracting NOTIFY extractingChanged)
    Q_PROPERTY(bool dragging READ dragging NOTIFY draggingChanged)
    Q_PROPERTY(qreal themeBlend READ themeBlend NOTIFY themeBlendChanged)
    Q_PROPERTY(QMatrix4x4 selectedTransform READ selectedTransform NOTIFY selectedOverlayChanged)
    Q_PROPERTY(qreal selectedOverlayOpacity READ selectedOverlayOpacity NOTIFY selectedOverlayChanged)
    Q_PROPERTY(qreal selectedOverlayClipHeight READ selectedOverlayClipHeight NOTIFY selectedOverlayChanged)
    Q_PROPERTY(qreal decryptClarity READ decryptClarity NOTIFY decryptStateChanged)
    Q_PROPERTY(qreal decryptMarkers READ decryptMarkers NOTIFY decryptStateChanged)
    Q_PROPERTY(qreal decryptPoint READ decryptPoint NOTIFY decryptStateChanged)
    Q_PROPERTY(qreal decryptLineA0 READ decryptLineA0 NOTIFY decryptStateChanged)
    Q_PROPERTY(qreal decryptLineA1 READ decryptLineA1 NOTIFY decryptStateChanged)
    Q_PROPERTY(qreal decryptLineB0 READ decryptLineB0 NOTIFY decryptStateChanged)
    Q_PROPERTY(qreal decryptLineB1 READ decryptLineB1 NOTIFY decryptStateChanged)
    Q_PROPERTY(QString decryptPhase READ decryptPhase NOTIFY decryptStateChanged)
    Q_PROPERTY(qreal overlayWidth READ overlayWidth CONSTANT)
    Q_PROPERTY(qreal overlayHeight READ overlayHeight CONSTANT)

public:
    explicit RhineArchiveItem(QQuickItem *parent = nullptr);
    ~RhineArchiveItem() override = default;

    bool darkTheme() const { return m_darkTarget; }
    void setDarkTheme(bool dark);

    int ticketCount() const { return m_ticketCount; }
    void setTicketCount(int count);

    int selectedIndex() const { return m_selectedIndex; }
    void setSelectedIndex(int idx);

    int columnGroup() const { return m_columnGroup; }
    void setColumnGroup(int col);

    QVariantList activeBarcode() const { return m_activeBarcode; }
    void setActiveBarcode(const QVariantList &bc);

    QVariantList ticketColors() const { return m_ticketColors; }
    void setTicketColors(const QVariantList &cols);

    int hoveredIndex() const { return m_hoveredIndex; }
    bool reducedMotion() const { return m_reducedMotion; }
    void setReducedMotion(bool rm);

    bool animEnabled() const { return m_animEnabled; }
    void setAnimEnabled(bool en);

    qreal previewLift() const { return m_previewLift; }
    void setPreviewLift(qreal v);

    bool extracting() const { return m_extracting; }
    bool dragging() const { return m_dragging; }
    qreal themeBlend() const { return m_themeBlend; }

    QMatrix4x4 selectedTransform() const { return m_selectedTransform; }
    qreal selectedOverlayOpacity() const { return m_selectedOverlayOpacity; }
    qreal selectedOverlayClipHeight() const { return m_selectedClipHeight; }

    qreal decryptClarity() const { return m_decClarity; }
    qreal decryptMarkers() const { return m_decMarkers; }
    qreal decryptPoint() const { return m_decPoint; }
    qreal decryptLineA0() const { return m_decA0; }
    qreal decryptLineA1() const { return m_decA1; }
    qreal decryptLineB0() const { return m_decB0; }
    qreal decryptLineB1() const { return m_decB1; }
    QString decryptPhase() const { return m_decPhase; }

    qreal overlayWidth() const { return 300.0; }
    qreal overlayHeight() const { return 222.0; }

    Q_INVOKABLE void triggerEntranceWave();
    Q_INVOKABLE void receiveIncomingTicket();
    Q_INVOKABLE void emitSelectionRipple(int targetRow, int targetLane);
    Q_INVOKABLE void impulseScrollWave(qreal deltaRows, int directionHint);
    Q_INVOKABLE QVariantMap activeSlotScreenPos() const;
    Q_INVOKABLE void forceSnap(int idx, int col);
    Q_INVOKABLE void setPointerNormalized(qreal nx, qreal ny);
    Q_INVOKABLE int hitTestTicket(qreal x, qreal y) const;
    Q_INVOKABLE void beginPlaneDrag(qreal x, qreal y, qreal timeMs);
    Q_INVOKABLE QVariantMap updatePlaneDrag(qreal x, qreal y, qreal timeMs);
    Q_INVOKABLE void endPlaneDrag(qreal timeMs, bool withMomentum);
    Q_INVOKABLE void cancelMomentum();
    Q_INVOKABLE void startExtraction(int ticketIdx);
    Q_INVOKABLE void cancelExtraction();
    Q_INVOKABLE void wakeAnimation();

signals:
    void darkThemeChanged();
    void ticketCountChanged();
    void selectedIndexChanged();
    void columnGroupChanged();
    void activeBarcodeChanged();
    void ticketColorsChanged();
    void hoveredIndexChanged();
    void reducedMotionChanged();
    void animEnabledChanged();
    void previewLiftChanged();
    void extractingChanged();
    void draggingChanged();
    void themeBlendChanged();
    void selectedOverlayChanged();
    void decryptStateChanged();
    void extractionCompleted(int ticketIdx);
    void draggedSelectionStep(int newTicketIdx, int newColumnGroup);

protected:
    QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *data) override;
    void geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) override;
    void timerEvent(QTimerEvent *ev) override;

private:
    struct Spring {
        double value = 0.0;
        double velocity = 0.0;
    };
    struct WavePulse {
        double row = 0.0;
        double lane = 0.0;
        double startTime = 0.0;
        double strength = 0.78;
        double dir = 0.0;   // 0 = radial ripple, +1 = front->back scroll crest, -1 = back->front
    };
    struct DragSample {
        double lane = 0.0;
        double row = 0.0;
        double timeMs = 0.0;
    };
    struct HitPoly {
        int ticketIdx = -1;
        int laneRel = 0;
        int absRow = 0;
        std::array<QPointF, 6> pts;
    };
    struct LaneScrollWave {
        int originLane = 0;
        double originRow = 0.0;
        double startTime = 0.0;
        double dir = 1.0;
        double strength = 1.0;
        double glideRows = 5.0;
        bool laneKicked[8] = {false, false, false, false, false, false, false, false};
    };
    struct Vec3 {
        double x = 0.0, y = 0.0, z = 0.0;
    };
    struct ProjPt {
        double x = 0.0, y = 0.0, d = 0.0;
    };
    struct CameraBasis {
        Vec3 pos, fwd, right, up;
        double focalY = 1.0, cx = 0.0, cy = 0.0;
        ProjPt project(double wx, double wy, double wz) const;
    };

    static void damp(Spring &s, double target, double rate, double dt);
    static double smooth5(double t);
    static double smooth3(double t);
    static double bell(double x, double width);
    static double archiveWave(double row, double lane, double scanT);
    static double baselineSelectionWave(double distance, double age);
    static double idleWave(double row, double lane, double t);
    static QMatrix4x4 computeHomography(const QPointF &tl, const QPointF &tr,
                                        const QPointF &br, const QPointF &bl,
                                        double srcW, double srcH);

    CameraBasis buildCamera(double width, double height) const;
    double sampleThemeWave(int absRow, int laneRel, double now);
    void updateThemeBackground(double now);
    void updateDecryption(double dt);
    void stepSimulation(double dt);
    void startLoopIfNeeded();
    void stopLoop();
    bool hasPendingMotion() const;
    static int ticketLoopPeriod(int ticketCount);
    static int ticketSlotRow(int ticketIdx);
    static int rowToTicketIdx(int absRow, int ticketCount);
    static int nearestSlotRowForTicket(int ticketIdx, int ticketCount, double refRow);
    void scheduleStaggeredLaneRails(double targetRow, int originLane);
    void snapAllLaneRails(double row);
    void syncHoverFromPointer();
    void updateDragSelection(double laneCells, double rowCells);
    void rebuildSceneGeometry();
    void emitOverlayIfChanged(const QMatrix4x4 &m, double opacity, double clipH);

    // State
    bool m_darkTarget = true;
    bool m_themeInitialized = false;
    double m_themeStart = -10.0;
    double m_themeBgFrom = 1.0;
    int m_themeOriginRow = 0;
    int m_themeOriginLane = 0;
    QHash<qint64, double> m_themeFrom;
    QHash<qint64, double> m_themeLatest;
    qreal m_themeBlend = 1.0;

    int m_ticketCount = 0;
    int m_selectedIndex = 0;
    int m_columnGroup = 0;
    QVariantList m_activeBarcode;
    std::vector<QColor> m_barcodeColors;
    QVariantList m_ticketColors;
    std::vector<QColor> m_ticketPalette;
    int m_hoveredIndex = -1;
    bool m_reducedMotion = false;
    bool m_animEnabled = true;
    qreal m_previewLift = 0.0;

    // Clocks & timer
    int m_timerId = 0;
    qint64 m_lastTickNs = 0;
    double m_clock = 0.0;
    double m_lastInteraction = 0.0;
    double m_scanTime = 100.0;   // > 26.35 means inactive
    double m_scanBlend = 0.0;
    double m_idleGain = 0.0;
    double m_pulseGain = 1.0;

    // Springs matching LBEILC/RhineLabUI src/scene.ts + staggered per-lane rail springs (-3..+4)
    Spring m_shoulder{0.0, 0.0};
    Spring m_laneFocus{0.0, 0.0};
    Spring m_rail{0.0, 0.0};
    Spring m_columnTrack{0.0, 0.0};
    Spring m_lift{0.0, 0.0};
    std::array<Spring, 8> m_laneRails{};
    std::array<double, 8> m_laneRailTarget{};
    std::array<double, 8> m_laneRailPendingTarget{};
    std::array<double, 8> m_laneRailActivateAt{};
    std::array<double, 8> m_laneWaveStart{};     // Timestamp when this lane's ~1.25s multi-segment wave started
    std::array<double, 8> m_laneWaveAmp{};       // Peak amplitude for this lane's active wave
    std::array<double, 8> m_laneWavePhase{};     // Continuous traveling phase along the lane
    std::array<double, 8> m_laneWaveDir{};       // +1 or -1 alternating counter-flow direction
    Spring m_pointerX{0.0, 0.0};
    Spring m_pointerY{0.0, 0.0};
    double m_targetPointerX = 0.0;
    double m_targetPointerY = 0.0;
    // Per-lane independent smooth hover gain & row spring (ZERO 1-frame snap when crossing between lanes!)
    bool m_hasHoverSlab = false;
    int m_hoverLane = 0;
    int m_hoverAbsRow = 0;
    std::array<double, 8> m_laneHoverGain{};
    std::array<Spring, 8> m_laneHoverRow{};
    bool m_pointerInside = false;
    double m_lastPointerScreenX = -1.0;
    double m_lastPointerScreenY = -1.0;
    std::vector<LaneScrollWave> m_laneScrollWaves;
    QPointF m_activeSlotCenter{0.0, 0.0};
    double m_activeSlotW = 240.0;
    double m_activeSlotH = 180.0;

    QHash<int, double> m_hoverLifts;
    std::vector<WavePulse> m_waves;

    // Direct drag + inertia momentum (src/archive-drag.ts)
    bool m_dragging = false;
    bool m_dragMoved = false;
    double m_dragStartX = 0.0;
    double m_dragStartY = 0.0;
    double m_dragStartLaneCells = 0.0;
    double m_dragStartRowCells = 0.0;
    double m_dragInvLX = 0.0, m_dragInvLY = 0.0;
    double m_dragInvRX = 0.0, m_dragInvRY = 0.0;
    bool m_dragInvValid = false;
    double m_dragLastMotionMs = -1e9;
    double m_dragPrevX = 0.0, m_dragPrevY = 0.0;
    double m_dragDirX = 0.0, m_dragDirY = 0.0;
    std::vector<DragSample> m_dragSamples;
    int m_lastDragRowIdx = -1;
    int m_lastDragColIdx = -1;
    int m_dragOriginLane = 0;

    struct AxisMomentum {
        double value = 0.0;
        double velocity = 0.0;
        double target = 0.0;
        int phase = 0; // 0=idle, 1=coasting, 2=snapping
        void step(double dt, bool coasting);
    };
    bool m_momentumActive = false;
    AxisMomentum m_momLane;
    AxisMomentum m_momRow;

    // Extraction & decryption (src/decryption.ts)
    bool m_extracting = false;
    int m_extractTicketIdx = -1;
    int m_extractAbsRow = 0;
    bool m_extractFired = false;
    double m_extractElapsed = 0.0;
    double m_decClarity = 0.0;
    double m_decMarkers = 0.0;
    double m_decPoint = 0.0;
    double m_decA0 = 0.0, m_decA1 = 0.0;
    double m_decB0 = 0.0, m_decB1 = 0.0;
    QString m_decPhase = QStringLiteral("waiting");

    // Selected slab projective transform & hit polygons (GUI thread only)
    QMatrix4x4 m_selectedTransform;
    qreal m_selectedOverlayOpacity = 0.0;
    qreal m_selectedClipHeight = 222.0;
    mutable std::vector<HitPoly> m_hitPolys;

    // Thread-safe vertex snapshot handed to updatePaintNode() on the Scene Graph thread
    mutable std::mutex m_meshMutex;
    std::vector<QSGGeometry::ColoredPoint2D> m_scratchVerts;
    std::vector<QSGGeometry::ColoredPoint2D> m_pendingVerts;
    bool m_meshDirty = false;
    int m_activeIntervalMs = 16;
};

} // namespace luma
