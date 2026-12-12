#include "petit/coastal/coastal_micro_runner.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>

#include "petit/coastal/coastal_obstacle_avoidance.hpp"
#include "petit/coastal/mobile_cast_controller.hpp"
#include "petit/coastal/smooth_turn_servo.hpp"
#include "petit/coastal/tongs_catch_detector.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit::coastal {

namespace {

std::string read_stamp_str(const JsonValue& stamp,
                           std::string_view camel_key,
                           std::string_view snake_key) {
    if (const JsonValue* v = stamp.find(camel_key); v != nullptr && v->is_string()) {
        return v->as_string();
    }
    if (const JsonValue* v = stamp.find(snake_key); v != nullptr && v->is_string()) {
        return v->as_string();
    }
    return {};
}

std::string summarize_applied_params(std::string_view action_name, const JsonValue& root_obj) {
    std::string out(action_name);
    if (!root_obj.is_object()) {
        return out;
    }
    bool first = true;
    for (const auto& [k, v] : root_obj.as_object()) {
        if (k == kPetitStampJsonKey) {
            continue;
        }
        out += first ? ":" : ",";
        first = false;
        out += k;
        out += "=";
        if (v.is_string()) {
            out += v.as_string();
        } else {
            out += v.dump();
        }
    }
    return out;
}

Point resolve_action_tap_point(const CoordMapper& mapper, std::string_view preferred_slot, Point fallback_720) {
    if (mapper.has_point(preferred_slot)) {
        return mapper.point(preferred_slot);
    }
    const Rect safe = mapper.safe_rect();
    const double s = mapper.scale();
    return {
        safe.x + static_cast<int>(std::lround(static_cast<double>(fallback_720.x) * s)),
        safe.y + static_cast<int>(std::lround(static_cast<double>(fallback_720.y) * s)),
    };
}

FishShadow to_fish_720(const FishShadow& raw, const CoordMapper& mapper) {
    FishShadow norm = raw;
    const Rect safe = mapper.safe_rect();
    const double inv_s = (mapper.scale() > 1e-6) ? (1.0 / mapper.scale()) : 1.0;
    norm.cx = static_cast<int>(std::lround(static_cast<double>(raw.cx - safe.x) * inv_s));
    norm.cy = static_cast<int>(std::lround(static_cast<double>(raw.cy - safe.y) * inv_s));
    return norm;
}

bool execute_nudge_sequence(TaskContext& ctx,
                            VirtualJoystick& joy,
                            OceanSide ocean_side,
                            const MainInlandNudgeBudget& budget) {
    if (budget.max_stages <= 0) {
        return false;
    }
    InlandEdgeNudgeMachine machine(ocean_side, budget.max_stages, budget.min_ocean_ratio);
    NudgeCommand cmd = machine.start();
    int safety_steps = 0;
    while (safety_steps++ < 24 && !ctx.should_stop()) {
        if (cmd.kind == NudgeCommandKind::Completed) {
            return cmd.cleared_stage > 0;
        }
        if (cmd.kind == NudgeCommandKind::AbortedFallbackToTurn) {
            return false;
        }
        if (cmd.kind == NudgeCommandKind::CameraYaw) {
            (void)joy.drag_camera(static_cast<double>(cmd.camera_yaw_dx), 0.0, 6, 0.025, /*resume_move=*/false);
            cmd = machine.on_step_finished(NudgeLegStatus::Done, 0.0, nullptr);
            continue;
        }

        const double t0 = ctx.clock->now_s();
        (void)joy.step_move(cmd.joystick_angle_rad, cmd.joystick_magnitude, cmd.duration_s, /*release_after=*/true);
        const double walked_s = std::max(0.0, ctx.clock->now_s() - t0);
        auto snap = ctx.frames->capture();
        if (!snap.ok() || snap.value.empty()) {
            return false;
        }
        const OceanSegmentResult oc = segment_open_ocean(snap.value.view(), ctx.mapper);
        const Image masked = CoastalContourTracker::apply_mobile_hud_mask(oc.mask_small.view(), ctx.mapper);
        const CoastlineAnalysis coast = analyze_coastline(masked.view(), ocean_side);

        NudgeLegStatus leg_st = NudgeLegStatus::Done;
        if (cmd.stop_if_ocean_lost && coast.ocean_ratio < budget.min_ocean_ratio) {
            leg_st = NudgeLegStatus::OceanLost;
        } else if (cmd.stop_on_front_ocean && coast.front_ocean_ratio >= 0.28) {
            leg_st = NudgeLegStatus::FrontOceanReached;
        }
        cmd = machine.on_step_finished(leg_st, walked_s, &coast);
    }
    return false;
}

bool execute_smooth_turn(TaskContext& ctx,
                         VirtualJoystick& joy,
                         OceanSide old_side,
                         OceanSide* out_new_side) {
    MainSmoothTurnServo servo(old_side, {}, /*close_to_rock=*/true);
    int safety_steps = 0;
    while (safety_steps++ < 28 && !ctx.should_stop()) {
        auto snap = ctx.frames->capture();
        if (!snap.ok() || snap.value.empty()) {
            return false;
        }
        const OceanSegmentResult oc = segment_open_ocean(snap.value.view(), ctx.mapper);
        const Image masked = CoastalContourTracker::apply_mobile_hud_mask(oc.mask_small.view(), ctx.mapper);
        const OceanSide obs_side = detect_ocean_side(masked.view());
        const CoastlineAnalysis coast = analyze_coastline(masked.view(), servo.target_side());

        MainSmoothTurnObservation obs{};
        obs.now_s = ctx.clock->now_s();
        obs.obs_side = obs_side;
        obs.ocean_px_720 = oc.ocean_area_720;
        obs.has_ahead_coast = coast.has_ahead_coast;
        obs.steer_err_x_720 = coast.steer_err_x_720;
        obs.ahead_water_ratio = coast.ahead_water_ratio;
        obs.inland_ocean_ratio = (obs_side == old_side) ? coast.ocean_ratio : 0.0;

        const MainSmoothTurnStep st = servo.step(obs);
        if (st.action == MainSmoothTurnAction::Locked) {
            if (out_new_side != nullptr) {
                *out_new_side = st.target_side;
            }
            return true;
        }
        if (st.action == MainSmoothTurnAction::Fallback) {
            if (st.net_yaw_dx() != 0) {
                (void)joy.drag_camera(static_cast<double>(-st.net_yaw_dx()), 0.0, 8, 0.025, false);
            }
            return false;
        }
        if (st.action == MainSmoothTurnAction::Backoff) {
            (void)joy.step_move(VirtualJoystick::kPi * 0.5, 0.70, st.backoff_s, /*release_after=*/true);
            continue;
        }
        if (st.yaw_dx != 0) {
            (void)joy.drag_camera(static_cast<double>(st.yaw_dx), 0.0, 6, 0.022, false);
        } else {
            ctx.clock->sleep_s(0.05);
        }
    }
    return false;
}

} // namespace

