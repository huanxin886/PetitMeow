#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../task_internal.hpp"
#include "petit/common/json/json_extract.hpp"
#include "petit/common/math/angle.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/start_point_navigator.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/runtime_file_utils.hpp"

namespace petit {
namespace nav {

double flower_side_facing_angle(double heading_rad, int side_sign) noexcept {
    if (side_sign == 0) return petit::common::wrap_rad_pi(heading_rad);
    const double delta = (side_sign < 0) ? (-petit::common::kPi * 0.5) : (petit::common::kPi * 0.5);
    return petit::common::wrap_rad_pi(heading_rad + delta);
}

WhiteLineNavConfig build_flower_picking_nav_config(const AutoFlowerPickingConfig& cfg) {
    const bool patrol_only = cfg.patrol_only || cfg.harvest_sides == "none";
    WhiteLineNavConfig nav_cfg{};
    nav_cfg.task_label = patrol_only ? "白线自动采花（仅寻路）" : "白线自动采花";
    nav_cfg.line_detector = cfg.line_detector;
    nav_cfg.dead_end_mode = cfg.dead_end_mode;
    nav_cfg.auto_lock_pitch = true;
    nav_cfg.auto_jump = cfg.auto_jump;
    nav_cfg.wood_stations = false;
    nav_cfg.continuous_cruise = true;
    nav_cfg.server_minute = cfg.now_epoch_sec_override > 0
                                ? common::utc8_minute_of_day(cfg.now_epoch_sec_override)
                                : -1;
    nav_cfg.sunrise = cfg.sunrise;
    nav_cfg.sunset = cfg.sunset;
    nav_cfg.max_total_minutes = cfg.max_total_minutes;
    nav_cfg.max_steps = cfg.max_steps;
    nav_cfg.hot_reload_path = "/data/local/tmp/petit_flower_tuning.json";
    nav_cfg.profile_rel_path = "task_profiles/flower.json";
    nav_cfg.profile_section = "white_line";
    return nav_cfg;
}

AutoFlowerPickingConfig AutoFlowerPickingConfig::from_json(std::string_view json_text) {
    AutoFlowerPickingConfig cfg{};
    if (json_text.empty()) return cfg;
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        cfg.valid = false;
        return cfg;
    }
    cfg.has_inline_override = true;
    cfg.inline_override_json = std::string(json_text);
    const JsonValue& o = parsed.value;
    cfg.nav_mode = common::json_string(o, "nav_mode", cfg.nav_mode);
    if (cfg.nav_mode != "white_line" && cfg.nav_mode != "map_patrol") {
        cfg.valid = false;
    }
    cfg.map_nav_to_start = common::json_bool(o, "map_nav_to_start", cfg.map_nav_to_start);
    cfg.init_start_point = common::json_bool(o, "init_start_point", cfg.init_start_point);
    if (const auto* cd = o.find("map_checkpoint_density")) {
        if (!cd->is_string() || !is_valid_map_checkpoint_density(cd->as_string())) {
            cfg.valid = false;
        } else {
            cfg.map_checkpoint_density = common::to_lower_ascii(cd->as_string());
        }
    }
    if (const auto* mt = o.find("map_nav_timeout_s")) {
        if (!mt->is_number()) {
            cfg.valid = false;
        } else {
            const double t = mt->as_double(90.0);
            if (!std::isfinite(t) || t < 15.0 || t > 600.0) {
                cfg.valid = false;
            } else {
                cfg.map_nav_timeout_s = t;
            }
        }
    }
    cfg.island_id = common::json_string(o, "island_id", cfg.island_id);
    cfg.line_detector = common::json_string(o, "line_detector", cfg.line_detector);
    cfg.harvest_sides = common::json_string(o, "harvest_sides", cfg.harvest_sides);
    cfg.patrol_only = common::json_bool(o, "patrol_only", cfg.patrol_only);
    cfg.steps_per_stop = common::json_int(o, "steps_per_stop", cfg.steps_per_stop);
    cfg.hold_pickup_seconds = common::json_double(o, "hold_pickup_seconds", cfg.hold_pickup_seconds);
    cfg.max_total_minutes = common::json_double(o, "max_total_minutes", cfg.max_total_minutes);
    cfg.max_steps = common::json_int(o, "max_steps", cfg.max_steps);
    cfg.max_harvests = common::json_int(o, "max_harvests", cfg.max_harvests);
    cfg.dead_end_mode = common::json_string(o, "dead_end_mode", cfg.dead_end_mode);
    cfg.auto_jump = common::json_bool(o, "auto_jump", cfg.auto_jump);
    cfg.now_epoch_sec_override = common::json_int64(o, "now_epoch_sec_override", 0);
    if (const auto* v = o.find("sun_hours")) {
        int sr = cfg.sunrise;
        int ss = cfg.sunset;
        if (v->is_string() && common::parse_sun_hours_hhmm(v->as_string(), sr, ss)) {
            cfg.sunrise = sr;
            cfg.sunset = ss;
        } else {
            cfg.valid = false;
        }
    }
    return cfg;
}

} // namespace nav

