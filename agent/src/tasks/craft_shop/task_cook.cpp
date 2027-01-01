#include "petit/cooking_task.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/json/json_extract.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/cooking_plan_runner.hpp"
#include "petit/json_lite.hpp"
#include "petit/network_recovery.hpp"
#include "cooking_skip_controller.hpp"
#include "cooking_vision.hpp"
#include "craft_shop_internal.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace {

using detail::craft_shop::parse_rounds_spec;
using namespace detail::cook;

} // namespace

// ---- 配置解析与枚举转换 ----

const char* cook_mode_to_string(CookMode mode) {
    switch (mode) {
    case CookMode::AutoCook: return "auto_cook";
    case CookMode::AssistOnly: return "assist_only";
    }
    return "auto_cook";
}

const char* cook_max_quality_to_string(CookMaxQuality quality) {
    switch (quality) {
    case CookMaxQuality::White: return "white";
    case CookMaxQuality::Blue: return "blue";
    case CookMaxQuality::Purple: return "purple";
    case CookMaxQuality::Gold: return "gold";
    }
    return "blue";
}

const char* mobile_cook_slot_rarity_to_string(MobileCookSlotRarity rarity) {
    switch (rarity) {
    case MobileCookSlotRarity::Normal: return "normal";
    case MobileCookSlotRarity::Blue: return "blue";
    case MobileCookSlotRarity::Purple: return "purple";
    case MobileCookSlotRarity::Gold: return "gold";
    case MobileCookSlotRarity::Radiant: return "radiant";
    case MobileCookSlotRarity::Unknown: break;
    }
    return "unknown";
}

CookMode parse_cook_mode(std::string_view raw) {
    const std::string norm = common::to_lower_ascii(common::trim_ascii_view(raw));
    if (norm == "assist_only" || norm == "assist") {
        return CookMode::AssistOnly;
    }
    return CookMode::AutoCook;
}

CookMaxQuality parse_cook_max_quality(std::string_view raw) {
    const std::string norm = common::to_lower_ascii(common::trim_ascii_view(raw));
    if (norm == "white" || norm == "normal") return CookMaxQuality::White;
    if (norm == "blue") return CookMaxQuality::Blue;
    if (norm == "purple") return CookMaxQuality::Purple;
    if (norm == "gold") return CookMaxQuality::Gold;
    return CookMaxQuality::Blue;
}

bool is_slot_rarity_allowed(MobileCookSlotRarity rarity, CookMaxQuality max_quality) {
    // 硬红线：Unknown 与 Radiant（炫彩/焕彩）在任何品质上限下绝对不允许消耗。
    if (rarity == MobileCookSlotRarity::Unknown || rarity == MobileCookSlotRarity::Radiant) {
        return false;
    }
    switch (max_quality) {
    case CookMaxQuality::White:
        return rarity == MobileCookSlotRarity::Normal;
    case CookMaxQuality::Blue:
        return rarity == MobileCookSlotRarity::Normal || rarity == MobileCookSlotRarity::Blue;
    case CookMaxQuality::Purple:
        return rarity == MobileCookSlotRarity::Normal || rarity == MobileCookSlotRarity::Blue ||
               rarity == MobileCookSlotRarity::Purple;
    case CookMaxQuality::Gold:
        return rarity == MobileCookSlotRarity::Normal || rarity == MobileCookSlotRarity::Blue ||
               rarity == MobileCookSlotRarity::Purple || rarity == MobileCookSlotRarity::Gold;
    }
    return false;
}

int AutoCookTaskConfig::effective_max_rounds() const {
    if (use_custom_rounds) {
        return std::clamp(custom_rounds, 0, 9999);
    }
    return std::clamp(max_rounds, 0, 10000);
}

int AutoCookTaskConfig::effective_assist_max_dishes() const {
    return std::clamp(max_dishes, 0, 500);
}

