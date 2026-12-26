#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "petit/image.hpp"
#include "petit/types.hpp"
#include "petit/water_vision.hpp"

namespace petit {

// 2D 欧氏距离场等高线纯追踪规划结果（坐标均归一化到 1280x720 基准）。
struct Contour2DPlan {
    OceanSide ocean_side = OceanSide::None;
    double bearing_deg = 0.0;         // [-180, +180]：>0 右转，<0 左转
    double preview_bearing_deg = 0.0; // 远处 280px 弯道前瞻偏角
    double dist_to_lane_px = 0.0;     // 角色到等高线巡逻轨最近欧氏距离（720p 像素）
    double player_ocean_dist_px = 0.0;// 角色到最近海面/木码头边界欧氏距离（720p 像素）
    double target_x_720 = 640.0;
    double target_y_720 = 420.0;
    double nearest_x_720 = 640.0;
    double nearest_y_720 = 420.0;
    double preview_x_720 = 640.0;
    double preview_y_720 = 420.0;
    double arc_ahead_px = 0.0;
    // 复用同一精确 L2 距离场派生的紧贴海边几何指标（720p 基准）。
    double desired_offset_px_720 = 55.0;
    double signed_offset_err_px_720 = 0.0;     // player_ocean_dist_px - desired_offset_px_720（>0 偏内陆，<0 偏近水）
    double ahead_walkable_width_px_720 = 0.0;  // 脚前直行走廊中心线距最近水域/码头的安全宽度
    bool too_close_to_water = false;           // 距最近水线/码头 < 26px，防踩水
    bool drifted_inland = false;               // 距海面过远（> max(95px, desired+40px)），需向海收敛
    bool used_fallback_offset = false;         // 原偏移等高线为空时降级至 0.55*d_target
};

struct Contour2DSteerStep {
    bool need_pivot = false;
    bool turning_seaward = false;
    int dx = 0;
};

// 纯 C++20 Felzenszwalb 两遍精确 L2 欧氏距离变换（O(W*H)）。
// 输入二值障碍掩膜（非 0 为障碍/水域，0 为可通行陆地），返回每像素到最近障碍像素的精确欧氏距离。
std::vector<float> compute_edt_l2(const ImageView& blocked_mask);

// #382 2D 绿线贴边绕码头默认外扩安全缓冲（720p 基准像素，运行期按掩膜分辨率自动缩放）。
inline constexpr double kDefaultPierExtraPadPx720 = 52.0;

// 基于 2D 距离场等高线与有向弧长纯追踪计算海岸巡逻目标（兼容 320x180 工作掩膜或 1280x720 全尺寸掩膜）。
// 自动过滤未触屏边的内陆孤立水洼/蓝礁假海面；若等高线为空自动降级至 0.55*d_target。
// pier_extra_pad_px_720 指定木码头障碍整体外扩缓冲（默认 52px）；allow_pier_only=true 时在绕码头尖端短暂失海仍沿码头外缘规划。
std::optional<Contour2DPlan> plan_coastal_contour_2d(
    const ImageView& ocean_mask,
    OceanSide ocean_side,
    const ImageView& pier_mask = {},
    double desired_offset_px_720 = 55.0,
    double lookahead_px_720 = 165.0,
    double preview_px_720 = 280.0,
    double player_x_720 = 640.0,
    double player_y_720 = 420.0,
    double pier_extra_pad_px_720 = kDefaultPierExtraPadPx720,
    bool allow_pier_only = false);

// 2D 等高线纯追踪转向律（|b|>55° 原地转向；|b|<=5.5° 死区；抗摆动与持续过弯增益自适应）。
Contour2DSteerStep contour_2d_steer_step(OceanSide ocean_side,
                                         double bearing_deg,
                                         double last_bearing_deg);

// 传统 1D 海岸偏移转向律（海侧急弯 >165px 提前原地转向；持续过弯 0.42 增益；反号抖动 0.20 阻尼）。
Contour2DSteerStep legacy_1d_steer_step(OceanSide ocean_side,
                                        double err_x,
                                        double last_err_x);

// 脚前直行走廊门控的 90° 内凹海湾转向覆盖：仅在脚前直行走廊与前方海面同时受阻时输出 ±230px 原地过弯，
// 常规远海 fr>=0.68 仅温和偏航 ±165px（不中断步行）。
double apply_concave_bay_steering(OceanSide ocean_side,
                                  double err_x,
                                  double front_ocean_ratio,
                                  double ahead_corridor_water_ratio,
                                  double inward_bend_px);

// 视角旋转半角弧线前向位移还原（防止沿弯岸平滑弧线巡逻被误判原地停滞）。
double curved_forward_progress_px(double dx_px, double dy_px, double angle_deg);

// ---- S-curve 平滑 180° 掉头伺服（纯状态机，零 I/O） ----

enum class SmoothTurnAction {
    Backoff,
    Yaw,
    Rollback,
    Locked,
    Fallback,
};

struct SmoothTurnConfig {
    double backoff_s = 0.48; // 长于角色原地转身动画，确保真正退离岩壁/弯角
    int ramp_end_dx = 180;
    int ramp_min_dx = 75;
    int ramp_max_dx = 95;
    int cruise_end_dx = 620;
    int cruise_dx = 130;
    int late_search_dx = 110;
    int converge_start_dx = 560;
    int fine_min_dx = 35;
    int fine_max_dx = 85;
    double fine_kp = 0.30;
    int reverse_min_dx = 35;
    int reverse_max_dx = 55;
    int max_reverse_adjusts = 3;
    int min_turn_dx = 580;
    int max_total_dx = 2100;
    double max_duration_s = 4.8;
    double min_ocean_ratio = 0.04;
    double tight_err_px = 95.0;
    double edge_err_px = 125.0;
    int edge_confirm_frames = 2;
    double max_ahead_water = 0.28;
    int rollback_max_step_dx = 105;
};

struct SmoothTurnStep {
    SmoothTurnAction action = SmoothTurnAction::Fallback;
    int yaw_dx = 0;
    double backoff_s = 0.0;
    OceanSide target_side = OceanSide::None;
    int net_yaw_dx = 0;
};

class SmoothTurnServo {
public:
    explicit SmoothTurnServo(OceanSide old_ocean_side,
                             SmoothTurnConfig cfg = {},
                             bool close_to_rock = true);

