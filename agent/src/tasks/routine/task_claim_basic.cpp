#include "routine_common.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "petit/common/json/json_extract.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "petit/png_loader.hpp"
#include "petit/zh_text.hpp"

namespace petit {

ClaimMailConfig ClaimMailConfig::from_json(std::string_view json_text) {
    ClaimMailConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    if (const auto* v = parsed.value.find("delete_read_mail"); v && v->is_bool()) {
        cfg.delete_read_mail = v->as_bool();
    }
    return cfg;
}

ClaimEventsConfig ClaimEventsConfig::from_json(std::string_view json_text) {
    return {routine::parse_max_rounds(json_text, 6, 30)};
}

ClaimBazaarDailyConfig ClaimBazaarDailyConfig::from_json(std::string_view json_text) {
    ClaimBazaarDailyConfig cfg{};
    cfg.max_rounds = routine::parse_max_rounds(json_text, 12, 40);
    if (!json_text.empty()) {
        auto parsed = parse_json(json_text);
        if (parsed.ok() && parsed.value.is_object()) {
            if (const auto* v = parsed.value.find("auto_return_home"); v && v->is_bool()) {
                cfg.auto_return_home = v->as_bool();
            }
        }
    }
    return cfg;
}

// ---- PetitClaimMail（飞件箱） ----
ClaimTaskResult run_claim_mail(TaskContext& ctx, const ClaimMailConfig& cfg) {
    ClaimTaskResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }

    routine::sync_claim_vision_from_resolver(ctx.resolver);
    const auto prof = routine::load_routine_profile(ctx);
    const auto sec = prof.root().section("claim_mail");
    const double mail_tpl_thr = sec.read_double("mail_tpl_thr", 0.74, 0.30, 0.99);
    const auto header_kws = sec.read_string_list("header_keywords", {"飞件箱", "日常飞件", "系统飞件"}, true);
    const auto claim_kws = sec.read_string_list("claim_keywords", {"领取全部", "一键领取"}, true);
    const auto delete_kws = sec.read_string_list("delete_keywords", {"删除已读"}, true);
    const auto delete_confirm_kws = sec.read_string_list("delete_confirm_keywords", {"删除", "已读", "飞件", "邮件"}, true);

    NetworkReconnectGuard net_guard{};
    auto cap = ctx.frames->capture();
    if (!cap.ok()) {
        res.ok = false;
        res.message = cap.error;
        return res;
    }
    const Rect header_roi = sec.read_mapped_rect720(*ctx.mapper, "header_roi", 20, 15, 480, 120);
    const Point phone_mail_fb = sec.read_mapped_point720(*ctx.mapper, "phone_mail_fallback_pt", 436.0, 653.0);
    auto in_mail = [&](const ImageView& fv) {
        return routine::find_ocr_roi_vec(ctx, fv, header_roi, header_kws).has_value();
    };

