#include "petit/coastal/coastal_micro_runner.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <utility>
#include <vector>

#include "petit/beach_vision.hpp"
#include "petit/coastal/coastal_obstacle_avoidance.hpp"
#include "petit/coastal/mobile_cast_controller.hpp"
#include "petit/coastal/smooth_turn_servo.hpp"
#include "petit/coastal/tongs_catch_detector.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/tasks_v2.hpp"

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

// 绑定/解绑单次切片期间的外部停止探针，避免 CoastalTouchSession 在切片返回后残留对局部 ctx 的悬空引用。
class ScopedStopProbe {
public:
    ScopedStopProbe(VirtualJoystick& joy, TaskContext& ctx) : joy_(joy) {
        joy_.set_external_stop_probe([&ctx]() { return ctx.should_stop(); });
    }
    ~ScopedStopProbe() noexcept {
        try {
            joy_.set_external_stop_probe(nullptr);
        } catch (...) {
        }
    }

private:
    VirtualJoystick& joy_;
};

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
            joy.release_camera(TouchReleaseReason::StaleFrame);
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
            joy.release_camera(TouchReleaseReason::NormalHold);
            if (out_new_side != nullptr) {
                *out_new_side = st.target_side;
            }
            return true;
        }
        if (st.action == MainSmoothTurnAction::Fallback) {
            joy.release_camera(TouchReleaseReason::SharpTurn);
            if (st.net_yaw_dx() != 0) {
                (void)joy.drag_camera(static_cast<double>(-st.net_yaw_dx()), 0.0, 8, 0.025, false);
            }
            return false;
        }
        if (st.action == MainSmoothTurnAction::Backoff) {
            joy.release_camera(TouchReleaseReason::SharpTurn);
            (void)joy.step_move(VirtualJoystick::kPi * 0.5, 0.70, st.backoff_s, /*release_after=*/true);
            continue;
        }
        if (st.yaw_dx != 0) {
            (void)joy.slew_camera(static_cast<double>(st.yaw_dx), 0.0, /*keep_contact_held=*/true);
        } else {
            ctx.clock->sleep_s(0.05);
        }
    }
    joy.release_camera(TouchReleaseReason::UserStop);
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
    ack.set("ortAllowSpinningDisabled", petit::ort_allow_spinning_disabled());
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

namespace {

// 与 Kotlin PiPipelineDeepMerger.EXCLUDED_SEMANTIC_KEYS 逐字对齐（18 键）。
bool is_excluded_generic_semantic_key(std::string_view key) noexcept {
    static constexpr std::array<std::string_view, 18> kExcludedKeys = {
        "_petit_stamp",
        "timestamp",
        "timestampMs",
        "timestampEpochMs",
        "timestamp_ms",
        "wallTime",
        "wallTimeEpochMs",
        "wall_time",
        "exportedAt",
        "createdAt",
        "updatedAt",
        "configHash",
        "appliedConfigHash",
        "semanticHash",
        "semantic_hash",
        "config_hash",
        "hash",
        "sha256",
    };
    for (const auto excluded : kExcludedKeys) {
        if (key == excluded) {
            return true;
        }
    }
    return false;
}

// 与 Kotlin PiPipelineDeepMerger.SENSITIVE_GENERIC_SEMANTIC_KEYS 对齐：
// 非空敏感字符串在通用 CONFIG_ACK 中统一掩码为 [REDACTED_SECRET]，杜绝明文上 stdout 或入 SQLite。
bool is_sensitive_generic_semantic_key(std::string_view key) noexcept {
    return key == "star_code" || key == "visit_star_code" ||
           key == "custom_codes" || key == "online_codes" || key == "skip_codes";
}

JsonValue sanitize_generic_semantic_value(std::string_view key, JsonValue value) {
    if (is_sensitive_generic_semantic_key(key) && value.is_string() && !value.as_string().empty()) {
        return JsonValue(std::string("[REDACTED_SECRET]"));
    }
    return value;
}

// 递归重建对象与数组以确保任意层级嵌套对象均按 std::map ASCII 升序输出，
// 数值序列化统一复用 JsonValue::dump() 的整数化/有限浮点规则。
JsonValue canonicalize_generic_json_value(const JsonValue& value) {
    if (value.is_object()) {
        JsonValue out = JsonValue::object();
        for (const auto& [k, v] : value.as_object()) {
            out.set(k, canonicalize_generic_json_value(v));
        }
        return out;
    }
    if (value.is_array()) {
        JsonValue out = JsonValue::array();
        for (const auto& item : value.as_array()) {
            out.push_back(canonicalize_generic_json_value(item));
        }
        return out;
    }
    return value;
}

} // namespace

