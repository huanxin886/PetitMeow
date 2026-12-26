#include "petit/task_recovery.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/pitch_control.hpp"
#include "petit/virtual_joystick.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace {

thread_local PitchLockMode g_pitch_lock_mode = PitchLockMode::Auto;

bool has_writable_pi_root(const TaskContext& ctx, const nav::NavSessionOptions& opt) {
    if (!opt.pi_root.empty()) return true;
    if (const auto env_p = common::get_runtime_env("PETIT_PI_ROOT");
        env_p.has_value() && !env_p->empty()) {
        return true;
    }
    if (ctx.resolver != nullptr && !ctx.resolver->resource_root().empty()) {
        return true;
    }
    return !ctx.debug_root.empty();
}

bool parse_post_home_kind(std::string_view raw, PostHomeMoveKind& out) noexcept {
    const std::string key = common::to_lower_ascii(common::trim_ascii_view(raw));
    if (key == "forward" || key == "w") {
        out = PostHomeMoveKind::Forward;
        return true;
    }
    if (key == "backward" || key == "s") {
        out = PostHomeMoveKind::Backward;
        return true;
    }
    if (key == "left" || key == "a") {
        out = PostHomeMoveKind::Left;
        return true;
    }
    if (key == "right" || key == "d") {
        out = PostHomeMoveKind::Right;
        return true;
    }
    if (key == "angle") {
        out = PostHomeMoveKind::Angle;
        return true;
    }
    if (key == "wait") {
        out = PostHomeMoveKind::Wait;
        return true;
    }
    if (key == "off") {
        out = PostHomeMoveKind::Off;
        return true;
    }
    return false;
}

bool parse_strict_step_duration(const JsonValue& val, double max_s, double& out_dur) noexcept {
    constexpr double kMinDur = 0.01;
    const double cap = std::clamp(max_s, kMinDur, 30.0);
    double parsed = 0.0;
    if (val.is_number()) {
        parsed = val.as_double();
        if (!std::isfinite(parsed)) return false;
        // 校验最多两位小数（容忍 IEEE754 浮点舍入噪声）。
        const double scaled = parsed * 100.0;
        if (std::abs(scaled - std::round(scaled)) > 1e-4) return false;
    } else if (val.is_string()) {
        const std::string s = common::to_lower_ascii(common::trim_ascii_view(val.as_string()));
        if (s.empty() || s.size() > 8u) return false;
        // 严格匹配 (?:0|[1-9][0-9]?)(?:[.][0-9]{1,2})?，拒绝 nan/inf/负数/三位小数/前导零。
        std::size_t pos = 0;
        if (s[pos] == '0') {
            ++pos;
            if (pos < s.size() && s[pos] != '.') return false;
        } else if (s[pos] >= '1' && s[pos] <= '9') {
            ++pos;
            if (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
            if (pos < s.size() && s[pos] != '.') return false;
        } else {
            return false;
        }
        if (pos < s.size()) {
            if (s[pos] != '.') return false;
            ++pos;
            const std::size_t frac_start = pos;
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
            const std::size_t frac_len = pos - frac_start;
            if (pos != s.size() || frac_len < 1u || frac_len > 2u) return false;
        }
        char* end_ptr = nullptr;
        parsed = std::strtod(s.c_str(), &end_ptr);
        if (end_ptr != s.c_str() + s.size() || !std::isfinite(parsed)) return false;
    } else {
        return false;
    }
    if (parsed < kMinDur - 1e-9 || parsed > cap + 1e-9) return false;
    out_dur = std::clamp(parsed, kMinDur, cap);
    return true;
}

bool parse_strict_angle(const JsonValue& val, double& out_deg) noexcept {
    double parsed = 0.0;
    if (val.is_number()) {
        parsed = val.as_double();
    } else if (val.is_string()) {
        const std::string s = common::to_lower_ascii(common::trim_ascii_view(val.as_string()));
        if (s.empty()) return false;
        char* end_ptr = nullptr;
        parsed = std::strtod(s.c_str(), &end_ptr);
        if (end_ptr != s.c_str() + s.size()) return false;
    } else {
        return false;
    }
    if (!std::isfinite(parsed)) return false;
    out_deg = parsed;
    return true;
}

double post_home_step_stick_angle_rad(const PostHomeMovementStep& step) noexcept {
    switch (step.kind) {
        case PostHomeMoveKind::Forward:
            return -VirtualJoystick::kPi * 0.5;
        case PostHomeMoveKind::Right:
            return 0.0;
        case PostHomeMoveKind::Backward:
            return VirtualJoystick::kPi * 0.5;
        case PostHomeMoveKind::Left:
            return VirtualJoystick::kPi;
        case PostHomeMoveKind::Angle:
            return (-90.0 + step.angle_deg) * (VirtualJoystick::kPi / 180.0);
        case PostHomeMoveKind::Wait:
        case PostHomeMoveKind::Off:
            break;
    }
    return -VirtualJoystick::kPi * 0.5;
}

} // namespace

