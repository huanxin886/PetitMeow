#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/ort_session.hpp"
#include "petit/resource_resolver.hpp"

namespace petit {

// 5-class view-generalized segmentation result (upstream MaaPetit PR #787 chop_viewgen_seg.onnx).
// Class indices: 0=background, 1=white_line, 2=inland_water, 3=tilled_soil, 4=chop_tile.
struct ChopViewGenSegResult {
    Image white_line_mask; // Gray8 (0/255)
    Image water_mask;      // Gray8 (0/255)
    Image soil_mask;       // Gray8 (0/255)
    Image chop_tile_mask;  // Gray8 (0/255)
    int white_line_px = 0;
    int water_px = 0;
    int soil_px = 0;
    int chop_tile_px = 0;
    int grid_width = 0;
    int grid_height = 0;
    int src_width = 0;
    int src_height = 0;
    bool from_onnx = false;
};

// Single detected chop-tile station in canonical 1280x720 low-angle backward view.
struct LowAngleTile {
    int side = 0; // -1 = left, +1 = right
    double cx = 0.0;
    double cy = 0.0;
    double dx_from_feet = 0.0;
    int area = 0;
    Rect bbox{};
};

// Low-angle backward-walk observation extracted from 5-class segmentation masks (1280x720).
struct LowAngleObs {
    bool valid_rail = false;
    bool has_stub = false;
    double rail_x_at_feet = 640.0;
    double rail_x_at_bottom = 640.0;
    double rail_angle_deg = 0.0; // Screen-space tilt (+ = rail leans right as y increases)
    int rail_fit_rows = 0;
    bool bottom_continues = false;

    int branch_side = 0; // -1 = left branch, +1 = right branch, 0 = none
    int turn_sign = 0;   // +1 = CW camera drag, -1 = CCW camera drag (right -> -1, left -> +1)
    int branch_px = 0;

    bool dead_end = false;
    int white_line_px = 0;
    int bottom_soil_px = 0;
    int wl_y_max = 0;

    std::vector<LowAngleTile> tiles;
    std::optional<LowAngleTile> ready_tile;
    std::optional<LowAngleTile> approach_tile;
};

// Anti-re-chop visual memory for low-angle backward walking (PR #787).
// Tracks recently chopped tiles as they scroll upward (`cy` decreases) while walking backward.
class BackwardChopMemory {
public:
    struct Entry {
        int side = 0; // -1 left, +1 right
        double pred_dx = 0.0;
        double pred_cy = 0.0;
        int missed_frames = 0;
    };

    static constexpr double kStationaryDyPx = 52.0;
    static constexpr double kUpwardMaxPx = 135.0;
    static constexpr double kDownwardTolPx = 24.0;
    static constexpr double kLateralTolPx = 145.0;
    static constexpr double kSameRowAbsorbDyPx = 44.0;
    static constexpr double kForgetY = 420.0;
    static constexpr double kStepBackwardProgressPx = 62.0;

    void reset() noexcept { entries_.clear(); }
    void remember_chopped(const LowAngleTile& tile);
    void advance_backward(double shift_px = kStepBackwardProgressPx);
    void observe(const std::vector<LowAngleTile>& visible_tiles);
    bool is_chopped(const LowAngleTile& tile) const noexcept;
    std::size_t size() const noexcept { return entries_.size(); }

private:
    std::vector<Entry> entries_;
};

// Parse normalized low-angle pitch `u in [0.0, 1.0]` (`0.0` = keep manual pitch).
// Supports: 0.0 (keep manual), [0.15, 0.95] normalized, (1, 100] percentage, >100 legacy dy / 1680.
// Returns std::nullopt on invalid / out-of-range inputs.
std::optional<double> parse_low_angle_pitch_u(std::string_view raw) noexcept;
std::optional<double> normalize_low_angle_pitch_u(double val) noexcept;
bool is_valid_low_angle_pitch_u(double val) noexcept;

// 5-class view-generalized segmentation model (chop_viewgen_seg.onnx, MobileNetV2 + /2-FPN, 480x288).
class ChopViewGenSegmenterAI {
public:
    static constexpr int kInputW = 480;
    static constexpr int kInputH = 288;
    static constexpr int kNumClasses = 5;
    static constexpr double kDefaultWhiteLineThr = 0.45;
    static constexpr double kDefaultWaterThr = 0.50;
    static constexpr double kDefaultSoilThr = 0.45;
    static constexpr double kDefaultTileThr = 0.48;

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 1,
              std::string* err_out = nullptr);

    bool load_from_resolver(const ResourceResolver& resolver,
                            std::string_view precision_pref = "auto",
                            int intra_threads = 1,
                            std::vector<std::string>* diag_warnings = nullptr,
                            std::string* resolved_filename_out = nullptr);

    bool ready() const noexcept { return session_.loaded(); }
    void reset() noexcept {
        session_.reset();
        input_tensor_name_.clear();
    }

    static std::vector<float> preprocess_frame(const ImageView& bgr_frame,
                                               int input_w = kInputW,
                                               int input_h = kInputH);

    static void apply_low_angle_masks(Image& white_line_mask,
                                      Image& soil_mask,
                                      Image& chop_tile_mask,
                                      const CoordMapper* mapper = nullptr);

    static std::optional<ChopViewGenSegResult> postprocess_logits(
        const float* logits,
        int grid_w,
        int grid_h,
        int out_w,
        int out_h,
        double white_line_thr = kDefaultWhiteLineThr,
        double water_thr = kDefaultWaterThr,
        double soil_thr = kDefaultSoilThr,
        double tile_thr = kDefaultTileThr,
        bool apply_roi_and_hud = true,
        const CoordMapper* mapper = nullptr);

    std::optional<ChopViewGenSegResult> segment(
        const ImageView& bgr_frame,
        int out_w = 1280,
        int out_h = 720,
        double white_line_thr = kDefaultWhiteLineThr,
        double water_thr = kDefaultWaterThr,
        double soil_thr = kDefaultSoilThr,
        double tile_thr = kDefaultTileThr,
        bool apply_roi_and_hud = true,
        const CoordMapper* mapper = nullptr) const;

private:
    OrtSession session_;
    std::string input_tensor_name_;
};

// Analyze 1280x720 white_line / soil / chop_tile masks into LowAngleObs (PR #787 geometry).
LowAngleObs analyze_low_angle_masks(const ImageView& white_line_mask,
                                    const ImageView& soil_mask,
                                    const ImageView& chop_tile_mask,
                                    const BackwardChopMemory* memory = nullptr);

// Route-end occlusion classification for low-angle backward woodcutting (upstream MaaPetit PR #1253).
// Distinguishes a real open-terrain route end from dropped fruits occluding the white line at bottom.
enum class LowAngleRouteEndKind {
    Continuation,
    ClearEnd,
    Uncertain,
};

LowAngleRouteEndKind classify_low_angle_route_end(const ImageView& bgr_frame,
                                                  const LowAngleObs& obs);

} // namespace petit