    for (int enter_try = 0; enter_try < 2 && !in_mail(cap.value.view()); ++enter_try) {
        if (!detail::open_phone_menu(ctx)) {
            if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                const int net_rc = routine::check_network_result(ctx, net_guard, fc.value.view(), res);
                if (net_rc < 0) return res;
                if (net_rc > 0 && enter_try == 0) {
                    cap = ctx.frames->capture();
                    if (!cap.ok()) { res.ok = false; res.message = cap.error; return res; }
                    continue;
                }
            }
            res.ok = false;
            res.message = "未能打开手机菜单进入飞件箱";
            return res;
        }
        auto pc = routine::capture_frame_checked(ctx, res, "飞件箱手机菜单");
        if (!pc.has_value()) return res;
        Point mail_pt = phone_mail_fb;
        if (ctx.vision) {
            if (auto found = ctx.vision->claim.find_phone_mail(pc->view(), *ctx.mapper, mail_tpl_thr); found) {
                mail_pt = *found;
            }
        }
        (void)ctx.touch->click(mail_pt.x, mail_pt.y);
        bool opened = false;
        for (int poll = 0; poll < 5 && !ctx.should_stop(); ++poll) {
            ctx.clock->sleep_s(0.35);
            cap = ctx.frames->capture();
            if (cap.ok() && in_mail(cap.value.view())) {
                opened = true;
                break;
            }
        }
        if (!opened) {
            if (cap.ok() && !cap.value.empty()) {
                const int net_rc = routine::check_network_result(ctx, net_guard, cap.value.view(), res);
                if (net_rc < 0) return res;
                if (net_rc > 0 && enter_try == 0) {
                    cap = ctx.frames->capture();
                    if (!cap.ok()) { res.ok = false; res.message = cap.error; return res; }
                    continue;
                }
            }
            res.ok = false;
            res.message = "点击飞件箱后未检测到飞件箱页头";
            return res;
        }
    }

    const Rect tabs_roi = sec.read_mapped_rect720(*ctx.mapper, "tabs_roi", 20, 60, 460, 75);
    const Rect claim_roi = sec.read_mapped_rect720(*ctx.mapper, "claim_roi", 240, 615, 260, 80);
    const Rect del_roi = sec.read_mapped_rect720(*ctx.mapper, "del_roi", 20, 615, 240, 80);
    const Rect confirm_roi = sec.read_mapped_rect720(*ctx.mapper, "confirm_roi", 380, 320, 520, 260);
    const Rect del_dlg_roi = sec.read_mapped_rect720(*ctx.mapper, "del_dlg_roi", 320, 180, 640, 400);
    const Point claim_fb = sec.read_mapped_point720(*ctx.mapper, "claim_fallback_pt", 326.0, 661.0);
    const Point del_fb = sec.read_mapped_point720(*ctx.mapper, "del_fallback_pt", 125.0, 661.0);

    struct TabSpec { const char* label; Point fb; };
    const TabSpec tabs[2] = {
        {"日常飞件", sec.read_mapped_point720(*ctx.mapper, "tab_daily_pt", 122.0, 98.0)},
        {"系统飞件", sec.read_mapped_point720(*ctx.mapper, "tab_system_pt", 350.0, 98.0)},
    };

    for (const auto& tab : tabs) {
        PETIT_OP_ROUND(ctx);
        PETIT_OP_SPAN(common::OpCategory::Action, "claim_mail");
        if (ctx.should_stop() || !res.ok) break;
        auto fc = routine::capture_frame_checked(ctx, res, "飞件箱切页");
        if (!fc.has_value() || !in_mail(fc->view())) break;

        const auto th = detail::find_ocr_roi(ctx, fc->view(), tabs_roi, {tab.label});
        if (!routine::click_target_checked(ctx, th, tab.fb)) break;
        ++res.tabs_visited;
        ctx.clock->sleep_s(0.5);
        if (ctx.should_stop()) break;

        auto mc = routine::capture_frame_checked(ctx, res, "飞件箱领取扫描");
        if (!mc.has_value() || !in_mail(mc->view())) break;

        auto ch = routine::find_ocr_roi_vec(ctx, mc->view(), claim_roi, claim_kws);
        if (ch.has_value() && routine::has_reward_popup_overlay(ctx, mc->view())) {
            // 关键点击前核验遮挡弹窗：先清弹窗再重截帧重新定位，防穿透误点。
            if (routine::dismiss_reward_popup(ctx, res, "飞件箱领取前", 4, /*assume_clicked=*/false) < 0) break;
            if (ctx.should_stop()) break;
            mc = routine::capture_frame_checked(ctx, res, "飞件箱领取前复核");
            if (!mc.has_value() || !in_mail(mc->view())) break;
            ch = routine::find_ocr_roi_vec(ctx, mc->view(), claim_roi, claim_kws);
        }
        if (ch.has_value()) {
            const Point click_pt = !ch->box.empty() ? ch->box.center() : claim_fb;
            const auto st = routine::click_and_verify_claim(
                ctx, res, "飞件箱", click_pt, 0.55, claim_roi, mc->view(),
                [&](const ImageView& pfv) {
                    return !routine::find_ocr_roi_vec(ctx, pfv, claim_roi, claim_kws).has_value();
                });
            if (st == routine::ClaimVerifyStatus::Aborted) break;
            if (st == routine::ClaimVerifyStatus::Verified) {
                ++res.claimed_count;
            } else if (st == routine::ClaimVerifyStatus::Unverified) {
                res.claim_unverified = true;
                detail::emit_warn(ctx, "飞件箱点击领取后无奖励弹窗且按钮未变化，未计入领取成功");
            }
        }

        if (cfg.delete_read_mail && !ctx.should_stop() && res.ok) {
            auto dc = routine::capture_frame_checked(ctx, res, "飞件箱删除已读");
            if (!dc.has_value()) break;
            if (!ctx.should_stop() && in_mail(dc->view())) {
                const auto dh = routine::find_ocr_roi_vec(ctx, dc->view(), del_roi, delete_kws);
                if (dh.has_value() && routine::click_target_checked(ctx, dh, del_fb)) {
                    ctx.clock->sleep_s(0.45);
                    if (!ctx.should_stop()) {
                        auto cc = routine::capture_frame_checked(ctx, res, "飞件箱删除确认");
                        if (!cc.has_value()) break;
                        const bool is_delete_confirm =
                            routine::find_ocr_roi_vec(ctx, cc->view(), del_dlg_roi, delete_confirm_kws).has_value();
                        const auto confirm_hits = detail::ocr_roi(ctx, cc->view(), confirm_roi);
                        auto ok_btn = detail::find_ocr_any(confirm_hits, {"确认", "确定"}, /*exact=*/true);
                        if (!ok_btn.has_value()) {
                            // 兼容带轻微标点/空格的确认按钮，排除长标题（如「确认删除已读飞件吗」）。
                            for (const auto& h : confirm_hits) {
                                if (!h.box.empty() && h.text.size() <= 12u &&
                                    (h.text.find("确认") != std::string::npos ||
                                     h.text.find("确定") != std::string::npos)) {
                                    ok_btn = h;
                                    break;
                                }
                            }
                        }
                        if (is_delete_confirm && ok_btn.has_value() && !ok_btn->box.empty() && !ctx.should_stop()) {
                            const Point cpt = ok_btn->box.center();
                            (void)ctx.touch->click(cpt.x, cpt.y);
                            ctx.clock->sleep_s(0.45);
                        }
                    }
                }
            }
        }
    }

    routine::exit_subapp_to_world(
        ctx, res, "飞件箱退出前", in_mail, /*pre_dismiss_before_exit=*/true,
        "飞件箱退出后未确认回到主世界，尝试补关残留菜单");
    routine::finalize_claim_result(ctx, res, "飞件箱领取失败", "飞件箱领取完成");
    return res;
}