MoveReleaseGuard::~MoveReleaseGuard() noexcept {
    if (stick != nullptr) {
        if (release_all_contacts) {
            stick->release_all();
        } else {
            stick->release_move();
        }
    }
}

int count_water_deep_cells(const nav::WeightedTraversableGrid& grid) noexcept {
    if (grid.empty()) {
        return 0;
    }
    int count = 0;
    for (int gy = 0; gy < grid.height(); ++gy) {
        for (int gx = 0; gx < grid.width(); ++gx) {
            if (grid.cell_kind(gx, gy) == nav::GridCellKind::WaterDeep) {
                ++count;
            }
        }
    }
    return count;
}

ScopedPitchLockMode::ScopedPitchLockMode(PitchLockMode mode) noexcept
    : prev_(g_pitch_lock_mode) {
    g_pitch_lock_mode = mode;
}

ScopedPitchLockMode::~ScopedPitchLockMode() noexcept {
    g_pitch_lock_mode = prev_;
}

bool lock_top_down_pitch(TaskContext& ctx, VirtualJoystick& stick, int passes) {
    if (!ctx.clock || ctx.should_stop()) {
        return false;
    }
    const int n = std::clamp(passes, 1, 10);

    auto run_fixed_passes = [&](int count) -> bool {
        for (int i = 0; i < count; ++i) {
            if (ctx.should_stop()) {
                return false;
            }
            // 真机实测极性：+dy 压向顶部全俯视，-dy 抬向天空。
            (void)stick.drag_camera(0.0, 120.0, 4, 0.012, /*resume_move=*/false);
            if (i + 1 < count && !ctx.should_stop()) {
                ctx.clock->sleep_s(0.02);
            }
        }
        return !ctx.should_stop();
    };

    // 优先使用无参照光流俯仰控制器（#414）：
    // - 完整真机运行时（Auto 模式下具备实时帧源与运行期 resolver/coastal_ai）或显式 OpticalFlow 模式下启用；
    // - 离线索引脚本模拟测试（仅注入 mock frames）或无帧/纯色低纹理场景保持零抓帧平滑回退固定步数。
    const bool allow_optical =
        (g_pitch_lock_mode == PitchLockMode::OpticalFlow) ||
        (g_pitch_lock_mode == PitchLockMode::Auto &&
         ctx.frames != nullptr && ctx.resolver != nullptr && ctx.coastal_ai != nullptr);

    if (allow_optical && ctx.frames != nullptr) {
        if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
            double bg_std = 0.0;
            double vgrad = 0.0;
            inspect_pitch_background_texture(cap.value.view(), bg_std, vgrad, PitchZone::Full);
            if (bg_std >= 8.0 && vgrad >= 2.0) {
                PitchControlConfig pcfg{};
                pcfg.step_dy = 120.0;
                pcfg.down_drag_sign = +1; // 严守真机已验证 +dy 压向全俯视极性
                pcfg.auto_detect_polarity = false;
                pcfg.stop_confirm_steps = 2;
                pcfg.max_limit_steps = std::max(n + 3, 8);
                pcfg.max_elapsed_s = 3.5;
                pcfg.step_settle_s = 0.03;

                const ImageView init_view = cap.value.view();
                PitchController ctrl = PitchController::for_task(ctx, stick, pcfg);
                const auto drive = ctrl.drive_to_limit(PitchDirection::Down, &init_view);
                if (drive.stopped || ctx.should_stop()) {
                    return false;
                }
                if (drive.reached_limit || drive.valid_flow_steps > 0) {
                    return !ctx.should_stop();
                }
                // 光流不可信/纹理不足时补齐剩余固定下压步数。
                const int remain = std::max(0, n - drive.steps);
                return (remain > 0) ? run_fixed_passes(remain) : !ctx.should_stop();
            }
        }
    }

    return run_fixed_passes(n);
}

