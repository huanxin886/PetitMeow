#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/tasks.hpp"

namespace petit {

class VirtualJoystick;

namespace nav {

class WeightedTraversableGrid;
struct IslandMeta;
struct MapObject;
struct PlayerArrowHit;
struct CalibrationData;
struct WhiteLineNavConfig;

namespace detail {

struct CalibTurnResult {
    double applied_deg = 0.0;
    double remaining_deg = 0.0;
    int drags_succeeded = 0;
    bool completed = false;
};

// 标定阶段受控水平转镜：按当前 deg_per_px 动态计算迭代上限，仅计入实际触控成功的转角。
CalibTurnResult turn_camera_for_calib(TaskContext& ctx,
                                      VirtualJoystick& joy,
                                      double delta_deg,
                                      double deg_per_px);

// 多速度平地走廊自动标定（供建图与离线单测共享）。
void run_multi_speed_flat_calibration(TaskContext& ctx,
                                      const WeightedTraversableGrid& grid,
                                      const IslandMeta& meta,
                                      const std::vector<MapObject>& obstacles,
                                      const PlayerArrowHit& before_arrow,
                                      CalibrationData& calib,
                                      bool assume_min_zoom,
                                      double grace_s,
                                      const ImageView& pano_bgr = {});

} // namespace detail

// 移动端 1280x720 已验证地图入口坐标（严禁发送 Android keyevent 4！严禁盲点固定地图 App 坐标）。
inline constexpr double kMobilePhoneBtnX = 62.0;
inline constexpr double kMobilePhoneBtnY = 34.0;
inline constexpr double kMobileMapCloseX = 1212.0;
inline constexpr double kMobileMapCloseY = 54.0;
inline constexpr double kMobileMapZoomInX = 54.0;
inline constexpr double kMobileMapZoomInY = 205.0;
inline constexpr double kMobileMapZoomOutX = 54.0;
inline constexpr double kMobileMapZoomOutY = 452.0;
inline constexpr double kMobileMapRegionLoadX = 1118.0;
inline constexpr double kMobileMapRegionLoadY = 47.0;
inline constexpr double kMobileMapOpenWaitS = 2.0;

inline constexpr std::string_view kOfficialGamePackage = "com.miHoYo.Planet";
inline constexpr std::string_view kBilibiliGamePackage = "com.miHoYo.Planet.bilibili";
inline constexpr std::string_view kGlobalGamePackage = "com.HoYoverse.Planet";

// 去除空白并剥离可选 "/Activity" 组件后缀，返回纯净 Android 包名。
std::string normalize_android_package_name(std::string_view raw_package);

// 按优先级构建 BPP 游戏缓存包名探测序列：
// 1. 显式传入 package 非空时仅使用该规范化包名；
// 2. 未传时按 官服 -> B服 -> 国际服 探测已存在缓存目录（命中者前置，未命中保留三服兜底序）。
std::vector<std::string> build_bpp_candidate_packages(
    std::string_view configured_package,
    const std::filesystem::path& game_cache_root = {},
    const std::vector<std::filesystem::path>& probe_storage_roots = {});

std::string resolve_bpp_target_package(
    std::string_view configured_package,
    const std::filesystem::path& game_cache_root = {},
    const std::vector<std::filesystem::path>& probe_storage_roots = {});

// PR #1927 全局硬上限解析：全局 allow_game_cache_read 关闭时强制禁读游戏本地缓存地形，
// 仅全局开启时任务级请求（terrain_source / use_game_cache_terrain）才生效。
[[nodiscard]] inline bool resolve_game_cache_read_enabled(bool global_allow,
                                                          bool task_requested) noexcept {
    return global_allow && task_requested;
}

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
    // PR #1927 全局硬上限开关（默认关闭）：仅当全局 AllowGameCacheRead 开启时才允许任务级缓存地形读取生效。
    bool allow_game_cache_read = false;
    // BPP 游戏缓存地形融合（BTID 7 层 + NVDB，208x144 / 0.6m），默认关闭（合规红线）。
    bool use_game_cache_terrain = false;
    // 地形来源档位：
    //   "a_only"   仅截图扫图（默认，不读游戏缓存）
    //   "a_plus_b" 截图扫图 + 缓存地形（需全局 AllowGameCacheRead 开启）
    //   "b_only"   仅缓存地形（需全局 AllowGameCacheRead 开启，不含树木图层）
    std::string terrain_source = "a_only";
    std::filesystem::path game_cache_root;
    int game_cache_scene = 2;
    int game_cache_map_id = 10000031;
    int game_cache_cell_px = 32;
    bool save_debug_tiles = false; // Debug：将每次大地图扫描的原始分段图与清单落盘至 <island_dir>/debug_tiles/
    std::string package;           // 可选客户端包名（支持 package/Activity）；空则按官服->B服->国际服自动探测

