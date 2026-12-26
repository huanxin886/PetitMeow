#include "test_framework.hpp"

#include <cmath>
#include <filesystem>
#include <numeric>
#include <vector>

#include "petit/coastal/coastal_contour_tracker.hpp"
#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/coastal/coastal_obstacle_avoidance.hpp"
#include "petit/coastal/mobile_cast_controller.hpp"
#include "petit/coastal/smooth_turn_servo.hpp"
#include "petit/coastal/tongs_catch_detector.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/ort_session.hpp"
#include "petit/tasks_v2.hpp"

namespace {

using namespace petit;
using namespace petit::coastal;

void composite_bgra_onto_bgr(Image& canvas_bgr, const Image& icon_bgra, int dst_x, int dst_y) {
    for (int y = 0; y < icon_bgra.height(); ++y) {
        const int cy = dst_y + y;
        if (cy < 0 || cy >= canvas_bgr.height()) {
            continue;
        }
        const std::uint8_t* src_row = icon_bgra.row(y);
        std::uint8_t* dst_row = canvas_bgr.row(cy);
        for (int x = 0; x < icon_bgra.width(); ++x) {
            const int cx = dst_x + x;
            if (cx < 0 || cx >= canvas_bgr.width()) {
                continue;
            }
            const std::uint8_t* sp = src_row + static_cast<std::size_t>(x) * 4u;
            std::uint8_t* dp = dst_row + static_cast<std::size_t>(cx) * 3u;
            const double a = static_cast<double>(sp[3]) / 255.0;
            dp[0] = static_cast<std::uint8_t>(std::lround(sp[0] * a + dp[0] * (1.0 - a)));
            dp[1] = static_cast<std::uint8_t>(std::lround(sp[1] * a + dp[1] * (1.0 - a)));
            dp[2] = static_cast<std::uint8_t>(std::lround(sp[2] * a + dp[2] * (1.0 - a)));
        }
    }
}

Image make_synthetic_yellow_teardrop_icon(bool tongs_pattern) {
    Image icon(48, 50, PixelFormat::BGRA32, 0);
    for (int y = 0; y < 50; ++y) {
        for (int x = 0; x < 48; ++x) {
            const double dx = (static_cast<double>(x) - 23.5) / 18.0;
            const double dy = (static_cast<double>(y) - 24.5) / 19.0;
            if (dx * dx + dy * dy > 1.0) {
                continue;
            }
            // Bright yellow teardrop body matching HSV H~24, S~210, V~245 -> BGR(42, 205, 248).
            icon.set_bgra(x, y, 42, 205, 248, 255);
            if (tongs_pattern) {
                // Dark V-shaped pincer silhouette inside teardrop.
                if (y >= 14 && y <= 36 && (std::abs((x - 16) - (y - 14) / 3) <= 2 ||
                                           std::abs((31 - x) - (y - 14) / 3) <= 2)) {
                    icon.set_bgra(x, y, 35, 55, 75, 255);
                }
            } else {
                // Bug-net circular hoop + diagonal handle silhouette.
                const double hx = static_cast<double>(x) - 26.0;
                const double hy = static_cast<double>(y) - 20.0;
                const double r = std::hypot(hx, hy);
                if ((r >= 6.5 && r <= 9.5) || (x >= 13 && x <= 21 && std::abs((x - 13) + (y - 35)) <= 2)) {
                    icon.set_bgra(x, y, 30, 50, 70, 255);
                }
            }
        }
    }
    return icon;
}

} // namespace

PETIT_TEST(v9_tongs_catch_detector_synthetic_and_repo_templates) {
    TongsCatchDetector detector;
    const Image tongs_tpl = make_synthetic_yellow_teardrop_icon(/*tongs_pattern=*/true);
    const Image bug_tpl = make_synthetic_yellow_teardrop_icon(/*tongs_pattern=*/false);
    detector.set_tongs_template(tongs_tpl);
    detector.set_bug_net_template(bug_tpl);
    EXPECT_TRUE(detector.tongs_ready());
    EXPECT_TRUE(detector.bug_net_ready());

    // Wet sand background frame (1280x720) with tongs prompt near character center.
    Image frame(1280, 720, PixelFormat::BGR24, 0);
    frame.fill_bgr(118, 138, 152);
    composite_bgra_onto_bgr(frame, tongs_tpl, 610, 280);

    CoordMapper mapper_720(1280, 720);
    const std::vector<Rect> cands = TongsCatchDetector::extract_yellow_candidates(frame.view(), &mapper_720);
    EXPECT_EQ(static_cast<int>(cands.size()), 1);

    const auto tongs_hit = detector.detect_tongs(frame.view(), &mapper_720, &cands);
    const auto bug_hit = detector.detect_bug_net(frame.view(), &mapper_720, &cands);
    EXPECT_TRUE(tongs_hit.has_value());
    EXPECT_FALSE(bug_hit.has_value());
    EXPECT_TRUE(tongs_hit->score >= 0.92);
    EXPECT_NEAR(tongs_hit->center.x, 634.0, 4.0);
    EXPECT_NEAR(tongs_hit->center.y, 305.0, 4.0);

    // 20:9 mobile safe-area viewport (2400x1080 with 240px left/right pillarbox -> 1920x1080 1.5x viewport).
    Image frame_1080(2400, 1080, PixelFormat::BGR24, 0);
    frame_1080.fill_bgr(110, 132, 146);
    const Image bug_15x = resize(bug_tpl.view(), 72, 75, InterpMode::Bicubic);
    composite_bgra_onto_bgr(frame_1080, bug_15x, 1260, 430);
    CoordMapper mapper_20_9(2400, 1080, Insets{240, 0, 240, 0});

    const auto bug_1080_hit = detector.detect_bug_net(frame_1080.view(), &mapper_20_9);
    const auto tongs_1080_hit = detector.detect_tongs(frame_1080.view(), &mapper_20_9);
    EXPECT_TRUE(bug_1080_hit.has_value());
    EXPECT_FALSE(tongs_1080_hit.has_value());

#ifdef PETIT_REPO_RESOURCE_DIR
    const std::filesystem::path repo_res(PETIT_REPO_RESOURCE_DIR);
    if (std::filesystem::is_directory(repo_res)) {
        ResourceResolver resolver(repo_res, repo_res / "__nonexistent_overrides__");
        TongsCatchDetector real_det;
        const auto loaded = real_det.load_from_resolver(resolver);
        EXPECT_TRUE(loaded.ok());
        EXPECT_TRUE(real_det.tongs_ready());
    }
#endif
}