std::optional<std::string> format_pi_config_ack_line(std::string_view action_name,
                                                     std::string_view custom_action_param_json) {
    if (custom_action_param_json.empty()) {
        return std::nullopt;
    }
    const auto parsed = parse_json(custom_action_param_json);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return std::nullopt;
    }
    const JsonValue* stamp = parsed.value.find(kPetitStampJsonKey);
    if (stamp == nullptr || !stamp->is_object()) {
        return std::nullopt;
    }

    const std::string session_id = read_stamp_str(*stamp, "sessionId", "session_id");
    const std::string task_name = read_stamp_str(*stamp, "taskName", "task_name");
    const std::string config_hash = read_stamp_str(*stamp, "configHash", "config_hash");
    if (session_id.empty() || task_name.empty() || config_hash.empty()) {
        return std::nullopt;
    }

    JsonValue ack = JsonValue::object();
    ack.set("sessionId", session_id);
    ack.set("taskName", task_name);
    ack.set("appliedConfigHash", config_hash);
    ack.set("ortAllowSpinningDisabled", true);
    ack.set("appliedSummary", summarize_applied_params(action_name, parsed.value));
    return std::string(kPetitConfigAckPrefix) + ack.dump();
}

bool emit_pi_config_ack_if_present(const TaskContext& ctx,
                                   std::string_view action_name,
                                   std::string_view custom_action_param_json) {
    const auto line = format_pi_config_ack_line(action_name, custom_action_param_json);
    if (!line.has_value()) {
        return false;
    }
    ctx.emit_log(*line);
    return true;
}

