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
#include "petit/line_route.hpp"
#include "petit/nav/camera_control.hpp"
#include "petit/nav/corner_turn_gate.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/network_recovery.hpp"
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
#include "../pond_patrol_guard.hpp"
#include "../pond_stall_watchdog.hpp"
#include "../pond_water_edge.hpp"
#include "../../task_internal.hpp"

namespace petit::pond_internal {

constexpr int kMaxLostFrames = 3;
constexpr int kMaxGuideBackSteps = 6;
constexpr int kMaxOfftrackReacquireSteps = 6;
constexpr double kGuideBackMaxReversalRad = 2.35;
constexpr int kMaxCanopyInertiaTicks = 6;
constexpr int kMaxPondObstacleBypassSteps = 3;
constexpr int kMaxLowTextureFallbackSteps = 8;
constexpr double kFloatPreSettleS = 0.08;
constexpr double kFloatDetectStartS = 0.25;
constexpr double kFloatConfirmWindowS = 1.75;
constexpr int kFloatConfirmPolls = 10;
constexpr double kFloatConfirmPollIntervalS = 0.14;
constexpr int kMaxConsecutiveFloatUnverified = 3;
constexpr double kCastDistance720 = 360.0;
constexpr double kLockRadius720 = 42.0;
constexpr double kHeadingForward = -VirtualJoystick::kPi / 2.0;
constexpr double kPondTopDownDegPerPx720 = 0.48;

inline nav::CornerTurnGateConfig make_pond_corner_turn_gate_config() noexcept {
    nav::CornerTurnGateConfig cfg{};
    cfg.cooldown_s = 0.90;
    cfg.opposite_bounce_lock_s = 4.0;
    cfg.opposite_bounce_min_steps = 0;
    cfg.repeat_spot_min_steps = 0;
    cfg.post_turn_exit_steps = 3;
    cfg.burst_reset_window_s = 4.2;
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
bool is_safe_target(const detail::PondSceneSegment& scene, const CoordMapper& mapper, Point feet, Point target,
                    const ImageView& route = {}, double cast_dist_hyst_720 = 0.0,
                    const PondNavProfile* nav_profile = nullptr);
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
                               const PondNavProfile* nav_profile = nullptr);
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
    Image frame_img;
    ImageView frame;
    bool pending_low_texture_verify = false;
    std::optional<bool> frame_rod_equipped;
    detail::PondSceneSegment scene{};
    LineObservation route{};
    ImageView scene_water_view;
    double cur_scale = 1.0;
    Point cur_feet{};
    bool guiding_back = false;
    bool canopy_coasting = false;
    bool bypass_step_active = false;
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
    int last_inner_bank_rejoin_dx_720 = 0;
    PondCastGateStats cast_gate_stats{};
    PondFailSkipZone fail_skip_zone{};
    PondSkipAuditTracker skip_audit{};
    int wl_consec_red_knobs = 0;
    double wl_last_red_knob_t = -1e9;
    double last_cast_gate_log_s = -1e9;
    PondFastAimWindow fast_aim_window{};

    GeometryCheckedFrames frames;
    TouchCommandScope touch_gate;
    VirtualJoystick stick;
    IlluminantCache illuminant{};
    NetworkReconnectGuard net_guard{};
    double last_call_check_s = 0.0, heading = kHeadingForward;

    int ui_blocked_frames = 0, non_idle_hud_ticks = 0, route_lost_frames = 0, post_move_lost_recoveries = 0;
    bool retried_line_loss_popup = false;
    int dead_end_ticks = 0, unchanged_moves = 0, low_texture_steps = 0, reliable_still = 0;
    int consecutive_float_unverified = 0, before_step_ticks = 0;
    double reliable_still_since = 0.0, prev_heading = kHeadingForward, before_step_s = -1e9;
    double before_step_move_angle = kHeadingForward;
    nav::SlidingWindowStallGuard pond_all_day_stall_guard{};
    double running_mode_cum_yaw_deg = 0.0, running_mode_lap_yaw_deg = 0.0, running_mode_lap_start_s = 0.0;
    int running_mode_lap_move_steps = 0, running_mode_laps = 0, running_mode_slew_count = 0;
    int running_mode_backward_blocks = 0;
    nav::CornerTurnGate corner_gate{make_pond_corner_turn_gate_config()};
    detail::NoCatchAlertTracker pond_no_catch_alert{"PetitInlandLakeFishing", "pond"};
    bool moved = false, rod_select_attempted = false, rod_seen_once = false, has_prev_route = false;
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
    bool stall_bypass_narrow_rim = false, need_stall_reseat = false, need_stall_bypass_plan = false;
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
    detail::PondPopupGuardState popup_state{};
    detail::HudFootprintsClaimState fp_state{};
    FishingFunnel funnel{};
    ScopedFishingFunnelBinding funnel_bind;
    RouteMetrics route_metrics;
    RuntimeShotThrottle shot_throttle;
    std::string last_gb_diag = "none";
    double pond_find_t0 = 0.0, pond_nav_step_sum_s = 0.0, last_pond_fp_poll_s = -1e9, last_auto_jump_s = -1e9;

    PondPatrolSession(TaskContext& ctx_in, const PondFishingConfig& cfg_in, PatrolFishingResult& out_in);

    void fail(std::string code, std::string message);
    detail::PondSceneSegment segment_frame(const ImageView& fv) const;
    LineObservation observe_pond_route(const ImageView& fv, double cur_heading, const detail::PondSceneSegment& sc);
    void clear_motion_anchor();
    void set_motion_anchor(const ImageView& img, const ImageView& water_m, double now_s, double move_ang);
    void maybe_hot_reload_tuning(bool force);
    void cache_water_scene(const detail::PondSceneSegment& src_scene, const ImageView& route_m);
    bool water_watch_sees_fish(const ImageView& fv, const detail::PondSceneSegment& watch_scene,
                               const ImageView& watch_route_m, Point watch_feet,
                               bool bypass_enable_and_cooldown = false);
    void clear_stale_turn_state();
    void release_sprint_hold(TouchReleaseReason reason);
    void reset_guide_back_memory();
    void reset_stall_heal();
    void maybe_count_running_lap();
    void apply_camera_yaw_rotation(double yaw_deg);
    bool run_white_line_running_mode();
    int handle_net_boundary(const ImageView& frame, bool require_visual_hint);
    void emit_startup_route_diag(const detail::PondSceneSegment& scene, std::string_view status_name);

    PondFlow run_preamble_and_watchdog(PondTickState& ts);
    PondFlow run_align_and_stall_step(PondTickState& ts);
    PondFlow run_route_resolve_step(PondTickState& ts);
    PondFlow run_fish_search_and_confirm_step(PondTickState& ts);
    PondFlow run_confirmed_fish_cast(PondTickState& ts, PondConfirmedCastCtx& cc);
    PondFlow run_pond_reel_and_post(PondTickState& ts, PondConfirmedCastCtx& cc,
                                    const AimCastOutcome& aim, bool release_verified,
                                    const FishShadow& tracked, double aim_elapsed_s);
    PondFlow run_cruise_step(PondTickState& ts);
    void run();
};

} // namespace petit::pond_internal