PETIT_TEST(v9_coastal_contour_tracker_hud_mask_and_sprint_hysteresis) {
    // Bottom-left virtual joystick noise must be masked out before ocean contour planning.
    // Right-side shoreline at x_small=182 (x_720=728) places the 55px contour lane at x_720=673
    // (bearing ~11.3 deg <= 12 deg, ahead_corridor ~0.06 < 0.18) for clean straight-shore patrol.
    Image noisy_mask(320, 180, PixelFormat::Gray8, 0);
    for (int y = 0; y < 180; ++y) {
        for (int x = 182; x < 320; ++x) {
            noisy_mask.row(y)[x] = 255;
        }
    }
    for (int y = 135; y < 178; ++y) {
        for (int x = 8; x < 70; ++x) {
            noisy_mask.row(y)[x] = 255; // Bottom-left joystick artifact
        }
    }
    CoordMapper mapper(1280, 720);
    const Image cleaned = CoastalContourTracker::apply_mobile_hud_mask(noisy_mask.view(), &mapper);
    EXPECT_EQ(static_cast<int>(cleaned.row(160)[30]), 0);
    EXPECT_EQ(static_cast<int>(cleaned.row(90)[280]), 255);

    CoastalContourTracker tracker;
    CoastalPatrolContext ctx{};
    ctx.walking = true;

    CoastalPatrolDecision dec{};
    for (int tick = 1; tick <= 5; ++tick) {
        dec = tracker.step_from_masks(cleaned.view(), {}, ctx);
        EXPECT_FALSE(dec.ocean_lost);
        EXPECT_EQ(dec.ocean_side, OceanSide::Right);
        EXPECT_FALSE(dec.need_pivot);
        if (tick < 5) {
            EXPECT_FALSE(dec.sprinting);
            EXPECT_NEAR(dec.joystick_magnitude, 96.0 / VirtualJoystick::kDefaultRadius720, 1e-4);
        } else {
            EXPECT_TRUE(dec.sprinting);
            EXPECT_NEAR(dec.joystick_magnitude, 1.0, 1e-4);
        }
    }

    // Immediate sprint brake to inner walk ring when a fish shadow or pier appears.
    CoastalPatrolContext fish_ctx = ctx;
    fish_ctx.has_fish_candidate = true;
    const CoastalPatrolDecision braked = tracker.step_from_masks(cleaned.view(), {}, fish_ctx);
    EXPECT_FALSE(braked.sprinting);
    EXPECT_NEAR(braked.joystick_magnitude, 96.0 / VirtualJoystick::kDefaultRadius720, 1e-4);

    // Far-away shoreline (x_small=255 -> x_720=1020, bearing > 55 deg) triggers seaward pivot (mag=0).
    Image far_ocean(320, 180, PixelFormat::Gray8, 0);
    for (int y = 0; y < 180; ++y) {
        for (int x = 255; x < 320; ++x) {
            far_ocean.row(y)[x] = 255;
        }
    }
    const Image cleaned_far = CoastalContourTracker::apply_mobile_hud_mask(far_ocean.view(), &mapper);
    tracker.reset(OceanSide::Right);
    const CoastalPatrolDecision pivot_dec = tracker.step_from_masks(cleaned_far.view(), {}, ctx);
    EXPECT_TRUE(pivot_dec.need_pivot);
    EXPECT_TRUE(pivot_dec.turning_seaward);
    EXPECT_NEAR(pivot_dec.joystick_magnitude, 0.0, 1e-6);
}

