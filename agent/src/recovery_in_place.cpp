#include "recovery_in_place.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <sstream>

#include "petit/common/runtime/telemetry.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/network_recovery.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit {

namespace {

constexpr int kDefaultMaxSteps = 20;
constexpr int kHardMaxStepsCap = 50;

std::string normalize_token(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (!std::isspace(ch)) {
            out.push_back(static_cast<char>(std::tolower(ch)));
        }
    }
    return out;
}

bool parse_flow_value(const JsonValue& val, AutoRecoveryFlow& out_flow) {
    if (!val.is_string()) {
        return false;
    }
    const std::string tok = normalize_token(val.as_string());
    if (tok == "visit_return_move" || tok == "visit" || tok == "default") {
        out_flow = AutoRecoveryFlow::VisitReturnMove;
        return true;
    }
    if (tok == "in_place_move" || tok == "inplace" || tok == "in_place") {
        out_flow = AutoRecoveryFlow::InPlaceMove;
        return true;
    }
    return false;
}

bool is_motion_step(PostHomeMoveKind kind) noexcept {
    switch (kind) {
        case PostHomeMoveKind::Forward:
        case PostHomeMoveKind::Backward:
        case PostHomeMoveKind::Left:
        case PostHomeMoveKind::Right:
        case PostHomeMoveKind::Angle:
            return true;
        case PostHomeMoveKind::Wait:
        case PostHomeMoveKind::Off:
            return false;
    }
    return false;
}

std::string format_summary_line(const AutoRecoveryResult& res) {
    std::ostringstream oss;
    oss << "自动复位[" << auto_recovery_flow_label_cn(res.flow) << "]：已执行 "
        << res.steps_executed << "/" << res.total_steps << " 步，脱困="
        << (res.escaped ? "是" : "否");
    if (res.precheck_failed) {
        oss << "（参数前置校验未通过：" << res.message << "）";
    } else if (res.stalled_early_stop) {
        oss << "（连续 " << res.stall_steps << " 步无明显位移，已提前中止）";
    } else if (!res.ok && !res.message.empty()) {
        oss << "（" << res.message << "）";
    }
    return oss.str();
}

void emit_recovery_summary(TaskContext& ctx, AutoRecoveryResult& res) {
    res.summary = format_summary_line(res);
    if (res.ok) {
        ctx.emit_log(res.summary);
    } else {
        ctx.emit_log("[warn] " + res.summary);
    }
    std::ostringstream payload;
    payload << "{\"type\":\"auto_recovery\",\"mode\":\""
            << (res.flow == AutoRecoveryFlow::InPlaceMove ? "in_place_move" : "visit_return_move")
            << "\",\"steps_executed\":" << res.steps_executed
            << ",\"total_steps\":" << res.total_steps
            << ",\"escaped\":" << (res.escaped ? "true" : "false")
            << ",\"stalled_early_stop\":" << (res.stalled_early_stop ? "true" : "false")
            << ",\"precheck_failed\":" << (res.precheck_failed ? "true" : "false")
            << "}";
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric(payload.str());
}

Result<std::vector<std::size_t>> collect_raw_movement_indices_and_check_cap(const AutoRecoveryConfig& cfg) {
    const int step_cap = std::clamp(cfg.max_steps, 1, kHardMaxStepsCap);
    std::vector<std::size_t> active_orig_indices;
    if (normalize_token(cfg.movements_json).empty()) {
        return Result<std::vector<std::size_t>>::success(std::move(active_orig_indices));
    }
    const auto raw_parsed = parse_json(cfg.movements_json);
    if (!raw_parsed.ok() || !raw_parsed.value.is_array()) {
        return Result<std::vector<std::size_t>>::success(std::move(active_orig_indices));
    }
    const auto& arr = raw_parsed.value.as_array();
    if (static_cast<int>(arr.size()) > step_cap) {
        return Result<std::vector<std::size_t>>::failure(
            "自定义步进数量超限（当前 " + std::to_string(arr.size()) +
            " 步，上限 " + std::to_string(step_cap) + " 步）");
    }
    active_orig_indices.reserve(arr.size());
    for (std::size_t raw_i = 0; raw_i < arr.size(); ++raw_i) {
        bool is_off = false;
        const JsonValue& item = arr[raw_i];
        if (item.is_array() && !item.as_array().empty() && item.as_array()[0].is_string()) {
            is_off = (normalize_token(item.as_array()[0].as_string()) == "off");
        } else if (item.is_object()) {
            if (const auto* dr = item.find("dir"); dr && dr->is_string()) {
                is_off = (normalize_token(dr->as_string()) == "off");
            } else if (const auto* d = item.find("direction"); d && d->is_string()) {
                is_off = (normalize_token(d->as_string()) == "off");
            } else if (const auto* k = item.find("kind"); k && k->is_string()) {
                is_off = (normalize_token(k->as_string()) == "off");
            }
        }
        if (!is_off) {
            active_orig_indices.push_back(raw_i + 1);
        }
    }
    return Result<std::vector<std::size_t>>::success(std::move(active_orig_indices));
}