    int net_yaw_dx() const noexcept { return net_yaw_dx_; }
    int total_abs_dx() const noexcept { return total_abs_dx_; }
    OceanSide target_side() const noexcept { return new_side_; }

    // 02-02: 当底层 drag_camera 返回失败时回撤预提交的偏航记账，防止无效触控推高进角/预算。
    void revert_unapplied_yaw(int failed_dx) noexcept;

    SmoothTurnStep step(double now_s,
                        OceanSide obs_side,
                        double ocean_ratio,
                        bool has_ahead_coast,
                        std::optional<double> steer_err_x,
                        double ahead_water_ratio);

private:
    SmoothTurnStep enter_rollback();
    SmoothTurnStep step_rollback();
    std::optional<int> compute_s_curve_dx(OceanSide obs_side,
                                          bool has_ahead_coast,
                                          std::optional<double> steer_err_x);

    OceanSide old_side_ = OceanSide::None;
    OceanSide new_side_ = OceanSide::None;
    int turn_sign_ = -1;
    SmoothTurnConfig cfg_{};

    SmoothTurnAction stage_ = SmoothTurnAction::Yaw;
    int net_yaw_dx_ = 0;
    int max_progress_dx_ = 0;
    int total_abs_dx_ = 0;
    int reverse_adjusts_ = 0;
    int edge_confirm_streak_ = 0;
    std::optional<double> start_s_;
    bool has_best_target_ = false;
    double best_target_score_ = -1e18;
    int best_target_yaw_ = 0;
    OceanSide best_target_side_ = OceanSide::None;
    int rollback_goal_yaw_ = 0;
    OceanSide rollback_goal_side_ = OceanSide::None;
    OceanSide locked_side_ = OceanSide::None;
};

// ---- 360° 抬头扫海与步数回退 ----

// 计算下半带有效海面占比；抬头扫海阶段开启 filter_sky 可剔除高亮度浅天蓝误检。
double compute_ocean_scan_ratio(const ImageView& bgr_frame,
                                const ImageView& ocean_mask,
                                double exclude_top_frac = 0.0,
                                bool filter_sky = false);

// 按原始扫海总步数与最佳帧步号计算精确反向回退步数（不依赖 px_per_deg 标定）。
int compute_rewind_scan_steps(int best_step, int total_steps);

// #468 安全停止前最后一次「后退 1.5s + 俯视/抬头两级 360° 重扫」有界自救控制（每局有界防死循环）。
inline constexpr double kLostCoastStopRetryBackoffS = 1.5;

struct LostCoastStopRetryResult {
    bool attempted = false;
    bool recovered = false;
    OceanSide side = OceanSide::None;
    bool used_raised_scan = false;
};

LostCoastStopRetryResult run_lost_coast_stop_retry(
    bool& retry_used,
    const std::function<bool()>& should_abort_fn,
    const std::function<bool(double backoff_s)>& backoff_fn,
    const std::function<OceanSide(bool raised)>& scan_fn,
    double backoff_s = kLostCoastStopRetryBackoffS);

// ---- Tier-1 / Tier-2 防死循环内陆轻绕预算决策 ----

struct InlandNudgeBudget {
    int max_stages = 0;
    double min_ocean_ratio = 0.12;
};

InlandNudgeBudget select_inland_nudge_budget(
    bool use_contour_2d,
    int quick_stall_streak,
    double ocean_ratio,
    double walk_time_s,
    double last_inland_nudge_walk_s,
    double ahead_corridor_water_ratio,
    std::optional<double> player_ocean_dist_px_720 = std::nullopt,
    double cooldown_s = 20.0);

// ---- 纯 C++20 木码头视觉分割、障碍分析与归岸移交判定 ----

// 像素计数与边界坐标统一归一化至 1280x720 基准。
struct PierObstacleState {
    bool detected = false;
    int ahead_px = 0;
    int near_feet_px = 0;
    int total_px = 0;
    std::optional<double> pier_cx_720;
    std::optional<double> pier_left_x_720;
    std::optional<double> pier_right_x_720;
    std::optional<double> pier_top_y_720;
    std::optional<double> pier_bottom_y_720;
    bool blocking_center = false;
    // y < 0.64h 区域的归一化 720p 码头像素（-1 表示未统计；>=0 由 analyze_pier_obstacle 精确计算，防后方残片误锁）。
    int side_front_px = -1;
    // 严格码头禁区信号：detected || blocking_center || near_feet_px >= 2500 || under_feet_px >= 2500（不放宽任何现有阈值）。
    bool in_no_go_zone = false;
    // 角色真实脚底中线区 (y ∈ [0.55h, 0.75h], x ∈ [0.40w, 0.60w]，覆盖 y=396..540@720p) 的归一化 720p 码头像素；
    // 补齐原 feet_roi (y<=468) 下界盲区，严格左右对称，防踩上坡道中上部时提前放行交回主巡海。
    int under_feet_px = 0;
};

// 输出 320x180 二值掩膜（255=探入/紧贴海面的木码头结构）；保守零误报，拒绝夕阳暖滩与内陆木屋。
Image segment_wooden_pier(const ImageView& bgr_frame, const ImageView& ocean_mask_small);

PierObstacleState analyze_pier_obstacle(const ImageView& pier_mask,
                                        int ahead_min_px_720 = 16000);

bool is_pier_in_side_front(const PierObstacleState& pier,
                           double player_feet_y_720 = 420.0);

bool pier_return_shoreline_reacquired(const CoastlineAnalysis& coast,
                                      OceanSide ocean_side,
                                      bool pier_in_side_front,
                                      int pier_total_px,
                                      double lane_tol_px_720 = 65.0);

// Phase 2 过桥后允许叠加近岸白浪扩展：码头已甩至屏底后方（!pier_in_side_front && !in_no_go_zone && top_y >= 380）
// 时即使桥尾仍在画面底角（total_px >= 3500），也允许叠加已天然排除 pier_mask 的白浪扩展以重锁海岸线。
bool pier_phase2_allow_surf_extension(const PierObstacleState& pier, bool pier_in_side_front);

// Phase 2 过桥归岸成功交回主巡海判定：严格要求前方无桥且脚下干净，支持开阔平沙滩见海干净交回。
// allow_open_beach_handoff=false 时仅允许标准贴岸重锁（避免 Phase 2 首拍零切海即过早交回），至少切海后放行开阔沙滩交回。
bool pier_phase2_should_handoff(const CoastlineAnalysis& coast,
                                OceanSide ocean_side,
                                const PierObstacleState& pier,
                                bool pier_in_side_front,
                                double raw_deep_ocean_ratio,
                                double seg_ocean_ratio,
                                double beach_sand_ratio,
                                bool allow_open_beach_handoff = true);

// Phase 2 停滞或超时收尾时判断是否应直接交回主巡海（而非倒车退回已绕过的坡道口）。
bool pier_phase2_should_handoff_on_exit(const PierObstacleState& pier,
                                        bool pier_in_side_front,
                                        double coast_ocean_ratio,
                                        double seg_ocean_ratio,
                                        double raw_deep_ocean_ratio);

// 深内陆绕桥（avoid_pier=true）完结硬校验：严禁踩在甲板或白伞遮挡甲板时误报绕桥成功。
bool is_pier_clear_for_inland_bypass_success(const PierObstacleState& pier);

// 守卫式移动（stop_on_pier=true）阻断判定：除标准禁区与近脚 >=2000 外，拦截白伞遮挡型甲板（ahead>=12k && side_front>=12k）。
bool is_pier_guarded_walk_blocked(const PierObstacleState& pier);

// 绕桥失败准备掉头前的近距木码头坡道口判定：命中时禁止紧贴坡口原地 180° 掉头把脸转成正对上坡。
bool is_pier_close_before_uturn(const PierObstacleState& pier);

// ---- R15 绕码头 Phase 1 纯几何避障决策与防浪花浅滩误判 completely_inland 护栏 ----

struct PierPhase1MoveDecision {
    double clearance_px = 999.0;
    bool pier_visibly_behind = false;
    bool exited_after_pass = false;
    bool cleared_pier = false;
    bool shifting_inland = false;
    bool wide_wall_ahead = false;
    bool pure_inland_step = false;
};

// 绕木码头 Phase 1 步进判定（严格 L/R 镜像对称）：
// - 坡道探过中线 (clearance <= -40) 或封锁中线且下缘逼近躯干/脚前 (bottom_y >= 290)，或宽墙横亘/脚底踩板时，
//   强制纯 inland_angle 横移，待坡道尖端撤出中线侧前方后再切回斜前/直行；
// - 脚底中线区 (under_feet_px >= 2500) 命中时绝对禁止 pier_visibly_behind / exited_after_pass 提前放行；
// - 侧隙 >= 80px 且脚底干净时严格保持纯直行契约。
PierPhase1MoveDecision evaluate_pier_phase1_step(
    OceanSide ocean_side,
    const PierObstacleState& pier,
    bool prev_shifting_inland,
    bool seen_pier_beside,
    double forward_s,
    int stall_cnt);

// 绕木码头 Phase 1 真正清桥判定（一次性绕桥 Shift-Left 几何契约）：
// - 前方/侧前/脚下无桥残余且 total_px < clear_total_max_px 时直接放行；
// - 若桥体已完整甩至角色脚后（pier_visibly_behind && pier_top_y >= 420 && ahead < 2000），
//   放宽脚后桥尾残余 total_px 上限至 max(clear_total_max_px, 14000)，避免已过桥却继续向内陆硬走撞草倒车重绕。
bool is_pier_phase1_truly_clear(
    const PierPhase1MoveDecision& decision,
    const PierObstacleState& pier,
    int clear_side_max_px,
    int clear_total_max_px) noexcept;

// 计算绕木码头 Phase 1 盲区陆移预算上限（秒）：
// - 常规小码头维持 <=2.8s / 2.2s 防深入内陆；
// - 宽大码头维持 configured_wide_blind_s（默认 5.5s），并在草/雪安全 (<25%) 时防止清桥尾部 total_px 跌破 12k 触发断崖回落；
// - 超大型主岛大码头（ahead/total >= 55k）且草/雪安全时放宽至 max(configured_wide_blind_s, 8.0s)，消除 6.4s 腰斩二次重绕。
double compute_pier_phase1_max_blind_inland_s(
    bool saw_wide_pier,
    bool saw_giant_dock,
    double base_blind_inland_s,
    double configured_wide_blind_s,
    int pier_total_px,
    double beach_sand_ratio,
    double inland_grass_ratio,
    double inland_snow_ratio) noexcept;

// 绕木码头 Phase 1 已充分越过码头判定：
// 宽大码头正常要求前推 >=1.10s 且陆移 >=0.60s；但若沿草/雪边缘（hug_grass_edge）直线前推绕过大码头，
// inland_moved_s 会冻结在 <0.60s（实测 0.40s）导致已彻底清桥（pier<1500px）仍死锁在 Phase 1 直冲草坪。
// 此时只要持续有效前推 >=1.60s（>=4 拍）且码头已彻底清空（<1500px）或完整落于脚后（<3500px），立即放行进入 Phase 2 归岸。
bool has_pier_phase1_moved_past(
    bool saw_wide_pier,
    double forward_s,
    double inland_moved_s,
    int phase1_step_count,
    int pier_total_px,
    bool pier_visibly_behind) noexcept;

// 丢海连续 >=6 拍时判断是否确属真内陆（草地/雪地或纯非滩无水地面）以直接触发 180° 折返；
// 站在 0 草/0 雪的浅滩、浪花水线或湿暗沙滩上时返回 false，转交平视扫海重锁原海岸线。
bool should_trigger_completely_inland_uturn(
    bool s3_inland_no_water,
    double raw_deep_ocean_ratio,
    double ocean_ratio,
    double horizon_ocean_ratio,
    double beach_sand_ratio,
    double inland_grass_ratio,
    double inland_snow_ratio,
    bool on_tidal_flat,
    double tidal_ratio);

// ---- R14 宽海葵滩空气墙上界、平视扫海锁侧校验与归岸早停纯几何判定 ----

struct TidalDeepWallGuardDecision {
    bool far_from_deep_ocean = false;   // 宽浅滩腹地已远离真深水 (raw>=250px 或 oc<12%)，解除禁向海压制
    bool surf_shore_close = false;      // 近岸或真近深水保护区（禁止叠加向海收敛/压弯）
    bool tidal_deep_wall_close = false; // 真贴浅滩深水空气墙（raw<=230px 且 oc>=14% 且 gdist<=50px）
    double effective_water_dist_px = 0.0;
};

// 严格区分「真贴深水空气墙 (raw<=230px, oc>=14%, gdist<=50px)」与「宽海葵滩腹地远离深水 (raw>=250px || oc<12%)」。
TidalDeepWallGuardDecision evaluate_tidal_deep_wall_guard(
    bool on_tidal_flat,
    double raw_ocean_dist_px,
    double guard_ocean_dist_px,
    double ocean_ratio,
    bool pier_any_nearby,
    bool boulder_ahead,
    OceanSide side);

struct ScanLockOceanValidity {
    bool valid = false;
    bool rejected_weak_tidal_sliver = false;
    bool rejected_ocean_behind_back = false;
    bool rejected_inland_facing = false;
    OceanSide confirmed_side = OceanSide::None;
    double ocean_cy_norm = 0.5;
    double upper_ocean_ratio = 0.0;
};

// 平视扫海落锁前的真深海门槛、背面残片拦截与朝向校验（严格 L/R 对称）。
ScanLockOceanValidity evaluate_scan_lock_ocean_validity(
    const ImageView& deep_mask_hud,
    const ImageView& ext_mask_hud,
    double raw_deep_ocean_ratio,
    double seg_ocean_ratio,
    bool on_tidal_flat,
    double tidal_ratio,
    double beach_sand_ratio,
    double inland_grass_ratio,
    double inland_snow_ratio,
    double deep_confirm_min,
    bool allow_seg_ratio_boost);

struct SeawardReturnStepDecision {
    bool reached_lane = false;
    bool abort_inland = false;
    double effective_dist_px = 1e9;
};

// return_seaward_after_bypass 单拍归岸确认与内陆草地早停判定（拒绝宽浅滩 oc=3% 假归岸）。
SeawardReturnStepDecision evaluate_seaward_return_step(
    bool on_tidal_flat,
    double coast_ocean_ratio,
    double raw_deep_ocean_ratio,
    double front_ocean_ratio,
    double ahead_corridor_water_ratio,
    double beach_sand_ratio,
    double effective_grass_ratio,
    double inland_snow_ratio,
    double initial_grass_ratio,
    int step_idx,
    bool has_contour_plan,
    double raw_dist_px,
    double surf_dist_px,
    double target_max_ocean_dist_px,
    bool has_steer_err,
    bool on_1d_lane,
    bool terrain_abort_hint);

// ---- 无依赖 3-DOF 码头几何控制数学 ----
// 世界坐标系：原点在木坡道内陆端中心，+X 朝海，+Y 为 Right 巡逻前向 (yaw=0°)，-Y 为 Left 巡逻前向 (yaw=±180°)。

struct PierWaypoint {
    double x = 0.0;
    double y = 0.0;
};

// 输出相机水平偏航校正像素增量；仅在 (deadband_deg, max_err_deg] 区间生效并限幅至 [-180, 180]。
int pier_yaw_align_dx(double yaw_deg,
                      OceanSide ocean_side,
                      double px_per_deg = 8.0,
                      double deadband_deg = 4.5,
                      double max_err_deg = 55.0);

bool is_pose_on_pier_deck(double x, double y);

std::vector<PierWaypoint> plan_pier_bypass_waypoints(double x,
                                                     double y,
                                                     OceanSide ocean_side);

// 将世界位移 (dx_w, dy_w) 按当前偏航 yaw_deg 映射为 VirtualJoystick::push 屏幕角（弧度：-PI/2=前, 0=右, +PI/2=后, PI=左）。
// keep_forward=true 时将斜前扇区从 ±67.5° 扩宽至 ±82.0°，避免偏航抖动退化为纯横移。
double pier_world_delta_to_joystick_angle(double dx_w,
                                          double dy_w,
                                          double yaw_deg,
                                          bool keep_forward = false);

// ---- 抗旋转/抗侧滑 4-DOF 海岸陆地地标里程计 ----

struct ShoreKeypoint {
    float x = 0.0f; // 640x360 坐标
    float y = 0.0f;
    float response = 0.0f;
    std::array<std::uint64_t, 4> desc{}; // 256-bit 旋转不变二值描述子
};

struct ShoreFeatures {
    std::vector<ShoreKeypoint> keypoints;
};

struct ShoreMatchResult {
    bool matched = false;
    int inliers = 0;
    double dy_1280 = 0.0; // >0 表示地面向下滚动（角色向前推进）
    double dx_1280 = 0.0;
    double angle_deg = 0.0;
};

// 提取静态陆地空间分桶地标（屏蔽海浪/HUD/手机端左摇杆与角色区，32x32 格至多 3 点，耗时 <2ms）。
ShoreFeatures extract_shore_features(const ImageView& frame_bgr,
                                     const ImageView& ocean_mask = {});

// 2 点 RANSAC 4-DOF 相似变换估计角色脚下 (640,420) 的真实陆地净位移（抗镜头旋转与沿巨石斜向侧滑）。
ShoreMatchResult match_shore_progress(const ShoreFeatures& old_feat,
                                      const ShoreFeatures& curr_feat);

} // namespace petit