namespace {

using Config = nav::AutoFlowerPickingConfig;

struct FlowerRuntimeParams {
    double side_turn_radius = 0.42;
    double side_turn_duration_s = 0.08;
    double post_pickup_wait_s = 0.35;
    double side_settle_wait_s = 0.18;
    double realign_mag = 0.38;
    double realign_dur_s = 0.06;
    double realign_wait_s = 0.08;
};

void apply_flower_profile_fields(const FlowerPickingProfile& prof,
                                 Config& cfg,
                                 FlowerRuntimeParams* rt = nullptr) {
    cfg.patrol_only = prof.patrol_only;
    cfg.harvest_sides = prof.harvest_sides;
    cfg.steps_per_stop = prof.steps_per_stop;
    cfg.hold_pickup_seconds = prof.hold_pickup_seconds;
    cfg.max_steps = prof.max_steps;
    cfg.max_harvests = prof.max_harvests;
    cfg.dead_end_mode = prof.dead_end_mode;
    if (rt != nullptr) {
        rt->side_turn_radius = prof.side_turn_radius;
        rt->side_turn_duration_s = prof.side_turn_duration_s;
        rt->post_pickup_wait_s = prof.post_pickup_wait_s;
        rt->side_settle_wait_s = prof.side_settle_wait_s;
        rt->realign_mag = prof.realign_mag;
        rt->realign_dur_s = prof.realign_dur_s;
        rt->realign_wait_s = prof.realign_wait_s;
    }
}

void apply_flower_tuning_json_fields(const JsonValue& o,
                                     Config& cfg,
                                     FlowerRuntimeParams* rt = nullptr) {
    cfg.patrol_only = common::json_bool(o, "patrol_only", cfg.patrol_only);
    const std::string sides = common::json_string(o, "harvest_sides", cfg.harvest_sides);
    if (sides == "both" || sides == "left" || sides == "right" || sides == "none") {
        cfg.harvest_sides = sides;
    }
    cfg.steps_per_stop = std::clamp(common::json_int(o, "steps_per_stop", cfg.steps_per_stop), 1, 6);
    cfg.hold_pickup_seconds =
        std::clamp(common::json_double(o, "hold_pickup_seconds", cfg.hold_pickup_seconds), 0.35, 1.50);
    cfg.max_steps = std::max(0, common::json_int(o, "max_steps", cfg.max_steps));
    cfg.max_harvests = std::max(0, common::json_int(o, "max_harvests", cfg.max_harvests));
    const std::string dead_end = common::json_string(o, "dead_end_mode", cfg.dead_end_mode);
    if (dead_end == "stop" || dead_end == "uturn" || dead_end == "loop") {
        cfg.dead_end_mode = dead_end;
    }
    if (rt != nullptr) {
        rt->side_turn_radius = std::clamp(common::json_double(o, "side_turn_radius", rt->side_turn_radius), 0.15, 0.85);
        rt->side_turn_duration_s =
            std::clamp(common::json_double(o, "side_turn_duration_s", rt->side_turn_duration_s), 0.03, 0.25);
        rt->post_pickup_wait_s =
            std::clamp(common::json_double(o, "post_pickup_wait_s", rt->post_pickup_wait_s), 0.05, 1.50);
        rt->side_settle_wait_s =
            std::clamp(common::json_double(o, "side_settle_wait_s", rt->side_settle_wait_s), 0.05, 1.00);
        rt->realign_mag = std::clamp(common::json_double(o, "realign_mag", rt->realign_mag), 0.15, 0.85);
        rt->realign_dur_s = std::clamp(common::json_double(o, "realign_dur_s", rt->realign_dur_s), 0.02, 0.30);
        rt->realign_wait_s = std::clamp(common::json_double(o, "realign_wait_s", rt->realign_wait_s), 0.02, 0.50);
    }
}

// 纯业务钩子：将白线寻路、全时段感知、持续巡航、拐角转镜、防卡与判尽头 100% 委托给 WhiteLineNavigator
class FlowerPickHooks final : public nav::IWhiteLineTaskHooks {
public:
    FlowerPickHooks(TaskContext& c, Config& config)
        : ctx(c),
          cfg(config),
          width(c.mapper->frame_width()),
          height(c.mapper->frame_height()),
          deadline(c.clock->now_s() + 60.0 * cfg.max_total_minutes) {}