    [[nodiscard]] bool effective_use_game_cache_terrain() const noexcept {
        return resolve_game_cache_read_enabled(allow_game_cache_read, use_game_cache_terrain);
    }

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
    // PR #1927 全局硬上限开关（默认关闭）：仅当全局 AllowGameCacheRead 开启时才允许任务级缓存地形读取生效。
    bool allow_game_cache_read = false;
    bool use_game_cache_terrain = false;
    std::string terrain_source = "a_only";
    std::filesystem::path game_cache_root;
    int game_cache_scene = 2;
    int game_cache_map_id = 10000031;
    int game_cache_cell_px = 32;
    bool save_debug_tiles = false; // Debug：保存增量扫描分段原图至 <island_dir>/debug_tiles/
    std::string package;           // 可选客户端包名（支持 package/Activity）；空则按官服->B服->国际服自动探测

    [[nodiscard]] bool effective_use_game_cache_terrain() const noexcept {
        return resolve_game_cache_read_enabled(allow_game_cache_read, use_game_cache_terrain);
    }

    static IslandMapUpdateConfig from_json(std::string_view json_text);
};

struct AutoWoodcuttingConfig {
    // 兼容解析旧计划中的遗留字段；白线砍树本身不附着 NavSession，也不读写岛屿进度缓存。
    std::filesystem::path pi_root;
    std::string island_id;
    std::string package;
    bool map_nav_to_start = false;          // 启用地图寻路到开始点（到点见白线自动走上并停用地图寻路）
    bool init_start_point = false;          // 初始化导航点（站在起点识别保存后自动关闭）
    std::string map_checkpoint_density = "medium"; // 寻路检查点密度（"low" | "medium" | "high"）
    double map_nav_timeout_s = 90.0;               // 地图寻路前往开始点超时（秒，[15, 600]）
    std::string species_mode = "all";  // "all" | "shake_then_chop"（其余旧模式明确报错拦截）
    std::string route_style = "white_line"; // #787/#584 砍树方案："white_line" | "low_angle_backward" | "orchard_select"
    std::string line_walk = "forward";      // #763 白线路线行走方式："forward"（默认正向沿线走）| "side"（侧向平移，树全部在单侧）
    std::string tree_side = "left";         // #763 侧向平移树在前进方向的哪一侧："left"（默认左）| "right"（右）
    std::string orchard_code;               // #584 林区地图选树码（空 = 扫图取版本号模式）
    std::string orchard_heading = "north";  // #584 林区选树巡收初始朝向："north" | "south"
    bool orchard_fast = false;              // #957 地图选树同列快速走位（实验，默认关闭）
    double low_angle_pitch_u = 0.55;        // #787 低俯角归一化俯仰 [0.15, 0.95]（0.0 = 保持当前手动视角）
    std::string line_detector = "ai";  // #739 白线与砍树点检测后端："ai"（默认 AI 增强：inland_seg + chop_tile_seg）| "cv"（传统视觉）
    int max_trees = 0;                 // 0 = 不限
    int hits_per_tree = 3;             // [1, 8]
    std::string chop_mode = "tap";     // "tap"（默认计次点击）| "hold"（长按连续挥斧）
    double hold_chop_seconds = 3.5;    // [1.0, 15.0]，仅 chop_mode == "hold" 生效
    bool auto_pickup = true;
    bool pickup_on_move = false;              // 沿白线移步间隙顺手拾取可见掉落物（默认关闭，100% 向后兼容）
    bool auto_eat = true;
    double nav_timeout_per_tree_s = 45.0;
    double max_total_minutes = 60.0;
    int max_steps = 0;                        // 单趟最大步数保护上限（0 = 不限）
    // PR #829：连续未砍到树的步数安全保护上限（默认 100 步；每成功砍倒一棵树清零，防止走偏或闭环空转，同时不再截断长路线）。
    static constexpr int kDefaultMaxStepsWithoutTree = 100;
    static constexpr int kMinStepsWithoutTree = 10;
    int max_steps_without_tree = kDefaultMaxStepsWithoutTree;
    bool custom_stop = false;
    int custom_target_trees = 0;              // 0 = 不限
    double custom_max_duration_minutes = 0.0; // 0 = 不限（双 0 走 24 小时兜底）
    int custom_max_steps = 0;                 // 自定义单趟最大步数保护上限（0 = 不限）
    bool auto_jump = false;                   // 巡走碰到右下角黄色跳跃图标时是否自动按跳（默认关闭）
    std::int64_t now_epoch_sec_override = 0; // 仅测试注入，0 使用系统当前 epoch
    int sunrise = 420;                       // UTC+8 日出分钟（默认 07:00）
    int sunset = 960;                        // UTC+8 日落分钟（默认 16:00）
    bool valid = true;

