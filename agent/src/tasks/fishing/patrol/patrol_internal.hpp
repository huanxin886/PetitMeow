#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "petit/coastal/coastal_contour_tracker.hpp"
#include "petit/coastal/coastal_obstacle_avoidance.hpp"
#include "petit/coastal/smooth_turn_servo.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/runtime_shot.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"
#include "../core/fishing_core.hpp"

namespace petit {

namespace detail {

struct InlandEscapeFrameResult {
    petit::coastal::InlandEscapeDecision decision{};
    double grass_ratio = 0.0, snow_ratio = 0.0, inland_dx = 0.0, inland_dy = 0.0;
};

struct PatrolGroundMotionEval {
    bool had_cam_yaw = false;
    double curved_prog_px = 0.0;
    bool genuine_fwd_scroll = false, curved_moving = false, confirmed_fwd_this_step = false;
    bool land_stationary = false, pure_horiz_yaw_stall = false;
};

InlandNudgeBudget select_inland_nudge_budget_for_terrain(
    bool use_contour_2d, int quick_stall_streak, double ocean_ratio, double walk_time_s,
    double last_inland_nudge_walk_s, double ahead_corridor_water_ratio,
    std::optional<double> player_ocean_dist_px_720, bool on_tidal_flat,
    bool boulder_deadend_stall, double inland_grass_ratio, double cooldown_s = 20.0);
double compute_deep_bay_inland_carve_rad(OceanSide side, double eff_bearing_deg, double ahead_corridor_water_ratio);
bool should_abort_inland_bypass_for_terrain(const ImageView& frame_bgr, const CoastalSceneSegment& scene,
                                            double effective_ocean_ratio, bool blind_bridge_mode);
double detect_front_star_grass_ratio(const ImageView& frame_bgr, const ImageView& ocean_mask,
                                     const ImageView& pier_mask, const ImageView& tidal_mask);
InlandEscapeFrameResult detect_inland_escape_vector(const ImageView& frame_bgr, const ImageView& pier_mask,
                                                    double fallback_angle_rad = -VirtualJoystick::kPi * 0.5,
                                                    OceanSide last_known_side = OceanSide::None,
                                                    bool include_night_teal_turf = false);
HorizonCoastCandidate evaluate_horizon_coast_candidate(const ImageView& bgr_frame, const CoastalSceneSegment& scene,
                                                       const CoordMapper* mapper);
bool is_oblique_foot_travel_progress(bool boulder_blocking_front, int inliers, double dx_1280, double dy_1280, double eff_dt);
bool should_clear_post_reseat_on_tidal_flow(bool on_tidal_flat, double tidal_ratio, bool boulder_blocking_front,
                                            bool place_warned, bool joy_vis_idle, bool land_stationary,
                                            int post_reseat_fwd_count, double last_confirmed_fwd_progress_t,
                                            double place_reseat_wall_t);
bool should_accept_tidal_bypass_ocean_turn(bool avoid_pier, const CoastalSceneSegment& sc,
                                           const Close3DBoulderHit& b3d, OceanSide side);
PatrolGroundMotionEval evaluate_patrol_ground_motion(bool commanded_walk, bool land_ok, double land_mad,
                                                     double land_shift, double mot, double sdx, double sdy,
                                                     double window_yaw_dx, double deg_per_px,
                                                     bool land_observable = true) noexcept;
std::uint64_t compute_frame_scene_cache_hash(const ImageView& rf) noexcept;
std::optional<FishShadow> update_river_fish_confirm_streak(int& streak, std::optional<Point>& last_pt,
                                                           const std::vector<FishShadow>& fishes,
                                                           double scale, double max_dist_720 = 160.0);
std::pair<double, double> estimate_inland_shift_720_for_test(const ImageView& prev_bgr, const ImageView& cur_bgr, OceanSide side);
int run_inland_bypass_with_recovery_for_test(TaskContext& ctx, VirtualJoystick& stick, nav::NavSession& nav,
                                             OceanSide side, double desired_offset_px, int max_stages,
                                             double min_ocean_ratio, const CoastalSegmenterAI* seg_ai,
                                             bool continuous_sprint_active, bool avoid_pier);

} // namespace detail

namespace patrol_internal {

constexpr double kAccessibilityPushDtS = 0.26;
enum class GuardWalkStatus { Done, Ocean, OceanLost, Stalled, Pier, Stopped };
enum class FishAttemptResult { Caught, Missed, OutOfRange, CastRejected, CompetitorAborted, StaminaStop, Aborted };
enum class PatrolGuardAction { Ok, Continue, RecoveredNet, RecoveredOverlay, RodEquipped, Abort };

struct PatrolTickGuardState {
    double last_call_check_t = -1e9;
    double last_friend_popup_t = -1e9;
    double last_dlg_check_t = -1e9;
    double last_bag_ocr_t = -1e9;
    bool rod_checked = false;
};

struct ApproachFishResult {
    bool reacquired = true, hit_waterline = false, stalled = false;
    int steps_taken = 0, lost_steps = 0;
    double final_dist_720 = 0.0;
};

struct NavMotionTracker {
    nav::NavSession* nav = nullptr;
    Image prev_frame;
    double last_t = 0.0;
    bool was_moving = false, was_pulse = false, was_sprinting = false;
    double move_angle = -VirtualJoystick::kPi * 0.5, move_mag = 0.0, pending_cam_dx = 0.0;
    int recovery_stalls = 0;
    double recovery_cooldown_until = -1e9;
    std::int64_t override_rev = 0;
    bool prev_out_of_zone = false;

