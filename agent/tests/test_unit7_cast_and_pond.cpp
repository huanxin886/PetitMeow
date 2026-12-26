#include <cmath>
#include <iostream>
#include <limits>
#include <string>

#include "petit/cast_adaptive_v2.hpp"
#include "petit/cast_strategy.hpp"
#include "petit/pond.hpp"
#include "petit/tasks_v2.hpp"
#include "../src/tasks/fishing/pond_water_edge.hpp"
#include "../src/tasks/fishing/core/fishing_metrics.hpp"

namespace {

int g_failed = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failed;
    }
}

void test_pr884_adaptive_flick_calibration_and_motion_lead() {
    petit::AdaptiveFlickCalibrationStore store;
    const petit::AdaptiveFlickCalibKey pond720{"pond", 1280, 720};
    const petit::AdaptiveFlickCalibKey coast1080{"coastal", 1920, 1080};

    check(store.observe_x(pond720, 1.80), "observe_x sample 1");
    check(store.observe_x(pond720, 1.90), "observe_x sample 2");
    check(!store.observe_x(pond720, 6.50), "outlier sample rejected (>2.2x)");
    check(store.observe_y(pond720, 1.25), "observe_y sample 1");
    check(store.observe_x(coast1080, 2.20), "coast1080 isolated");

    const auto snap = store.get(pond720);
    check(snap.calibrated_x && !snap.calibrated_y, "independent axis calibration");
    check(std::abs(snap.kx - 1.85) < 1e-6, "median kx = 1.85");
    check(std::abs(snap.ky - 1.25) < 1e-6, "ky = 1.25");

    store.reset_scene("pond");
    const auto after_reset = store.get(pond720);
    check(!after_reset.calibrated_x && after_reset.samples_x == 0, "pond reset cleared");
    const auto coast_snap = store.get(coast1080);
    check(coast_snap.samples_x == 1, "coastal scene untouched by pond reset");

    // Camera pan compensation
    const auto pan_bg = petit::compensate_camera_pan(30.0, 20.0, 10.0, 5.0, true, 99.0, 99.0, true);
    check(pan_bg.used_background_flow && std::abs(pan_bg.net_dx_720 - 20.0) < 1e-6, "bg flow priority");
    const auto pan_fish = petit::compensate_camera_pan(30.0, 20.0, 10.0, 5.0, false, 18.0, 12.0, true);
    check(pan_fish.used_fish_relative && std::abs(pan_fish.net_dx_720 - 18.0) < 1e-6, "fish relative fallback");

    // Near-shore inward offset: water on right half of 1280x720
    petit::Image water(320, 180, petit::PixelFormat::Gray8, 0);
    for (int y = 0; y < 180; ++y) {
        for (int x = 160; x < 320; ++x) {
            water.row(y)[x] = 255;
        }
    }
    const petit::Point shifted = petit::compute_near_shore_inward_offset(
        water.view(), petit::Size{1280, 720}, petit::Point{642, 360}, 1.0);
    check(shifted.x > 642, "near-shore fish shifted inward toward water");

    // Motion lead tracker
    petit::AdaptiveMotionLeadTracker ml;
    check(ml.observe(0.0, 500.0, 300.0), "ml obs 0");
    check(ml.observe(0.2, 512.0, 300.0), "ml obs 1");
    check(ml.observe(0.4, 524.0, 300.0), "ml obs 2");
    const auto disabled = ml.predict(false, false, false, false, 0.15);
    check(!disabled.applied && disabled.skip_reason == "disabled", "motion_lead off by default");
    const auto locked = ml.predict(true, true, false, false, 0.15);
    check(!locked.applied && locked.skip_reason == "solid_line_locked", "paused on solid line");
    const auto applied = ml.predict(true, false, false, false, 0.15);
    check(applied.applied && applied.lead_x_720 > 5.0 && applied.lead_x_720 <= petit::kCastLeadMaxPx720,
          "motion_lead applied on sustained straight swim");
    check(ml.continue_after_recheck_miss(0.6, 536.0, 300.0), "recheck miss continues track");
}

