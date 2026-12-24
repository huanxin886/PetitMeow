#pragma once

#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aim_r24_guards.hpp"
#include "petit/cast_adaptive_v2.hpp"
#include "petit/cast_calibration.hpp"
#include "petit/coastal/mobile_cast_controller.hpp"
#include "petit/fish_tracker.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/water_vision.hpp"
#include "../../../tasks/task_internal.hpp"
#include "../core/fishing_metrics.hpp"

namespace petit::aim_internal {

struct AimPhaseTelemetry {
    double aim_started_s = 0.0;
    double cap_ms = 0.0;
    int cap_calls = 0;
    double bobber_ms = 0.0;
    int bobber_calls = 0;
    double fish_ms = 0.0;
    int fish_calls = 0;
    double first_hit_ms = -1.0;
    double verify2_ms = 0.0;
    int verify2_passes = 0;
    int verify2_nudges = 0;
    int verify2_relocates = 0;
    double cancel_ms = 0.0;
    int loop_frames = 0;
};

struct InFlightStickMove {
    double dx = 0.0;
    double dy = 0.0;
    double ts = 0.0;
};

struct VerifyFishScan {
    const FishShadow* nearby = nullptr;
    double nearby_d_720 = kCastVerifyRadius720 + 1.0;
    const FishShadow* relocated = nullptr;
    double relocated_d_720 = kCastTargetSnapRadius720 + 1.0;
};

enum class AimFlow {
    NextStep,
    ContinueTick,
    BreakLoop,
    ReturnOutcome,
};

struct AimTickState {
    Image frame;
    ImageView fv;
    double now = 0.0;
    BobberHit bh{};
    double cur_fx = 0.0;
    double cur_fy = 0.0;
    double aim_tx = 0.0;
    double aim_ty = 0.0;
    Point active_bobber_center{};
    double fish_sp_720 = 0.0;
    double intercept_reticle_speed_720 = 260.0;
    double d_body_720 = 1e9;
    double d_center_720 = 1e9;
    double p_solid_now = 0.0;
    bool reticle_solid_verified = false;
};

// task_fishing_aim.cpp 内部单例访问器（避免多 TU 重复定义全局校准器或测试钩子）。
CastAdaptiveCalibrator& reticle_aim_calib();
BobberHit invoke_bobber_detect(TaskContext& ctx, const ImageView& fv, std::optional<Point> pred,
                               const ReticleClassifierAI* reticle_ai, bool use_onnx);
void seed_v037_session_gain(int frame_w, int frame_h, int phys_short_side, int eff_dpi,
                            double default_gain, double& out_kx, double& out_ky, bool& out_has_prior);
void commit_v037_session_gain_hit(int frame_w, int frame_h, int phys_short_side, int eff_dpi,
                                  double default_gain, double kx, bool obs_x, double ky, bool obs_y);

struct AimSession {
    static constexpr double kInFlightMoveExpireS = 0.35;
    static constexpr std::size_t kMaxInFlightMoves = 4;

    double max_stick_radius_720 = 420.0;

    TaskContext& ctx;
    Point target_xy;
    double fallback_hold_s = 0.28;
    double timeout_s = 4.0;
    bool strict_hit = true;
    bool guard_competitor = false;
    ImageView canal_mask_small;
    const std::function<std::vector<FishShadow>(const ImageView&)>& live_fish_detect_fn;
    std::optional<std::pair<double, double>> initial_fish_velocity;
    CastStrategy cast_strategy = CastStrategy::MobileRefined;
    const LocalFishDetectFn& local_fish_detect_fn;
    const std::function<bool(const ImageView&, Point)>& authorize_release;
    bool use_onnx = true;
    std::optional<Point> player_feet;

    AimCastOutcome res{};
    PondHotTuningProfile hot{};
    CastStrategyProfile prof{};
    AimVerifyStepProfile verify_step_prof{};
    double eff_v037_first_jump_frac = 0.85, eff_v037_min_solid_conf = 0.58, eff_v037_occluded_max_dist_720 = 56.0;
    bool eff_v037_require_real_fish = true;
    double eff_v037_release_max_drift_720 = 12.0, eff_v037_nudge_settle_s = 0.12;
    double eff_v037_release_max_dist_720 = 36.0, eff_v037_micro_sweep_step_720 = 14.0, eff_loop_sleep_s = 0.06;