// ---- PetitClaimEvents（活动中心，含七日七盏茶 + 严排付费/跳转按钮） ----
ClaimTaskResult run_claim_events(TaskContext& ctx, const ClaimEventsConfig& cfg) {
    ClaimTaskResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        return res;
    }

    routine::sync_claim_vision_from_resolver(ctx.resolver);
    const auto prof = routine::load_routine_profile(ctx);
    const auto sec = prof.root().section("claim_events");
    const Rect header_roi = sec.read_mapped_rect720(*ctx.mapper, "header_roi", 30, 15, 240, 85);
    auto in_events = [&](const ImageView& fv) {
        return detail::find_ocr_roi(ctx, fv, header_roi, {"活动中心"}).has_value();
    };

    NetworkReconnectGuard net_guard{};
    auto cap = ctx.frames->capture();
    if (!cap.ok()) { res.ok = false; res.message = cap.error; return res; }
    for (int enter_try = 0; enter_try < 2 && !in_events(cap.value.view()); ++enter_try) {
        if (auto top_ev = detail::find_ocr_roi(ctx, cap.value.view(), ctx.mapper->roi("top_right_hud"), {"活动中心"});
            top_ev.has_value()) {
            detail::click_hit_or(ctx, top_ev, top_ev->box.center());
            ctx.clock->sleep_s(0.75);
        } else if (detail::open_phone_menu(ctx)) {
            if (auto pc = ctx.frames->capture(); pc.ok()) {
                if (auto app_ev = detail::find_ocr_roi(ctx, pc.value.view(), ctx.mapper->roi("phone_apps"), {"活动中心"});
                    app_ev.has_value()) {
                    detail::click_hit_or(ctx, app_ev, app_ev->box.center());
                    ctx.clock->sleep_s(0.75);
                }
            }
        }
        cap = ctx.frames->capture();
        if (!cap.ok() || !in_events(cap.value.view())) {
            if (cap.ok() && !cap.value.empty()) {
                const int net_rc = routine::check_network_result(ctx, net_guard, cap.value.view(), res);
                if (net_rc < 0) return res;
                if (net_rc > 0 && enter_try == 0) {
                    cap = ctx.frames->capture();
                    if (!cap.ok()) { res.ok = false; res.message = cap.error; return res; }
                    continue;
                }
            }
            res.ok = false;
            res.message = "未能进入活动中心";
            return res;
        }
    }

    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect pills_roi = sec.read_mapped_rect720(*ctx.mapper, "pills_roi", 25, 145, 290, 480);
    const Rect content_roi = sec.read_mapped_rect720(*ctx.mapper, "content_roi", 280, 100, 980, 600);
    const Point cats[2] = {sec.read_mapped_point720(*ctx.mapper, "category_left_pt", 81.0, 120.0),
                           sec.read_mapped_point720(*ctx.mapper, "category_right_pt", 169.0, 120.0)};
    const double pill_dedup_dy = sec.read_double("pill_dedup_dy", 24.0, 4.0, 200.0);
    const auto special_pill_kws = sec.read_string_list("special_pill_kws", {"七日", "七盏茶", "成长礼", "签到"}, true);
    const int max_rounds = std::clamp(cfg.max_rounds, 1, 30);

    for (const Point& cat_pt : cats) {
        if (ctx.should_stop() || !res.ok) break;
        if (!ctx.touch->click(cat_pt.x, cat_pt.y)) break;
        ctx.clock->sleep_s(0.45);
        if (ctx.should_stop()) break;
        auto fc = routine::capture_frame_checked(ctx, res, "活动中心分类扫描");
        if (!fc.has_value() || !in_events(fc->view())) break;

        auto pills = detail::ocr_roi(ctx, fc->view(), pills_roi);
        std::sort(pills.begin(), pills.end(), [](const OcrHit& a, const OcrHit& b) {
            return a.box.y < b.box.y;
        });
        std::vector<OcrHit> dedup;
        for (const auto& p : pills) {
            if (!dedup.empty() && std::abs(p.box.y - dedup.back().box.y) < static_cast<int>(std::lround(pill_dedup_dy * s))) {
                continue;
            }
            dedup.push_back(p);
        }

        for (const auto& pill : dedup) {
            if (ctx.should_stop() || !res.ok) break;
            const bool special =
                !special_pill_kws.empty() &&
                perception::find_ocr_any(std::span<const OcrHit>(&pill, 1), special_pill_kws).has_value();
            if (!special && !ClaimVision::has_red_dot(fc->view(), pill.box, s)) continue;

            if (!routine::click_target_checked(ctx, pill, pill.box.center())) break;
            ++res.tabs_visited;
            detail::emit_info(ctx, "巡检活动页签：「" + pill.text + "」");
            ctx.clock->sleep_s(0.5);
            if (ctx.should_stop()) break;

            // 七日七盏茶：跳过已领卡片，点击首个未领卡并清弹窗/核验已领状态后计入成功。
            if (pill.text.find("七日") != std::string::npos || pill.text.find("七盏茶") != std::string::npos) {
                auto sc = routine::capture_frame_checked(ctx, res, "活动七日签扫描");
                if (!sc.has_value()) break;
                if (routine::has_reward_popup_overlay(ctx, sc->view())) {
                    if (routine::dismiss_reward_popup(ctx, res, "活动七日签领取前", 4, /*assume_clicked=*/false) < 0) {
                        break;
                    }
                    if (ctx.should_stop()) break;
                    sc = routine::capture_frame_checked(ctx, res, "活动七日签清弹窗复核");
                    if (!sc.has_value()) break;
                }
                if (in_events(sc->view())) {
                    for (const Point& p720 : ClaimVision::seven_day_card_points_720()) {
                        const Point cpt = detail::map_pt_720(*ctx.mapper, p720.x, p720.y);
                        if (ClaimVision::is_seven_day_card_claimed(sc->view(), cpt, s)) continue;
                        const int card_half = std::max(16, static_cast<int>(std::lround(36.0 * s)));
                        const Rect card_box = Rect{cpt.x - card_half, cpt.y - card_half, card_half * 2, card_half * 2}
                                                  .clamped(sc->width(), sc->height());
                        const auto st = routine::click_and_verify_claim(
                            ctx, res, "活动七日签", cpt, 0.5, card_box, sc->view(),
                            [&](const ImageView& pfv) {
                                return ClaimVision::is_seven_day_card_claimed(pfv, cpt, s);
                            });
                        if (st == routine::ClaimVerifyStatus::Verified) {
                            ++res.claimed_count;
                        } else if (st == routine::ClaimVerifyStatus::Unverified) {
                            res.claim_unverified = true;
                        }
                        break;
                    }
                }
            }
            if (!res.ok || ctx.should_stop()) break;

            // 通用安全领奖循环（严排 购买/充值/前往/去完成/解锁/兑换/抽取/祈愿）。
            for (int round = 0; round < max_rounds; ++round) {
                PETIT_OP_ROUND(ctx);
                PETIT_OP_SPAN(common::OpCategory::Action, "claim_event");
                if (ctx.should_stop() || !res.ok) break;
                auto cc = routine::capture_frame_checked(ctx, res, "活动中心领奖扫描");
                if (!cc.has_value() || !in_events(cc->view())) break;

                std::optional<OcrHit> chosen;
                for (const auto& b : detail::ocr_roi(ctx, cc->view(), content_roi)) {
                    if (ClaimVision::is_forbidden_claim_text(b.text)) {
                        ++res.skipped_forbidden;
                        continue;
                    }
                    if (ClaimVision::is_safe_claim_text(b.text)) {
                        chosen = b;
                        if (b.text.find("一键") != std::string::npos || b.text.find("全部") != std::string::npos) {
                            break;
                        }
                    }
                }
                if (!chosen.has_value()) break;
                if (routine::has_reward_popup_overlay(ctx, cc->view())) {
                    if (routine::dismiss_reward_popup(ctx, res, "活动中心领取前", 4, /*assume_clicked=*/false) < 0) {
                        break;
                    }
                    continue;
                }
                const Point chosen_pt = chosen->box.center();
                const int tol = std::max(12, static_cast<int>(std::lround(28.0 * s)));
                const auto st = routine::click_and_verify_claim(
                    ctx, res, "活动中心", chosen_pt, 0.5, content_roi, cc->view(),
                    [&](const ImageView& pfv) {
                        for (const auto& nb : detail::ocr_roi(ctx, pfv, content_roi)) {
                            if (nb.text == chosen->text &&
                                std::abs(nb.box.center().x - chosen_pt.x) <= tol &&
                                std::abs(nb.box.center().y - chosen_pt.y) <= tol) {
                                return false;
                            }
                        }
                        return true;
                    });
                if (st == routine::ClaimVerifyStatus::Aborted || st == routine::ClaimVerifyStatus::TouchFailed) break;
                if (st == routine::ClaimVerifyStatus::Verified) {
                    ++res.claimed_count;
                    detail::emit_ok(ctx, "活动「" + pill.text + "」点击「" + chosen->text + "」（累计 " +
                                             std::to_string(res.claimed_count) + "）");
                } else {
                    res.claim_unverified = true;
                    detail::emit_warn(ctx, "活动「" + pill.text + "」点击「" + chosen->text +
                                               "」后无弹窗且状态未变化，停止重复点击并按未确认处理");
                    break;
                }
            }
        }
    }

    routine::exit_subapp_to_world(ctx, res, {}, in_events, /*pre_dismiss_before_exit=*/false);
    routine::finalize_claim_result(ctx, res, "活动中心安全领奖失败", "活动中心安全领奖完成");
    return res;
}