void emit_risk_circuit_breaker(const TaskContext& ctx,
                               std::string_view category,
                               std::string_view detail) {
    if (ctx.touch != nullptr) {
        ctx.touch->release_all();
    }
    std::string clean;
    clean.reserve(category.size() + detail.size() + 4);
    clean.append(category.empty() ? std::string_view("explicit_risk") : category);
    if (!detail.empty()) {
        clean.append(": ");
        for (char c : detail) {
            if (c == '\r') continue;
            clean.push_back((c == '\n') ? ' ' : c);
        }
    }
    ctx.emit_log(std::string(kPetitRiskPrefix) + clean);
    ctx.post_stop();
}

CoastalMicroConfig CoastalMicroConfig::from_json(std::string_view json_text) {
    CoastalMicroConfig cfg{};
    if (const char* env_stride = std::getenv("PETIT_THERMAL_STRIDE"); env_stride != nullptr) {
        const int parsed_stride = std::atoi(env_stride);
        if (parsed_stride >= 1) {
            cfg.thermal_infer_stride = std::clamp(parsed_stride, 1, 6);
        }
    }
    if (json_text.empty()) {
        return cfg;
    }
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return cfg;
    }
    const JsonValue& obj = parsed.value;
    if (const auto* m = obj.find("mode"); m != nullptr && m->is_string()) {
        const std::string& ms = m->as_string();
        if (ms == "beachcombing" || ms == "tongs" || ms == "pickup") {
            cfg.mode = CoastalMicroMode::BeachcombingSlice;
        } else if (ms == "patrol_only") {
            cfg.mode = CoastalMicroMode::FishingSlice;
            cfg.patrol_only = true;
        } else {
            cfg.mode = CoastalMicroMode::FishingSlice;
        }
    }
    if (const auto* v = obj.find("patrol_only"); v != nullptr && v->is_bool()) {
        cfg.patrol_only = v->as_bool(false);
    }
    if (const auto* v = obj.find("max_slice_s"); v != nullptr && v->is_number()) {
        cfg.max_slice_s = std::clamp(v->as_double(18.0), 1.0, 30.0);
    }
    if (const auto* v = obj.find("max_ticks"); v != nullptr && v->is_number()) {
        cfg.max_ticks = std::max(0, v->as_int(0));
    }
    if (const auto* v = obj.find("tick_interval_s"); v != nullptr && v->is_number()) {
        cfg.tick_interval_s = std::clamp(v->as_double(0.12), 0.02, 1.0);
    }
    if (const auto* v = obj.find("desired_offset_px_720"); v != nullptr && v->is_number()) {
        cfg.desired_offset_px_720 = std::clamp(v->as_double(55.0), 25.0, 280.0);
    } else if (const auto* v2 = obj.find("contour_offset_px_720"); v2 != nullptr && v2->is_number()) {
        cfg.desired_offset_px_720 = std::clamp(v2->as_double(55.0), 25.0, 280.0);
    }
    if (const auto* v = obj.find("use_contour_2d"); v != nullptr && v->is_bool()) {
        cfg.use_contour_2d = v->as_bool(true);
    }
    if (const auto* v = obj.find("enable_tongs"); v != nullptr && v->is_bool()) {
        cfg.enable_tongs = v->as_bool(true);
    }
    if (const auto* v = obj.find("use_onnx"); v != nullptr && v->is_bool()) {
        cfg.use_onnx = v->as_bool(false);
    }
    if (const auto* v = obj.find("thermal_infer_stride"); v != nullptr && v->is_number()) {
        cfg.thermal_infer_stride = std::clamp(v->as_int(1), 1, 6);
    }
    if (const auto* v = obj.find("target_quality"); v != nullptr && v->is_string()) {
        cfg.target_quality = v->as_string();
    }
    if (const auto* v = obj.find("ocean_side"); v != nullptr && v->is_string()) {
        if (v->as_string() == "left") {
            cfg.initial_ocean_side = OceanSide::Left;
        } else if (v->as_string() == "right") {
            cfg.initial_ocean_side = OceanSide::Right;
        }
    }
    return cfg;
}