bool ensure_island_map_ready(TaskContext& ctx,
                             nav::NavSession& nav,
                             std::string_view task_tag,
                             const nav::NavSessionOptions& nav_opt,
                             bool require_valid_ocean,
                             bool* io_auto_init_attempted) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        return false;
    }
    if (!nav_opt.use_cached_map) {
        return false;
    }

    (void)recover_from_accidental_dialogue(ctx, nullptr, 12.0, /*relock_pitch_after=*/false);
    if (ctx.should_stop()) {
        return false;
    }

    if (!nav.active()) {
        (void)nav.try_attach(ctx, task_tag, nav_opt);
    }
    if (ctx.should_stop()) {
        return false;
    }

    auto is_ready = [&]() -> bool {
        if (!nav.active()) return false;
        if (require_valid_ocean && count_water_deep_cells(nav.grid()) <= 0) return false;
        return true;
    };
    if (is_ready()) {
        return true;
    }

    // 单次任务内仅允许自动重建 1 次，且需要具备合法可写地图根目录，失败后由调用方平滑降级。
    if (!nav_opt.allow_initial_map_open || !has_writable_pi_root(ctx, nav_opt)) {
        return false;
    }
    if (io_auto_init_attempted != nullptr) {
        if (*io_auto_init_attempted) {
            return false;
        }
        *io_auto_init_attempted = true;
    }

    const bool invalid_ocean = nav.active() && require_valid_ocean && count_water_deep_cells(nav.grid()) <= 0;
    detail::emit_info(ctx, invalid_ocean
                               ? "当前岛屿缓存地图外海格数为 0（疑似黄昏废图），自动触发 M 图重建……"
                               : "未命中当前岛屿缓存地图，自动触发 M 图全岛建图……");

    nav::IslandMapInitConfig init_cfg{};
    init_cfg.pi_root = nav::resolve_pi_root(ctx, nav_opt.pi_root);
    init_cfg.assume_min_zoom = nav_opt.assume_min_zoom;
    init_cfg.manual_zoom_grace_s = nav_opt.manual_zoom_grace_s;
    init_cfg.preserve_overrides = true;

    if (!run_island_map_init(ctx, init_cfg) || ctx.should_stop()) {
        detail::emit_warn(ctx, "自动 M 图建图未完成，平滑降级至兜底寻路");
        return false;
    }

    nav::NavSessionOptions retry_opt = nav_opt;
    retry_opt.pi_root = init_cfg.pi_root;
    if (!nav.try_attach(ctx, task_tag, retry_opt) ||
        (require_valid_ocean && count_water_deep_cells(nav.grid()) <= 0)) {
        if (!retry_opt.island_id.empty() && !ctx.should_stop()) {
            retry_opt.island_id.clear();
            (void)nav.try_attach(ctx, task_tag, retry_opt);
        }
    }
    return is_ready();
}

