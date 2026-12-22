#include "petit/shop_craft.hpp"
#include "../task_internal.hpp"

#include <algorithm>
#include <string>

#include "petit/json_lite.hpp"
#include "petit/network_recovery.hpp"
#include "craft_shop_internal.hpp"

namespace petit {

namespace {

constexpr int kMaxPlusClicksPerRound = 5;
constexpr double kPlusClickSettleS = 0.12;
constexpr double kPostConfirmSettleS = 0.35;
constexpr double kAutoCraftWaitConfirmTimeoutS = 8.0;
constexpr double kAutoCraftRoundTimeoutS = 24.0;

} // namespace

AssistCraftingConfig AssistCraftingConfig::from_json(std::string_view json_text) {
    AssistCraftingConfig cfg{};
    if (json_text.empty()) return cfg;
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;

    if (const auto* v = o.find("mode"); v && v->is_string()) {
        const std::string& m = v->as_string();
        if (m == "assist_only" || m == "auto_craft") {
            cfg.mode = m;
        }
    }
    if (const auto* v = o.find("auto_max_batch"); v && v->is_bool()) {
        cfg.auto_max_batch = v->as_bool();
    }
    if (const auto* v = o.find("max_rounds"); v) {
        if (v->is_number()) {
            cfg.max_rounds = std::clamp(v->as_int(0), 0, 500);
        } else if (v->is_string()) {
            int parsed_rounds = 0;
            cfg.max_rounds = detail::craft_shop::parse_rounds_spec(
                                 v->as_string(), parsed_rounds, 500, /*empty_means_unlimited=*/true)
                                 ? std::clamp(parsed_rounds, 0, 500)
                                 : 0;
        }
    }
    if (const auto* v = o.find("skip_animation"); v && v->is_bool()) {
        cfg.skip_animation = v->as_bool();
    }
    if (const auto* v = o.find("auto_continue"); v && v->is_bool()) {
        cfg.auto_continue = v->as_bool();
    }
    if (const auto* v = o.find("prefer_accept"); v && v->is_bool()) {
        cfg.prefer_accept = v->as_bool();
    }
    if (const auto* v = o.find("idle_timeout_s"); v && v->is_number()) {
        cfg.idle_timeout_s = std::clamp(v->as_double(0.0), 0.0, 3600.0);
    }
    if (const auto* v = o.find("max_ticks"); v && v->is_number()) {
        cfg.max_ticks = std::clamp(v->as_int(0), 0, 100000);
    }
    return cfg;
}

AssistCraftingResult run_assist_crafting(TaskContext& ctx,
                                         const AssistCraftingConfig& cfg,
                                         const CraftingVision* injected_vision) {
    AssistCraftingResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.stop_reason = "missing_dependencies";
        res.message = "手工制作缺少必要运行依赖";
        return res;
    }

    CraftingVision owned_vision;
    const CraftingVision* vision = injected_vision;
    if (vision == nullptr) {
        const CookingDetector* shared_cook = (ctx.vision != nullptr) ? &ctx.vision->cooking : nullptr;
        if (ctx.resolver != nullptr) {
            (void)owned_vision.load_from_resolver(*ctx.resolver, shared_cook);
        } else if (shared_cook != nullptr) {
            owned_vision.set_shared_cooking(shared_cook);
        }
        vision = &owned_vision;
    }

    if (!vision->confirm_ready() && !vision->complete_ready() && !vision->skip_ready()) {
        res.ok = false;
        res.stop_reason = "missing_templates";
        res.message = "缺少手工制作视觉模板（craft_*_btn.png / cook_skip_icon.png）";
        return res;
    }

    const bool assist_only = (cfg.mode == "assist_only");
    CraftingSkipController::Options ctrl_opts{};
    ctrl_opts.require_menu_gate = assist_only;
    ctrl_opts.skip_animation = cfg.skip_animation;
    ctrl_opts.auto_continue = cfg.auto_continue;
    ctrl_opts.prefer_accept = cfg.prefer_accept;
    CraftingSkipController controller(*vision, ctrl_opts);

