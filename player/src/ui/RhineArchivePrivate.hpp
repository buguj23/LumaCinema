#pragma once

namespace luma::detail {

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


} // namespace luma::detail