void test_pr887_pr937_reach_ellipse_speed_tiers_and_40px_gate() {
    const auto pond_ellipse = petit::ReticleReachEllipse::default_pond_720();
    check(pond_ellipse.valid_endpoint_count() == 8, "default pond has 8 endpoints");
    check(pond_ellipse.using_ellipse_fit(), "8 endpoints uses ellipse fit");
    check(std::abs(pond_ellipse.anchor_x() - 804.0) < 1e-6 && std::abs(pond_ellipse.anchor_y() - 537.0) < 1e-6,
          "default pond anchor (804, 537)");
    check(pond_ellipse.is_reachable(850.0, 460.0), "interior point reachable");
    check(!pond_ellipse.is_reachable(100.0, 100.0), "far point unreachable");

    // Fallback when < 5 endpoints
    petit::ReticleReachEllipse partial;
    partial.set_anchor(640.0, 360.0);
    partial.set_endpoint(0, 900.0, 360.0);
    partial.set_endpoint(2, 640.0, 140.0);
    check(!partial.using_ellipse_fit(), "<5 endpoints falls back to sector");

    // Speed tiers
    petit::DirectionSpeedTiers tiers;
    check(std::abs(tiers.direct_limit(3) - 20.4809) < 1e-4, "NW direct tier default 20.4809");
    check(std::abs(tiers.direct_limit(0) - 38.0) < 1e-4, "E direct tier default 38.0");
    check(tiers.classify(0, 30.0, true) == petit::ReticleSpeedTier::Direct, "direct tier");
    check(tiers.classify(0, 60.0, true) == petit::ReticleSpeedTier::Predict, "predict tier");
    check(tiers.classify(0, 60.0, false) == petit::ReticleSpeedTier::FollowWait, "no lead -> follow wait");
    check(tiers.classify(0, 120.0, true) == petit::ReticleSpeedTier::FollowWait, "above predict -> follow wait");

    // Tighten on escape, ignore empty/cancelled
    const double before = tiers.direct_limit(0);
    tiers.record_outcome(0, petit::ReticleSpeedTier::Direct, 35.0, petit::ReticleCastOutcome::EmptyOrCancelled);
    check(std::abs(tiers.direct_limit(0) - before) < 1e-6, "empty cast ignored");
    tiers.record_outcome(0, petit::ReticleSpeedTier::Direct, 30.0, petit::ReticleCastOutcome::Escaped);
    check(tiers.direct_limit(0) < 30.0, "escaped tightens direct limit below fail speed");

    // #937 40px safety gate + capped recenter
    petit::ReleaseSafetyGateInput g_ge40{};
    g_ge40.has_fish = true;
    g_ge40.offset_720 = 42.0;
    g_ge40.clamped_at_edge = true;
    g_ge40.in_direct_or_predict_tier = true;
    g_ge40.tracked_target = true;
    g_ge40.recenter_count = 0;
    const auto d_ge40_first = petit::evaluate_release_safety_gate(g_ge40);
    check(d_ge40_first.action == petit::ReleaseSafetyAction::Recenter, ">=40px never releases directly");
    g_ge40.recenter_count = 1;  // tracked max = 1
    const auto d_ge40_capped = petit::evaluate_release_safety_gate(g_ge40);
    check(d_ge40_capped.action == petit::ReleaseSafetyAction::ContinueAimOrCancel,
          ">=40px capped blocks release");

    petit::ReleaseSafetyGateInput g_lt40{};
    g_lt40.has_fish = true;
    g_lt40.offset_720 = 28.0;
    g_lt40.clamped_at_edge = true;
    const auto d_clamped_ok = petit::evaluate_release_safety_gate(g_lt40);
    check(d_clamped_ok.action == petit::ReleaseSafetyAction::ReleaseDirect,
          "<40px clamped allows fast release");

    petit::ReleaseSafetyGateInput g_untracked{};
    g_untracked.has_fish = true;
    g_untracked.offset_720 = 30.0;
    g_untracked.tracked_target = false;
    g_untracked.recenter_count = 1;
    const auto d_untracked = petit::evaluate_release_safety_gate(g_untracked);
    check(d_untracked.max_recenter_allowed == 2 && d_untracked.action == petit::ReleaseSafetyAction::Recenter,
          "untracked allows up to 2 recenters");

    petit::ReleaseSafetyGateInput g_nofish{};
    g_nofish.has_fish = false;
    g_nofish.solid_line_stable = true;
    const auto d_nofish = petit::evaluate_release_safety_gate(g_nofish);
    check(d_nofish.action == petit::ReleaseSafetyAction::ReleaseDirect,
          "solid line no-fish exception releases");
}

