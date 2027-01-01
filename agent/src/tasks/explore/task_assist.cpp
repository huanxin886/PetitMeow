#include "explore_common.hpp"
#include "rhythm_session.hpp"
#include "../fishing/core/fishing_metrics.hpp"
#include "../task_service_bundle.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>

#include "petit/common/input/input_guards.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/explore_auto_sprint.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/harvest_toast_ocr.hpp"
#include "petit/json_lite.hpp"
#include "petit/planet_gift.hpp"
#include "petit/png_loader.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/rhythm_audio.hpp"
#include "petit/rhythm_free_press.hpp"
#include "petit/services/dialogue_service.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/services/tool_service.hpp"
#include "petit/shop_craft.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit {

namespace {

// 拾取触发模式执行器（tap 点按 / hold 长按采集花卉 / step_forward 向前一步砍树拾取）。
bool execute_pickup_trigger(TaskContext& ctx, const Point& tap_pt, PickupTriggerMode mode) {
    if (!ctx.touch || !ctx.clock || !ctx.mapper) return false;
    constexpr double kPickupHoldS = 0.65;
    if (mode == PickupTriggerMode::Hold) return detail::hold_click_action(ctx, tap_pt, kPickupHoldS);
    if (mode == PickupTriggerMode::StepForward) {
        const bool first_ok = detail::hold_click_action(ctx, tap_pt, kPickupHoldS);
        if (!first_ok || ctx.should_stop()) return first_ok;
        VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
        (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 1.0, 0.22, /*release_after=*/true);
        if (ctx.should_stop()) return true;
        ctx.clock->sleep_s(0.06);
        if (!ctx.should_stop()) (void)detail::hold_click_action(ctx, tap_pt, kPickupHoldS);
        return true;
    }
    return ctx.touch->click(tap_pt.x, tap_pt.y);
}

} // namespace

// ---- PetitExplorationAssist（11 级优先级 + 统一 L2 Dialogue/AutoEat/Tool 服务编排） ----

ExplorationAssistConfig ExplorationAssistConfig::from_json(std::string_view json_text) {
    ExplorationAssistConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;
    auto gb = [&](const char* k, bool& dst) {
        if (const auto* v = o.find(k); v && v->is_bool()) dst = v->as_bool();
    };
    gb("enable_rhythm", cfg.enable_rhythm);
    gb("enable_rhythm_audio", cfg.enable_rhythm_audio);
    if (const auto* v = o.find("enable_rhythm_free_press"); v && v->is_bool()) {
        cfg.enable_rhythm_free_press = v->as_bool();
        cfg.has_explicit_rhythm_free_press = true;
    }
    gb("enable_dialogue", cfg.enable_dialogue);
    gb("enable_auto_eat", cfg.enable_auto_eat);
    gb("enable_auto_reel", cfg.enable_auto_reel);
    if (const auto* v = o.find("auto_reel_use_knock_audio"); v && v->is_bool()) {
        cfg.auto_reel_use_knock_audio = v->as_bool();
    } else if (const auto* v2 = o.find("use_knock_audio"); v2 && v2->is_bool()) {
        cfg.auto_reel_use_knock_audio = v2->as_bool();
    }
    gb("enable_planet_gift", cfg.enable_planet_gift);
    gb("enable_pickup", cfg.enable_pickup);
    gb("enable_auto_jump", cfg.enable_auto_jump);
    gb("enable_auto_sprint", cfg.enable_auto_sprint);
    gb("enable_tongs", cfg.enable_tongs);
    gb("enable_bug_catch", cfg.enable_bug_catch);
    gb("enable_cooking", cfg.enable_cooking);
    gb("enable_crafting", cfg.enable_crafting);
    gb("enable_footprints", cfg.enable_footprints);
    gb("enable_encyclopedia", cfg.enable_encyclopedia);
    gb("allow_pick", cfg.pickup_allow_pick);
    gb("allow_harvest", cfg.pickup_allow_harvest);
    gb("allow_open", cfg.pickup_allow_open);
    if (const auto* v = o.find("allow_snowball"); v && v->is_bool()) {
        cfg.pickup_allow_snowball = v->as_bool();
        cfg.block_snowball = !cfg.pickup_allow_snowball;
    } else if (const auto* v2 = o.find("block_snowball"); v2 && v2->is_bool()) {
        cfg.block_snowball = v2->as_bool();
        cfg.pickup_allow_snowball = !cfg.block_snowball;
    }
    if (const auto* v = o.find("pickup_mode"); v && v->is_string()) {
        cfg.pickup_mode = pickup_trigger_mode_to_string(parse_pickup_trigger_mode(v->as_string()));
    }
    gb("pause_on_choice", cfg.pause_on_choice);
    gb("dialogue_skip_npc_menu", cfg.dialogue_skip_npc_menu);
    if (const auto* v = o.find("dialogue_choice_blacklist"); v && v->is_string()) cfg.dialogue_choice_blacklist = v->as_string();
    if (const auto* v = o.find("pickup_whitelist"); v && v->is_string()) cfg.pickup_whitelist = v->as_string();
    if (const auto* v = o.find("pickup_blacklist"); v && v->is_string()) cfg.pickup_blacklist = v->as_string();
    if (const auto* v = o.find("max_minutes"); v && v->is_number()) cfg.max_minutes = std::clamp(v->as_double(0.0), 0.0, 480.0);
    return cfg;
}