PETIT_TEST(v9_coastal_obstacle_avoidance_inland_nudge_and_pier_bypass) {
    // 1. Dead-end loop prevention in select_main_inland_nudge_budget.
    const auto blocked_by_streak =
        select_main_inland_nudge_budget(true, /*quick_stall_streak=*/1, 0.28, 50.0, 10.0, 0.05, 50.0);
    EXPECT_EQ(blocked_by_streak.max_stages, 0);

    const auto blocked_by_deadend =
        select_main_inland_nudge_budget(true, 0, 0.25, 50.0, 10.0, /*ahead_corridor=*/0.05, /*dist=*/110.0);
    EXPECT_EQ(blocked_by_deadend.max_stages, 0);

    const auto contour_1stage =
        select_main_inland_nudge_budget(true, 0, 0.25, 50.0, 10.0, 0.08, 48.0);
    EXPECT_EQ(contour_1stage.max_stages, 1);
    EXPECT_NEAR(contour_1stage.min_ocean_ratio, 0.14, 1e-6);

    // 2. 3-stage InlandEdgeNudgeMachine escalation & ocean-lost recovery unwind.
    InlandEdgeNudgeMachine nudge(OceanSide::Left, /*max_stages=*/3, 0.12);
    NudgeCommand cmd = nudge.start();
    EXPECT_EQ(cmd.kind, NudgeCommandKind::MoveJoystick);
    EXPECT_NEAR(cmd.duration_s, 0.30, 1e-6);

    cmd = nudge.on_step_finished(NudgeLegStatus::Done, 0.30); // Stage 1 inland (0.35s)
    EXPECT_NEAR(cmd.duration_s, 0.35, 1e-6);
    cmd = nudge.on_step_finished(NudgeLegStatus::Done, 0.35); // Stage 1 yaw (+55)
    EXPECT_EQ(cmd.kind, NudgeCommandKind::CameraYaw);
    EXPECT_EQ(cmd.camera_yaw_dx, 55);
    cmd = nudge.on_step_finished(NudgeLegStatus::Done);       // Stage 1 forward (0.90s)
    EXPECT_NEAR(cmd.duration_s, 0.90, 1e-6);

    // Simulate Stage 1 forward still stalled -> escalates to Stage 2 peel-off -> OceanLost mid-stage!
    cmd = nudge.on_step_finished(NudgeLegStatus::Stalled, 0.40);
    EXPECT_NEAR(cmd.duration_s, 0.25, 1e-6);
    cmd = nudge.on_step_finished(NudgeLegStatus::OceanLost, 0.15);
    EXPECT_EQ(cmd.kind, NudgeCommandKind::CameraYaw);
    EXPECT_EQ(cmd.camera_yaw_dx, -55); // Unwinds applied inland yaw first!
    cmd = nudge.on_step_finished(NudgeLegStatus::Done);
    EXPECT_EQ(cmd.kind, NudgeCommandKind::MoveJoystick);
    EXPECT_NEAR(cmd.joystick_angle_rad, VirtualJoystick::kPi, 1e-6); // Walks back seaward (left)
    cmd = nudge.on_step_finished(NudgeLegStatus::Done);
    EXPECT_EQ(cmd.kind, NudgeCommandKind::AbortedFallbackToTurn);

    // 3. Upgraded MaaPetit@main x = -52.0 beveled-trim pier waypoints & 360-deg analog joystick vector.
    const auto wps_deck = plan_main_pier_bypass_waypoints(OceanSide::Right, PierPose2D{40.0, 5.0, 0.0, 24});
    EXPECT_EQ(static_cast<int>(wps_deck.size()), 3);
    EXPECT_NEAR(wps_deck[0].x, -50.0, 1e-6);
    EXPECT_NEAR(wps_deck[1].x, -52.0, 1e-6);
    EXPECT_NEAR(wps_deck[1].y, 115.0, 1e-6);
    EXPECT_NEAR(wps_deck[2].x, 185.0, 1e-6);
    EXPECT_NEAR(wps_deck[2].y, 245.0, 1e-6);

    EXPECT_EQ(pier_yaw_align_main_dx(OceanSide::Right, -20.0), 104); // 20 * 8.0 * 0.65 = 104
    EXPECT_EQ(pier_yaw_align_main_dx(OceanSide::Right, -3.0), 0);    // Inside 4.5 deg deadband

    // Facing +Y (yaw=0): pure +Y movement -> joystick straight forward (-PI/2).
    const auto joy_fwd = pier_world_delta_to_analog_joystick(0.0, 100.0, 0.0, /*keep_forward=*/true);
    EXPECT_NEAR(joy_fwd.angle_rad, -VirtualJoystick::kPi * 0.5, 1e-5);
    // Near-lateral 80-deg inland vector with keep_forward=true preserves forward component (< 0 screen Y).
    const auto joy_clamped = pier_world_delta_to_analog_joystick(-98.5, 17.3, 0.0, /*keep_forward=*/true);
    EXPECT_TRUE(std::sin(joy_clamped.angle_rad) < -0.35);
}