void test_pr896_pr905_pr983_pr793() {
    // #905 strategy parsing + patrol_source white_line_legacy
    petit::CastStrategy st = petit::CastStrategy::V034Classic;
    check(petit::try_parse_cast_strategy("adaptive_flick", st, false) && st == petit::CastStrategy::AdaptiveFlick,
          "parse adaptive_flick");
    check(petit::try_parse_cast_strategy("independent_reticle", st, false) &&
              st == petit::CastStrategy::IndependentReticle,
          "parse independent_reticle");
    check(petit::normalize_pond_patrol_source("white_line_legacy") == "white_line_legacy",
          "normalize white_line_legacy");

    // #896 constants & corridor/legacy split
    check(std::abs(petit::kAdaptiveVerifyRadius720 - 85.0) < 1e-6, "adaptive verify radius 85px");
    check(std::abs(petit::kAdaptiveCenterMinOffset720 - 17.0) < 1e-6, "adaptive center min offset 17px");
    check(std::abs(petit::kAdaptiveCenterMaxStepPx720 - 52.0) < 1e-6, "adaptive center max step 52px");

    const auto modern_strafe = petit::plan_white_line_corridor_step(10.0, 22.0, false, false);
    check(modern_strafe.use_lateral_strafe && modern_strafe.pivot_unlock_deg == 20.0,
          "modern white_line decouples lateral strafe & 20deg unlock");
    const auto legacy_strafe = petit::plan_white_line_corridor_step(10.0, 22.0, false, true);
    check(!legacy_strafe.use_lateral_strafe && legacy_strafe.pivot_unlock_deg == 38.0,
          "white_line_legacy skips strafe & uses 38deg unlock");
    const auto modern_90 = petit::plan_white_line_corridor_step(85.0, 0.0, true, false);
    check(modern_90.use_single_step_90_turn && modern_90.turn_sign > 0.0, "90deg single-step turn");

    // #983 OCR gating & graded recenter thresholds
    check(petit::should_skip_confirm_stamina_ocr(true, true, false, true, false),
          "skip confirm OCR when food_vision ready & healthy");
    check(!petit::should_skip_confirm_stamina_ocr(true, true, true, true, true),
          "center toast pill vetoes skip");
    check(!petit::should_skip_confirm_stamina_ocr(false, true, false, true, true),
          "unready food_vision vetoes skip");
    check(!petit::should_run_aim_stamina_ocr(petit::CastStrategy::FlickCast, true, true, true, false, true, 2, 0, 1.0),
          "flick_cast skips OCR after reticle_ever_seen");
    check(!petit::should_run_aim_stamina_ocr(petit::CastStrategy::V040Adaptive, true, true, true, false, true, 2, 0, 1.0),
          "v040_adaptive skips OCR after reticle_ever_seen when food_vision healthy");
    check(!petit::should_run_aim_stamina_ocr(petit::CastStrategy::V040Adaptive, false, true, true, false, true, 2, 0, 1.0),
          "v040_adaptive skips frame1-2 fade-in OCR when food_vision healthy");
    check(petit::should_run_aim_stamina_ocr(petit::CastStrategy::V040Adaptive, false, true, true, false, true, 3, 0, 1.0),
          "v040_adaptive still runs fallback OCR when reticle missing for >=3 frames");
    check(petit::should_run_aim_stamina_ocr(petit::CastStrategy::V040Adaptive, true, true, true, true, true, 0, 0, 1.0),
          "v040_adaptive always runs OCR immediately on center toast pill");
    check(!petit::should_trigger_aim_toast_pill_ocr(true, true, false, 0, true),
          "frame-1 reticle fade-in (None, none_streak=0) suppresses false toast pill OCR when stamina healthy");
    check(petit::should_trigger_aim_toast_pill_ocr(true, true, false, 1, true),
          "frame-2 missing reticle (None, none_streak>=1) allows toast pill OCR for reject toast");
    check(petit::should_trigger_aim_toast_pill_ocr(true, false, true, 0, true),
          "red reticle always allows toast pill OCR");
    check(petit::should_trigger_aim_toast_pill_ocr(true, false, false, 0, false),
          "unhealthy stamina always allows toast pill OCR even when reticle visible");
    check(!petit::should_trigger_aim_toast_pill_ocr(true, false, false, 0, true),
          "visible Hit/Miss reticle with healthy stamina suppresses false toast pill OCR");
    check(!petit::should_trigger_aim_toast_pill_ocr(false, true, true, 5, false),
          "absent toast pill never triggers pill OCR");
    check(petit::should_run_aim_stamina_ocr(petit::CastStrategy::V037FastPrecise, true, true, true, false, false, 1, 0, 1.0),
          "v037 runs OCR when stamina unhealthy");
    check(petit::should_run_aim_stamina_ocr(petit::CastStrategy::CenterRecheck, true, true, true, false, true, 2, 0, 1.0),
          "non-flick keeps OCR check");
    // Wave 10 / Shared 4.0 aim toast-pill Frame-1 fade-in guard
    check(!petit::should_trigger_aim_toast_pill_ocr(false, false, false, false, false, 5),
          "no toast pill never triggers pill OCR");
    check(!petit::should_trigger_aim_toast_pill_ocr(true, true, false, true, true, 0),
          "visible healthy reticle suppresses white-ring toast pill false positive");
    check(!petit::should_trigger_aim_toast_pill_ocr(true, false, false, true, false, 0),
          "frame-1 fade-in with healthy stamina suppresses splash toast pill false positive");
    check(!petit::should_trigger_aim_toast_pill_ocr(true, false, false, true, false, 1),
          "frame-2 fade-in with healthy stamina suppresses splash toast pill false positive");
    check(petit::should_trigger_aim_toast_pill_ocr(true, false, false, true, false, 2),
          "missing reticle for >=2 prior frames allows toast pill OCR fallback");
    check(petit::should_trigger_aim_toast_pill_ocr(true, false, false, true, true, 0),
          "sudden reticle loss after seen allows toast pill OCR immediately");
    check(petit::should_trigger_aim_toast_pill_ocr(true, false, true, true, true, 0),
          "red reticle always allows toast pill OCR");
    check(petit::should_trigger_aim_toast_pill_ocr(true, true, false, false, true, 0),
          "unhealthy stamina always allows toast pill OCR");
    check(std::abs(petit::resolve_recenter_min_offset_720(petit::CastStrategy::FlickCast, 0) - 23.0) < 1e-6,
          "flick_cast 1st recenter 23px");
    check(std::abs(petit::resolve_recenter_min_offset_720(petit::CastStrategy::FlickCast, 1) - 25.0) < 1e-6,
          "flick_cast 2nd recenter 25px");

    // #793 7-grid trial cast & crop-recheck coordinate remap
    petit::PondTrialCastController trial;
    const petit::Point p0 = trial.next_trial_target(petit::Point{640, 420}, petit::Size{1280, 720}, 1.0);
    const petit::Point p3 = [&]() {
        (void)trial.next_trial_target(petit::Point{640, 420}, petit::Size{1280, 720}, 1.0);
        (void)trial.next_trial_target(petit::Point{640, 420}, petit::Size{1280, 720}, 1.0);
        return trial.next_trial_target(petit::Point{640, 420}, petit::Size{1280, 720}, 1.0);
    }();
    check(p0.x < 640 && p3.x == 640, "7-grid trial cast sweeps left to center");
    const petit::Point remapped = petit::PondTrialCastController::remap_crop_recheck_point(
        petit::Rect{200, 150, 300, 200}, petit::Point{45, 60}, petit::Size{1280, 720});
    check(remapped.x == 245 && remapped.y == 210, "crop-recheck remaps ROI coords to full frame");

    // Config JSON parsing for trial_cast_mode & motion_lead
    const auto pcfg = petit::PondFishingConfig::from_json(
        R"({"patrol_source":"white_line_legacy","trial_cast_mode":true})");
    check(pcfg.error.empty() && pcfg.patrol_source == "white_line_legacy" && pcfg.trial_cast_mode,
          "PondFishingConfig parses white_line_legacy + trial_cast_mode");
    const auto vpat = petit::parse_and_validate_patrol_fishing_config(
        R"({"cast_strategy":"adaptive_flick","motion_lead":true,"auto_calibrate_reticle":false,"reticle_motion_lead":false})");
    check(vpat.ok && vpat.config.cast_strategy == petit::CastStrategy::AdaptiveFlick &&
              vpat.config.motion_lead && !vpat.config.auto_calibrate_reticle && !vpat.config.reticle_motion_lead,
          "PatrolFishingConfig parses adaptive_flick + motion_lead flags");
}

