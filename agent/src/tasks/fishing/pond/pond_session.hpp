#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/cast_adaptive_v2.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/frame_motion_gate.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/camera_control.hpp"
#include "petit/nav/corner_turn_gate.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/pond.hpp"
#include "petit/route_metrics.hpp"
#include "petit/runtime_shot.hpp"
#include "petit/services/dialogue_service.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"
#include "../core/fishing_core.hpp"
#include "../pond_cast_audit.hpp"
#include "../pond_cast_gate.hpp"
#include "pond_inner_bank.hpp"
#include "pond_patrol_jump.hpp"
#include "../pond_patrol_guard.hpp"
#include "../pond_stall_watchdog.hpp"
#include "../pond_water_edge.hpp"
#include "../../task_internal.hpp"

namespace petit::pond_internal {

constexpr int kMaxLostFrames = 3;
constexpr double kPondFrameUnverifiedMinElapsedS = 1.5;
constexpr double kPondFrameUnverifiedRetryWaitS = 0.15;
constexpr int kMaxGuideBackSteps = 6;
constexpr int kMaxOfftrackReacquireSteps = 6;
constexpr double kGuideBackMaxReversalRad = 2.35;
constexpr int kMaxCanopyInertiaTicks = 6;
constexpr int kMaxPondObstacleBypassSteps = 3;
constexpr int kMaxLowTextureFallbackSteps = 8;
constexpr double kFloatPreSettleS = 0.06;
constexpr double kFloatDetectStartS = 0.16;
constexpr double kFloatConfirmWindowS = 1.75;
constexpr int kFloatConfirmPolls = 24;
constexpr double kFloatConfirmPollIntervalS = 0.07;
constexpr int kMaxConsecutiveFloatUnverified = 3;
constexpr double kCastDistance720 = 360.0;
constexpr double kLockRadius720 = 42.0;
constexpr double kHeadingForward = -VirtualJoystick::kPi / 2.0;
constexpr double kPondTopDownDegPerPx720 = 0.48;

inline nav::CornerTurnGateConfig make_pond_corner_turn_gate_config() noexcept {
    nav::CornerTurnGateConfig cfg{};
    cfg.cooldown_s = 0.65;
    cfg.opposite_bounce_lock_s = 7.5;
    cfg.opposite_bounce_min_steps = 0;
    cfg.repeat_spot_min_steps = 0;
    cfg.post_turn_exit_steps = 2;
    cfg.burst_reset_window_s = 8.5;
    cfg.max_burst_steps = 2;
    cfg.max_burst_deg = 135.0;
    return cfg;
}

struct V040FishLutGuard {
    CoastalAiBundle* ai = nullptr;
    FishDetLutConfig prev{};
    bool active = false;
    ~V040FishLutGuard() {
        if (active && ai != nullptr) {
            ai->fish.set_lut_config(prev);
        }
    }
};
constexpr double kPondSprintFullHoldSettleS = 0.055;
constexpr double kPondSprintTapDebounceS = 1.5;
constexpr double kPondSprintStepDurS = 0.18;
constexpr double kPondBendCruiseStepDurS = 0.12;
constexpr double kPondSharpBendCruiseStepDurS = 0.08;
constexpr int kPondSprintMaxDarkTapsPerGen = 2;
constexpr double kPondPivotExitDeg = 18.0;
constexpr int kPondTurnHintDecayFrames = 10;
constexpr int kPondStartupPitchPasses = 5;
constexpr int kPondPostFishPitchPasses = 3;

enum class StallHealStage { None, Reseated, Bypassing, Exhausted };
enum class PondFlow { NextStep, ContinueTick, BreakLoop };
enum class ResidualLineCheckOutcome { CleanIdle, RetractedToIdle, RetractFailed, Skipped };

inline Point center(const FishShadow& fish) noexcept { return {fish.cx, fish.cy}; }
bool mask_at(const ImageView& mask, Size frame, Point p);
bool wet_center(const ImageView& water, Size frame, Point p, double scale);
double distance(Point a, Point b);
Point offset_point_along(Point origin, double angle_rad, double dist_720, double scale) noexcept;
bool ray_hits_water(const ImageView& water, Size frame, Point origin, double angle_rad, double scale, bool include_far_probe = false);
int select_dry_orthogonal_side(const ImageView& water, Size frame, Point origin, double heading_rad, double scale);
std::optional<double> pick_dry_bypass_angle(const ImageView& water, Size frame, Point feet, double base_angle, int side, bool final_wrap_step, double scale);
std::optional<CornerPoint> water_mask_centroid_720(const ImageView& water_mask, Size frame, double scale) noexcept;
std::optional<double> pick_tangent_water_avoid_angle(const ImageView& water, Size frame, Point origin, double orig_angle_rad, double heading_rad, double scale);
bool has_forward_route_continuation(const ImageView& line_mask, Point origin, double dir_rad, double scale);
bool elapsed(TaskContext& ctx, double deadline);
bool water_valid(const RiverSegmentResult& river);
int min_inland_water_px(Size frame);
bool pond_scene_water_valid(const detail::PondSceneSegment& scene);
const InlandSegmenterAI* resolve_inland_seg_ai(const TaskContext& ctx, bool use_onnx,
                                               std::string_view line_model = "v7",
                                               bool* out_is_v4 = nullptr, std::vector<std::string>* out_warnings = nullptr,
                                               std::string* out_active_model = nullptr, bool* out_fell_back = nullptr);
bool try_mobile_safe_overlay_dismiss(TaskContext& ctx,
                                     VirtualJoystick& stick,
                                     const ImageView& frame,
                                     bool allow_corner_skip,
                                     services::OverlayGuard& ov_guard,
                                     std::uint64_t frame_seq = 1);
bool try_mobile_safe_overlay_dismiss_with_fp(TaskContext& ctx,
                                             VirtualJoystick& stick,
                                             const ImageView& frame,
                                             bool allow_corner_skip,
                                             services::ServiceContext& sctx,
                                             perception::FramePerception& fp,
                                             services::OverlayGuard& ov_guard,
                                             const services::GuardPolicy& policy);
double fish_score_pct(const FishShadow& fish) noexcept;
std::optional<Point> resolve_dry_bank_single_shore_feet(const ImageView& water,
                                                        const ImageView& route,
                                                        Size scene_size,
                                                        Point feet,
                                                        Point target,
                                                        double scale);
bool pond_has_single_shore_from_dry_bank(const ImageView& water,
                                         const ImageView& route,
                                         Size scene_size,
                                         Point feet,
                                         Point target,
                                         double scale);
bool is_safe_target(const detail::PondSceneSegment& scene, const CoordMapper& mapper, Point feet, Point target,
                    const ImageView& route = {}, double cast_dist_hyst_720 = 0.0,
                    const PondNavProfile* nav_profile = nullptr,
                    double min_cast_dist_floor_720 = 0.0);
std::vector<FishShadow> filter_pond_raw_fish_boxes(TaskContext& ctx, const PondFishingConfig& cfg,
                                                   const ImageView& frame, const detail::PondSceneSegment& scene,
                                                   Point feet, const ImageView& route,
                                                   const std::vector<FishDetBox>& raw_boxes);
std::vector<FishShadow> pond_fish(TaskContext& ctx, const PondFishingConfig& cfg, const ImageView& frame,
                                  const detail::PondSceneSegment& scene, Point feet, const ImageView& route = {},
                                  bool confirming = false, bool live_aiming = false);
std::vector<FishShadow> pond_fish_fast_water(TaskContext& ctx, const PondFishingConfig& cfg, const ImageView& frame,
                                             const detail::PondSceneSegment& scene, Point feet, const ImageView& route = {});
bool heading_preserves_water_side(const ImageView& water, Size frame, Point feet, double cand_heading,
                                  int locked_water_side, double scale);
std::optional<FishShadow> match_pond_fish_for_confirm(const FishShadow& target, const std::vector<FishShadow>& candidates,
                                                      double radius, std::string_view target_quality);
std::vector<Point> pond_floats(const ImageView& frame, const detail::PondSceneSegment& scene,
                               const CoordMapper& mapper, Point feet, Point landing,
                               const PondNavProfile* nav_profile = nullptr,
                               const FishDetectorOnnx* fish_ai = nullptr);
bool frame_geometry_ok(const TaskContext& ctx, const ImageView& frame, Size size, Rect safe);
bool apply_pond_tuning_json_text(std::string_view json_text,
                                 PondTuningConfig& tuning,
                                 PondHotTuningProfile* hot_tuning = nullptr,
                                 PondTuningParseReport* report = nullptr);
bool apply_pond_tuning_inline_json_text(std::string_view json_text,
                                        PondTuningConfig& tuning,
                                        PondHotTuningProfile* hot_tuning = nullptr,
                                        PondTuningParseReport* report = nullptr);
bool wl_fish_reachable_720(const FishShadow& fish, Point feet, double scale,
                           const PondFishingConfig& cfg, const PondTuningConfig& tuning);
bool feet_truly_wet_wl(const detail::PondSceneSegment& scene, const ImageView& route_mask,
                       Point feet, double scale, const PondFishingConfig& cfg);

class GeometryCheckedFrames final : public IFrameSource {
public:
    GeometryCheckedFrames(TaskContext& ctx, Size geometry, Rect safe, double deadline);
    ~GeometryCheckedFrames() override;
    bool externally_stopped() const;
    bool failed() const { return failed_; }
    Result<Image> capture() override;

private:
    TaskContext& ctx_;
    IFrameSource& original_;
    Size geometry_;
    Rect safe_;
    double deadline_;
    std::function<bool()> original_stop_;
    bool failed_ = false;
};

struct PondTickState {
    double iter_start_s = 0.0;
    Image frame_img;
    ImageView frame;
    // 声明在 frame_img 之后确保析构先解绑线程局部 ScopedFramePerception 再释放帧内存，杜绝悬空视图。
    std::optional<perception::onnx::ScopedFramePerception> fp_scope;
    Image prev_frame_for_motion;
    FrameThumb64x36 thumb{};
    bool reused_seg_this_tick = false;
    bool main_frame_fresh = false;
    bool pending_low_texture_verify = false;
    double low_texture_dry_ground_mad = -1.0;
    std::optional<bool> frame_rod_equipped;
    detail::PondSceneSegment scene{};
    Image frame_cv_wl_cache;
    LineObservation route{};
    ImageView scene_water_view;
    double cur_scale = 1.0;
    Point cur_feet{};
    bool guiding_back = false;
    bool canopy_coasting = false;
    bool bypass_step_active = false;
    bool vertex_deferred_this_tick = false;
    bool jump_prompt_ready = false;
    std::optional<std::vector<FishShadow>> post_catch_pre_candidates;
    // 持杆刹停阶段在同帧全图跑出的原始 fish_det 框（未经旧掩膜裁切过滤），确认步按新鲜 scene/route 过滤复用。
    std::optional<std::vector<FishDetBox>> pre_seg_raw_fish_boxes;
    std::optional<std::vector<FishShadow>> pre_turn_scanned_fish;
    std::optional<detail::PondSceneSegment> cached_after_scene;
    std::optional<LineObservation> cached_after_route;
};

struct PondConfirmedCastCtx {
    FishShadow locked{};
    double pond_det_s = 0.0;
    Result<Image> confirm{};
    ImageView cf;
    detail::PondSceneSegment confirmed_scene{};
    LineObservation confirmed_route{};
    std::vector<FishShadow> confirmed_fish;
    bool confirm_route_direct = false;
    bool confirm_route_usable = false;
};

// 单次锁鱼瞄准与同屏换鱼恢复共享上下文（贯通 pond_cast_aim.cpp 与 pond_cast_aim_recovery.cpp）。
struct PondAimAttemptCtx {
    PondConfirmedCastCtx& cc;
    PondAimLiveAttemptState aim_live{};
    double confirmed_fish_t = 0.0;
    FishShadow tracked{};
    Point initial_locked_pt{};
    double initial_locked_t = 0.0;
    bool shore_step_pushed = false;
    Image prev_live_frame;
    Image last_live_frame;
    Image pre_aim_frame;
    detail::PondSceneSegment live_aim_scene{};

