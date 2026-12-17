#include "recovery_star_code.hpp"

#include <cctype>
#include <string>
#include <vector>

#include "petit/json_lite.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "task_internal.hpp"

namespace petit {
namespace {

std::string trim_ascii(std::string_view raw) {
    std::size_t b = 0;
    while (b < raw.size() && std::isspace(static_cast<unsigned char>(raw[b]))) {
        ++b;
    }
    std::size_t e = raw.size();
    while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1]))) {
        --e;
    }
    return std::string(raw.substr(b, e - b));
}

void emit_recovery_metric(TaskContext& ctx, const AutoRecoveryStarCodeResult& res) {
    // 严格隐私红线：遥测/日志绝不携带任何星空码原文或片段。
    JsonValue m = JsonValue::object();
    m.set("event", "auto_recovery_summary");
    m.set("visit_mode", res.visit_mode);
    m.set("ok", res.ok);
    m.set("movement_steps", res.movement_steps_executed);
    if (!res.failure_reason_code.empty()) {
        m.set("failure_reason_code", res.failure_reason_code);
        m.set("failure_reason_label", res.failure_reason_label);
    }
    ctx.emit_log("@@PETIT:METRIC@@ " + m.dump());
}

} // namespace

StarCodeValidationResult validate_auto_recovery_star_code(std::string_view raw) {
    StarCodeValidationResult out{};
    const std::string trimmed = trim_ascii(raw);
    if (trimmed.empty()) {
        out.error_message = "已开启指定星空码复位，但未填写星空码";
        return out;
    }
    if (trimmed.size() != 8u) {
        out.error_message = "星空码格式无效（需为 8 位字母与数字组合且至少包含 1 位字母）";
        return out;
    }
    bool has_letter = false;
    std::string upper;
    upper.reserve(trimmed.size());
    for (unsigned char ch : trimmed) {
        if (std::isalpha(ch)) {
            has_letter = true;
            upper.push_back(static_cast<char>(std::toupper(ch)));
        } else if (std::isdigit(ch)) {
            upper.push_back(static_cast<char>(ch));
        } else {
            out.error_message = "星空码格式无效（仅允许英文字母与数字）";
            return out;
        }
    }
    if (!has_letter) {
        out.error_message = "星空码格式无效（需至少包含 1 位英文字母）";
        return out;
    }
    out.valid = true;
    out.normalized = std::move(upper);
    return out;
}

AutoRecoveryStarCodeConfig AutoRecoveryStarCodeConfig::from_json(std::string_view json_text) {
    AutoRecoveryStarCodeConfig c{};
    if (trim_ascii(json_text).empty()) {
        return c;
    }
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        c.valid = false;
        c.error_message = "自动复位参数 JSON 格式无效";
        return c;
    }
    const auto& o = parsed.value;
    if (const auto* f = o.find("use_star_code")) {
        if (f->is_bool()) {
            c.use_star_code = f->as_bool(false);
        } else if (f->is_string()) {
            const std::string v = trim_ascii(f->as_string());
            c.use_star_code = (v == "true" || v == "1" || v == "on" || v == "yes");
        } else {
            c.valid = false;
            c.error_message = "use_star_code 参数类型无效";
            return c;
        }
    }
    if (const auto* f = o.find("star_code"); f && f->is_string()) {
        c.star_code = trim_ascii(f->as_string());
    } else if (const auto* f2 = o.find("visit_star_code"); f2 && f2->is_string()) {
        c.star_code = trim_ascii(f2->as_string());
    }
    if (const auto* f = o.find("movements"); f && f->is_string()) {
        c.movements_raw = f->as_string();
    }
    if (const auto* f = o.find("exit_dock_to_coast")) {
        c.exit_dock_to_coast = f->as_bool(false);
    }

    // 两种拜访方式严格互斥：未开启指定星空码时清空星空码，防止误走星空码路径。
    if (!c.use_star_code) {
        c.star_code.clear();
    } else {
        const auto check = validate_auto_recovery_star_code(c.star_code);
        if (!check.valid) {
            c.valid = false;
            c.star_code.clear();
            c.error_message = check.error_message;
        } else {
            c.star_code = check.normalized;
        }
    }
    return c;
}

