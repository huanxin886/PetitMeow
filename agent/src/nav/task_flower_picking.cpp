#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <numbers>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "../task_internal.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/white_line_navigator.hpp"

namespace petit {
namespace nav {

namespace {

constexpr double kPi = std::numbers::pi;

bool parse_sun_hours_pair(std::string_view raw, int& out_sunrise, int& out_sunset) {
    const std::size_t dash = raw.find('-');
    if (dash == std::string_view::npos) return false;
    auto parse_hm = [](std::string_view part) -> std::optional<int> {
        const std::size_t colon = part.find(':');
        if (colon == std::string_view::npos) return std::nullopt;
        try {
            const int h = std::stoi(std::string(part.substr(0, colon)));
            const int m = std::stoi(std::string(part.substr(colon + 1)));
            if (h < 0 || h > 23 || m < 0 || m > 59) return std::nullopt;
            return h * 60 + m;
        } catch (...) {
            return std::nullopt;
        }
    };
    const auto s = parse_hm(raw.substr(0, dash));
    const auto e = parse_hm(raw.substr(dash + 1));
    if (!s || !e) return false;
    out_sunrise = *s;
    out_sunset = *e;
    return true;
}

double wrap_angle(double a) noexcept {
    return std::remainder(a, 2.0 * kPi);
}

} // namespace

double flower_corner_yaw_dx(double turn_deg) noexcept {
    if (!std::isfinite(turn_deg) || std::abs(turn_deg) < 12.0) return 0.0;
    const double sign = (turn_deg >= 0.0) ? 1.0 : -1.0;
    return sign * std::clamp(145.0 + std::abs(turn_deg) * 1.05, 165.0, 260.0);
}

double flower_side_facing_angle(double heading_rad, int side_sign) noexcept {
    if (side_sign == 0) return wrap_angle(heading_rad);
    const double delta = (side_sign < 0) ? (-kPi * 0.5) : (kPi * 0.5);
    return wrap_angle(heading_rad + delta);
}

int flower_choose_corner_turn_sign(int left_arm_px, int right_arm_px, int min_arm_px) noexcept {
    if (left_arm_px < min_arm_px && right_arm_px < min_arm_px) return 0;
    if (left_arm_px >= min_arm_px && right_arm_px < min_arm_px) return -1;
    if (right_arm_px >= min_arm_px && left_arm_px < min_arm_px) return 1;
    if (static_cast<double>(left_arm_px) >= static_cast<double>(right_arm_px) * 1.25) return -1;
    if (static_cast<double>(right_arm_px) >= static_cast<double>(left_arm_px) * 1.25) return 1;
    return (left_arm_px >= right_arm_px) ? -1 : 1;
}

AutoFlowerPickingConfig AutoFlowerPickingConfig::from_json(std::string_view json_text) {
    AutoFlowerPickingConfig cfg{};
    if (json_text.empty()) return cfg;
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        cfg.valid = false;
        return cfg;
    }
    const JsonValue& o = parsed.value;
    if (const auto* v = o.find("line_detector")) {
        cfg.line_detector = v->as_string_or(cfg.line_detector);
    }
    if (const auto* v = o.find("harvest_sides")) {
        cfg.harvest_sides = v->as_string_or(cfg.harvest_sides);
    }
    if (const auto* v = o.find("patrol_only")) {
        cfg.patrol_only = v->as_bool(cfg.patrol_only);
    }
    if (const auto* v = o.find("steps_per_stop")) {
        cfg.steps_per_stop = v->as_int(cfg.steps_per_stop);
    }
    if (const auto* v = o.find("hold_pickup_seconds")) {
        cfg.hold_pickup_seconds = v->as_double(cfg.hold_pickup_seconds);
    }
    if (const auto* v = o.find("max_total_minutes")) {
        cfg.max_total_minutes = v->as_double(cfg.max_total_minutes);
    }
    if (const auto* v = o.find("max_steps")) {
        cfg.max_steps = v->as_int(cfg.max_steps);
    }
    if (const auto* v = o.find("max_harvests")) {
        cfg.max_harvests = v->as_int(cfg.max_harvests);
    }
    if (const auto* v = o.find("dead_end_mode")) {
        cfg.dead_end_mode = v->as_string_or(cfg.dead_end_mode);
    }
    if (const auto* v = o.find("auto_jump")) {
        cfg.auto_jump = v->as_bool(cfg.auto_jump);
    }
    if (const auto* v = o.find("now_epoch_sec_override")) {
        cfg.now_epoch_sec_override = v->as_int64(0);
    }
    if (const auto* v = o.find("sun_hours")) {
        int sr = cfg.sunrise;
        int ss = cfg.sunset;
        if (parse_sun_hours_pair(v->as_string_or(""), sr, ss)) {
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

    void apply_tuning_json(const JsonValue& o) {
        if (const auto* v = o.find("patrol_only")) cfg.patrol_only = v->as_bool(cfg.patrol_only);
        if (const auto* v = o.find("harvest_sides")) cfg.harvest_sides = v->as_string_or(cfg.harvest_sides);
        if (const auto* v = o.find("steps_per_stop")) {
            cfg.steps_per_stop = std::clamp(v->as_int(cfg.steps_per_stop), 1, 6);
        }
        if (const auto* v = o.find("hold_pickup_seconds")) {
            cfg.hold_pickup_seconds = std::clamp(v->as_double(cfg.hold_pickup_seconds), 0.35, 1.50);
        }
        if (const auto* v = o.find("max_steps")) cfg.max_steps = std::max(0, v->as_int(cfg.max_steps));
        if (const auto* v = o.find("max_harvests")) cfg.max_harvests = std::max(0, v->as_int(cfg.max_harvests));
        if (const auto* v = o.find("dead_end_mode")) cfg.dead_end_mode = v->as_string_or(cfg.dead_end_mode);
        if (const auto* v = o.find("side_turn_radius")) {
            side_turn_radius = std::clamp(v->as_double(side_turn_radius), 0.15, 0.85);
        }
        if (const auto* v = o.find("side_turn_duration_s")) {
            side_turn_duration_s = std::clamp(v->as_double(side_turn_duration_s), 0.03, 0.25);
        }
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
            if (detail::find_ocr_any(hits, {"雪球", "对话", "交谈"})) continue;
            if (detail::find_ocr_any(hits, {"拾取"})) {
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
            wait(0.35);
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
            wait(0.18);
            if (stopped()) return false;
            Image side_frame = capture();
            if (side_frame.empty()) return false;
            frame = std::move(side_frame);
            stop_picks += long_press_pickup_if_visible(frame);
            if (cfg.max_harvests > 0 && total_harvests >= cfg.max_harvests) break;
        }

        if (!stopped() && !sides.empty()) {
            (void)joy.step_move(line_heading, 0.38, 0.06, /*release_after=*/true);
            wait(0.08);
        }

        if (stop_picks > 0) {
            detail::emit_info(
                ctx,
                "白线自动采花：本停靠点长按拾取 " + std::to_string(stop_picks) +
                    " 次（累计 " + std::to_string(total_harvests) + " 次，已前进 " +
                    std::to_string(last_forward_steps) + " 步）");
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
};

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

    FlowerPickHooks hooks(ctx, cfg);

    // 兼容热更新调参文件 /data/local/tmp/petit_flower_tuning.json
    const bool live_runtime = (ctx.resolver != nullptr || ctx.coastal_ai != nullptr);
    if (live_runtime) {
        std::ifstream in("/data/local/tmp/petit_flower_tuning.json");
        if (in.is_open()) {
            std::ostringstream ss;
            ss << in.rdbuf();
            if (const auto parsed = parse_json(ss.str()); parsed.ok() && parsed.value.is_object()) {
                hooks.apply_tuning_json(parsed.value);
                detail::emit_info(
                    ctx,
                    std::string("白线自动采花：已加载热更新调参（patrol_only=") +
                        (hooks.is_patrol_only() ? "true" : "false") + " sides=" + cfg.harvest_sides +
                        " steps_per_stop=" + std::to_string(cfg.steps_per_stop) + "）");
            }
        }
    }

    nav::WhiteLineNavConfig nav_cfg{};
    nav_cfg.task_label = hooks.is_patrol_only() ? "白线自动采花（仅寻路）" : "白线自动采花";
    nav_cfg.line_detector = cfg.line_detector;
    nav_cfg.dead_end_mode = cfg.dead_end_mode;
    nav_cfg.auto_lock_pitch = true;
    nav_cfg.auto_jump = cfg.auto_jump;
    nav_cfg.wood_stations = false;
    nav_cfg.continuous_cruise = true;
    nav_cfg.max_total_minutes = cfg.max_total_minutes;
    nav_cfg.max_steps = cfg.max_steps;
    nav_cfg.hot_reload_path = "/data/local/tmp/petit_flower_tuning.json";

    detail::emit_info(
        ctx,
        hooks.is_patrol_only()
            ? "白线自动采花（全时段通用寻路 · 仅寻路模式）：沿白线持续巡航与拐角自动转镜对齐，不执行采摘。"
            : "白线自动采花（全时段通用寻路）：直段持续巡航，到步距原地转角色长按「拾取」双侧花田，拐角自动转镜对齐。");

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

} // namespace petit