Result<std::vector<PostHomeMovementStep>> parse_post_home_movement_steps(
    std::string_view json_text,
    double max_step_duration_s) {
    const double cap = std::clamp(max_step_duration_s, 0.01, 30.0);
    if (common::is_whitespace_only(json_text)) {
        return Result<std::vector<PostHomeMovementStep>>::success({});
    }

    auto parsed = parse_json(json_text);
    if (!parsed.ok()) {
        return Result<std::vector<PostHomeMovementStep>>::failure("自定义回家移动步骤 JSON 解析失败：" + parsed.error);
    }

    const JsonValue* route_val = &parsed.value;
    JsonValue nested_route_storage;
    if (parsed.value.is_object()) {
        if (const auto* en = parsed.value.find("custom_movement")) {
            if (!en->is_bool()) {
                return Result<std::vector<PostHomeMovementStep>>::failure("custom_movement 必须为布尔值");
            }
            if (!en->as_bool()) {
                return Result<std::vector<PostHomeMovementStep>>::success({});
            }
        }
        const JsonValue* mv = parsed.value.find("movements");
        if (mv == nullptr) {
            return Result<std::vector<PostHomeMovementStep>>::success({});
        }
        if (mv->is_string()) {
            auto sub = parse_json(mv->as_string());
            if (!sub.ok() || !sub.value.is_array()) {
                return Result<std::vector<PostHomeMovementStep>>::failure("movements 字符串必须是合法 JSON 数组");
            }
            nested_route_storage = std::move(sub.value);
            route_val = &nested_route_storage;
        } else {
            route_val = mv;
        }
    }

    if (!route_val->is_array()) {
        return Result<std::vector<PostHomeMovementStep>>::failure("自定义回家移动步骤必须为 JSON 数组");
    }

    std::vector<PostHomeMovementStep> steps;
    const auto& arr = route_val->as_array();
    steps.reserve(arr.size());

    for (std::size_t idx = 0; idx < arr.size(); ++idx) {
        const JsonValue& item = arr[idx];
        const std::string tag = "第 " + std::to_string(idx + 1) + " 步";
        PostHomeMovementStep step{};

        if (item.is_array()) {
            const auto& tup = item.as_array();
            if (tup.size() < 2u || tup.size() > 4u || !tup[0].is_string()) {
                return Result<std::vector<PostHomeMovementStep>>::failure(tag + "二元组格式无效");
            }
            if (!parse_post_home_kind(tup[0].as_string(), step.kind)) {
                return Result<std::vector<PostHomeMovementStep>>::failure(tag + "方向无效");
            }
            if (step.kind == PostHomeMoveKind::Off) {
                continue;
            }
            if (!parse_strict_step_duration(tup[1], cap, step.duration_s)) {
                return Result<std::vector<PostHomeMovementStep>>::failure(
                    tag + "时长无效（需在 0.01~" + std::to_string(static_cast<int>(std::round(cap))) +
                    " 秒内且最多两位小数）");
            }
            if (step.kind == PostHomeMoveKind::Angle) {
                if (tup.size() < 3u || !parse_strict_angle(tup[2], step.angle_deg)) {
                    return Result<std::vector<PostHomeMovementStep>>::failure(tag + "缺少有效角度值");
                }
                if (tup.size() >= 4u) {
                    if (!tup[3].is_bool()) {
                        return Result<std::vector<PostHomeMovementStep>>::failure(tag + "sprint 必须为布尔值");
                    }
                    step.sprint = tup[3].as_bool();
                }
            } else if (tup.size() >= 3u) {
                if (!tup[2].is_bool()) {
                    return Result<std::vector<PostHomeMovementStep>>::failure(tag + "sprint 必须为布尔值");
                }
                step.sprint = (step.kind != PostHomeMoveKind::Wait) && tup[2].as_bool();
            }
            steps.push_back(step);
        } else if (item.is_object()) {
            const JsonValue* df = item.find("dir");
            if (df == nullptr || !df->is_string() || !parse_post_home_kind(df->as_string(), step.kind)) {
                return Result<std::vector<PostHomeMovementStep>>::failure(tag + "方向字段缺失或无效");
            }
            if (step.kind == PostHomeMoveKind::Off) {
                continue;
            }
            const JsonValue* tf = item.find("duration_s");
            if (tf == nullptr || !parse_strict_step_duration(*tf, cap, step.duration_s)) {
                return Result<std::vector<PostHomeMovementStep>>::failure(tag + "时长字段缺失或超出限制");
            }
            if (step.kind == PostHomeMoveKind::Angle) {
                const JsonValue* af = item.find("angle_deg");
                if (af == nullptr || !parse_strict_angle(*af, step.angle_deg)) {
                    return Result<std::vector<PostHomeMovementStep>>::failure(tag + "角度字段缺失或无效");
                }
            }
            if (const auto* sf = item.find("sprint")) {
                if (!sf->is_bool()) {
                    return Result<std::vector<PostHomeMovementStep>>::failure(tag + "sprint 字段必须为布尔值");
                }
                step.sprint = (step.kind != PostHomeMoveKind::Wait) && sf->as_bool();
            }
            steps.push_back(step);
        } else {
            return Result<std::vector<PostHomeMovementStep>>::failure(tag + "格式必须为数组或对象");
        }
    }

    return Result<std::vector<PostHomeMovementStep>>::success(std::move(steps));
}