    detail::emit_info(ctx, std::string("手工制作已启动（模式=") +
                               (assist_only ? "仅辅助跳过与继续" : "主动连续制作") +
                               "，自动拉满5次=" + (cfg.auto_max_batch ? "开" : "关") +
                               "，跳过动画=" + (cfg.skip_animation ? "开" : "关") +
                               "，自动继续=" + (cfg.auto_continue ? "开" : "关") +
                               "，上限=" + (cfg.max_rounds > 0 ? std::to_string(cfg.max_rounds) + "轮" : "不限") + "）");

    double last_activity_t = ctx.clock->now_s();
    double action_cooldown_until = -1e9;
    bool round_in_flight = false;
    bool round_saw_complete_action = false;
    double round_started_t = 0.0;
    int ticks = 0;
    NetworkReconnectGuard net_guard{};

    while (!ctx.should_stop()) {
        PETIT_OP_ROUND(ctx);
        if (cfg.max_rounds > 0 && res.rounds_completed >= cfg.max_rounds) {
            res.stop_reason = "max_rounds_reached";
            break;
        }
        if (cfg.max_ticks > 0 && ticks >= cfg.max_ticks) {
            res.stop_reason = "max_ticks_reached";
            break;
        }
        ++ticks;

        const double now = ctx.clock->now_s();
        if (cfg.idle_timeout_s > 0.0 && (now - last_activity_t) >= cfg.idle_timeout_s) {
            res.stop_reason = "idle_timeout";
            break;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.ok = false;
            res.stop_reason = "capture_failed";
            res.message = "截屏失败: " + cap.error;
            break;
        }
        Image cur_frame = std::move(cap.value);
        const ImageView fv = cur_frame.view();
        const double t = ctx.clock->now_s();
        if (const auto nr = net_guard.check_throttled(
                ctx, fv, nullptr, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.error_code = nr.error_code;
            if (nr.is_fatal()) {
                res.stop_reason = "network_fatal";
                res.interrupt_reason = "network_fatal";
            } else {
                res.stop_reason = "stopped";
            }
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            break;
        } else if (nr.recovered()) {
            last_activity_t = ctx.clock->now_s();
            continue;
        }

        const bool hud_idle = (ctx.hud_probe != nullptr) && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper);
        // 实机 craft_02_detail/craft_04_done 底部为工作台暖奶油面板，会命中纯色 has_cream_bubble_body，
        // 但 DialogueDetector::detect 为空；仅在非工作台详情/完成页时启用奶油气泡兜底，避免冻结制作流程。
        const bool confirmed_dialogue =
            (ctx.dialogue != nullptr) && ctx.dialogue->detect(fv, *ctx.mapper).has_value();
        const bool craft_ui_visible =
            vision->detect_confirm_button(fv, *ctx.mapper).has_value() ||
            vision->detect_complete(fv, *ctx.mapper).has_value() ||
            vision->detect_done_accept_only(fv, *ctx.mapper).has_value();
        const bool dialogue_active =
            confirmed_dialogue ||
            (!craft_ui_visible && DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper));

        if (assist_only) {
            const auto dec = controller.step(fv, *ctx.mapper, t, hud_idle, dialogue_active);
            if (dec.kind == "craft_menu") {
                last_activity_t = t;
            }
            if (dec.action != CraftingActionKind::None) {
                if (t >= action_cooldown_until) {
                    PETIT_OP_SPAN(common::OpCategory::Action, "craft");
                    (void)ctx.touch->click(dec.click_point.x, dec.click_point.y);
                    controller.on_acted(dec, t);
                    PETIT_DBG_LOG(ctx, "[CRAFT] assist_act kind=" + dec.kind + " pt=(" +
                                           std::to_string(dec.click_point.x) + "," +
                                           std::to_string(dec.click_point.y) + ")");
                    action_cooldown_until = t + dec.cooldown_s;
                    last_activity_t = t;
                    if (dec.action == CraftingActionKind::ClickSkip) {
                        ++res.skips;
                    } else if (dec.action == CraftingActionKind::ClickContinue) {
                        ++res.continues;
                        round_saw_complete_action = true;
                    } else if (dec.action == CraftingActionKind::ClickAccept) {
                        ++res.accepts;
                        round_saw_complete_action = true;
                    }
                }
            } else if (dec.kind == "done" && round_saw_complete_action) {
                ++res.rounds_completed;
                round_saw_complete_action = false;
                last_activity_t = t;
                detail::emit_ok(ctx, "手工制作完成第 " + std::to_string(res.rounds_completed) + " 轮");
            }
            ctx.clock->sleep_s(0.10);
            continue;
        }