Result<bool> validate_steps_for_flow(const AutoRecoveryConfig& cfg) {
    const int step_cap = std::clamp(cfg.max_steps, 1, kHardMaxStepsCap);
    const double dur_cap = std::clamp(cfg.max_step_duration_s, 0.01, 30.0);

    const auto raw_idx_res = collect_raw_movement_indices_and_check_cap(cfg);
    if (!raw_idx_res.ok()) {
        return Result<bool>::failure(raw_idx_res.error);
    }
    const auto& orig_indices = raw_idx_res.value;

    int active_count = 0;
    for (std::size_t i = 0; i < cfg.steps.size(); ++i) {
        const auto& s = cfg.steps[i];
        if (s.kind == PostHomeMoveKind::Off) {
            continue;
        }
        const std::size_t display_idx =
            (static_cast<std::size_t>(active_count) < orig_indices.size())
                ? orig_indices[static_cast<std::size_t>(active_count)]
                : (i + 1);
        ++active_count;
        if (!std::isfinite(s.duration_s) || s.duration_s < 0.01 || s.duration_s > dur_cap) {
            return Result<bool>::failure("第 " + std::to_string(display_idx) +
                                         " 步时长超出有效范围（0.01~" +
                                         std::to_string(static_cast<int>(std::round(dur_cap))) + " 秒）");
        }
        if (s.kind == PostHomeMoveKind::Angle && !std::isfinite(s.angle_deg)) {
            return Result<bool>::failure("第 " + std::to_string(display_idx) + " 步角度值非法");
        }
    }

    if (active_count > step_cap) {
        return Result<bool>::failure("自定义步进数量超限（当前 " + std::to_string(active_count) +
                                     " 步，上限 " + std::to_string(step_cap) + " 步）");
    }
    if (cfg.flow == AutoRecoveryFlow::InPlaceMove && active_count == 0) {
        return Result<bool>::failure("原地脱困模式至少需要 1 个有效移动或等待步骤");
    }
    return Result<bool>::success(true);
}

} // namespace

const char* auto_recovery_flow_label_cn(AutoRecoveryFlow flow) noexcept {
    switch (flow) {
        case AutoRecoveryFlow::VisitReturnMove:
            return "拜访回家并移动";
        case AutoRecoveryFlow::InPlaceMove:
            return "原地脱困";
    }
    return "拜访回家并移动";
}

double compute_recovery_frame_displacement_mad(const ImageView& before_bgr,
                                               const ImageView& after_bgr) noexcept {
    if (before_bgr.empty() || after_bgr.empty()) {
        return 0.0;
    }
    if (before_bgr.width() != after_bgr.width() || before_bgr.height() != after_bgr.height() ||
        before_bgr.channels() < 3 || after_bgr.channels() < 3) {
        return 0.0;
    }
    const int w = before_bgr.width();
    const int h = before_bgr.height();
    // 聚焦屏幕中部 60% 世界区域，避开顶部状态栏与底部摇杆/按钮 HUD 干扰。
    const int x0 = w / 5;
    const int x1 = w - w / 5;
    const int y0 = h / 5;
    const int y1 = h - h / 5;
    const int step = std::max(1, std::min(w, h) / 64);

    double sum_abs = 0.0;
    int samples = 0;
    for (int y = y0; y < y1; y += step) {
        const std::uint8_t* row_a = before_bgr.row(y);
        const std::uint8_t* row_b = after_bgr.row(y);
        for (int x = x0; x < x1; x += step) {
            const int idx = x * before_bgr.channels();
            const int g_a = (static_cast<int>(row_a[idx]) * 29 +
                             static_cast<int>(row_a[idx + 1]) * 150 +
                             static_cast<int>(row_a[idx + 2]) * 77) >> 8;
            const int g_b = (static_cast<int>(row_b[idx]) * 29 +
                             static_cast<int>(row_b[idx + 1]) * 150 +
                             static_cast<int>(row_b[idx + 2]) * 77) >> 8;
            sum_abs += std::abs(g_a - g_b);
            ++samples;
        }
    }
    return samples > 0 ? (sum_abs / static_cast<double>(samples)) : 0.0;
}

