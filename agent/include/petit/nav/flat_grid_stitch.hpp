#pragma once

#include <optional>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/types.hpp"

namespace petit::nav {

// 对齐 MaaPetit PR #54 Tier-A 平面最大放大网格建图安全裁剪区（相对于去黑边后的 16:9 活跃游戏视口）：
// 避开左上星球名、右上「区域负荷显示」与关闭 X、左侧 +/- 缩放条、左下友邻/设施/房屋胶囊及底部头像栏。
struct FlatGridCropSpec {
    double x0_ratio = 0.11;
    double y0_ratio = 0.14;
    double x1_ratio = 0.89;
    double y1_ratio = 0.62;

    Rect resolve_crop(const ImageView& frame_bgr) const;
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
};

// 利用「区域负荷显示」16x16 正方形区块绿线在 X/Y 方向的周期 (Tx, Ty) 将倾斜压缩的地图拉正为严格 1:1 正交正方形网格，
// 并反推精确 tile_size_px = chunk_px / 16.0 与绿线屏蔽掩膜。
ChunkGridRectifyResult rectify_pano_by_chunk_grid(const ImageView& pano_bgr,
                                                  double default_tile_size_px = 32.0);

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
    bool repair_black_holes = true;
    double default_tile_size_px = 32.0;
};

struct FlatGridStitchOutput {
    StitchResult stitch;
    ChunkGridRectifyResult chunk_grid;
};

// PR #54 Tier-A 行优先 + 全局 Huber IRLS 束平差平面网格拼接器（最大放大 '+' 档位无球面畸变，逐格高重叠拼接）。
Result<FlatGridStitchOutput> stitch_flat_grid_rows(const std::vector<StitchTileInput>& tiles,
                                                   const FlatGridStitchConfig& cfg = {});

} // namespace petit::nav