    void reset_live_attempt() noexcept {
        aim_live.reset_for_new_attempt();
        prev_live_frame = Image{};
    }

    explicit PondAimAttemptCtx(PondConfirmedCastCtx& confirmed_ctx, double now_s)
        : cc(confirmed_ctx),
          confirmed_fish_t(now_s),
          tracked(confirmed_ctx.locked),
          initial_locked_pt(center(confirmed_ctx.locked)),
          initial_locked_t(now_s),
          last_live_frame(confirmed_ctx.confirm.value.clone()),
          pre_aim_frame(confirmed_ctx.confirm.value.clone()) {}
};

struct PondPatrolSession {
    TaskContext& ctx;
    const PondFishingConfig& cfg;
    PatrolFishingResult& out;

    double start_s = 0.0, deadline = 0.0;
    V040FishLutGuard v040_lut_guard{};
    int escaped = 0, timeouts = 0;
    detail::FishSessionMetricGuard session;
    int catch_limit = 0;
    Size geometry{};
    Rect safe{};
    int server_minute = -1, locked_water_side = 0;
    bool using_v4_line_model = false, line_model_fell_back = false, inner_bank_enabled = false, water_edge_enabled = false;
    int water_edge_miss_streak = 0;
    bool water_edge_fallback_active = false;
    std::string active_line_model, last_water_edge_fallback_reason;
    const InlandSegmenterAI* inland_ai = nullptr;
    InnerBankRoute inner_bank_route{};
    InnerBankPlan last_inner_bank_plan{};
    InnerBankTurnGuard inner_bank_turns{};
    int inner_bank_snow_rechecks = 0;
    InnerBankVerifierWaterFn inner_bank_snow_verifier{};
    int last_inner_bank_rejoin_dx_720 = 0;
    PondCastGateStats cast_gate_stats{};
    PondFailSkipZone fail_skip_zone{};
    int skip_zone_walk_steps = 0;
    int ahead_fish_slowdown_ticks = 0;
    int corner_turn_defer_ticks = 0;
    int red_retry_protect_ticks = 0;
    double recent_too_far_no_sprint_until_s = -1e9;
    double last_ahead_slowdown_log_s = -1e9;
    PondSkipAuditTracker skip_audit{};
    PondConfirmDropStats confirm_drop_stats{};
    Image prev_main_frame;
    int wl_consec_red_knobs = 0;
    double wl_last_red_knob_t = -1e9;
    int wl_consec_near_clamps = 0;
    double wl_last_near_clamp_t = -1e9;
    double last_cast_gate_log_s = -1e9;
    double last_diag_motion_log_s = -1e9;
    double last_diag_no_search_log_s = -1e9;
    double last_diag_reject_log_s = -1e9;
    double last_diag_gate_skip_log_s = -1e9;
    struct PondKpiTotals {
        double nav_ms = 0.0;
        int nav_steps = 0;
        double pre_aim_ms = 0.0;
        double pre_aim_reacq_ms = 0.0;
        int pre_aim_turns = 0;
        int pre_aim_shore = 0;
        int pre_aim_empty_skips = 0;
        double aim_hit_ms = 0.0;
        double aim_fail_ms = 0.0;
        int aim_hits = 0;
        int aim_fails = 0;
        double float_ms = 0.0;
        double reel_phase_ms = 0.0;
        int float_early = 0;
        int float_hud = 0;
        int float_non_idle = 0;
        int float_cv = 0;
        int float_unverified = 0;
        double post_ms = 0.0;
        double post_stamina_ms = 0.0;
        double post_eat_ms = 0.0;
        double post_pitch_ms = 0.0;
        double post_chain_ms = 0.0;
        int post_chain_hits = 0;
        int vo_saved_moving = 0;
        int vo_saved_unobs = 0;
    } kpi{};
    PondFastAimWindow fast_aim_window{};