void test_audit_hardening_and_outer_corner_grab() {
    // Wire-name distinction: canonical cast_strategy_to_string() parity (V040Adaptive vs AdaptiveFlick)
    check(petit::detail::cast_strategy_wire_name(petit::CastStrategy::V040Adaptive) == "v040_adaptive",
          "V040Adaptive wire name is canonical v040_adaptive");
    check(petit::detail::cast_strategy_wire_name(petit::CastStrategy::AdaptiveFlick) == "adaptive_flick",
          "AdaptiveFlick wire name is canonical adaptive_flick");
    check(petit::detail::cast_strategy_wire_name(petit::CastStrategy::V037FastPrecise) == "v037_fast_precise",
          "V037FastPrecise wire name is canonical v037_fast_precise");
    check(petit::detail::cast_strategy_wire_name(petit::CastStrategy::IndependentReticle) == "independent_reticle",
          "IndependentReticle wire name is independent_reticle");

    // Profile consistency for AdaptiveFlick / IndependentReticle
    const auto af_prof = petit::resolve_cast_strategy_profile(petit::CastStrategy::AdaptiveFlick);
    check(std::abs(af_prof.solid_nudge_frac - petit::kAdaptiveCenterMaxFrac) < 1e-6,
          "AdaptiveFlick profile uses kAdaptiveCenterMaxFrac");
    check(std::abs(af_prof.solid_nudge_sleep_s - petit::kAdaptiveCenterNudgeSleepS) < 1e-6,
          "AdaptiveFlick profile uses kAdaptiveCenterNudgeSleepS");

    // Cold-start outlier recovery after 3 consecutive valid-range rejects + fallback upper bound
    petit::AdaptiveFlickCalibrationStore store;
    const petit::AdaptiveFlickCalibKey key{"pond", 1280, 720};
    const auto clamped_fb = store.get(key, 99.0, -5.0);
    check(std::abs(clamped_fb.kx - 1.72) < 1e-6 && std::abs(clamped_fb.ky - 1.72) < 1e-6,
          "fallback gains out of [kMinGain, kMaxGain] fall back to 1.72");
    check(store.observe_x(key, 0.80) && store.observe_x(key, 0.85), "seed low baseline");
    check(!store.observe_x(key, 2.50), "1st high sample rejected");
    check(!store.observe_x(key, 2.55), "2nd high sample rejected");
    check(store.observe_x(key, 2.60), "3rd consecutive valid sample resets cold-start lock-in");
    check(std::abs(store.get(key).kx - 2.60) < 1e-6, "recovered baseline adopted");

    // Near-shore offset with max_shift_720 < 4.0 and NaN guard
    petit::Image water(128, 72, 1);
    for (int y = 0; y < 72; ++y) {
        for (int x = 0; x < 128; ++x) {
            water.ptr(x, y)[0] = (x >= 64) ? 255 : 0;
        }
    }
    const petit::Point near_shore{640, 360};
    const petit::Point shifted_small =
        petit::compute_near_shore_inward_offset(water.view(), petit::Size{1280, 720}, near_shore, 1.0, 2.0);
    check(shifted_small.x >= near_shore.x && shifted_small.x <= near_shore.x + 2,
          "max_shift_720 < 4.0 clamps safely without UB");
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const petit::Point shifted_nan =
        petit::compute_near_shore_inward_offset(water.view(), petit::Size{1280, 720}, near_shore, nan, 18.0);
    check(shifted_nan.x == near_shore.x && shifted_nan.y == near_shore.y, "NaN scale returns original point");

    // NaN/Inf guards on sector, OCR gate, and ellipse clear_endpoints
    check(petit::reticle_direction_sector_8(nan, 10.0) == 0, "NaN sector returns 0");
    check(!petit::should_run_aim_stamina_ocr(petit::CastStrategy::CenterRecheck, false, true, true, true, false, 3, 5, nan),
          "NaN dt_since_last_ocr_s returns false");
    auto ell = petit::ReticleReachEllipse::default_pond_720();
    ell.clear_endpoints();
    check(!ell.using_ellipse_fit() && std::abs(ell.radius_x() - 300.0) < 1e-6 && std::abs(ell.radius_y() - 300.0) < 1e-6,
          "clear_endpoints resets rx/ry to fallback 300");

    // #896 should_grab_outer_corner_fish
    const petit::Point feet{640, 420};
    const petit::Point outer_left_fish{520, 260};
    check(petit::should_grab_outer_corner_fish(+80.0, feet, outer_left_fish, petit::ImageView{}, petit::Size{1280, 720}, 1.0, false),
          "outer-left fish grabbed on sharp right turn");
    check(!petit::should_grab_outer_corner_fish(+80.0, feet, outer_left_fish, petit::ImageView{}, petit::Size{1280, 720}, 1.0, true),
          "white_line_legacy disables outer-corner grab");
    check(!petit::should_grab_outer_corner_fish(+20.0, feet, outer_left_fish, petit::ImageView{}, petit::Size{1280, 720}, 1.0, false),
          "small bearing does not trigger outer-corner grab");
}