AutoCookTaskConfig AutoCookTaskConfig::from_json(std::string_view json_text) {
    AutoCookTaskConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;

    if (const auto* v = o.find("mode"); v && v->is_string()) {
        cfg.mode = parse_cook_mode(v->as_string());
    }
    if (const auto* v = o.find("max_quality"); v && v->is_string()) {
        cfg.max_quality = parse_cook_max_quality(v->as_string());
    }
    if (const auto* v = o.find("auto_max_batch"); v && v->is_bool()) {
        cfg.auto_max_batch = v->as_bool();
    }
    if (const auto* v = o.find("target_batch"); v != nullptr && v->is_number()) {
        cfg.target_batch = std::clamp(v->as_int(0), 0, MobileCookingVision::kCookMaxBatch);
    }
    if (const auto* v = o.find("use_custom_rounds"); v && v->is_bool()) {
        cfg.use_custom_rounds = v->as_bool();
    }
    if (const auto* v = o.find("custom_rounds"); v != nullptr) {
        if (v->is_number()) {
            cfg.custom_rounds = std::clamp(v->as_int(0), 0, 9999);
        } else if (v->is_string()) {
            int parsed_cr = 0;
            if (parse_rounds_spec(v->as_string(), parsed_cr)) {
                cfg.custom_rounds = std::clamp(parsed_cr, 0, 9999);
            }
        }
    }
    if (const auto* v = o.find("recipe"); v && v->is_string()) {
        cfg.recipe = resolve_cooking_recipe_name(v->as_string());
    }
    if (const auto* v = o.find("stop_when_daily_full"); v && v->is_bool()) {
        cfg.stop_when_daily_full = v->as_bool();
    }
    if (const auto* v = o.find("daily_proficiency_portions"); v != nullptr) {
        if (v->is_number()) {
            cfg.daily_proficiency_portions = std::clamp(v->as_int(0), -1, 50);
        } else if (v->is_string() && common::to_lower_ascii(common::trim_ascii(v->as_string())) == "always") {
            cfg.daily_proficiency_portions = -1;
        }
    }
    if (const auto* v = o.find("daily_prior_portions"); v != nullptr && v->is_number()) {
        cfg.daily_prior_portions = std::clamp(v->as_int(0), 0, 999);
    }
    if (const auto* v = o.find("max_rounds"); v != nullptr) {
        if (v->is_number()) {
            cfg.max_rounds = std::clamp(v->as_int(0), 0, 10000);
            cfg.has_explicit_max_rounds = true;
        } else if (v->is_string()) {
            int parsed_rounds = 0;
            if (parse_rounds_spec(v->as_string(), parsed_rounds)) {
                cfg.max_rounds = std::clamp(parsed_rounds, 0, 10000);
                cfg.has_explicit_max_rounds = true;
            }
        }
    }
    if (const auto* v = o.find("max_dishes"); v != nullptr) {
        if (v->is_number()) {
            cfg.max_dishes = std::clamp(v->as_int(20), 0, 500);
            cfg.has_explicit_max_dishes = true;
        } else if (v->is_string()) {
            int parsed_dishes = 20;
            if (parse_rounds_spec(v->as_string(), parsed_dishes)) {
                cfg.max_dishes = std::clamp(parsed_dishes, 0, 500);
                cfg.has_explicit_max_dishes = true;
            }
        }
    }
    if (const auto* v = o.find("skip_animation"); v && v->is_bool()) {
        cfg.skip_animation = v->as_bool();
    }
    if (const auto* v = o.find("auto_confirm"); v && v->is_bool()) {
        cfg.auto_confirm = v->as_bool();
    }
    if (const auto* v = o.find("auto_miracle_feast_screenshot"); v && v->is_bool()) {
        cfg.auto_miracle_feast_screenshot = v->as_bool();
    }
    if (const auto* v = o.find("miracle_feast_screenshot_dir"); v && v->is_string()) {
        cfg.miracle_feast_screenshot_dir = common::trim_ascii(v->as_string());
    }
    if (const auto* v = o.find("miracle_feast_screenshot_mask_uid"); v && v->is_bool()) {
        cfg.miracle_feast_screenshot_mask_uid = v->as_bool();
    }
    if (const auto* v = o.find("crab_guard_enabled"); v && v->is_bool()) {
        cfg.crab_guard_enabled = v->as_bool();
    } else if (const auto* v2 = o.find("crabGuardEnabled"); v2 && v2->is_bool()) {
        cfg.crab_guard_enabled = v2->as_bool();
    }
    const JsonValue* ex_items = o.find("excluded_items");
    if (ex_items == nullptr) ex_items = o.find("excludedItems");
    if (ex_items != nullptr && ex_items->is_array()) {
        std::vector<std::string> raw_excluded;
        raw_excluded.reserve(ex_items->as_array().size());
        for (const auto& item : ex_items->as_array()) {
            if (item.is_string()) {
                raw_excluded.push_back(item.as_string());
            } else if (item.is_number()) {
                const int id = static_cast<int>(item.as_int(0));
                if (id > 0) raw_excluded.push_back(std::to_string(id));
            }
        }
        cfg.excluded_items = sanitize_excluded_items(raw_excluded);
    }
    return cfg;
}

namespace {

std::string format_no_slots_diag(const ImageView& frame,
                                 const std::optional<CookStartButtonHit>& btn,
                                 const MobileSlotSafetyReport& report) {
    char buf[256];
    const int bx = btn.has_value() ? btn->box.x : -1;
    const int by = btn.has_value() ? btn->box.y : -1;
    const int bw = btn.has_value() ? btn->box.w : 0;
    const int bh = btn.has_value() ? btn->box.h : 0;
    const double bsc = btn.has_value() ? btn->score : 0.0;
    const double byr = btn.has_value() ? btn->yellow_ratio : 0.0;
    std::snprintf(
        buf, sizeof(buf),
        "frame=%dx%d btn=(%d,%d,%d,%d) sc=%.2f yr=%.2f p0=%d rim=%.2f c=%.1f pt=(%d,%d) ref_bgr=(%d,%d,%d)",
        frame.width(), frame.height(), bx, by, bw, bh, bsc, byr,
        report.p0_pass_count, report.best_probe_rim_ratio, report.best_probe_contrast,
        report.best_probe_center.x, report.best_probe_center.y,
        report.sample_p0_bgr[0], report.sample_p0_bgr[1], report.sample_p0_bgr[2]);
    return std::string(buf);
}

} // namespace

// ---- 主动连续做菜状态机入口 ----