GenericConfigAckV2Result evaluate_generic_config_ack_v2(std::string_view action_name,
                                                        std::string_view custom_action_param_json) {
    GenericConfigAckV2Result result{};
    if (custom_action_param_json.empty()) {
        return result;
    }
    const auto parsed = parse_json(custom_action_param_json);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return result;
    }
    const JsonValue* stamp = parsed.value.find(kPetitStampJsonKey);
    if (stamp == nullptr || !stamp->is_object()) {
        return result;
    }

    const std::string session_id = read_stamp_str(*stamp, "sessionId", "session_id");
    const std::string task_name = read_stamp_str(*stamp, "taskName", "task_name");
    const std::string config_hash = read_stamp_str(*stamp, "configHash", "config_hash");
    if (session_id.empty() || task_name.empty() || config_hash.empty()) {
        return result;
    }

    result.has_stamp = true;
    const std::string task_instance_id = read_stamp_str(*stamp, "taskInstanceId", "task_instance_id");
    const std::string stamp_action = read_stamp_str(*stamp, "action", "action");
    const std::string eff_action = stamp_action.empty() ? std::string(action_name) : stamp_action;
    const std::string expected_sem_hash = read_stamp_str(*stamp, "semanticHash", "semantic_hash");
    int sequence = 0;
    if (const JsonValue* seq_v = stamp->find("sequence"); seq_v != nullptr && seq_v->is_number()) {
        sequence = seq_v->as_int(0);
    }

    JsonValue actual = JsonValue::object();
    std::string summary = eff_action;
    bool first = true;
    for (const auto& [k, v] : parsed.value.as_object()) {
        if (is_excluded_generic_semantic_key(k)) {
            continue;
        }
        JsonValue canon_v =
            sanitize_generic_semantic_value(k, canonicalize_generic_json_value(v));
        summary += first ? ":" : ",";
        first = false;
        summary += k + "=" + (canon_v.is_string() ? canon_v.as_string() : canon_v.dump());
        actual.set(k, std::move(canon_v));
    }
    // 后置写入 action 与 schema_version，确保与 Kotlin buildGenericSemanticSubset 覆写优先级一致。
    actual.set("action", eff_action);
    actual.set("schema_version", 2);

    result.semantic_hash = petit::sha256_hex_lower(actual.dump());
    if (!expected_sem_hash.empty() && expected_sem_hash != result.semantic_hash) {
        result.accepted = false;
        result.reject_code = "CONFIG_SEMANTIC_HASH_MISMATCH";
        result.reject_reason = "Agent generic semanticHash mismatch: expected=" + expected_sem_hash +
                               ", actual=" + result.semantic_hash;
    }

    JsonValue ack = JsonValue::object();
    ack.set("schemaVersion", 2);
    ack.set("sessionId", session_id);
    ack.set("taskInstanceId", task_instance_id);
    ack.set("taskName", task_name);
    ack.set("action", eff_action);
    ack.set("sequence", sequence);
    ack.set("appliedConfigHash", config_hash);
    ack.set("semanticHash", result.semantic_hash);
    ack.set("ortAllowSpinningDisabled", petit::ort_allow_spinning_disabled());
    ack.set("accepted", result.accepted);
    ack.set("rejectCode", result.reject_code);
    ack.set("rejectReason", result.reject_reason);
    ack.set("actualValues", std::move(actual));
    ack.set("appliedSummary", std::move(summary));
    result.ack_line = std::string(kPetitConfigAckPrefix) + ack.dump();
    return result;
}