void test_pr1053_timeout_guards_and_inner_radius() {
    // 1. resolve_aim_window_default_s: 10s for IndependentReticle, 4.5s for all others
    check(std::abs(petit::resolve_aim_window_default_s(petit::CastStrategy::IndependentReticle) - 10.0) < 1e-6,
          "#1053 IndependentReticle aim window defaults to 10.0s");
    check(std::abs(petit::resolve_aim_window_default_s(petit::CastStrategy::FlickCast) - 4.5) < 1e-6,
          "#1053 FlickCast aim window remains 4.5s");
    check(std::abs(petit::resolve_aim_window_default_s(petit::CastStrategy::AdaptiveFlick) - 4.5) < 1e-6,
          "#1053 AdaptiveFlick aim window remains 4.5s");
    check(std::abs(petit::resolve_aim_window_default_s(petit::CastStrategy::CenterRecheck) - 4.5) < 1e-6,
          "#1053 CenterRecheck aim window remains 4.5s");
    check(std::abs(petit::resolve_aim_window_default_s(petit::CastStrategy::V040Adaptive) - 4.5) < 1e-6,
          "#1053 V040Adaptive aim window remains 4.5s");

    // 2. resolve_inland_bite_timeout_s: clamp [8, 40], cap at 10s ONLY for IndependentReticle
    check(std::abs(petit::resolve_inland_bite_timeout_s(20.0, petit::CastStrategy::IndependentReticle) - 10.0) < 1e-6,
          "#1053 IndependentReticle caps bite timeout at 10.0s");
    check(std::abs(petit::resolve_inland_bite_timeout_s(9.0, petit::CastStrategy::IndependentReticle) - 9.0) < 1e-6,
          "#1053 IndependentReticle preserves 9.0s below cap");
    check(std::abs(petit::resolve_inland_bite_timeout_s(4.0, petit::CastStrategy::IndependentReticle) - 8.0) < 1e-6,
          "#1053 IndependentReticle floors bite timeout at 8.0s");
    check(std::abs(petit::resolve_inland_bite_timeout_s(20.0, petit::CastStrategy::FlickCast) - 20.0) < 1e-6,
          "#1053 FlickCast preserves 20.0s bite timeout");
    check(std::abs(petit::resolve_inland_bite_timeout_s(60.0, petit::CastStrategy::CenterRecheck) - 40.0) < 1e-6,
          "#1053 CenterRecheck clamps bite timeout to 40.0s");

    // 3. LeadProbeBudgetGuard: deadline, step budget, frame budget
    const auto guard = petit::LeadProbeBudgetGuard::create(100.0, 2.0, 0.12, 5, 10);
    const auto d_ok = guard.check(3, 7, 101.0);
    check(d_ok.allowed && d_ok.stop_reason.empty(),
          "#1053 LeadProbeBudgetGuard allows within budget");
    const auto d_deadline = guard.check(1, 1, 102.0);
    check(!d_deadline.allowed && d_deadline.stop_reason == "deadline_exceeded",
          "#1053 LeadProbeBudgetGuard stops on deadline_exceeded");
    const auto d_steps = guard.check(5, 1, 100.5);
    check(!d_steps.allowed && d_steps.stop_reason == "step_budget_exhausted",
          "#1053 LeadProbeBudgetGuard stops on step_budget_exhausted");
    const auto d_frames = guard.check(1, 10, 100.5);
    check(!d_frames.allowed && d_frames.stop_reason == "frame_budget_exhausted",
          "#1053 LeadProbeBudgetGuard stops on frame_budget_exhausted");

    // 4. ReticleReachEllipse inner_radius self-consistency (#1053 25104 measured fan)
    petit::ReticleReachEllipse ell;
    ell.set_anchor(628.0, 246.0);
    ell.set_player_center(640.0, 420.0);
    const std::array<std::pair<double, double>, 8> fan_25104{{
        {750.0, 250.0},
        {760.0, 140.0},
        {628.0, 110.0},
        {500.0, 145.0},
        {410.0, 215.0},
        {510.0, 285.0},
        {636.0, 315.0}, // down: closer to player (640,420) than anchor (628,246)
        {860.0, 210.0},
    }};
    for (int i = 0; i < 8; ++i) {
        ell.set_endpoint(i, fan_25104[i].first, fan_25104[i].second);
    }
    const double expected_inner = std::hypot(636.0 - 640.0, 315.0 - 420.0);
    check(std::abs(ell.inner_radius() - expected_inner) < 1e-6,
          "#1053 inner_radius matches closest measured endpoint to player");
    check(ell.is_reachable(628.0, 246.0), "#1053 anchor itself remains reachable");
    check(ell.is_reachable(636.0, 315.0), "#1053 closest down endpoint remains reachable (not clipped by inner hole)");
    for (const auto& ep : fan_25104) {
        const double d_player = std::hypot(ep.first - 640.0, ep.second - 420.0);
        check(d_player + 1e-6 >= ell.inner_radius(), "#1053 inner_radius never exceeds any measured endpoint");
    }
    check(!ell.is_reachable(640.0, 420.0), "#1053 player center inside inner hole is unreachable");
    check(!ell.is_reachable(640.0, 380.0), "#1053 point strictly inside inner hole is unreachable");
}

} // namespace

int main() {
    test_pr884_adaptive_flick_calibration_and_motion_lead();
    test_pr887_pr937_reach_ellipse_speed_tiers_and_40px_gate();
    test_pr896_pr905_pr983_pr793();
    test_audit_hardening_and_outer_corner_grab();
    test_pr1053_timeout_guards_and_inner_radius();
    if (g_failed == 0) {
        std::cout << "test_unit7_cast_and_pond PASSED\n";
        return 0;
    }
    std::cerr << "test_unit7_cast_and_pond FAILED (" << g_failed << " failures)\n";
    return 1;
}