PETIT_TEST(v9_smooth_turn_servo_inland_gate_rollback_and_mobile_strokes) {
    MainSmoothTurnServo servo(OceanSide::Left, {}, /*close_to_rock=*/true);
    MainSmoothTurnObservation obs{};
    obs.now_s = 10.0;

    // Step 0: close_to_rock backoff (0.48s).
    MainSmoothTurnStep st = servo.step(obs);
    EXPECT_EQ(st.action, MainSmoothTurnAction::Backoff);
    EXPECT_NEAR(st.backoff_s, 0.48, 1e-6);

    // Sweep past min_turn_dx (580) across open ocean toward old left side (negative yaw_dx).
    while (servo.progress_yaw_dx() < 640) {
        obs.now_s += 0.12;
        st = servo.step(obs);
        EXPECT_EQ(st.action, MainSmoothTurnAction::Yaw);
        EXPECT_TRUE(st.yaw_dx < 0);
    }

    // Residual inland_ocean_ratio >= 0.14 must block premature lock even if steer_err_x is small!
    obs.now_s += 0.12;
    obs.obs_side = OceanSide::Right;
    obs.ocean_px_720 = 140000;
    obs.has_ahead_coast = true;
    obs.steer_err_x_720 = 42.0;
    obs.ahead_water_ratio = 0.10;
    obs.inland_ocean_ratio = 0.22; // Too much water still on inland side
    st = servo.step(obs);
    EXPECT_EQ(st.action, MainSmoothTurnAction::Yaw);

    // Once inland_ocean_ratio clears (< 0.14), tight error locks immediately onto Right side.
    obs.now_s += 0.12;
    obs.inland_ocean_ratio = 0.03;
    st = servo.step(obs);
    EXPECT_EQ(st.action, MainSmoothTurnAction::Locked);
    EXPECT_EQ(st.target_side, OceanSide::Right);
    const int locked_yaw = servo.net_yaw_dx();
    EXPECT_TRUE(locked_yaw <= -640);

    // Post-pitch verification failure invalidates lock while preserving net_yaw_dx for unwind.
    const MainSmoothTurnStep inv = servo.invalidate_lock();
    EXPECT_EQ(inv.action, MainSmoothTurnAction::Fallback);
    EXPECT_EQ(inv.net_yaw_dx(), locked_yaw);
    EXPECT_EQ(servo.locked_side(), OceanSide::None);

    // Mobile multi-stroke yaw splitter sums back to exact total_yaw_dx_720 with zero drift.
    CoordMapper mapper(2400, 1080, Insets{240, 0, 240, 0});
    const auto strokes = split_mobile_yaw_strokes(-1475, &mapper, 220);
    EXPECT_EQ(static_cast<int>(strokes.size()), 7);
    int sum_720 = 0;
    for (const auto& s : strokes) {
        EXPECT_TRUE(std::abs(s.yaw_dx_720) <= 220);
        EXPECT_TRUE(s.start_px.x >= mapper.safe_rect().x && s.end_px.x >= mapper.safe_rect().x);
        sum_720 += s.yaw_dx_720;
    }
    EXPECT_EQ(sum_720, -1475);
    EXPECT_EQ(rewind_scan_steps(5, 18), 13);
}

PETIT_TEST(v9_mobile_cast_controller_verify_escape_and_charge_loop) {
    FishShadow gold_fish{};
    gold_fish.cx = 740;
    gold_fish.cy = 250;
    gold_fish.is_gold = true;
    gold_fish.quality = FishQuality::Golden;

    // 1. MultiAngleFishVerifier rejects wave glare that disappears at second angle and restores yaw.
    MultiAngleFishVerifier glare_verifier(OceanSide::Right, gold_fish, "all");
    FishVerifyAction va = glare_verifier.start();
    EXPECT_EQ(va.kind, FishVerifyActionKind::WaitAndCaptureSettle);
    va = glare_verifier.on_detections_720({gold_fish});
    EXPECT_EQ(va.kind, FishVerifyActionKind::YawTowardOceanAndCapture);
    EXPECT_EQ(va.camera_yaw_dx_720, 65);
    va = glare_verifier.on_detections_720({}); // Attempt 1 occluded
    EXPECT_EQ(va.kind, FishVerifyActionKind::WaitAndRetryShiftedCapture);
    va = glare_verifier.on_detections_720({}); // Attempt 2 still missing -> wave glare!
    EXPECT_EQ(va.kind, FishVerifyActionKind::RestoreYawAndReject);
    EXPECT_EQ(va.camera_yaw_dx_720, -65);

    // 2. Competitor guard & 7.5s bite-wait early escape monitor.
    CompetitorHit rival{};
    rival.detected = true;
    rival.is_bobber = true;
    rival.center = {705, 265};
    EXPECT_TRUE(is_fish_contested_by_competitor(gold_fish, {rival}, 110.0));

    CoastalBiteEscapeMonitor escape({640, 260});
    EXPECT_FALSE(escape.record_sample(5.0, 0.0, {})); // Inside 7.5s grace window
    EXPECT_FALSE(escape.record_sample(7.6, 0.0, {})); // Streak 1
    EXPECT_FALSE(escape.record_sample(8.1, 0.0, {})); // Streak 2
    EXPECT_TRUE(escape.record_sample(8.6, 0.0, {}));  // Streak 3 -> retract early!

    // 3. MobileChargeCastController yaw-align + charge-hold + ReticleClassifierAI loop.
    MobileChargeCastController cast_ctrl;
    const ChargeCastDecision align_step = cast_ctrl.plan_alignment_or_start_charge(gold_fish, 0);
    EXPECT_EQ(align_step.kind, ChargeCastDecisionKind::YawCameraToAlign);
    EXPECT_TRUE(align_step.camera_yaw_dx_720 > 0);

    FishShadow aligned_fish = gold_fish;
    aligned_fish.cx = 646; // Inside +-16px horizontal deadband
    const ChargeCastDecision start_charge = cast_ctrl.plan_alignment_or_start_charge(aligned_fish, 1);
    EXPECT_EQ(start_charge.kind, ChargeCastDecisionKind::KeepHoldingCast);
    EXPECT_TRUE(start_charge.planned_hold_ms > 180 && start_charge.planned_hold_ms < 900);

    ReticleClassification ai_solid{ReticleClass::Solid, 0.91, {0.01, 0.05, 0.91, 0.03}};
    const ChargeCastDecision hit_dec =
        cast_ctrl.evaluate_live_charge(240, start_charge.planned_hold_ms, BobberState::Miss, ai_solid);
    EXPECT_EQ(hit_dec.kind, ChargeCastDecisionKind::ReleaseToCast);

    ReticleClassification ai_red{ReticleClass::Red, 0.88, {0.02, 0.04, 0.06, 0.88}};
    const ChargeCastDecision red_dec =
        cast_ctrl.evaluate_live_charge(200, start_charge.planned_hold_ms, BobberState::None, ai_red);
    EXPECT_EQ(red_dec.kind, ChargeCastDecisionKind::SlideToCancel);

    // Ensure OrtRuntime symbol query remains linked cleanly alongside XNNPACK config upgrades.
    (void)OrtRuntime::instance().available();
}