    void init(nav::NavSession& session, double start_t);
    void flush_yaw();
    void reset(double now_s);
    void begin_tick(const Image& cur_frame, double now_s, bool passive = false);
    void end_tick(const VirtualJoystick& stick, bool discrete_step, bool commanded_walk,
                  double walk_angle, double walk_mag, Image&& cur_frame, double now_s, bool sprinting = false);
    void flush_final(double now_s);
};

// 地形与掩膜辅助
const BeachSegmenterAI* resolve_patrol_beach_seg(const TaskContext& ctx, const CoastalSegmenterAI* seg_ai,
                                                 bool allow_onnx = true) noexcept;
inline CoastalSceneSegment segment_patrol_frame(const TaskContext& ctx, const ImageView& fv,
                                                const CoastalSegmenterAI* seg_ai,
                                                bool allow_onnx = true, bool force_beach_seg = false) {
    // 独立抓帧子流程（扫海/绕桥/绕障等）若外层未绑定同帧缓存，就地挂接 ScopedFramePerception 共享 coastal_seg+beach_seg 降采样。
    perception::FramePerception local_fp;
    std::optional<perception::onnx::ScopedFramePerception> local_scope;
    if (!fv.empty() && !perception::onnx::ScopedFramePerception::matches_frame(fv)) {
        local_fp.reset_for_frame(fv, 0u);
        local_scope.emplace(local_fp);
    }
    return segment_coastal_scene(fv, seg_ai, ctx.mapper, allow_onnx,
                                 resolve_patrol_beach_seg(ctx, seg_ai, allow_onnx), force_beach_seg);
}
double compute_raised_ocean_scan_ratio(const ImageView& bgr_frame, const ImageView& ocean_mask,
                                       double exclude_top_frac, const CoastalSceneSegment& scene);
bool startup_onnx_coast_conflicts_with_land(const ImageView& frame, const CoastalSceneSegment& scene,
                                            const CoordMapper* mapper);
std::optional<double> compute_deep_sea_line_bearing_deg(const ImageView& raw_deep_mask, OceanSide side);
void filter_pier_mask_by_texture(const ImageView& frame_bgr, CoastalSceneSegment& sc,
                                 const PierBypassTuningConfig& tuning);
double compute_surf_aware_shore_dist_px(const ImageView& frame_bgr, const ImageView& ocean_mask,
                                        const ImageView& pier_mask, const CoordMapper* mapper,
                                        double fallback_dist_px);
double compute_corridor_water_ratio(const ImageView& mask_small, int x0_720, int x1_720, int y0_720, int y1_720);

// 32x18 极低频宏观场景灰度锚点：天然滤除近岸翻涌白浪与角色迈步高频噪点，
// 专用于平滑湿沙滩/海角空气墙等 ORB 稀疏且局部 MAD 被浪花抬高场景的防卡死兜底。
inline constexpr int kLowresAnchorW = 32;
inline constexpr int kLowresAnchorH = 18;
struct LowresSceneAnchor {
    double wall_t = 0.0;
    std::array<std::uint8_t, static_cast<std::size_t>(kLowresAnchorW * kLowresAnchorH)> gray{};
};

[[nodiscard]] inline std::array<std::uint8_t, static_cast<std::size_t>(kLowresAnchorW * kLowresAnchorH)>
sample_lowres_scene_32x18(const ImageView& fv) noexcept {
    std::array<std::uint8_t, static_cast<std::size_t>(kLowresAnchorW * kLowresAnchorH)> out{};
    if (fv.empty() || fv.width() < kLowresAnchorW || fv.height() < kLowresAnchorH || fv.channels() < 3) {
        return out;
    }
    const int w = fv.width();
    const int h = fv.height();
    const int ch = fv.channels();
    for (int gy = 0; gy < kLowresAnchorH; ++gy) {
        const int y0 = (gy * h) / kLowresAnchorH;
        const int y1 = std::max(y0 + 1, ((gy + 1) * h) / kLowresAnchorH);
        const int y_step = std::max(1, (y1 - y0) / 4);
        for (int gx = 0; gx < kLowresAnchorW; ++gx) {
            const int x0 = (gx * w) / kLowresAnchorW;
            const int x1 = std::max(x0 + 1, ((gx + 1) * w) / kLowresAnchorW);
            const int x_step = std::max(1, (x1 - x0) / 4);
            int sum = 0;
            int cnt = 0;
            for (int y = y0; y < y1; y += y_step) {
                const std::uint8_t* row = fv.row(y);
                for (int x = x0; x < x1; x += x_step) {
                    const std::uint8_t* p = row + x * ch;
                    sum += (29 * static_cast<int>(p[0]) + 150 * static_cast<int>(p[1]) + 77 * static_cast<int>(p[2])) >> 8;
                    ++cnt;
                }
            }
            out[static_cast<std::size_t>(gy * kLowresAnchorW + gx)] =
                static_cast<std::uint8_t>(cnt > 0 ? (sum / cnt) : 0);
        }
    }
    return out;
}

[[nodiscard]] inline double compute_lowres_scene_mad(
    const std::array<std::uint8_t, static_cast<std::size_t>(kLowresAnchorW * kLowresAnchorH)>& a,
    const std::array<std::uint8_t, static_cast<std::size_t>(kLowresAnchorW * kLowresAnchorH)>& b) noexcept {
    int sum = 0;
    int cnt = 0;
    for (int y = 3; y < kLowresAnchorH; ++y) {
        for (int x = 0; x < kLowresAnchorW; ++x) {
            if (y >= 13 && (x < 10 || x >= 22)) continue;     // 屏蔽底角左摇杆与右侧动作键 HUD
            if (y >= 7 && y <= 12 && x >= 13 && x <= 18) continue; // 屏蔽居中角色与冲刺动作抖动
            const std::size_t idx = static_cast<std::size_t>(y * kLowresAnchorW + x);
            sum += std::abs(static_cast<int>(a[idx]) - static_cast<int>(b[idx]));
            ++cnt;
        }
    }
    return cnt > 0 ? (static_cast<double>(sum) / static_cast<double>(cnt)) : 99.0;
}

// 视觉位移与运动估计
std::pair<double, double> estimate_inland_shift_720(const ImageView& prev_bgr, const ImageView& cur_bgr, OceanSide side);
double inland_ground_motion_mad(const ImageView& prev_bgr, const ImageView& cur_bgr,
                                const ImageView& water_mask_small, bool* out_valid = nullptr,
                                bool trim_top_quarter = false);
double symmetric_bypass_scene_motion(const ImageView& prev_bgr, const ImageView& cur_bgr,
                                     OceanSide side, const ImageView& water_mask_small = {});

// 巡逻通用帧前守卫与周期漏斗记账（河流/街市桥共享）
PatrolGuardAction run_patrol_tick_guards(TaskContext& ctx, VirtualJoystick& stick, const PatrolFishingConfig& cfg,
                                         const ImageView& fv, double now, NetworkReconnectGuard& net_guard,
                                         PatrolTickGuardState& gs, PatrolFishingResult& res,
                                         bool& session_interrupted, bool& network_fatal_triggered,
                                         const char* mode_label_cn, bool check_rod_before_stamina = false,
                                         bool* out_call_dismissed = nullptr);
void record_patrol_fish_cycle_metrics(TaskContext& ctx, FishingFunnel& funnel, const char* algo_name,
                                      FishAttemptResult f_res, int delta_casts,
                                      int d_hooked_lost, int d_bite_to, bool detail_miss_funnel,
                                      double cycle_t0, double start_t, bool emit_periodic = false);

// 选鱼/靠鱼/尝试抛竿
// 海岸远缘（>285px）或大偏角（>58°）单帧 ONNX 候选强制走「不断疾跑的移动 2 帧确认」，
// 过滤冬日雪岸/浪花反光 1 帧假影追空与 83° 偏航，同时保留近距高置信真鱼零延迟停步。
[[nodiscard]] inline bool should_require_moving_2frame_fish_confirm(
    bool from_onnx, bool retrying_route_recast, double dist_720, double abs_bearing_deg) noexcept {
    return from_onnx && !retrying_route_recast && (dist_720 > 285.0 || abs_bearing_deg > 58.0);
}

// 正前顶边鱼影（cy<155 且 dist>265 且 |dx|<260）进瞄镜头轻微拉近易被推出上缘导致「瞄准起始未检出真实鱼影」取消；
// 保持当前疾跑再多推进 1~2 拍（~0.4s）即自然落入 cy>=165 / dist<=255 甜蜜区，零靠岸、零顶边取消。
[[nodiscard]] inline bool should_defer_top_edge_ahead_fish(
    bool retrying_route_recast, bool has_bobber_tpl, double dist_720,
    double abs_dx_720, double cy_720) noexcept {
    return !retrying_route_recast && has_bobber_tpl &&
           cy_720 < 155.0 && dist_720 > 265.0 && abs_dx_720 < 260.0;
}

// 水平转镜与正常抛竿/取消绝不改变相机俯仰角：空闲 HUD 确认后 120s 内跳过冗余 lock_top_down_pitch，
// 消除钓获与取消后 1.5–2.5s 断疾跑卡顿（异常/非空闲仍强制保底压俯视）。
[[nodiscard]] inline bool should_skip_post_attempt_pitch_relock(
    FishAttemptResult f_res, bool post_idle_ok, double now_s, double last_pitch_t) noexcept {
    const bool normal_attempt =
        (f_res == FishAttemptResult::Caught ||
         f_res == FishAttemptResult::Missed ||
         f_res == FishAttemptResult::OutOfRange);
    return normal_attempt && post_idle_ok && last_pitch_t > 0.0 && (now_s - last_pitch_t) < 120.0;
}

// 开局出生点已明确置身开阔海岸（非内陆、非木码头、无冬雪误海冲突）时，跳过 27s 手机大地图挂载直入纯视觉巡海。
[[nodiscard]] inline bool is_startup_already_open_coast(
    const CoastalSceneSegment& scene, const PierObstacleState& pier, bool land_conflict) noexcept {
    return !land_conflict &&
           scene.ocean.ocean_ratio >= 0.14 &&
           scene.raw_deep_ocean_ratio >= 0.10 &&
           scene.beach_sand_ratio >= 0.08 &&
           scene.pier_ratio < 0.04 &&
           pier.under_feet_px < 1200 &&
           pier.near_feet_px < 6000;
}

// 统一门控首拍开局地图挂载块：当构造函数已凭开阔海岸视觉探针跳过大地图时，严禁首拍再次调 ensure_island_map_ready 浪费 28s。
[[nodiscard]] inline bool should_run_startup_map_nav_block(
    bool arrived_via_nav, bool startup_skipped_map_attach, bool use_map_enabled, bool map_nav_to_start) noexcept {
    return !arrived_via_nav && !startup_skipped_map_attach && use_map_enabled && map_nav_to_start;
}

// 开局 360° 常规/抬头扫海与后退重扫均未锁定海面后，判定当前是否确认身处内陆从而放行 VisitUnstuck 自动回自家大码头复位：
// 只要非潮滩且零海面（oc<5%, deep<3%），无论纯草/雪地 (>=20%) 还是被 beach_seg 误判为沙地的池塘石板/泥岸 (>=25%) 均应复位。
[[nodiscard]] inline bool should_trigger_startup_coast_visit_reset(
    bool enable_visit_unstuck,
    bool on_tidal_flat,
    double tidal_ratio,
    double ocean_ratio,
    double raw_deep_ocean_ratio,
    double inland_grass_ratio,
    double inland_snow_ratio,
    double beach_sand_ratio) noexcept {
    if (!enable_visit_unstuck || on_tidal_flat || tidal_ratio >= 0.12) {
        return false;
    }
    if (ocean_ratio >= 0.05 || raw_deep_ocean_ratio >= 0.03) {
        return false;
    }
    return inland_grass_ratio >= 0.20 || inland_snow_ratio >= 0.20 || beach_sand_ratio >= 0.25;
}

// 瞄准态按需重分割门控（对齐鱼塘 pond_cast_aim.cpp:106）：
// 进瞄镜头缩放/平移 40–80px 或 face_step/pre_align 移步后，若静态预分割掩膜首次漏鱼，允许至多 2 次（间隔 >=0.25s）
// 对实时瞄准帧重跑 coastal_seg.onnx，彻底消除 Run 10 静态灰幕涂黑误杀 7 条近岸真鱼的问题。
[[nodiscard]] inline bool should_trigger_coastal_live_aim_resegment(
    bool fishes_empty, int reseg_count, double now_s, double last_reseg_t) noexcept {
    return fishes_empty && reseg_count < 2 && (last_reseg_t < -1e8 || (now_s - last_reseg_t) >= 0.25);
}

// 巡海阶段鱼影检测节拍交错门控（Shift-Left 纯函数）：
// - 非稳态/已有候选确认/越界补抛 (!can_try_prefilter)：始终全速运行，零延迟确认、零漏鱼；
// - 纯巡海空窗期强制最小间隔 (0.18s -> ~5Hz)，让刚跑完 coastal_seg 的奇数拍跳过 fish_det，
//   由下一拍复用 coastal_seg 的偶数拍专心运行 fish_det，单拍不叠加双 NCNN 峰值，净降 35%-45% fish_det 推理与发热。
[[nodiscard]] inline bool should_run_coastal_cruise_fish_det(
    bool can_try_prefilter,
    bool min_interval_due,
    bool full_fallback_due,
    bool cv_has_candidate) noexcept {
    if (!can_try_prefilter) {
        return true;
    }
    if (!min_interval_due) {
        return false;
    }
    return full_fallback_due || cv_has_candidate;
}

const FishShadow* find_nearest_fish_shadow(const std::vector<FishShadow>& fishes, double ref_x, double ref_y,
                                           double max_dist_px = 1e18,
                                           std::optional<bool> require_gold = std::nullopt) noexcept;
void center_camera_on_fish(TaskContext& ctx, VirtualJoystick& stick, FishShadow& target,
                           const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
                           double& out_total_cam_dx, double max_total_cam_dx = 520.0, int max_iters = 2,
                           CastStrategy cast_strategy = CastStrategy::V034Classic,
                           std::optional<double> calibrated_deg_per_px = std::nullopt,
                           double* out_body_heading_screen_deg = nullptr,
                           bool* out_reacquired_after_turn = nullptr);
double estimate_topdown_fish_dist_720(const CoordMapper& mapper, Point fish_xy);
ApproachFishResult approach_fish_in_topdown_view(
    TaskContext& ctx, VirtualJoystick& stick, FishShadow& target,
    const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
    const std::function<Image(const ImageView&)>& water_mask_fn = {},
    double trigger_dist_720 = 195.0, double ideal_dist_720 = 160.0, int max_steps = 3, double* io_cam_dx = nullptr,
    const ImageView* initial_frame = nullptr);
FishAttemptResult attempt_fish_with_stamina_retry(
    TaskContext& ctx, VirtualJoystick& stick, const PatrolFishingConfig& cfg, IlluminantCache& illum,
    PatrolFishingResult& res, double& last_call_check_t, FishShadow target, bool strict_hit, bool cancel_down,
    OceanSide side, const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
    bool guard_competitor = false, const ImageView& canal_mask_small = {}, double deadline_s = 1e18,
    double* io_aim_cam_dx = nullptr, const std::function<std::vector<FishShadow>(const ImageView&)>& aim_detect_fn = {},
    const std::function<void()>& refresh_aim_cache_fn = {},
    const std::function<Image(const ImageView&)>& approach_water_mask_fn = {},
    fishing_core::PatrolSessionStats* session_stats = nullptr,
    std::optional<double> initial_body_heading_screen_deg = std::nullopt,
    const LocalFishDetectFn& local_aim_detect_fn = {},
    bool coastal_patrol = false);

// 上游 #1789：巡逻主视带（y ∈ [110, 600)@720p）海面占比，排除顶部远海地平线误触发贴岸早停。
inline constexpr double kPatrolOceanMinRatio = 0.08;
[[nodiscard]] double patrol_band_ocean_ratio(const ImageView& mask_small) noexcept;

// 寻岸/绕码头/内陆绕障控制器
GuardWalkStatus walk_coastal_guarded(
    TaskContext& ctx, VirtualJoystick& stick, nav::NavSession& nav, double angle_rad, double duration_s,
    OceanSide side, double desired_offset_px, bool stop_on_ocean, bool stop_on_front_ocean,
    bool stop_on_shore_lane, bool stop_if_ocean_lost, double min_ocean_ratio = 0.075, double step_s = 0.18,
    int stall_confirm_ticks = 3, double* out_elapsed_s = nullptr, bool stop_on_pier = false,
    const CoastalSegmenterAI* seg_ai = nullptr, bool require_deep_ocean_stop = false, double move_mag = 1.0,
    bool stop_on_inland_terrain = false, bool blind_bridge_terrain_guard = false,
    bool* out_hit_inland_terrain = nullptr, bool stop_on_patrol_ocean = false);
// Run 11 实机防回归：沿已知海侧推进却在低海面浅滩卡死（位移归零）时，切平视扫海必须强制转向（require_turn=true），
// 防止抬头瞥见远处深海即零转身锁定原撞墙侧，白耗 15s 再次撞死在同一乱石死胡同。
inline bool should_require_turn_on_shallow_stall_scan(OceanSide current_side) noexcept {
    return current_side != OceanSide::None;
}

// Run 14 实机自愈护栏（t=224..361s 误抛鱼线在水中导致左摇杆消失并无限原地 180° 空转）：
// 非纯巡逻模式下，若主世界空闲 HUD 连续消失 >=3.0s（排除单帧抖动）且当前仍非空闲 HUD，
// 在完成断网与误触对话排查后按 12s 节流执行安全收线脱困，避免数分钟空转。
[[nodiscard]] inline bool should_try_stall_line_retract(bool patrol_only,
                                                        bool is_idle_hud_now,
                                                        double now_s,
                                                        double hud_missing_since_s,
                                                        double last_retract_s) noexcept {
    return !patrol_only &&
           !is_idle_hud_now &&
           hud_missing_since_s >= 0.0 &&
           (now_s - hud_missing_since_s) >= 3.0 &&
           (now_s - last_retract_s) >= 12.0;
}

// 钓后 R35 方向复位门控：仅在发生转镜、切过足迹页、空闲未确认或非成功起鱼时才执行全图 coastal_seg 复核；
// 全程未动镜头且正常起鱼回到主世界空闲 HUD 时，相机朝向与停步前一致，零开销直接跳过 R35。
[[nodiscard]] inline bool should_run_post_fish_r35_reset(OceanSide pre_fish_locked_side,
                                                         bool post_rotated_cam,
                                                         bool post_fp_triggered,
                                                         bool post_idle_ok,
                                                         FishAttemptResult f_res) noexcept {
    if (pre_fish_locked_side == OceanSide::None) {
        return false;
    }
    return post_rotated_cam || post_fp_triggered || !post_idle_ok || (f_res != FishAttemptResult::Caught);
}

// 钓后同位连钓候选筛选：从钓后首帧同视野检测到的海鱼中挑选最近的可达高置信鱼影，
// 严格剔除脚后区、超距、偏侧与低分噪声，避免同屏鱼群白白转镜回正并重启巡航。
[[nodiscard]] inline std::optional<FishShadow> select_coastal_chain_fish_candidate(
    const std::vector<FishShadow>& fishes,
    const CoordMapper& mapper,
    double min_score,
    double max_dist_720 = 265.0,
    double max_abs_dx_720 = 165.0,
    double min_dy_up_720 = 15.0) {
    const double s = std::max(0.25, mapper.scale());
    const Rect safe = mapper.safe_rect();
    const double cx_mid = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    const double player_y = static_cast<double>(safe.y) + 420.0 * s;
    const FishShadow* best = nullptr;
    double best_dist = max_dist_720 + 1.0;
    for (const auto& f : fishes) {
        if (f.score < min_score) continue;
        const double cy_720 = (static_cast<double>(f.cy) - static_cast<double>(safe.y)) / s;
        const double abs_dx_720 = std::abs(static_cast<double>(f.cx) - cx_mid) / s;
        const bool side_ocean_fish = (abs_dx_720 >= 140.0);
        if (cy_720 > (side_ocean_fish ? 555.0 : 465.0)) continue;
        const double dy_up_720 = (player_y - static_cast<double>(f.cy)) / s;
        if (abs_dx_720 > max_abs_dx_720 || dy_up_720 < min_dy_up_720) continue;
        const double dist_720 = std::hypot(abs_dx_720, dy_up_720);
        if (dist_720 <= max_dist_720 && dist_720 < best_dist) {
            best_dist = dist_720;
            best = &f;
        }
    }
    return best ? std::optional<FishShadow>(*best) : std::nullopt;
}

bool scan_360_in_place(TaskContext& ctx, VirtualJoystick& stick, nav::NavSession& nav, double deadline,
                       bool raised, OceanSide& out_side, double desired_offset_px = 165.0,
                       const CoastalSegmenterAI* seg_ai = nullptr, bool require_turn = false,
                       double deep_confirm_min = 0.025, double* out_net_yaw_dx = nullptr,
                       double max_sweep_s = 0.0, double force_scan_sign = 0.0, bool startup_land_veto = false);
bool bypass_pier_obstacle(TaskContext& ctx, VirtualJoystick& stick, nav::NavSession& nav, OceanSide side,
                          double desired_offset_px, double deadline, int initial_near_feet_px = 0,
                          const CoastalSegmenterAI* seg_ai = nullptr, bool continuous_sprint_active = false,
                          bool* out_hit_inland_boundary = nullptr, RuntimeShotThrottle* shot_throttle = nullptr,
                          const PierBypassTuningConfig* tuning_opt = nullptr);
bool return_seaward_after_bypass(TaskContext& ctx, VirtualJoystick& stick, nav::NavSession& nav, OceanSide side,
                                 double desired_offset_px, double max_duration_s,
                                 const CoastalSegmenterAI* seg_ai = nullptr, double target_max_ocean_dist_px = 0.0,
                                 bool stop_on_pier = false);
int try_inland_bypass_with_recovery(TaskContext& ctx, VirtualJoystick& stick, nav::NavSession& nav, OceanSide side,
                                    double desired_offset_px, int max_stages = 3, double min_ocean_ratio = 0.12,
                                    const CoastalSegmenterAI* seg_ai = nullptr,
                                    bool continuous_sprint_active = false, bool avoid_pier = false);

} // namespace patrol_internal

} // namespace petit