PostHomeMovementResult execute_post_home_movements(TaskContext& ctx,
                                                   VirtualJoystick& stick,
                                                   const std::vector<PostHomeMovementStep>& steps,
                                                   double max_step_duration_s) {
    PETIT_OP_SPAN(common::OpCategory::Action, "post_home_move");
    PostHomeMovementResult res{};
    const double cap = std::clamp(max_step_duration_s, 0.01, 30.0);

    bool has_active_step = false;
    for (const auto& s : steps) {
        if (s.kind != PostHomeMoveKind::Off) {
            has_active_step = true;
            break;
        }
    }
    if (!has_active_step) {
        res.ok = true;
        res.message = "无自定义回家步进，保持原落地点";
        return res;
    }

    if (!ctx.clock || ctx.should_stop()) {
        res.ok = false;
        res.message = ctx.should_stop() ? "任务已停止，未执行回家后自定义步进" : "缺少时钟依赖";
        return res;
    }

    MoveReleaseGuard release_guard(&stick, /*release_all_contacts=*/true);

    auto sleep_chunked = [&](double duration_s, double& out_slept) -> bool {
        out_slept = 0.0;
        const double t_start = ctx.clock->now_s();
        const double deadline = t_start + duration_s;
        while (!ctx.should_stop()) {
            const double rem = deadline - ctx.clock->now_s();
            if (rem <= 1e-4) break;
            ctx.clock->sleep_s(std::min(0.10, rem));
        }
        out_slept = std::max(0.0, ctx.clock->now_s() - t_start);
        return !ctx.should_stop();
    };

    for (const auto& step : steps) {
        if (step.kind == PostHomeMoveKind::Off) {
            continue;
        }
        if (ctx.should_stop()) {
            res.ok = false;
            res.message = "执行回家后自定义步进途中收到停止信号";
            return res;
        }
        if (!std::isfinite(step.duration_s) || step.duration_s < 0.01) {
            res.ok = false;
            res.message = "回家后自定义步进存在非法时长";
            return res;
        }
        const double dur = std::clamp(step.duration_s, 0.01, cap);

        if (step.kind == PostHomeMoveKind::Wait) {
            double slept = 0.0;
            if (!sleep_chunked(dur, slept)) {
                res.total_duration_s += slept;
                res.ok = false;
                res.message = "等待步骤途中收到停止信号";
                return res;
            }
            res.total_duration_s += dur;
            res.steps_executed += 1;
            continue;
        }

        if (step.kind == PostHomeMoveKind::Angle && !std::isfinite(step.angle_deg)) {
            res.ok = false;
            res.message = "角度步进包含非有限角度值";
            return res;
        }
        const double angle_rad = post_home_step_stick_angle_rad(step);

        if (stick.is_multitouch()) {
            // 多指模式：整段长步进保持单次持续按住左摇杆（可选长按冲刺钮），分片轮询停止信号，末端统一释放。
            if (!stick.push(angle_rad, 1.0)) {
                stick.release_all();
                res.ok = false;
                res.message = "左摇杆推杆失败，已中止回家后自定义步进";
                return res;
            }
            if (step.sprint && ctx.touch && ctx.mapper) {
                const Point sp = ctx.mapper->point("sprint_button");
                (void)ctx.touch->down(VirtualJoystick::kActionContact, sp.x, sp.y);
            }
            double slept = 0.0;
            const bool completed = sleep_chunked(dur, slept);
            stick.release_all();
            if (!completed) {
                res.total_duration_s += slept;
                res.ok = false;
                res.message = "移动步骤途中收到停止信号，已释放全部触点";
                return res;
            }
            res.total_duration_s += dur;
            res.steps_executed += 1;
        } else {
            // 无障碍单指模式：按 <=0.45s 短步推进并随时响应停止。
            if (step.sprint) {
                (void)stick.tap_slot("sprint_button", 0.04, false);
                if (ctx.should_stop()) {
                    res.ok = false;
                    res.message = "疾跑触发后收到停止信号";
                    return res;
                }
            }
            double rem = dur;
            while (rem > 1e-4) {
                if (ctx.should_stop()) {
                    res.ok = false;
                    res.message = "移动步骤途中收到停止信号";
                    return res;
                }
                const double chunk = std::min(rem, 0.45);
                if (!stick.step_move(angle_rad, 1.0, chunk, /*release_after=*/true)) {
                    res.ok = false;
                    res.message = "单指步进执行失败";
                    return res;
                }
                res.total_duration_s += chunk;
                rem -= chunk;
            }
            res.steps_executed += 1;
        }
    }

    res.ok = !ctx.should_stop();
    res.message = res.ok ? "已完成回家后自定义步进" : "回家后自定义步进被中止";
    return res;
}

UnstuckResult try_unstuck_recovery_with_post_home_steps(
    TaskContext& ctx,
    VirtualJoystick* stick,
    nav::NavSession* nav,
    const nav::UnstuckConfig& cfg,
    nav::UnstuckState& state,
    const std::vector<PostHomeMovementStep>& post_home_steps) {
    UnstuckResult res = try_unstuck_recovery(ctx, stick, nav, cfg, state);
    if (post_home_steps.empty() || !res.recovered || stick == nullptr || ctx.should_stop()) {
        return res;
    }
    const auto move_res = execute_post_home_movements(ctx, *stick, post_home_steps);
    if (!move_res.ok) {
        res.recovered = false;
        res.message = "返航后自定义步进失败：" + move_res.message;
    } else if (move_res.steps_executed > 0) {
        res.message += "（已追加自定义步进 " + std::to_string(move_res.steps_executed) + " 步）";
    }
    return res;
}

} // namespace petit