        // ---- 主动连续制作模式（auto_craft） ----
        if (!round_in_flight) {
            // 若启动时正好停在完成页或动画跳过页，先用控制器收尾当前轮次。
            if (const auto skip_hit = vision->detect_skip(fv, *ctx.mapper);
                cfg.skip_animation && skip_hit.has_value()) {
                controller.arm_from_craft_menu(t);
                round_in_flight = true;
                round_started_t = t;
                round_saw_complete_action = false;
                (void)ctx.touch->click(skip_hit->click_point.x, skip_hit->click_point.y);
                controller.on_acted({CraftingActionKind::ClickSkip, "skip", skip_hit->click_point, 0.18,
                                     skip_hit->primary_score, skip_hit->secondary_score},
                                    t);
                ++res.skips;
                action_cooldown_until = t + 0.18;
                last_activity_t = t;
                ctx.clock->sleep_s(0.12);
                continue;
            }
            if (cfg.auto_continue &&
                (vision->detect_complete(fv, *ctx.mapper).has_value() ||
                 vision->detect_done_accept_only(fv, *ctx.mapper).has_value())) {
                controller.arm_from_craft_menu(t);
                round_in_flight = true;
                round_started_t = t;
                round_saw_complete_action = false;
                // 留给下方 round_in_flight 分支统一处理点击与关闭确认。
            } else {
                auto confirm_hit = vision->detect_confirm_button(fv, *ctx.mapper);
                if (!confirm_hit.has_value()) {
                    const double wait_limit =
                        (cfg.idle_timeout_s > 0.0) ? cfg.idle_timeout_s : kAutoCraftWaitConfirmTimeoutS;
                    if ((t - last_activity_t) >= wait_limit) {
                        res.stop_reason = (res.craft_starts > 0) ? "craft_menu_gone" : "confirm_not_found";
                        detail::emit_warn(ctx, res.craft_starts > 0
                                                   ? "制作界面长时间未返回，手工制作安全停止"
                                                   : "未检测到制作确认按钮，手工制作超时停止");
                        break;
                    }
                    ctx.clock->sleep_s(0.15);
                    continue;
                }

                last_activity_t = t;
                PETIT_OP_SPAN(common::OpCategory::Action, "craft");
                // 可选每轮自动点「+」拉满至最大 5 次制作（材料不足时在禁用态即时停手）。
                if (cfg.auto_max_batch) {
                    for (int k = 0; k < kMaxPlusClicksPerRound && !ctx.should_stop(); ++k) {
                        const auto plus_pt =
                            vision->detect_quantity_plus_enabled(cur_frame.view(), *ctx.mapper, &(*confirm_hit));
                        if (!plus_pt.has_value()) {
                            break;
                        }
                        (void)ctx.touch->click(plus_pt->x, plus_pt->y);
                        ++res.plus_clicks;
                        ctx.clock->sleep_s(kPlusClickSettleS);
                        if (ctx.should_stop()) break;
                        auto next_cap = ctx.frames->capture();
                        if (!next_cap.ok()) {
                            res.ok = false;
                            res.stop_reason = "capture_failed";
                            res.message = "截屏失败: " + next_cap.error;
                            break;
                        }
                        cur_frame = std::move(next_cap.value);
                        confirm_hit = vision->detect_confirm_button(cur_frame.view(), *ctx.mapper);
                        if (!confirm_hit.has_value()) {
                            break;
                        }
                    }
                }
                if (!res.ok || ctx.should_stop()) break;
                if (!confirm_hit.has_value()) {
                    // 拉满数量后若确认按钮消失/变灰（材料不足或外部切页），安全退出。
                    res.stop_reason = "confirm_disabled";
                    detail::emit_info(ctx, "确认制作按钮不可用（材料不足或界面变化），安全停止");
                    break;
                }

                (void)ctx.touch->click(confirm_hit->click_point.x, confirm_hit->click_point.y);
                ++res.craft_starts;
                PETIT_DBG_LOG(ctx, "[CRAFT] start count=" + std::to_string(res.craft_starts) +
                                       " plus_total=" + std::to_string(res.plus_clicks) +
                                       " pt=(" + std::to_string(confirm_hit->click_point.x) + "," +
                                       std::to_string(confirm_hit->click_point.y) + ")");
                const double start_t = ctx.clock->now_s();
                controller.reset();
                controller.arm_from_craft_menu(start_t);
                round_in_flight = true;
                round_saw_complete_action = false;
                round_started_t = start_t;
                action_cooldown_until = start_t;
                last_activity_t = start_t;
                ctx.clock->sleep_s(kPostConfirmSettleS);
                continue;
            }
        }