    GeometryCheckedFrames frames;
    TouchCommandScope touch_gate;
    VirtualJoystick stick;
    IlluminantCache illuminant{};
    NetworkReconnectGuard net_guard{};
    double last_call_check_s = 0.0, heading = kHeadingForward;
    int frozen_main_frame_streak = 0;
    double frozen_main_frame_since_s = -1.0;
    double last_frozen_net_ocr_s = -1e9;

    int ui_blocked_frames = 0, non_idle_hud_ticks = 0, route_lost_frames = 0, post_move_lost_recoveries = 0;
    int active_line_patrol_ticks = 0, active_line_retract_fail_streak = 0, stall_retract_attempts_in_episode = 0;
    double active_line_since_s = -1.0, last_stall_retract_s = -1e9, last_active_retract_fail_s = -1e9;
    bool aim_recovery_verified_idle_this_tick = false;
    bool retried_line_loss_popup = false;
    int dead_end_ticks = 0, unchanged_moves = 0, low_texture_steps = 0, reliable_still = 0;
    double unchanged_moves_since_s = -1.0;
    int consecutive_float_unverified = 0, before_step_ticks = 0, consecutive_touch_failures = 0;
    double reliable_still_since = 0.0, prev_heading = kHeadingForward, before_step_s = -1e9;
    double before_step_move_angle = kHeadingForward;
    nav::SlidingWindowStallGuard pond_all_day_stall_guard{};
    double running_mode_cum_yaw_deg = 0.0, running_mode_lap_yaw_deg = 0.0, running_mode_lap_start_s = 0.0;
    int running_mode_lap_move_steps = 0, running_mode_laps = 0, running_mode_slew_count = 0;
    int running_mode_backward_blocks = 0;
    nav::CornerTurnGate corner_gate{make_pond_corner_turn_gate_config()};
    CornerApproachGuard corner_approach_guard{};
    PondCornerTurnGuard corner_turn_guard{};
    PondWaterSideFlipGuard water_side_flip_guard{};
    detail::NoCatchAlertTracker pond_no_catch_alert{"PetitInlandLakeFishing", "pond"};
    bool moved = false, rod_seen_once = false, has_prev_route = false;
    int rod_select_attempts = 0;
    bool fishing_last_tick = false, skip_search_once = false, chain_fish_ready = false;
    Point prev_nearest{};
    Result<Image> after{};
    Image before_step, before_step_water_mask;