namespace {

// 自动传送至星空街市（地图追踪 -> 艾莎莎尼 -> 对话选择去星空街市 -> 等待传送落地）。
bool travel_to_bazaar(TaskContext& ctx,
                      const common::TaskProfileView& sec,
                      double nav_timeout_s = 70.0,
                      ClaimTaskResult* out_fatal = nullptr) {
    const Rect hud_roi = sec.read_mapped_rect720(*ctx.mapper, "hud_roi", 1060, 0, 180, 100);
    const Rect header_roi = sec.read_mapped_rect720(*ctx.mapper, "header_roi", 20, 15, 420, 260);
    const Rect choice_roi = ctx.mapper->roi("dialogue_choice");
    const Rect interact_roi = ctx.mapper->roi("pickup_prompt");
    const Point interact_fb = ctx.mapper->bottom_anchored_point("interact_button");
    const Point top_choice_fb = sec.read_mapped_point720(*ctx.mapper, "top_choice_fallback_pt", 980.0, 326.0);
    const std::string npc_name = sec.read_string("npc_name", "艾莎莎尼");
    const double travel_wait_s = sec.read_double("travel_wait_s", 22.0, 3.0, 120.0);
    const auto hud_kws = sec.read_string_list("hud_keywords", {"街市导览"}, true);
    const auto header_kws = sec.read_string_list("header_keywords", {"街市导览", "每日交游"}, true);
    const auto travel_choice_kws =
        sec.read_string_list("travel_choice_keywords", {"去星空街市", "星空街市", "逛街"}, true);
    const auto exit_choice_kws =
        sec.read_string_list("exit_choice_keywords", {"有其他的事", "没什么事", "再见"}, true);
    const std::vector<std::string> npc_kws =
        (npc_name == "艾莎莎尼") ? std::vector<std::string>{"艾莎莎尼", "莎莎尼"} : std::vector<std::string>{npc_name};

    auto in_bazaar_now = [&](const ImageView& fv) {
        return routine::find_ocr_roi_vec(ctx, fv, hud_roi, hud_kws).has_value() ||
               routine::find_ocr_roi_vec(ctx, fv, header_roi, header_kws).has_value();
    };

    auto cap = ctx.frames->capture();
    if (!cap.ok()) return false;
    if (in_bazaar_now(cap.value.view())) return true;

    detail::emit_info(ctx, "当前未处于星空街市，尝试自动寻路寻找「" + npc_name + "」并传送星空街市……");

    auto find_aisashani_interact = [&](const ImageView& fv) {
        return routine::find_ocr_roi_vec(ctx, fv, interact_roi, npc_kws);
    };
    std::uint64_t dlg_seq = 0;
    perception::FramePerception dlg_fp;
    services::DialogueService dlg_svc{};
    services::ServiceContext dlg_sctx = detail::make_service_context(ctx);
    services::GuardPolicy dlg_policy = services::GuardPolicy::standard();
    dlg_policy.release_joystick_before_act = false;
    auto has_dialogue_open = [&](const ImageView& fv) -> bool {
        dlg_fp.reset_for_frame(fv, ++dlg_seq);
        const auto& dp = dlg_svc.perceive(dlg_fp, dlg_sctx);
        return dp.has_cream_bubble || dp.has_dialogue_hit;
    };

    const bool already_near = find_aisashani_interact(cap.value.view()).has_value() ||
                              has_dialogue_open(cap.value.view()) ||
                              routine::find_ocr_roi_vec(ctx, cap.value.view(), choice_roi, travel_choice_kws).has_value();
    if (!already_near) {
        const bool already_tracking = detail::is_already_tracking_on_hud(ctx, cap.value.view(), npc_name);
        const bool beacon_visible =
            (ctx.vision && ctx.vision->beacon.has_template() &&
             ctx.vision->beacon.detect(cap.value.view(), *ctx.mapper).has_value());
        if (!already_tracking && !beacon_visible && !start_mobile_map_tracking(ctx, npc_name)) {
            detail::emit_warn(ctx, "未能通过地图追踪「" + npc_name + "」，取消自动传送星空街市");
            return false;
        }
        AutoNavigateConfig nav_cfg{};
        nav_cfg.target_name = npc_name;
        nav_cfg.target_type = "npc";
        nav_cfg.timeout_s = std::clamp(nav_timeout_s, 15.0, 180.0);
        nav_cfg.auto_open_map_track = false;
        nav_cfg.use_cached_map = true;
        const auto nav_res = run_auto_navigate(ctx, nav_cfg);
        if (nav_res.interrupt_reason == "network_fatal") {
            if (out_fatal != nullptr) {
                out_fatal->ok = false;
                out_fatal->error_code = nav_res.error_code;
                out_fatal->interrupt_reason = nav_res.interrupt_reason;
                out_fatal->message = nav_res.message;
            }
            return false;
        }
        if (!nav_res.arrived || ctx.should_stop()) {
            detail::emit_warn(ctx, "自动寻路未能靠近「" + npc_name + "」，请检查地形或位置");
            return false;
        }
    }

    if (auto ic = ctx.frames->capture(); ic.ok()) {
        if (auto hit = find_aisashani_interact(ic.value.view()); hit.has_value()) {
            detail::click_hit_or(ctx, hit, interact_fb);
            ctx.clock->sleep_s(0.85);
        }
    }

    NetworkReconnectGuard travel_net_guard{};
    bool selected_bazaar = false;
    for (int step = 0; step < 16 && !ctx.should_stop(); ++step) {
        auto fc = ctx.frames->capture();
        if (!fc.ok()) break;
        const ImageView fv = fc.value.view();
        ClaimTaskResult dummy_fatal{};
        ClaimTaskResult& net_target = (out_fatal != nullptr) ? *out_fatal : dummy_fatal;
        const int net_rc = routine::check_network_result(
            ctx, travel_net_guard, fv, net_target, nullptr, /*throttled=*/true, /*require_visual_hint=*/true);
        if (net_rc < 0) return false;
        if (net_rc > 0) continue;

        if (in_bazaar_now(fv)) {
            detail::emit_ok(ctx, "已成功传送到达星空街市");
            return true;
        }
        if (auto opt = routine::find_ocr_roi_vec(ctx, fv, choice_roi, travel_choice_kws); opt.has_value()) {
            detail::click_hit_or(ctx, opt, top_choice_fb);
            selected_bazaar = true;
            ctx.clock->sleep_s(0.90);
            continue;
        }
        if (!selected_bazaar &&
            routine::find_ocr_roi_vec(ctx, fv, choice_roi, exit_choice_kws).has_value()) {
            (void)ctx.touch->click(top_choice_fb.x, top_choice_fb.y);
            selected_bazaar = true;
            ctx.clock->sleep_s(0.90);
            continue;
        }
        if (has_dialogue_open(fv)) {
            const auto adv = dlg_svc.advance(dlg_sctx, dlg_fp, dlg_policy);
            if (adv.verdict.is_blocked_forbid()) {
                detail::emit_warn(ctx, "艾莎莎尼对话区命中高风险禁词，取消自动传送星空街市");
                return false;
            }
            ctx.clock->sleep_s(adv.acted ? 0.65 : 0.30);
            continue;
        }
        if (selected_bazaar) {
            const double wait_deadline = ctx.clock->now_s() + travel_wait_s;
            while (!ctx.should_stop() && ctx.clock->now_s() <= wait_deadline) {
                ctx.clock->sleep_s(0.50);
                if (auto wc = ctx.frames->capture(); wc.ok() && in_bazaar_now(wc.value.view())) {
                    detail::emit_ok(ctx, "已成功传送到达星空街市");
                    return true;
                }
            }
            break;
        }
        if (auto hit = find_aisashani_interact(fv); hit.has_value()) {
            detail::click_hit_or(ctx, hit, interact_fb);
            ctx.clock->sleep_s(0.85);
        } else {
            ctx.clock->sleep_s(0.45);
        }
    }

    if (auto ec = ctx.frames->capture(); ec.ok() && in_bazaar_now(ec.value.view())) {
        detail::emit_ok(ctx, "已成功传送到达星空街市");
        return true;
    }
    return false;
}

} // namespace