namespace {

class SequenceFrameSource final : public IFrameSource {
public:
    explicit SequenceFrameSource(std::vector<Image> frames) : frames_(std::move(frames)) {}

    Result<Image> capture() override {
        if (frames_.empty()) {
            return Result<Image>::failure("no frames");
        }
        const std::size_t idx = std::min(cursor_, frames_.size() - 1);
        ++cursor_;
        return Result<Image>::success(frames_[idx].clone());
    }

private:
    std::vector<Image> frames_;
    std::size_t cursor_ = 0;
};

class RecordingTouchBackend final : public ITouchBackend {
public:
    int action_downs = 0;
    int move_downs = 0;

    bool touch_down(int contact, int, int, int) override {
        if (contact == 2) ++action_downs;
        if (contact == 0) ++move_downs;
        return true;
    }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int, int, int contact, int) override {
        if (contact == 2) ++action_downs;
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class FakeClock final : public IClock {
public:
    double now_s() const override { return t_s_; }
    void sleep_s(double seconds) override { t_s_ += std::max(0.0, seconds); }

private:
    double t_s_ = 100.0;
};

} // namespace

PETIT_TEST(v9_pi_config_ack_and_short_cycle_micro_runner) {
    // 1. Verify PiConfigAck formatting & emission from stamped custom_action_param JSON.
    const std::string param_json = R"({
        "max_catches": 15,
        "target_quality": "gold",
        "use_onnx": false,
        "_petit_stamp": {
            "sessionId": "exec-20261211-01",
            "taskName": "CoastalFishing",
            "configHash": "a1b2c3d4e5f6"
        }
    })";
    const bool prev_spin_disabled = petit::ort_allow_spinning_disabled();
    petit::set_ort_allow_spinning_disabled_for_test(true);
    const auto ack_line = format_pi_config_ack_line("PetitCoastalFishing", param_json);
    petit::set_ort_allow_spinning_disabled_for_test(prev_spin_disabled);
    EXPECT_TRUE(ack_line.has_value());
    EXPECT_EQ(ack_line->rfind(std::string(kPetitConfigAckPrefix), 0), std::size_t{0});

    const auto ack_obj = parse_json(ack_line->substr(kPetitConfigAckPrefix.size()));
    EXPECT_TRUE(ack_obj.ok());
    EXPECT_EQ(ack_obj.value.find("sessionId")->as_string(), std::string("exec-20261211-01"));
    EXPECT_EQ(ack_obj.value.find("taskName")->as_string(), std::string("CoastalFishing"));
    EXPECT_EQ(ack_obj.value.find("appliedConfigHash")->as_string(), std::string("a1b2c3d4e5f6"));
    EXPECT_TRUE(ack_obj.value.find("ortAllowSpinningDisabled")->as_bool());
    EXPECT_TRUE(ack_obj.value.find("appliedSummary")->as_string().find("target_quality=gold") !=
                std::string::npos);

    // Unstamped parameters must produce no machine ack noise.
    EXPECT_FALSE(format_pi_config_ack_line("PetitCoastalFishing", R"({"max_catches":20})").has_value());

    // 2. Short-cycle micro-runner: beachcombing slice catches yellow tongs prompt and returns immediately.
    const Image tongs_tpl = make_synthetic_yellow_teardrop_icon(/*tongs_pattern=*/true);
    Image beach_frame(1280, 720, PixelFormat::BGR24, 0);
    beach_frame.fill_bgr(120, 142, 158);
    composite_bgra_onto_bgr(beach_frame, tongs_tpl, 616, 285);

    SequenceFrameSource tongs_frames({beach_frame});
    RecordingTouchBackend touch_hw;
    TouchGuard touch_guard(touch_hw, capability_for_backend(BackendMode::Shizuku));
    FakeClock clock;
    CoordMapper mapper(1280, 720);
    VisionBundle vision;
    vision.yellow_catch.set_tongs_template(tongs_tpl);

    std::vector<std::string> emitted_logs;
    TaskContext ctx{};
    ctx.frames = &tongs_frames;
    ctx.touch = &touch_guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;
    ctx.log = [&](std::string_view line) { emitted_logs.emplace_back(line); };

    EXPECT_TRUE(emit_pi_config_ack_if_present(ctx, "PetitCoastalFishing", param_json));
    EXPECT_EQ(static_cast<int>(emitted_logs.size()), 1);

    const CoastalMicroConfig tongs_cfg = CoastalMicroConfig::from_json(
        R"({"mode":"beachcombing","max_slice_s":8.0,"max_ticks":5,"enable_tongs":true})");
    const CoastalMicroResult tongs_res = run_coastal_micro_slice(ctx, tongs_cfg);
    EXPECT_TRUE(tongs_res.ok);
    EXPECT_EQ(tongs_res.outcome, CoastalMicroOutcome::TongsCaught);
    EXPECT_EQ(tongs_res.tongs_caught, 1);
    EXPECT_TRUE(touch_hw.action_downs >= 1);

    // 3. Lost-ocean frame hands off to macro coast navigation after 3 bounded ticks instead of looping forever.
    Image inland_frame(1280, 720, PixelFormat::BGR24, 0);
    inland_frame.fill_bgr(90, 125, 110);
    SequenceFrameSource inland_frames({inland_frame});
    ctx.frames = &inland_frames;
    const CoastalMicroConfig lost_cfg = CoastalMicroConfig::from_json(
        R"({"mode":"fishing","max_slice_s":5.0,"max_ticks":6,"enable_tongs":false})");
    const CoastalMicroResult lost_res = run_coastal_micro_slice(ctx, lost_cfg);
    EXPECT_TRUE(lost_res.ok);
    EXPECT_EQ(lost_res.outcome, CoastalMicroOutcome::OceanLostNeedNav);
    EXPECT_EQ(lost_res.ticks_executed, 3);
}


