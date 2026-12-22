#include "petit/fishing_tuning_profile.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>

#include "petit/runtime_file_utils.hpp"

namespace petit {

namespace {

using common::TaskProfile;
using common::TaskProfileView;

constexpr std::string_view kFishingProfileRelPath = "task_profiles/fishing.json";
constexpr std::string_view kFlowerProfileRelPath = "task_profiles/flower.json";

std::string normalize_dead_end_mode(std::string_view raw, std::string_view fallback) {
    if (raw == "stop" || raw == "uturn" || raw == "loop") {
        return std::string(raw);
    }
    return std::string(fallback);
}

std::string normalize_harvest_sides(std::string_view raw, std::string_view fallback) {
    if (raw == "both" || raw == "left" || raw == "right" || raw == "none") {
        return std::string(raw);
    }
    return std::string(fallback);
}

void parse_pier_tuning(TaskProfileView sec, PierBypassTuningConfig& dst) {
    if (!sec.valid()) return;
    dst.texture_filter_enabled = sec.read_bool("texture_filter_enabled", dst.texture_filter_enabled);
    dst.texture_grad_thr = sec.read_int("texture_grad_thr", dst.texture_grad_thr, 2, 60);
    dst.texture_min_grad_ratio = sec.read_double("texture_min_grad_ratio", dst.texture_min_grad_ratio, 0.0, 0.80);
    dst.texture_min_comp_area_720 = sec.read_int("texture_min_comp_area_720", dst.texture_min_comp_area_720, 500, 30000);

    dst.tidal_ratio_guard = sec.read_double("tidal_ratio_guard", dst.tidal_ratio_guard, 0.05, 0.90);
    dst.tidal_ahead_min_px = sec.read_int("tidal_ahead_min_px", dst.tidal_ahead_min_px, 4000, 120000);
    dst.tidal_feet_min_px = sec.read_int("tidal_feet_min_px", dst.tidal_feet_min_px, 2000, 60000);
    dst.under_feet_min_px = sec.read_int("under_feet_min_px", dst.under_feet_min_px, 1500, 50000);
    dst.eff_feet_min_px = sec.read_int("eff_feet_min_px", dst.eff_feet_min_px, 1500, 50000);
    dst.eff_feet_front_min_px = sec.read_int("eff_feet_front_min_px", dst.eff_feet_front_min_px, 1000, 40000);
    dst.ahead_min_px = sec.read_int("ahead_min_px", dst.ahead_min_px, 4000, 80000);
    dst.total_min_px = sec.read_int("total_min_px", dst.total_min_px, 6000, 120000);
    dst.total_ahead_min_px = sec.read_int("total_ahead_min_px", dst.total_ahead_min_px, 2000, 60000);

    dst.phase1_deadline_s = sec.read_double("phase1_deadline_s", dst.phase1_deadline_s, 3.0, 30.0);
    dst.phase1_wide_deadline_s = sec.read_double("phase1_wide_deadline_s", dst.phase1_wide_deadline_s, 5.0, 40.0);
    dst.phase1_wide_blind_s = sec.read_double("phase1_wide_blind_s", dst.phase1_wide_blind_s, 1.0, 15.0);
    dst.phase2_deadline_s = sec.read_double("phase2_deadline_s", dst.phase2_deadline_s, 2.0, 20.0);
    dst.phase2_wide_deadline_s = sec.read_double("phase2_wide_deadline_s", dst.phase2_wide_deadline_s, 2.0, 25.0);
    dst.step_mag = sec.read_double("step_mag", dst.step_mag, 0.45, 1.0);
    dst.inland_grass_abort = sec.read_double("inland_grass_abort", dst.inland_grass_abort, 0.05, 0.85);
    dst.inland_snow_abort = sec.read_double("inland_snow_abort", dst.inland_snow_abort, 0.05, 0.85);
    dst.inland_sand_floor = sec.read_double("inland_sand_floor", dst.inland_sand_floor, 0.0, 0.40);
    dst.inland_low_sand_grass_abort =
        sec.read_double("inland_low_sand_grass_abort", dst.inland_low_sand_grass_abort, 0.02, 0.70);
    dst.inland_low_sand_snow_abort =
        sec.read_double("inland_low_sand_snow_abort", dst.inland_low_sand_snow_abort, 0.02, 0.70);

    dst.pure_yaw_steer_enabled = sec.read_bool("pure_yaw_steer_enabled", dst.pure_yaw_steer_enabled);
    dst.pure_yaw_hug_walk_deg = sec.read_double("pure_yaw_hug_walk_deg", dst.pure_yaw_hug_walk_deg, 0.0, 45.0);
    dst.pure_yaw_aw_turn_thresh = sec.read_double("pure_yaw_aw_turn_thresh", dst.pure_yaw_aw_turn_thresh, 0.08, 0.65);
    dst.pure_yaw_target_offset_px =
        sec.read_double("pure_yaw_target_offset_px", dst.pure_yaw_target_offset_px, 0.0, 90.0);
    dst.pure_yaw_target_ocean_ratio =
        sec.read_double("pure_yaw_target_ocean_ratio", dst.pure_yaw_target_ocean_ratio, 0.15, 0.55);
    dst.pure_yaw_k_bearing = sec.read_double("pure_yaw_k_bearing", dst.pure_yaw_k_bearing, 0.1, 4.0);
    dst.pure_yaw_k_dist = sec.read_double("pure_yaw_k_dist", dst.pure_yaw_k_dist, 0.05, 2.0);
    dst.pure_yaw_k_ocean = sec.read_double("pure_yaw_k_ocean", dst.pure_yaw_k_ocean, 0.0, 300.0);
    dst.pure_yaw_max_dx = sec.read_double("pure_yaw_max_dx", dst.pure_yaw_max_dx, 8.0, 110.0);
    dst.pure_yaw_max_inland_dx = sec.read_double("pure_yaw_max_inland_dx", dst.pure_yaw_max_inland_dx, 0.0, 80.0);
    dst.uturn_min_turn_px = sec.read_double("uturn_min_turn_px", dst.uturn_min_turn_px, 300.0, 1400.0);
    dst.uturn_fallback_yaw_px = sec.read_double("uturn_fallback_yaw_px", dst.uturn_fallback_yaw_px, 450.0, 1800.0);
    dst.phase1_clear_total_max_px = sec.read_int("phase1_clear_total_max_px", dst.phase1_clear_total_max_px, 1000, 40000);
    dst.phase1_clear_side_max_px = sec.read_int("phase1_clear_side_max_px", dst.phase1_clear_side_max_px, 500, 20000);

    dst.v037_first_jump_frac = sec.read_double("v037_first_jump_frac", dst.v037_first_jump_frac, 0.50, 0.96);
    dst.v037_min_solid_conf = sec.read_double("v037_min_solid_conf", dst.v037_min_solid_conf, 0.40, 0.85);
    dst.v037_occluded_max_dist_720 =
        sec.read_double("v037_occluded_max_dist_720", dst.v037_occluded_max_dist_720, 18.0, 140.0);
    dst.v037_require_real_fish_obs = sec.read_bool("v037_require_real_fish_obs", dst.v037_require_real_fish_obs);
    dst.v037_release_max_drift_720 =
        sec.read_double("v037_release_max_drift_720", dst.v037_release_max_drift_720, 4.0, 36.0);
    dst.v037_nudge_settle_s = sec.read_double("v037_nudge_settle_s", dst.v037_nudge_settle_s, 0.04, 0.30);
    dst.v037_release_max_dist_720 =
        sec.read_double("v037_release_max_dist_720", dst.v037_release_max_dist_720, 12.0, 60.0);
    dst.v037_micro_sweep_step_720 =
        sec.read_double("v037_micro_sweep_step_720", dst.v037_micro_sweep_step_720, 6.0, 30.0);
}

void parse_pond_tuning(TaskProfileView sec, PondTuningConfig& dst) {
    if (!sec.valid()) return;
    dst.hot_reload_interval_s = sec.read_double("hot_reload_interval_s", dst.hot_reload_interval_s, 0.5, 30.0);
    dst.water_watch_enabled = sec.read_bool("water_watch_enabled", dst.water_watch_enabled);
    dst.water_watch_slice_ms = sec.read_int("water_watch_slice_ms", dst.water_watch_slice_ms, 20, 200);
    dst.water_watch_min_score = sec.read_double("water_watch_min_score", dst.water_watch_min_score, 10.0, 120.0);
    dst.water_watch_false_brake_cooldown_s =
        sec.read_double("water_watch_false_brake_cooldown_s", dst.water_watch_false_brake_cooldown_s, 0.2, 10.0);
    dst.water_watch_confirm_fail_cooldown_s =
        sec.read_double("water_watch_confirm_fail_cooldown_s", dst.water_watch_confirm_fail_cooldown_s, 0.2, 10.0);
    dst.water_watch_during_guide_back =
        sec.read_bool("water_watch_during_guide_back", dst.water_watch_during_guide_back);
    dst.allow_fish_during_turn = sec.read_bool("allow_fish_during_turn", dst.allow_fish_during_turn);
    dst.prefer_closest_fish = sec.read_bool("prefer_closest_fish", dst.prefer_closest_fish);
    dst.skip_confirm_when_still = sec.read_bool("skip_confirm_when_still", dst.skip_confirm_when_still);
    dst.direct_turn_to_fish_on_sight = sec.read_bool("direct_turn_to_fish_on_sight", dst.direct_turn_to_fish_on_sight);
    dst.confirm_min_score = sec.read_double("confirm_min_score", dst.confirm_min_score, 20.0, 95.0);
    dst.confirm_match_radius_720 =
        sec.read_double("confirm_match_radius_720", dst.confirm_match_radius_720, 60.0, 260.0);
    dst.turn_to_fish_mag = sec.read_double("turn_to_fish_mag", dst.turn_to_fish_mag, 0.35, 0.90);
    dst.corner_red_sidestep_ms = sec.read_int("corner_red_sidestep_ms", dst.corner_red_sidestep_ms, 0, 400);
    dst.wl_min_fish_cy_720 = sec.read_double("wl_min_fish_cy_720", dst.wl_min_fish_cy_720, 95.0, 360.0);
    dst.wl_max_fish_dist_720 = sec.read_double("wl_max_fish_dist_720", dst.wl_max_fish_dist_720, 120.0, 420.0);
    dst.confirm_settle_moving_s = sec.read_double("confirm_settle_moving_s", dst.confirm_settle_moving_s, 0.04, 0.40);
    dst.confirm_settle_still_s = sec.read_double("confirm_settle_still_s", dst.confirm_settle_still_s, 0.02, 0.40);
    dst.post_move_lost_recoveries = sec.read_int("post_move_lost_recoveries", dst.post_move_lost_recoveries, 1, 15);
    dst.skip_pitch_after_catch_if_fish =
        sec.read_bool("skip_pitch_after_catch_if_fish", dst.skip_pitch_after_catch_if_fish);
    dst.post_fish_pitch_passes = sec.read_int("post_fish_pitch_passes", dst.post_fish_pitch_passes, 0, 3);
    dst.cruise_step_s = sec.read_double("cruise_step_s", dst.cruise_step_s, 0.0, 1.5);
    dst.wl_fast_bite_timeout_s = sec.read_double("wl_fast_bite_timeout_s", dst.wl_fast_bite_timeout_s, 5.0, 40.0);
    dst.fast_bite = sec.read_bool("fast_bite", dst.fast_bite);
    dst.allow_visual_toast_catch_fallback =
        sec.read_bool("allow_visual_toast_catch_fallback", dst.allow_visual_toast_catch_fallback);
    dst.post_reel_wait_s = sec.read_double("post_reel_wait_s", dst.post_reel_wait_s, 0.15, 2.5);
    // 先读规范键，再读历史别名（仓库内置 fishing.json 不写别名；合并对象中出现别名说明上层热更/覆写显式设置了它）。
    dst.running_mode = sec.read_bool("running_mode", dst.running_mode);
    dst.running_mode_target_laps = sec.read_int("running_mode_target_laps", dst.running_mode_target_laps, 0, 100);
    dst.running_mode = sec.read_bool("patrol_only", dst.running_mode);
    dst.running_mode_target_laps = sec.read_int("target_laps", dst.running_mode_target_laps, 0, 100);
}

void parse_white_line(TaskProfileView sec, WhiteLineTuningProfile& dst) {
    if (!sec.valid()) return;
    dst.dead_end_mode = normalize_dead_end_mode(sec.read_string("dead_end_mode", dst.dead_end_mode), dst.dead_end_mode);
    dst.max_steps = sec.read_int("max_steps", dst.max_steps, 0, 100000);
    dst.continuous_cruise = sec.read_bool("continuous_cruise", dst.continuous_cruise);
    dst.corner_arm_min_px = sec.read_int("corner_arm_min_px", dst.corner_arm_min_px, 8, 80);
    dst.up_straight_guard_px = sec.read_int("up_straight_guard_px", dst.up_straight_guard_px, 6, 80);
    dst.dead_end_up_max_px = sec.read_int("dead_end_up_max_px", dst.dead_end_up_max_px, 6, 80);
    dst.yaw_deadzone_px = sec.read_double("yaw_deadzone_px", dst.yaw_deadzone_px, 0.0, 200.0);
    dst.yaw_deg_per_px = sec.read_double("yaw_deg_per_px", dst.yaw_deg_per_px, 0.10, 1.00);
    dst.corner_cooldown_s = sec.read_double("corner_cooldown_s", dst.corner_cooldown_s, 0.2, 10.0);
    dst.opposite_bounce_lock_s = sec.read_double("opposite_bounce_lock_s", dst.opposite_bounce_lock_s, 0.5, 15.0);
    dst.post_turn_exit_steps = sec.read_int("post_turn_exit_steps", dst.post_turn_exit_steps, 0, 10);
    dst.straight_steer_clamp_deg =
        sec.read_double("straight_steer_clamp_deg", dst.straight_steer_clamp_deg, 0.0, 90.0);
    dst.stall_min_window_s = sec.read_double("stall_min_window_s", dst.stall_min_window_s, 0.8, 5.0);
    dst.stall_confirm_s = std::max(dst.stall_min_window_s,
                                   sec.read_double("stall_confirm_s", dst.stall_confirm_s, 1.5, 8.0));
    dst.stall_min_disp_px_720 = sec.read_double("stall_min_disp_px_720", dst.stall_min_disp_px_720, 1.0, 30.0);
    dst.stall_max_recovery_attempts =
        sec.read_int("stall_max_recovery_attempts", dst.stall_max_recovery_attempts, 0, 5);
}

void parse_bite_detect(TaskProfileView sec, BiteDetectProfile& dst) {
    if (!sec.valid()) return;
    auto& b = dst.cast_btn;
    b.baseline_settle_min_s = sec.read_double("baseline_settle_min_s", b.baseline_settle_min_s, 0.02, 2.0);
    b.baseline_stable_l1_max = sec.read_double("baseline_stable_l1_max", b.baseline_stable_l1_max, 2.0, 60.0);
    b.baseline_stable_frames = sec.read_int("baseline_stable_frames", b.baseline_stable_frames, 1, 10);
    b.tier1_min_ratio = sec.read_double("tier1_min_ratio", b.tier1_min_ratio, 0.20, 0.98);
    b.tier1_transient_full_ratio =
        sec.read_double("tier1_transient_full_ratio", b.tier1_transient_full_ratio, 0.30, 0.99);
    b.tier1_max_inner_ratio = sec.read_double("tier1_max_inner_ratio", b.tier1_max_inner_ratio, 0.05, 0.80);
    b.tier2_min_ratio = sec.read_double("tier2_min_ratio", b.tier2_min_ratio, 0.10, 0.95);
    b.wave_min_ratio = sec.read_double("wave_min_ratio", b.wave_min_ratio, 0.10, 0.95);
    b.base_clean_ring_max = sec.read_double("base_clean_ring_max", b.base_clean_ring_max, 0.05, 0.60);
    b.delta_warm_min_ratio = sec.read_double("delta_warm_min_ratio", b.delta_warm_min_ratio, 0.10, 0.95);
    b.wave_delta_warm_min_ratio = sec.read_double("wave_delta_warm_min_ratio", b.wave_delta_warm_min_ratio, 0.10, 0.95);
    b.max_inner_ratio = sec.read_double("max_inner_ratio", b.max_inner_ratio, 0.05, 0.80);
    b.spool_white_reject_ratio = sec.read_double("spool_white_reject_ratio", b.spool_white_reject_ratio, 0.10, 0.95);
    b.env_warm_static_block_ratio =
        sec.read_double("env_warm_static_block_ratio", b.env_warm_static_block_ratio, 0.05, 0.90);
    b.env_shift_l1_threshold = sec.read_double("env_shift_l1_threshold", b.env_shift_l1_threshold, 4.0, 80.0);
    b.tier2_confirm_frames = sec.read_int("tier2_confirm_frames", b.tier2_confirm_frames, 1, 8);

    auto& t = dst.thresholds;
    t.cc_threshold = sec.read_double("cc_threshold", t.cc_threshold, 0.40, 0.98);
    t.sq_threshold = sec.read_double("sq_threshold", t.sq_threshold, 0.30, 0.98);
    t.coarse_margin = sec.read_double("coarse_margin", t.coarse_margin, 0.02, 0.40);
    t.gold_ring_ratio_threshold = sec.read_double("gold_ring_ratio_threshold", t.gold_ring_ratio_threshold, 0.20, 0.95);
    t.gold_ring_gate_threshold = sec.read_double("gold_ring_gate_threshold", t.gold_ring_gate_threshold, 0.05, 0.80);
    t.gold_ring_max_inner_ratio = sec.read_double("gold_ring_max_inner_ratio", t.gold_ring_max_inner_ratio, 0.05, 0.80);

    dst.fast_bite_full_scan_interval_s =
        sec.read_double("fast_bite_full_scan_interval_s", dst.fast_bite_full_scan_interval_s, 0.05, 2.0);
    dst.safety_refine_stride = sec.read_int("safety_refine_stride", dst.safety_refine_stride, 1, 30);
    dst.idle_check_stride_after_grace =
        sec.read_int("idle_check_stride_after_grace", dst.idle_check_stride_after_grace, 1, 30);
    dst.calm_baseline_delay_s = sec.read_double("calm_baseline_delay_s", dst.calm_baseline_delay_s, 0.05, 2.0);
    dst.patrol_calm_baseline_delay_s =
        sec.read_double("patrol_calm_baseline_delay_s", dst.patrol_calm_baseline_delay_s, 0.0, 2.0);
    dst.wait_bite_fast_poll_s = sec.read_double("wait_bite_fast_poll_s", dst.wait_bite_fast_poll_s, 0.01, 0.25);
}

void parse_reel(TaskProfileView sec, ReelTuningProfile& dst) {
    if (!sec.valid()) return;
    dst.ordinary_tap_down_s = sec.read_double("ordinary_tap_down_s", dst.ordinary_tap_down_s, 0.015, 0.20);
    dst.ordinary_tap_gap_s = sec.read_double("ordinary_tap_gap_s", dst.ordinary_tap_gap_s, 0.010, 0.20);
    dst.ordinary_idle_sleep_s = sec.read_double("ordinary_idle_sleep_s", dst.ordinary_idle_sleep_s, 0.015, 0.25);
    dst.ordinary_ripple_lost_s = sec.read_double("ordinary_ripple_lost_s", dst.ordinary_ripple_lost_s, 0.20, 3.0);
    dst.ordinary_log_delay_s = sec.read_double("ordinary_log_delay_s", dst.ordinary_log_delay_s, 0.05, 1.5);
    dst.initial_lift_hold_s = sec.read_double("initial_lift_hold_s", dst.initial_lift_hold_s, 0.30, 3.0);
    dst.toast_window_s = sec.read_double("toast_window_s", dst.toast_window_s, 1.0, 15.0);
    dst.toast_fresh_cutoff_s = std::min(dst.toast_window_s,
                                        sec.read_double("toast_fresh_cutoff_s", dst.toast_fresh_cutoff_s, 0.5, 12.0));
    dst.bg_red_sample_min_s = sec.read_double("bg_red_sample_min_s", dst.bg_red_sample_min_s, 0.10, 1.5);
    dst.bg_red_sample_gap_s = sec.read_double("bg_red_sample_gap_s", dst.bg_red_sample_gap_s, 0.05, 1.0);
    dst.redline_clear_confirm_frames =
        sec.read_int("redline_clear_confirm_frames", dst.redline_clear_confirm_frames, 1, 6);
    dst.redline_event_debounce_s = sec.read_double("redline_event_debounce_s", dst.redline_event_debounce_s, 0.05, 2.0);
    dst.round_lock_pad_x_720 = sec.read_double("round_lock_pad_x_720", dst.round_lock_pad_x_720, 32.0, 240.0);
    dst.round_lock_pad_y_720 = sec.read_double("round_lock_pad_y_720", dst.round_lock_pad_y_720, 24.0, 180.0);
    dst.toast_dark_luma_max = sec.read_int("toast_dark_luma_max", dst.toast_dark_luma_max, 40, 200);
    dst.toast_dark_ratio_min = sec.read_double("toast_dark_ratio_min", dst.toast_dark_ratio_min, 0.01, 0.60);
    dst.toast_white_ratio_max = sec.read_double("toast_white_ratio_max", dst.toast_white_ratio_max, 0.15, 0.90);
    dst.toast_diff_mean_l1_min = sec.read_double("toast_diff_mean_l1_min", dst.toast_diff_mean_l1_min, 2.0, 60.0);
    dst.toast_xor_px_min = sec.read_int("toast_xor_px_min", dst.toast_xor_px_min, 2, 120);
    dst.toast_xor_ratio_min = sec.read_double("toast_xor_ratio_min", dst.toast_xor_ratio_min, 0.05, 0.80);
}

void parse_cast_strategy_entry(TaskProfileView sec, CastStrategyProfile& p) {
    if (!sec.valid()) return;
    p.high_conf_instant_score = sec.read_double("high_conf_instant_score", p.high_conf_instant_score, 0.15, 0.90);
    p.cam_max_step_dx = sec.read_double("cam_max_step_dx", p.cam_max_step_dx, 80.0, 700.0);
    p.cam_center_tol_px = sec.read_double("cam_center_tol_px", p.cam_center_tol_px, 16.0, 220.0);
    p.cam_min_dy_up = sec.read_double("cam_min_dy_up", p.cam_min_dy_up, 10.0, 200.0);
    p.cam_face_align_dx = sec.read_double("cam_face_align_dx", p.cam_face_align_dx, 16.0, 220.0);
    p.cam_step_sleep_s = sec.read_double("cam_step_sleep_s", p.cam_step_sleep_s, 0.02, 0.40);
    p.cam_max_iters = sec.read_int("cam_max_iters", p.cam_max_iters, 1, 8);
    p.face_step_mag = sec.read_double("face_step_mag", p.face_step_mag, 0.20, 1.0);
    p.face_step_dur_s = sec.read_double("face_step_dur_s", p.face_step_dur_s, 0.03, 0.40);
    p.face_step_big_turn_dur_s = sec.read_double("face_step_big_turn_dur_s", p.face_step_big_turn_dur_s, 0.03, 0.50);
    p.face_settle_s = sec.read_double("face_settle_s", p.face_settle_s, 0.02, 0.40);
    p.approach_trigger_dist_720 = sec.read_double("approach_trigger_dist_720", p.approach_trigger_dist_720, 100.0, 520.0);
    p.approach_ideal_dist_720 = sec.read_double("approach_ideal_dist_720", p.approach_ideal_dist_720, 80.0, 480.0);
    p.reject_dist_720 = sec.read_double("reject_dist_720", p.reject_dist_720, 200.0, 640.0);
    p.far_ahead_dist_720 = sec.read_double("far_ahead_dist_720", p.far_ahead_dist_720, 200.0, 640.0);
    p.far_ahead_cy_720 = sec.read_double("far_ahead_cy_720", p.far_ahead_cy_720, 60.0, 360.0);
    p.fast_first_jump_min_dist_720 =
        sec.read_double("fast_first_jump_min_dist_720", p.fast_first_jump_min_dist_720, 16.0, 160.0);
    p.fast_first_jump_frac = sec.read_double("fast_first_jump_frac", p.fast_first_jump_frac, 0.50, 0.96);
    p.min_solid_conf = sec.read_double("min_solid_conf", p.min_solid_conf, 0.30, 0.90);
    p.occluded_max_dist_720 = sec.read_double("occluded_max_dist_720", p.occluded_max_dist_720, 15.0, 140.0);
    p.require_real_fish_obs_for_occluded =
        sec.read_bool("require_real_fish_obs_for_occluded", p.require_real_fish_obs_for_occluded);
    p.release_max_drift_720 = sec.read_double("release_max_drift_720", p.release_max_drift_720, 4.0, 40.0);
    p.nudge_settle_s = sec.read_double("nudge_settle_s", p.nudge_settle_s, 0.02, 0.30);
    p.release_max_dist_720 = sec.read_double("release_max_dist_720", p.release_max_dist_720, 12.0, 70.0);
    p.micro_sweep_step_720 = sec.read_double("micro_sweep_step_720", p.micro_sweep_step_720, 6.0, 36.0);
    p.fast_fish_miss_abort_ticks = sec.read_int("fast_fish_miss_abort_ticks", p.fast_fish_miss_abort_ticks, 2, 20);
    p.loop_sleep_s = sec.read_double("loop_sleep_s", p.loop_sleep_s, 0.01, 0.30);
    p.max_solid_center_nudges = sec.read_int("max_solid_center_nudges", p.max_solid_center_nudges, 0, 5);
    p.solid_nudge_min_edge_720 = sec.read_double("solid_nudge_min_edge_720", p.solid_nudge_min_edge_720, 6.0, 80.0);
    p.solid_nudge_max_edge_720 = sec.read_double("solid_nudge_max_edge_720", p.solid_nudge_max_edge_720, 40.0, 220.0);
    p.solid_nudge_cap_px_720 = sec.read_double("solid_nudge_cap_px_720", p.solid_nudge_cap_px_720, 16.0, 120.0);
    p.solid_nudge_frac = sec.read_double("solid_nudge_frac", p.solid_nudge_frac, 0.25, 1.0);
    p.solid_nudge_max_stick_step =
        sec.read_double("solid_nudge_max_stick_step", p.solid_nudge_max_stick_step, 6.0, 48.0);
    p.solid_nudge_sleep_s = sec.read_double("solid_nudge_sleep_s", p.solid_nudge_sleep_s, 0.02, 0.30);
    p.reel_immediate_hold_on_bite = sec.read_bool("reel_immediate_hold_on_bite", p.reel_immediate_hold_on_bite);
    p.post_cast_pitch_passes = sec.read_int("post_cast_pitch_passes", p.post_cast_pitch_passes, 0, 8);
}

void parse_cast_aim(TaskProfileView sec, CastAimProfile& dst) {
    if (!sec.valid()) return;
    if (const auto av = sec.section("aim_verify_step"); av.valid()) {
        dst.aim_verify_step.centered_hit_dist_720 =
            av.read_double("centered_hit_dist_720", dst.aim_verify_step.centered_hit_dist_720, 8.0, 60.0);
        dst.aim_verify_step.refine_fallback_dist_720 =
            av.read_double("refine_fallback_dist_720", dst.aim_verify_step.refine_fallback_dist_720, 12.0, 90.0);
        dst.aim_verify_step.hit_refine_budget_s =
            av.read_double("hit_refine_budget_s", dst.aim_verify_step.hit_refine_budget_s, 0.10, 1.50);
        dst.aim_verify_step.max_step_720 =
            av.read_double("max_step_720", dst.aim_verify_step.max_step_720, 8.0, 80.0);
        dst.aim_verify_step.nudge_gain =
            av.read_double("nudge_gain", dst.aim_verify_step.nudge_gain, 0.20, 1.00);
    }
    if (const auto ff = sec.section("fixed_fishing"); ff.valid()) {
        dst.fixed_fishing.min_usable_water_ratio =
            ff.read_double("min_usable_water_ratio", dst.fixed_fishing.min_usable_water_ratio, 0.005, 0.30);
        dst.fixed_fishing.min_good_water_ratio_floor =
            ff.read_double("min_good_water_ratio_floor", dst.fixed_fishing.min_good_water_ratio_floor, 0.02, 0.50);
        dst.fixed_fishing.max_step_dx_720 =
            ff.read_double("max_step_dx_720", dst.fixed_fishing.max_step_dx_720, 40.0, 400.0);
        dst.fixed_fishing.max_step_dy_720 =
            ff.read_double("max_step_dy_720", dst.fixed_fishing.max_step_dy_720, 30.0, 260.0);
        dst.fixed_fishing.max_recenter_iters =
            ff.read_int("max_recenter_iters", dst.fixed_fishing.max_recenter_iters, 1, 16);
        dst.fixed_fishing.camera_settle_sleep_s =
            ff.read_double("camera_settle_sleep_s", dst.fixed_fishing.camera_settle_sleep_s, 0.03, 0.80);
        dst.fixed_fishing.max_fish_bearing_deg =
            ff.read_double("max_fish_bearing_deg", dst.fixed_fishing.max_fish_bearing_deg, 20.0, 120.0);
        dst.fixed_fishing.body_align_mag =
            ff.read_double("body_align_mag", dst.fixed_fishing.body_align_mag, 0.15, 0.90);
        dst.fixed_fishing.body_align_dur_s =
            ff.read_double("body_align_dur_s", dst.fixed_fishing.body_align_dur_s, 0.02, 0.30);
    }
    if (const auto cs = sec.section("cast_strategy"); cs.valid()) {
        for (std::size_t i = 0; i < dst.cast_strategies.size(); ++i) {
            const auto st = static_cast<CastStrategy>(i);
            parse_cast_strategy_entry(cs.section(cast_strategy_to_string(st)), dst.cast_strategies[i]);
        }
    }
}

void parse_pond_nav(TaskProfileView sec, PondNavProfile& dst) {
    if (!sec.valid()) return;
    dst.max_lost_frames = sec.read_int("max_lost_frames", dst.max_lost_frames, 1, 12);
    dst.max_guide_back_steps = sec.read_int("max_guide_back_steps", dst.max_guide_back_steps, 1, 20);
    dst.max_offtrack_reacquire_steps =
        sec.read_int("max_offtrack_reacquire_steps", dst.max_offtrack_reacquire_steps, 1, 20);
    dst.cast_distance_720 = sec.read_double("cast_distance_720", dst.cast_distance_720, 150.0, 550.0);
    dst.lock_radius_720 = sec.read_double("lock_radius_720", dst.lock_radius_720, 12.0, 120.0);
    dst.top_down_deg_per_px_720 = sec.read_double("top_down_deg_per_px_720", dst.top_down_deg_per_px_720, 0.10, 1.50);
    dst.sprint_step_dur_s = sec.read_double("sprint_step_dur_s", dst.sprint_step_dur_s, 0.04, 0.80);
    dst.bend_cruise_step_dur_s = sec.read_double("bend_cruise_step_dur_s", dst.bend_cruise_step_dur_s, 0.03, 0.60);
    dst.sharp_bend_cruise_step_dur_s =
        sec.read_double("sharp_bend_cruise_step_dur_s", dst.sharp_bend_cruise_step_dur_s, 0.02, 0.50);
    dst.pivot_exit_deg = sec.read_double("pivot_exit_deg", dst.pivot_exit_deg, 4.0, 50.0);
    dst.startup_pitch_passes = sec.read_int("startup_pitch_passes", dst.startup_pitch_passes, 0, 12);
    dst.post_fish_pitch_passes_cap = sec.read_int("post_fish_pitch_passes_cap", dst.post_fish_pitch_passes_cap, 0, 8);
    dst.area_720_min = sec.read_double("area_720_min", dst.area_720_min, 8.0, 200.0);
    dst.area_720_max = std::max(dst.area_720_min + 20.0,
                                sec.read_double("area_720_max", dst.area_720_max, 100.0, 1500.0));
    dst.player_excl_r_720 = sec.read_double("player_excl_r_720", dst.player_excl_r_720, 20.0, 200.0);
    dst.ring_r_720 = sec.read_double("ring_r_720", dst.ring_r_720, 20.0, 140.0);
    dst.ring_water_min = sec.read_double("ring_water_min", dst.ring_water_min, 0.15, 0.95);
    dst.sector_water_min = sec.read_double("sector_water_min", dst.sector_water_min, 0.05, 0.80);
    dst.white_cap_px_720_min = sec.read_double("white_cap_px_720_min", dst.white_cap_px_720_min, 5.0, 200.0);
    dst.water_l1_tol = sec.read_int("water_l1_tol", dst.water_l1_tol, 20, 220);
    dst.water_overall_min = sec.read_double("water_overall_min", dst.water_overall_min, 0.20, 0.95);
}

void parse_line_route(TaskProfileView sec, LineRouteProfile& dst) {
    if (!sec.valid()) return;
    dst.line_v_min = sec.read_int("line_v_min", dst.line_v_min, 80, 240);
    dst.line_shade_v_min = sec.read_int("line_shade_v_min", dst.line_shade_v_min, 60, 220);
    dst.line_white_s_max = sec.read_int("line_white_s_max", dst.line_white_s_max, 20, 150);
    int k = sec.read_int("line_tophat_kernel_px", dst.line_tophat_kernel_px, 11, 81);
    if ((k % 2) == 0) k = std::min(81, k + 1);
    dst.line_tophat_kernel_px = k;
    dst.line_tophat_min = sec.read_int("line_tophat_min", dst.line_tophat_min, 15, 160);
    dst.bridge_max_across_720 = sec.read_double("bridge_max_across_720", dst.bridge_max_across_720, 16.0, 160.0);
    dst.bridge_max_ahead_720 = sec.read_double("bridge_max_ahead_720", dst.bridge_max_ahead_720, 40.0, 280.0);
    dst.bridge_max_behind_720 = sec.read_double("bridge_max_behind_720", dst.bridge_max_behind_720, 30.0, 220.0);
    dst.bridge_max_span_720 = sec.read_double("bridge_max_span_720", dst.bridge_max_span_720, 60.0, 400.0);
    dst.bridge_max_foot_dist_720 = sec.read_double("bridge_max_foot_dist_720", dst.bridge_max_foot_dist_720, 8.0, 100.0);
    dst.bridge_max_angle_diff_rad =
        sec.read_double("bridge_max_angle_diff_rad", dst.bridge_max_angle_diff_rad, 0.15, 1.30);
    dst.step_dur_mt_straight_s = sec.read_double("step_dur_mt_straight_s", dst.step_dur_mt_straight_s, 0.04, 0.60);
    dst.step_dur_mt_bend_s = sec.read_double("step_dur_mt_bend_s", dst.step_dur_mt_bend_s, 0.03, 0.40);
    dst.cruise_bend_mag = sec.read_double("cruise_bend_mag", dst.cruise_bend_mag, 0.50, 1.00);
    dst.vo_min_texture_score = sec.read_double("vo_min_texture_score", dst.vo_min_texture_score, 0.02, 0.60);
    dst.vo_min_disp_divisor = sec.read_double("vo_min_disp_divisor", dst.vo_min_disp_divisor, 150.0, 1500.0);
}

void parse_coastal_avoid(TaskProfileView sec, CoastalAvoidProfile& dst) {
    if (!sec.valid()) return;
    dst.inland_nudge_min_ocean_ratio =
        sec.read_double("inland_nudge_min_ocean_ratio", dst.inland_nudge_min_ocean_ratio, 0.02, 0.45);
    dst.contour_2d_nudge_min_ocean_ratio =
        sec.read_double("contour_2d_nudge_min_ocean_ratio", dst.contour_2d_nudge_min_ocean_ratio, 0.02, 0.45);
    dst.contour_2d_land_deadend_dist_px =
        sec.read_double("contour_2d_land_deadend_dist_px", dst.contour_2d_land_deadend_dist_px, 30.0, 250.0);
    dst.dock_ocean_penalty_weight =
        sec.read_double("dock_ocean_penalty_weight", dst.dock_ocean_penalty_weight, 20.0, 300.0);
    dst.dock_deep_ocean_penalty_weight =
        sec.read_double("dock_deep_ocean_penalty_weight", dst.dock_deep_ocean_penalty_weight, 10.0, 300.0);
    dst.dock_inland_grass_cap = sec.read_double("dock_inland_grass_cap", dst.dock_inland_grass_cap, 0.10, 0.90);
}

void parse_flower_picking(TaskProfileView sec, FlowerPickingProfile& dst) {
    if (!sec.valid()) return;
    dst.patrol_only = sec.read_bool("patrol_only", dst.patrol_only);
    dst.harvest_sides = normalize_harvest_sides(sec.read_string("harvest_sides", dst.harvest_sides), dst.harvest_sides);
    dst.steps_per_stop = sec.read_int("steps_per_stop", dst.steps_per_stop, 1, 6);
    dst.hold_pickup_seconds = sec.read_double("hold_pickup_seconds", dst.hold_pickup_seconds, 0.35, 1.50);
    dst.max_steps = sec.read_int("max_steps", dst.max_steps, 0, 100000);
    dst.max_harvests = sec.read_int("max_harvests", dst.max_harvests, 0, 100000);
    dst.dead_end_mode = normalize_dead_end_mode(sec.read_string("dead_end_mode", dst.dead_end_mode), dst.dead_end_mode);
    dst.side_turn_radius = sec.read_double("side_turn_radius", dst.side_turn_radius, 0.15, 0.85);
    dst.side_turn_duration_s = sec.read_double("side_turn_duration_s", dst.side_turn_duration_s, 0.03, 0.25);
    dst.post_pickup_wait_s = sec.read_double("post_pickup_wait_s", dst.post_pickup_wait_s, 0.05, 1.50);
    dst.side_settle_wait_s = sec.read_double("side_settle_wait_s", dst.side_settle_wait_s, 0.05, 1.00);
    dst.realign_mag = sec.read_double("realign_mag", dst.realign_mag, 0.15, 0.85);
    dst.realign_dur_s = sec.read_double("realign_dur_s", dst.realign_dur_s, 0.02, 0.30);
    dst.realign_wait_s = sec.read_double("realign_wait_s", dst.realign_wait_s, 0.02, 0.50);
}

thread_local const LineRouteProfile* g_tl_line_route_profile = nullptr;
thread_local const CoastalAvoidProfile* g_tl_coastal_avoid_profile = nullptr;

} // namespace

FishingTuningProfile FishingTuningProfile::from_task_profile(const TaskProfile& profile) {
    FishingTuningProfile out{};
    out.has_data = profile.has_data();
    const TaskProfileView root = profile.root();
    if (!root.valid()) {
        return out;
    }
    out.schema_version = root.read_int("schema_version", 1, 1, 99);
    parse_pier_tuning(root.section("pier_tuning"), out.pier_tuning);
    parse_pond_tuning(root.section("pond_tuning"), out.pond_tuning);
    parse_white_line(root.section("white_line"), out.white_line);
    parse_white_line(root.section("pond_white_line"), out.pond_white_line);
    parse_bite_detect(root.section("bite_detect"), out.bite_detect);
    parse_reel(root.section("reel"), out.reel);
    parse_cast_aim(root.section("cast_aim"), out.cast_aim);
    parse_pond_nav(root.section("pond_nav"), out.pond_nav);
    parse_line_route(root.section("line_route"), out.line_route);
    parse_coastal_avoid(root.section("coastal_avoid"), out.coastal_avoid);
    return out;
}

FlowerTuningProfile FlowerTuningProfile::from_task_profile(const TaskProfile& profile) {
    FlowerTuningProfile out{};
    out.has_data = profile.has_data();
    const TaskProfileView root = profile.root();
    if (!root.valid()) {
        return out;
    }
    out.schema_version = root.read_int("schema_version", 1, 1, 99);
    parse_flower_picking(root.section("flower_picking"), out.flower_picking);
    parse_white_line(root.section("white_line"), out.white_line);
    return out;
}

std::shared_ptr<const FishingTuningProfile> load_fishing_tuning_profile(const ResourceResolver* resolver) {
    static const auto kDefault = std::make_shared<const FishingTuningProfile>();
    if (resolver == nullptr) {
        return kDefault;
    }
    static common::FingerprintCache<FishingTuningProfile> g_cache;
    const std::string fp = TaskProfile::layer_fingerprint(resolver, kFishingProfileRelPath);
    return g_cache.get_or_load(fp, [&]() {
        const TaskProfile prof = TaskProfile::load(resolver, kFishingProfileRelPath);
        return std::make_shared<FishingTuningProfile>(FishingTuningProfile::from_task_profile(prof));
    });
}

std::shared_ptr<const FlowerTuningProfile> load_flower_tuning_profile(const ResourceResolver* resolver) {
    static const auto kDefault = std::make_shared<const FlowerTuningProfile>();
    if (resolver == nullptr) {
        return kDefault;
    }
    static common::FingerprintCache<FlowerTuningProfile> g_cache;
    const std::string fp = TaskProfile::layer_fingerprint(resolver, kFlowerProfileRelPath);
    return g_cache.get_or_load(fp, [&]() {
        const TaskProfile prof = TaskProfile::load(resolver, kFlowerProfileRelPath);
        return std::make_shared<FlowerTuningProfile>(FlowerTuningProfile::from_task_profile(prof));
    });
}

CastStrategyProfile resolve_effective_cast_strategy_profile(CastStrategy strategy,
                                                            const ResourceResolver* resolver) {
    if (resolver == nullptr) {
        return resolve_cast_strategy_profile(strategy);
    }
    const auto prof = load_fishing_tuning_profile(resolver);
    return prof != nullptr ? prof->cast_aim.strategy(strategy) : resolve_cast_strategy_profile(strategy);
}

CastStrategyProfile resolve_effective_aim_cast_profile(CastStrategy strategy,
                                                       const ResourceResolver* resolver,
                                                       const PierBypassTuningConfig* explicit_pier_tuning) {
    CastStrategyProfile eff = resolve_effective_cast_strategy_profile(strategy, resolver);
    if (!eff.fast_damped_first_jump || strategy == CastStrategy::V040Adaptive) {
        return eff;
    }
    const PierBypassTuningConfig def_pier{};
    const PierBypassTuningConfig pier =
        (explicit_pier_tuning != nullptr)
            ? *explicit_pier_tuning
            : resolve_effective_pier_tuning(PierBypassTuningConfig{}, nullptr, resolver);
    auto ov_d = [](double cur, double def, double lo, double hi, double& dst) {
        if (std::abs(cur - def) > 1e-9) dst = std::clamp(cur, lo, hi);
    };
    ov_d(pier.v037_first_jump_frac, def_pier.v037_first_jump_frac, 0.50, 0.96, eff.fast_first_jump_frac);
    ov_d(pier.v037_min_solid_conf, def_pier.v037_min_solid_conf, 0.40, 0.85, eff.min_solid_conf);
    ov_d(pier.v037_occluded_max_dist_720, def_pier.v037_occluded_max_dist_720, 18.0, 140.0, eff.occluded_max_dist_720);
    if (pier.v037_require_real_fish_obs != def_pier.v037_require_real_fish_obs) {
        eff.require_real_fish_obs_for_occluded = pier.v037_require_real_fish_obs;
    }
    ov_d(pier.v037_release_max_drift_720, def_pier.v037_release_max_drift_720, 4.0, 36.0, eff.release_max_drift_720);
    ov_d(pier.v037_nudge_settle_s, def_pier.v037_nudge_settle_s, 0.04, 0.30, eff.nudge_settle_s);
    ov_d(pier.v037_release_max_dist_720, def_pier.v037_release_max_dist_720, 12.0, 60.0, eff.release_max_dist_720);
    ov_d(pier.v037_micro_sweep_step_720, def_pier.v037_micro_sweep_step_720, 6.0, 30.0, eff.micro_sweep_step_720);
    return eff;
}

void apply_white_line_tuning_profile(const WhiteLineTuningProfile& src, nav::WhiteLineNavConfig& dst) {
    if (!dst.explicit_dead_end_mode) {
        dst.dead_end_mode = src.dead_end_mode;
    }
    if (!dst.explicit_max_steps && dst.max_steps == 0) {
        dst.max_steps = src.max_steps;
    }
    dst.continuous_cruise = src.continuous_cruise;
    dst.corner_arm_min_px = src.corner_arm_min_px;
    dst.up_straight_guard_px = src.up_straight_guard_px;
    dst.dead_end_up_max_px = src.dead_end_up_max_px;
    dst.yaw_deadzone_px = src.yaw_deadzone_px;
    dst.yaw_deg_per_px = src.yaw_deg_per_px;
    dst.corner_cooldown_s = src.corner_cooldown_s;
    dst.opposite_bounce_lock_s = src.opposite_bounce_lock_s;
    dst.post_turn_exit_steps = src.post_turn_exit_steps;
    dst.straight_steer_clamp_deg = src.straight_steer_clamp_deg;
    dst.stall_cfg.min_window_s = src.stall_min_window_s;
    dst.stall_cfg.stall_confirm_s = src.stall_confirm_s;
    dst.stall_cfg.min_disp_px_720 = src.stall_min_disp_px_720;
    dst.stall_cfg.max_recovery_attempts = src.stall_max_recovery_attempts;
}

bool has_active_line_route_profile() noexcept {
    return g_tl_line_route_profile != nullptr;
}

const LineRouteProfile& active_line_route_profile() noexcept {
    static const LineRouteProfile kDefault{};
    return g_tl_line_route_profile != nullptr ? *g_tl_line_route_profile : kDefault;
}

const CoastalAvoidProfile& active_coastal_avoid_profile() noexcept {
    static const CoastalAvoidProfile kDefault{};
    return g_tl_coastal_avoid_profile != nullptr ? *g_tl_coastal_avoid_profile : kDefault;
}

ScopedLineRouteProfile::ScopedLineRouteProfile(const LineRouteProfile* profile) noexcept
    : prev_(g_tl_line_route_profile) {
    if (profile != nullptr) {
        g_tl_line_route_profile = profile;
    }
}

ScopedLineRouteProfile::ScopedLineRouteProfile(const ResourceResolver* resolver)
    : owned_(resolver != nullptr ? load_fishing_tuning_profile(resolver) : nullptr),
      prev_(g_tl_line_route_profile) {
    if (owned_ != nullptr) {
        g_tl_line_route_profile = &owned_->line_route;
    }
}

ScopedLineRouteProfile::~ScopedLineRouteProfile() noexcept {
    g_tl_line_route_profile = prev_;
}

void ScopedLineRouteProfile::refresh(const ResourceResolver* resolver) {
    owned_ = (resolver != nullptr) ? load_fishing_tuning_profile(resolver) : nullptr;
    g_tl_line_route_profile = (owned_ != nullptr) ? &owned_->line_route : prev_;
}

ScopedCoastalAvoidProfile::ScopedCoastalAvoidProfile(const CoastalAvoidProfile* profile) noexcept
    : prev_(g_tl_coastal_avoid_profile) {
    if (profile != nullptr) {
        g_tl_coastal_avoid_profile = profile;
    }
}

ScopedCoastalAvoidProfile::ScopedCoastalAvoidProfile(const ResourceResolver* resolver)
    : owned_(resolver != nullptr ? load_fishing_tuning_profile(resolver) : nullptr),
      prev_(g_tl_coastal_avoid_profile) {
    if (owned_ != nullptr) {
        g_tl_coastal_avoid_profile = &owned_->coastal_avoid;
    }
}

ScopedCoastalAvoidProfile::~ScopedCoastalAvoidProfile() noexcept {
    g_tl_coastal_avoid_profile = prev_;
}

void ScopedCoastalAvoidProfile::refresh(const ResourceResolver* resolver) {
    owned_ = (resolver != nullptr) ? load_fishing_tuning_profile(resolver) : nullptr;
    g_tl_coastal_avoid_profile = (owned_ != nullptr) ? &owned_->coastal_avoid : prev_;
}

} // namespace petit
