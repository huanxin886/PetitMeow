#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/types.hpp"

namespace petit::nav::detail {

// 移动端大地图扫图与拼接内部共享契约（由 map_sweep_calib.cpp 实现、task_nav_actions.cpp 消费）。
struct SweepCaptureResult {
    std::vector<StitchTileInput> tiles;
    Image center_frame;
    int eff_rows = 1;
    int eff_cols = 1;
    int expanded_tiles = 0;
    std::string south_stop_reason = "fixed_grid";
    OuterBorderLandRatios border_ratios{};
    std::optional<std::size_t> player_tile_idx;
    std::optional<PlayerArrowHit> player_tile_hit;
    double nominal_step_x_px = 0.0;
    double nominal_step_y_px = 0.0;
    bool serpentine_sweep = false;
};

Result<SweepCaptureResult> capture_fixed_serpentine_tiles(TaskContext& ctx,
                                                          int cols,
                                                          int rows,
                                                          double overlap_ratio,
                                                          double foot_offset_px,
                                                          std::string& io_self_name);

Result<SweepCaptureResult> capture_adaptive_ocean_tiles(TaskContext& ctx,
                                                        int base_cols,
                                                        int base_rows,
                                                        double overlap_ratio,
                                                        double foot_offset_px,
                                                        std::string& io_self_name);

Result<SweepCaptureResult> capture_flat_grid_serpentine_tiles(TaskContext& ctx,
                                                              int max_cols,
                                                              int max_rows,
                                                              double foot_offset_px,
                                                              std::string& io_self_name);

Result<StitchResult> stitch_island_tiles_with_retry(const std::vector<StitchTileInput>& tiles,
                                                    double overlap_ratio,
                                                    double top_inset_ratio,
                                                    bool use_spherical_unwarp,
                                                    bool* out_used_spherical = nullptr);

Image align_panorama_to_prev_frame(const ImageView& prev_bgr,
                                   const ImageView& new_bgr,
                                   double reg_dx,
                                   double reg_dy);

} // namespace petit::nav::detail