    Point cast_pt{};
    double s = 1.0;
    int frame_w = 1280, frame_h = 720, phys_short_side = 720, eff_dpi = 320;
    double default_gain = 1.0;
    CastCalibrationStore calib_store;
    const CastCalibrationStore* calib_store_ptr = nullptr;
    bool use_online_calib = true;
    double cast_kx = 1.0, cast_ky = 1.0;
    bool v037_has_session_prior = false, v037_ever_clipped = false;
    bool cast_gain_calibrated = false, cast_kx_axis_obs = false, cast_ky_axis_obs = false, trial_finalized = false;
    std::optional<Point> v037_origin_bobber;
    AimPhaseTelemetry telem{};

    int safe_x0 = 0, safe_y0 = 0, safe_x1 = 0, safe_y1 = 0;
    int drag_x0 = 0, drag_y0 = 0, drag_x1 = 0, drag_y1 = 0, cur_ax = 0, cur_ay = 0;
    const ReticleClassifierAI* reticle_ai = nullptr;
    double down_ts = 0.0, started = 0.0, last_stamina_ocr_t = 0.0, stick_x = 0.0, stick_y = 0.0;
    double prev_bobber_scale = 1.0, last_sent_dx = 0.0, last_sent_dy = 0.0;
    std::optional<Point> prev_bobber, direct_settle_prev_pt, direct_start_bobber, direct_target_pt;
    std::optional<double> direct_settle_prev_gap_720;
    std::deque<InFlightStickMove> in_flight_moves;

    bool has_live_fish_fn = false, direct_pending = false, v034_first_miss_jump_done = false, fast_jump_done = false;
    double fast_jump_ts = -1.0;
    bool fast_jump_was_clipped = false;
    int motion_clamp_streak = 0, edge_clamp_streak = 0, reachability_clamp_streak = 0, aim_loop_frames = 0;
    double persistent_clamp_since_s = -1.0, persistent_clamp_best_dist_720 = 1e9;
    int dist_stall_streak = 0, solid_center_nudges = 0, v037_jump_resets = 0, v037_verify_cooldown_frames = 0;
    int v037_occluded_reject_streak = 0, v037_far_release_rejects = 0, direct_settle_samples = 0;
    int hit_confirm_streak = 0, miss_center_streak = 0, static_rock_miss_streak = 0, ai_dashed_center_streak = 0;
    int v040_dashed_target_streak = 0, v040_dashed_near_total = 0, v040_dir_flips = 0;
    bool v040_has_prev_angle = false, v040_orbit_hold_used = false, has_prev_aim_err = false;
    double v040_prev_angle_rad = 0.0, v040_orbit_angle_rad = 0.0, prev_aim_ex = 0.0, prev_aim_ey = 0.0;
    int near_miss_streak = 0, v037_occluded_sweep_steps = 0, hit_refine_ticks = 0, lost_hit_recover_tries = 0;
    int none_streak = 0, dbg_none_frames = 0, dbg_aim_frames = 0, red_streak = 0, fish_miss_ticks = 0, micro_idx = 0;
    double last_bobber_step_720 = 0.0, best_stall_dist_720 = 1e9, last_d_body_720 = 1e9, hit_refine_started_s = -1.0;
    double best_hit_sx = 0.0, best_hit_sy = 0.0, best_hit_d = 1e9, best_hit_t = -1.0, red_started_s = -1.0;
    double last_ai_log_t = 0.0, last_fish_sync_t = 0.0, last_real_fish_obs_t = 0.0;
    double last_aim_ring_yolo_t = -1e9;
    bool direct_settling = false, last_step_was_direct = false, last_step_boundary_clipped = false;
    bool reticle_ever_seen = false;
    double first_reticle_seen_t = -1.0;
    bool knob_red_ever_seen = false;
    double last_knob_red_pixels_720 = 0.0;
    bool knob_red_rescue_tried = false;
    double knob_red_rescue_started_s = -1.0;
    double knob_red_rescue_initial_px_720 = 0.0;
    bool dragged_red_pullback_tried = false;
    double dragged_red_pullback_started_s = -1.0;
    int recheck_center_nudge_count = 0;
    bool dashed_cancel_abort = false, zero_detect_nudged = false;
    bool zero_detect_repressed = false, zero_detect_cast_dropped = false;
    double zero_detect_drop_ts = -1.0;
    bool last_sync_saw_fish = true, first_live_snap = true;
    bool ever_saw_real_fish = true, capture_aborted = false;
    BobberState last_seen_state = BobberState::None, last_logged_state = BobberState::None;
    FishTrajectoryTracker tracker;
    FishShadowTracker kalman_tracker;
    AimOriginAnchorGuard origin_guard;