    PondTuningConfig tuning{};
    PondHotTuningProfile hot_tuning{};
    PondNavProfile nav_profile{};
    std::string profile_last_fp;
    bool has_profile_fp = false;
    ScopedLineRouteProfile line_route_scope;
    ScopedPondHotTuningProfile pond_hot_tuning_scope;
    std::string tuning_file_path;
    std::filesystem::file_time_type tuning_last_mtime{};
    bool has_tuning_mtime = false, early_water_fish_braked = false, last_cast_released_here = false;
    bool recovery_walked_this_tick = false;
    double next_tuning_reload_s = -1e9, water_watch_false_brake_until_s = -1e9;
    std::optional<detail::PondSceneSegment> last_valid_water_scene;
    Image last_valid_route_mask;

    int guide_back_steps = 0, guide_back_no_improve = 0, reacquire_steps = 0, stable_follow_ticks = 0;
    int canopy_missing_ticks = 0, water_edge_bridge_steps = 0, follow_steps_after_gb = 0, same_spot_ping_pong = 0;
    bool returned_from_guide_back = false, ping_pong_bypass_used = false;
    double last_guide_back_dist = std::numeric_limits<double>::infinity(), follow_progress_after_gb = 0.0;
    std::optional<double> last_guide_back_angle, last_reacquire_angle, recent_gb_angle, blocked_heading_hint;

