#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "petit/nav/nav_session.hpp"
#include "petit/tasks.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit::nav {

// 统一任务巡逻导航架构：任务默认视觉巡逻 / 地图寻路巡逻 / 白线或地砖寻路（可自由切换）。
enum class PatrolNavMode {
    Visual,     // 任务原生视觉巡逻（海岸 2D/1D 轮廓或河道视觉）
    MapPatrol,  // 离线缓存岛屿地图路点巡逻
    WhiteLine,  // 白线 / 铺路地砖统一沿线寻路
};

PatrolNavMode parse_patrol_nav_mode(std::string_view raw,
                                    PatrolNavMode fallback = PatrolNavMode::Visual) noexcept;
std::string_view patrol_nav_mode_wire_name(PatrolNavMode mode,
                                           std::string_view visual_wire = "coastal_visual") noexcept;

// 将任务 nav tag 映射为对应的「初始化导航点」PI V2 选项名与 Action 节点名（用于标定后自动关闭开关）。
std::string_view init_start_point_option_for_tag(std::string_view task_tag) noexcept;
std::string_view action_name_for_nav_tag(std::string_view task_tag) noexcept;

// 在 user_overrides.start_points 中按 task_tag 查找或更新任务开始点（1 个任务至多 1 个开始点）。
std::optional<TaskStartPoint> find_task_start_point(const UserMapOverrides& ov,
                                                    std::string_view task_tag);
void upsert_task_start_point(UserMapOverrides& ov, const TaskStartPoint& pt);

// 统一「地图寻路到开始点 + 抵达后自动接管白线/地砖并停用地图寻路」配置。
struct StartPointNavConfig {
    bool map_nav_to_start = false;         // 启用地图寻路到开始点（到点后立即停止地图寻路）
    bool init_start_point = false;         // 初始化导航点：识别当前站位保存为本任务开始点，完成后自动关闭
    bool auto_nav_to_coast = false;        // 子配置（海边任务）：未标定开始点且不在海边时优先自动寻路到海边
    std::string map_checkpoint_density = "medium"; // 寻路检查点密度：low | medium | high
    std::string task_tag;                  // coastal_fishing / river_fishing / pond_fishing / coastal_pickup / woodcutting / flower_picking
    std::string island_id;                 // 可选岛屿 ID
    std::filesystem::path pi_root;         // 可选自定义 pi_root（单测注入）
    bool auto_jump = false;
    bool seek_white_line_on_arrival = false; // 靠近/抵达开始点时视觉识别白线或地砖并自动走上去对准
    std::string route_material = "white_line";
    std::string custom_hsv;
    std::string line_detector = "ai";
    bool use_onnx = true;
    int sunrise = 420;
    int sunset = 960;
    std::int64_t now_epoch_sec_override = 0;
    double timeout_s = 90.0;
    bool allow_initial_map_open = true;
    bool allow_uncached_map_fallback = true;
    UnstuckConfig unstuck{};
};

struct StartPointNavResult {
    bool ok = true;
    bool initialized_start_point = false;
    bool used_map_nav = false;
    bool arrived = false;
    bool white_line_acquired = false;
    double acquired_heading_rad = -1.5707963267948966;
    TileCoord start_tile{};
    std::string message;
};

// 站在开始点上识别并标定当前任务开始点，持久化至 user_overrides.json，并发出自动关闭开关协议事件。
StartPointNavResult calibrate_task_start_point(TaskContext& ctx,
                                               const StartPointNavConfig& cfg);

// 视觉检测当前画面（必要时轻扫 360°）中的白线或地砖路线，并自动走上路线对准方向。
bool detect_and_step_onto_route_line(TaskContext& ctx,
                                     VirtualJoystick& joy,
                                     const StartPointNavConfig& cfg,
                                     double* out_heading_rad = nullptr,
                                     bool allow_scan_turn = true);

// 在已激活的 NavSession 上沿缓存栅格导航至指定目标格；支持早停回调（例如近距已看到白线立刻切白线接管）。
bool navigate_session_to_tile(NavSession& nav,
                              TaskContext& ctx,
                              VirtualJoystick& joy,
                              TileCoord goal,
                              double timeout_s,
                              double arrival_radius_tiles = 1.8,
                              const std::function<bool(const Image&, double dist_tiles)>& early_stop_cb = {});

// 统一任务起步入口：
// 1. init_start_point=true 时执行开图识位标定、保存至 user_overrides.json 并自动触发 App 关闭该开关；
// 2. map_nav_to_start=true 时用局部作用域 NavSession 导航至开始点（或海边子配置），靠近/抵达时若配置了白线/地砖
//    模式则自动识别并走上白线；函数返回时 NavSession 自动销毁，彻底停止使用地图寻路！
StartPointNavResult navigate_to_task_start_point(TaskContext& ctx,
                                                 VirtualJoystick& joy,
                                                 const StartPointNavConfig& cfg);

} // namespace petit::nav