    bool is_patrol_only() const noexcept {
        return cfg.patrol_only || cfg.harvest_sides == "none";
    }

    int harvests() const noexcept { return total_harvests; }

    void apply_profile(const FlowerPickingProfile& prof) {
        FlowerRuntimeParams rt{side_turn_radius, side_turn_duration_s, post_pickup_wait_s,
                               side_settle_wait_s, realign_mag, realign_dur_s, realign_wait_s};
        apply_flower_profile_fields(prof, cfg, &rt);
        side_turn_radius = rt.side_turn_radius;
        side_turn_duration_s = rt.side_turn_duration_s;
        post_pickup_wait_s = rt.post_pickup_wait_s;
        side_settle_wait_s = rt.side_settle_wait_s;
        realign_mag = rt.realign_mag;
        realign_dur_s = rt.realign_dur_s;
        realign_wait_s = rt.realign_wait_s;
    }

    void apply_tuning_json(const JsonValue& o) {
        FlowerRuntimeParams rt{side_turn_radius, side_turn_duration_s, post_pickup_wait_s,
                               side_settle_wait_s, realign_mag, realign_dur_s, realign_wait_s};
        apply_flower_tuning_json_fields(o, cfg, &rt);
        side_turn_radius = rt.side_turn_radius;
        side_turn_duration_s = rt.side_turn_duration_s;
        post_pickup_wait_s = rt.post_pickup_wait_s;
        side_settle_wait_s = rt.side_settle_wait_s;
        realign_mag = rt.realign_mag;
        realign_dur_s = rt.realign_dur_s;
        realign_wait_s = rt.realign_wait_s;
    }

    nav::WhiteLineHookResult on_start_ready(Image& frame,
                                            const nav::WhiteLineSnapshot& snap,
                                            VirtualJoystick& joy) override {
        if (is_patrol_only()) return {};
        (void)harvest_current_stop(frame, snap.route.heading, joy);
        if (cfg.max_harvests > 0 && total_harvests >= cfg.max_harvests) {
            return {nav::HookDecision::Complete, "已达目标采花次数上限"};
        }
        return {};
    }

    nav::WhiteLineHookResult on_step_progress(int forward_steps,
                                              const nav::WhiteLineSnapshot& /*snap*/) override {
        last_forward_steps = forward_steps;
        if (is_patrol_only()) return {};
        if (++steps_since_harvest >= cfg.steps_per_stop) {
            return {nav::HookDecision::PauseAndAct, ""};
        }
        return {};
    }