const char* coastal_micro_outcome_to_string(CoastalMicroOutcome outcome) noexcept {
    switch (outcome) {
    case CoastalMicroOutcome::SlicePatrolled: return "slice_patrolled";
    case CoastalMicroOutcome::TongsCaught: return "tongs_caught";
    case CoastalMicroOutcome::FishCastTriggered: return "fish_cast_triggered";
    case CoastalMicroOutcome::FishCastCancelled: return "fish_cast_cancelled";
    case CoastalMicroOutcome::ObstacleCleared: return "obstacle_cleared";
    case CoastalMicroOutcome::TurnedAround: return "turned_around";
    case CoastalMicroOutcome::OceanLostNeedNav: return "ocean_lost_need_nav";
    case CoastalMicroOutcome::Stopped: return "stopped";
    case CoastalMicroOutcome::CaptureFailed: return "capture_failed";
    }
    return "slice_patrolled";
}

CoastalMicroResult run_coastal_micro_slice(TaskContext& ctx, const CoastalMicroConfig& cfg) {
    CoastalMicroResult res{};
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        res.ok = false;
        res.outcome = CoastalMicroOutcome::CaptureFailed;
        res.message = "missing TaskContext runtime dependencies";
        return res;
    }

    VirtualJoystick joy(*ctx.touch, *ctx.mapper, *ctx.clock);
    PatrolTrackerConfig tracker_cfg{};
    tracker_cfg.use_contour_2d = cfg.use_contour_2d;
    tracker_cfg.desired_offset_px_720 = cfg.desired_offset_px_720;
    CoastalContourTracker tracker(tracker_cfg);
    tracker.reset(cfg.initial_ocean_side);

    TongsCatchDetector tongs_det;
    if (cfg.enable_tongs && ctx.resolver != nullptr) {
        (void)tongs_det.load_from_resolver(*ctx.resolver);
    }

    MobileChargeCastController cast_ctrl;
    const double start_s = ctx.clock->now_s();
    double walk_elapsed_s = 0.0;
    double last_nudge_walk_s = -999.0;
    int stall_ticks = 0;
    int quick_stall_streak = 0;
    int ocean_lost_streak = 0;
    bool pier_passed_apex = false;
    Image prev_frame;

    while (true) {
        if (ctx.should_stop()) {
            joy.release_all();
            res.outcome = CoastalMicroOutcome::Stopped;
            res.active_ocean_side = tracker.active_side();
            res.elapsed_s = ctx.clock->now_s() - start_s;
            res.message = "stopped";
            return res;
        }
        const double now_s = ctx.clock->now_s();
        if ((now_s - start_s) >= cfg.max_slice_s ||
            (cfg.max_ticks > 0 && res.ticks_executed >= cfg.max_ticks)) {
            break;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            joy.release_all();
            res.ok = false;
            res.outcome = CoastalMicroOutcome::CaptureFailed;
            res.elapsed_s = ctx.clock->now_s() - start_s;
            res.message = cap.error.empty() ? "frame capture failed" : cap.error;
            return res;
        }
        const Image& frame = cap.value;
        ++res.ticks_executed;

        // 1. Yellow teardrop tongs catch check (0.5x HSV fast-gate + 5-scale alpha template match).
        if (cfg.enable_tongs) {
            std::optional<CatchIconHit> tongs_hit;
            if (tongs_det.tongs_ready()) {
                tongs_hit = tongs_det.detect_tongs(frame.view(), ctx.mapper);
            } else if (ctx.vision != nullptr && ctx.vision->yellow_catch.has_tongs_template()) {
                if (const auto legacy = ctx.vision->yellow_catch.detect_tongs(frame.view(), *ctx.mapper);
                    legacy.has_value()) {
                    tongs_hit = CatchIconHit{CatchToolKind::Tongs, legacy->score, legacy->scale,
                                             legacy->center, legacy->box};
                }
            }
            if (tongs_hit.has_value()) {
                joy.release_move();
                const Point act_pt = resolve_action_tap_point(*ctx.mapper, "rod_cast", {1136, 588});
                (void)joy.tap_action(act_pt, 0.06, /*resume_move=*/false);
                ++res.tongs_caught;
                res.outcome = CoastalMicroOutcome::TongsCaught;
                res.active_ocean_side = tracker.active_side();
                res.elapsed_s = ctx.clock->now_s() - start_s;
                res.message = "yellow tongs prompt caught";
                return res;
            }
        }

        // 2. Ocean + wooden pier segmentation (Tier-0 static CV primary, optional ONNX gated by thermal stride).
        const int eff_stride = std::clamp(cfg.thermal_infer_stride, 1, 6);
        const bool allow_onnx_this_tick = cfg.use_onnx && (((res.ticks_executed - 1) % eff_stride) == 0);
        const CoastalSegmenterAI* seg_ai =
            (allow_onnx_this_tick && ctx.coastal_ai != nullptr && ctx.coastal_ai->segmenter.ready())
                ? &ctx.coastal_ai->segmenter
                : nullptr;
        OceanSegmentResult ocean_seg;
        Image pier_small;
        if (seg_ai != nullptr) {
            const CoastalSceneSegment cs = segment_coastal_scene(frame.view(), seg_ai, ctx.mapper);
            ocean_seg = cs.ocean;
            pier_small = cs.pier_mask_small;
        } else {
            ocean_seg = segment_open_ocean(frame.view(), ctx.mapper);
            ocean_seg.mask_small = CoastalContourTracker::apply_mobile_hud_mask(ocean_seg.mask_small.view(), ctx.mapper);
            pier_small = segment_wooden_pier(frame.view(), ocean_seg.mask_small.view());
        }

        const Image steer_mask = extend_ocean_with_surf(frame.view(), ocean_seg.mask_small.view(), pier_small.view());
        const PierObstacleState pier_state = analyze_pier_obstacle(pier_small.view());

        // 3. Fishing mode: detect fish shadows, run 2-angle glare verification, align & charge-cast.
        // Skipped completely when patrol_only=true so pure coastal patrol runs uninterrupted.
        std::vector<FishShadow> fish_720;
        if (!cfg.patrol_only && cfg.mode == CoastalMicroMode::FishingSlice && ocean_seg.ocean_ratio >= 0.08) {
            const FishDetectorOnnx* fish_ai =
                (allow_onnx_this_tick && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
                    ? &ctx.coastal_ai->fish
                    : nullptr;
            const auto raw_fish = detect_fish_shadows(frame.view(),
                                                      *ctx.mapper,
                                                      &ocean_seg,
                                                      ctx.nn_detect,
                                                      ctx.fish_detector,
                                                      allow_onnx_this_tick,
                                                      std::nullopt,
                                                      cfg.target_quality,
                                                      fish_ai,
                                                      pier_small.view());
            for (const FishShadow& rf : raw_fish) {
                const FishShadow f720 = to_fish_720(rf, *ctx.mapper);
                if (is_reachable_coastal_fish_720(f720)) {
                    fish_720.push_back(f720);
                }
            }
        }

        if (!fish_720.empty() && tracker.active_side() != OceanSide::None) {
            joy.release_move();
            MultiAngleFishVerifier verifier(tracker.active_side(), fish_720.front(), cfg.target_quality);
            FishVerifyAction va = verifier.start();
            while (va.kind == FishVerifyActionKind::WaitAndCaptureSettle ||
                   va.kind == FishVerifyActionKind::YawTowardOceanAndCapture ||
                   va.kind == FishVerifyActionKind::WaitAndRetryShiftedCapture) {
                if (va.camera_yaw_dx_720 != 0) {
                    (void)joy.drag_camera(static_cast<double>(va.camera_yaw_dx_720), 0.0, 6, 0.022, false);
                }
                if (va.wait_s > 0.0) {
                    ctx.clock->sleep_s(va.wait_s);
                }
                auto vcap = ctx.frames->capture();
                if (!vcap.ok() || vcap.value.empty()) {
                    break;
                }
                const auto vraw = detect_fish_shadows(vcap.value.view(), *ctx.mapper, nullptr, ctx.nn_detect,
                                                      ctx.fish_detector, cfg.use_onnx, std::nullopt, cfg.target_quality);
                std::vector<FishShadow> vf720;
                for (const auto& f : vraw) {
                    vf720.push_back(to_fish_720(f, *ctx.mapper));
                }
                va = verifier.on_detections_720(vf720);
            }

            if (va.kind == FishVerifyActionKind::RestoreYawAndReject && va.camera_yaw_dx_720 != 0) {
                (void)joy.drag_camera(static_cast<double>(va.camera_yaw_dx_720), 0.0, 6, 0.022, false);
            } else if (va.kind == FishVerifyActionKind::ConfirmedReadyToCast && va.verified_fish_720.has_value()) {
                ++res.fish_verified;
                FishShadow target = *va.verified_fish_720;
                for (int attempt = 0; attempt < cast_ctrl.config().max_align_attempts; ++attempt) {
                    const ChargeCastDecision plan = cast_ctrl.plan_alignment_or_start_charge(target, attempt);
                    if (plan.kind != ChargeCastDecisionKind::YawCameraToAlign) {
                        break;
                    }
                    (void)joy.drag_camera(static_cast<double>(plan.camera_yaw_dx_720), 0.0, 6, 0.022, false);
                    target.cx -= static_cast<int>(std::lround(
                        static_cast<double>(plan.camera_yaw_dx_720) /
                        std::max(0.1, cast_ctrl.config().yaw_gain_dx_per_px)));
                }
                const ChargeCastDecision charge = cast_ctrl.plan_alignment_or_start_charge(target, 99);
                if (charge.kind == ChargeCastDecisionKind::KeepHoldingCast) {
                    const Point cast_pt = resolve_action_tap_point(*ctx.mapper, "rod_cast", {1136, 588});
                    const Point cancel_pt = resolve_action_tap_point(*ctx.mapper, "cast_cancel", {1136, 360});
                    if (ctx.touch->down(VirtualJoystick::kActionContact, cast_pt.x, cast_pt.y)) {
                        int held_ms = 0;
                        bool cancelled = false;
                        while (held_ms < charge.planned_hold_ms && !ctx.should_stop()) {
                            constexpr int kSliceMs = 60;
                            ctx.clock->sleep_s(static_cast<double>(kSliceMs) / 1000.0);
                            held_ms += kSliceMs;
                            BobberState b_state = BobberState::None;
                            std::optional<ReticleClassification> ai_ret;
                            if (ctx.vision != nullptr) {
                                if (auto lcap = ctx.frames->capture(); lcap.ok() && !lcap.value.empty()) {
                                    const ReticleClassifierAI* rai =
                                        (ctx.coastal_ai != nullptr && ctx.coastal_ai->reticle.ready())
                                            ? &ctx.coastal_ai->reticle
                                            : nullptr;
                                    const BobberHit bh = ctx.vision->bobber.detect(lcap.value.view(), *ctx.mapper,
                                                                                   std::nullopt, rai);
                                    b_state = bh.state;
                                    if (bh.ai_used) {
                                        ai_ret = ReticleClassification{bh.ai_label, bh.ai_confidence, bh.ai_probs};
                                    }
                                }
                            }
                            const ChargeCastDecision live =
                                cast_ctrl.evaluate_live_charge(held_ms, charge.planned_hold_ms, b_state, ai_ret);
                            if (live.kind == ChargeCastDecisionKind::ReleaseToCast) {
                                break;
                            }
                            if (live.kind == ChargeCastDecisionKind::SlideToCancel) {
                                (void)ctx.touch->move(VirtualJoystick::kActionContact, cancel_pt.x, cancel_pt.y);
                                ctx.clock->sleep_s(0.04);
                                cancelled = true;
                                break;
                            }
                        }
                        (void)ctx.touch->up(VirtualJoystick::kActionContact);
                        res.active_ocean_side = tracker.active_side();
                        res.elapsed_s = ctx.clock->now_s() - start_s;
                        if (cancelled) {
                            ++res.casts_cancelled;
                            res.outcome = CoastalMicroOutcome::FishCastCancelled;
                            res.message = "land ring detected during charge, cast cancelled cleanly";
                        } else {
                            ++res.casts_released;
                            res.outcome = CoastalMicroOutcome::FishCastTriggered;
                            res.message = "aligned and released mobile charge cast";
                        }
                        return res;
                    }
                }
            }
        }

        // 4. Motion stall tracking on inland ground pixels.
        if (!prev_frame.empty() && tracker.active_side() != OceanSide::None && joy.is_moving()) {
            const double motion = coastal_scene_motion(prev_frame.view(), frame.view(), tracker.active_side());
            stall_ticks = (motion < 1.35) ? (stall_ticks + 1) : 0;
        }
        prev_frame = frame.clone();

        // 5. 2D contour patrol & sprint hysteresis decision.
        CoastalPatrolContext pctx{};
        pctx.walking = true;
        pctx.has_fish_candidate = !fish_720.empty();
        pctx.pier_seen_ticks = pier_state.detected ? 1 : 0;
        pctx.stall_ticks = stall_ticks;

        const CoastalPatrolDecision dec = tracker.step_from_masks(steer_mask.view(), pier_small.view(), pctx);
        if (dec.ocean_lost) {
            ++ocean_lost_streak;
            if (ocean_lost_streak >= 3) {
                joy.release_all();
                res.outcome = CoastalMicroOutcome::OceanLostNeedNav;
                res.active_ocean_side = tracker.active_side();
                res.elapsed_s = ctx.clock->now_s() - start_s;
                res.message = "coastline lost for 3 ticks, hand off to macro coast navigation";
                return res;
            }
            ctx.clock->sleep_s(cfg.tick_interval_s);
            continue;
        }
        ocean_lost_streak = 0;

        // 6. Wooden pier bypass when pier blocks shoreline path.
        if (pier_state.detected && dec.ocean_side != OceanSide::None) {
            const MaskPierBypassStep pstep = compute_mask_pier_bypass_step(
                dec.ocean_side, pier_state, dec.coast, pier_passed_apex);
            if (!is_pier_in_side_front(pier_state)) {
                pier_passed_apex = true;
            }
            if (pstep.stage == MaskPierBypassStage::HandedOffToPatrol) {
                pier_passed_apex = false;
                ++res.obstacle_bypasses;
                res.outcome = CoastalMicroOutcome::ObstacleCleared;
                res.active_ocean_side = dec.ocean_side;
                res.elapsed_s = ctx.clock->now_s() - start_s;
                res.message = "wooden pier bypassed and shoreline reacquired";
                return res;
            }
            (void)joy.step_move(pstep.joystick.angle_rad, pstep.joystick.magnitude, cfg.tick_interval_s, false);
            walk_elapsed_s += cfg.tick_interval_s;
            continue;
        }

        // 7. Stall obstacle escalation: InlandEdgeNudgeMachine -> MainSmoothTurnServo.
        if (stall_ticks >= cfg.stall_trigger_ticks && dec.ocean_side != OceanSide::None) {
            joy.release_move();
            stall_ticks = 0;
            const std::optional<double> player_ocean_dist =
                dec.plan_2d.has_value() ? std::optional<double>(dec.plan_2d->player_ocean_dist_px) : std::nullopt;
            const MainInlandNudgeBudget budget = select_main_inland_nudge_budget(
                cfg.use_contour_2d,
                quick_stall_streak,
                dec.ocean_ratio,
                walk_elapsed_s,
                last_nudge_walk_s,
                dec.coast.ahead_corridor_water_ratio,
                player_ocean_dist);
            if (budget.max_stages > 0 && execute_nudge_sequence(ctx, joy, dec.ocean_side, budget)) {
                last_nudge_walk_s = walk_elapsed_s;
                quick_stall_streak = 0;
                ++res.obstacle_bypasses;
                res.outcome = CoastalMicroOutcome::ObstacleCleared;
                res.active_ocean_side = dec.ocean_side;
                res.elapsed_s = ctx.clock->now_s() - start_s;
                res.message = "reef cleared via closed-loop inland nudge";
                return res;
            }

            ++quick_stall_streak;
            OceanSide flipped = OceanSide::None;
            if (execute_smooth_turn(ctx, joy, dec.ocean_side, &flipped)) {
                tracker.reset(flipped);
                ++res.turnarounds;
                res.outcome = CoastalMicroOutcome::TurnedAround;
                res.active_ocean_side = flipped;
                res.elapsed_s = ctx.clock->now_s() - start_s;
                res.message = "completed S-curve 180-deg coastal turnaround";
                return res;
            }
        }

        // 8. Normal patrol camera yaw & continuous analog joystick drive.
        if (dec.need_pivot) {
            joy.release_move();
            if (dec.camera_yaw_dx != 0) {
                (void)joy.drag_camera(static_cast<double>(dec.camera_yaw_dx), 0.0, 6, 0.022, false);
            } else {
                ctx.clock->sleep_s(cfg.tick_interval_s);
            }
        } else {
            if (dec.camera_yaw_dx != 0) {
                (void)joy.drag_camera(static_cast<double>(dec.camera_yaw_dx), 0.0, 6, 0.020, true);
            }
            (void)joy.step_move(dec.joystick_angle_rad, dec.joystick_magnitude, cfg.tick_interval_s, false);
            walk_elapsed_s += cfg.tick_interval_s;
        }
    }

    joy.release_move();
    res.outcome = CoastalMicroOutcome::SlicePatrolled;
    res.active_ocean_side = tracker.active_side();
    res.elapsed_s = ctx.clock->now_s() - start_s;
    res.message = "bounded coastal micro-slice completed";
    return res;
}

} // namespace petit::coastal
