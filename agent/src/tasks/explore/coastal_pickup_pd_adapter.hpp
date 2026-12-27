#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "petit/coastal/smooth_turn_servo.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/explore/coastal_shoal_planner.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/terrain_zones.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/water_vision.hpp"

namespace petit::explore {

// 赶海统一互斥 5 态状态机：切态强制重置 P/PD 状态与帧缓存，杜绝跨态相位污染。
enum class CoastalPickupState : std::uint8_t {
    CoastCruise = 0,     // 沿沙滩巡航（视觉 P/PD 或 缓存地图沿海巡滩）
    ShoalSweep = 1,      // 真浅滩 PCA 弓字形多趟往返扫滩（无缓存时纯视觉宽浅滩往返扫）
    CaptureInteract = 2, // 钳子抓取 / 贝壳珊瑚拾取 / 龙虾警戒停步 / 码头 NPC 避让
    GrassReturn = 3,     // 站上草地按缓存地图 Dijkstra 对准回岸（无地图走视觉回岸）
    HazardRecover = 4,   // 纯深海硬拦截 / 区域越界回归 / 卡死脱困
};

const char* coastal_pickup_state_name(CoastalPickupState s) noexcept;

struct CoastalPickupPdConfig {
    bool shell_coral_pickup_enabled = true;
    double beach_seaward_offset_px_720 = 68.0;   // 禁捡贝壳/珊瑚枝时沙滩偏海侧甜点偏移（避开 50px 浪花硬擦边与木栈桥护栏）
    double beach_inland_offset_px_720 = 140.0;   // 启用捡贝壳/珊瑚枝时沙滩偏内陆侧甜点偏移（精准覆盖贝壳/珊瑚生成带）
    double deep_sea_hard_evade_ratio = 0.36;     // 纯深海前方硬拦截阈值
    int deep_sea_hard_evade_frames = 2;          // 纯深海连续确认帧数
    double deep_sea_feet_ahead_feet_ratio = 0.18;  // 脚下实踩深海联合拦截：脚下纯深海阈值
    double deep_sea_feet_ahead_ahead_ratio = 0.48; // 脚下实踩深海联合拦截：前方纯深海阈值
    double deep_sea_emergency_feet_ratio = 0.70; // 脚下与前方全深海极端应急单帧立即拦截
    double grass_enter_visual_ratio = 0.32;      // 无地图视觉判定站草地阈值
    double grass_exit_visual_ratio = 0.16;       // 视觉退出草地迟滞阈值
    double grass_enter_map_dist_cells = 1.5;     // 地图判定站草地距沙滩/浅滩距离阈值
    int grass_enter_confirm_frames = 2;          // 进入草地归岸连续确认帧数
    int grass_exit_confirm_frames = 2;           // 退出草地归岸连续确认帧数（迟滞窗）
    double grass_return_cooldown_s = 2.5;        // 退出草地归岸后的冷却（防岸边震荡）
    double grass_return_max_s = 8.0;             // 单次草地归岸超时上限
    double deg_per_camera_px_720 = 0.24;         // 地图目标偏航换算相机横移灵敏度
};

// 根据是否启用贝壳/珊瑚枝拾取决定视觉 P/PD 沙滩目标偏移（禁捡靠海 50px，启捡靠内陆 135px）。
double resolve_pickup_beach_offset_px_720(const CoastalPickupPdConfig& cfg) noexcept;

// 构造赶海专用 PureYawEdgePDConfig（零改动海钓默认配置，仅覆写沙滩侧向目标偏移与舒适带上限）。
coastal::PureYawEdgePDConfig make_coastal_pickup_pd_config(const CoastalPickupPdConfig& cfg) noexcept;

struct CoastalPickupTickInput {
    double now_s = 0.0;
    double dt_s = 0.22;
    OceanSide ocean_side = OceanSide::None;

    // 视觉水陆观测（区分纯深海与混水/浅滩）
    double deep_ahead_water_ratio = 0.0;
    double deep_feet_water_ratio = 0.0;
    double raw_deep_ocean_ratio = 0.0;
    double tidal_ratio = 0.0;
    bool on_tidal_flat = false;
    double inland_grass_ratio = 0.0;
    double inland_snow_ratio = 0.0;
    double beach_sand_ratio = 0.0;
    double pier_ahead_ratio = 0.0;
    std::optional<Contour2DPlan> contour_plan;
    double fallback_steer_err_x_720 = 0.0;
    bool has_fallback_steer = false;

    // 地图位姿与地形分区（可选；缺失时自动退化为纯视觉判据）
    bool has_map_pose = false;
    nav::Vec2d map_pose_xy{};
    double map_pose_yaw_deg = 0.0;
    bool map_pose_yaw_known = false;
    bool map_in_true_shoal = false;
    bool map_in_safe_wade = true; // has_map_pose=true 且越过 S_safe 边界时置 false
    const nav::WeightedTraversableGrid* coastal_grid = nullptr;
    const nav::TerrainZonesData* terrain_zones = nullptr;
    const std::vector<Point>* pending_shoal_cells = nullptr;

    // 外部事件信号（互斥优先级：深海硬拦截 > 交互捕获 > 草地回岸 > 浅滩扫滩 > 沿海巡航）
    bool capture_or_interact_active = false;
    bool shoal_sweep_requested = false;
};

struct CoastalPickupTickOutput {
    CoastalPickupState state = CoastalPickupState::CoastCruise;
    bool state_changed = false;
    bool should_invalidate_frame_caches = false;
    bool deep_sea_hard_intercept = false;
    bool shallow_wade_unlocked = false;