    nav::WhiteLineHookResult on_pause_act(Image& frame,
                                          double heading,
                                          VirtualJoystick& joy) override {
        steps_since_harvest = 0;
        if (is_patrol_only()) return {};
        (void)harvest_current_stop(frame, heading, joy);
        if (cfg.max_harvests > 0 && total_harvests >= cfg.max_harvests) {
            return {nav::HookDecision::Complete, "已达目标采花次数上限"};
        }
        return {};
    }

    nav::WhiteLineHookResult on_corner_before_turn(Image& frame,
                                                   double heading,
                                                   VirtualJoystick& joy) override {
        if (is_patrol_only() || steps_since_harvest <= 0) return {};
        steps_since_harvest = 0;
        (void)harvest_current_stop(frame, heading, joy);
        if (cfg.max_harvests > 0 && total_harvests >= cfg.max_harvests) {
            return {nav::HookDecision::Complete, "已达目标采花次数上限"};
        }
        return {};
    }

    nav::WhiteLineHookResult on_dead_end(int /*uturn_count*/,
                                         Image& frame,
                                         double heading,
                                         VirtualJoystick& joy) override {
        if (!is_patrol_only() && steps_since_harvest > 0) {
            steps_since_harvest = 0;
            (void)harvest_current_stop(frame, heading, joy);
        }
        return {};
    }

    bool harvest_stop(Image& frame, double line_heading, VirtualJoystick& joy) {
        return harvest_current_stop(frame, line_heading, joy);
    }

private:
    bool stopped() const { return ctx.should_stop() || ctx.clock->now_s() >= deadline; }
    void wait(double s) { ctx.clock->sleep_s(s); }

    Image capture() {
        auto f = ctx.frames->capture();
        if (!f.ok() || f.value.empty() || f.value.width() != width || f.value.height() != height) {
            return {};
        }
        return std::move(f.value);
    }

    std::optional<Rect> find_pickup_pill(const ImageView& frame) {
        if (!ctx.ocr || stopped()) return std::nullopt;
        for (const Rect& box : PickupDetector::detect_dark_interact_pills(frame, *ctx.mapper)) {
            if (stopped()) return std::nullopt;
            const auto hits = detail::ocr_roi(ctx, frame, box);
            if (nav::is_safe_interact_pill(hits, "拾取")) {
                return box;
            }
        }
        return std::nullopt;
    }

    int long_press_pickup_if_visible(Image& frame) {
        int picked = 0;
        for (int attempt = 0; attempt < 2 && !stopped(); ++attempt) {
            const auto pill = find_pickup_pill(frame.view());
            if (!pill.has_value()) break;
            if (!detail::hold_click_action(ctx, pill->center(), cfg.hold_pickup_seconds)) {
                break;
            }
            ++picked;
            ++total_harvests;
            PETIT_DBG_LOG(ctx, "[FLOWER] pickup_hold attempt=" + std::to_string(attempt + 1) +
                                   " total=" + std::to_string(total_harvests) + " pt=(" +
                                   std::to_string(pill->center().x) + "," +
                                   std::to_string(pill->center().y) + ")");
            wait(post_pickup_wait_s);
            if (stopped()) break;
            Image next = capture();
            if (next.empty()) break;
            frame = std::move(next);
            if (cfg.max_harvests > 0 && total_harvests >= cfg.max_harvests) break;
        }
        return picked;
    }