    int effective_max_trees() const noexcept {
        return custom_stop ? custom_target_trees : max_trees;
    }
    double effective_max_total_minutes() const noexcept {
        if (!custom_stop) return max_total_minutes;
        return (custom_max_duration_minutes > 0.0) ? custom_max_duration_minutes : kUnboundedStopMinutes;
    }
    int effective_max_steps() const noexcept {
        return custom_stop ? custom_max_steps : max_steps;
    }

    static AutoWoodcuttingConfig from_json(std::string_view json_text);
};

// 沿白线砍树移步间隙「随手拾取」守卫判定结果（纯逻辑可测，保护背包满、步数上限与防同点死循环冷却）。
enum class PickupOnMoveSkipReason {
    Allowed,
    Disabled,
    BagFullLatched,
    StepBudgetReached,
    NoTreeBudgetReached,
    MaxPickupsReached,
    CooldownActive,
};

struct PickupOnMoveGuard {
    static constexpr int kDefaultMinForwardStepGap = 1;
    static constexpr int kDefaultMaxPickupsPerRun = 120;
    static constexpr int kDefaultConsecutiveEmptyCooldownSteps = 3;

    bool enabled = false;
    int min_forward_step_gap = kDefaultMinForwardStepGap;
    int max_pickups_per_run = kDefaultMaxPickupsPerRun;

    bool bag_full_latched = false;
    int pickups_completed = 0;
    int attempts_total = 0;
    int consecutive_empty_attempts = 0;
    int last_attempt_forward_step = -1000;
    int cooldown_until_forward_step = 0;

