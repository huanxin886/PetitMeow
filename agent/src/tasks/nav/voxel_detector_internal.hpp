// 体素地图检测器内部共享数据结构与子模块声明（仅限 agent/src/tasks/nav/voxel_*.cpp 内部复用）。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/voxel_detector.hpp"
#include "petit/types.hpp"

namespace petit::nav::voxel_detail {

// 预计算像素级 CIE LAB、OpenCV 8-bit LAB/HSV 及有效像素掩膜场。
struct ColorField {
    int w = 0;
    int h = 0;
    bool has_invalid = false;
    std::vector<float> l_cie;
    std::vector<float> a_cie;
    std::vector<float> b_cie;
    std::vector<std::uint8_t> l_u8;
    std::vector<std::uint8_t> a_u8;
    std::vector<std::uint8_t> b_u8;
    std::vector<std::uint8_t> h_u8;
    std::vector<std::uint8_t> s_u8;
    std::vector<std::uint8_t> v_u8;
    std::vector<std::uint8_t> valid;
};

struct CCStat {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    int area = 0;
    double cx = 0.0;
    double cy = 0.0;
};

struct LabeledCC {
    std::vector<int> labels; // 0 = 背景，1..stats.size() = 连通域编号
    std::vector<CCStat> stats;
};

struct TrunkCheckResult {
    bool has_trunk = false;
    bool is_wide_wall = false;
    double dl_val = 0.0;
    double cx_px = 0.0;
    double cy_px = 0.0;
};

struct FruitScoreResult {
    bool is_fruit = false;
    double combo = 0.0;
    double da_p95 = 0.0;
    int dot_count = 0;
};

struct TreeCand {
    double x_px = 0.0;
    double y_px = 0.0;
    double trunk_x_px = 0.0;
    double trunk_y_px = 0.0;
    bool is_fruit = false;
    double confidence = 0.8;
    int dot_count = 0;
    Rect bbox{};
};

struct BldgCand {
    double x_px = 0.0;
    double y_px = 0.0;
    Rect bbox{};
    double confidence = 0.85;
    std::vector<std::uint8_t> local_mask;
};

// 经典检测器前半段输出：预计算色场、环岛外海掩膜以及排序后的树/建筑候选列表。
struct ClassicalObjectsStage {
    double tile_px = 32.0;
    int gw = 1;
    int gh = 1;
    double canopy_px = 32.0;
    ColorField f;
    std::vector<std::uint8_t> exterior_ocean_mask;
    std::vector<TreeCand> trees;
    std::vector<BldgCand> buildings;
};

// --- 色彩场、局部背景估计、形态学、连通域、距离变换与盒式滤波（voxel_color_morph.cpp） ---

double percentile_inplace(std::vector<float>& vals, double q);
double median_inplace(std::vector<float>& vals);
std::string format_id(const char* prefix, int index);

ColorField compute_color_field(const ImageView& bgr);
void estimate_local_bg_lab_u8(const ColorField& f,
                              double canopy_px,
                              std::vector<float>& bg_l,
                              std::vector<float>& bg_a,
                              std::vector<float>& bg_b);

enum class MorphGate : std::uint8_t {
    NonZero,
    Zero,
};

std::vector<std::uint8_t> dilate_rect_u8(const std::vector<std::uint8_t>& src, int w, int h, int ksize);
void geodesic_dilate_u8(std::vector<std::uint8_t>& mask,
                        const std::vector<std::uint8_t>& gate,
                        int w,
                        int h,
                        int max_steps,
                        MorphGate match);
std::vector<std::uint8_t> morph_open_u8(const std::vector<std::uint8_t>& src, int w, int h, int ksize);
std::vector<std::uint8_t> morph_close_u8(const std::vector<std::uint8_t>& src, int w, int h, int ksize);
std::vector<std::uint8_t> erode_shape_strict_u8(const std::vector<std::uint8_t>& src,
                                                int w,
                                                int h,
                                                int ksize,
                                                bool ellipse);

LabeledCC connected_components_8(const std::vector<std::uint8_t>& mask, int w, int h);
std::vector<std::uint8_t> fill_external_holes(const std::vector<std::uint8_t>& mask, int w, int h);
double contour_solidity(const std::vector<std::uint8_t>& mask, int w, int h);

std::vector<float> distance_transform_l2(const std::vector<std::uint8_t>& mask, int w, int h);

std::vector<float> box_blur_h(const std::vector<float>& src, int w, int h, int ksize);
std::vector<float> box_blur_v(const std::vector<float>& src, int w, int h, int ksize);

// --- 树干、屋脊、果点打分与树冠团簇切分（voxel_tree_fruit.cpp） ---

TrunkCheckResult detect_trunk_below(const ColorField& f,
                                    const std::vector<float>& bg_l,
                                    const std::vector<std::uint8_t>& local_mask,
                                    const Rect& bbox);
bool has_bright_roof_ridge(const ColorField& f,
                           const std::vector<std::uint8_t>& local_mask,
                           const Rect& bbox);
FruitScoreResult score_fruit_spots(const ColorField& f,
                                   const std::vector<std::uint8_t>& local_mask,
                                   const Rect& bbox,
                                   double canopy_px,
                                   const ClassicalDetectorConfig& cfg);
std::vector<std::vector<std::uint8_t>> try_split_cluster(const std::vector<std::uint8_t>& sub_mask,
                                                         int sw,
                                                         int sh,
                                                         double canopy_px);
double estimate_canopy_scale(const std::vector<std::uint8_t>& canopy_mask,
                             int w,
                             int h,
                             double base_px);

// --- 环岛外海、水域/木桥、相对悬崖与窄/宽水分离（voxel_water_cliff.cpp） ---

std::vector<std::uint8_t> build_exterior_ocean_mask(const ImageView& bgr,
                                                    const ColorField& f,
                                                    std::vector<std::uint8_t>& out_outer_border);
void extract_water_and_bridge(const ImageView& bgr,
                              const ColorField& f,
                              const std::vector<std::uint8_t>& bldg_mask,
                              const std::vector<std::uint8_t>& exterior_ocean_mask,
                              std::vector<std::uint8_t>& out_water,
                              std::vector<std::uint8_t>& out_bridge);
void detect_cliffs_relative(const ColorField& f,
                            const std::vector<std::uint8_t>& exclude_mask,
                            double single_tier_px,
                            double cliff_dl_thresh,
                            std::vector<std::uint8_t>& out_cliff1,
                            std::vector<std::uint8_t>& out_cliff_high);
void split_narrow_and_wide_water(const std::vector<std::uint8_t>& water_mask,
                                 const std::vector<std::uint8_t>& cliff_mask,
                                 const std::vector<std::uint8_t>& valid_mask,
                                 bool has_invalid,
                                 int w,
                                 int h,
                                 double max_jump_river_px,
                                 double single_tier_px,
                                 std::vector<std::uint8_t>& out_narrow,
                                 std::vector<std::uint8_t>& out_wide);

// --- 经典检测器对象提取前半段（voxel_classical_objects.cpp） ---

ClassicalObjectsStage detect_classical_objects_stage(const ImageView& view,
                                                     const IslandMeta& meta,
                                                     const ClassicalDetectorConfig& cfg);

} // namespace petit::nav::voxel_detail
