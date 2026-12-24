// 平面网格拼接内部共享头文件：定义跨子模块共享数据结构、内联热路径原语与内部函数声明（仅供 flat_grid_*.cpp 包含）。
#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include "petit/common/math/stats.hpp"
#include "petit/image.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/types.hpp"

namespace petit::nav::flat_grid_detail {

struct PeriodEstimate {
    bool ok = false;
    double period = 0.0;
    double corr = 0.0;
    double phase = 0.0;
};

struct PairShiftConstraint {
    int i = 0; // tile i -> tile j: pos[j] - pos[i] ≈ (dx, dy)
    int j = 0;
    double dx = 0.0;
    double dy = 0.0;
    double weight = 1.0;
    double ncc = 0.0;
    bool is_prior = false;
    bool horizontal = true;
    bool is_row_anchor = false; // turn / boundary 行间锚定边，严禁在 IRLS 跨行离群剔除中误删
    bool phase_locked = false;  // 已通过 16x16 绿网格周期相位核验
};

struct FeaturePlane {
    int w = 0;
    int h = 0;
    std::vector<float> feat;
    std::vector<float> valid;
};

struct PreparedFlatTile {
    Image bgr;
    FeaturePlane p1;
    FeaturePlane p2;
    FeaturePlane p4;
    FeaturePlane p8;
    std::vector<std::uint8_t> player_mask;
    std::vector<std::uint8_t> dyn_mask;
    std::vector<std::uint8_t> hud_mask;      // 固定静态 HUD 排除区（友邻胶囊、右上角标题、顶底 UI 唇边）
    std::vector<std::uint8_t> compose_valid; // 三态：0=黑边/固定HUD(硬无效), 128=玩家/动态标签(软屏蔽可兜底), 255=干净地表
    std::vector<double> gcol_prof;           // 单瓦片 16x16 绿色网格线 1D 列投影（用于跨无纹理广场相位锁）
    std::vector<double> grow_prof;           // 单瓦片 16x16 绿色网格线 1D 行投影
    double ocean_ratio = 0.0;
    bool is_pure_ocean = false;
    bool has_phi_x = false;
    double phi_x = 0.0;
    bool has_phi_y = false;
    double phi_y = 0.0;
    int grid_row = 0;
    int grid_col = 0;
};

struct RowStrip {
    int grid_row = 0;
    std::vector<int> tile_indices; // 按 grid_col 升序
    std::vector<Vec2d> local_pos;  // 每瓦片在行条带内的局部坐标（min_x=0, min_y=0）
    FeaturePlane p1;
    FeaturePlane p2;
    FeaturePlane p4;
    FeaturePlane p8;
};

struct PyrLevelF32 {
    int w = 0;
    int h = 0;
    int ch = 1;
    std::vector<float> data;
};

inline double median_double(std::vector<double> vals, double fallback) {
    if (vals.empty()) return fallback;
    return common::median_small(vals);
}

inline void catmull_rom_weights(float t, float out_w[4]) noexcept {
    constexpr float a = -0.5f;
    const float t2 = t * t;
    const float t3 = t2 * t;
    out_w[0] = a * (t3 - 2.0f * t2 + t);
    out_w[1] = (a + 2.0f) * t3 - (a + 3.0f) * t2 + 1.0f;
    out_w[2] = -(a + 2.0f) * t3 + (2.0f * a + 3.0f) * t2 - a * t;
    out_w[3] = -a * (t3 - t2);
}

inline bool is_tree_canopy_bgr(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    std::uint8_t h = 0, s = 0, v = 0;
    bgr_to_hsv_pixel(b, g, r, h, s, v);
    return (h >= 26 && h <= 46 && s >= 97 && v >= 80);
}

// ---- flat_grid_crop_hud.cpp：绿色网格高通信号提取与 HUD/形态学掩膜 ----
std::vector<float> extract_green_grid_signal(const ImageView& bgr,
                                             std::vector<std::uint8_t>* out_raw_line_mask = nullptr);

std::vector<std::uint8_t> build_real_map_hud_mask_in_crop(const ImageView& frame_bgr, const Rect& crop);

std::vector<std::uint8_t> erode_binary_box_u8(const std::vector<std::uint8_t>& src_nonzero,
                                              int w,
                                              int h,
                                              int radius);

// ---- flat_grid_chunk_rectify.cpp：1D 区块网格周期与峰值检测 ----
PeriodEstimate estimate_1d_grid_period(const std::vector<double>& prof_in,
                                       int min_period,
                                       int max_period);

std::vector<std::pair<double, double>> prominent_peaks_1d(const std::vector<double>& profile,
                                                          int min_dist,
                                                          double min_strength = 0.12);

// ---- flat_grid_keystone.cpp：梯形投影矫正与瓦片多尺度特征构建 ----
FeaturePlane downsample_plane_2x(const FeaturePlane& src);

void unwarp_cropped_tiles_keystone(MapGridProjection& projection,
                                   std::vector<Image>& io_bgrs,
                                   std::vector<std::vector<std::uint8_t>>& io_pmasks,
                                   std::vector<std::vector<std::uint8_t>>& io_hud_masks);

PreparedFlatTile build_prepared_tile_from_cropped(Image&& cropped_bgr,
                                                  int grid_row,
                                                  int grid_col,
                                                  std::vector<std::uint8_t>&& pmask_u8,
                                                  std::vector<std::uint8_t>&& hud_u8);

// ---- flat_grid_match_pair.cpp：行内水平配准、行带匹配与重叠瓦片局部精修 ----
bool match_horizontal_pair(const PreparedFlatTile& a,
                           const PreparedFlatTile& b,
                           int max_perp_drift,
                           double min_ncc,
                           double& out_dx,
                           double& out_dy,
                           double& out_ncc,
                           bool& out_bidir_ok);

RowStrip build_row_strip(int grid_row,
                         const std::vector<int>& tile_indices,
                         const std::vector<Vec2d>& raw_local_pos,
                         const std::vector<PreparedFlatTile>& prep,
                         int tw,
                         int th);

bool match_row_strips(const RowStrip& a,
                      const RowStrip& b,
                      int th,
                      double min_ncc,
                      double& out_dx,
                      double& out_dy,
                      double& out_ncc,
                      int min_dy_override = 0,
                      int max_dy_override = 0);

bool refine_overlapping_tile_pair(const PreparedFlatTile& a,
                                  const PreparedFlatTile& b,
                                  double pred_dx,
                                  double pred_dy,
                                  double min_ncc,
                                  double& out_dx,
                                  double& out_dy,
                                  double& out_ncc);

// ---- flat_grid_match_9patch.cpp：9-patch 粗到细重叠匹配与绿色网格相位估计 ----
bool match_overlap_9patch(const FeaturePlane& prev,
                          const FeaturePlane& curr,
                          int min_x_1x,
                          int max_x_1x,
                          int min_y_1x,
                          int max_y_1x,
                          int scale,
                          bool prefer_consistent,
                          double min_score,
                          double& out_dx,
                          double& out_dy,
                          double& out_score);

bool measure_9patch_coarse_to_fine(const PreparedFlatTile& prev,
                                   const PreparedFlatTile& curr,
                                   int min_x,
                                   int max_x,
                                   int min_y,
                                   int max_y,
                                   double min_score,
                                   double& out_dx,
                                   double& out_dy,
                                   double& out_score);

double wrap_signed_period(double delta, double period) noexcept;

void estimate_tiles_green_grid_phases(std::vector<PreparedFlatTile>& prep,
                                      double& out_tx,
                                      double& out_ty);

// ---- flat_grid_shading.cpp：视口明暗场拟合、增益补偿与避树冠 DP 接缝 ----
std::vector<float> fit_viewport_shading_mesh(const std::vector<PreparedFlatTile>& prep,
                                             const std::vector<Vec2d>& pos,
                                             const std::vector<PairShiftConstraint>& edges,
                                             const std::vector<bool>& active_mask,
                                             int tw,
                                             int th);

Image apply_scalar_gain_bgr(const ImageView& src, const std::vector<float>& gain);

std::vector<float> find_dp_seam(const ImageView& a_bgr, const ImageView& b_bgr);

// ---- flat_grid_blend.cpp：两趟拉普拉斯多频段条带合成 ----
std::pair<Image, Image> composite_rows_multiband(const std::vector<PreparedFlatTile>& prep,
                                                 const std::vector<Vec2d>& pos,
                                                 const std::vector<std::vector<int>>& active_rows,
                                                 const std::vector<float>& gain_field,
                                                 int tw,
                                                 int th,
                                                 int canvas_w,
                                                 int canvas_h);

} // namespace petit::nav::flat_grid_detail