ExplorationAssistResult run_exploration_assist(TaskContext& ctx, const ExplorationAssistConfig& cfg) {
    ExplorationAssistResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }

    PickupFilterConfig pfilter{};
    pfilter.allow_pick = cfg.pickup_allow_pick;
    pfilter.allow_harvest = cfg.pickup_allow_harvest;
    pfilter.allow_snowball = cfg.pickup_allow_snowball || !cfg.block_snowball;
    pfilter.allow_open = cfg.pickup_allow_open;
    pfilter.block_snowball = !pfilter.allow_snowball;
    pfilter.extra_whitelist = split_keyword_list(cfg.pickup_whitelist);
    pfilter.extra_blacklist = split_keyword_list(cfg.pickup_blacklist);
    const PickupTriggerMode pickup_mode = parse_pickup_trigger_mode(cfg.pickup_mode);

    const double start_t = ctx.clock->now_s();
    const double deadline = (cfg.max_minutes > 0.0) ? (start_t + cfg.max_minutes * 60.0) : 1e18;
    IlluminantCache illum(IlluminantCache::kDefaultRefreshIntervalS);

    detail::TaskServiceBundle bundle(ctx, deadline);
    services::GuardPolicy dlg_policy = services::GuardPolicy::standard();
    dlg_policy.release_joystick_before_act = false;
    dlg_policy.pause_on_dialogue_choice = cfg.pause_on_choice;
    dlg_policy.skip_sensitive_dialogue_choices = cfg.dialogue_skip_npc_menu;
    dlg_policy.tap_while_typing = true;
    dlg_policy.custom_dialogue_blacklist = cfg.dialogue_choice_blacklist;

    double last_rhythm_t = -1e9, last_dlg_t = -1e9, dlg_exit_t = -1e9;
    bool dlg_was_active = false;
    std::string last_choice_blocked_kw;
    common::ThrottleTimer choice_log_timer(10.0);
    common::ThrottleTimer hb_timer(20.0);
    hb_timer.mark_fired(start_t);

    double last_fish_t = -1e9, last_pickup_t = -1e9, last_jump_t = -1e9;
    constexpr int kAutoJumpPromptMissingStreakRequired = 2;
    bool jump_prompt_consumed = false;
    int jump_prompt_missing_streak = 0;
    auto reset_jump_prompt_missing_streak = [&]() {
        // PR #816：中断帧清零连续消失计数但保留已触发锁存，防止跨中断拼凑 2 次消失误解锁。
        jump_prompt_missing_streak = 0;
    };
    double last_tongs_t = -1e9, last_bug_t = -1e9, last_cook_t = -1e9;
    double cook_armed_until = -1e9, craft_cooldown_until = -1e9;
    double last_fp_t = -1e9, last_enc_t = -1e9;
    Image fp_stalled_sig, enc_stalled_sig;

    ExploreAutoSprintConfig auto_sprint_cfg{};
    auto_sprint_cfg.enabled = cfg.enable_auto_sprint;
    ExploreAutoSprintController auto_sprint_ctrl(auto_sprint_cfg);

    CraftingVision craft_vision;
    if (cfg.enable_crafting) {
        const CookingDetector* shared_cook = (ctx.vision != nullptr) ? &ctx.vision->cooking : nullptr;
        if (ctx.resolver != nullptr) (void)craft_vision.load_from_resolver(*ctx.resolver, shared_cook);
        else if (shared_cook != nullptr) craft_vision.set_shared_cooking(shared_cook);
    }
    CraftingSkipController craft_ctrl(craft_vision);

    int ticks = 0;
    bool assist_fish_active = false;
    bool assist_last_hud_idle = true;
    detail::TransientCaptureTracker capture_tracker{};
    Image reel_calm_baseline;
    double reel_calm_baseline_t = -1e9;
    common::ThrottleTimer reel_portrait_log_timer(10.0);
    bool reel_was_portrait = false;

    const auto fishing_prof = load_fishing_tuning_profile(ctx.resolver);
    const BiteDetectThresholds reel_base_thr = fishing_prof->bite_detect.thresholds;
    IKnockGate* reel_knock_gate =
        (cfg.enable_auto_reel && cfg.auto_reel_use_knock_audio) ? ctx.knock_gate : nullptr;
    bool reel_knock_was_available = false;
    bool reel_knock_failure_logged = false;
    int reel_knock_logged_count = 0;
    auto rearm_reel_knock_gate = [&](double now_s) {
        if (reel_knock_gate != nullptr) {
            reel_knock_gate->arm(now_s);
            reel_knock_logged_count = 0;
        }
    };
    if (reel_knock_gate != nullptr) {
        rearm_reel_knock_gate(start_t);
        reel_knock_was_available = reel_knock_gate->available(start_t);
    }
    auto disarm_reel_on_exit = common::make_scope_guard([&]() {
        if (reel_knock_gate != nullptr) reel_knock_gate->disarm();
    });
    const bool rhythm_audio_enabled = cfg.enable_rhythm && cfg.enable_rhythm_audio;
    RhythmAudioScope rhythm_audio_scope(rhythm_audio_enabled);
    RhythmAudioRuntime rhythm_audio;
    RhythmChartLibrary rhythm_charts;
    RhythmSongCardReader rhythm_song_card;
    if (cfg.enable_rhythm && ctx.resolver != nullptr) {
        if (auto lib = RhythmChartLibrary::load_from_resolver(*ctx.resolver); lib.ok()) {
            rhythm_charts = std::move(lib.value);
            if (!rhythm_charts.charts.empty()) {
                rhythm_song_card.init(rhythm_charts, *ctx.resolver);
            }
        }
        if (rhythm_audio_enabled) {
            (void)rhythm_audio.init_from_resolver(*ctx.resolver);
        }
    }
    // PR #1712 自由按键阶段试按提示：优先读取任务参数 enable_rhythm_free_press，未显式传入时兼容环境变量回退。
    const auto free_press_env = common::get_runtime_env("PETIT_RHYTHM_FREE_PRESS");
    const bool free_press_env_on =
        free_press_env.has_value() &&
        (*free_press_env == "1" || *free_press_env == "true" || *free_press_env == "TRUE");
    const bool rhythm_free_press_enabled =
        cfg.enable_rhythm &&
        (cfg.has_explicit_rhythm_free_press ? cfg.enable_rhythm_free_press : free_press_env_on);
    RhythmFreePressController free_press_ctrl;
    Image free_press_tpl;
    std::uint32_t free_press_rng = 0x51A7E3C9u;
    if (rhythm_free_press_enabled && ctx.resolver != nullptr) {
        if (auto p = ctx.resolver->resolve_image("rhythm/free_press_w.png"); p) {
            if (auto loaded = load_png_file(*p); loaded.ok()) {
                free_press_tpl = std::move(loaded.value);
            }
        }
        if (free_press_tpl.empty()) {
            detail::emit_info(ctx, "探索辅助：缺少自由按键提示模板（rhythm/free_press_w.png），自由按键试按将跳过");
        }
    }

    PlanetGiftHelper planet_gift;
    double last_planet_gift_check_t = -1e9;
    if (cfg.enable_planet_gift) {
        if (ctx.resolver == nullptr || !planet_gift.init_from_resolver(*ctx.resolver)) {
            detail::emit_warn(ctx, "缺少自动赠礼识别模板（exploration/planet_gift/），已跳过自动赠礼。");
        }
    }

    detail::emit_info(ctx, "开始探索辅助监听（" +
                               (cfg.max_minutes > 0.0
                                    ? ("上限 " + std::to_string(static_cast<int>(std::lround(cfg.max_minutes))) + " 分钟")
                                    : std::string("持续运行")) +
                               "，拾取模式=" + std::string(pickup_trigger_mode_to_string(pickup_mode)) +
                               "，屏蔽雪球=" + std::string(pfilter.block_snowball ? "开" : "关") + "）");

    auto commit_pickup = [&](const Point& pt, const std::string& label) {
        PETIT_OP_SPAN(common::OpCategory::Action, "assist_pickup");
        (void)execute_pickup_trigger(ctx, pt, pickup_mode);
        ++res.pickups;
        last_pickup_t = ctx.clock->now_s();
        detail::emit_ok(ctx, "自动拾取/采集：「" + label + "」（" +
                                 std::string(pickup_trigger_mode_to_string(pickup_mode)) +
                                 "，累计 " + std::to_string(res.pickups) + "）");
        HarvestToastOcr::observe_pickup_event(ctx, label, "", "exploration_assist");
    };

    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        PETIT_OP_ROUND(ctx);
        const double iter_start_t = ctx.clock->now_s();
        if (cfg.max_ticks > 0 && ticks >= cfg.max_ticks) break;
        ++ticks;

        Result<Image> cap = Result<Image>::failure("uninitialized");
        std::string cap_err;
        if (const auto ca = capture_tracker.capture(ctx, cap, cap_err);
            ca != detail::TransientCaptureAction::Ok) {
            if (ca == detail::TransientCaptureAction::Retry) continue;
            res.ok = false;
            res.message = "截屏失败: " + cap_err;
            break;
        }
        ImageView fv = cap.value.view();
        double now = ctx.clock->now_s();

        if (const int net_rc = explore::check_network_result(ctx, bundle.network(), fv, res); net_rc < 0) {
            break;
        } else if (net_rc > 0) {
            free_press_ctrl.reset();
            reel_calm_baseline = {};
            reel_calm_baseline_t = -1e9;
            rearm_reel_knock_gate(ctx.clock->now_s());
            reset_jump_prompt_missing_streak();
            continue;
        }

        if (hb_timer.try_acquire(now)) {
            detail::emit_info(ctx, "探索辅助运行中（" + std::to_string(static_cast<int>(std::lround(now - start_t))) +
                                       "s）：拾取 " + std::to_string(res.pickups) +
                                       " / 拒收 " + std::to_string(res.pickups_rejected) +
                                       " / 跳跃 " + std::to_string(res.jumps) +
                                       " / 钳子 " + std::to_string(res.tongs_caught) +
                                       " / 捕虫 " + std::to_string(res.bugs_caught) +
                                       " / 收鱼 " + std::to_string(res.fish_caught) +
                                       " / 对话 " + std::to_string(res.dialogue_actions));
        }

        // 优先级 1：节拍演奏（命中即独占阻塞至本场结束，冷却 2.0s）。
        if (cfg.enable_rhythm && ctx.vision && (now - last_rhythm_t) >= 2.0) {
            if (rhythm_song_card.ready()) {
                if (rhythm_audio.available()) {
                    if (auto cue = rhythm_audio.song_card_cue()) {
                        rhythm_song_card.note_cue(*cue);
                    }
                }
                if (auto card = rhythm_song_card.poll(fv, now, *ctx.mapper, ctx.ocr)) {
                    detail::emit_info(ctx, "节拍演奏：读到本场曲目「" + card->label() + "」");
                }
            }
            if (ctx.vision->rhythm.detect_banner_confirmed(fv, *ctx.mapper) != RhythmBanner::None) {
                if (reel_knock_gate != nullptr) reel_knock_gate->disarm();
                auto rearm_after_rhythm = common::make_scope_guard([&]() {
                    rearm_reel_knock_gate(ctx.clock->now_s());
                });
                int bars = 0, notes = 0;
                std::optional<SongCard> taken_card;
                if (rhythm_song_card.ready()) {
                    taken_card = rhythm_song_card.take(now);
                }
                const auto rhythm_end = detail::run_single_rhythm_session(
                    ctx,
                    RhythmDetector::kDefaultReplayBiasS,
                    bars,
                    notes,
                    nullptr,
                    rhythm_audio.available() ? &rhythm_audio : nullptr,
                    taken_card.has_value() ? &*taken_card : nullptr,
                    kRhythmAudioReplayBiasS,
                    !rhythm_charts.charts.empty() ? &rhythm_charts : nullptr);
                if (rhythm_end == detail::RhythmSessionEnd::Completed) {
                    free_press_ctrl.reset();
                    ++res.rhythm_songs;
                } else if (rhythm_end == detail::RhythmSessionEnd::CaptureFailed) {
                    free_press_ctrl.reset();
                    if (capture_tracker.on_failure(ctx, "节拍演奏截屏失败", cap_err) ==
                        detail::TransientCaptureAction::Retry) {
                        reset_jump_prompt_missing_streak();
                        continue;
                    }
                    res.ok = false;
                    res.message = "节拍演奏截屏失败";
                    break;
                } else if (rhythm_end == detail::RhythmSessionEnd::Stopped) {
                    free_press_ctrl.reset();
                    break;
                }
                reel_calm_baseline = {};
                reel_calm_baseline_t = -1e9;
                last_rhythm_t = ctx.clock->now_s();
                reset_jump_prompt_missing_streak();
                continue;
            }
            // 未触发正式节奏横幅时检测自由按键提示并按节拍试按，绝不修改 last_rhythm_t 以免阻塞下一帧正式横幅。
            if (rhythm_free_press_enabled && !free_press_tpl.empty()) {
                const bool banner_fast_hit =
                    RhythmDetector::detect_banner_fast(fv, *ctx.mapper) != RhythmBanner::None;
                const double fp_score =
                    detect_free_press_score(fv, free_press_tpl.view(), banner_fast_hit, ctx.mapper);
                const bool fp_detected = fp_score >= kFreePressMatchThreshold;
                const bool was_active = free_press_ctrl.active();
                const auto keys =
                    free_press_ctrl.step(now, fp_detected, banner_fast_hit, free_press_rng);
                if (free_press_ctrl.active() != was_active) {
                    detail::emit_info(ctx, free_press_ctrl.active()
                                               ? "探索辅助：已进入节拍自由按键阶段，自动试按生效中"
                                               : "探索辅助：已离开节拍自由按键阶段");
                }
                if (!keys.empty() && !ctx.should_stop()) {
                    for (std::size_t ki = 0u; ki < keys.size() && !ctx.should_stop(); ++ki) {
                        if (ki > 0u) {
                            ctx.clock->sleep_s(
                                RhythmFreePressController::sample_combo_gap_s(free_press_rng));
                            if (ctx.should_stop()) break;
                        }
                        const Point pt = ctx.mapper->point(rhythm_free_key_to_point_slot(keys[ki]));
                        if (ctx.touch->down(0, pt.x, pt.y)) {
                            ctx.clock->sleep_s(RhythmDetector::kKeyHoldS);
                            (void)ctx.touch->up(0);
                        }
                    }
                }
            }
        }

        auto& tick_fp = bundle.reset_frame(fv);

        // 优先级 2：自动对话（统一委托 L2 DialogueService：含 150ms 关窗防回弹、两帧选项稳定与敏感黑名单）。
        if (cfg.enable_dialogue && ctx.dialogue) {
            const auto dv = bundle.dialogue().evaluate(tick_fp, bundle.sctx(), dlg_policy, now);
            const bool bubble_open =
                dv.bubble_active &&
                dv.source != services::DialogueAdvanceSource::BroadcastOcr &&
                dv.source != services::DialogueAdvanceSource::DarkBroadcastVisual &&
                dv.status != services::DialogueStatus::DarkBroadcastTripped;
            if (bubble_open) {
                dlg_was_active = true;
                const double cd = (dv.kind == DialogueKind::Typing) ? 0.30 : 0.48;
                if (dv.status == services::DialogueStatus::PausedOnChoice) {
                    if (choice_log_timer.try_acquire(now)) {
                        detail::emit_warn(ctx, "检测到对话选项胶囊，暂停自动推进等待玩家选择");
                    }
                } else if (dv.status == services::DialogueStatus::ReboundBlocked &&
                           (dv.detail == "choice_rebound_guard" || dv.detail == "dialogue_rebound_guard")) {
                    if ((now - last_dlg_t) >= cd) ++res.dialogue_rebound_blocked;
                } else if (dv.status == services::DialogueStatus::SensitiveChoiceBlocked ||
                           (dv.status == services::DialogueStatus::ForbidBlocked && dv.kind == DialogueKind::Choice)) {
                    ++res.dialogue_choice_blocked;
                    const std::string kw = dv.matched_keyword.empty() ? std::string("高风险选项") : dv.matched_keyword;
                    if (last_choice_blocked_kw != kw || choice_log_timer.try_acquire(now)) {
                        last_choice_blocked_kw = kw;
                        choice_log_timer.mark_fired(now);
                        detail::emit_warn(ctx, "检测到敏感/功能对话选项（命中「" + kw + "」），已暂停自动选择等待手动操作");
                    }
                } else if (dv.status == services::DialogueStatus::ReadyToAdvance &&
                           (dv.source == services::DialogueAdvanceSource::TemplateHit ||
                            dv.source == services::DialogueAdvanceSource::ChoicePill) &&
                           (now - last_dlg_t) >= cd) {
                    const auto ar = bundle.dialogue().advance(bundle.sctx(), tick_fp, dlg_policy);
                    if (ar.acted) {
                        ++res.dialogue_actions;
                        PETIT_DBG_LOG(ctx, "[ASSIST] dialogue_advance total=" +
                                               std::to_string(res.dialogue_actions) + " src=" +
                                               std::to_string(static_cast<int>(dv.source)));
                        last_dlg_t = ctx.clock->now_s();
                        last_choice_blocked_kw.clear();
                    }
                }
                reset_jump_prompt_missing_streak();
                detail::sleep_until_deadline(ctx.clock, iter_start_t + 0.10);
                continue;
            }
            if (dlg_was_active) {
                dlg_was_active = false;
                dlg_exit_t = now;
                last_choice_blocked_kw.clear();
            }
        }

        const bool in_dlg_action_guard = (now - dlg_exit_t) < 0.55;
        const bool in_dlg_eat_guard = (now - dlg_exit_t) < 0.60;

        // 优先级 3：自动吃食（统一委托 TaskServiceBundle 双向同步 bag_backoff，同帧复用 tick_fp）。
        bool eat_ran_this_tick = false;
        if (cfg.enable_auto_eat && ctx.food && !in_dlg_eat_guard) {
            auto& eat_svc = bundle.eat();
            if (ctx.food->bag_backoff().paused()) {
                res.food_bag_circuit_broken = true;
            } else if ((eat_svc.toast_latch().consumed() || now >= eat_svc.cooldown_until_s()) &&
                       !is_map_overlay_frame(fv) &&
                       !(fv.width() >= fv.height() && ctx.bite != nullptr &&
                         ctx.bite->detect(fv, *ctx.mapper).has_value())) {
                const services::GuardPolicy eat_policy = services::GuardPolicy::standard();
                const auto verdict = bundle.evaluate_stamina_synced(eat_policy, now);
                if (verdict.should_execute()) {
                    const int prev_openings = ctx.food->bag_backoff().openings();
                    const auto er = bundle.execute_eat_synced(eat_policy, now, false);
                    if (!er.hud_pre_blocked && !er.slot_hidden_deferred &&
                        er.outcome != services::EatOutcome::Deferred &&
                        er.outcome != services::EatOutcome::PolicyDisabled) {
                        eat_ran_this_tick = true;
                        if (er.food_bag_misopened) ++res.food_bag_misopens;
                        PETIT_DBG_LOG(ctx, "[ASSIST] auto_eat outcome=" +
                                               std::to_string(static_cast<int>(er.outcome)) +
                                               " misopens=" + std::to_string(res.food_bag_misopens));
                        if (er.food_bag_circuit_broken || ctx.food->bag_backoff().paused()) {
                            res.food_bag_circuit_broken = true;
                        } else if (er.outcome == services::EatOutcome::AteRestored) {
                            ++res.eat_actions;
                            if (prev_openings > 0 && ctx.food->bag_backoff().openings() == 0) {
                                detail::emit_info(ctx, "探索伴随连续 2 次成功恢复体力，已重置便携餐食包误开计数");
                            }
                        }
                    }
                } else if (verdict.decision == services::StaminaDecision::CircuitBroken) {
                    res.food_bag_circuit_broken = true;
                }
            }
        }
        if (ctx.should_stop()) break;
        if (eat_ran_this_tick) {
            reel_calm_baseline = {};
            reel_calm_baseline_t = -1e9;
            rearm_reel_knock_gate(ctx.clock->now_s());
            if (const auto ca = capture_tracker.capture(ctx, cap, cap_err);
                ca != detail::TransientCaptureAction::Ok) {
                if (ca == detail::TransientCaptureAction::Retry) continue;
                res.ok = false;
                res.message = "截屏失败: " + cap_err;
                break;
            }
            fv = cap.value.view();
            now = ctx.clock->now_s();
            bundle.reset_frame(fv);
        }
        const bool in_eat_guard = (cfg.enable_auto_eat && ctx.food != nullptr) &&
                                  bundle.eat().in_eat_guard(ctx.clock->now_s());

        bool hud_idle_checked = false;
        bool hud_idle_val = false;
        auto get_hud_idle = [&]() -> bool {
            if (!hud_idle_checked) {
                hud_idle_checked = true;
                hud_idle_val = (ctx.hud_probe != nullptr) && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper);
                assist_last_hud_idle = hud_idle_val;
            }
            return hud_idle_val;
        };

        // 优先级 4：钓鱼自动收线（冷却 0.80s，非进食保护，黄钩气泡图标 + 可选碰钩声双通道融合；严禁静默自动收竿）。
        assist_fish_active = false;
        if (cfg.enable_auto_reel && (ctx.bite != nullptr || reel_knock_gate != nullptr) &&
            !in_eat_guard && (now - last_fish_t) >= 0.80) {
            if (fv.height() > fv.width()) {
                // 前台竖屏画面门控：停留在 App 竖屏页时跳过自动收线判定与触控注入，清空冷静基线并 10s 限流提示。
                if (reel_knock_gate != nullptr) reel_knock_gate->disarm();
                reel_calm_baseline = {};
                reel_calm_baseline_t = -1e9;
                reel_was_portrait = true;
                if (reel_portrait_log_timer.try_acquire(now)) {
                    detail::emit_warn(ctx, "当前为竖屏画面，等待切回横屏游戏后再自动收线");
                }
            } else {
                if (reel_was_portrait) {
                    reel_was_portrait = false;
                    rearm_reel_knock_gate(now);
                }
                const bool safety_refine = (((ticks - 1) % 6) == 0);
                const bool map_overlay = is_map_overlay_frame(fv);
                bool bite_by_audio_raw = false;
                if (reel_knock_gate != nullptr) {
                    if (reel_knock_gate->available(now)) {
                        reel_knock_was_available = true;
                        bite_by_audio_raw = reel_knock_gate->bite_detected();
                        const int k_cnt = reel_knock_gate->knocks();
                        if (k_cnt > reel_knock_logged_count) {
                            reel_knock_logged_count = k_cnt;
                            detail::emit_info(ctx, "检测到碰钩声（第 " + std::to_string(k_cnt) + " 次），继续监听咬钩");
                        }
                        // 常驻探索辅助严禁因 7.5s 无碰钩声自动点击收竿。
                    } else if (reel_knock_was_available && !reel_knock_failure_logged) {
                        reel_knock_failure_logged = true;
                        detail::emit_info(ctx, "碰钩声监听在探索辅助中失效，降级为纯视觉监听咬钩");
                    }
                }

                BiteDetectThresholds eff_thr = reel_base_thr;
                if (bite_by_audio_raw && eff_thr.audio_relax_margin > 0.0) {
                    eff_thr.cc_threshold = std::max(0.50, eff_thr.cc_threshold - eff_thr.audio_relax_margin);
                    eff_thr.sq_threshold = std::max(0.45, eff_thr.sq_threshold - eff_thr.audio_relax_margin);
                }
                const bool icon_hit = !map_overlay && ctx.bite != nullptr && ctx.bite->ready() &&
                                      ctx.bite->detect(fv, *ctx.mapper, nullptr, nullptr, &eff_thr).has_value();

                bool trigger_bite = false;
                bool trigger_audio_icon = false;
                bool trigger_audio_fallback = false;
                if (icon_hit && !get_hud_idle()) {
                    trigger_bite = true;
                    trigger_audio_icon = bite_by_audio_raw;
                } else if (bite_by_audio_raw && !map_overlay && ctx.hud_probe != nullptr && !get_hud_idle()) {
                    // 即使关闭 enable_dialogue，对话气泡界面下（hud_idle=false）亦须屏蔽声音兜底防误触发收线。
                    const bool in_dialogue =
                        (ctx.dialogue != nullptr) && ctx.dialogue->detect(fv, *ctx.mapper).has_value();
                    if (in_dialogue) {
                        rearm_reel_knock_gate(now);
                    } else {
                        trigger_bite = true;
                        trigger_audio_fallback = true;
                    }
                } else if (bite_by_audio_raw && (map_overlay || (ctx.hud_probe != nullptr && get_hud_idle()))) {
                    // 空闲 HUD 或大地图遮挡下拦截杂音并立即重上膛，防止后续抛竿被旧锁存误触。
                    rearm_reel_knock_gate(now);
                }

                if (trigger_bite) {
                    if (reel_knock_gate != nullptr) reel_knock_gate->disarm();
                    auto rearm_after_reel = common::make_scope_guard([&]() {
                        rearm_reel_knock_gate(ctx.clock->now_s());
                    });
                    PETIT_DBG_LOG(ctx, "[ASSIST] reel_trigger icon=" + std::string(icon_hit ? "1" : "0") +
                                           " audio=" + std::string(bite_by_audio_raw ? "1" : "0"));
                    if (trigger_audio_icon) {
                        detail::emit_info(ctx, "碰钩声音+黄钩图标命中咬钩！开始自动收线控线……");
                    } else if (trigger_audio_fallback) {
                        detail::emit_info(ctx, "碰钩声音命中咬钩（视觉兜底）！开始自动收线控线……");
                    } else {
                        detail::emit_info(ctx, "黄钩图标命中咬钩！开始自动收线控线……");
                    }
                    FixedFishingConfig fcfg{};
                    const auto rr = run_reel_loop(ctx, fcfg, illum, reel_calm_baseline.view());
                    reel_calm_baseline = {};
                    reel_calm_baseline_t = -1e9;
                    if (rr.outcome == ReelOutcome::NetworkFatal) {
                        res.ok = false;
                        res.message = rr.network_message.empty() ? "收线期间检测到致命断线弹窗，已安全停止" : rr.network_message;
                        break;
                    } else if (rr.outcome == ReelOutcome::CaptureFailed) {
                        if (capture_tracker.on_failure(ctx, "收线过程中截屏失败", cap_err) !=
                            detail::TransientCaptureAction::Retry) {
                            res.ok = false;
                            res.message = "收线过程中截屏失败";
                            break;
                        }
                    } else if (rr.outcome == ReelOutcome::Caught || rr.outcome == ReelOutcome::NewCatch) {
                        detail::SettleReelOptions sopts{};
                        sopts.ocr_catch_name = (ctx.ocr != nullptr);
                        sopts.deadline_s = deadline;
                        if (detail::settle_reel_outcome(ctx, rr, sopts).outcome == detail::SettledReelOutcome::Caught) {
                            ++res.fish_caught;
                        }
                    }
                    last_fish_t = ctx.clock->now_s();
                    reset_jump_prompt_missing_streak();
                    continue;
                }
                if (safety_refine && ctx.hud_probe != nullptr) (void)get_hud_idle();
                assist_fish_active = (ctx.hud_probe != nullptr) ? !assist_last_hud_idle : true;
                if (!map_overlay &&
                    (reel_calm_baseline.empty() || (now - reel_calm_baseline_t) >= 0.35)) {
                    reel_calm_baseline = cap.value.clone();
                    reel_calm_baseline_t = now;
                }
            }
        }
        const bool need_hud_idle_later =
            cfg.enable_crafting || (cfg.enable_cooking && ctx.vision != nullptr) ||
            cfg.enable_footprints || (cfg.enable_encyclopedia && ctx.vision != nullptr);
        const bool hud_idle = need_hud_idle_later ? get_hud_idle() : assist_last_hud_idle;

        // 优先级 4.5（PR #1871）：自动赠礼（靠近赠礼台/礼盒面板自动赠送友情惊喜礼盒，点击后冷却 5s）。
        if (cfg.enable_planet_gift && planet_gift.ready() && !in_dlg_action_guard && !in_eat_guard &&
            fv.width() >= fv.height() && (now - last_planet_gift_check_t) >= PlanetGiftHelper::kCheckIntervalS) {
            last_planet_gift_check_t = now;
            const auto gift_outcome = planet_gift.step(
                fv,
                *ctx.mapper,
                now,
                [&]() { return ctx.clock->now_s(); },
                [&](Point pt) {
                    if (ctx.should_stop()) return false;
                    PETIT_OP_SPAN(common::OpCategory::Action, "assist_planet_gift");
                    return ctx.touch->click(pt.x, pt.y);
                },
                [&](const std::string& msg) { detail::emit_info(ctx, msg); });
            if (gift_outcome == PlanetGiftHelper::StepOutcome::SentGift) {
                ++res.planet_gifts_sent;
            }
            if (gift_outcome != PlanetGiftHelper::StepOutcome::None) {
                reset_jump_prompt_missing_streak();
                continue;
            }
        }

        // 优先级 5：自动拾取/采集（tap/hold/step_forward + 细分黑白名单 + 吃食/对话互斥冷却）。
        const double pickup_cd = (pickup_mode == PickupTriggerMode::Tap) ? 0.24 : 0.30;
        if (cfg.enable_pickup && !in_dlg_action_guard && !in_eat_guard && (now - last_pickup_t) >= pickup_cd) {
            const bool has_pickup_tpl = (ctx.vision && ctx.vision->pickup.has_template());
            const std::optional<PickupHit> ph =
                has_pickup_tpl ? ctx.vision->pickup.detect(fv, *ctx.mapper) : std::nullopt;
            if (ph.has_value()) {
                if (ctx.vision->pickup.is_signature_rejected(ph->signature_36x10.view(), now)) {
                    ++res.pickups_rejected;
                } else {
                    bool allow = is_pickup_text_allowed("拾取", pfilter);
                    std::string matched_label = "拾取";
                    if (ph->has_trailing_text || ctx.ocr != nullptr) {
                        const auto hits = detail::ocr_roi(ctx, fv, ph->pill_box);
                        if (!hits.empty()) {
                            allow = false;
                            for (const auto& h : hits) {
                                if (is_pickup_text_allowed(h.text, pfilter)) {
                                    allow = true;
                                    matched_label = h.text;
                                    break;
                                }
                            }
                        } else if (ph->has_trailing_text && !pfilter.snowball_enabled()) {
                            allow = false;
                        }
                    }
                    if (allow) {
                        commit_pickup(ph->click_pt, matched_label);
                    } else {
                        ctx.vision->pickup.remember_rejected(ph->signature_36x10, now);
                        ++res.pickups_rejected;
                        PETIT_DBG_LOG(ctx, "[ASSIST] pickup_rejected total=" +
                                               std::to_string(res.pickups_rejected));
                    }
                }
            } else if (ctx.ocr != nullptr && has_pickup_tpl) {
                for (const Rect& pill : PickupDetector::detect_dark_interact_pills(fv, *ctx.mapper)) {
                    const Image sig = PickupDetector::compute_pill_signature(fv, pill);
                    if (ctx.vision->pickup.is_signature_rejected(sig.view(), now)) continue;
                    std::optional<std::string> allowed_label;
                    for (const auto& h : detail::ocr_roi(ctx, fv, pill)) {
                        if (is_pickup_text_allowed(h.text, pfilter)) { allowed_label = h.text; break; }
                    }
                    if (allowed_label.has_value()) {
                        commit_pickup(pill.center(), *allowed_label);
                        break;
                    }
                    ctx.vision->pickup.remember_rejected(sig, now);
                    ++res.pickups_rejected;
                }
            } else if (ctx.ocr != nullptr) {
                for (const auto& h : detail::ocr_roi(ctx, fv, ctx.mapper->roi("pickup_prompt"))) {
                    if (is_pickup_text_allowed(h.text, pfilter)) {
                        commit_pickup(!h.box.empty() ? h.box.center() : ctx.mapper->point("interact_button"), h.text);
                        break;
                    }
                    if (pfilter.block_snowball && h.text.find("雪球") != std::string::npos) ++res.pickups_rejected;
                }
            }
        }

        // 优先级 6 & 6b：自动跳跃（PR #816 聊天框防连按锁存 + #871 对话气泡独立守卫）& 自动疾跑。
        if (cfg.enable_auto_jump) {
            if (in_dlg_action_guard || ctx.should_stop()) {
                reset_jump_prompt_missing_streak();
            } else if ((now - last_jump_t) >= 0.55) {
                const bool jump_dlg_guard =
                    (ctx.dialogue != nullptr && ctx.dialogue->detect(fv, *ctx.mapper).has_value()) ||
                    DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
                if (jump_dlg_guard) {
                    dlg_exit_t = now;
                    reset_jump_prompt_missing_streak();
                } else {
                    const bool prompt_now = JumpPromptDetector::is_visible(fv, *ctx.mapper);
                    if (!prompt_now) {
                        if (jump_prompt_consumed) {
                            ++jump_prompt_missing_streak;
                            if (jump_prompt_missing_streak >= kAutoJumpPromptMissingStreakRequired) {
                                jump_prompt_consumed = false;
                                jump_prompt_missing_streak = 0;
                            }
                        } else {
                            jump_prompt_missing_streak = 0;
                        }
                    } else {
                        jump_prompt_missing_streak = 0;
                        if (!jump_prompt_consumed) {
                            const Point jp = ctx.mapper->point("jump_button");
                            if (ctx.touch->click(jp.x, jp.y)) {
                                jump_prompt_consumed = true;
                                ++res.jumps;
                                last_jump_t = now;
                                if (res.jumps == 1 || res.jumps % 20 == 0) {
                                    detail::emit_info(
                                        ctx, "自动跳跃已触发 " + std::to_string(res.jumps) +
                                                 " 次（检测到右侧黄色跳跃提示）。");
                                }
                            }
                        }
                    }
                }
            }
        }
        if (cfg.enable_auto_sprint) {
            if (auto_sprint_ctrl.step_assist_frame(ctx, fv, now, dlg_exit_t, last_fish_t, in_eat_guard).should_tap_sprint) {
                ++res.auto_sprint_taps;
            }
        }

        // 优先级 7 & 8：赶海钳子 & 捕虫（统一委托 L2 ToolService 单次 HSV 黄标共享预筛，同帧互斥）。
        if (ctx.vision && !in_dlg_action_guard && !in_eat_guard && (cfg.enable_tongs || cfg.enable_bug_catch)) {
            const bool need_tongs =
                cfg.enable_tongs && ctx.vision->yellow_catch.has_tongs_template() && (now - last_tongs_t) >= 0.75;
            const bool need_bug =
                cfg.enable_bug_catch && ctx.vision->yellow_catch.has_bug_template() && (now - last_bug_t) >= 0.75;
            if (need_tongs || need_bug) {
                const auto yr = bundle.tool().detect_tongs_and_bug_net(bundle.sctx(), tick_fp, need_tongs, need_bug);
                if (yr.tongs.has_value()) {
                    const auto eo = explore::execute_yellow_catch_hold(
                        ctx, bundle.tool(), bundle.sctx(), bundle.frame_seq_ref(), false, yr.tongs->center,
                        "赶海钳", "exploration_assist", res.tongs_caught, last_tongs_t,
                        /*warn_on_unconfirmed=*/false, fv);
                    if (eo.capture_failed) {
                        if (capture_tracker.on_failure(ctx, "赶海钳捕获确认截屏失败", cap_err) ==
                            detail::TransientCaptureAction::Retry) {
                            continue;
                        }
                        res.ok = false;
                        res.message = "赶海钳捕获确认截屏失败";
                        break;
                    }
                } else if (yr.bug_net.has_value()) {
                    const auto eo = explore::execute_yellow_catch_hold(
                        ctx, bundle.tool(), bundle.sctx(), bundle.frame_seq_ref(), true, yr.bug_net->center,
                        "捕虫网", "exploration_assist", res.bugs_caught, last_bug_t,
                        /*warn_on_unconfirmed=*/false, fv);
                    if (eo.capture_failed) {
                        if (capture_tracker.on_failure(ctx, "捕虫网捕获确认截屏失败", cap_err) ==
                            detail::TransientCaptureAction::Retry) {
                            continue;
                        }
                        res.ok = false;
                        res.message = "捕虫网捕获确认截屏失败";
                        break;
                    }
                }
            }
        }

        // 优先级 9a：手工制作辅助。
        bool craft_acted = false;
        if (cfg.enable_crafting && craft_vision.ready()) {
            const bool craft_ui_visible =
                craft_vision.detect_confirm_button(fv, *ctx.mapper).has_value() ||
                craft_vision.detect_complete(fv, *ctx.mapper).has_value() ||
                craft_vision.detect_done_accept_only(fv, *ctx.mapper).has_value();
            const bool craft_dialogue_active =
                dlg_was_active ||
                (ctx.dialogue != nullptr && ctx.dialogue->detect(fv, *ctx.mapper).has_value()) ||
                (!craft_ui_visible && DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper));
            const auto cdec = craft_ctrl.step(fv, *ctx.mapper, now, hud_idle, craft_dialogue_active);
            if (cdec.action != CraftingActionKind::None && now >= craft_cooldown_until) {
                (void)ctx.touch->click(cdec.click_point.x, cdec.click_point.y);
                craft_ctrl.on_acted(cdec, now);
                ++res.craft_actions;
                craft_cooldown_until = now + cdec.cooldown_s;
                craft_acted = true;
            }
        }
        const bool craft_owns_scene =
            craft_acted || (cfg.enable_crafting && (craft_ctrl.active() || craft_ctrl.is_menu_armed(now)));

        // 优先级 9：自动烹饪（15s 武装窗，Stage 2/3 点击安全空白点，绝不发 keyevent 4）。
        if (cfg.enable_cooking && ctx.vision && !hud_idle && !craft_owns_scene) {
            if (auto ch = ctx.vision->cooking.detect(fv, *ctx.mapper, now <= cook_armed_until); ch.has_value()) {
                const double cd = (ch->stage == CookStage::ShowcaseLeaves) ? 0.22 : 0.40;
                if ((now - last_cook_t) >= cd) {
                    const Point tap_pt = (ch->stage == CookStage::Skip)
                                             ? ch->click_pt
                                             : CookingDetector::safe_continue_point(*ctx.mapper);
                    (void)ctx.touch->click(tap_pt.x, tap_pt.y);
                    ++res.cook_actions;
                    last_cook_t = now;
                    if (ch->stage == CookStage::Skip) cook_armed_until = now + 15.0;
                }
            }
        }

        // 优先级 10 & 11：足迹 / 万象收藏顺手领取（带 header_signature 防死循环，同帧互斥）。
        bool fp_acted = false;
        if (cfg.enable_footprints && !hud_idle && (now - last_fp_t) >= 1.60) {
            if (detail::find_ocr_roi(ctx, fv, detail::map_720(*ctx.mapper, 30, 15, 260, 75), {"足迹手册", "络米足迹"})
                    .has_value()) {
                const Rect fp_roi = detail::map_720(*ctx.mapper, 140, 100, 1030, 610);
                const Image sig = ClaimVision::header_signature(fv, fp_roi);
                if (fp_stalled_sig.empty() || !ClaimVision::is_same_header(sig.view(), fp_stalled_sig.view())) {
                    if (auto hit = detail::find_ocr_roi(ctx, fv, fp_roi, {"领取"}, true); hit) {
                        detail::click_hit_or(ctx, hit, hit->box.center());
                        ++res.footprints_claimed;
                        fp_acted = true;
                        fp_stalled_sig = {};
                        reset_jump_prompt_missing_streak();
                    } else {
                        fp_stalled_sig = sig.clone();
                    }
                }
                last_fp_t = now;
            }
        }
        if (!fp_acted && cfg.enable_encyclopedia && ctx.vision && !hud_idle && (now - last_enc_t) >= 1.60) {
            if (detail::find_ocr_roi(ctx, fv, detail::map_720(*ctx.mapper, 20, 15, 220, 75),
                                     {"万象收藏", "生物", "植物", "杂物", "家具", "服饰", "菜肴"})
                    .has_value()) {
                const Image sig = ClaimVision::header_signature(fv, detail::map_720(*ctx.mapper, 60, 85, 1160, 520));
                if (enc_stalled_sig.empty() || !ClaimVision::is_same_header(sig.view(), enc_stalled_sig.view())) {
                    const double s = ctx.mapper->scale();
                    if (auto bs = ctx.vision->claim.find_gift_badges(
                            fv, detail::map_720(*ctx.mapper, 60, 82, 1165, 526), s);
                        !bs.empty()) {
                        (void)ctx.touch->click(
                            std::max(static_cast<int>(70 * s), bs.front().center.x - static_cast<int>(16 * s)),
                            std::min(static_cast<int>(605 * s), bs.front().center.y + static_cast<int>(16 * s)));
                        ++res.encyclopedia_claimed;
                        enc_stalled_sig = {};
                    } else if (const auto ggs = ctx.vision->claim.find_encyclopedia_group_gifts(
                                   fv, detail::map_720(*ctx.mapper, 1100, 82, 130, 540), s);
                               !ggs.empty()) {
                        (void)ctx.touch->click(ggs.front().center.x, ggs.front().center.y);
                        ++res.encyclopedia_claimed;
                        enc_stalled_sig = {};
                    } else {
                        enc_stalled_sig = sig.clone();
                    }
                }
                last_enc_t = now;
            }
        }

        // 定周期控频（辅助收杆 33.3ms / 常驻轮询 100ms），确保处理耗时变动时维持稳定抓帧率。
        detail::sleep_until_deadline(ctx.clock, iter_start_t + (assist_fish_active ? kWaitBiteFastPollS : 0.10));
    }

    if (res.message.empty()) {
        if (ctx.should_stop()) { res.ok = false; res.message = "已手动停止"; }
        else { res.message = "探索辅助结束"; }
    }
    return res;
}

} // namespace petit
