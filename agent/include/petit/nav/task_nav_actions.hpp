#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include "petit/image.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/tasks.hpp"

namespace petit {

namespace nav {

// 移动端 1280x720 已验证地图入口坐标（严禁发送 Android keyevent 4！）。
inline constexpr double kMobilePhoneBtnX = 62.0;
inline constexpr double kMobilePhoneBtnY = 34.0;
inline constexpr double kMobileMapAppX = 410.0;
inline constexpr double kMobileMapAppY = 405.0;
inline constexpr double kMobileMapCloseX = 1212.0;
inline constexpr double kMobileMapCloseY = 54.0;
inline constexpr double kMobileMapZoomInX = 54.0;
inline constexpr double kMobileMapZoomInY = 205.0;
inline constexpr double kMobileMapZoomOutX = 54.0;
inline constexpr double kMobileMapZoomOutY = 452.0;
inline constexpr double kMobileMapRegionLoadX = 1118.0;
inline constexpr double kMobileMapRegionLoadY = 47.0;
inline constexpr double kMobileMapOpenWaitS = 2.0;

struct IslandMapInitConfig {
    std::filesystem::path pi_root; // 空则自动从 resolver / PETIT_PI_ROOT / debug_root 解析
    int grid_cols = 3;             // 基础网格列数（flat_grid / adaptive_ocean 自动扩扫至海边）
    int grid_rows = 3;             // 基础网格行数
    double overlap_ratio = 0.35;   // >= 0.35
    double top_inset_ratio = 0.0;  // 单帧梯形透视拉正上底内收比 [0, 0.25]
    double tile_size_px = 32.0;
    bool preserve_overrides = true;
    bool run_auto_calibration = false;
    bool assume_min_zoom = false;      // 兼容旧配置
    double manual_zoom_grace_s = 8.0;  // 兼容旧配置
    std::string fallback_island_name = "island";
    // 默认升级为 PR #54 Tier-A "flat_grid"（开启区域负荷显示 + 放大到最大 '+' + 西南角起步逐格拼接 + 16x16 区块拉正）；
    // 若运行于无「区域负荷显示」开关的合成单测帧则无感自动回退 adaptive_ocean。
    std::string sweep_mode = "flat_grid"; // "flat_grid" | "adaptive_ocean" | "fixed_grid"
    bool use_spherical_unwarp = true;     // adaptive_ocean / fixed_grid 回退时使用球面逆投影
    // BPP 游戏缓存地形融合（BTID 7 层 + NVDB，208x144 / 0.6m）。
    bool use_game_cache_terrain = true;
    // 地形来源档位：
    //   "a_plus_b" 截图扫图 + 缓存地形（寻路 + 砍树 + 小地图）
    //   "a_only"   仅截图扫图（PR #54 区域负荷最大缩放逐格拼接）
    //   "b_only"   仅缓存地形（只能寻路，不能砍树）
    //   "original" 旧视觉 voxel 检测兜底
    std::string terrain_source = "a_plus_b";
    std::filesystem::path game_cache_root;
    int game_cache_scene = 2;
    int game_cache_map_id = 10000031;
    int game_cache_cell_px = 32;
    bool save_debug_tiles = false; // Debug：将每次大地图扫描的原始分段图与清单落盘至 <island_dir>/debug_tiles/

    static IslandMapInitConfig from_json(std::string_view json_text);
};

struct IslandMapUpdateConfig {
    std::filesystem::path pi_root;
    std::string island_id; // 空则按当前岛屿指纹自动匹配
    int grid_cols = 3;
    int grid_rows = 3;
    double overlap_ratio = 0.35;
    double top_inset_ratio = 0.0;
    double tile_size_px = 32.0;
    double fruit_match_radius_tiles = 0.45;
    bool assume_min_zoom = false;
    double manual_zoom_grace_s = 8.0;
    std::string sweep_mode = "flat_grid"; // "flat_grid" | "adaptive_ocean" | "fixed_grid"
    bool use_spherical_unwarp = true;
    bool use_game_cache_terrain = true;
    std::string terrain_source = "a_plus_b";
    std::filesystem::path game_cache_root;
    int game_cache_scene = 2;
    int game_cache_map_id = 10000031;
    int game_cache_cell_px = 32;
    bool save_debug_tiles = false; // Debug：保存增量扫描分段原图至 <island_dir>/debug_tiles/

    static IslandMapUpdateConfig from_json(std::string_view json_text);
};

struct AutoWoodcuttingConfig {
    std::filesystem::path pi_root;
    std::string island_id;             // 空则开图指纹自动识别
    std::string species_mode = "all";  // "all"|"plain_only"|"fruit_only"|"shake_then_chop"|"shake_only"
    int max_trees = 0;                 // 0 = 不限
    int hits_per_tree = 3;             // [1, 8]
    int targets_per_reprobe = 7;       // [3, 15]
    double sigma_reprobe_thresh = 1.6; // tiles
    bool auto_init_if_missing = true;
    bool auto_update_on_low_ncc = false;
    double low_ncc_warn_thresh = 0.72;
    double match_ncc_thresh = 0.78;
    bool auto_eat = true;
    bool reset_daily_progress = false;
    bool assume_min_zoom = false;
    double manual_zoom_grace_s = 8.0;
    double nav_timeout_per_tree_s = 45.0;
    double max_total_minutes = 60.0;
    std::int64_t now_epoch_sec_override = 0; // 仅测试注入，0 使用系统当前 epoch

    static AutoWoodcuttingConfig from_json(std::string_view json_text);
};

} // namespace nav

// 三个主 Action 入口（同时提供无参默认配置与显式配置重载，便于 MaaAgentServer 注册与离线单测）。
bool run_island_map_init(TaskContext& ctx);
bool run_island_map_init(TaskContext& ctx, const nav::IslandMapInitConfig& cfg);

bool run_island_map_update(TaskContext& ctx);
bool run_island_map_update(TaskContext& ctx, const nav::IslandMapUpdateConfig& cfg);

bool run_auto_woodcutting(TaskContext& ctx);
bool run_auto_woodcutting(TaskContext& ctx, const nav::AutoWoodcuttingConfig& cfg);

// 离线 `--probe` 视觉探针辅助：mode 支持 "objects" | "arrow" | "dhash" | "all"，返回单行 JSON。
std::string nav_probe_detect_json(const ImageView& img, const std::string& mode);

namespace nav {
using ::petit::nav_probe_detect_json;
using ::petit::run_auto_woodcutting;
using ::petit::run_island_map_init;
using ::petit::run_island_map_update;
} // namespace nav

} // namespace petit