    StallHealStage stall_heal_stage = StallHealStage::None;
    PondStallWatchdog stall_watchdog{};
    PondReseatProgressGuard reseat_guard{};
    PondWaterCameraTracker water_cam_tracker{};
    bool need_water_cam_realign = true, just_water_cam_aligned = false, stall_bypass_backout_tried = false;
    bool stall_bypass_wrap_after_backout = false, stall_bypass_narrow_rim = false;
    bool need_stall_reseat = false, need_stall_bypass_plan = false;
    int stall_reseat_count = 0, stall_bypass_steps_total = 0, stall_bypass_remaining = 0;
    int stall_bypass_side = 0, stall_progress_confirm = 0;
    double last_water_cam_align_s = -1e9, stall_bypass_base_angle = kHeadingForward, stall_episode_since = 0.0;
    double last_move_angle = kHeadingForward, last_move_mag = 1.0;
    RouteMotionSample last_motion_sample{};

    detail::PondPivotLockState pivot_lock{};
    services::OverlayGuard overlay_guard{};
    services::DialogueService dialogue_service{};
    PondPivotEscapeGuard pivot_escape_guard{};
    PondMissingLineResetGuard missing_line_guard{};
    bool pivot_turn_active = false, pond_startup_fp_checked = false, pond_network_fatal = false;
    int turn_hint_sign = 0, turn_hint_ttl = 0, pond_nav_steps = 0;
    bool visit_whitelist_enabled = false;
    bool last_seen_straight = false;
    double last_patrol_step_s = -1e9;
    std::uint64_t patrol_jump_gen = 0;
    PondPatrolJumpState patrol_jump{};
    detail::PondPopupGuardState popup_state{};
    detail::HudFootprintsClaimState fp_state{};
    FishingFunnel funnel{};
    ScopedFishingFunnelBinding funnel_bind;
    RouteMetrics route_metrics;
    RuntimeShotThrottle shot_throttle;
    std::string last_gb_diag = "none";
    double pond_find_t0 = 0.0, pond_nav_step_sum_s = 0.0, last_pond_fp_poll_s = -1e9, last_auto_jump_s = -1e9;
    perception::FramePerception tick_fp{};
    std::uint64_t tick_fp_seq = 0;
    // L1 帧间运动分割复用门控与经典 CV 鱼影初筛兜底计时器（仅直行稳态白名单授权，转镜/绕障/抛竿立即失效）。
    FrameMotionGate pond_seg_gate;
    FrameMotionGate pond_fish_gate;
    detail::PondSceneSegment cached_pond_seg_scene_{};
    bool allow_next_pond_seg_reuse_ = false;