    // 原地采花：不转镜头，仅微推摇杆转动角色朝向左右两排花田并长按「拾取」
    bool harvest_current_stop(Image& frame, double line_heading, VirtualJoystick& joy) {
        PETIT_OP_SPAN(common::OpCategory::Action, "pick_flower");
        if (stopped()) return false;
        int stop_picks = long_press_pickup_if_visible(frame);
        if (stopped() || (cfg.max_harvests > 0 && total_harvests >= cfg.max_harvests)) {
            return !stopped();
        }

        std::vector<int> sides;
        if (cfg.harvest_sides == "both" || cfg.harvest_sides == "left") sides.push_back(-1);
        if (cfg.harvest_sides == "both" || cfg.harvest_sides == "right") sides.push_back(1);

        for (int side : sides) {
            if (stopped()) return false;
            const double face_angle = nav::flower_side_facing_angle(line_heading, side);
            if (!joy.step_move(face_angle, side_turn_radius, side_turn_duration_s, /*release_after=*/true)) {
                return false;
            }
            wait(side_settle_wait_s);
            if (stopped()) return false;
            Image side_frame = capture();
            if (side_frame.empty()) return false;
            frame = std::move(side_frame);
            stop_picks += long_press_pickup_if_visible(frame);
            if (cfg.max_harvests > 0 && total_harvests >= cfg.max_harvests) break;
        }

        if (!stopped() && !sides.empty()) {
            (void)joy.step_move(line_heading, realign_mag, realign_dur_s, /*release_after=*/true);
            wait(realign_wait_s);
        }

        if (stop_picks > 0) {
            detail::emit_info(
                ctx,
                "白线自动采花：本停靠点长按拾取 " + std::to_string(stop_picks) +
                    " 次（累计 " + std::to_string(total_harvests) + " 次，已前进 " +
                    std::to_string(last_forward_steps) + " 步）");
        } else {
            PETIT_DBG_LOG(ctx, "[FLOWER] stop_no_pickup sides=" + cfg.harvest_sides +
                                   " steps=" + std::to_string(last_forward_steps));
        }
        return !stopped();
    }

    TaskContext& ctx;
    Config& cfg;
    int width;
    int height;
    double deadline;
    int total_harvests = 0;
    int steps_since_harvest = 0;
    int last_forward_steps = 0;
    double side_turn_radius = 0.42;
    double side_turn_duration_s = 0.08;
    double post_pickup_wait_s = 0.35;
    double side_settle_wait_s = 0.18;
    double realign_mag = 0.38;
    double realign_dur_s = 0.06;
    double realign_wait_s = 0.08;
};

void overlay_non_default_flower_fields(const Config& src, Config& dst) {
    const Config def{};
    if (src.patrol_only != def.patrol_only) dst.patrol_only = src.patrol_only;
    if (src.harvest_sides != def.harvest_sides) dst.harvest_sides = src.harvest_sides;
    if (src.steps_per_stop != def.steps_per_stop) dst.steps_per_stop = src.steps_per_stop;
    if (std::abs(src.hold_pickup_seconds - def.hold_pickup_seconds) > 1e-9) {
        dst.hold_pickup_seconds = src.hold_pickup_seconds;
    }
    if (src.max_steps != def.max_steps) dst.max_steps = src.max_steps;
    if (src.max_harvests != def.max_harvests) dst.max_harvests = src.max_harvests;
    if (src.dead_end_mode != def.dead_end_mode) dst.dead_end_mode = src.dead_end_mode;
}

} // namespace

bool run_auto_flower_picking(TaskContext& ctx) {
    return run_auto_flower_picking(ctx, Config{});
}

