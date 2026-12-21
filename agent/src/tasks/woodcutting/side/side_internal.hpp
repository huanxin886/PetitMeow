#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/nav/woodcut_side.hpp"
#include "petit/network_recovery.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit::nav::side_detail {

inline constexpr double kPi = 3.14159265358979323846;

inline constexpr int kLineHalf = 3;
inline constexpr int kFlankGap = 6;
inline constexpr int kFlankW = 14;
inline constexpr double kContrastMin = 8.0;
inline constexpr double kChromaGainMin = 8.0;
inline constexpr double kFlankSameMax = 10.0;
inline constexpr double kFlankLDiffMax = 30.0;
inline constexpr double kFlankWarmA = 2.0;
inline constexpr double kFlankWarmB = 8.0;
inline constexpr double kFlankGreenMax = -4.0;
inline constexpr double kFlankRelLMax = 0.75;
inline constexpr double kFlankDifferMin = 12.0;
inline constexpr double kFlankRelDark = 0.6;
inline constexpr double kShadeLMax = 70.0;
inline constexpr double kShadeHueMax = 35.0;
inline constexpr double kShadeChromaLo = 0.3;
inline constexpr double kShadeChromaHi = 0.95;
inline constexpr double kShadeBMin = 8.0;
inline constexpr double kShadeLineChroma = 0.8;
inline constexpr int kCandsPerCol = 3;
inline constexpr double kFitTol = 4.0;
inline constexpr double kSlopeMax = 0.25;
inline constexpr double kFeetRangeLo = -80.0;
inline constexpr double kFeetRangeHi = 95.0;
inline constexpr int kMinInliers = 8;
inline constexpr int kGapEndBins = 4;
inline constexpr double kBridgePx = 300.0;
inline constexpr double kBridgeFreePx = 64.0;
inline constexpr double kBridgeOccFrac = 0.5;
inline constexpr double kOccludedFrac = 0.4;
inline constexpr float kTexOcc = 9.0f;
inline constexpr int kVertSearch = 220;
inline constexpr double kVertMinFrac = 0.5;
inline constexpr int kHiddenTurnExtra = 160;
inline constexpr int kTexRowY0 = 250;
inline constexpr int kTexRowY1 = 690;

inline constexpr double kPitchSlope = (kSidePitchRoad - kSidePitchTile) / kSideTileDy;

// 运行期决策/步进常量（公共阈值复用 woodcut_side.hpp 中 kSide*）。
inline constexpr double kSideYawTolDeg = 1.5;
inline constexpr double kSideYawAlignDeg = 1.0;
inline constexpr int kSideYawFlipGiveup = 3;
inline constexpr double kSideRailTolPx = 22.0;
inline constexpr double kSideRailFlipTolPx = 40.0;
inline constexpr int kSideAlignTries = 4;
inline constexpr double kSideCruisePx = 220.0;
inline constexpr double kSideCreepPx = 70.0;
inline constexpr double kSideWalkCapPx = 320.0;
inline constexpr double kSideCornerWalkCapPx = 200.0;
inline constexpr double kSideCornerShortPx = 60.0;
inline constexpr double kSideCornerNudgePx = 35.0;
inline constexpr int kSideCornerTries = 3;
inline constexpr double kSideBlindCornerPx = 320.0;
inline constexpr double kSideUnsureLookPx = 110.0;
inline constexpr double kSideStepFirstS = 0.20;
inline constexpr double kSideStepFixMinS = 0.22;
inline constexpr double kSideStepFixMoreS = 0.08;
inline constexpr double kSideStepOnPx = 60.0;
inline constexpr double kSideStepOnLoPx = 35.0;
inline constexpr double kSideStepOnHiPx = 95.0;
inline constexpr double kSideReturnTolPx = 20.0;
inline constexpr double kSideWalkDeadS = 0.08;
inline constexpr double kSideStandGlidePx = 16.0;
inline constexpr double kSideStuckMinS = 0.10;
inline constexpr double kSideStuckPx = 4.0;
inline constexpr int kSideStuckTries = 2;
inline constexpr double kSideStuckChopPx = 50.0;
inline constexpr double kSideLearnMinS = 0.35;
inline constexpr double kSideLearnMinFrac = 0.60;
inline constexpr double kSideLearnMaxStep = 0.15;