    AimSession(TaskContext& ctx_in, Point target_xy_in, double fallback_hold_s_in, double timeout_s_in,
               bool strict_hit_in, bool guard_competitor_in, const ImageView& canal_mask_small_in,
               const std::function<std::vector<FishShadow>(const ImageView&)>& live_fish_detect_fn_in,
               std::optional<std::pair<double, double>> initial_fish_velocity_in,
               CastStrategy cast_strategy_in, const LocalFishDetectFn& local_fish_detect_fn_in,
               const std::function<bool(const ImageView&, Point)>& authorize_release_in,
               bool use_onnx_in, std::optional<Point> player_feet_in = std::nullopt);

    double active_kx() const noexcept;
    double active_ky() const noexcept;
    bool is_stick_pinned_at_drag_edge() const noexcept {
        return cur_ax <= drag_x0 + 2 || cur_ax >= drag_x1 - 2 ||
               cur_ay <= drag_y0 + 2 || cur_ay >= drag_y1 - 2;
    }
    void finalize_trial(bool hit_cast_success, std::string_view reason);
    void push_in_flight(double dx, double dy, double ts);
    void clear_in_flight() noexcept { in_flight_moves.clear(); }
    void reset_direct_settling(bool clear_anchor = true) noexcept;
    BobberHit detect_bobber_now(const ImageView& fv, std::optional<Point> pred);
    bool check_aim_toasts(const ImageView& fv, bool allow_ocr, bool* out_cast_rejected,
                          bool skip_food_inspect = false);
    Result<Image> capture_aim_frame();
    AimCastOutcome finish_hit_cast(Point bobber, Image frame, bool already_verified = false);
    AimCastOutcome abort_stamina(const Image& frame);
    AimCastOutcome abort_cast_rejected(const Image& frame, bool already_invalid,
                                       bool early_knob_abort = false, double knob_red_px_720 = -1.0);
    bool commit_stick_move(int ax, int ay, double ts);
    bool try_commit_anti_windup_nudge(double err_dx_720, double err_dy_720, double kx, double ky,
                                      double max_step_720, double min_delta_720, double ts);
    std::pair<double, double> compute_lead_offset_720(double lead_t, double cap_720) const;
    VerifyFishScan scan_fishes_for_verify(const std::vector<FishShadow>& list, Point ref_pt, bool split_nearby) const;
    void apply_relocated_fish(AimTickState& ts, const FishShadow& rel, double rnow,
                              bool allow_predictive_lead, bool strict_v040_jump = false);
    bool is_verified_solid_reticle_at(const BobberHit& h, double ref_dist_720) const noexcept;
    bool is_verified_solid_reticle(const BobberHit& h, double d_body_720) const noexcept {
        return is_verified_solid_reticle_at(h, d_body_720);
    }
    bool is_inner_shore_near_feet(Point bob_pt, Point fish_pt, double bob_fish_d_720) const noexcept;

    // 挽救与零检出辅助（aim_recovery_helpers.cpp）
    bool move_stick_with_3step_ramp(int target_ax, int target_ay, double step_sleep_s = 0.012);
    AimFlow handle_knob_red_invalid(AimTickState& ts, const BobberDetector::CastKnobRedCheck& knob_red);
    AimFlow handle_zero_detect_none(AimTickState& ts);

    // 退出复核与 Run 82 红球取消状态机（aim_exit_cancel.cpp）
    void cancel_cast(bool already_invalid = false, double knob_red_pixels_720_hint = -1.0);
    bool finalize_exit_release_or_cancel();

    // 三个主阶段（aim_observe_step.cpp / aim_verify_step.cpp / aim_verify_classic.cpp / aim_steer_step.cpp）
    AimFlow run_observe_and_sync_step(AimTickState& ts);
    AimFlow run_hit_verify_step(AimTickState& ts);
    AimFlow run_hit_verify_classic_fallback(AimTickState& ts);
    AimFlow run_steer_step(AimTickState& ts);
    AimCastOutcome run();
};

} // namespace petit::aim_internal
