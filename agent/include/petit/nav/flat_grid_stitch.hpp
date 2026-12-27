#pragma once

#include <optional>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/types.hpp"

namespace petit::nav {

// 对齐 BetterPetitPlanet / MaaPetit PR #54 (commits 308127e & 5abb3f3) 平面最大放大网格建图安全裁剪区（相对于去黑边后的 16:9 活跃游戏视口）：
// 左侧 0..0.065 为缩放条故裁 0.08；右侧扩至 0.96 完整保留东界第 13 列区块；
// 顶边扩至 0.096、底边下扩至 0.792（配合左下角「友邻/设施/房屋」胶囊掩膜 x<=0.442, y>=0.634 与右上角「梨子星」标题掩膜 x>=0.882, y<=0.268）使南侧浅滩与码头零截断。
struct FlatGridCropSpec {
    double x0_ratio = 0.08;
    double y0_ratio = 0.096;
    double x1_ratio = 0.96;
    double y1_ratio = 0.792;

    Rect resolve_crop(const ImageView& frame_bgr) const;
    // 返回裁剪框局部坐标系下需要屏蔽的左下角「友邻/设施/房屋」页签矩形（无重叠时返回空 Rect）。
    Rect resolve_bottom_left_hud_in_crop(const ImageView& frame_bgr, const Rect& crop) const;
};

enum class RegionLoadSwitchState {
    NotFound,
    Off,
    On,
};

// 检测移动端 M 大地图右上角「区域负荷显示」拨动开关状态，并返回可点击的开关中心坐标（原图坐标系）。
// 合成无 UI 测试帧自动返回 NotFound，以便单测无感回退旧扫图路径。
RegionLoadSwitchState detect_region_load_switch(const ImageView& frame_bgr,
                                                Point* out_switch_center = nullptr);

// 检测地图安全视口内是否已出现「区域负荷显示」开启后的 16x16 绿色区块网格线。
bool has_green_chunk_grid_lines(const ImageView& frame_bgr,
                                const FlatGridCropSpec& crop_spec = {});

struct ChunkGridRectifyResult {
    Image rectified_bgr;
    Image grid_line_mask; // Gray8，255 表示检测到的绿色区块网格线（供 voxel_detector 排除伪树冠）
    bool grid_detected = false;
    double period_x_px = 0.0;
    double period_y_px = 0.0;
    double chunk_px = 0.0;
    double tile_size_px = 32.0;
    double scale_x = 1.0;
    double scale_y = 1.0;
    double phase_x_px = 0.0; // 拉正后首条垂直绿线（16 格区块边界）在 rectified_bgr 中的精确像素 X
    double phase_y_px = 0.0; // 拉正后首条水平绿线（16 格区块边界）在 rectified_bgr 中的精确像素 Y
    int chunks_x = 0;        // 检出+拟合补全后的水平区块列数（整岛标准为 13 列 = 208 格）
    int chunks_y = 0;        // 检出+拟合补全后的垂直区块行数（整岛标准为 9 行 = 144 格）
    std::vector<double> x_lines; // 拉正后每条垂直绿线的精确像素 X 坐标
    std::vector<double> y_lines; // 拉正后每条水平绿线的精确像素 Y 坐标
};

// 利用「区域负荷显示」16x16 正方形区块绿线在 X/Y 方向的周期 (Tx, Ty) 将倾斜压缩的地图拉正为严格 1:1 正交正方形网格，
// 并反推精确 tile_size_px = chunk_px / 16.0 与绿线屏蔽掩膜。
ChunkGridRectifyResult rectify_pano_by_chunk_grid(const ImageView& pano_bgr,
                                                  double default_tile_size_px = 32.0);

// 为已知周期 chunk_px 与首线相位 (phase_x_px, phase_y_px) 的拉正全景图生成绿色区块网格线排除掩膜。
Image build_chunk_grid_line_mask(const ImageView& rectified_bgr,
                                 double chunk_px,
                                 double phase_x_px = 0.0,
                                 double phase_y_px = 0.0);

// 修复拼接接缝内部的细小黑洞（保留外围与大海相连的黑背景不涂抹）。
Image repair_pano_black_holes(const ImageView& pano_bgr, int max_passes = 6);

// 将画布外围阶梯黑边（尤其是左侧/角部因各行起止列不同形成的黑色缺口）按波前 BFS 由最近有效海面像素平滑外推收平，
// 保持内部像素坐标 1:1 不变且消除黑边噪点。
Image fill_pano_exterior_black_margins(const ImageView& pano_bgr);

struct FlatGridStitchConfig {
    FlatGridCropSpec crop_spec{};
    bool apply_safe_crop = true;
    double min_pair_ncc = 0.30;
    int max_perp_drift_px = 28;
    bool rectify_chunk_grid = true;
    // true 时保留前置梯形畸变矫正（产出 grid_projection），但跳过尾部整图 rectify_pano_by_chunk_grid 重采样；
    // 供 BPP 缓存可用时直接交由 try_align_and_rectify_flat_pano_to_bpp 单次对齐，消除重复 55-tap 模糊与重采样。
    bool skip_final_chunk_rectify = false;
    bool repair_black_holes = true;
    double default_tile_size_px = 32.0;
    // 扫图器实际执行的单步拖拽像素与蛇形标记（>16 时启用普适位置先验约束，<=0 保持向后兼容）。
    double nominal_step_x_px = 0.0;
    double nominal_step_y_px = 0.0;
    bool serpentine_sweep = false;
};

struct FlatGridStitchOutput {
    StitchResult stitch;
    MapGridProjection grid_projection{};
    ChunkGridRectifyResult chunk_grid;
    Image unrectified_pano_bgr;   // 拉正前原始拼接画布（供 BPP align_chunk_grid_to_world 单次无损逐格对齐）
    Image unrectified_valid_mask; // Gray8，255 表示拉正前真实有效地图覆盖区
};

// PR #54 Tier-A 行优先 + 全局 Huber IRLS 束平差平面网格拼接器（最大倍率下先估计梯形投影，再用负荷网格约束拼接，逐格高重叠拼接）。
Result<FlatGridStitchOutput> stitch_flat_grid_rows(const std::vector<StitchTileInput>& tiles,
                                                   const FlatGridStitchConfig& cfg = {});

// 使用与扫图器完全一致的纯 C++ 无 HUD 高通去暗角 + 内部/撞墙双模态 + 物理墙先验测距器，
// 按抓拍顺序为平面扫图瓦片重算实测参考坐标 (measured_x_px, measured_y_px)（供离线回归校验与单元测试直测）。
void retrack_flat_grid_tiles_measured_pos(std::vector<StitchTileInput>& tiles,
                                          double nominal_step_x_px = 0.0,
                                          double nominal_step_y_px = 0.0);

} // namespace petit::nav