Result<AutoRecoveryConfig> AutoRecoveryConfig::from_json(std::string_view json_text) {
    AutoRecoveryConfig cfg{};
    const std::string trimmed = normalize_token(json_text);
    if (!trimmed.empty()) {
        auto parsed = parse_json(json_text);
        if (!parsed.ok() || !parsed.value.is_object()) {
            return Result<AutoRecoveryConfig>::failure(
                "自动复位参数 JSON 解析失败：" + (parsed.ok() ? std::string("根节点必须为对象") : parsed.error));
        }
        const JsonValue& root = parsed.value;

        if (const auto* f = root.find("flow")) {
            if (!parse_flow_value(*f, cfg.flow)) {
                return Result<AutoRecoveryConfig>::failure(
                    "自动复位 flow 参数无效（仅支持 visit_return_move 或 in_place_move）");
            }
        } else if (const auto* cm = root.find("custom_movement")) {
            if (!parse_flow_value(*cm, cfg.flow)) {
                return Result<AutoRecoveryConfig>::failure(
                    "自动复位 custom_movement 参数无效（仅支持 visit_return_move 或 in_place_move）");
            }
        }

        if (const auto* ms = root.find("max_steps")) {
            if (!ms->is_number()) {
                return Result<AutoRecoveryConfig>::failure("max_steps 必须为数字");
            }
            const int v = static_cast<int>(std::lround(ms->as_double()));
            if (v < 1 || v > kHardMaxStepsCap) {
                return Result<AutoRecoveryConfig>::failure("max_steps 超出范围（需在 1~50 内）");
            }
            cfg.max_steps = v;
        }

        if (const auto* md = root.find("max_step_duration_s")) {
            if (!md->is_number() || !std::isfinite(md->as_double()) ||
                md->as_double() < 0.01 || md->as_double() > 30.0) {
                return Result<AutoRecoveryConfig>::failure("max_step_duration_s 需在 0.01~30 秒内");
            }
            cfg.max_step_duration_s = md->as_double();
        }

        if (const auto* st = root.find("stall_mad_threshold")) {
            if (st->is_number() && std::isfinite(st->as_double()) && st->as_double() >= 0.0) {
                cfg.stall_mad_threshold = st->as_double();
            }
        }
        if (const auto* sl = root.find("stall_consecutive_limit")) {
            if (sl->is_number() && sl->as_double() >= 1.0) {
                cfg.stall_consecutive_limit = std::clamp(static_cast<int>(std::lround(sl->as_double())), 1, 10);
            }
        }
        if (const auto* dc = root.find("enable_displacement_check")) {
            if (dc->is_bool()) {
                cfg.enable_displacement_check = dc->as_bool();
            }
        }

        if (const auto* mv = root.find("movements")) {
            if (mv->is_string()) {
                cfg.movements_json = mv->as_string();
            } else if (mv->is_array()) {
                cfg.movements_json = mv->dump();
            } else {
                return Result<AutoRecoveryConfig>::failure("movements 必须为 JSON 数组或数组字符串");
            }
        }
    }

    auto parsed_steps = parse_post_home_movement_steps(cfg.movements_json, cfg.max_step_duration_s);
    if (!parsed_steps.ok()) {
        return Result<AutoRecoveryConfig>::failure(parsed_steps.error);
    }
    cfg.steps = std::move(parsed_steps.value);

    auto valid = validate_steps_for_flow(cfg);
    if (!valid.ok()) {
        return Result<AutoRecoveryConfig>::failure(valid.error);
    }
    return Result<AutoRecoveryConfig>::success(std::move(cfg));
}