        // ---- round_in_flight：推进跳过动画与完成确认 ----
        const auto dec = controller.step(fv, *ctx.mapper, t, hud_idle, dialogue_active);
        if (dec.action != CraftingActionKind::None) {
            if (t >= action_cooldown_until) {
                (void)ctx.touch->click(dec.click_point.x, dec.click_point.y);
                controller.on_acted(dec, t);
                PETIT_DBG_LOG(ctx, "[CRAFT] round_act kind=" + dec.kind + " pt=(" +
                                       std::to_string(dec.click_point.x) + "," +
                                       std::to_string(dec.click_point.y) + ")");
                action_cooldown_until = t + dec.cooldown_s;
                last_activity_t = t;
                if (dec.action == CraftingActionKind::ClickSkip) {
                    ++res.skips;
                } else if (dec.action == CraftingActionKind::ClickContinue) {
                    ++res.continues;
                    round_saw_complete_action = true;
                } else if (dec.action == CraftingActionKind::ClickAccept) {
                    ++res.accepts;
                    round_saw_complete_action = true;
                }
            }
            ctx.clock->sleep_s(0.10);
            continue;
        }

        if (!cfg.auto_continue &&
            (vision->detect_complete(fv, *ctx.mapper).has_value() ||
             vision->detect_done_accept_only(fv, *ctx.mapper).has_value())) {
            ++res.rounds_completed;
            round_in_flight = false;
            round_saw_complete_action = false;
            res.stop_reason = "awaiting_manual_continue";
            break;
        }

        if (dec.kind == "done" || (round_saw_complete_action && dec.kind == "craft_menu")) {
            if (round_saw_complete_action) {
                ++res.rounds_completed;
                detail::emit_ok(ctx, "手工制作完成第 " + std::to_string(res.rounds_completed) + " 轮");
            }
            round_in_flight = false;
            round_saw_complete_action = false;
            last_activity_t = t;
            // 若「继续制作」按钮不存在而是点了「收下」，通常意味着当前配方材料已耗尽或退出续作。
            if (res.accepts > 0 && !cfg.prefer_accept && dec.kind != "craft_menu") {
                res.stop_reason = "materials_exhausted";
                detail::emit_info(ctx, "当前配方材料已耗尽（共完成 " + std::to_string(res.rounds_completed) + " 轮），安全停止");
                break;
            }
            continue;
        }

        if ((t - round_started_t) >= kAutoCraftRoundTimeoutS) {
            res.stop_reason = "round_timeout";
            break;
        }
        ctx.clock->sleep_s(0.10);
    }

    if (ctx.should_stop() && res.stop_reason.empty()) {
        res.stop_reason = "stopped";
    }
    if (res.message.empty()) {
        if (ctx.should_stop()) {
            res.ok = false;
            res.message = "手工制作已手动停止（完成 " + std::to_string(res.rounds_completed) + " 轮）";
        } else {
            res.message = "手工制作结束（完成 " + std::to_string(res.rounds_completed) +
                          " 轮，开作 " + std::to_string(res.craft_starts) +
                          "，拉满点击 " + std::to_string(res.plus_clicks) +
                          "，跳过 " + std::to_string(res.skips) +
                          "，继续 " + std::to_string(res.continues) +
                          (res.accepts > 0 ? ("，收下 " + std::to_string(res.accepts)) : "") +
                          "）";
        }
    }
    return res;
}

} // namespace petit