// ---- PetitClaimBazaarDaily（星空街市每日交游） ----
ClaimTaskResult run_claim_bazaar_daily(TaskContext& ctx, const ClaimBazaarDailyConfig& cfg) {
    ClaimTaskResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        return res;
    }
    routine::sync_claim_vision_from_resolver(ctx.resolver);
    const auto prof = routine::load_routine_profile(ctx);
    const auto sec = prof.root().section("claim_bazaar_daily");
    const Rect header_roi = sec.read_mapped_rect720(*ctx.mapper, "header_roi", 20, 15, 420, 260);
    const Rect hud_roi = sec.read_mapped_rect720(*ctx.mapper, "hud_roi", 1060, 0, 180, 100);
    const Rect cards_roi = sec.read_mapped_rect720(*ctx.mapper, "cards_roi", 160, 320, 960, 330);
    const Rect cap_roi = sec.read_mapped_rect720(*ctx.mapper, "cap_roi", 750, 15, 340, 65);
    const double nav_timeout_s = sec.read_double("nav_timeout_s", 70.0, 15.0, 180.0);
    const double close_x_thr = sec.read_double("close_x_thr", 0.75, 0.30, 0.99);
    const auto hud_kws = sec.read_string_list("hud_keywords", {"街市导览"}, true);
    const auto header_kws = sec.read_string_list("header_keywords", {"街市导览", "每日交游"}, true);
    auto is_in_guide = [&](const ImageView& fv) {
        return routine::find_ocr_roi_vec(ctx, fv, header_roi, header_kws).has_value();
    };

    NetworkReconnectGuard net_guard{};
    auto init_frame = routine::capture_frame_checked(ctx, res, "星空街市入口");
    if (!init_frame.has_value()) return res;
    Image cur_frame = std::move(*init_frame);
    bool in_guide = is_in_guide(cur_frame.view());

    auto retry_after_net = [&](const ImageView& check_fv, int enter_try, bool& fatal_out) -> bool {
        const int net_rc = routine::check_network_result(ctx, net_guard, check_fv, res);
        if (net_rc < 0) {
            fatal_out = true;
            return false;
        }
        if (net_rc > 0 && enter_try == 0) {
            auto nc = ctx.frames->capture();
            if (!nc.ok()) {
                res.ok = false;
                fatal_out = true;
                return false;
            }
            cur_frame = std::move(nc.value);
            in_guide = is_in_guide(cur_frame.view());
            return true;
        }
        return false;
    };

    for (int enter_try = 0; enter_try < 2 && !in_guide; ++enter_try) {
        // 若上一任务残留手机菜单，先关闭回到 3D 主世界再检测「街市导览」。
        if (detail::is_phone_menu_open(ctx, cur_frame.view())) {
            (void)detail::close_phone_menu(ctx);
            auto nc = ctx.frames->capture();
            if (!nc.ok()) { res.ok = false; return res; }
            cur_frame = std::move(nc.value);
        }
        auto btn = routine::find_ocr_roi_vec(ctx, cur_frame.view(), hud_roi, hud_kws);
        if (!btn.has_value()) {
            bool fatal = false;
            if (retry_after_net(cur_frame.view(), enter_try, fatal)) continue;
            if (fatal) return res;
            if (travel_to_bazaar(ctx, sec, nav_timeout_s, &res)) {
                if (auto tc = ctx.frames->capture(); tc.ok()) {
                    cur_frame = std::move(tc.value);
                    in_guide = is_in_guide(cur_frame.view());
                    if (!in_guide) btn = routine::find_ocr_roi_vec(ctx, cur_frame.view(), hud_roi, hud_kws);
                }
            } else if (res.interrupt_reason == "network_fatal") {
                return res;
            }
        }
        if (in_guide) break;
        if (!btn.has_value()) {
            bool fatal = false;
            if (!cur_frame.empty() && retry_after_net(cur_frame.view(), enter_try, fatal)) continue;
            if (fatal) return res;
            res.ok = false;
            res.message = ctx.should_stop()
                              ? "已手动停止"
                              : "当前未处于星空街市且未能自动传送至星空街市，未找到「街市导览」入口";
            return res;
        }
        detail::click_hit_or(ctx, btn, btn->box.center());
        Image last_poll_frame;
        for (int poll = 0; poll < 6 && !ctx.should_stop(); ++poll) {
            ctx.clock->sleep_s(0.40);
            if (auto gc = ctx.frames->capture(); gc.ok() && !gc.value.empty()) {
                if (is_in_guide(gc.value.view())) {
                    in_guide = true;
                    break;
                }
                last_poll_frame = std::move(gc.value);
            }
        }
        if (!in_guide) {
            bool fatal = false;
            if (!last_poll_frame.empty() && retry_after_net(last_poll_frame.view(), enter_try, fatal)) continue;
            if (fatal) return res;
            res.ok = false;
            res.message = ctx.should_stop() ? "已手动停止" : "点击「街市导览」后未能打开街市导览界面";
            return res;
        }
    }

    const Point tab_daily = sec.read_mapped_point720(*ctx.mapper, "tab_daily_pt", 145.0, 215.0);
    (void)ctx.touch->click(tab_daily.x, tab_daily.y);
    ++res.tabs_visited;
    ctx.clock->sleep_s(0.45);

    const double s = std::max(0.25, ctx.mapper->scale());
    const int max_rounds = std::clamp(cfg.max_rounds, 1, 40);
    for (int i = 0; i < max_rounds && !ctx.should_stop() && res.ok; ++i) {
        PETIT_OP_ROUND(ctx);
        PETIT_OP_SPAN(common::OpCategory::Action, "claim_bazaar");
        auto fc = routine::capture_frame_checked(ctx, res, "星空街市每日交游");
        if (!fc.has_value() || !is_in_guide(fc->view())) break;
        const ImageView fv = fc->view();
        auto hit = detail::find_ocr_roi(ctx, fv, cards_roi, {"领取"}, /*exact=*/true);
        if (!hit.has_value()) break;
        if (routine::has_reward_popup_overlay(ctx, fv)) {
            if (routine::dismiss_reward_popup(ctx, res, "星空街市领取前", 4, /*assume_clicked=*/false) < 0) break;
            continue;
        }
        const Point hit_pt = hit->box.center();
        const auto st = routine::click_and_verify_claim(
            ctx, res, "星空街市", hit_pt, 0.45, cards_roi, fv,
            [&](const ImageView& pfv) {
                const auto after_hit = detail::find_ocr_roi(ctx, pfv, cards_roi, {"领取"}, /*exact=*/true);
                return !after_hit.has_value() ||
                       std::hypot(static_cast<double>(after_hit->box.center().x - hit_pt.x),
                                  static_cast<double>(after_hit->box.center().y - hit_pt.y)) > 28.0 * s;
            });
        if (st == routine::ClaimVerifyStatus::Aborted || st == routine::ClaimVerifyStatus::TouchFailed) break;
        if (st == routine::ClaimVerifyStatus::Verified) {
            ++res.claimed_count;
        } else {
            res.claim_unverified = true;
            detail::emit_warn(ctx, "星空街市点击领取后无弹窗且卡片未变化，停止重复点击并按未确认处理");
            break;
        }
    }

    if (res.ok && !ctx.should_stop()) {
        if (auto ec = ctx.frames->capture(); ec.ok()) {
            if (auto ch = detail::find_ocr_roi(ctx, ec.value.view(), cap_roi, {"上限"}); ch.has_value()) {
                detail::emit_info(ctx, "星空街市交游进度：" + ch->text);
            }
            routine::click_close_x_or_fallback(ctx, ec.value.view(), close_x_thr);
        }
        // #1530 可选自动返回自家星球：点击顶部返回星球图标/文字并经安全词表校验后确认。
        if (cfg.auto_return_home && !ctx.should_stop()) {
            ctx.clock->sleep_s(0.60);
            const Rect top_bar = ctx.mapper->map_roi({Anchor::TopRight, -400.0, 0.0, 400.0, 120.0});
            const Rect modal_roi = ctx.mapper->map_roi({Anchor::Center, -340.0, -180.0, 680.0, 380.0});
            const Rect modal_btn_roi = ctx.mapper->map_roi({Anchor::Center, -320.0, 40.0, 640.0, 160.0});
            Image return_tpl;
            if (ctx.resolver != nullptr) {
                if (auto p = ctx.resolver->resolve_image("ui/return_home.png"); p.has_value()) {
                    if (auto loaded = load_png_file(*p); loaded.ok()) {
                        return_tpl = std::move(loaded.value);
                    }
                }
            }
            bool clicked_return = false;
            if (auto hc = ctx.frames->capture(); hc.ok() && !hc.value.empty()) {
                const ImageView hfv = hc.value.view();
                if (!return_tpl.empty()) {
                    const Rect clamped_bar = top_bar.clamped(hfv.width(), hfv.height());
                    if (!clamped_bar.empty()) {
                        const Image scaled_tpl =
                            (std::abs(ctx.mapper->scale() - 1.0) > 0.03)
                                ? resize(return_tpl.view(),
                                         std::max(8, static_cast<int>(std::lround(return_tpl.width() * ctx.mapper->scale()))),
                                         std::max(8, static_cast<int>(std::lround(return_tpl.height() * ctx.mapper->scale()))),
                                         InterpMode::Bilinear)
                                : return_tpl.clone();
                        const Image roi_bgr = to_bgr24(hfv.subview(clamped_bar));
                        const Image tpl_bgr = to_bgr24(scaled_tpl.view());
                        if (!roi_bgr.empty() && !tpl_bgr.empty() &&
                            roi_bgr.width() >= tpl_bgr.width() && roi_bgr.height() >= tpl_bgr.height()) {
                            const auto hit = match_template_best(
                                roi_bgr.view(), tpl_bgr.view(), MatchMethod::CCoeffNormed);
                            if (hit.valid && hit.score >= 0.72) {
                                const int cx = clamped_bar.x + hit.location.x + tpl_bgr.width() / 2;
                                const int cy = clamped_bar.y + hit.location.y + tpl_bgr.height() / 2;
                                (void)ctx.touch->click(cx, cy);
                                clicked_return = true;
                            }
                        }
                    }
                }
                if (!clicked_return) {
                    if (auto ocr_btn = detail::find_ocr_roi(ctx, hfv, top_bar, {"回家", "返回星球", "离开星球"});
                        ocr_btn.has_value()) {
                        (void)ctx.touch->click(ocr_btn->box.center().x, ocr_btn->box.center().y);
                        clicked_return = true;
                    }
                }
            }
            if (clicked_return && !ctx.should_stop()) {
                ctx.clock->sleep_s(0.75);
                if (auto mc = ctx.frames->capture(); mc.ok() && !mc.value.empty() && ctx.ocr != nullptr) {
                    const Rect clamped_modal = modal_roi.clamped(mc.value.width(), mc.value.height());
                    const Rect clamped_btn = modal_btn_roi.clamped(mc.value.width(), mc.value.height());
                    const auto modal_hits = ctx.ocr->recognize(mc.value.view(), clamped_modal);
                    std::vector<std::string> texts;
                    texts.reserve(modal_hits.size());
                    for (const auto& h : modal_hits) texts.push_back(h.text);
                    if (routine::is_popup_texts_payment_or_exit_safe(texts)) {
                        for (const auto& h : modal_hits) {
                            const Point c = h.box.center();
                            if (c.x < clamped_btn.x || c.x >= clamped_btn.right() ||
                                c.y < clamped_btn.y || c.y >= clamped_btn.bottom()) {
                                continue;
                            }
                            const std::string exact_label = common::compact_ascii_ws(normalize_zh_ocr(h.text));
                            if (exact_label == "确认" || exact_label == "确定") {
                                (void)ctx.touch->click(c.x, c.y);
                                detail::emit_info(ctx, "星空街市每日交游领奖完成，已确认返回自家星球");
                                ctx.clock->sleep_s(1.5);
                                break;
                            }
                        }
                    } else {
                        detail::emit_warn(ctx, "星空街市返回弹窗命中高风险词，已取消自动点击");
                    }
                }
            } else if (!ctx.should_stop()) {
                detail::emit_info(ctx, "星空街市领奖完成，未找到顶部返回星球按钮（可能已在自家星球）");
            }
        }
    }
    routine::finalize_claim_result(ctx, res, "星空街市每日交游领取失败", "星空街市每日交游领取完成");
    return res;
}

} // namespace petit