AutoRecoveryResult run_auto_recovery(TaskContext& ctx, std::string_view json_param) {
    auto parsed = AutoRecoveryConfig::from_json(json_param);
    if (!parsed.ok()) {
        AutoRecoveryResult res{};
        res.ok = false;
        res.escaped = false;
        res.precheck_failed = true;
        res.message = parsed.error;
        emit_recovery_summary(ctx, res);
        return res;
    }
    return run_auto_recovery(ctx, parsed.value);
}

AutoRecoveryResult run_auto_recovery(TaskContext& ctx, const AutoRecoveryConfig& cfg) {
    AutoRecoveryResult res{};
    res.flow = cfg.flow;
    for (const auto& s : cfg.steps) {
        if (s.kind != PostHomeMoveKind::Off) {
            ++res.total_steps;
        }
    }

    auto valid = validate_steps_for_flow(cfg);
    if (!valid.ok()) {
        res.ok = false;
        res.escaped = false;
        res.precheck_failed = true;
        res.message = valid.error;
        emit_recovery_summary(ctx, res);
        return res;
    }

    if (!ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少触控、时钟或坐标映射依赖";
        emit_recovery_summary(ctx, res);
        return res;
    }
    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "任务在启动前已停止";
        emit_recovery_summary(ctx, res);
        return res;
    }

    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    MoveReleaseGuard release_guard(&stick, /*release_all_contacts=*/true);
    NetworkReconnectGuard net_guard(NetworkReconnectConfig{});

    auto apply_net_abort = [&](const NetworkRecoveryResult& nr) {
        res.ok = false;
        res.escaped = false;
        res.network_fatal = nr.is_fatal();
        res.error_code = nr.error_code;
        res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
        emit_recovery_summary(ctx, res);
    };

    auto apply_capture_abort = [&](std::string_view stage, std::string_view err) {
        res.ok = false;
        res.escaped = false;
        res.error_code = "CAPTURE_FAILED";
        res.message = std::string(stage) + "截屏失败" + (err.empty() ? std::string{} : (": " + std::string(err)));
        emit_recovery_summary(ctx, res);
    };

    // 首触前预检：若帧源可用，先确认截屏正常且无异地顶号/支付/人工登录阻断弹窗（无需依赖常规主世界 HUD，兼容鱼塘卡视角）。
    Image preflight_frame;
    if (ctx.frames != nullptr) {
        auto init_cap = ctx.frames->capture();
        if (!init_cap.ok() || init_cap.value.empty()) {
            apply_capture_abort("自动复位启动", init_cap.error);
            return res;
        }
        preflight_frame = std::move(init_cap.value);
        const auto nr = net_guard.check_and_recover(
            ctx, preflight_frame.view(), &stick, /*require_visual_hint=*/false);
        if (!nr.ok_to_continue()) {
            apply_net_abort(nr);
            return res;
        }
        if (nr.recovered() && !nr.last_frame.empty()) {
            preflight_frame = nr.last_frame.clone();
        }
    }

    if (cfg.flow == AutoRecoveryFlow::InPlaceMove) {
        ctx.emit_log("开始执行自动复位[原地脱困]：跳过拜访与回家，直接执行 " +
                     std::to_string(res.total_steps) + " 步自定义移动");
        int consecutive_stalls = 0;
        int active_index = 0;
        int motion_steps = 0;
        int displaced_steps = 0;

        for (const auto& step : cfg.steps) {
            if (step.kind == PostHomeMoveKind::Off) {
                continue;
            }
            ++active_index;
            if (ctx.should_stop()) {
                res.ok = false;
                res.escaped = false;
                res.message = "原地脱困途中收到停止信号";
                emit_recovery_summary(ctx, res);
                return res;
            }

            const bool is_motion = is_motion_step(step.kind);
            if (is_motion) {
                ++motion_steps;
            }
            const bool check_disp = cfg.enable_displacement_check &&
                                    ctx.frames != nullptr &&
                                    is_motion;
            Image before_frame;
            if (check_disp) {
                if (!preflight_frame.empty()) {
                    before_frame = std::move(preflight_frame);
                } else {
                    auto cap = ctx.frames->capture();
                    if (!cap.ok() || cap.value.empty()) {
                        apply_capture_abort("原地脱困第 " + std::to_string(active_index) + " 步前", cap.error);
                        return res;
                    }
                    before_frame = std::move(cap.value);
                    const auto nr = net_guard.check_throttled(
                        ctx, before_frame.view(), &stick, 2.0, /*require_visual_hint=*/true, 8.0);
                    if (!nr.ok_to_continue()) {
                        apply_net_abort(nr);
                        return res;
                    }
                    if (nr.recovered() && !nr.last_frame.empty()) {
                        before_frame = nr.last_frame.clone();
                    }
                }
            } else {
                preflight_frame = {};
            }

            const std::vector<PostHomeMovementStep> single_step{step};
            const auto move_res = execute_post_home_movements(ctx, stick, single_step, cfg.max_step_duration_s);
            res.total_duration_s += move_res.total_duration_s;
            if (!move_res.ok) {
                res.ok = false;
                res.escaped = false;
                res.message = "原地脱困第 " + std::to_string(active_index) + " 步失败：" + move_res.message;
                emit_recovery_summary(ctx, res);
                return res;
            }
            res.steps_executed += move_res.steps_executed;

            if (check_disp && !ctx.should_stop()) {
                auto cap = ctx.frames->capture();
                if (!cap.ok() || cap.value.empty()) {
                    apply_capture_abort("原地脱困第 " + std::to_string(active_index) + " 步后", cap.error);
                    return res;
                }
                Image after_frame = std::move(cap.value);
                if (const auto nr = net_guard.check_throttled(
                        ctx, after_frame.view(), &stick, 2.0, /*require_visual_hint=*/true, 8.0);
                    !nr.ok_to_continue()) {
                    apply_net_abort(nr);
                    return res;
                }
                const double mad = compute_recovery_frame_displacement_mad(before_frame.view(), after_frame.view());
                if (mad < cfg.stall_mad_threshold) {
                    if (const auto nr = net_guard.check_and_recover(
                            ctx, after_frame.view(), &stick, /*require_visual_hint=*/false);
                        !nr.ok_to_continue()) {
                        apply_net_abort(nr);
                        return res;
                    }
                    ++consecutive_stalls;
                    ++res.stall_steps;
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "%.2f", mad);
                    ctx.emit_log("[warn] 原地脱困第 " + std::to_string(active_index) +
                                 " 步未检测到明显位移（MAD=" + std::string(buf) +
                                 "，连续 " + std::to_string(consecutive_stalls) + "/" +
                                 std::to_string(cfg.stall_consecutive_limit) + " 次）");
                    if (consecutive_stalls >= cfg.stall_consecutive_limit) {
                        res.ok = false;
                        res.escaped = false;
                        res.stalled_early_stop = true;
                        res.message = "连续多步未检测到位移，已提前中止避免无效顶墙";
                        emit_recovery_summary(ctx, res);
                        return res;
                    }
                } else {
                    consecutive_stalls = 0;
                    ++displaced_steps;
                }
            }
        }

        if (ctx.should_stop()) {
            res.ok = false;
            res.escaped = false;
            res.message = "原地脱困被中止";
        } else if (motion_steps <= 0) {
            res.ok = false;
            res.escaped = false;
            res.message = "原地脱困未包含有效移动步骤，未产生脱困位移";
        } else if (cfg.enable_displacement_check && ctx.frames != nullptr && displaced_steps <= 0) {
            res.ok = false;
            res.escaped = false;
            res.message = "原地脱困全部移动步骤均未检测到明显位移";
        } else {
            res.ok = true;
            res.escaped = true;
            res.message = "原地脱困步进全部完成";
        }
        emit_recovery_summary(ctx, res);
        return res;
    }

    // VisitReturnMove：拜访好友星球 -> 回家 -> 等待主世界 HUD -> 执行自定义步进。
    nav::UnstuckConfig ucfg{};
    ucfg.enable_visit_unstuck = true;
    ucfg.exit_dock_to_coast = false;
    ucfg.max_attempts = 1;
    ucfg.cooldown_s = 0.0;
    nav::UnstuckState ustate{};

    const UnstuckResult unstuck = try_unstuck_recovery_with_post_home_steps(
        ctx, &stick, nullptr, ucfg, ustate, cfg.steps);
    res.ok = unstuck.recovered && !ctx.should_stop();
    res.escaped = res.ok;
    res.steps_executed = res.ok ? res.total_steps : 0;
    res.message = unstuck.message;
    emit_recovery_summary(ctx, res);
    return res;
}

} // namespace petit