    void invalidate_pond_seg_reuse() noexcept {
        pond_seg_gate.invalidate();
        allow_next_pond_seg_reuse_ = false;
    }

    PondPatrolSession(TaskContext& ctx_in, const PondFishingConfig& cfg_in, PatrolFishingResult& out_in);

    void fail(std::string code, std::string message);
    detail::PondSceneSegment segment_frame(const ImageView& fv) const;
    LineObservation observe_pond_route(const ImageView& fv,
                                       double cur_heading,
                                       const detail::PondSceneSegment& sc,
                                       Image* cv_fused_cache = nullptr);
    void clear_motion_anchor(bool reset_stall_guard = true);
    void set_motion_anchor(const ImageView& img, const ImageView& water_m, double now_s, double move_ang);
    void maybe_hot_reload_tuning(bool force);
    void cache_water_scene(const detail::PondSceneSegment& src_scene, const ImageView& route_m);
    bool wl_fish_reachable_effective(const FishShadow& fish,
                                     Point feet,
                                     double scale,
                                     const detail::PondSceneSegment& seg,
                                     const ImageView& route_m) const;
    PondCastGateDecision evaluate_pond_cast_gate_dry(const FishShadow& fish,
                                                     Point feet,
                                                     const detail::PondSceneSegment& seg,
                                                     const ImageView& route_m,
                                                     double scale) const;
    bool water_watch_sees_fish(const ImageView& fv,
                               const detail::PondSceneSegment& watch_scene,
                               const ImageView& watch_route_m,
                               Point watch_feet,
                               bool* out_ahead_warn = nullptr,
                               bool bypass_enable_and_cooldown = false);
    bool onnx_watch_sees_reachable_fish(const ImageView& fv,
                                        const detail::PondSceneSegment& watch_scene,
                                        const ImageView& watch_route_m,
                                        Point watch_feet,
                                        bool chain_relaxed,
                                        std::vector<FishShadow>* out_candidates = nullptr,
                                        std::vector<FishDetBox>* out_raw_boxes = nullptr,
                                        bool* out_ahead_warn = nullptr,
                                        bool* out_raw_inferred = nullptr);
    void prepare_frame_scene_and_watch(PondTickState& ts);
    PondFlow try_resolve_wl_corner_vertex(PondTickState& ts, const ImageView& reacquire_mask);
    std::vector<FishShadow> detect_live_aim_fish(PondAimAttemptCtx& ac, const ImageView& fv);
    bool authorize_pond_aim_release(PondAimAttemptCtx& ac, const ImageView& fv, Point bobber);
    bool reacquire_fish_after_align(PondAimAttemptCtx& ac,
                                    bool force_resegment = false,
                                    bool resegment_on_retry = false,
                                    bool relax_opp_dx = false,
                                    bool* out_saw_any_raw_fish = nullptr);
    LocalFishDetectFn make_pond_local_fish_fn(const PondAimAttemptCtx& ac) const;
    void sync_pond_local_fish_tracked(PondAimAttemptCtx& ac, const std::vector<FishShadow>& fishes);
    AimCastOutcome invoke_pond_aim_attempt(PondAimAttemptCtx& ac,
                                           double base_timeout_s,
                                           double& out_budget_s,
                                           bool pass_player_feet = true);
    void recover_or_alt_retry_aim(PondAimAttemptCtx& ac,
                                  AimCastOutcome& aim,
                                  double aim_t0,
                                  double aim_budget_s);
    void clear_stale_turn_state();
    void release_sprint_hold(TouchReleaseReason reason);
    void reset_guide_back_memory();
    void reset_stall_heal();
    bool is_non_popup_frame_for_line_retract(const ImageView& frame) const;
    bool has_confirmed_active_fishing_line(const ImageView& frame, bool* out_has_bite = nullptr) const;
    bool try_retract_stall_active_line(const ImageView& frame, double now_s, std::string_view stage_cn);
    ResidualLineCheckOutcome retract_residual_active_line_before_patrol(std::string_view scene_cn);
    void maybe_count_running_lap();
    void apply_camera_yaw_rotation(double yaw_deg);
    bool run_white_line_running_mode();
    int handle_net_boundary(const ImageView& frame, bool require_visual_hint);
    bool poll_visit_request_passive(const ImageView& fv);
    bool execute_patrol_jump_step();
    PondFlow execute_inner_bank_turn(double raw_dx_720, bool is_missing);
    void emit_startup_route_diag(const detail::PondSceneSegment& scene, std::string_view status_name);

    PondFlow run_preamble_and_watchdog(PondTickState& ts);
    PondFlow run_align_and_stall_step(PondTickState& ts);
    PondFlow run_route_resolve_step(PondTickState& ts);
    PondFlow run_fish_search_and_confirm_step(PondTickState& ts);
    PondFlow run_confirmed_fish_cast(PondTickState& ts, PondConfirmedCastCtx& cc);
    PondFlow run_pond_reel_and_post(PondTickState& ts, PondConfirmedCastCtx& cc,
                                    const AimCastOutcome& aim, bool release_verified,
                                    const FishShadow& tracked, Point initial_locked_pt,
                                    double aim_elapsed_s);
    PondFlow run_cruise_step(PondTickState& ts);
    void run();
};

} // namespace petit::pond_internal