PETIT_TEST(v9_auto_ops_risk_circuit_breaker_and_thermal_stride) {
    RecordingTouchBackend touch_hw;
    TouchGuard guard(touch_hw, capability_for_backend(BackendMode::Shizuku));
    EXPECT_TRUE(guard.down(0, 260, 560));
    EXPECT_TRUE(guard.is_pressed(0));

    bool stop_posted = false;
    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.touch = &guard;
    ctx.request_task_stop = [&]() { stop_posted = true; };
    ctx.log = [&](std::string_view msg) { logs.emplace_back(msg); };

    emit_risk_circuit_breaker(ctx, "security_captcha", "安全验证弹窗触发硬熔断");
    EXPECT_FALSE(guard.is_pressed(0)); // Immediately releases all active touches!
    EXPECT_TRUE(stop_posted);
    EXPECT_EQ(static_cast<int>(logs.size()), 1);
    EXPECT_EQ(logs[0].rfind("@@PETIT:RISK@@ security_captcha: ", 0), std::size_t{0});

    const CoastalMicroConfig throttled =
        CoastalMicroConfig::from_json(R"({"use_onnx":true,"thermal_infer_stride":3})");
    EXPECT_TRUE(throttled.use_onnx);
    EXPECT_EQ(throttled.thermal_infer_stride, 3);
}

namespace {

class CountingClickTouchBackend final : public ITouchBackend {
public:
    int clicks = 0;
    int downs = 0;