AutoRecoveryStarCodeResult run_auto_recovery_with_star_code(TaskContext& ctx,
                                                            const AutoRecoveryStarCodeConfig& cfg) {
    AutoRecoveryStarCodeResult res{};
    res.visit_mode = cfg.use_star_code ? "star_code" : "friend_list";

    if (!cfg.valid) {
        res.failure_reason_code = cfg.use_star_code ? "invalid_star_code" : "invalid_config";
        res.failure_reason_label = cfg.error_message.empty() ? "自动复位参数无效" : cfg.error_message;
        res.summary = "自动复位未执行：" + res.failure_reason_label;
        detail::emit_err(ctx, res.summary);
        emit_recovery_metric(ctx, res);
        return res;
    }

    std::string validated_code;
    if (cfg.use_star_code) {
        const auto check = validate_auto_recovery_star_code(cfg.star_code);
        if (!check.valid) {
            res.failure_reason_code = "invalid_star_code";
            res.failure_reason_label = check.error_message;
            res.summary = "自动复位未执行：" + check.error_message;
            detail::emit_err(ctx, res.summary);
            emit_recovery_metric(ctx, res);
            return res;
        }
        validated_code = check.normalized;
    }

    std::vector<PostHomeMovementStep> steps;
    if (!trim_ascii(cfg.movements_raw).empty()) {
        auto parsed_steps = parse_post_home_movement_steps(cfg.movements_raw);
        if (!parsed_steps.ok()) {
            res.failure_reason_code = "invalid_movements";
            res.failure_reason_label = parsed_steps.error.empty()
                                           ? "自定义移动步骤配置无效"
                                           : parsed_steps.error;
            res.summary = "自动复位未执行：" + res.failure_reason_label;
            detail::emit_err(ctx, res.summary);
            emit_recovery_metric(ctx, res);
            return res;
        }
        steps = std::move(parsed_steps.value);
    }

    if (!ctx.frames || !ctx.touch || !ctx.mapper || !ctx.clock || ctx.should_stop()) {
        res.failure_reason_code = "context_unavailable";
        res.failure_reason_label = "运行上下文不可用或任务已停止";
        res.summary = "自动复位中止：" + res.failure_reason_label;
        detail::emit_warn(ctx, res.summary);
        emit_recovery_metric(ctx, res);
        return res;
    }

    // 严格按指定星空码模式预检文本输入可用性：缺失时直接停止，绝不回退好友列表。
    if (cfg.use_star_code && ctx.text_input == nullptr) {
        res.failure_reason_code = "text_input_unavailable";
        res.failure_reason_label = "文本输入接口不可用，无法执行指定星空码拜访";
        res.summary = "自动复位（指定星空码）失败：" + res.failure_reason_label;
        detail::emit_warn(ctx, res.summary);
        emit_recovery_metric(ctx, res);
        return res;
    }

    nav::UnstuckConfig ucfg{};
    ucfg.enable_visit_unstuck = true;
    ucfg.exit_dock_to_coast = cfg.exit_dock_to_coast;
    ucfg.max_attempts = 1;
    ucfg.cooldown_s = 0.0;
    if (cfg.use_star_code) {
        // 复用 Android 端已有 VisitStarCode 路径；task_recovery.cpp 保证配置星空码时绝不回退好友列表。
        ucfg.visit_star_code = validated_code;
    }

    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    nav::UnstuckState ustate{};
    const auto ur = try_unstuck_recovery(ctx, &stick, nullptr, ucfg, ustate);
    if (!ur.recovered) {
        res.ok = false;
        res.failure_reason_code =
            ur.failure_reason_code.empty() ? "visit_failed" : ur.failure_reason_code;
        res.failure_reason_label =
            ur.failure_reason_label.empty() ? ur.message : ur.failure_reason_label;
        res.summary = std::string(cfg.use_star_code ? "自动复位（指定星空码）失败："
                                                    : "自动复位（好友拜访）失败：") +
                      res.failure_reason_label;
        detail::emit_warn(ctx, res.summary);
        emit_recovery_metric(ctx, res);
        return res;
    }

    if (!steps.empty() && !ctx.should_stop()) {
        const auto mv = execute_post_home_movements(ctx, stick, steps);
        res.movement_steps_executed = mv.steps_executed;
        if (!mv.ok) {
            res.ok = false;
            res.failure_reason_code = "post_home_move_failed";
            res.failure_reason_label = mv.message;
            res.summary = "自动复位已回家，但自定义移动未完成：" + mv.message;
            detail::emit_warn(ctx, res.summary);
            emit_recovery_metric(ctx, res);
            return res;
        }
    }

    res.ok = true;
    res.summary = std::string(cfg.use_star_code ? "自动复位完成（指定星空码拜访回家"
                                                : "自动复位完成（好友拜访回家") +
                  (res.movement_steps_executed > 0
                       ? ("，自定义移动 " + std::to_string(res.movement_steps_executed) + " 步）")
                       : "）");
    detail::emit_info(ctx, res.summary);
    emit_recovery_metric(ctx, res);
    return res;
}

} // namespace petit