    // 巡航/回岸执行指令
    double target_beach_offset_px_720 = 50.0;
    double yaw_dx_px_720 = 0.0;
    double walk_angle_rad = -1.5707963267948966; // 默认正前推
    bool walk_forward = true;
    bool need_pivot = false;

    // 草地地图/视觉回岸诊断
    bool grass_return_used_map = false;
    double grass_return_target_yaw_deg = 0.0;
    std::optional<Point> grass_return_target_cell;
};

// 赶海 P/PD 适配器与五态状态机控制器（零副作用复用 PureYawEdgePDController 与 compute_inland_away_walk_angle）。
class CoastalPickupPdAdapter {
public:
    explicit CoastalPickupPdAdapter(CoastalPickupPdConfig cfg = {}) noexcept;

    const CoastalPickupPdConfig& config() const noexcept { return cfg_; }
    void set_config(CoastalPickupPdConfig cfg) noexcept;

    CoastalPickupState state() const noexcept { return state_; }
    int transition_count() const noexcept { return transition_count_; }
    int pd_reset_count() const noexcept { return pd_reset_count_; }
    int deep_sea_streak() const noexcept { return deep_sea_streak_; }
    int grass_enter_streak() const noexcept { return grass_enter_streak_; }
    int grass_exit_streak() const noexcept { return grass_exit_streak_; }
    double grass_return_cooldown_until_s() const noexcept { return grass_return_cooldown_until_s_; }

    // 外部强制切换（如越界恢复、卡死脱困、捕获开始/结束）同样触发状态隔离与 PD 清零。
    void force_state(CoastalPickupState next, double now_s) noexcept;
    void reset() noexcept;

    // 只读预判本帧送入 step() 是否会触发纯深海硬拦截（与 evaluate_deep_sea_hazard 共享单一判据，杜绝调用侧条件漂移）。
    bool would_trigger_deep_sea_hazard(const CoastalPickupTickInput& in) const noexcept;

    CoastalPickupTickOutput step(const CoastalPickupTickInput& in);

private:
    bool transition_to(CoastalPickupState next, double now_s) noexcept;
    bool is_deep_sea_streak_sample(const CoastalPickupTickInput& in) const noexcept;
    bool evaluate_deep_sea_hazard(const CoastalPickupTickInput& in, bool shallow_unlocked) noexcept;
    bool is_standing_on_grass_now(const CoastalPickupTickInput& in) const noexcept;
    bool is_exited_grass_now(const CoastalPickupTickInput& in) const noexcept;

    CoastalPickupPdConfig cfg_{};
    coastal::PureYawEdgePDController pd_;
    CoastalPickupState state_ = CoastalPickupState::CoastCruise;
    double state_entered_at_s_ = -1e9;
    double grass_return_cooldown_until_s_ = -1e9;
    int deep_sea_streak_ = 0;
    int grass_enter_streak_ = 0;
    int grass_exit_streak_ = 0;
    int transition_count_ = 0;
    int pd_reset_count_ = 0;
};

// 赶海目标趋近安全门控：仅拦截纯深海水线另一侧的目标，浅滩内生物（in_shallow_wade=true）解除 60px 混水屏障。
bool try_blend_pickup_target_steer(double target_x,
                                   const ImageView& fv,
                                   double mapper_scale,
                                   const CoastlineAnalysis& deep_coast,
                                   OceanSide side,
                                   bool in_shallow_wade,
                                   double& steer_dx) noexcept;

// 赶海自动疾跑纯安全门控输入：确保仅在多指直行巡航/浅滩直线段放行，远离深海、木栈桥、大转弯、礁石、追捕与拾取。
struct CoastalPickupSprintGateInput {
    bool auto_sprint_enabled = false;
    bool multitouch_available = false;
    bool commanded_walk = false;
    double walk_mag = 0.0;
    CoastalPickupState state = CoastalPickupState::CoastCruise;
    bool reef_avoid_blocked = false;
    bool out_of_zone = false;
    bool lobster_warning_active = false;
    bool need_pivot = false;
    double abs_yaw_dx_720 = 0.0;
    double deep_ahead_water_ratio = 0.0;
    double deep_feet_water_ratio = 0.0;
    double pier_ahead_ratio = 0.0;
    bool has_coastal_evidence = true;
    double inland_grass_ratio = 0.0;
    double inland_snow_ratio = 0.0;
    int stall_ticks = 0;
    int lost_streak = 0;
    bool chase_or_pickup_active = false;
    double now_s = 0.0;
    double suppress_until_s = -1e9;
};

bool should_engage_coastal_pickup_sprint(const CoastalPickupSprintGateInput& in) noexcept;

// 统一地图回岸目标锁存状态：消除 GrassReturn 与 hybrid_return_shore_goal 互抢方向盘及跨中垂线来回折返。
struct ReturnShoreGoalLockState {
    std::optional<Point> locked_goal;
    double lock_set_t = -1e9;
    double progress_t = -1e9;
    double best_dist = 1e9;
    double last_cand_eval_t = -1e9;
    std::optional<nav::Vec2d> last_pose_xy;
    std::vector<Point> blocked_goals;
};

struct ReturnShoreGoalDecision {
    std::optional<Point> active_goal;
    bool switched = false;
    bool stalled_blocked = false;
};

ReturnShoreGoalDecision update_locked_return_shore_goal(
    ReturnShoreGoalLockState& st,
    double now_s,
    nav::Vec2d cur_pos_xy,
    bool on_coast_cell,
    std::optional<Point> candidate_goal) noexcept;

} // namespace petit::explore