bool run_auto_flower_picking(TaskContext& ctx, const Config& input_cfg) {
    if (!ctx.frames || !ctx.touch || !ctx.mapper || !ctx.clock || ctx.should_stop()) {
        return false;
    }
    Config cfg = input_cfg;
    if (!cfg.valid) {
        detail::emit_err(ctx, "白线自动采花参数 JSON 解析失败，请检查配置");
        return false;
    }
    if (cfg.line_detector != "ai" && cfg.line_detector != "cv") {
        detail::emit_err(ctx, "白线自动采花检测后端无效（仅支持 ai 或 cv）");
        return false;
    }
    if (cfg.harvest_sides != "both" && cfg.harvest_sides != "left" &&
        cfg.harvest_sides != "right" && cfg.harvest_sides != "none") {
        detail::emit_err(ctx, "白线自动采花采摘侧向无效（仅支持 both / left / right / none）");
        return false;
    }
    if (cfg.steps_per_stop < 1 || cfg.steps_per_stop > 6) {
        detail::emit_err(ctx, "白线自动采花步距无效（需在 1~6 步之间）");
        return false;
    }
    if (!std::isfinite(cfg.hold_pickup_seconds) ||
        cfg.hold_pickup_seconds < 0.35 || cfg.hold_pickup_seconds > 1.50) {
        detail::emit_err(ctx, "白线自动采花长按拾取时长无效（需在 0.35~1.50 秒之间）");
        return false;
    }
    if (!std::isfinite(cfg.max_total_minutes) ||
        cfg.max_total_minutes < 1.0 || cfg.max_total_minutes > 240.0) {
        detail::emit_err(ctx, "白线自动采花最长时长无效（需在 1~240 分钟之间）");
        return false;
    }
    if (cfg.max_steps < 0 || cfg.max_harvests < 0) {
        detail::emit_err(ctx, "白线自动采花步数或采摘次数上限不能为负数");
        return false;
    }
    if (cfg.dead_end_mode != "stop" && cfg.dead_end_mode != "uturn" && cfg.dead_end_mode != "loop") {
        detail::emit_err(ctx, "白线自动采花到头行为无效（仅支持 stop / uturn / loop）");
        return false;
    }

    // 统一起步：启用「地图寻路到开始点」或「初始化导航点」时，先标定或导航至花田起点并自动走上白线，
    // 返回后 NavSession 自动销毁，彻底停用地图寻路，交由下方所选模式执行！
    if (cfg.map_nav_to_start || cfg.init_start_point) {
        VirtualJoystick nav_joy(*ctx.touch, *ctx.mapper, *ctx.clock);
        nav::StartPointNavConfig sp_cfg{};
        sp_cfg.map_nav_to_start = cfg.map_nav_to_start;
        sp_cfg.init_start_point = cfg.init_start_point;
        sp_cfg.auto_nav_to_coast = false;
        sp_cfg.map_checkpoint_density = cfg.map_checkpoint_density;
        sp_cfg.timeout_s = std::clamp(cfg.map_nav_timeout_s, 15.0, 600.0);
        sp_cfg.task_tag = "flower_picking";
        sp_cfg.island_id = cfg.island_id;
        sp_cfg.auto_jump = cfg.auto_jump;
        sp_cfg.seek_white_line_on_arrival = (cfg.nav_mode == "white_line");
        sp_cfg.route_material = "white_line";
        sp_cfg.line_detector = cfg.line_detector;
        sp_cfg.sunrise = cfg.sunrise;
        sp_cfg.sunset = cfg.sunset;
        sp_cfg.now_epoch_sec_override = cfg.now_epoch_sec_override;
        (void)nav::navigate_to_task_start_point(ctx, nav_joy, sp_cfg);
        if (ctx.should_stop()) {
            return false;
        }
    }

    FlowerPickHooks hooks(ctx, cfg);

    // 优先级：C++ 默认值 < task_profiles/flower.json < Android 调试文件 < 单次任务 inline 参数。
    bool inline_explicit_dead_end = false;
    bool inline_explicit_max_steps = false;
    if (ctx.resolver != nullptr) {
        if (const auto prof = load_flower_tuning_profile(ctx.resolver); prof != nullptr && prof->has_data) {
            hooks.apply_profile(prof->flower_picking);
        }
    }
#if defined(__ANDROID__) && defined(PETIT_DEBUG_LOG)
    if (ctx.resolver != nullptr || ctx.coastal_ai != nullptr) {
        constexpr std::size_t kMaxFlowerTuningBytes = 256u * 1024u;
        std::string dbg_text;
        if (common::read_bounded_file("/data/local/tmp/petit_flower_tuning.json", kMaxFlowerTuningBytes, dbg_text)) {
            if (const auto parsed = parse_json(dbg_text); parsed.ok() && parsed.value.is_object()) {
                hooks.apply_tuning_json(parsed.value);
                detail::emit_info(
                    ctx,
                    std::string("白线自动采花：已加载热更新调参（patrol_only=") +
                        (hooks.is_patrol_only() ? "true" : "false") + " sides=" + cfg.harvest_sides +
                        " steps_per_stop=" + std::to_string(cfg.steps_per_stop) + "）");
            }
        }
    }
#endif
    const Config def_cfg{};
    if (input_cfg.dead_end_mode != def_cfg.dead_end_mode) inline_explicit_dead_end = true;
    if (input_cfg.max_steps != def_cfg.max_steps) inline_explicit_max_steps = true;
    overlay_non_default_flower_fields(input_cfg, cfg);
    auto has_valid_dead_end = [](const JsonValue& obj) {
        const std::string v = common::json_string(obj, "dead_end_mode", "");
        return v == "stop" || v == "uturn" || v == "loop";
    };
    if (input_cfg.has_inline_override && !input_cfg.inline_override_json.empty()) {
        if (const auto parsed = parse_json(input_cfg.inline_override_json);
            parsed.ok() && parsed.value.is_object()) {
            const JsonValue& o = parsed.value;
            if (has_valid_dead_end(o)) inline_explicit_dead_end = true;
            if (o.find("max_steps") != nullptr) inline_explicit_max_steps = true;
            hooks.apply_tuning_json(o);
            if (const auto* nested = o.find("flower_picking"); nested != nullptr && nested->is_object()) {
                if (has_valid_dead_end(*nested)) inline_explicit_dead_end = true;
                if (nested->find("max_steps") != nullptr) inline_explicit_max_steps = true;
                hooks.apply_tuning_json(*nested);
            }
        }
    }
    // 保护 flower_picking 剖面/调试文件/inline 设定的非默认 dead_end_mode，
    // 避免 WhiteLineNavigator::load_hot_reload_tuning() 用 white_line.dead_end_mode 覆写覆盖。
    if (cfg.dead_end_mode != def_cfg.dead_end_mode) {
        inline_explicit_dead_end = true;
    }

    nav::WhiteLineNavConfig nav_cfg = nav::build_flower_picking_nav_config(cfg);
    nav_cfg.explicit_dead_end_mode = inline_explicit_dead_end;
    nav_cfg.explicit_max_steps = inline_explicit_max_steps;

    detail::emit_info(
        ctx,
        hooks.is_patrol_only()
            ? "白线自动采花（全时段通用寻路 · 仅寻路模式）：沿白线持续巡航与拐角自动转镜对齐，不执行采摘。"
            : "白线自动采花（全时段通用寻路）：直段持续巡航，到步距原地转角色长按「拾取」双侧花田，拐角自动转镜对齐。");

    if (cfg.nav_mode == "map_patrol") {
        VirtualJoystick joy(*ctx.touch, *ctx.mapper, *ctx.clock);
        nav::NavSession nav;
        nav::NavSessionOptions nopt{};
        nopt.use_cached_map = true;
        nopt.island_id = cfg.island_id;
        nopt.auto_jump_on_prompt = cfg.auto_jump;
        if (!nav.try_attach(ctx, "flower_picking", nopt)) {
            detail::emit_warn(ctx, "未找到离线岛屿地图缓存，采花自动回退至白线寻路模式");
        } else {
            nav::NavIdleGuard idle_guard{&nav, &ctx};
            const double deadline = ctx.clock->now_s() + cfg.max_total_minutes * 60.0;
            const auto waypoints = nav.build_patrol_waypoints("flower_picking", /*stride_tiles=*/4, /*max_points=*/48);
            detail::emit_info(ctx, "开始地图寻路巡采花田：路点数=" + std::to_string(waypoints.size()));
            for (const auto& wp : waypoints) {
                if (ctx.should_stop() || ctx.clock->now_s() >= deadline) break;
                const double rem = std::max(3.0, deadline - ctx.clock->now_s());
                (void)nav::navigate_session_to_tile(nav, ctx, joy, wp, std::min(30.0, rem), 1.5);
                if (ctx.should_stop() || ctx.clock->now_s() >= deadline) break;
                if (!hooks.is_patrol_only()) {
                    if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
                        (void)hooks.harvest_stop(cap.value, -1.5707963267948966, joy);
                    }
                }
            }
            detail::emit_ok(ctx, "地图寻路采花完成：累计长按拾取 " + std::to_string(hooks.harvests()) + " 次");
            return !ctx.should_stop();
        }
    }

    nav::WhiteLineNavigator navigator(ctx, nav_cfg, &hooks);
    const nav::WhiteLineRunStats stats = navigator.run();
    if (!stats.completed) {
        return false;
    }

    if (hooks.is_patrol_only()) {
        detail::emit_ok(
            ctx,
            "白线自动采花（仅寻路）完成：" + stats.reason + "（共前进 " +
                std::to_string(stats.forward_steps) + " 步，拐角转镜 " +
                std::to_string(stats.corner_turns) + " 次）");
    } else {
        detail::emit_ok(
            ctx,
            "白线自动采花完成：" + stats.reason + "（累计长按拾取 " +
                std::to_string(hooks.harvests()) + " 次，前进 " +
                std::to_string(stats.forward_steps) + " 步，拐角转镜 " +
                std::to_string(stats.corner_turns) + " 次）");
    }
    return true;
}