    bool touch_down(int, int, int, int) override {
        ++downs;
        return true;
    }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int, int, int, int) override {
        ++clicks;
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class LambdaOcr final : public IOcrProvider {
public:
    using Fn = std::function<std::vector<OcrHit>(const ImageView&, const Rect&)>;
    explicit LambdaOcr(Fn fn) : fn_(std::move(fn)) {}
    std::vector<OcrHit> recognize(const ImageView& frame, const Rect& roi) override {
        return fn_ ? fn_(frame, roi) : std::vector<OcrHit>{};
    }

private:
    Fn fn_;
};

} // namespace

PETIT_TEST(v9_generic_config_ack_v2_parity_and_mismatch_hard_reject) {
    // 1. 核对与 Kotlin PiPipelineDeepMerger 完全一致的 nav_map.json 黄金 SHA-256（含 0.0 / 32.0 与 18 排除键噪声）
    const std::string golden_hash = "fed5280f73c075f1766cbd4321b132ab114db5aa5fb59e8794778c0ee8563fea";
    const std::string nav_map_param = std::string(R"({
        "sweep_mode": "flat_grid",
        "use_spherical_unwarp": true,
        "grid_cols": 3,
        "grid_rows": 3,
        "overlap_ratio": 0.35,
        "top_inset_ratio": 0.0,
        "tile_size_px": 32.0,
        "preserve_overrides": true,
        "run_auto_calibration": false,
        "assume_min_zoom": false,
        "manual_zoom_grace_s": 8,
        "fallback_island_name": "island",
        "save_debug_tiles": false,
        "timestamp": 1700000001234,
        "timestampMs": 1700000001234,
        "timestampEpochMs": 1700000001234,
        "timestamp_ms": 1700000001234,
        "wallTime": "2026-12-13T00:00:00Z",
        "wallTimeEpochMs": 1700000001234,
        "wall_time": "2026-12-13T00:00:00Z",
        "exportedAt": "2026-12-13T00:00:00Z",
        "createdAt": "2026-12-13T00:00:00Z",
        "updatedAt": "2026-12-13T00:00:00Z",
        "configHash": "ignored",
        "appliedConfigHash": "ignored",
        "semanticHash": "ignored",
        "semantic_hash": "ignored",
        "config_hash": "ignored",
        "hash": "ignored",
        "sha256": "ignored",
        "_petit_stamp": {
            "schemaVersion": 2,
            "sessionId": "exec-map-1",
            "taskInstanceId": "inst-map-1",
            "taskName": "PetitIslandMapInit",
            "action": "PetitIslandMapInit",
            "sequence": 1,
            "configHash": "cfg-hash-1",
            "semanticHash": ")") + golden_hash + R"("
        }
    })";

    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    const bool accepted = emit_generic_config_ack_v2_if_present(ctx, "PetitIslandMapInit", nav_map_param);
    EXPECT_TRUE(accepted);
    EXPECT_EQ(static_cast<int>(logs.size()), 1);
    const auto ack_parsed = parse_json(logs[0].substr(kPetitConfigAckPrefix.size()));
    EXPECT_TRUE(ack_parsed.ok());
    EXPECT_TRUE(ack_parsed.value.find("accepted")->as_bool());
    EXPECT_EQ(ack_parsed.value.find("semanticHash")->as_string(), golden_hash);

    // 2. 嵌套对象乱序键 + 整值浮点 1.0/2.0 与规范整数版哈希逐字节一致
    const auto nested_a = evaluate_generic_config_ack_v2(
        "PetitAutoWoodcutting",
        R"({"sigma_reprobe_thresh":2.0,"nested":{"z":1.0,"a":-0.0,"arr":[{"b":3.0,"a":0.450}]},"_petit_stamp":{"sessionId":"s","taskName":"t","configHash":"c"}})");
    const auto nested_b = evaluate_generic_config_ack_v2(
        "PetitAutoWoodcutting",
        R"({"nested":{"a":0,"arr":[{"a":0.45,"b":3}],"z":1},"sigma_reprobe_thresh":2,"_petit_stamp":{"sessionId":"s","taskName":"t","configHash":"c"}})");
    EXPECT_TRUE(nested_a.has_stamp);
    EXPECT_TRUE(nested_b.has_stamp);
    EXPECT_EQ(nested_a.semantic_hash, nested_b.semantic_hash);

    // 3. _petit_stamp.semanticHash 失配时必须发出 accepted=false + CONFIG_SEMANTIC_HASH_MISMATCH 并返回 false 阻断首触
    logs.clear();
    const std::string mismatch_param = R"({
        "top_inset_ratio": 0.0,
        "tile_size_px": 32.0,
        "_petit_stamp": {
            "schemaVersion": 2,
            "sessionId": "exec-map-2",
            "taskInstanceId": "inst-map-2",
            "taskName": "PetitIslandMapInit",
            "action": "PetitIslandMapInit",
            "sequence": 1,
            "configHash": "cfg-hash-2",
            "semanticHash": "0000000000000000000000000000000000000000000000000000000000000000"
        }
    })";
    const bool blocked = emit_generic_config_ack_v2_if_present(ctx, "PetitIslandMapInit", mismatch_param);
    EXPECT_FALSE(blocked);
    EXPECT_EQ(static_cast<int>(logs.size()), 1);
    const auto rej_parsed = parse_json(logs[0].substr(kPetitConfigAckPrefix.size()));
    EXPECT_TRUE(rej_parsed.ok());
    EXPECT_FALSE(rej_parsed.value.find("accepted")->as_bool());
    EXPECT_EQ(rej_parsed.value.find("rejectCode")->as_string(), std::string("CONFIG_SEMANTIC_HASH_MISMATCH"));
}

