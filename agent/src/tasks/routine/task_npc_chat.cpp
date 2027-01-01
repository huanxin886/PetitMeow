#include "npc_chat_dialogue.hpp"
#include "routine_common.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/json/json_extract.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/resident_catalog.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit {

using routine::ChatPillKind;
using routine::choose_best_normal_reply;
using routine::classify_npc_choice;
using routine::collect_dialogue_choices;
using routine::find_modal_cancel_hit;
using routine::normalize_reply_key;
using routine::sort_hits_reading_order;
using routine::wait_dialogue_exit;

// ---- PetitNpcChat ----

NpcChatConfig NpcChatConfig::from_json(std::string_view json_text) {
    NpcChatConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;

    if (const auto* v = obj.find("target_preset"); v && v->is_string()) cfg.target_preset = common::trim_ascii(v->as_string());
    std::string explicit_target;
    if (const auto* v = obj.find("target_name"); v && v->is_string()) explicit_target = common::trim_ascii(v->as_string());
    cfg.target_name = !explicit_target.empty() ? explicit_target : cfg.target_preset;

    if (obj.contains("rounds")) {
        const int r = common::json_int(obj, "rounds", cfg.rounds);
        cfg.rounds = (r <= 0) ? 0 : std::min(r, 150);
    }
    if (const auto* v = obj.find("prefer_gold_choice"); v && v->is_bool()) cfg.prefer_gold_choice = v->as_bool();
    if (const auto* v = obj.find("nav_mode"); v && v->is_string()) {
        const std::string mode = common::trim_ascii(v->as_string());
        if (!mode.empty()) cfg.nav_mode = mode;
    }
    if (const auto* v = obj.find("nav_timeout_s"); v && v->is_number()) cfg.nav_timeout_s = std::clamp(v->as_double(65.0), 15.0, 600.0);
    if (const auto* v = obj.find("round_timeout_s"); v && v->is_number()) cfg.round_timeout_s = std::clamp(v->as_double(90.0), 15.0, 600.0);
    if (const auto* v = obj.find("use_cached_map"); v && v->is_bool()) cfg.use_cached_map = v->as_bool();
    if (const auto* v = obj.find("island_id"); v && v->is_string()) cfg.island_id = v->as_string();
    if (const auto* v = obj.find("reacquire_wait_s"); v && v->is_number()) cfg.reacquire_wait_s = std::clamp(v->as_double(2.5), 0.0, 15.0);
    return cfg;
}