struct LabPixelF {
    float L = 0.0f;
    float A = 0.0f;
    float B = 0.0f;
};

struct ProfileEval {
    std::vector<double> score;
    std::vector<std::uint8_t> valid;
};

struct LineFitResult {
    double y0 = 0.0;
    double k = 0.0;
    std::vector<std::pair<double, double>> inliers;
};

Image resize_to_norm_720(const ImageView& src);
const std::vector<std::uint8_t>& side_hud_mask();
const std::vector<int>& side_road_bins();
std::vector<std::uint8_t> compute_lab_u8(const ImageView& bgr);
std::vector<float> compute_texture(const ImageView& bgr);
ProfileEval eval_profile_1d(const std::vector<LabPixelF>& prof);
bool is_occluded_bin(const std::vector<float>& tex,
                     const std::vector<std::uint8_t>& hudm,
                     int x0,
                     int x1,
                     double yc);
std::pair<double, std::optional<double>> detect_vertical_road(const std::vector<std::uint8_t>& lab,
                                                              double x_lo_f,
                                                              double x_hi_f,
                                                              double y_from,
                                                              double y_to,
                                                              int step = 6);
std::optional<LineFitResult> fit_side_road_line(const std::vector<std::pair<double, double>>& pts);
SideRoadEnd scan_side_end(std::string_view side,
                          double y0,
                          double k,
                          const std::set<int>& road_cols,
                          const std::vector<float>& tex,
                          const std::vector<std::uint8_t>& hudm);

std::optional<double> side_grid_skew_deg(const ImageView& frame, const CoordMapper* mapper);

class SideWoodRun {
public:
    SideWoodRun(TaskContext& c, const AutoWoodcuttingConfig& config);
    bool run();

private:
    enum class StepOutcome { Continue, Completed, Failed };

    double now() const;
    bool stopped() const;
    bool custom_deadline_reached() const;
    bool finish_stop_if_deadline();
    void wait(double s);
    Image capture();
    bool fail(std::string_view what);
    bool complete(const std::string& reason);
    void break_vo();

    int drag_yaw_deg(double deg, bool damped, std::optional<double> ppd_override = std::nullopt);
    void quarter_turn(int k);
    void align_grid_yaw(int max_iters = 6, double tol_deg = 4.0);
    std::optional<double> sight_skew(const SideSight& s) const;
    void align_yaw(int max_iters = 5);
    bool startup();
    void walk_lateral(double px_screen);
    void step_vertical(double dy_up_pos, double lo = 0.10, double hi = 0.45);
    void learn_speed(double measured_dx, bool vo_ok);
    void count_walked();
    bool return_to_road();
    StepOutcome chop_tile(SideTileRec* tile);

    StepOutcome do_turn(const SideEndRec& corner);
    StepOutcome verify_turn(bool ok);
    StepOutcome step();

    TaskContext& ctx;
    const AutoWoodcuttingConfig& cfg;
    VirtualJoystick joy;
    Rect safe;
    int width = 0;
    int height = 0;
    double scale = 1.0;
    double deadline = 0.0;
    NetworkReconnectGuard net_guard_{};
    SideRouteState state;
    double lat_speed_ = kSideLatSpeedInit;
    double vert_speed_ = kSideVertSpeedInit;
    Image prev_frame_;
    std::optional<SideSight> prev_sight_;
    bool has_last_walk_ = false;
    double last_walk_s0_ = 0.0;
    double last_walk_px_ = 0.0;
    double last_walk_dur_ = 0.0;
};

} // namespace petit::nav::side_detail