PETIT_TEST(v9_open_mobile_map_checks_stop_before_phone_click_and_phone_open_not_main_hud) {
    // 1. 预检 OCR 期间触发停机后，open_mobile_map 必须在点击 phone_button (62,34) 前返回 false（0 触控）
    Image world_frame(1280, 720, PixelFormat::BGR24, 0);
    world_frame.fill_bgr(100, 120, 110);
    SequenceFrameSource frames({world_frame});
    CountingClickTouchBackend touch_hw;
    TouchGuard guard(touch_hw, capability_for_backend(BackendMode::Shizuku));
    FakeClock clock;
    CoordMapper mapper(1280, 720);
    bool stopping = false;
    LambdaOcr stop_during_precheck([&](const ImageView&, const Rect&) -> std::vector<OcrHit> {
        stopping = true;
        return {};
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &stop_during_precheck;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.is_stopping = [&]() { return stopping; };

    EXPECT_FALSE(petit::nav::open_mobile_map(ctx, 0.05));
    EXPECT_EQ(touch_hw.clicks, 0);
    EXPECT_EQ(touch_hw.downs, 0);

    // 2. 手机主菜单已展开时（phone_apps 命中「奇物商城」等），probe_only 严禁误判为主世界 HUD 放行
    stopping = false;
    Image phone_open_frame(1280, 720, PixelFormat::BGR24, 0);
    phone_open_frame.fill_bgr(110, 130, 120);
    SequenceFrameSource phone_frames({phone_open_frame, phone_open_frame, phone_open_frame});
    LambdaOcr phone_open_ocr([&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
        if (roi == mapper.roi("phone_apps")) {
            return {{"奇物商城", {240, 180, 96, 40}, 0.99}, {"星海唤舟", {360, 180, 96, 40}, 0.99}};
        }
        return {};
    });

    ctx.frames = &phone_frames;
    ctx.ocr = &phone_open_ocr;
    StartGameConfig probe_cfg{};
    probe_cfg.probe_only = true;
    probe_cfg.timeout_s = 0.25;
    probe_cfg.poll_interval_s = 0.05;
    probe_cfg.hud_confirm_frames = 1;
    const StartGameResult probe_res = run_start_game(ctx, probe_cfg);
    EXPECT_FALSE(probe_res.success);
    EXPECT_FALSE(probe_res.world_ready);
    EXPECT_EQ(probe_res.error_code, std::string("WORLD_NOT_READY"));
}

PETIT_TEST(v9_bpp_package_normalization_and_multiserver_autodetect) {
    // 1. 包名规范化：剥离前后空白与 /Activity 后缀
    EXPECT_EQ(
        petit::nav::normalize_android_package_name("  com.miHoYo.Planet.bilibili/com.miHoYo.Planet.MainActivity  "),
        std::string("com.miHoYo.Planet.bilibili"));
    EXPECT_EQ(petit::nav::normalize_android_package_name("com.HoYoverse.Planet"), std::string("com.HoYoverse.Planet"));
    EXPECT_TRUE(petit::nav::normalize_android_package_name("   ").empty());

    // 2. 三个建图/砍树配置结构体正确解析并透传 package 字段
    const auto init_cfg = petit::nav::IslandMapInitConfig::from_json(
        R"({"package":"com.miHoYo.Planet.bilibili/com.miHoYo.Planet.MainActivity"})");
    EXPECT_EQ(init_cfg.package, std::string("com.miHoYo.Planet.bilibili"));

    const auto upd_cfg = petit::nav::IslandMapUpdateConfig::from_json(
        R"({"package":"com.HoYoverse.Planet"})");
    EXPECT_EQ(upd_cfg.package, std::string("com.HoYoverse.Planet"));

    const auto wood_cfg = petit::nav::AutoWoodcuttingConfig::from_json(
        R"({"package":"com.custom.planet/com.custom.Entry"})");
    EXPECT_EQ(wood_cfg.package, std::string("com.custom.planet"));

    // 3. 自动探测顺序与按已存在游戏缓存目录自动选服（纯临时目录，测试结束清理）
    namespace fs = std::filesystem;
    const fs::path tmp_root = fs::temp_directory_path() / "petit_v9_bpp_pkg_probe_test";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(tmp_root, ec);

    // 3a. 空目录下保持 官服 -> B服 -> 国际服 默认探测序
    const auto empty_cands = petit::nav::build_bpp_candidate_packages("", {}, {tmp_root});
    EXPECT_EQ(static_cast<int>(empty_cands.size()), 3);
    EXPECT_EQ(empty_cands[0], std::string("com.miHoYo.Planet"));
    EXPECT_EQ(empty_cands[1], std::string("com.miHoYo.Planet.bilibili"));
    EXPECT_EQ(empty_cands[2], std::string("com.HoYoverse.Planet"));

    // 3b. 仅存在 B服 Navmesh 缓存目录时，自动优先探测 B服
    fs::create_directories(tmp_root / "Android" / "data" / "com.miHoYo.Planet.bilibili" / "files" / "Navmesh", ec);
    EXPECT_EQ(petit::nav::resolve_bpp_target_package("", {}, {tmp_root}),
              std::string("com.miHoYo.Planet.bilibili"));

    // 3c. 移除 B服、仅存在国际服 BlockTerrainInfo 目录时，自动优先探测国际服
    fs::remove_all(tmp_root / "Android", ec);
    fs::create_directories(tmp_root / "Android" / "data" / "com.HoYoverse.Planet" / "files" / "BlockTerrainInfo", ec);
    EXPECT_EQ(petit::nav::resolve_bpp_target_package("", {}, {tmp_root}),
              std::string("com.HoYoverse.Planet"));

    // 3d. 显式传入自定义包名（含 /Activity）时严格仅使用该包名
    const auto explicit_cands =
        petit::nav::build_bpp_candidate_packages("com.custom.planet/com.custom.Main", {}, {tmp_root});
    EXPECT_EQ(static_cast<int>(explicit_cands.size()), 1);
    EXPECT_EQ(explicit_cands[0], std::string("com.custom.planet"));

    // 3e. 配置包名为空时优先消费合法 PETIT_GAME_PACKAGE 并保留三服兜底；非法值须被拒绝回落默认序。
    {
        struct EnvGuard {
            ~EnvGuard() { petit::common::clear_managed_runtime_env(); }
        } env_guard;

        petit::common::set_managed_runtime_env({{"PETIT_GAME_PACKAGE", "com.miHoYo.Planet.bilibili/Main"}});
        const auto env_cands = petit::nav::build_bpp_candidate_packages("", {}, {tmp_root});
        EXPECT_EQ(static_cast<int>(env_cands.size()), 3);
        EXPECT_EQ(env_cands[0], std::string("com.miHoYo.Planet.bilibili"));

        petit::common::set_managed_runtime_env({{"PETIT_GAME_PACKAGE", "com.evil;rm -rf /"}});
        const auto bad_env_cands = petit::nav::build_bpp_candidate_packages("", {}, {tmp_root});
        EXPECT_EQ(static_cast<int>(bad_env_cands.size()), 3);
        EXPECT_EQ(bad_env_cands[0], std::string("com.HoYoverse.Planet"));
    }

    fs::remove_all(tmp_root, ec);
}