bool emit_generic_config_ack_v2_if_present(const TaskContext& ctx,
                                           std::string_view action_name,
                                           std::string_view custom_action_param_json) {
    const GenericConfigAckV2Result res = evaluate_generic_config_ack_v2(action_name, custom_action_param_json);
    if (res.has_stamp && !res.ack_line.empty()) {
        ctx.emit_log(res.ack_line);
    }
    return res.accepted;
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
    if (const auto* v = obj.find("preserve_outer_ring_cruise"); v != nullptr && v->is_bool()) {
        cfg.preserve_outer_ring_cruise = v->as_bool(true);
    }
    if (const auto* v = obj.find("jitter_hysteresis_s"); v != nullptr && v->is_number()) {
        cfg.jitter_hysteresis_s = std::clamp(v->as_double(0.36), 0.0, 2.0);
    }
    if (const auto* v = obj.find("stale_frame_limit_s"); v != nullptr && v->is_number()) {
        cfg.stale_frame_limit_s = std::clamp(v->as_double(1.0), 0.1, 10.0);
    }
    if (const auto* v = obj.find("lease_timeout_s"); v != nullptr && v->is_number()) {
        cfg.lease_timeout_s = std::clamp(v->as_double(1.5), 0.2, 10.0);
    }
    if (const auto* v = obj.find("session_id"); v != nullptr && v->is_string()) {
        cfg.session_id = v->as_string();
    }
    if (const auto* v = obj.find("task_instance_id"); v != nullptr && v->is_string()) {
        cfg.task_instance_id = v->as_string();
    }
    if (const auto* v = obj.find("run_id"); v != nullptr && v->is_string()) {
        cfg.run_id = v->as_string();
    }
    if (const auto* v = obj.find("task_generation"); v != nullptr && v->is_number()) {
        cfg.task_generation = static_cast<std::uint64_t>(std::max(0, v->as_int(0)));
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

CoastalTouchSession::CoastalTouchSession(TouchGuard& touch,
                                         const CoordMapper& mapper,
                                         IClock& clock,
                                         CoastalSessionIdentity identity,
                                         double joystick_radius_720)
    : touch_(touch),
      clock_(clock),
      identity_(std::move(identity)),
      joy_(touch, mapper, clock, joystick_radius_720),
      last_heartbeat_s_(clock.now_s()) {
    identity_.lease_timeout_s = std::clamp(identity_.lease_timeout_s, 0.2, 10.0);
}

CoastalTouchSession::~CoastalTouchSession() noexcept {
    // 强制 RAII 清理全部触点，严禁移除析构释放裸留悬空触点。
    lease_active_ = false;
    joy_.release_all(TouchReleaseReason::UserStop);
}

bool CoastalTouchSession::validate_and_renew_lease(const CoastalSessionIdentity& expected,
                                                   double now_s,
                                                   std::string* out_reject_reason) {
    if (!identity_.matches_owner(expected)) {
        // 任务身份或代次变更，立刻强制释放旧触点并拒绝继承持杆。
        lease_active_ = false;
        joy_.release_all(TouchReleaseReason::UserStop);
        if (out_reject_reason != nullptr) {
            *out_reject_reason = "session identity or task_generation mismatch";
        }
        return false;
    }
    if (lease_expired_ || enforce_lease_timeout(now_s)) {
        if (out_reject_reason != nullptr) {
            *out_reject_reason = "touch session lease timeout expired";
        }
        return false;
    }
    if (joy_.is_stop_locked()) {
        if (out_reject_reason != nullptr) {
            *out_reject_reason = "touch session already stop-locked";
        }
        return false;
    }
    last_heartbeat_s_ = now_s;
    lease_active_ = true;
    return true;
}

bool CoastalTouchSession::enforce_lease_timeout(double now_s) noexcept {
    if (!lease_active_) {
        return false;
    }
    const double timeout_s = std::max(0.1, identity_.lease_timeout_s);
    if ((now_s - last_heartbeat_s_) > timeout_s) {
        lease_active_ = false;
        lease_expired_ = true;
        // 租约超时后立刻释放全部触点并锁止，防止滞后切片在恢复前残留 MOVE。
        joy_.stop_and_lock(TouchReleaseReason::StaleFrame);
        return true;
    }
    return false;
}

void CoastalTouchSession::cancel_and_release(TouchReleaseReason reason) noexcept {
    lease_active_ = false;
    joy_.stop_and_lock(reason);
}

void CoastalTouchSession::reset_for_new_generation(CoastalSessionIdentity next_identity, double now_s) noexcept {
    lease_active_ = false;
    lease_expired_ = false;
    joy_.release_all(TouchReleaseReason::UserStop);
    identity_ = std::move(next_identity);
    identity_.lease_timeout_s = std::clamp(identity_.lease_timeout_s, 0.2, 10.0);
    joy_.clear_stop_lock();
    tracker_.reset(OceanSide::None);
    hysteresis_.reset(now_s);
    last_heartbeat_s_ = now_s;
    slice_transitions_ = 0;
}

void CoastalTouchSession::touch_heartbeat(double now_s) noexcept {
    last_heartbeat_s_ = now_s;
    lease_active_ = true;
}

CoastalMicroResult run_coastal_micro_slice(TaskContext& ctx,
                                           const CoastalMicroConfig& cfg,
                                           CoastalTouchSession& session,
                                           const CoastalSessionIdentity* expected_identity) {
    CoastalMicroResult res{};
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        res.ok = false;
        res.outcome = CoastalMicroOutcome::CaptureFailed;
        res.message = "missing TaskContext runtime dependencies";
        return res;
    }

    const double start_s = ctx.clock->now_s();
    if (ctx.should_stop()) {
        (void)ctx.touch->up(VirtualJoystick::kActionContact);
        session.cancel_and_release(TouchReleaseReason::UserStop);
        res.ok = false;
        res.outcome = CoastalMicroOutcome::Stopped;
        res.last_release_reason = TouchReleaseReason::UserStop;
        res.message = "stopped";
        return res;
    }

    if (expected_identity != nullptr) {
        std::string reject_reason;
        if (!session.validate_and_renew_lease(*expected_identity, start_s, &reject_reason)) {
            res.ok = false;
            res.outcome = CoastalMicroOutcome::Stopped;
            res.last_release_reason = session.last_release_reason();
            res.message = reject_reason.empty() ? "session lease rejected" : reject_reason;
            return res;
        }
    } else if (session.enforce_lease_timeout(start_s)) {
        res.ok = false;
        res.outcome = CoastalMicroOutcome::Stopped;
        res.last_release_reason = TouchReleaseReason::StaleFrame;
        res.message = "touch session lease timeout expired";
        return res;
    } else if (session.is_stopped()) {
        res.ok = false;
        res.outcome = CoastalMicroOutcome::Stopped;
        res.last_release_reason = session.last_release_reason();
        res.message = "touch session already stop-locked";
        return res;
    }

    VirtualJoystick& joy = session.joystick();
    ScopedStopProbe stop_probe(joy, ctx);

    PatrolTrackerConfig tracker_cfg = session.tracker().config();
    tracker_cfg.use_contour_2d = cfg.use_contour_2d;
    tracker_cfg.desired_offset_px_720 = cfg.desired_offset_px_720;
    session.tracker().set_config(tracker_cfg);
    if (session.tracker().active_side() == OceanSide::None && cfg.initial_ocean_side != OceanSide::None) {
        session.tracker().reset(cfg.initial_ocean_side);
    }

    VisionHysteresisConfig hcfg{};
    hcfg.jitter_hysteresis_s = cfg.jitter_hysteresis_s;
    hcfg.stale_frame_limit_s = cfg.stale_frame_limit_s;
    hcfg.max_jitter_ticks = 2; // 第 3 拍持续丢海进入 StaleExpired，兼容 V9 3 拍丢海移交契约。
    session.hysteresis().set_config(hcfg);

    TongsCatchDetector tongs_det;
    if (cfg.enable_tongs && ctx.resolver != nullptr) {
        (void)tongs_det.load_from_resolver(*ctx.resolver);
    }

    MobileChargeCastController cast_ctrl;
    double walk_elapsed_s = 0.0;
    double last_nudge_walk_s = -999.0;
    int stall_ticks = 0;
    int quick_stall_streak = 0;
    int ocean_lost_streak = 0;
    int idle_cam_ticks = 0;
    bool pier_bypass_active = false;
    bool pier_passed_apex = false;
    LobsterWarningPauseGuard lobster_warn_guard{};
    Image prev_frame;

    while (true) {
        if (ctx.should_stop() || joy.is_stop_locked()) {
            (void)ctx.touch->up(VirtualJoystick::kActionContact);
            session.cancel_and_release(TouchReleaseReason::UserStop);
            res.ok = false;
            res.outcome = CoastalMicroOutcome::Stopped;
            res.active_ocean_side = session.tracker().active_side();
            res.elapsed_s = ctx.clock->now_s() - start_s;
            res.last_release_reason = TouchReleaseReason::UserStop;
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
            session.cancel_and_release(TouchReleaseReason::StaleFrame);
            res.ok = false;
            res.outcome = CoastalMicroOutcome::CaptureFailed;
            res.elapsed_s = ctx.clock->now_s() - start_s;
            res.last_release_reason = TouchReleaseReason::StaleFrame;
            res.message = cap.error.empty() ? "frame capture failed" : cap.error;
            return res;
        }
        const Image& frame = cap.value;
        ++res.ticks_executed;
        session.touch_heartbeat(now_s);

        // 1. 海岸分割与赶海 15 类检测前置（严守串行与 thermal_infer_stride 节流）：
        //    赶海模式下若存在 {6, 9} 龙虾/海螯虾警戒姿态，优先停步勿出钳；同时用 class 14 礁岩 4px 擦除 deep_ocean。
        const int eff_stride = std::clamp(cfg.thermal_infer_stride, 1, 6);
        const bool allow_onnx_this_tick = cfg.use_onnx && (((res.ticks_executed - 1) % eff_stride) == 0);
        const bool is_beachcombing_mode = (cfg.mode == CoastalMicroMode::BeachcombingSlice);
        const CoastalSegmenterAI* seg_ai =
            (allow_onnx_this_tick && ctx.coastal_ai != nullptr && ctx.coastal_ai->segmenter.ready())
                ? &ctx.coastal_ai->segmenter
                : nullptr;
        const BeachSegmenterAI* beach_seg_ai =
            (allow_onnx_this_tick && ctx.coastal_ai != nullptr && ctx.coastal_ai->beach_seg.ready())
                ? &ctx.coastal_ai->beach_seg
                : nullptr;
        // 11e P1b：赶海微步模式下按需懒加载 15 类全图/裁窗双检测器。
        if (is_beachcombing_mode && allow_onnx_this_tick && ctx.coastal_ai != nullptr && ctx.resolver != nullptr &&
            (!ctx.coastal_ai->beach_det.ready() || !ctx.coastal_ai->beach_crop_det.ready())) {
            if (ctx.coastal_ai->load_report().beachcombing_det.filename.empty() &&
                ctx.coastal_ai->load_report().beachcombing_det.fallback_reason.empty()) {
                (void)ctx.coastal_ai->ensure_beachcombing_detectors_loaded(*ctx.resolver);
            }
        }
        const BeachDetectorAI* beach_det_ai =
            (is_beachcombing_mode && allow_onnx_this_tick && ctx.coastal_ai != nullptr &&
             ctx.coastal_ai->beach_det.ready())
                ? &ctx.coastal_ai->beach_det
                : nullptr;
        const BeachDetectorAI* beach_crop_ai =
            (is_beachcombing_mode && allow_onnx_this_tick && ctx.coastal_ai != nullptr &&
             ctx.coastal_ai->beach_crop_det.ready())
                ? &ctx.coastal_ai->beach_crop_det
                : nullptr;

        BeachTargetPlan beach_plan{};
        CoastalSceneSegment cached_beach_scene{};
        bool has_precomputed_scene = false;
        if (beach_det_ai != nullptr) {
            if (seg_ai != nullptr) {
                cached_beach_scene = segment_coastal_scene(frame.view(), seg_ai, ctx.mapper, /*allow_onnx=*/true,
                                                           beach_seg_ai, /*force_beach_seg=*/true);
            } else {
                cached_beach_scene.ocean = segment_open_ocean(frame.view(), ctx.mapper);
                cached_beach_scene.ocean.mask_small =
                    CoastalContourTracker::apply_mobile_hud_mask(cached_beach_scene.ocean.mask_small.view(), ctx.mapper);
                cached_beach_scene.raw_deep_mask_small = cached_beach_scene.ocean.mask_small.clone();
                cached_beach_scene.raw_deep_ocean_ratio = cached_beach_scene.ocean.ocean_ratio;
                cached_beach_scene.pier_mask_small =
                    segment_wooden_pier(frame.view(), cached_beach_scene.ocean.mask_small.view());
            }
            beach_plan = evaluate_beachcombing_frame(frame.view(), cached_beach_scene, beach_det_ai, beach_crop_ai,
                                                     ctx.mapper);
            has_precomputed_scene = true;
            // 仅当近距 {6, 9} 警戒（<=280px@720p）且连续停等未超过 4.5s 时停步等待，超时带 3.0s 冷却绕离。
            const bool has_near_warning = beach_plan.has_lobster_warning && beach_plan.active_warning.has_value();
            if (lobster_warn_guard.should_pause(now_s, has_near_warning)) {
                joy.release_camera(TouchReleaseReason::Interact);
                joy.release_move(TouchReleaseReason::Interact);
                ctx.clock->sleep_s(cfg.tick_interval_s);
                continue;
            }
        }

        // 1b. 黄色赶海钳图标检测。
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
                joy.release_camera(TouchReleaseReason::Interact);
                joy.release_move(TouchReleaseReason::Interact);
                const Point act_pt = resolve_action_tap_point(*ctx.mapper, "rod_cast", {1136, 588});
                (void)joy.tap_action(act_pt, 0.06, /*resume_move=*/false);
                ++res.tongs_caught;
                res.outcome = CoastalMicroOutcome::TongsCaught;
                res.active_ocean_side = session.tracker().active_side();
                res.elapsed_s = ctx.clock->now_s() - start_s;
                res.last_release_reason = TouchReleaseReason::Interact;
                res.message = "yellow tongs prompt caught";
                return res;
            }
        }

        // 2. 海岸海面与木栈桥分割（若赶海检测分支已前算则零重复推理直接复用）。
        CoastalSceneSegment cs{};
        OceanSegmentResult ocean_seg;
        Image pier_small;
        if (has_precomputed_scene) {
            cs = cached_beach_scene;
            ocean_seg = cs.ocean;
            pier_small = cs.pier_mask_small;
        } else if (seg_ai != nullptr) {
            cs = segment_coastal_scene(frame.view(), seg_ai, ctx.mapper, /*allow_onnx=*/true,
                                       beach_seg_ai, /*force_beach_seg=*/is_beachcombing_mode);
            ocean_seg = cs.ocean;
            pier_small = cs.pier_mask_small;
        } else {
            ocean_seg = segment_open_ocean(frame.view(), ctx.mapper);
            ocean_seg.mask_small = CoastalContourTracker::apply_mobile_hud_mask(ocean_seg.mask_small.view(), ctx.mapper);
            pier_small = segment_wooden_pier(frame.view(), ocean_seg.mask_small.view());
            cs.ocean = ocean_seg;
            cs.raw_deep_mask_small = ocean_seg.used_tidal_branch
                                         ? ocean_seg.pre_tidal_mask_small.clone()
                                         : ocean_seg.mask_small.clone();
            cs.raw_deep_ocean_ratio = ocean_seg.used_tidal_branch
                                          ? ocean_seg.pre_tidal_ocean_ratio
                                          : ocean_seg.ocean_ratio;
            cs.used_tidal_fallback = ocean_seg.used_tidal_branch;
            cs.pier_mask_small = pier_small.clone();
        }

        const Image raw_steer_mask = extend_ocean_with_surf(frame.view(), ocean_seg.mask_small.view(), pier_small.view());
        const Image steer_mask = CoastalContourTracker::apply_mobile_hud_mask(raw_steer_mask.view(), ctx.mapper);
        const PierObstacleState pier_state = analyze_pier_obstacle(pier_small.view());

        // 3. 钓鱼模式（patrol_only=true 时完全跳过，保持正常钓鱼既有逻辑不变）。
        std::vector<FishShadow> fish_720;
        if (!cfg.patrol_only && cfg.mode == CoastalMicroMode::FishingSlice && ocean_seg.ocean_ratio >= 0.08) {
            const FishDetectorOnnx* fish_ai =
                (allow_onnx_this_tick && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
                    ? &ctx.coastal_ai->fish
                    : nullptr;
            const OceanSegmentResult fish_ocean = build_fish_shadow_ocean_mask(cs);
            const Image fish_excl = build_coastal_non_fish_exclusion_mask(cs, frame.view(), ctx.mapper);
            const auto raw_fish = detect_fish_shadows(frame.view(),
                                                      *ctx.mapper,
                                                      &fish_ocean,
                                                      ctx.fish_detector,
                                                      allow_onnx_this_tick,
                                                      std::nullopt,
                                                      cfg.target_quality,
                                                      fish_ai,
                                                      pier_small.view(),
                                                      fish_excl.view());
            for (const FishShadow& rf : raw_fish) {
                const FishShadow f720 = to_fish_720(rf, *ctx.mapper);
                if (is_reachable_coastal_fish_720(f720)) {
                    fish_720.push_back(f720);
                }
            }
        }

        if (!fish_720.empty() && session.tracker().active_side() != OceanSide::None) {
            joy.release_camera(TouchReleaseReason::Interact);
            joy.release_move(TouchReleaseReason::Interact);
            MultiAngleFishVerifier verifier(session.tracker().active_side(), fish_720.front(), cfg.target_quality);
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
                const FishDetectorOnnx* verify_fish_ai =
                    (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
                        ? &ctx.coastal_ai->fish
                        : nullptr;
                OceanSegmentResult verify_ocean{};
                Image verify_pier;
                Image verify_excl;
                const OceanSegmentResult* verify_ocean_ptr = nullptr;
                if (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->segmenter.ready()) {
                    const BeachSegmenterAI* verify_beach_seg =
                        ctx.coastal_ai->beach_seg.ready() ? &ctx.coastal_ai->beach_seg : nullptr;
                    const CoastalSceneSegment vscene =
                        segment_coastal_scene(vcap.value.view(), &ctx.coastal_ai->segmenter, ctx.mapper,
                                              /*allow_onnx=*/true, verify_beach_seg, /*force_beach_seg=*/false);
                    verify_ocean = build_fish_shadow_ocean_mask(vscene);
                    verify_ocean.mask_small =
                        CoastalContourTracker::apply_mobile_hud_mask(verify_ocean.mask_small.view(), ctx.mapper);
                    verify_pier = vscene.pier_mask_small;
                    verify_excl = build_coastal_non_fish_exclusion_mask(vscene, vcap.value.view(), ctx.mapper);
                    verify_ocean_ptr = &verify_ocean;
                } else {
                    const CoastalSceneSegment vscene =
                        segment_coastal_scene(vcap.value.view(), nullptr, ctx.mapper, /*allow_onnx=*/false);
                    verify_ocean = build_fish_shadow_ocean_mask(vscene);
                    verify_ocean.mask_small =
                        CoastalContourTracker::apply_mobile_hud_mask(verify_ocean.mask_small.view(), ctx.mapper);
                    verify_pier = vscene.pier_mask_small;
                    verify_excl = build_coastal_non_fish_exclusion_mask(vscene, vcap.value.view(), ctx.mapper);
                    verify_ocean_ptr = &verify_ocean;
                }
                const auto vraw = detect_fish_shadows(vcap.value.view(),
                                                      *ctx.mapper,
                                                      verify_ocean_ptr,
                                                      ctx.fish_detector,
                                                      cfg.use_onnx,
                                                      std::nullopt,
                                                      cfg.target_quality,
                                                      verify_fish_ai,
                                                      verify_pier.view(),
                                                      verify_excl.view());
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
                        while (held_ms < charge.planned_hold_ms && !ctx.should_stop() && !joy.is_stop_locked()) {
                            constexpr int kSliceMs = 60;
                            ctx.clock->sleep_s(static_cast<double>(kSliceMs) / 1000.0);
                            held_ms += kSliceMs;
                            BobberState b_state = BobberState::None;
                            std::optional<ReticleClassification> ai_ret;
                            if (ctx.vision != nullptr) {
                                if (auto lcap = ctx.frames->capture(); lcap.ok() && !lcap.value.empty()) {
                                    const ReticleClassifierAI* rai =
                                        (cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->reticle.ready())
                                            ? &ctx.coastal_ai->reticle
                                            : nullptr;
                                    const BobberHit bh = ctx.vision->bobber.detect(lcap.value.view(), *ctx.mapper,
                                                                                   std::nullopt, rai, cfg.use_onnx);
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
                        res.active_ocean_side = session.tracker().active_side();
                        res.elapsed_s = ctx.clock->now_s() - start_s;
                        if (ctx.should_stop() || joy.is_stop_locked()) {
                            session.cancel_and_release(TouchReleaseReason::UserStop);
                            res.ok = false;
                            res.outcome = CoastalMicroOutcome::Stopped;
                            res.last_release_reason = TouchReleaseReason::UserStop;
                            res.message = "stopped during charge cast";
                            return res;
                        }
                        res.last_release_reason = TouchReleaseReason::Interact;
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

        // 4. 陆地帧差运动停滞检测。
        if (!prev_frame.empty() && session.tracker().active_side() != OceanSide::None && joy.is_moving()) {
            const double motion = coastal_scene_motion(prev_frame.view(), frame.view(), session.tracker().active_side());
            stall_ticks = (motion < 1.35) ? (stall_ticks + 1) : 0;
        }
        prev_frame = frame.clone();

        // 5. 2D 海岸轮廓巡逻、抖动迟滞与帧龄过期守卫。
        CoastalPatrolContext pctx{};
        pctx.walking = true;
        pctx.has_fish_candidate = !fish_720.empty();
        pctx.pier_seen_ticks = pier_state.detected ? 1 : 0;
        pctx.stall_ticks = stall_ticks;

        const CoastalPatrolDecision dec = session.tracker().step_from_masks(steer_mask.view(), pier_small.view(), pctx);
        const VisionTrustState trust =
            session.hysteresis().evaluate(now_s, joy.frame_age_ms() / 1000.0, !dec.ocean_lost);

        if (dec.ocean_lost || trust == VisionTrustState::StaleExpired) {
            ++ocean_lost_streak;
            if (trust == VisionTrustState::StaleExpired || ocean_lost_streak >= 3) {
                session.cancel_and_release(TouchReleaseReason::StaleFrame);
                res.outcome = CoastalMicroOutcome::OceanLostNeedNav;
                res.active_ocean_side = session.tracker().active_side();
                res.elapsed_s = ctx.clock->now_s() - start_s;
                res.last_release_reason = TouchReleaseReason::StaleFrame;
                res.message = "coastline lost or stale frame exceeded limit, released all contacts";
                return res;
            }
            // 短时识别抖动（JitterHold）：若正在推杆则保持当前外圈方向不断触，防止单帧噪声触发误松杆。
            if (joy.is_moving() && joy.is_multitouch()) {
                CruiseControlOptions hold_opts{};
                hold_opts.enforce_outer_ring = cfg.preserve_outer_ring_cruise;
                hold_opts.sprint_requested = joy.sprinting_state();
                (void)joy.step_cruise(joy.current_angle_rad(), cfg.tick_interval_s, hold_opts, /*release_after=*/false);
            } else {
                ctx.clock->sleep_s(cfg.tick_interval_s);
            }
            continue;
        }
        ocean_lost_streak = 0;

        // 6. 木栈桥绕行（保持连续外圈持杆不断触，覆盖 in_no_go_zone 并在绕过顶角后完整跑完归岸移交）。
        const bool pier_in_hazard = pier_state.in_no_go_zone || pier_state.detected;
        if ((pier_in_hazard || pier_bypass_active) && dec.ocean_side != OceanSide::None) {
            pier_bypass_active = true;
            if (!is_pier_in_side_front(pier_state)) {
                pier_passed_apex = true;
            }
            const MaskPierBypassStep pstep = compute_mask_pier_bypass_step(
                dec.ocean_side, pier_state, dec.coast, pier_passed_apex);
            if (pstep.stage == MaskPierBypassStage::HandedOffToPatrol) {
                pier_bypass_active = false;
                pier_passed_apex = false;
                ++res.obstacle_bypasses;
                res.outcome = CoastalMicroOutcome::ObstacleCleared;
                res.active_ocean_side = dec.ocean_side;
                res.elapsed_s = ctx.clock->now_s() - start_s;
                res.move_held_across_slice = session.is_holding_move();
                res.last_release_reason = joy.last_release_reason();
                res.message = "wooden pier bypassed and shoreline reacquired";
                return res;
            }
            CruiseControlOptions bypass_opts{};
            bypass_opts.enforce_outer_ring = cfg.preserve_outer_ring_cruise;
            bypass_opts.sprint_requested = false;
            (void)joy.step_cruise(pstep.joystick.angle_rad, cfg.tick_interval_s, bypass_opts, /*release_after=*/false);
            walk_elapsed_s += cfg.tick_interval_s;
            continue;
        }

        // 7. 卡滞升级：显式 SharpTurn 释放后走内陆绕障 -> S-curve 180° 掉头。
        if (stall_ticks >= cfg.stall_trigger_ticks && dec.ocean_side != OceanSide::None) {
            joy.release_camera(TouchReleaseReason::SharpTurn);
            joy.release_move(TouchReleaseReason::SharpTurn);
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
                res.last_release_reason = TouchReleaseReason::SharpTurn;
                res.message = "reef cleared via closed-loop inland nudge";
                return res;
            }

            ++quick_stall_streak;
            OceanSide flipped = OceanSide::None;
            if (execute_smooth_turn(ctx, joy, dec.ocean_side, &flipped)) {
                session.tracker().reset(flipped);
                ++res.turnarounds;
                res.outcome = CoastalMicroOutcome::TurnedAround;
                res.active_ocean_side = flipped;
                res.elapsed_s = ctx.clock->now_s() - start_s;
                res.last_release_reason = TouchReleaseReason::SharpTurn;
                res.message = "completed S-curve 180-deg coastal turnaround";
                return res;
            }
        }

        // 8. 正常巡航：小幅同向镜头修正合并在 contact 1 内 + 移动指 contact 0 持续外圈满推 >=95%。
        if (dec.need_pivot) {
            joy.release_move(TouchReleaseReason::SharpTurn);
            if (dec.camera_yaw_dx != 0) {
                (void)joy.slew_camera(static_cast<double>(dec.camera_yaw_dx), 0.0, /*keep_contact_held=*/false);
            } else {
                ctx.clock->sleep_s(cfg.tick_interval_s);
            }
        } else {
            if (dec.camera_yaw_dx != 0) {
                idle_cam_ticks = 0;
                (void)joy.slew_camera(static_cast<double>(dec.camera_yaw_dx), 0.0, /*keep_contact_held=*/true);
            } else if (joy.is_camera_held() && ++idle_cam_ticks >= 2) {
                joy.release_camera(TouchReleaseReason::NormalHold);
                idle_cam_ticks = 0;
            }
            CruiseControlOptions cruise_opts{};
            cruise_opts.enforce_outer_ring = cfg.preserve_outer_ring_cruise;
            // 疾跑状态独立显式记录，严禁通过把非疾跑降为 0.6316 内圈幅度导致巡航减速。
            cruise_opts.sprint_requested = dec.sprinting;
            (void)joy.step_cruise(dec.joystick_angle_rad, cfg.tick_interval_s, cruise_opts, /*release_after=*/false);
            walk_elapsed_s += cfg.tick_interval_s;
        }
    }

    // 同向切片正常完成：释放闲置镜头指，保留受控会话内的移动指持杆所有权供下一切片无缝衔接。
    joy.release_camera(TouchReleaseReason::NormalHold);
    session.touch_heartbeat(ctx.clock->now_s());
    session.record_slice_transition();

    res.outcome = CoastalMicroOutcome::SlicePatrolled;
    res.active_ocean_side = session.tracker().active_side();
    res.elapsed_s = ctx.clock->now_s() - start_s;
    res.move_held_across_slice = session.is_holding_move();
    res.last_release_reason = joy.last_release_reason();
    res.message = "bounded coastal micro-slice completed";
    return res;
}

CoastalMicroResult run_coastal_micro_slice(TaskContext& ctx, const CoastalMicroConfig& cfg) {
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        CoastalMicroResult res{};
        res.ok = false;
        res.outcome = CoastalMicroOutcome::CaptureFailed;
        res.message = "missing TaskContext runtime dependencies";
        return res;
    }
    CoastalSessionIdentity local_id{};
    local_id.session_id = cfg.session_id.empty() ? "ephemeral" : cfg.session_id;
    local_id.task_instance_id = cfg.task_instance_id;
    local_id.run_id = cfg.run_id;
    local_id.task_generation = (cfg.task_generation == 0) ? 1 : cfg.task_generation;
    local_id.lease_timeout_s = cfg.lease_timeout_s;

    CoastalTouchSession local_session(*ctx.touch, *ctx.mapper, *ctx.clock, local_id);
    CoastalMicroResult res = run_coastal_micro_slice(ctx, cfg, local_session, &local_id);
    // 单切片独立入口离开时由 RAII 会话强制释放所有触点，保持既有 V9 单测无悬空触点行为。
    local_session.joystick().release_all(TouchReleaseReason::UserStop);
    res.move_held_across_slice = false;
    return res;
}

} // namespace petit::coastal