namespace nav {

WhiteLineNavConfig resolve_effective_flower_picking_nav_config(const AutoFlowerPickingConfig& input_cfg,
                                                               const ResourceResolver* resolver,
                                                               AutoFlowerPickingConfig& out_effective_cfg) {
    out_effective_cfg = input_cfg;
    bool explicit_dead_end = false;
    bool explicit_max_steps = false;
    if (resolver != nullptr) {
        if (const auto prof = load_flower_tuning_profile(resolver); prof != nullptr && prof->has_data) {
            apply_flower_profile_fields(prof->flower_picking, out_effective_cfg);
        }
    }
    const AutoFlowerPickingConfig def_cfg{};
    if (input_cfg.dead_end_mode != def_cfg.dead_end_mode) explicit_dead_end = true;
    if (input_cfg.max_steps != def_cfg.max_steps) explicit_max_steps = true;
    overlay_non_default_flower_fields(input_cfg, out_effective_cfg);
    auto has_valid_dead_end = [](const JsonValue& obj) {
        const std::string v = common::json_string(obj, "dead_end_mode", "");
        return v == "stop" || v == "uturn" || v == "loop";
    };
    if (input_cfg.has_inline_override && !input_cfg.inline_override_json.empty()) {
        if (const auto parsed = parse_json(input_cfg.inline_override_json);
            parsed.ok() && parsed.value.is_object()) {
            const JsonValue& o = parsed.value;
            if (has_valid_dead_end(o)) explicit_dead_end = true;
            if (o.find("max_steps") != nullptr) explicit_max_steps = true;
            apply_flower_tuning_json_fields(o, out_effective_cfg);
            if (const auto* nested = o.find("flower_picking"); nested != nullptr && nested->is_object()) {
                if (has_valid_dead_end(*nested)) explicit_dead_end = true;
                if (nested->find("max_steps") != nullptr) explicit_max_steps = true;
                apply_flower_tuning_json_fields(*nested, out_effective_cfg);
            }
        }
    }
    if (out_effective_cfg.dead_end_mode != def_cfg.dead_end_mode) {
        explicit_dead_end = true;
    }
    WhiteLineNavConfig nav_cfg = build_flower_picking_nav_config(out_effective_cfg);
    nav_cfg.explicit_dead_end_mode = explicit_dead_end;
    nav_cfg.explicit_max_steps = explicit_max_steps;
    return nav_cfg;
}

} // namespace nav

} // namespace petit