    [[nodiscard]] PickupOnMoveSkipReason evaluate(int forward_steps,
                                                  int trip_steps,
                                                  int eff_max_steps,
                                                  int step_budget_no_tree,
                                                  int last_tree_step) const noexcept;
    void record_attempt(int forward_steps, int picked_actions, bool bag_full) noexcept;
    void reset_transient() noexcept;
};

class WoodcutHooks;

namespace detail {

// 跨 task_woodcutting.cpp 与 woodcut_wl_hooks.cpp 维护单实例随手拾取守卫，零改动 woodcut_wl_hooks.hpp ABI。
void init_pickup_on_move_guard(const WoodcutHooks* owner, bool enabled);
[[nodiscard]] PickupOnMoveGuard snapshot_pickup_on_move_guard(const WoodcutHooks* owner);
void update_pickup_on_move_guard(const WoodcutHooks* owner,
                                 int forward_steps,
                                 int picked_actions,
                                 bool bag_full);
void reset_pickup_on_move_guard_transient(const WoodcutHooks* owner);
void clear_pickup_on_move_guard(const WoodcutHooks* owner);
[[nodiscard]] bool has_pickup_on_move_guard_entry(const WoodcutHooks* owner);

} // namespace detail

struct AutoFlowerPickingConfig {
    std::string nav_mode = "white_line";   // "white_line"（默认白线/地砖）| "map_patrol"（地图寻路巡采）
    bool map_nav_to_start = false;         // 启用地图寻路到开始点（到点见白线自动走上并停用地图寻路）
    bool init_start_point = false;         // 初始化导航点（站在起点识别保存后自动关闭）
    std::string map_checkpoint_density = "medium"; // 寻路检查点密度（"low" | "medium" | "high"）
    double map_nav_timeout_s = 90.0;               // 地图寻路前往开始点超时（秒，[15, 600]）
    std::string island_id;
    std::string line_detector = "ai";      // "ai"（优先 inland_seg 白线掩码）| "cv"（传统视觉）
    std::string harvest_sides = "both";    // "both"（左右两排）| "left"（仅左侧）| "right"（仅右侧）| "none"（不采摘）
    bool patrol_only = false;              // true = 仅沿白线寻路与拐弯（不原地转向、不检测或长按拾取）
    int steps_per_stop = 2;                // [1, 6] 每前进 N 步停下原地转向采花（默认 2 步，适配 3x3 范围重叠）
    double hold_pickup_seconds = 0.85;     // [0.35, 1.50] 长按「拾取」胶囊时长（秒）
    double max_total_minutes = 30.0;       // [1.0, 240.0] 最长运行时长（分钟）
    int max_steps = 0;                     // 0 = 不限
    int max_harvests = 0;                  // 0 = 不限
    std::string dead_end_mode = "stop";    // "stop"（到头即停）| "uturn"（到头掉头往返一次）| "loop"（循环巡采）
    bool auto_jump = false;                // 遇跳跃图标自动跳跃（默认关闭）
    int sunrise = 420;                     // UTC+8 日出分钟（默认 07:00）
    int sunset = 960;                      // UTC+8 日落分钟（默认 16:00）
    std::int64_t now_epoch_sec_override = 0;
    bool valid = true;
    // 保留单次任务/MCP 内联 JSON 原文，确保 flower.json < 调试文件 < inline 参数覆写优先级。
    bool has_inline_override = false;
    std::string inline_override_json;

    static AutoFlowerPickingConfig from_json(std::string_view json_text);
};

// 白线采花几何与导航配置纯函数（供运行时与单测共享）
double flower_side_facing_angle(double heading_rad, int side_sign) noexcept;
WhiteLineNavConfig build_flower_picking_nav_config(const AutoFlowerPickingConfig& cfg);
WhiteLineNavConfig resolve_effective_flower_picking_nav_config(const AutoFlowerPickingConfig& input_cfg,
                                                               const ResourceResolver* resolver,
                                                               AutoFlowerPickingConfig& out_effective_cfg);

// 校验暗色交互胶囊 OCR 文本是否为允许的交互动作（拾取/摇树等），
// 统一排除「雪球」与友邻对话/社交胶囊（避免砍树/采花附近存在友邻时误触社交交互）。
bool is_safe_interact_pill(const std::vector<OcrHit>& hits, std::string_view action_keyword) noexcept;

} // namespace nav

// 主 Action 入口（同时提供无参默认配置与显式配置重载，便于 MaaAgentServer 注册与离线单测）。
bool run_island_map_init(TaskContext& ctx);
bool run_island_map_init(TaskContext& ctx, const nav::IslandMapInitConfig& cfg);

bool run_island_map_update(TaskContext& ctx);
bool run_island_map_update(TaskContext& ctx, const nav::IslandMapUpdateConfig& cfg);

bool run_auto_woodcutting(TaskContext& ctx);
bool run_auto_woodcutting(TaskContext& ctx, const nav::AutoWoodcuttingConfig& cfg);

bool run_auto_flower_picking(TaskContext& ctx);
bool run_auto_flower_picking(TaskContext& ctx, const nav::AutoFlowerPickingConfig& cfg);

// 离线 `--probe` 视觉探针辅助：mode 支持 "objects" | "arrow" | "dhash" | "all"，返回单行 JSON。
std::string nav_probe_detect_json(const ImageView& img, const std::string& mode);

namespace nav {
using ::petit::nav_probe_detect_json;
using ::petit::run_auto_flower_picking;
using ::petit::run_auto_woodcutting;
using ::petit::run_island_map_init;
using ::petit::run_island_map_update;
} // namespace nav

} // namespace petit