AutoCookTaskResult run_auto_cook_task(TaskContext& ctx,
                                      const AutoCookTaskConfig& cfg_in,
                                      const MobileCookingVision* vision_override) {
    AutoCookTaskResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.stop_reason = "missing_context";
        res.message = "自动烹饪启动失败：缺少运行上下文。";
        return res;
    }

    const CookProfile profile = CookProfile::load(ctx.resolver);
    AutoCookTaskConfig cfg = cfg_in;
    profile.apply_defaults_to(cfg);
    cfg.excluded_items = sanitize_excluded_items(cfg.excluded_items);
    const bool has_excluded_items = !cfg.excluded_items.empty();

    MobileCookingVision owned_vision;
    const MobileCookingVision* vision_ptr = vision_override;
    if (vision_ptr == nullptr) {
        if (ctx.resolver != nullptr) {
            (void)owned_vision.load_from_resolver(*ctx.resolver, &profile);
        } else {
            owned_vision.apply_profile(profile);
        }
        vision_ptr = &owned_vision;
    }
    const MobileCookingVision& vision = *vision_ptr;

    if (cfg.mode == CookMode::AssistOnly) {
        return run_assist_only_loop(ctx, cfg, vision);
    }

    if (!vision.auto_cook_ready()) {
        res.ok = false;
        res.stop_reason = "missing_templates";
        res.message = "缺少自动做菜识别模板（exploration/cook_*.png），任务无法启动。";
        detail::emit_err(ctx, res.message);
        return res;
    }

    const BackpackItemRecognizer* bp =
        ctx.coastal_ai ? ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver) : nullptr;

    // Fail-Closed 红线：配置了非空禁用物品但物品识别模型未就绪/已熔断，立即停机避免误耗。
    if (has_excluded_items &&
        (bp == nullptr || !bp->ready() || !bp->bank_ready() || !bp->bank().has_catalog() || bp->circuit_open())) {
        res.ok = false;
        res.stop_reason = "excluded_item_model_unavailable";
        res.message = "已配置禁用物品但物品识别模型未就绪/已熔断，为防止误耗已停止烹饪。";
        detail::emit_err(ctx, res.message);
        return res;
    }

    const int max_rounds = cfg.effective_max_rounds();
    const bool allow_hq_modal =
        (cfg.max_quality == CookMaxQuality::Purple || cfg.max_quality == CookMaxQuality::Gold);
    const std::string resolved_recipe = resolve_cooking_recipe_name(cfg.recipe);
    int effective_daily_portions = 0;
    if (cfg.stop_when_daily_full && cfg.auto_max_batch) {
        if (cfg.daily_proficiency_portions != 0) {
            effective_daily_portions = cfg.daily_proficiency_portions;
        } else if (max_rounds == 0 && cfg.target_batch == 0) {
            const auto prof_table = load_daily_proficiency_table(ctx.resolver);
            const std::string rec_quality = lookup_recipe_quality(resolved_recipe, ctx.resolver);
            effective_daily_portions = resolve_daily_proficiency_portions(rec_quality, prof_table);
        }
    }
    auto detect_daily_proficiency_full = [&](const ImageView& frame, const CookStartButtonHit& btn) -> bool {
        if (!cfg.stop_when_daily_full || ctx.ocr == nullptr || frame.empty()) return false;
        const double sc = ctx.mapper->scale();
        const int x0 = std::clamp(btn.box.x - static_cast<int>(std::lround(110.0 * sc)), 0, std::max(0, frame.width() - 1));
        const int y0 = std::clamp(btn.box.y - static_cast<int>(std::lround(80.0 * sc)), 0, std::max(0, frame.height() - 1));
        const int x1 = std::clamp(btn.box.x + btn.box.w + static_cast<int>(std::lround(45.0 * sc)), x0 + 1, frame.width());
        const int y1 = std::clamp(btn.box.y + static_cast<int>(std::lround(12.0 * sc)), y0 + 1, frame.height());
        const Rect roi{x0, y0, x1 - x0, y1 - y0};
        for (const auto& hit : ctx.ocr->recognize(frame, roi)) {
            if (is_daily_proficiency_full_text(hit.text)) {
                return true;
            }
        }
        return false;
    };
    // 单菜模式若显式指定了蟹类菜谱（cuisine_recipes.json 任意槽位 accepts 含 "crab"），放行螃蟹护栏避免误拦截。
    const bool effective_crab_guard =
        cfg.crab_guard_enabled &&
        (resolved_recipe.empty() || !recipe_explicitly_uses_crab(resolved_recipe, ctx.resolver));
    const std::string recipe_desc = resolved_recipe.empty() ? std::string() : ("菜谱：" + resolved_recipe + "；");
    const std::string limit_desc =
        (max_rounds > 0) ? ("上限 " + std::to_string(max_rounds) + " 轮") : std::string("不限轮数");
    const std::string batch_desc = cfg.auto_max_batch ? "每轮自动拉满 5 份" : "保持当前份数";
    const std::string excluded_desc = has_excluded_items
                                          ? ("；禁用物品 " + std::to_string(cfg.excluded_items.size()) + " 项")
                                          : std::string();
    detail::emit_info(ctx, "自动烹饪已启动（" + recipe_desc + limit_desc + "；" + batch_desc + "；品质上限：" +
                               quality_short_label_cn(cfg.max_quality) + excluded_desc + "，严禁消耗炫彩/焕彩食材）。");

    if (!resolved_recipe.empty()) {
        const auto sel = select_cooking_recipe(ctx, resolved_recipe, 10, bp);
        if (!sel.ok) {
            res.ok = false;
            res.stop_reason = sel.stop_reason;
            res.message = "自动选中菜谱「" + resolved_recipe + "」失败：" + sel.stop_reason;
            detail::emit_warn(ctx, res.message);
            return res;
        }
    }

    NetworkReconnectGuard net_guard{};
    const auto has_reward_overlay = [&](const ImageView& frame) -> bool {
        return vision.detect_reward(frame, *ctx.mapper).has_value() ||
               vision.detect_reward_title(frame, *ctx.mapper).has_value();
    };

    if (!run_cook_preflight(ctx, cfg, vision, net_guard, res)) {
        return res;
    }

    // ---- 主循环：逐轮 2 帧品质复核 -> 自动拉满 5 份 -> 再 2 帧复核 -> 开火 -> 弹窗/动画/结算 ----
    int residual_reward_dismisses = 0;
    while (!ctx.should_stop()) {
        PETIT_OP_ROUND(ctx);
        if (max_rounds > 0 && res.rounds_completed >= max_rounds) {
            res.stop_reason = "max_rounds_reached";
            res.message = "已完成设定的 " + std::to_string(res.rounds_completed) + " 轮自动做菜，任务安全结束。";
            detail::emit_ok(ctx, res.message);
            break;
        }

        auto cap1 = ctx.frames->capture();
        if (!cap1.ok()) {
            res.ok = false;
            res.stop_reason = "capture_failed";
            res.message = "截屏失败: " + cap1.error;
            break;
        }
        Image frame1 = std::move(cap1.value);
        if (const int net_rc = check_cook_network_guard(ctx, net_guard, frame1.view(), /*require_visual_hint=*/true, res);
            net_rc < 0) {
            break;
        } else if (net_rc > 0) {
            continue;
        }

        // 若上一轮退出时「获得物品 / 点击屏幕继续」结算遮罩仍滞留（或刚淡入），先安全点掉再校验主界面，
        // 避免误判为 cooking_ui_closed（烹饪界面已关闭或离开）。
        if (cfg.auto_confirm && has_reward_overlay(frame1.view())) {
            if (residual_reward_dismisses < 6) {
                ++residual_reward_dismisses;
                PETIT_DBG_LOG(ctx, "[COOK] dismiss_residual_reward attempt=" +
                                       std::to_string(residual_reward_dismisses));
                const Point safe_pt = CookingDetector::safe_continue_point(*ctx.mapper);
                (void)ctx.touch->click(safe_pt.x, safe_pt.y);
                ++res.rewards;
                ctx.clock->sleep_s(std::max(cfg.poll_s, 0.12));
                continue;
            }
            res.stop_reason = "round_timeout";
            res.message = "关闭残留「获得物品」结算画面超时（已完成 " +
                          std::to_string(res.rounds_completed) + " 轮），安全停止。";
            detail::emit_warn(ctx, res.message);
            break;
        }
        residual_reward_dismisses = 0;

        if (auto hq1 = vision.detect_high_quality_warning(frame1.view(), *ctx.mapper, false, ctx.ocr); hq1.has_value()) {
            ++res.hq_cancels;
            dismiss_hq_warning(ctx, vision, hq1->cancel_pt);
            apply_confirm_modal_cancel_result(*hq1, res);
            detail::emit_warn(ctx, res.message);
            break;
        }

        auto btn1 = vision.detect_cook_button(frame1.view(), *ctx.mapper);
        // 2 帧防过渡抖动复核（#558）：界面未稳、按钮暗幕或首帧显示材料不足时复检 1 帧再定性。
        if (!btn1.has_value() || !btn1->enabled) {
            PETIT_DBG_LOG(ctx, "[COOK] btn_recheck present=" + std::to_string(btn1.has_value() ? 1 : 0) +
                                   " enabled=" + std::to_string((btn1.has_value() && btn1->enabled) ? 1 : 0));
            if (cfg.double_check_s > 0.0) {
                ctx.clock->sleep_s(cfg.double_check_s);
                if (ctx.should_stop()) break;
            }
            auto cap_retry = ctx.frames->capture();
            if (!cap_retry.ok()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "截屏失败: " + cap_retry.error;
                break;
            }
            frame1 = std::move(cap_retry.value);
            if (auto hq_r = vision.detect_high_quality_warning(frame1.view(), *ctx.mapper, false, ctx.ocr); hq_r.has_value()) {
                ++res.hq_cancels;
                dismiss_hq_warning(ctx, vision, hq_r->cancel_pt);
                apply_confirm_modal_cancel_result(*hq_r, res);
                detail::emit_warn(ctx, res.message);
                break;
            }
            btn1 = vision.detect_cook_button(frame1.view(), *ctx.mapper);
        }

        if (!btn1.has_value()) {
            if (cfg.auto_confirm && has_reward_overlay(frame1.view())) {
                continue;
            }
            if (const int net_rc = check_cook_network_guard(ctx, net_guard, frame1.view(), /*require_visual_hint=*/false, res);
                net_rc < 0) {
                break;
            } else if (net_rc > 0) {
                continue;
            }
            res.stop_reason = "cooking_ui_closed";
            res.message = "烹饪界面已关闭或离开（已完成 " + std::to_string(res.rounds_completed) + " 轮），安全停止。";
            detail::emit_info(ctx, res.message);
            break;
        }
        if (!btn1->enabled) {
            res.stop_reason = "ingredients_exhausted";
            res.message = "「开始烹饪」按钮不可用（材料已耗尽或未满足配方，共完成 " +
                          std::to_string(res.rounds_completed) + " 轮），安全停止。";
            detail::emit_info(ctx, res.message);
            break;
        }
        if (detect_daily_proficiency_full(frame1.view(), *btn1)) {
            res.stop_reason = "daily_proficiency_full";
            res.message = "检测到「今日熟练度已满」（已完成 " + std::to_string(res.rounds_completed) +
                          " 轮 / " + std::to_string(res.dishes_completed) + " 份），停止这道菜。";
            detail::emit_ok(ctx, res.message);
            break;
        }
        const int daily_done_so_far = cfg.daily_prior_portions + res.dishes_completed;
        if (is_daily_proficiency_unconfirmed(effective_daily_portions, daily_done_so_far)) {
            res.ok = false;
            res.stop_reason = "daily_unconfirmed";
            res.message = "补做 " + std::to_string(kDailyMakeUpPortions) +
                          " 份仍未识别到「今日熟练度已满」，可能识别异常，已停止这道菜。";
            detail::emit_warn(ctx, res.message);
            break;
        }

        // Layer 1：连续 2 帧稳定品质校验 + 自动拉满份数（拉满后重置 clear_frames 重验 2 帧）。
        std::vector<int> expected_rows;
        const int row_tol = std::max(4, static_cast<int>(std::lround(MobileCookingVision::kSlotRowTolerance720 * ctx.mapper->scale())));
        int retries = 0;
        int clear_frames = 0;
        bool adjust_batch = (cfg.auto_max_batch || cfg.target_batch > 0 || effective_daily_portions != 0);
        bool retried_daily_batch = false;
        int desired_batch = (cfg.target_batch > 0)
                                ? std::clamp(cfg.target_batch, 1, MobileCookingVision::kCookMaxBatch)
                                : MobileCookingVision::kCookMaxBatch;
        if (const auto cap = compute_daily_proficiency_cap(effective_daily_portions, daily_done_so_far); cap.has_value()) {
            desired_batch = std::min(desired_batch, std::clamp(*cap, 1, MobileCookingVision::kCookMaxBatch));
        }
        int round_portions = 1;

        while (!ctx.should_stop()) {
            const auto report = MobileCookingVision::inspect_slots(
                frame1.view(), *ctx.mapper, cfg.max_quality, btn1, bp, effective_crab_guard, cfg.excluded_items);
            for (const auto& sl : report.slots) {
                const bool seen = std::any_of(expected_rows.begin(), expected_rows.end(), [&](int prev_y) {
                    return std::abs(sl.center.y - prev_y) <= row_tol;
                });
                if (!seen) expected_rows.push_back(sl.center.y);
            }

            std::string reason = report.blocked_reason;
            if (report.allowed && report.slots.size() != expected_rows.size()) {
                reason = "unknown_slot";
            }

            if (!reason.empty()) {
                const bool retryable = (reason == "unknown_slot" || reason == "no_slots");
                const int max_retries = (reason == "no_slots") ? kNoSlotsFadeMaxRetries : kSlotMaxRetries;
                if (!retryable || retries >= max_retries) {
                    res.stop_reason = reason;
                    if (reason == "no_slots") {
                        // 未检测到右侧食材槽位属于视觉检测失败而非正常品质保护拦截，显式标错以触发 save_on_error 留图取证。
                        res.ok = false;
                        const std::string diag = format_no_slots_diag(frame1.view(), btn1, report);
                        PETIT_DBG_LOG(ctx, "[COOK] no_slots_abort " + diag);
                        res.message = slot_block_message_cn(reason, cfg.max_quality) +
                                      "（已完成 " + std::to_string(res.rounds_completed) + " 轮；" + diag + "）";
                        detail::emit_warn(ctx, res.message);
                    } else if (reason == "excluded_item_slot") {
                        res.message = format_excluded_slot_block_message(report, res.rounds_completed);
                        PETIT_DBG_LOG(ctx, "[COOK] excluded_item_slot slot=" +
                                               std::to_string(report.excluded_slot_index) +
                                               " id=" + std::to_string(report.excluded_item_id) +
                                               " cos=" + std::to_string(report.excluded_item_cos) +
                                               " rule=" + report.excluded_rule);
                        detail::emit_warn(ctx, res.message);
                    } else if (reason == "excluded_item_model_unavailable") {
                        res.ok = false;
                        res.message = slot_block_message_cn(reason, cfg.max_quality) +
                                      "（已完成 " + std::to_string(res.rounds_completed) + " 轮）";
                        detail::emit_err(ctx, res.message);
                    } else if (reason == "crab_slot") {
                        res.message = "检测到螃蟹食材进入右侧槽位（已开启螃蟹防误烧护栏），已立即拒做并安全停机。（已完成 " +
                                      std::to_string(res.rounds_completed) + " 轮）";
                        detail::emit_warn(ctx, res.message);
                    } else {
                        res.message = slot_block_message_cn(reason, cfg.max_quality) +
                                      "（已完成 " + std::to_string(res.rounds_completed) + " 轮）";
                        detail::emit_warn(ctx, res.message);
                    }
                    break;
                }
                clear_frames = 0;
                ++retries;
                PETIT_DBG_LOG(ctx, "[COOK] slot_retry reason=" + reason + " attempt=" +
                                       std::to_string(retries) + "/" + std::to_string(max_retries) +
                                       " rows=" + std::to_string(expected_rows.size()));
            } else {
                if (adjust_batch) {
                    adjust_batch = false;
                    auto batch = maximize_batch_quantity(
                        ctx, vision, std::move(frame1), *btn1, cfg.quantity_click_delay_s, desired_batch);
                    res.quantity_clicks += batch.clicks;
                    if (batch.count.has_value()) {
                        round_portions = std::clamp(*batch.count, 1, MobileCookingVision::kCookMaxBatch);
                    } else if (batch.state == BatchQuantityState::None) {
                        round_portions = 1;
                    } else {
                        round_portions = std::clamp(1 + batch.clicks, 1, desired_batch);
                    }
                    if (ctx.should_stop()) break;
                    if (batch.capture_failed) {
                        res.ok = false;
                        res.stop_reason = "capture_failed";
                        res.message = "截屏失败: " + batch.capture_error;
                        break;
                    }
                    frame1 = std::move(batch.frame);
                    btn1 = batch.btn;
                    if (batch.hq_hit.has_value()) {
                        ++res.hq_cancels;
                        dismiss_hq_warning(ctx, vision, batch.hq_hit->cancel_pt);
                        apply_confirm_modal_cancel_result(*batch.hq_hit, res, "调整份数时");
                        detail::emit_warn(ctx, res.message);
                        break;
                    }
                    if (!btn1.has_value() || !btn1->enabled) {
                        res.stop_reason = btn1.has_value() ? "ingredients_exhausted" : "cooking_ui_closed";
                        res.message = "调整份数后烹饪按钮不可用或界面已关闭（已完成 " +
                                      std::to_string(res.rounds_completed) + " 轮），安全停止。";
                        detail::emit_info(ctx, res.message);
                        break;
                    }
                    // PR #1881：每日熟练度限额模式下，若份数无法读出或超出本轮上限，按同上限重试一次，仍失败则报 batch_unsafe 停本菜。
                    if (effective_daily_portions != 0) {
                        const bool verified_within_cap =
                            (batch.state == BatchQuantityState::None) ||
                            (batch.count.has_value() && *batch.count >= 1 && *batch.count <= desired_batch);
                        if (!verified_within_cap) {
                            if (!retried_daily_batch) {
                                retried_daily_batch = true;
                                adjust_batch = true;
                                clear_frames = 0;
                                detail::emit_warn(ctx, "这一轮的份数调不了，按同样的份数再试一次。");
                                continue;
                            }
                            res.ok = false;
                            res.stop_reason = "batch_unsafe";
                            res.message = "无法确认本轮份数，已停止这道菜。";
                            detail::emit_warn(ctx, res.message);
                            break;
                        }
                    }
                    if (batch.clicks > 0) {
                        // 份数变化后清零连续稳定帧，强制对满额槽位重新执行 2 帧品质复核。
                        clear_frames = 0;
                        continue;
                    }
                }
                if (++clear_frames == 2) {
                    break;
                }
            }

            if (cfg.double_check_s > 0.0) {
                ctx.clock->sleep_s(cfg.double_check_s);
            }
            if (ctx.should_stop()) break;
            auto cap_next = ctx.frames->capture();
            if (!cap_next.ok()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "截屏失败: " + cap_next.error;
                break;
            }
            frame1 = std::move(cap_next.value);
            if (auto warn = vision.detect_high_quality_warning(frame1.view(), *ctx.mapper, false, ctx.ocr); warn.has_value()) {
                ++res.hq_cancels;
                dismiss_hq_warning(ctx, vision, warn->cancel_pt);
                apply_confirm_modal_cancel_result(*warn, res, "确认帧");
                detail::emit_warn(ctx, res.message);
                break;
            }
            btn1 = vision.detect_cook_button(frame1.view(), *ctx.mapper);
            if (!btn1.has_value() || !btn1->enabled) {
                res.stop_reason = btn1.has_value() ? "ingredients_exhausted" : "cooking_ui_closed";
                res.message = "确认帧检测到烹饪按钮不可用或界面已关闭（已完成 " +
                              std::to_string(res.rounds_completed) + " 轮），安全停止。";
                detail::emit_info(ctx, res.message);
                break;
            }
        }

        if (clear_frames != 2 || ctx.should_stop() || !btn1.has_value()) {
            break;
        }

        // ---- 点击「开始烹饪」 ----
        PETIT_OP_SPAN(common::OpCategory::Action, "cook");
        (void)ctx.touch->click(btn1->click_pt.x, btn1->click_pt.y);
        ctx.clock->sleep_s(0.18);

        // ---- Layer 2：弹窗拦截/放行 + 出锅加速 + 奇迹盛宴截图 + 回主界面结算 ----
        double click_started = ctx.clock->now_s();
        const double round_budget_s = std::max(cfg.post_click_timeout_s, cfg.round_clear_timeout_s);
        double round_deadline = click_started + round_budget_s;
        double hard_round_deadline = round_deadline + 12.0;
        int click_retries = 0;
        int hq_confirm_attempts = 0;
        int unknown_modal_retries = 0;
        double next_hq_confirm_at = 0.0;
        int disabled_streak = 0;
        std::optional<double> disabled_since;
        bool left_main_screen = false;
        int return_menu_streak = 0;
        bool reward_seen = false;
        double next_backpack_check = click_started;
        // #728/#968：主动烹饪启用 require_full_reward 与 round_budget_s 窗口，等待完整获得物品渲染后再关闭。
        MobileCookingSkipController skip_ctrl(
            vision, false, cfg.skip_animation, cfg.auto_confirm,
            /*require_full_reward=*/true, round_budget_s,
            cfg.skip_cooldown_s, cfg.stage2_cooldown_s, cfg.reward_cooldown_s, cfg.reward_fade_hold_s);
        double next_act_at = 0.0;
        MiracleFeastRoundTracker round_miracle{
            cfg.auto_miracle_feast_screenshot,
            false,
            cfg.miracle_feast_screenshot_dir,
            cfg.miracle_feast_screenshot_mask_uid,
            cfg.miracle_feast_pause_s,
        };
        bool returned_to_menu = false;
        bool aborted = false;

        while (!ctx.should_stop()) {
            const double now = ctx.clock->now_s();
            auto cap = ctx.frames->capture();
            if (!cap.ok()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "截屏失败: " + cap.error;
                aborted = true;
                break;
            }
            const ImageView fv = cap.value.view();
            if (const int net_rc = check_cook_network_guard(ctx, net_guard, fv, /*require_visual_hint=*/true, res);
                net_rc < 0) {
                aborted = true;
                break;
            } else if (net_rc > 0) {
                round_deadline = std::max(round_deadline, ctx.clock->now_s() + cfg.round_clear_timeout_s);
                continue;
            }

            // 优先级 1：烹饪确认弹窗权威分类拦截（普适防焕彩硬红线）：
            // - RadiantCreature：任何品质上限（含 Purple/Gold）下绝对禁止点确认，立即点「取消」并停机；
            // - Unknown：Fail-Closed！即使开启 Purple/Gold 也严禁盲点确认，最多补读 2 帧 OCR 防淡入残字，
            //   仍无法正向确认为纯高品质食材弹窗则立即点「取消」并停机；
            // - HighQualityOnly：white/blue 立即点取消停机；仅 purple/gold 自动点确认。
            if (auto hq = vision.detect_high_quality_warning(fv, *ctx.mapper, true, ctx.ocr); hq.has_value()) {
                disabled_streak = 0;
                disabled_since = std::nullopt;
                PETIT_DBG_LOG(ctx, "[COOK] confirm_modal kind=" +
                                       std::string(cook_confirm_modal_kind_to_string(hq->kind)) +
                                       " title_cc=" + std::to_string(hq->title_score) +
                                       " badges=" + std::to_string(hq->warning_badge_count) +
                                       " allow_hq=" + std::to_string(allow_hq_modal ? 1 : 0));
                if (hq->kind == CookConfirmModalKind::RadiantCreature || !allow_hq_modal) {
                    ++res.hq_cancels;
                    dismiss_hq_warning(ctx, vision, hq->cancel_pt);
                    apply_confirm_modal_cancel_result(*hq, res);
                    detail::emit_warn(ctx, res.message);
                    aborted = true;
                    break;
                }
                if (hq->kind == CookConfirmModalKind::Unknown) {
                    if (unknown_modal_retries < kUnknownConfirmModalMaxRetries) {
                        ++unknown_modal_retries;
                        ctx.clock->sleep_s(std::max(cfg.poll_s, 0.12));
                        continue;
                    }
                    ++res.hq_cancels;
                    dismiss_hq_warning(ctx, vision, hq->cancel_pt);
                    apply_confirm_modal_cancel_result(*hq, res);
                    detail::emit_warn(ctx, res.message);
                    aborted = true;
                    break;
                }
                unknown_modal_retries = 0;
                if (now < next_hq_confirm_at) {
                    ctx.clock->sleep_s(cfg.poll_s);
                    continue;
                }
                if (hq_confirm_attempts < kHqConfirmMaxAttempts) {
                    ++hq_confirm_attempts;
                    ++res.hq_confirms;
                    if (res.hq_confirms == 1) {
                        detail::emit_info(ctx, "检测到高品质食材确认弹窗，当前品质上限允许，已自动点击「开始烹饪」确认。");
                    }
                    (void)ctx.touch->click(hq->confirm_pt.x, hq->confirm_pt.y);
                    ctx.clock->sleep_s(0.25);
                    const double now_done = ctx.clock->now_s();
                    click_started = now_done;
                    next_backpack_check = now_done;
                    round_deadline = std::max(round_deadline, now_done + round_budget_s);
                    hard_round_deadline = std::max(hard_round_deadline, round_deadline + 12.0);
                    next_hq_confirm_at = now_done + std::max(0.0, cfg.hq_confirm_retry_s);
                    continue;
                }
                ++res.hq_cancels;
                dismiss_hq_warning(ctx, vision, hq->cancel_pt);
                res.stop_reason = "hq_confirm_no_response";
                res.message = "点击高品质弹窗「开始烹饪」后未进入烹饪（共完成 " +
                              std::to_string(res.rounds_completed) + " 轮），已点击「取消」并停机。";
                detail::emit_warn(ctx, res.message);
                aborted = true;
                break;
            }
            unknown_modal_retries = 0;

            const bool reward_overlay = has_reward_overlay(fv);
            const auto btn = reward_overlay ? std::nullopt : vision.detect_cook_button(fv, *ctx.mapper);
            const bool returned = btn.has_value() && !btn->dimmed() && left_main_screen;
            const bool check_due =
                now >= next_backpack_check && (now - click_started) <= kBackpackWatchS;
            if (!reward_seen && (returned || check_due)) {
                const bool full = detect_cook_backpack_full(ctx, fv);
                if (ctx.should_stop()) {
                    aborted = true;
                    break;
                }
                next_backpack_check = now + kBackpackPollS;
                if (full) {
                    res.stop_reason = "backpack_full";
                    res.message = "背包已满，请先清理背包。自动做菜已停止（已完成 " +
                                  std::to_string(res.rounds_completed) + " 轮，本轮未计入）。";
                    detail::emit_warn(ctx, res.message);
                    aborted = true;
                    break;
                }
            }

            if (returned) {
                const int need_return_frames = skip_ctrl.in_stage2() ? 2 : 1;
                if (++return_menu_streak >= need_return_frames) {
                    ++res.rounds_completed;
                    res.dishes_completed += round_portions;
                    if (res.rounds_completed == 1 || (res.rounds_completed % 5 == 0)) {
                        detail::emit_ok(ctx, "已完成第 " + std::to_string(res.rounds_completed) + " 轮自动烹饪。");
                    }
                    if (cfg.settle_s > 0.0) {
                        ctx.clock->sleep_s(cfg.settle_s);
                    }
                    returned_to_menu = true;
                    break;
                }
                ctx.clock->sleep_s(cfg.poll_s);
                continue;
            }
            return_menu_streak = 0;

            double step_sleep = cfg.poll_s;
            double deadline_now = now;
            if (!btn.has_value()) {
                disabled_streak = 0;
                disabled_since = std::nullopt;
                left_main_screen = true;
                const auto d = skip_ctrl.step(fv, *ctx.mapper, now, true);
                if (d.kind == MobileCookingSkipController::Kind::Reward) {
                    reward_seen = true;
                }
                if (d.action != MobileCookingSkipController::Action::None) {
                    if (now >= next_act_at) {
                        if ((d.kind == MobileCookingSkipController::Kind::Stage2 ||
                             d.kind == MobileCookingSkipController::Kind::Reward) &&
                            round_miracle.try_capture(ctx, fv, res, &vision)) {
                            round_deadline = std::max(round_deadline, ctx.clock->now_s() + 10.0);
                            hard_round_deadline = std::max(hard_round_deadline, round_deadline + 12.0);
                            continue;
                        }
                        (void)ctx.touch->click(d.click_pt.x, d.click_pt.y);
                        ctx.clock->sleep_s(d.kind == MobileCookingSkipController::Kind::Stage2 ? 0.02 : 0.08);
                        if (d.kind == MobileCookingSkipController::Kind::Skip) ++res.skips;
                        else if (d.kind == MobileCookingSkipController::Kind::Reward) ++res.rewards;
                        else ++res.stage2_clicks;
                        const double now_done = ctx.clock->now_s();
                        skip_ctrl.on_acted(d, now_done);
                        next_act_at = now_done + d.cooldown_s;
                        if (d.kind != MobileCookingSkipController::Kind::Stage2) {
                            round_deadline = std::min(hard_round_deadline, std::max(round_deadline, now_done + 10.0));
                        }
                        deadline_now = now_done;
                    }
                    step_sleep = skip_ctrl.in_stage2() ? std::min(cfg.poll_s, cfg.stage2_poll_s) : cfg.poll_s;
                } else if (d.kind == MobileCookingSkipController::Kind::RewardFade ||
                           d.kind == MobileCookingSkipController::Kind::RewardClosing) {
                    step_sleep = (d.kind == MobileCookingSkipController::Kind::RewardFade)
                                     ? std::min(cfg.poll_s, cfg.stage2_poll_s)
                                     : cfg.poll_s;
                }
            } else if (!btn->enabled) {
                if (btn->dimmed()) {
                    disabled_streak = 0;
                    disabled_since = std::nullopt;
                } else {
                    ++disabled_streak;
                    if (!disabled_since.has_value()) disabled_since = now;
                    const int need_frames = (btn->kind == CookButtonKind::Insufficient)
                                                ? kPostClickInsufficientConfirmFrames
                                                : kPostClickDisabledConfirmFrames;
                    const double need_sec = (btn->kind == CookButtonKind::Insufficient)
                                                ? 0.0
                                                : std::max(0.0, cfg.disabled_confirm_s);
                    if (disabled_streak >= need_frames && (now - *disabled_since) >= need_sec) {
                        res.stop_reason = "ingredients_exhausted";
                        res.message = "「开始烹饪」按钮变为不可用（已完成 " +
                                      std::to_string(res.rounds_completed) + " 轮），安全停止。";
                        detail::emit_info(ctx, res.message);
                        aborted = true;
                        break;
                    }
                }
            } else {
                disabled_streak = 0;
                disabled_since = std::nullopt;
                if ((now - click_started) >= cfg.retry_after_s) {
                    if (click_retries < 1) {
                        const auto recheck = MobileCookingVision::inspect_slots(
                            fv, *ctx.mapper, cfg.max_quality, btn, bp, effective_crab_guard, cfg.excluded_items);
                        if (!recheck.allowed) {
                            res.stop_reason = recheck.blocked_reason;
                            if (recheck.blocked_reason == "no_slots") {
                                res.ok = false;
                                const std::string diag = format_no_slots_diag(fv, btn, recheck);
                                PETIT_DBG_LOG(ctx, "[COOK] recheck_no_slots_abort " + diag);
                                res.message = slot_block_message_cn(recheck.blocked_reason, cfg.max_quality) +
                                              "（已完成 " + std::to_string(res.rounds_completed) + " 轮；" + diag + "）";
                                detail::emit_warn(ctx, res.message);
                            } else if (recheck.blocked_reason == "excluded_item_slot") {
                                res.message = format_excluded_slot_block_message(recheck, res.rounds_completed);
                                PETIT_DBG_LOG(ctx, "[COOK] recheck_excluded_item_slot slot=" +
                                                       std::to_string(recheck.excluded_slot_index) +
                                                       " id=" + std::to_string(recheck.excluded_item_id) +
                                                       " cos=" + std::to_string(recheck.excluded_item_cos) +
                                                       " rule=" + recheck.excluded_rule);
                                detail::emit_warn(ctx, res.message);
                            } else if (recheck.blocked_reason == "excluded_item_model_unavailable") {
                                res.ok = false;
                                res.message = slot_block_message_cn(recheck.blocked_reason, cfg.max_quality) +
                                              "（已完成 " + std::to_string(res.rounds_completed) + " 轮）";
                                detail::emit_err(ctx, res.message);
                            } else if (recheck.blocked_reason == "crab_slot") {
                                res.message = "检测到螃蟹食材进入右侧槽位（已开启螃蟹防误烧护栏），已立即拒做并安全停机。（已完成 " +
                                              std::to_string(res.rounds_completed) + " 轮）";
                                detail::emit_warn(ctx, res.message);
                            } else {
                                res.message = slot_block_message_cn(recheck.blocked_reason, cfg.max_quality) +
                                              "（已完成 " + std::to_string(res.rounds_completed) + " 轮）";
                                detail::emit_warn(ctx, res.message);
                            }
                            aborted = true;
                            break;
                        }
                        ++click_retries;
                        click_started = now;
                        (void)ctx.touch->click(btn->click_pt.x, btn->click_pt.y);
                        ctx.clock->sleep_s(0.18);
                        continue;
                    }
                    res.stop_reason = "cook_start_no_response";
                    if (res.rounds_completed == 0) {
                        res.ok = false;
                    }
                    res.message = "点击「开始烹饪」后未进入烹饪（可能背包已满，已完成 " +
                                  std::to_string(res.rounds_completed) + " 轮），安全停止。";
                    detail::emit_warn(ctx, res.message);
                    aborted = true;
                    break;
                }
            }

            if (deadline_now >= round_deadline) {
                res.stop_reason = "round_timeout";
                res.message = "等待本轮烹饪结算超时（已完成 " +
                              std::to_string(res.rounds_completed) + " 轮），安全停止。";
                detail::emit_warn(ctx, res.message);
                aborted = true;
                break;
            }
            if (!left_main_screen && (deadline_now - click_started) >= cfg.post_click_timeout_s) {
                res.stop_reason = "cook_start_no_response";
                res.message = "等待进入烹饪超时（已完成 " +
                              std::to_string(res.rounds_completed) + " 轮），安全停止。";
                detail::emit_warn(ctx, res.message);
                aborted = true;
                break;
            }
            ctx.clock->sleep_s(step_sleep);
        }

        if (aborted || !returned_to_menu) {
            break;
        }
    }

    if (ctx.should_stop() && res.stop_reason.empty()) {
        res.stop_reason = "manual_stop";
        res.message = "自动烹饪已手动停止（共完成 " + std::to_string(res.rounds_completed) + " 轮）。";
        detail::emit_info(ctx, res.message);
    }
    if (res.message.empty()) {
        res.message = "自动烹饪结束（共完成 " + std::to_string(res.rounds_completed) + " 轮）";
    }
    if (res.miracle_feast_screenshots > 0) {
        res.message += "｜奇迹盛宴截图 " + std::to_string(res.miracle_feast_screenshots) + " 张";
    }
    return res;
}

} // namespace petit