NpcChatResult run_npc_chat(TaskContext& ctx, const NpcChatConfig& cfg) {
    NpcChatResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false; res.message = "缺少必要依赖"; return res;
    }
    const auto npc_prof = routine::load_npc_chat_profile(ctx);
    const std::string custom_trimmed = common::trim_ascii(cfg.target_name);
    const std::string preset_trimmed = common::trim_ascii(cfg.target_preset);
    const std::string effective_target = !custom_trimmed.empty() ? custom_trimmed : preset_trimmed;
    const bool effective_nearby_only = (cfg.nav_mode == "nearby_only") || effective_target.empty();
    const double reacquire_wait_s = std::clamp(cfg.reacquire_wait_s, 0.0, 15.0);
    const std::uint64_t target_key =
        effective_target.empty() ? 0ULL : nav::hash_target_key_fnv1a(effective_target);

    detail::emit_info(ctx, "开始友邻聊天：目标=" +
                               std::string(effective_target.empty() ? "任意附近友邻" : "已指定目标") +
                               "，计划轮数=" + (cfg.rounds > 0 ? std::to_string(cfg.rounds) : std::string("无限（手动停止）")) +
                               "，寻路模式=" +
                               (effective_target.empty() && cfg.nav_mode == "auto"
                                    ? std::string("nearby_only(空目标自动降级)")
                                    : cfg.nav_mode));

    nav::NavSession nav;
    std::optional<VirtualJoystick> joy;
    {
        nav::NavSessionOptions opt{};
        opt.use_cached_map = cfg.use_cached_map;
        opt.island_id = cfg.island_id;
        if (nav.try_attach(ctx, "npc_chat", opt)) joy.emplace(*ctx.touch, *ctx.mapper, *ctx.clock);
    }
    struct NpcNavExitGuard {
        TaskContext& ctx_ref;
        nav::NavSession& nav_ref;
        std::optional<VirtualJoystick>& joy_ref;
        ~NpcNavExitGuard() noexcept {
            if (joy_ref.has_value()) joy_ref->release_all();
            if (nav_ref.active()) {
                try {
                    nav_ref.publish_state("idle", std::nullopt, {}, true);
                } catch (const std::exception& e) {
                    detail::emit_warn(ctx_ref, std::string("友邻聊天退出发布导航状态异常: ") + e.what());
                } catch (...) {
                    detail::emit_warn(ctx_ref, "友邻聊天退出发布导航状态发生未知异常");
                }
            }
        }
    } nav_exit_guard{ctx, nav, joy};

    auto current_tile = [&]() -> nav::TileCoord {
        const nav::Pose2D p = nav.pose();
        return nav::TileCoord{
            std::clamp(static_cast<int>(std::floor(p.x)), 0, std::max(0, nav.grid().width() - 1)),
            std::clamp(static_cast<int>(std::floor(p.y)), 0, std::max(0, nav.grid().height() - 1)),
        };
    };
    auto record_npc_anchor = [&]() {
        if (!nav.active()) return;
        const nav::TileCoord tile = current_tile();
        if (target_key != 0ULL) nav::remember_session_anchor(nav.island_id(), target_key, tile);
        nav.notify_event_completed();
        nav.publish_state("npc_chat", tile, {}, false);
    };
    auto detect_talk_prompt = [&](const ImageView& frame_view) -> std::optional<OcrHit> {
        const auto near_hits = detail::ocr_roi(ctx, frame_view, ctx.mapper->roi("pickup_prompt"));
        if (ctx.should_stop()) return std::nullopt;
        if (!effective_target.empty()) {
            for (const auto& h : near_hits) {
                const ChatPillKind ck = classify_npc_choice(h.text, "");
                if (ck == ChatPillKind::ChatEntry || ck == ChatPillKind::Submenu || ck == ChatPillKind::Exit) continue;
                if (detail::matches_resident_name_fuzzy(h.text, effective_target)) return h;
            }
        } else if (auto generic_hit = perception::find_ocr_any(near_hits, npc_prof.talk_keywords); generic_hit.has_value()) {
            return generic_hit;
        }
        const double s = std::max(0.25, ctx.mapper->scale());
        const int pad_x = std::max(2, static_cast<int>(std::lround(6.0 * s)));
        const int pad_y = std::max(2, static_cast<int>(std::lround(4.0 * s)));
        for (const Rect& pill : PickupDetector::detect_dark_interact_pills(frame_view, *ctx.mapper)) {
            if (ctx.should_stop()) return std::nullopt;
            const Rect padded = Rect{pill.x - pad_x, pill.y - pad_y, pill.w + 2 * pad_x, pill.h + 2 * pad_y}
                                    .clamped(frame_view.width(), frame_view.height());
            auto pill_hits = detail::ocr_roi(ctx, frame_view, padded);
            if (ctx.should_stop() || pill_hits.empty()) continue;
            sort_hits_reading_order(pill_hits);
            std::string combined;
            for (const auto& h : pill_hits) combined += common::trim_ascii(h.text);
            const std::string compact = detail::compact_ascii_ws(combined);
            if (compact.empty()) continue;
            const ChatPillKind ck = classify_npc_choice(compact, "");
            if (ck == ChatPillKind::ChatEntry || ck == ChatPillKind::Submenu || ck == ChatPillKind::Exit) continue;
            if (!effective_target.empty()) {
                if (detail::matches_resident_name_fuzzy(compact, effective_target)) return OcrHit{combined, pill, 1.0};
            } else if (common::contains_any(compact, npc_prof.talk_keywords)) {
                return OcrHit{combined, pill, 1.0};
            }
        }
        return std::nullopt;
    };

    const Rect speaker_roi = detail::dialogue_speaker_roi(*ctx.mapper);
    const Rect choice_roi = ctx.mapper->roi("dialogue_choice");
    const Rect modal_btns_roi = ctx.mapper->map_roi({Anchor::Center, -260.0, 90.0, 520.0, 85.0});
    const Rect modal_title_roi = ctx.mapper->map_roi({Anchor::Center, -110.0, -215.0, 220.0, 95.0});
    const Point interact_fb = ctx.mapper->bottom_anchored_point("interact_button");
    const double menu_reclick_cd_s = npc_prof.menu_reclick_cooldown_s;

    int nav_failures = 0, empty_choice_streak = 0, no_chat_entry_streak = 0;
    int cancel_unresponsive_streak = 0, wrong_speaker_exits = 0, no_dialogue_frames = 0;
    bool in_chat_round = false, progressed_after_choice = false;
    bool submenu_clicked = false, submenu_entered = false;
    bool skip_next_reacquire_wait = false, just_arrived_from_nav = false;
    std::string last_reply_text;
    double last_reply_t = -1e9, last_chat_click_t = -1e9, last_sub_click_t = -1e9, last_unmatched_warn_t = -1e9;
    std::set<std::string> avoided_replies;
    std::set<std::pair<int, int>> tried_building_tiles;
    bool pre_approached_session_anchor = false;
    double round_started = ctx.clock->now_s();
    double round_deadline = round_started + cfg.round_timeout_s;
    double hard_round_deadline = round_started + 2.0 * cfg.round_timeout_s;

    auto reset_round_deadlines = [&](double t_now) {
        round_started = t_now;
        round_deadline = t_now + cfg.round_timeout_s;
        hard_round_deadline = t_now + 2.0 * cfg.round_timeout_s;
    };
    auto complete_current_round = [&](double now_s, std::string_view suffix, bool clear_anchor_state = true) -> bool {
        if (ctx.should_stop()) return false;
        ++res.rounds_completed;
        in_chat_round = false;
        progressed_after_choice = false;
        submenu_clicked = false;
        submenu_entered = false;
        no_dialogue_frames = 0;
        reset_round_deadlines(now_s);
        if (clear_anchor_state) {
            pre_approached_session_anchor = false;
            tried_building_tiles.clear();
        }
        record_npc_anchor();
        detail::emit_ok(ctx, "已完成第 " + std::to_string(res.rounds_completed) +
                                 (cfg.rounds > 0 ? ("/" + std::to_string(cfg.rounds)) : "") +
                                 " 轮聊天" + std::string(suffix));
        return true;
    };
    auto click_chat_entry = [&](const OcrHit& opt, double now_s) {
        detail::click_hit_or(ctx, opt, opt.box.center());
        in_chat_round = true;
        progressed_after_choice = false;
        submenu_clicked = false;
        submenu_entered = false;
        last_chat_click_t = now_s;
        no_chat_entry_streak = 0;
        round_deadline = std::min(hard_round_deadline, now_s + cfg.round_timeout_s);
    };
    auto click_submenu = [&](const OcrHit& opt, double now_s) {
        detail::click_hit_or(ctx, opt, opt.box.center());
        submenu_clicked = true;
        submenu_entered = true;
        last_sub_click_t = now_s;
        no_chat_entry_streak = 0;
        round_deadline = std::min(hard_round_deadline, now_s + cfg.round_timeout_s);
    };
    auto click_normal_reply = [&](const OcrHit& opt, double now_s, bool mark_progressed) {
        detail::click_hit_or(ctx, opt, opt.box.center());
        last_reply_text = opt.text;
        last_reply_t = now_s;
        if (mark_progressed) progressed_after_choice = true;
    };

    std::uint64_t npc_dlg_seq = 0;
    perception::FramePerception npc_dlg_fp;
    services::DialogueService npc_dlg_svc{};
    services::ServiceContext npc_dlg_sctx = detail::make_service_context(ctx);
    services::GuardPolicy npc_dlg_policy = services::GuardPolicy::standard();
    npc_dlg_policy.release_joystick_before_act = false;
    auto frame_has_dialogue_or_modal = [&](const ImageView& check_fv) -> bool {
        if (check_fv.empty()) return false;
        if (is_text_input_modal_open(check_fv, *ctx.mapper)) return true;
        npc_dlg_fp.reset_for_frame(check_fv, ++npc_dlg_seq);
        const auto& dp = npc_dlg_svc.perceive(npc_dlg_fp, npc_dlg_sctx);
        return dp.has_cream_bubble || dp.has_dialogue_hit;
    };

    auto interact_and_wait_dialogue = [&](const ImageView& pre_fv, const OcrHit& initial_hit) -> bool {
        const bool pre_click_hud = detail::is_main_world_hud(ctx, pre_fv);
        if (ctx.should_stop()) return false;
        pre_approached_session_anchor = false;
        tried_building_tiles.clear();
        wrong_speaker_exits = 0;
        just_arrived_from_nav = false;
        skip_next_reacquire_wait = false;
        record_npc_anchor();

        detail::click_hit_or(ctx, initial_hit, interact_fb);
        int clicks_sent = 1;
        double last_click_at = ctx.clock->now_s();
        double wait_deadline = last_click_at + 3.2;
        double ext_deadline = last_click_at + 6.5;
        bool hud_vanished = false;
        while (!ctx.should_stop()) {
            ctx.clock->sleep_s(0.25);
            if (ctx.should_stop()) return false;
            auto wcap = ctx.frames->capture();
            if (!wcap.ok()) return false;
            const ImageView wfv = wcap.value.view();
            if (frame_has_dialogue_or_modal(wfv)) return true;
            const double wnow = ctx.clock->now_s();
            if (pre_click_hud && !hud_vanished && !detail::is_main_world_hud(ctx, wfv)) {
                hud_vanished = true;
                wait_deadline = std::max(wait_deadline, ext_deadline);
            }
            if (wnow >= wait_deadline) break;
            if (!hud_vanished && clicks_sent < 3 && (wnow - last_click_at) >= 1.2) {
                if (const auto retry_hit = detect_talk_prompt(wfv); retry_hit.has_value()) {
                    detail::click_hit_or(ctx, retry_hit, interact_fb);
                    ++clicks_sent;
                    last_click_at = ctx.clock->now_s();
                    wait_deadline = last_click_at + 3.2;
                    ext_deadline = last_click_at + 6.5;
                }
            }
        }
        return false;
    };
    NetworkReconnectGuard net_guard{};
    bool network_fatal_triggered = false;
    auto check_npc_net = [&](const ImageView& fv) -> int {
        return routine::check_network_result(
            ctx, net_guard, fv, res, joy.has_value() ? &(*joy) : nullptr,
            /*throttled=*/true, /*require_visual_hint=*/true, &network_fatal_triggered);
    };

    while (!ctx.should_stop()) {
        PETIT_OP_ROUND(ctx);
        PETIT_OP_SPAN(common::OpCategory::Action, "npc_chat");
        if (cfg.rounds > 0 && res.rounds_completed >= cfg.rounds) break;
        const double now_tick = ctx.clock->now_s();
        if (now_tick >= round_deadline || now_tick >= hard_round_deadline) {
            res.ok = false;
            res.message = "单轮 NPC 对话超时，已安全停止";
            break;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = cap.error; break; }
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();
        if (const int net_rc = check_npc_net(fv); net_rc < 0) break;
        else if (net_rc > 0) { reset_round_deadlines(ctx.clock->now_s()); continue; }

        npc_dlg_fp.reset_for_frame(fv, ++npc_dlg_seq);
        auto ensure_npc_dp = [&]() -> const perception::DialoguePerception& {
            return npc_dlg_svc.perceive(npc_dlg_fp, npc_dlg_sctx);
        };

        // 1. 拦截自由文本输入弹窗。
        if (is_text_input_modal_open(fv, *ctx.mapper)) {
            const auto cancel = find_modal_cancel_hit(ctx, fv, modal_btns_roi, modal_title_roi);
            if (ctx.should_stop()) break;
            if (cancel.has_value()) {
                no_dialogue_frames = 0;
                if (in_chat_round) progressed_after_choice = true;
                const bool recent_reply = !last_reply_text.empty() && (now - last_reply_t) <= 12.0;
                if (recent_reply) {
                    const std::string rkey = normalize_reply_key(last_reply_text);
                    if (!rkey.empty()) avoided_replies.insert(rkey);
                }
                if (cancel_unresponsive_streak >= npc_prof.max_cancel_streak) {
                    res.ok = false;
                    res.message = "连续 " + std::to_string(npc_prof.max_cancel_streak) +
                                  " 次点击自由输入弹窗「取消」未关闭，已安全停止";
                    detail::emit_warn(ctx, res.message); break;
                }
                ++cancel_unresponsive_streak;
                detail::click_hit_or(ctx, cancel, cancel->box.center());
                ++res.text_modals_cancelled;
                detail::emit_warn(ctx, recent_reply ? "拦截自由输入弹窗并取消，已加入避让选项" : "拦截自由输入弹窗并点击取消");
                ctx.clock->sleep_s(0.45);
                continue;
            }
            if (!ensure_npc_dp().has_cream_bubble && routine::dismiss_unity_keyboard_bar_on_frame(ctx, fv)) {
                detail::emit_warn(ctx, "检测到系统输入条遮挡，已尝试收起软键盘");
                continue;
            }
        }
        cancel_unresponsive_streak = 0;

        // 2. 说话人名牌实时校验 + 三圆点等待波浪门控。
        const auto& dp = ensure_npc_dp();
        const bool has_bubble = dp.has_cream_bubble;
        const auto& pills = dp.choice_pills;

        if (has_bubble && !effective_target.empty()) {
            const auto speaker_ocr = detail::ocr_roi(ctx, fv, speaker_roi);
            if (ctx.should_stop()) break;
            const auto spk = detail::classify_dialogue_speaker(speaker_ocr, effective_target);
            if (spk == detail::DialogueSpeakerMatch::Match) {
                wrong_speaker_exits = 0;
            } else if (spk == detail::DialogueSpeakerMatch::Other) {
                in_chat_round = progressed_after_choice = submenu_clicked = submenu_entered = false;
                const auto wrong_choices = collect_dialogue_choices(ctx, fv, choice_roi, pills, effective_target);
                if (ctx.should_stop()) break;
                std::optional<OcrHit> exit_pill;
                for (const auto& h : wrong_choices) {
                    if (classify_npc_choice(h.text, effective_target) == ChatPillKind::Exit) { exit_pill = h; break; }
                }
                if (wrong_speaker_exits < 1 && exit_pill.has_value()) {
                    ++wrong_speaker_exits;
                    detail::emit_warn(ctx, "检测到非目标友邻对话，尝试安全退出一次");
                    detail::click_hit_or(ctx, exit_pill, exit_pill->box.center());
                    ctx.clock->sleep_s(0.45);
                    if (wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi,
                                           effective_target, exit_pill->box, 3.5, 1)) {
                        continue;
                    }
                }
                res.ok = false;
                res.message = (wrong_speaker_exits >= 1) ? "当前仍处于非目标友邻对话中且未能安全退出，已中止"
                                                         : "当前处于非目标友邻对话中且无安全退出选项，已中止";
                detail::emit_err(ctx, res.message);
                break;
            }
        }

        // 3. 三圆点等待波浪先于选项 OCR（统一走 L2 DialogueService::evaluate）。
        const auto dlg_v = npc_dlg_svc.evaluate(npc_dlg_fp, npc_dlg_sctx, npc_dlg_policy, now);
        if (ctx.should_stop()) break;
        if (dlg_v.is_blocked_forbid()) {
            res.ok = false;
            res.message = "对话区命中付费或退出高风险禁词，已安全中止";
            detail::emit_warn(ctx, res.message);
            break;
        }
        const bool waiting_dots = has_bubble && pills.empty() && dlg_v.waiting_dots;
        if (waiting_dots) {
            no_dialogue_frames = empty_choice_streak = 0;
            if (in_chat_round) progressed_after_choice = true;
            ctx.clock->sleep_s(0.25);
            continue;
        }

        const auto& dhit = npc_dlg_svc.last_dialogue_hit();
        const bool in_dialogue_visual = has_bubble || dhit.has_value();
        const auto choice_ocr = in_dialogue_visual
                                    ? collect_dialogue_choices(ctx, fv, choice_roi, pills, effective_target)
                                    : std::vector<OcrHit>{};
        if (ctx.should_stop()) break;

        // 4. 胶囊收集与分类决策。
        if (in_dialogue_visual &&
            (!pills.empty() || !choice_ocr.empty() || (dhit.has_value() && dhit->kind == DialogueKind::Choice))) {
            no_dialogue_frames = 0;
            if (choice_ocr.empty()) {
                if (++empty_choice_streak >= npc_prof.max_empty_choice_streak) {
                    res.ok = false;
                    res.message = "连续 " + std::to_string(npc_prof.max_empty_choice_streak) +
                                  " 次选项胶囊 OCR 为空，已安全停止";
                    detail::emit_warn(ctx, res.message); break;
                }
                ctx.clock->sleep_s(0.35); continue;
            }
            empty_choice_streak = 0;

            std::optional<OcrHit> chat_opt, sub_opt, exit_opt;
            std::vector<OcrHit> normal_hits;
            bool has_skip = false;
            for (const auto& h : choice_ocr) {
                const ChatPillKind k = classify_npc_choice(h.text, effective_target);
                if (k == ChatPillKind::ChatEntry && !chat_opt) chat_opt = h;
                else if (k == ChatPillKind::Submenu && !sub_opt) sub_opt = h;
                else if (k == ChatPillKind::Exit && !exit_opt) exit_opt = h;
                else if (k == ChatPillKind::NormalReply) normal_hits.push_back(h);
                else if (k == ChatPillKind::Skip) has_skip = true;
            }
            if ((submenu_clicked || submenu_entered) && !in_chat_round && !chat_opt && !sub_opt && exit_opt &&
                !normal_hits.empty()) {
                for (auto it = normal_hits.begin(); it != normal_hits.end(); ++it) {
                    if (common::contains_any(detail::compact_ascii_ws(it->text), {"聊", "谈", "说"})) {
                        chat_opt = *it;
                        normal_hits.erase(it);
                        break;
                    }
                }
            }
            const std::optional<OcrHit> normal_opt = choose_best_normal_reply(normal_hits, avoided_replies);

            if (in_chat_round && !progressed_after_choice) {
                if (normal_opt) {
                    click_normal_reply(*normal_opt, now, true);
                    submenu_clicked = submenu_entered = false;
                    no_chat_entry_streak = 0;
                    ctx.clock->sleep_s(0.48);
                } else if (chat_opt) {
                    if ((now - last_chat_click_t) >= menu_reclick_cd_s) {
                        detail::click_hit_or(ctx, chat_opt, chat_opt->box.center());
                        last_chat_click_t = now;
                        round_deadline = std::min(hard_round_deadline, now + cfg.round_timeout_s);
                        ctx.clock->sleep_s(0.48);
                    } else {
                        ctx.clock->sleep_s(0.25);
                    }
                } else if (sub_opt || exit_opt || has_skip) {
                    ctx.clock->sleep_s(0.25);
                } else {
                    if ((now - last_unmatched_warn_t) >= 3.0) {
                        last_unmatched_warn_t = now;
                        detail::emit_warn(ctx, "未匹配到安全对话选项，跳过盲点并等待画面刷新");
                    }
                    ctx.clock->sleep_s(0.35);
                }
                continue;
            }

            if (in_chat_round && progressed_after_choice) {
                if (chat_opt || sub_opt) {
                    if (!complete_current_round(now, "")) break;
                    if (cfg.rounds > 0 && res.rounds_completed >= cfg.rounds) {
                        if (exit_opt) {
                            detail::click_hit_or(ctx, exit_opt, exit_opt->box.center());
                            ctx.clock->sleep_s(0.45);
                            (void)wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi,
                                                     effective_target, exit_opt->box);
                        }
                        break;
                    }
                    if (chat_opt) click_chat_entry(*chat_opt, now);
                    else click_submenu(*sub_opt, now);
                    ctx.clock->sleep_s(0.48);
                    continue;
                }
                if (normal_opt && !exit_opt) {
                    click_normal_reply(*normal_opt, now, true);
                    ctx.clock->sleep_s(0.48);
                    continue;
                }
                if (exit_opt && (has_skip || !normal_opt)) {
                    if (!complete_current_round(now, "")) break;
                    detail::click_hit_or(ctx, exit_opt, exit_opt->box.center());
                    ctx.clock->sleep_s(0.45);
                    (void)wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi,
                                             effective_target, exit_opt->box);
                    if (cfg.rounds > 0 && res.rounds_completed >= cfg.rounds) break;
                    ctx.clock->sleep_s(0.48);
                    continue;
                }
                if (normal_opt) {
                    click_normal_reply(*normal_opt, now, true);
                    ctx.clock->sleep_s(0.48);
                    continue;
                }
                if ((now - last_unmatched_warn_t) >= 3.0) {
                    last_unmatched_warn_t = now;
                    detail::emit_warn(ctx, "当前对话轮未匹配到安全选项，拒绝盲点并等待刷新");
                }
                ctx.clock->sleep_s(0.35);
                continue;
            }

            if (chat_opt) {
                click_chat_entry(*chat_opt, now);
            } else if (sub_opt) {
                if (submenu_clicked && (now - last_sub_click_t) < menu_reclick_cd_s) {
                    ctx.clock->sleep_s(0.25);
                    continue;
                }
                click_submenu(*sub_opt, now);
            } else if (exit_opt) {
                ++no_chat_entry_streak;
                submenu_clicked = submenu_entered = false;
                detail::click_hit_or(ctx, exit_opt, exit_opt->box.center());
                ctx.clock->sleep_s(0.45);
                (void)wait_dialogue_exit(ctx, choice_roi, modal_btns_roi, modal_title_roi,
                                         effective_target, exit_opt->box);
                if (no_chat_entry_streak >= 2) { res.message = "连续 2 轮菜单无聊天入口，结束"; break; }
            } else if (normal_opt) {
                click_normal_reply(*normal_opt, now, false);
                submenu_clicked = false;
            } else if (has_skip) {
                ++no_chat_entry_streak;
                if ((now - last_unmatched_warn_t) >= 3.0) {
                    last_unmatched_warn_t = now;
                    detail::emit_warn(ctx, "仅检测到高风险功能屏蔽项且无聊天入口，拒绝盲点");
                }
                if (no_chat_entry_streak >= 2) { res.message = "连续 2 轮菜单无聊天入口（仅见功能屏蔽项），已安全停止"; break; }
            } else if ((now - last_unmatched_warn_t) >= 3.0) {
                last_unmatched_warn_t = now;
                detail::emit_warn(ctx, "未匹配到安全对话选项，跳过盲点并等待画面刷新");
            }
            ctx.clock->sleep_s(0.48);
            continue;
        }

        // 5. 无选项对白推进（统一走 L2 DialogueService::advance，带防回弹与禁词守卫）。
        if (in_dialogue_visual && pills.empty() && choice_ocr.empty() && !waiting_dots) {
            no_dialogue_frames = empty_choice_streak = 0;
            const auto adv = npc_dlg_svc.advance(npc_dlg_sctx, npc_dlg_fp, npc_dlg_policy);
            if (adv.verdict.is_blocked_forbid()) {
                res.ok = false;
                res.message = "对话区命中付费或退出高风险禁词，已安全中止";
                detail::emit_warn(ctx, res.message);
                break;
            }
            if (adv.acted) {
                if (in_chat_round) progressed_after_choice = true;
                submenu_clicked = false;
                ctx.clock->sleep_s(0.42);
            } else {
                ctx.clock->sleep_s(0.25);
            }
            continue;
        }

        // 6. 聊天结束退回大世界结算。
        if (in_chat_round && progressed_after_choice) {
            const bool idle_back = (ctx.hud_probe && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper));
            if (idle_back || ++no_dialogue_frames >= 4) {
                if (!complete_current_round(now, "（已回到主界面）")) break;
                if (cfg.rounds > 0 && res.rounds_completed >= cfg.rounds) break;
            }
        } else {
            no_dialogue_frames = 0;
        }

        // 7. 点击面前交互胶囊进入对话。
        const std::optional<OcrHit> talk_hit = detect_talk_prompt(fv);
        if (ctx.should_stop()) break;
        if (talk_hit.has_value()) {
            if (in_chat_round && progressed_after_choice) {
                if (!complete_current_round(now, "", /*clear_anchor_state=*/false)) break;
                if (cfg.rounds > 0 && res.rounds_completed >= cfg.rounds) break;
            }
            const bool entered = interact_and_wait_dialogue(fv, *talk_hit);
            if (ctx.should_stop()) break;
            if (entered) nav_failures = 0;
            continue;
        }

        // 8. 就近重获等待窗。
        bool reacquired = false;
        const bool should_wait_reacquire = !skip_next_reacquire_wait && reacquire_wait_s > 0.0;
        skip_next_reacquire_wait = false;
        if (should_wait_reacquire) {
            const double reacquire_deadline = ctx.clock->now_s() + reacquire_wait_s;
            while (!ctx.should_stop() && ctx.clock->now_s() < reacquire_deadline) {
                ctx.clock->sleep_s(0.25);
                if (ctx.should_stop()) break;
                auto rcap = ctx.frames->capture();
                if (!rcap.ok()) break;
                const ImageView rfv = rcap.value.view();
                if (const int net_rc = check_npc_net(rfv); net_rc < 0) break;
                else if (net_rc > 0) { reset_round_deadlines(ctx.clock->now_s()); continue; }
                if (frame_has_dialogue_or_modal(rfv)) { reacquired = true; break; }
                if (const auto rtalk = detect_talk_prompt(rfv); rtalk.has_value()) {
                    (void)interact_and_wait_dialogue(rfv, *rtalk);
                    reacquired = true;
                    break;
                }
            }
            if (network_fatal_triggered || !res.ok || ctx.should_stop()) break;
            if (reacquired) { nav_failures = 0; just_arrived_from_nav = false; continue; }
        }

        if (just_arrived_from_nav) {
            just_arrived_from_nav = false; skip_next_reacquire_wait = true; ++nav_failures;
            detail::emit_warn(ctx, "寻路到达后未能点开目标友邻对话（连续失败 " + std::to_string(nav_failures) + "/" +
                                       std::to_string(npc_prof.max_nav_failures) + "）");
            if (nav_failures >= npc_prof.max_nav_failures) {
                res.ok = false;
                res.message = "连续 " + std::to_string(npc_prof.max_nav_failures) + " 次寻路到达后未发现可交互目标友邻，已安全停止";
                break;
            }
        }

        // 9. 附近未发现 NPC：nearby_only 退出，否则补检 -> A* 预接近 -> 地图信标寻路。
        if (effective_nearby_only) {
            if (res.rounds_completed > 0) {
                res.message = "已完成 " + std::to_string(res.rounds_completed) + " 轮（附近已无可交互友邻）";
            } else if (effective_target.empty() && cfg.nav_mode == "auto") {
                res.message = "未指定目标友邻已降级原地模式，附近未找到可交互友邻（请先靠近友邻）";
            } else {
                res.message = "nearby_only 模式下附近未找到目标友邻";
            }
            break;
        }

        if (!skip_next_reacquire_wait) {
            if (auto ccap = ctx.frames->capture(); ccap.ok()) {
                const ImageView cfv = ccap.value.view();
                if (frame_has_dialogue_or_modal(cfv)) continue;
                if (const auto ctalk = detect_talk_prompt(cfv); ctalk.has_value()) {
                    (void)interact_and_wait_dialogue(cfv, *ctalk);
                    continue;
                }
                cap.value = std::move(ccap.value);
            }
            if (ctx.should_stop()) break;
        }
        const ImageView nav_fv = cap.value.view();

        if (nav.active() && joy.has_value()) {
            nav.poll_overrides();
            const nav::Pose2D pose = nav.pose();
            std::optional<nav::TileCoord> anchor =
                (target_key != 0ULL) ? nav::lookup_session_anchor(nav.island_id(), target_key) : std::nullopt;
            bool using_building_hint = false;
            if (anchor.has_value()) {
                if (pre_approached_session_anchor) anchor.reset();
            } else if (const auto bldg = nav.find_nearest_building_approach_tile(current_tile());
                       bldg.has_value() && tried_building_tiles.count({bldg->gx, bldg->gy}) == 0 &&
                       std::hypot(bldg->center_x() - pose.x, bldg->center_y() - pose.y) > 2.5) {
                anchor = bldg;
                using_building_hint = true;
            }
            if (anchor.has_value() && std::hypot(anchor->center_x() - pose.x, anchor->center_y() - pose.y) > 2.0) {
                if (using_building_hint) tried_building_tiles.insert({anchor->gx, anchor->gy});
                else pre_approached_session_anchor = true;
                std::vector<nav::TileCoord> path = nav.plan_path_to(*anchor);
                if (path.empty() && nav.maybe_reprobe(ctx, nav.is_stalled(), true)) path = nav.plan_path_to(*anchor);
                if (!path.empty() && !ctx.should_stop()) {
                    Image step_prev = std::move(cap.value), step_cur;
                    std::optional<OcrHit> pre_talk;
                    for (int taken = 0; taken < 6 && !ctx.should_stop(); taken += 2) {
                        const bool reached = nav.step_along_path(
                            ctx, *joy, step_prev, step_cur, path, std::min(2, 6 - taken), "npc_approach");
                        if (!step_cur.empty()) {
                            pre_talk = detect_talk_prompt(step_cur.view());
                            if (ctx.should_stop()) break;
                            step_prev = std::move(step_cur);
                            step_cur = {};
                            if (pre_talk.has_value()) break;
                        }
                        if (reached || nav.is_stalled()) break;
                    }
                    reset_round_deadlines(ctx.clock->now_s());
                    if (ctx.should_stop()) break;
                    if (pre_talk.has_value()) {
                        (void)interact_and_wait_dialogue(step_prev.view(), *pre_talk);
                        continue;
                    }
                    (void)nav.maybe_reprobe(ctx, nav.is_stalled(), false);
                    cap.value = std::move(step_prev);
                }
            }
            if (ctx.should_stop()) break;
        }

        const ImageView track_fv = cap.value.empty() ? nav_fv : cap.value.view();
        AutoNavigateConfig ncfg{};
        ncfg.target_type = "npc";
        ncfg.target_name = effective_target;
        ncfg.timeout_s = cfg.nav_timeout_s;
        ncfg.use_cached_map = cfg.use_cached_map;
        ncfg.island_id = cfg.island_id;
        ncfg.auto_open_map_track = true;
        ++res.nav_attempts;
        detail::emit_info(ctx, "附近未找到目标友邻，启动第 " + std::to_string(res.nav_attempts) + " 次信标寻路……");

        const bool has_beacon = (ctx.vision && ctx.vision->beacon.has_template() &&
                                 ctx.vision->beacon.detect(track_fv, *ctx.mapper).has_value());
        const bool already_tracking = detail::is_already_tracking_on_hud(ctx, track_fv, effective_target);
        if (!has_beacon && !already_tracking && !effective_target.empty() && !ctx.should_stop()) {
            MapTrackingFailure track_failure = MapTrackingFailure::None;
            const bool tracked = start_mobile_map_tracking(ctx, effective_target, &track_failure);
            reset_round_deadlines(ctx.clock->now_s());
            if (ctx.recheck_stopped()) break;
            if (!tracked) {
                if (auto fcap = ctx.frames->capture(); fcap.ok()) {
                    const ImageView ffv = fcap.value.view();
                    if (frame_has_dialogue_or_modal(ffv)) continue;
                    if (const auto ftalk = detect_talk_prompt(ffv); ftalk.has_value()) {
                        (void)interact_and_wait_dialogue(ffv, *ftalk);
                        continue;
                    }
                }
                if (track_failure == MapTrackingFailure::ServiceUnavailableIndoor) {
                    res.ok = false;
                    res.message = "未能打开地图界面，无法自动寻路前往「" + effective_target +
                                  "」（当前可能处于室内或地图不可用场景），已停止重试。请先走到室外，或走到友邻面前并切换为「仅原地聊天」模式";
                    detail::emit_warn(ctx, res.message);
                    break;
                }
                ++nav_failures; skip_next_reacquire_wait = true;
                detail::emit_warn(ctx, "地图追踪未能定位目标友邻，已短路跳过空跑寻路（连续失败 " +
                                           std::to_string(nav_failures) + "/" + std::to_string(npc_prof.max_nav_failures) + "）");
                if (nav_failures >= npc_prof.max_nav_failures) {
                    res.ok = false;
                    res.message = "连续 " + std::to_string(npc_prof.max_nav_failures) +
                                  " 次地图追踪定位失败（友邻可能在室内、不在本星或超出首屏 9 槽），已安全停止";
                    break;
                }
                ctx.clock->sleep_s(0.4); continue;
            }
            ncfg.auto_open_map_track = false;
        }

        const auto nres = nav.active() ? run_auto_navigate_with_nav(ctx, ncfg, &nav) : run_auto_navigate(ctx, ncfg);
        reset_round_deadlines(ctx.clock->now_s());
        if (nres.interrupt_reason == "network_fatal") {
            network_fatal_triggered = true;
            res.ok = false;
            res.error_code = nres.error_code;
            res.interrupt_reason = nres.interrupt_reason;
            res.message = nres.message;
            break;
        }
        if (!nres.arrived) {
            if (!ctx.should_stop()) {
                if (auto fcap = ctx.frames->capture(); fcap.ok() && frame_has_dialogue_or_modal(fcap.value.view())) {
                    continue;
                }
            }
            ++nav_failures;
            const bool msg_has_target = !effective_target.empty() && nres.message.find(effective_target) != std::string::npos;
            detail::emit_warn(ctx, "信标寻路未到达（连续失败 " + std::to_string(nav_failures) + "/" +
                                       std::to_string(npc_prof.max_nav_failures) + "）" +
                                       (msg_has_target ? std::string{} : ("：" + nres.message)));
            if (nav_failures >= npc_prof.max_nav_failures) {
                res.ok = false;
                res.message = "连续 " + std::to_string(npc_prof.max_nav_failures) +
                              " 次信标寻路未到达友邻附近（友邻可能在室内、不在本星或超出首屏 9 槽），已安全停止";
                break;
            }
        } else {
            nav_failures = 0; pre_approached_session_anchor = false; tried_building_tiles.clear(); just_arrived_from_nav = true;
        }
        ctx.clock->sleep_s(0.5);
    }

    if (network_fatal_triggered) return res;
    if (ctx.should_stop()) {
        res.ok = (cfg.rounds == 0 && res.rounds_completed > 0);
        res.message = "已手动停止，完成 " + std::to_string(res.rounds_completed) + " 轮";
    } else if (res.message.empty()) {
        res.message = "完成 " + std::to_string(res.rounds_completed) + " 轮";
    }
    return res;
}
} // namespace petit
